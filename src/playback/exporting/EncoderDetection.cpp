#include "EncoderDetection.h"

#include "FfmpegTool.h"
#include "playback/Playback.h"

#include <windows.h>

#include <array>
#include <fstream>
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

// Heap-allocated and never freed so the detached detection thread cannot outlive it at shutdown.
struct DetectionState {
    std::once_flag                     started;
    std::mutex                         mutex;
    std::optional<EncoderCapabilities> result;
};

DetectionState& detectionState() {
    static auto* state = new DetectionState();
    return *state;
}

auto& getLogger() { return Playback::getInstance().getSelf().getLogger(); }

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
    return runFfmpeg(arguments, logPath, TestTimeoutMs) == 0u;
}

[[nodiscard]] std::optional<EncoderCapabilities> runDetection() {
    auto const logPath = detectionLogPath();
    if (logPath.empty()) return std::nullopt;
    std::error_code ec;
    if (runFfmpeg(L"-hide_banner -nostdin -encoders", logPath, ListTimeoutMs) != 0u) {
        std::filesystem::remove(logPath, ec);
        return std::nullopt;
    }
    auto const listed = parseEncoderList(readAll(logPath));

    EncoderCapabilities caps;
    for (auto const codec : AllCodecs) {
        for (auto const backend : AllBackends) {
            std::string const name = encoderNameFor(codec, backend);
            if (name.empty() || !listed.contains(name)) continue;
            // Hardware encoders are listed whenever they were compiled in, so only a real encode proves a device.
            if (backend == ExportEncoderBackend::Software || testEncode(name, logPath)) caps.encoders.insert(name);
        }
    }
    std::filesystem::remove(logPath, ec);
    return caps;
}

} // namespace

void startEncoderDetection() {
    auto& state = detectionState();
    std::call_once(state.started, [&state] {
        std::thread([&state] {
            std::optional<EncoderCapabilities> detected;
            try {
                detected = runDetection();
            } catch (...) {
                detected.reset();
            }
            // Nothing is cached on failure, so validation stays permissive and the writer assumes software.
            if (!detected) {
                getLogger().warn("Export encoder detection failed; assuming the bundled software encoders");
                return;
            }
            std::string summary;
            for (auto const& name : detected->encoders) summary += (summary.empty() ? "" : ", ") + name;
            getLogger().info("Export encoders available: {}", summary.empty() ? "none" : summary);
            std::lock_guard lock(state.mutex);
            state.result = std::move(detected);
        }).detach();
    });
}

std::optional<EncoderCapabilities> detectedEncoderCapabilities() {
    startEncoderDetection();
    auto&           state = detectionState();
    std::lock_guard lock(state.mutex);
    return state.result;
}

EncoderCapabilities encoderCapabilitiesOrSoftware() {
    if (auto detected = detectedEncoderCapabilities()) return *std::move(detected);
    EncoderCapabilities caps;
    for (auto const codec : AllCodecs) caps.encoders.insert(encoderNameFor(codec, ExportEncoderBackend::Software));
    return caps;
}

} // namespace playback::exporting
