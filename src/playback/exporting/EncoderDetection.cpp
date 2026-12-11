#include "EncoderDetection.h"

#include "playback/ports/PlatformHost.h"
#include "playback/ports/ProcessIdentity.h"
#include "playback/ports/ProcessRunner.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

namespace playback::exporting {

namespace {

constexpr uint32_t ListTimeoutMs = 10'000;
constexpr uint32_t TestTimeoutMs = 10'000;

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

[[nodiscard]] std::filesystem::path detectionLogPath() {
    std::error_code ec;
    auto const      directory = std::filesystem::temp_directory_path(ec);
    if (ec) return {};
    auto const     stamp = ports::processIdentity().currentProcess();
    uint64_t const pid   = stamp ? stamp->pid : 0u;
    return directory / ("playback-ffmpeg-encoders-" + std::to_string(pid) + ".log");
}

[[nodiscard]] std::string readAll(std::filesystem::path const& path) {
    std::ifstream      input(path, std::ios::binary);
    std::ostringstream content;
    content << input.rdbuf();
    return content.str();
}

// Encoder rows look like " V....D libx264              libx264 H.264 ...", after a " ------" separator.
[[nodiscard]] std::set<std::string> parseEncoderList(std::string const& listing) {
    std::set<std::string> names;
    std::istringstream    lines(listing);
    std::string           line;
    bool                  table = false;
    while (std::getline(lines, line)) {
        std::istringstream fields(line);
        std::string        flags;
        std::string        name;
        if (!(fields >> flags)) continue;
        if (!table) {
            table = flags.starts_with("---");
            continue;
        }
        if (fields >> name) names.insert(name);
    }
    return names;
}

[[nodiscard]] bool
testEncode(std::filesystem::path const& ffmpeg, std::string const& encoder, std::filesystem::path const& logPath) {
    std::vector<std::string> const arguments{
        "-hide_banner",
        "-loglevel",
        "error",
        "-nostdin",
        "-f",
        "lavfi",
        "-i",
        "color=black:s=256x256:d=0.04",
        "-frames:v",
        "1",
        "-c:v",
        encoder,
        "-pix_fmt",
        "nv12",
        "-f",
        "null",
        "-",
    };
    return ports::processRunner().runSync(ffmpeg, arguments, logPath, TestTimeoutMs) == 0u;
}

[[nodiscard]] std::optional<EncoderCapabilities>
runDetection(DetectionState const& state, std::filesystem::path const& ffmpeg) {
    if (state.stopRequested.load(std::memory_order_acquire)) return std::nullopt;
    auto const logPath = detectionLogPath();
    if (logPath.empty()) return std::nullopt;
    std::error_code                ec;
    std::vector<std::string> const listArgs{"-hide_banner", "-nostdin", "-encoders"};
    if (ports::processRunner().runSync(ffmpeg, listArgs, logPath, ListTimeoutMs) != 0u) {
        std::filesystem::remove(logPath, ec);
        return std::nullopt;
    }
    auto const listed = parseEncoderList(readAll(logPath));
    if (listed.empty()) {
        std::filesystem::remove(logPath, ec);
        return std::nullopt;
    }

    EncoderCapabilities caps;
    for (auto const codec : AllCodecs) {
        for (auto const backend : AllBackends) {
            if (state.stopRequested.load(std::memory_order_acquire)) {
                std::filesystem::remove(logPath, ec);
                return std::nullopt;
            }
            std::string const name = encoderNameFor(codec, backend);
            if (name.empty() || !listed.contains(name)) continue;
            // Hardware encoders are listed whenever they were compiled in, so only a real encode proves a device.
            if (backend == ExportEncoderBackend::Software || testEncode(ffmpeg, name, logPath)) {
                caps.encoders.insert(name);
            }
        }
    }
    std::filesystem::remove(logPath, ec);
    if (state.stopRequested.load(std::memory_order_acquire)) return std::nullopt;
    return caps;
}

[[nodiscard]] EncoderCapabilities softwareOnlyEncoderCapabilities() {
    EncoderCapabilities caps;
    for (auto const codec : AllCodecs) {
        if (char const* name = encoderNameFor(codec, ExportEncoderBackend::Software); name && *name != '\0') {
            caps.encoders.insert(name);
        }
    }
    return caps;
}

} // namespace

void startEncoderDetection() {
    if (!ports::hasProcessRunner()) return;
    std::shared_ptr<DetectionState> state;
    {
        auto&           coord = detectionCoordinator();
        std::lock_guard lock(coord.mutex);
        if (coord.started) return;
        coord.started = true;
        coord.state   = std::make_shared<DetectionState>();
        state         = coord.state;
    }
    // Resolve the ffmpeg path while the mod instance is alive so the worker never initializes it during shutdown.
    auto const ffmpeg = ports::processRunner().locateFfmpeg();
    if (!ffmpeg || ffmpeg->empty()) {
        ports::logWarn("Export encoder detection failed; assuming the bundled software encoders");
        return;
    }
    std::thread([state = std::move(state), ffmpeg = *ffmpeg] {
        std::optional<EncoderCapabilities> detected;
        try {
            detected = runDetection(*state, ffmpeg);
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
    if (!ports::hasProcessRunner()) return softwareOnlyEncoderCapabilities();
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
    if (!ports::hasProcessRunner()) return softwareOnlyEncoderCapabilities();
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
