#pragma once

#include <cstdint>
#include <cstdio>
#include <memory>

struct AVDictionary;
struct AVFormatContext;
struct AVIOContext;

namespace playback::media {

// Faststart needs a second cursor during the trailer. Both use the original exclusive file.
class AvCustomIo {
public:
    using File = std::unique_ptr<std::FILE, decltype(&std::fclose)>;

    AvCustomIo() noexcept = default;
    ~AvCustomIo();

    AvCustomIo(AvCustomIo const&)            = delete;
    AvCustomIo& operator=(AvCustomIo const&) = delete;
    AvCustomIo(AvCustomIo&&)                 = delete;
    AvCustomIo& operator=(AvCustomIo&&)      = delete;

    // Reserve a scratch file before format setup, or transfer it only on successful attach.
    void               reserve(File file) noexcept;
    [[nodiscard]] bool attach(AVFormatContext* fmt) noexcept;
    [[nodiscard]] bool attach(AVFormatContext* fmt, File&& file) noexcept;
    [[nodiscard]] bool isOpen() const noexcept { return mFile != nullptr; }

    // The attached format must outlive this object or be detached by close first.
    int close(AVFormatContext* fmt) noexcept;

private:
    struct Cursor {
        AvCustomIo& io;
        int64_t     position{};
    };

    bool attachContext(AVFormatContext* fmt) noexcept;
    int  fail() noexcept;
    bool positionFile(int64_t target, bool forRead) noexcept;

    static int          readPacket(void* opaque, uint8_t* buffer, int count) noexcept;
    static int          writePacket(void* opaque, uint8_t const* buffer, int count) noexcept;
    static int64_t      seek(void* opaque, int64_t offset, int whence) noexcept;
    static AVIOContext* makeContext(Cursor& cursor, bool write) noexcept;
    static void         freeContext(AVIOContext*& ctx) noexcept;
    static int          openReader(AVFormatContext*, AVIOContext**, char const*, int, AVDictionary**) noexcept;
    static int          closeReader(AVFormatContext*, AVIOContext*) noexcept;

    File             mFile{nullptr, &std::fclose};
    AVFormatContext* mFormat{};
    Cursor           mWriter{*this};
    Cursor           mReader{*this};
    int64_t          mPhysical{};
    int64_t          mSize{};
    bool             mReading{};
    bool             mFailed{};
};

} // namespace playback::media
