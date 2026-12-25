#include "EncoderDetection.h"

#include "playback/media/AvRaii.h"
#include "playback/media/AvSupport.h"
#include "playback/utils/Log.h"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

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

// Only explicit shutdown joins the worker. Never destroy a joinable thread under the loader lock.
struct DetectionState {
    std::atomic<bool>                  stopRequested{false};
    std::mutex                         mutex;
    std::condition_variable            stopped;
    std::thread                        worker;
    std::thread::id                    joiningWorker;
    bool                               finished{false};
    std::optional<EncoderCapabilities> result;
};

DetectionState& detectionState() {
    static auto* sState = new DetectionState();
    return *sState;
}

[[nodiscard]] bool probeHardwareEncoder(AVCodec const* codec, std::string_view name) {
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

    AVDictionary* options = nullptr;
    if (backendOfEncoder(name) == ExportEncoderBackend::MediaCodec) {
        auto const plan = buildVideoEncoderPlan(ExportSettings{}, name);
        for (auto const& opt : plan.codecOptions) {
            if (media::setAvDictOption(&options, opt.key.c_str(), opt.value.c_str()) < 0) {
                av_dict_free(&options);
                return false;
            }
        }
    }
    int const openResult = avcodec_open2(ctx.get(), codec, &options);
    av_dict_free(&options);
    if (openResult < 0) return false;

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
    auto&           state = detectionState();
    std::lock_guard lock(state.mutex);
    if (state.joiningWorker != std::thread::id{}) return;
    if (state.worker.joinable()) {
        // Keep the one-shot result until cancellation. A stopped worker releases the mutex before exiting.
        if (!state.finished || !state.stopRequested.load(std::memory_order_acquire)) return;
        if (state.worker.get_id() == std::this_thread::get_id()) return;
        state.worker.join();
    }
    state.stopRequested.store(false, std::memory_order_release);
    state.finished = false;
    state.result.reset();
    state.worker = std::thread([&state] {
        std::optional<EncoderCapabilities> detected;
        try {
            detected = runDetection(state);
            if (!state.stopRequested.load(std::memory_order_acquire)) {
                if (detected) {
                    std::string summary;
                    for (auto const& name : detected->encoders) summary += (summary.empty() ? "" : ", ") + name;
                    log::info(game::activeContext(), "Export encoders available: {}", summary.empty() ? "none" : summary);
                } else {
                    log::warn(
                        game::activeContext(),
                        "Export encoder detection failed; assuming the bundled software encoders"
                    );
                }
            }
        } catch (...) {
            detected.reset();
        }
        std::lock_guard resultLock(state.mutex);
        if (!state.stopRequested.load(std::memory_order_acquire)) state.result = std::move(detected);
        state.finished = true;
    });
}

void stopEncoderDetection() {
    auto&           state = detectionState();
    std::lock_guard lock(state.mutex);
    state.stopRequested.store(true, std::memory_order_release);
    state.result.reset();
}

void shutdownEncoderDetection() noexcept {
    auto&            state = detectionState();
    std::unique_lock lock(state.mutex);
    state.stopRequested.store(true, std::memory_order_release);
    state.result.reset();
    auto const self = std::this_thread::get_id();
    if (state.joiningWorker == self || state.worker.get_id() == self) return;
    if (state.joiningWorker != std::thread::id{}) {
        state.stopped.wait(lock, [&state] { return state.joiningWorker == std::thread::id{}; });
        return;
    }
    if (!state.worker.joinable()) return;
    state.joiningWorker = state.worker.get_id();
    auto worker         = std::move(state.worker);
    lock.unlock();
    worker.join();
    lock.lock();
    state.finished      = false;
    state.joiningWorker = {};
    lock.unlock();
    state.stopped.notify_all();
}

static std::optional<EncoderCapabilities> coreDetectedEncoderCapabilities() {
    startEncoderDetection();
    auto&           state = detectionState();
    std::lock_guard lock(state.mutex);
    return state.result;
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
