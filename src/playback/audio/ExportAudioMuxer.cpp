#include "ExportAudioMuxer.h"

#include "playback/Playback.h"
#include "playback/exporting/EncoderCatalog.h"
#include "playback/exporting/FfmpegTool.h"

#include <windows.h>

#include <string>
#include <system_error>

namespace playback::audio::exportmux {

namespace {

auto& logger() { return Playback::getInstance().getSelf().getLogger(); }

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
            videoPath.string(),
            sidecarWav.string()
        );
        return false;
    }
    if (exporting::ffmpegExecutable().empty()) {
        logger().warn(
            "Export audio mux: ffmpeg.exe not found; keeping silent video and sidecar {}",
            sidecarWav.string()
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
    std::filesystem::remove(logPath, ec);
    if (exitCode != 0u || !std::filesystem::is_regular_file(muxed, ec)) {
        logger().warn(
            "Export audio mux: ffmpeg exited {}; keeping silent video and sidecar {}",
            exitCode ? static_cast<int64_t>(*exitCode) : -1,
            sidecarWav.string()
        );
        std::filesystem::remove(muxed, ec);
        return false;
    }

    // Atomically replace the silent video with the muxed one, then drop the sidecar.
    if (!MoveFileExW(muxed.c_str(), videoPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        logger().warn(
            "Export audio mux: unable to replace {} (error {}); keeping both files",
            videoPath.string(),
            GetLastError()
        );
        return false;
    }
    std::filesystem::remove(sidecarWav, ec);
    logger().info("Export audio muxed into {}", videoPath.string());
    return true;
}

} // namespace playback::audio::exportmux
