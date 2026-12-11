#include "ExportAudioMuxer.h"

#include "playback/core/util/PathUtf8.h"
#include "playback/exporting/EncoderCatalog.h"
#include "playback/ports/PlatformHost.h"
#include "playback/ports/ProcessRunner.h"

#include <algorithm>
#include <fstream>
#include <string>
#include <system_error>
#include <vector>

namespace playback::audio::exportmux {

namespace {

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
    auto const      videoPathUtf8  = core::util::pathToUtf8(videoPath);
    auto const      sidecarWavUtf8 = core::util::pathToUtf8(sidecarWav);
    if (!std::filesystem::is_regular_file(videoPath, ec) || !std::filesystem::is_regular_file(sidecarWav, ec)) {
        ports::logWarn("Export audio mux: video or sidecar missing (video={}, wav={})", videoPathUtf8, sidecarWavUtf8);
        return false;
    }
    auto const ffmpeg = ports::processRunner().locateFfmpeg();
    if (!ffmpeg || ffmpeg->empty()) {
        ports::logWarn("Export audio mux: ffmpeg not found; keeping silent video and sidecar {}", sidecarWavUtf8);
        return false;
    }

    auto const stem      = core::util::pathToUtf8(videoPath.stem());
    auto const extension = core::util::pathToUtf8(videoPath.extension());
    auto const muxed     = videoPath.parent_path() / core::util::utf8ToPath(stem + ".mux" + extension);
    auto const logPath   = videoPath.parent_path() / core::util::utf8ToPath(stem + ".mux.log");
    auto const muxedUtf8 = core::util::pathToUtf8(muxed);
    std::filesystem::remove(muxed, ec);

    std::vector<std::string> args{
        "-hide_banner",
        "-loglevel",
        "error",
        "-nostdin",
        "-y",
        "-i",
        videoPathUtf8,
        "-i",
        sidecarWavUtf8,
        "-map",
        "0:v:0",
        "-map",
        "1:a:0",
    };
    auto const audioArgs = exporting::buildAudioMuxArgs(container, codec, bitrateKbps);
    args.insert(args.end(), audioArgs.begin(), audioArgs.end());
    args.emplace_back("-shortest");
    args.push_back(muxedUtf8);

    auto const exitCode = ports::processRunner().runSync(*ffmpeg, args, logPath, 120'000);
    if (exitCode != 0u || !std::filesystem::is_regular_file(muxed, ec)) {
        std::string const logTail = readLogTail(logPath);
        std::filesystem::remove(logPath, ec);
        ports::logWarn(
            "Export audio mux: ffmpeg exited {}; keeping silent video and sidecar {}{}",
            exitCode ? static_cast<int64_t>(*exitCode) : -1,
            sidecarWavUtf8,
            logTail.empty() ? std::string{} : " (" + logTail + ")"
        );
        std::filesystem::remove(muxed, ec);
        return false;
    }
    std::filesystem::remove(logPath, ec);

    // Replace the silent video with the muxed one, then drop the sidecar.
    ec.clear();
    std::filesystem::rename(muxed, videoPath, ec);
    if (ec) {
        ports::logWarn("Export audio mux: unable to replace {} ({}); keeping both files", videoPathUtf8, ec.message());
        return false;
    }
    std::filesystem::remove(sidecarWav, ec);
    ports::logInfo("Export audio muxed into {}", videoPathUtf8);
    return true;
}

} // namespace playback::audio::exportmux
