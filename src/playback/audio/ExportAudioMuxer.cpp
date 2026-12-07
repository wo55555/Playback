#include "ExportAudioMuxer.h"

#include "playback/Playback.h"
#include "playback/exporting/EncoderCatalog.h"
#include "playback/exporting/FfmpegTool.h"

#include <windows.h>

#include <algorithm>
#include <fstream>
#include <string>
#include <system_error>

namespace playback::audio::exportmux {

namespace {

auto& logger() { return Playback::getInstance().getSelf().getLogger(); }

[[nodiscard]] std::string utf8Path(std::filesystem::path const& path) {
    auto const u8 = path.u8string();
    return std::string(reinterpret_cast<char const*>(u8.data()), u8.size());
}

[[nodiscard]] std::string readLogTail(std::filesystem::path const& path) {
    constexpr std::streamoff MaxBytes = 512;
    std::ifstream            input(path, std::ios::binary | std::ios::ate);
    if (!input) return {};
    auto const size = input.tellg();
    if (size <= 0) return {};
    auto const offset = std::max<std::streamoff>(0, static_cast<std::streamoff>(size) - MaxBytes);
    input.seekg(offset);
    std::string tail(static_cast<std::size_t>(static_cast<std::streamoff>(size) - offset), '\0');
    if (!input.read(tail.data(), static_cast<std::streamsize>(tail.size()))) return {};
    while (!tail.empty() && (tail.back() == '\n' || tail.back() == '\r' || tail.back() == ' ')) tail.pop_back();
    std::string singleLine;
    singleLine.reserve(tail.size());
    for (char const ch : tail) {
        if (ch == '\r') continue;
        if (ch == '\n') {
            if (!singleLine.empty() && singleLine.back() != ' ') singleLine += " | ";
            continue;
        }
        singleLine.push_back(ch);
    }
    return singleLine;
}

} // namespace

bool muxAudioIntoVideo(
    std::filesystem::path const& videoPath,
    std::filesystem::path const& sidecarWav,
    exporting::ExportContainer   container,
    exporting::AudioCodec        codec,
    uint32_t                     bitrateKbps
) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(videoPath, ec) || !std::filesystem::is_regular_file(sidecarWav, ec)) {
        logger().warn(
            "Export audio mux: video or sidecar missing (video={}, wav={})",
            utf8Path(videoPath),
            utf8Path(sidecarWav)
        );
        return false;
    }
    if (exporting::ffmpegExecutable().empty()) {
        logger().warn(
            "Export audio mux: ffmpeg.exe not found; keeping silent video and sidecar {}",
            utf8Path(sidecarWav)
        );
        return false;
    }

    auto const stem      = videoPath.stem().wstring();
    auto const extension = videoPath.extension().wstring();
    auto const muxed     = videoPath.parent_path() / (stem + L".mux" + extension);
    auto const logPath   = videoPath.parent_path() / (stem + L".mux.log");
    std::filesystem::remove(muxed, ec);

    using exporting::quoteWindowsArgument;
    std::wstring arguments  = L"-hide_banner -loglevel error -nostdin -y";
    arguments              += L" -i " + quoteWindowsArgument(videoPath.wstring());
    arguments              += L" -i " + quoteWindowsArgument(sidecarWav.wstring());
    arguments              += L" -map 0:v:0 -map 1:a:0";
    for (auto const& arg : exporting::buildAudioMuxArgs(container, codec, bitrateKbps)) {
        arguments += L" " + quoteWindowsArgument(std::wstring(arg.begin(), arg.end()));
    }
    arguments += L" -shortest ";
    arguments += quoteWindowsArgument(muxed.wstring());

    auto const exitCode = exporting::runFfmpeg(arguments, logPath, 120'000);
    if (exitCode != 0u || !std::filesystem::is_regular_file(muxed, ec)) {
        std::string const logTail = readLogTail(logPath);
        std::filesystem::remove(logPath, ec);
        logger().warn(
            "Export audio mux: ffmpeg exited {}; keeping silent video and sidecar {}{}",
            exitCode ? static_cast<int64_t>(*exitCode) : -1,
            utf8Path(sidecarWav),
            logTail.empty() ? std::string{} : " (" + logTail + ")"
        );
        std::filesystem::remove(muxed, ec);
        return false;
    }
    std::filesystem::remove(logPath, ec);

    // Atomically replace the silent video with the muxed one, then drop the sidecar.
    if (!MoveFileExW(muxed.c_str(), videoPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        logger().warn(
            "Export audio mux: unable to replace {} (error {}); keeping both files",
            utf8Path(videoPath),
            GetLastError()
        );
        return false;
    }
    std::filesystem::remove(sidecarWav, ec);
    logger().info("Export audio muxed into {}", utf8Path(videoPath));
    return true;
}

} // namespace playback::audio::exportmux
