#include "playback/media/AvCustomIo.h"

extern "C" {
#include <libavformat/avformat.h>
#include <libavutil/mem.h>
}

#include <algorithm>
#include <cerrno>
#include <limits>
#include <utility>

namespace playback::media {

AvCustomIo::~AvCustomIo() { close(mFormat); }

int AvCustomIo::fail() noexcept {
    mFailed = true;
    return AVERROR(EIO);
}

bool AvCustomIo::positionFile(int64_t target, bool forRead) noexcept {
    if (mFailed) return false;
    if (mPhysical == target && mReading == forRead) return true;
    // Split relative seeks for 32-bit long. A zero step synchronizes changes of direction.
    do {
        auto const step = std::clamp<int64_t>(
            target - mPhysical,
            -std::numeric_limits<long>::max(),
            std::numeric_limits<long>::max()
        );
        if (std::fseek(mFile.get(), static_cast<long>(step), SEEK_CUR) != 0) return false;
        mPhysical += step;
    } while (mPhysical != target);
    mReading = forRead;
    return true;
}

int AvCustomIo::readPacket(void* opaque, uint8_t* buffer, int count) noexcept {
    auto& cursor = *static_cast<Cursor*>(opaque);
    auto& io     = cursor.io;
    if (!io.positionFile(cursor.position, true)) return io.fail();
    auto const got = std::fread(buffer, 1, static_cast<size_t>(count), io.mFile.get());
    if (std::ferror(io.mFile.get())) return io.fail();
    io.mPhysical = cursor.position += static_cast<int64_t>(got);
    return got ? static_cast<int>(got) : AVERROR_EOF;
}

int AvCustomIo::writePacket(void* opaque, uint8_t const* buffer, int count) noexcept {
    auto& cursor = *static_cast<Cursor*>(opaque);
    auto& io     = cursor.io;
    if (cursor.position > std::numeric_limits<int64_t>::max() - count || !io.positionFile(cursor.position, false)) {
        return io.fail();
    }
    auto const bytes = static_cast<size_t>(count);
    if (std::fwrite(buffer, 1, bytes, io.mFile.get()) != bytes) return io.fail();
    io.mPhysical = cursor.position += count;
    io.mSize                        = std::max(io.mSize, io.mPhysical);
    return count;
}

int64_t AvCustomIo::seek(void* opaque, int64_t offset, int whence) noexcept {
    auto&   cursor = *static_cast<Cursor*>(opaque);
    int64_t base{};
    switch (whence & ~AVSEEK_FORCE) {
    case AVSEEK_SIZE:
        return cursor.io.mSize;
    case SEEK_SET:
        break;
    case SEEK_CUR:
        base = cursor.position;
        break;
    case SEEK_END:
        base = cursor.io.mSize;
        break;
    default:
        return AVERROR(EINVAL);
    }
    if (offset < -base || offset > std::numeric_limits<int64_t>::max() - base) return AVERROR(EINVAL);
    cursor.position = base + offset;
    return cursor.position;
}

AVIOContext* AvCustomIo::makeContext(Cursor& cursor, bool write) noexcept {
    constexpr int capacity = 64 * 1024;
    auto*         buffer   = static_cast<uint8_t*>(av_malloc(capacity));
    if (!buffer) return nullptr;
    auto* ctx =
        avio_alloc_context(buffer, capacity, write ? 1 : 0, &cursor, readPacket, write ? writePacket : nullptr, seek);
    if (!ctx) av_free(buffer);
    return ctx;
}

void AvCustomIo::freeContext(AVIOContext*& ctx) noexcept {
    av_freep(&ctx->buffer);
    avio_context_free(&ctx);
}

int AvCustomIo::openReader(AVFormatContext* fmt, AVIOContext** pb, char const*, int flags, AVDictionary**) noexcept {
    if ((flags & AVIO_FLAG_READ_WRITE) != AVIO_FLAG_READ) return AVERROR(EINVAL);
    auto& io            = *static_cast<AvCustomIo*>(fmt->opaque);
    io.mReader.position = 0;
    *pb                 = makeContext(io.mReader, false);
    return *pb ? 0 : AVERROR(ENOMEM);
}

int AvCustomIo::closeReader(AVFormatContext*, AVIOContext* pb) noexcept {
    freeContext(pb);
    return 0;
}

void AvCustomIo::reserve(File file) noexcept {
    if (mFile) return;
    mFile   = std::move(file);
    mFailed = false;
}

bool AvCustomIo::attach(AVFormatContext* fmt) noexcept { return mFile && attachContext(fmt); }

bool AvCustomIo::attach(AVFormatContext* fmt, File&& file) noexcept {
    if (mFile || !file || !attachContext(fmt)) return false;
    reserve(std::move(file));
    return true;
}

bool AvCustomIo::attachContext(AVFormatContext* fmt) noexcept {
    if (!fmt || fmt->pb || mFormat) return false;
    fmt->pb = makeContext(mWriter, true);
    if (!fmt->pb) return false;
    mWriter.position = 0;
    mPhysical        = 0;
    mSize            = 0;
    mReading         = false;
    mFormat          = fmt;

    fmt->flags     |= AVFMT_FLAG_CUSTOM_IO;
    fmt->opaque     = this;
    fmt->io_open    = openReader;
    fmt->io_close2  = closeReader;
    return true;
}

int AvCustomIo::close(AVFormatContext* fmt) noexcept {
    int error{};
    if (mFormat && fmt && fmt != mFormat) return AVERROR(EINVAL);
    if (!fmt) fmt = mFormat;
    if (mFormat && fmt->pb) {
        avio_flush(fmt->pb);
        error = fmt->pb->error;
        freeContext(fmt->pb); // Detach before the shared format deleter can call avio_closep.
    }
    mFormat = nullptr;
    if (mFile) {
        if (std::fflush(mFile.get()) != 0) mFailed = true;
        if (std::ferror(mFile.get())) mFailed = true;
        if (std::fclose(mFile.release()) != 0) mFailed = true;
    }
    return error < 0 ? error : (mFailed ? AVERROR(EIO) : 0);
}

} // namespace playback::media
