#include "EncoderDetection.h"

#include "playback/ports/PlatformHost.h"
#include "playback/utils/FfmpegLocator.h"
#include "playback/utils/FfmpegProcess.h"

#include <windows.h>

#include <array>
#include <atomic>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>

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
    return directory / ("playback-ffmpeg-encoders-" + std::to_string(GetCurrentProcessId()) + ".log");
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

[[nodiscard]] bool testEncode(std::string const& encoder, std::filesystem::path const& logPath) {
    std::wstring arguments = L"-hide_banner -loglevel error -nostdin -f lavfi -i color=black:s=256x256:d=0.04"
                             L" -frames:v 1 -c:v ";
    arguments += std::wstring(encoder.begin(), encoder.end());
    arguments += L" -pix_fmt nv12 -f null -";
    return utils::runFfmpeg(arguments, logPath, TestTimeoutMs) == 0u;
}

[[nodiscard]] std::optional<EncoderCapabilities> runDetection(DetectionState const& state) {
    if (state.stopRequested.load(std::memory_order_acquire)) return std::nullopt;
    auto const logPath = detectionLogPath();
    if (logPath.empty()) return std::nullopt;
    std::error_code ec;
    if (utils::runFfmpeg(L"-hide_banner -nostdin -encoders", logPath, ListTimeoutMs) != 0u) {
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
            if (backend == ExportEncoderBackend::Software || testEncode(name, logPath)) caps.encoders.insert(name);
        }
    }
    std::filesystem::remove(logPath, ec);
    if (state.stopRequested.load(std::memory_order_acquire)) return std::nullopt;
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
    // Resolve the ffmpeg path while the mod instance is alive so the worker never initializes it during shutdown.
    (void)utils::cachedFfmpegExecutable();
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

static std::optional<EncoderCapabilities> pcDetectedEncoderCapabilities() {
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

static EncoderCapabilities pcEncoderCapabilitiesOrSoftware() {
    if (auto detected = pcDetectedEncoderCapabilities()) return *std::move(detected);
    EncoderCapabilities caps;
    for (auto const codec : AllCodecs) caps.encoders.insert(encoderNameFor(codec, ExportEncoderBackend::Software));
    return caps;
}

namespace {

struct EncoderDetectionProbeRegistrar {
    EncoderDetectionProbeRegistrar() noexcept {
        setEncoderDetectionProbes(&pcDetectedEncoderCapabilities, &pcEncoderCapabilitiesOrSoftware);
    }
};

EncoderDetectionProbeRegistrar const gEncoderDetectionProbeRegistrar{};

} // namespace

} // namespace playback::exporting
