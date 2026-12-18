#include "playback/media/AvSupport.h"

#include "playback/media/AvRaii.h"
#include <cstdio>

#include <algorithm>
#include <cstdarg>
#include <cstring>
#include <format>
#include <mutex>

namespace playback::media {

namespace {

thread_local ScopedAvLogCapture* tActiveLogCapture = nullptr;

[[nodiscard]] std::string formatVersion(unsigned version) {
    return std::format("{}.{}.{}", AV_VERSION_MAJOR(version), AV_VERSION_MINOR(version), AV_VERSION_MICRO(version));
}

void avLogCallback(void* ptr, int level, char const* fmt, va_list vl) {
    if (level < 0 || level > AV_LOG_ERROR || fmt == nullptr) {
        return;
    }

    thread_local int printPrefix = 1;
    char             line[1024]{};
    av_log_format_line2(ptr, level, fmt, vl, line, static_cast<int>(sizeof(line)), &printPrefix);

    std::string_view view(line);
    while (!view.empty() && (view.back() == '\n' || view.back() == '\r')) {
        view.remove_suffix(1);
    }
    if (view.empty()) {
        return;
    }

    if (tActiveLogCapture != nullptr) {
        tActiveLogCapture->appendLine(view);
        return;
    }

    // The global FFmpeg callback can run after host shutdown.
    std::fprintf(stderr, "[ffmpeg] %.*s\n", static_cast<int>(view.size()), view.data());
}

} // namespace

std::string avErrorString(int errnum) {
    char buf[AV_ERROR_MAX_STRING_SIZE]{};
    av_strerror(errnum, buf, sizeof(buf));
    return std::string(buf);
}

void ensureAvLoggingConfigured() noexcept {
    static std::once_flag once;
    std::call_once(once, [] {
        av_log_set_level(AV_LOG_ERROR);
        av_log_set_callback(&avLogCallback);
    });
}

bool hasAvEncoder(std::string_view name) noexcept {
    if (name.empty() || name.size() >= 128) {
        return false;
    }
    char buf[128]{};
    std::memcpy(buf, name.data(), name.size());
    return avcodec_find_encoder_by_name(buf) != nullptr;
}

bool hasAvDecoder(std::string_view name) noexcept {
    if (name.empty() || name.size() >= 128) {
        return false;
    }
    char buf[128]{};
    std::memcpy(buf, name.data(), name.size());
    return avcodec_find_decoder_by_name(buf) != nullptr;
}

std::string avLibrarySummary() {
    return std::format(
        "libavcodec {}, libavformat {}, libavutil {}, libswscale {}, libswresample {}",
        formatVersion(avcodec_version()),
        formatVersion(avformat_version()),
        formatVersion(avutil_version()),
        formatVersion(swscale_version()),
        formatVersion(swresample_version())
    );
}

ScopedAvLogCapture::ScopedAvLogCapture() noexcept {
    ensureAvLoggingConfigured();
    mPrevious         = tActiveLogCapture;
    tActiveLogCapture = this;
}

ScopedAvLogCapture::~ScopedAvLogCapture() { tActiveLogCapture = mPrevious; }

void ScopedAvLogCapture::appendLine(std::string_view line) noexcept {
    if (line.empty() || mBuffer.size() >= kMaxCapturedBytes) {
        return;
    }
    try {
        std::size_t const remaining = kMaxCapturedBytes - mBuffer.size();
        if (!mBuffer.empty() && remaining > 1) {
            mBuffer.push_back('\n');
        }
        std::size_t const available = kMaxCapturedBytes - mBuffer.size();
        if (available > 0) {
            std::size_t const toCopy = std::min(line.size(), available);
            mBuffer.append(line.data(), toCopy);
        }
    } catch (...) {}
}

std::string ScopedAvLogCapture::message() const { return mBuffer; }

} // namespace playback::media
