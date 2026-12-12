#include "EncoderDetection.h"

#include "playback/media/AvRaii.h"
#include "playback/media/AvSupport.h"
#include "playback/ports/PlatformHost.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

namespace playback::exporting {

namespace {

constexpr std::array AllCodecs{
    ExportVideoCodec::H264,
    ExportVideoCodec::H265,
    ExportVideoCodec::Av1,
    ExportVideoCodec::Vp9,
    ExportVideoCodec::ProRes,
    ExportVideoCodec::Gif,
    ExportVideoCodec::Png,
};

constexpr std::array AllBackends{
    ExportEncoderBackend::Software,
    ExportEncoderBackend::Nvenc,
    ExportEncoderBackend::Amf,
    ExportEncoderBackend::Qsv,
    ExportEncoderBackend::MediaFoundation,
    ExportEncoderBackend::MediaCodec,
};

// Heap-allocated coordinator; each worker owns a shared_ptr<DetectionState> so shutdown never causes UAF.
struct DetectionState {
    std::atomic<bool>                  stopRequested{false};
    std::mutex                         mutex;
    std::optional<EncoderCapabilities> result;
};

struct DetectionCoordinator {
    std::mutex                      mutex;
    std::shared_ptr<DetectionState> state;
    bool                            started{false};
};

DetectionCoordinator& detectionCoordinator() {
    static auto* coordinator = new DetectionCoordinator();
    return *coordinator;
}

[[nodiscard]] bool probeHardwareEncoder(AVCodec const* codec, std::string_view name) {
    (void)name;
    if (codec == nullptr) return false;

    media::ScopedAvLogCapture const logCapture;
    media::AvCodecContextPtr        ctx(avcodec_alloc_context3(codec));
    if (!ctx) return false;

    ctx->width        = 256;
    ctx->height       = 256;
    ctx->time_base    = AVRational{1, 30};
    ctx->framerate    = AVRational{30, 1};
    ctx->gop_size     = 30;
    ctx->max_b_frames = 0;
    ctx->pix_fmt      = AV_PIX_FMT_NV12;
    ctx->bit_rate     = 2'000'000;

    if (avcodec_open2(ctx.get(), codec, nullptr) < 0) return false;

    media::AvFramePtr frame(av_frame_alloc());
    if (!frame) return false;
    frame->format = AV_PIX_FMT_NV12;
    frame->width  = 256;
    frame->height = 256;
    frame->pts    = 0;
    if (av_frame_get_buffer(frame.get(), 0) < 0) return false;
    if (av_frame_make_writable(frame.get()) < 0) return false;

    for (int y = 0; y < frame->height; ++y) {
        std::memset(frame->data[0] + y * frame->linesize[0], 16, static_cast<std::size_t>(frame->width));
    }
    for (int y = 0; y < frame->height / 2; ++y) {
        std::memset(frame->data[1] + y * frame->linesize[1], 128, static_cast<std::size_t>(frame->width));
    }

    media::AvPacketPtr pkt(av_packet_alloc());
    if (!pkt) return false;

    auto drainPackets = [&](int& packets) -> bool {
        for (;;) {
            int const recvResult = avcodec_receive_packet(ctx.get(), pkt.get());
            if (recvResult == 0) {
                ++packets;
                av_packet_unref(pkt.get());
                continue;
            }
            if (recvResult == AVERROR(EAGAIN) || recvResult == AVERROR_EOF) {
                return true;
            }
            return false;
        }
    };

    int packets = 0;
    if (avcodec_send_frame(ctx.get(), frame.get()) < 0) return false;
    if (!drainPackets(packets)) return false;

    int const flushResult = avcodec_send_frame(ctx.get(), nullptr);
    if (flushResult < 0 && flushResult != AVERROR_EOF) return false;
    if (!drainPackets(packets)) return false;

    return packets > 0;
}

[[nodiscard]] std::optional<EncoderCapabilities> runDetection(DetectionState const& state) {
    if (state.stopRequested.load(std::memory_order_acquire)) return std::nullopt;
    media::ensureAvLoggingConfigured();

    EncoderCapabilities caps;
    for (auto const codec : AllCodecs) {
        for (auto const backend : AllBackends) {
            if (state.stopRequested.load(std::memory_order_acquire)) {
                return std::nullopt;
            }
            std::string const name = encoderNameFor(codec, backend);
            if (name.empty()) continue;
            if (codec == ExportVideoCodec::Png && backend == ExportEncoderBackend::Software) {
                caps.encoders.insert(name);
                continue;
            }
            AVCodec const* const avCodec = avcodec_find_encoder_by_name(name.c_str());
            if (avCodec == nullptr) continue;
            // Hardware encoders are listed whenever they were compiled in, so only a real encode proves a device.
            if (backend == ExportEncoderBackend::Software || probeHardwareEncoder(avCodec, name)) {
                caps.encoders.insert(name);
            }
        }
    }
    if (state.stopRequested.load(std::memory_order_acquire)) return std::nullopt;
    return caps;
}

[[nodiscard]] EncoderCapabilities softwareOnlyEncoderCapabilities() {
    EncoderCapabilities caps;
    for (auto const codec : AllCodecs) {
        if (char const* name = encoderNameFor(codec, ExportEncoderBackend::Software); name && *name != '\0') {
            if (codec == ExportVideoCodec::Png || media::hasAvEncoder(name)) {
                caps.encoders.insert(name);
            }
        }
    }
    return caps;
}

} // namespace

void startEncoderDetection() {
    std::shared_ptr<DetectionState> state;
    {
        auto&           coord = detectionCoordinator();
        std::lock_guard lock(coord.mutex);
        if (coord.started) return;
        coord.started = true;
        coord.state   = std::make_shared<DetectionState>();
        state         = coord.state;
    }
    std::thread([state = std::move(state)] {
        std::optional<EncoderCapabilities> detected;
        try {
            detected = runDetection(*state);
        } catch (...) {
            detected.reset();
        }
        if (state->stopRequested.load(std::memory_order_acquire)) return;
        // Nothing is cached on failure, so validation stays permissive and the writer assumes software.
        if (!detected) {
            ports::logWarn("Export encoder detection failed; assuming the bundled software encoders");
            return;
        }
        std::string summary;
        for (auto const& name : detected->encoders) summary += (summary.empty() ? "" : ", ") + name;
        if (state->stopRequested.load(std::memory_order_acquire)) return;
        ports::logInfo("Export encoders available: {}", summary.empty() ? "none" : summary);
        std::lock_guard lock(state->mutex);
        state->result = std::move(detected);
    }).detach();
}

void stopEncoderDetection() {
    std::shared_ptr<DetectionState> state;
    {
        auto&           coord = detectionCoordinator();
        std::lock_guard lock(coord.mutex);
        state         = std::move(coord.state);
        coord.started = false;
    }
    if (state) state->stopRequested.store(true, std::memory_order_release);
}

static std::optional<EncoderCapabilities> coreDetectedEncoderCapabilities() {
    startEncoderDetection();
    std::shared_ptr<DetectionState> state;
    {
        auto&           coord = detectionCoordinator();
        std::lock_guard lock(coord.mutex);
        state = coord.state;
    }
    if (!state) return std::nullopt;
    std::lock_guard lock(state->mutex);
    return state->result;
}

static EncoderCapabilities coreEncoderCapabilitiesOrSoftware() {
    return coreDetectedEncoderCapabilities().value_or(softwareOnlyEncoderCapabilities());
}

namespace {

struct EncoderDetectionProbeRegistrar {
    EncoderDetectionProbeRegistrar() noexcept {
        setEncoderDetectionProbes(&coreDetectedEncoderCapabilities, &coreEncoderCapabilitiesOrSoftware);
    }
};

EncoderDetectionProbeRegistrar const gEncoderDetectionProbeRegistrar{};

} // namespace

} // namespace playback::exporting
