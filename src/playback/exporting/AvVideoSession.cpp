#include "playback/exporting/AvVideoSession.h"

#include "playback/core/util/PathUtf8.h"
#include "playback/media/AvRaii.h"
#include "playback/media/AvSupport.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace playback::exporting {

namespace {

[[nodiscard]] std::string
formatAvError(std::string_view context, int err, media::ScopedAvLogCapture const& logCapture) {
    std::string message(context);
    message += ": ";
    message += media::avErrorString(err);
    if (auto const captured = logCapture.message(); !captured.empty()) {
        message += " (";
        message += captured;
        message += ")";
    }
    return message;
}

[[nodiscard]] std::array<uint32_t, 256> buildGifPalette() noexcept {
    std::array<uint32_t, 256> palette{};
    std::size_t               idx = 0;
    for (uint32_t r = 0; r < 6; ++r) {
        for (uint32_t g = 0; g < 6; ++g) {
            for (uint32_t b = 0; b < 6; ++b) {
                uint32_t const rr = r * 51u;
                uint32_t const gg = g * 51u;
                uint32_t const bb = b * 51u;
                palette[idx++]    = (0xFFu << 24) | (rr << 16) | (gg << 8) | bb;
            }
        }
    }
    for (uint32_t i = 0; i < 39; ++i) {
        uint32_t const gray = (i * 255u + 19u) / 38u;
        palette[idx++]      = (0xFFu << 24) | (gray << 16) | (gray << 8) | gray;
    }
    palette[255] = 0x00000000u;
    return palette;
}

[[nodiscard]] uint8_t quantizeRgbaToGifPalette(uint8_t r, uint8_t g, uint8_t b, uint8_t a) noexcept {
    if (a < 128u) {
        return 255u;
    }

    uint32_t const ri       = (static_cast<uint32_t>(r) + 25u) / 51u;
    uint32_t const gi       = (static_cast<uint32_t>(g) + 25u) / 51u;
    uint32_t const bi       = (static_cast<uint32_t>(b) + 25u) / 51u;
    int const      dr       = static_cast<int>(r) - static_cast<int>(ri * 51u);
    int const      dg       = static_cast<int>(g) - static_cast<int>(gi * 51u);
    int const      db       = static_cast<int>(b) - static_cast<int>(bi * 51u);
    int const      cubeDist = dr * dr + dg * dg + db * db;

    uint32_t const lum =
        (static_cast<uint32_t>(r) * 77u + static_cast<uint32_t>(g) * 150u + static_cast<uint32_t>(b) * 29u + 128u) >> 8;
    uint32_t const grayStep = (lum * 38u + 127u) / 255u;
    uint32_t const gv       = (grayStep * 255u + 19u) / 38u;
    int const      gr       = static_cast<int>(r) - static_cast<int>(gv);
    int const      gg       = static_cast<int>(g) - static_cast<int>(gv);
    int const      gb       = static_cast<int>(b) - static_cast<int>(gv);
    int const      grayDist = gr * gr + gg * gg + gb * gb;

    if (grayDist < cubeDist) {
        return static_cast<uint8_t>(216u + grayStep);
    }
    return static_cast<uint8_t>(ri * 36u + gi * 6u + bi);
}

[[nodiscard]] bool
buildAvDictionary(std::vector<AvKeyValueOption> const& options, AVDictionary*& rawOut, std::string& errorOut) {
    for (auto const& opt : options) {
        int const err = media::setAvDictOption(&rawOut, opt.key.c_str(), opt.value.c_str());
        if (err < 0) {
            auto const cleanup = media::avDictTake(rawOut);
            errorOut           = "Failed to set FFmpeg option '" + opt.key + "': " + media::avErrorString(err);
            return false;
        }
    }
    return true;
}

// MOV faststart asks io_open for a second, read-only view while shifting the encoded data.
// Both cursors use the original empty file; neither may resolve its pathname again.
struct ExclusiveVideoIo {
    using File = std::unique_ptr<std::FILE, decltype(&std::fclose)>;
    struct Cursor {
        ExclusiveVideoIo& io;
        int64_t           position{};
    };

    File    file{nullptr, &std::fclose};
    Cursor  writer{*this};
    Cursor  reader{*this};
    int64_t physical{};
    int64_t size{};
    bool    reading{};
    bool    failed{};

    int fail() noexcept {
        failed = true;
        return AVERROR(EIO);
    }

    bool positionFile(int64_t target, bool forRead) noexcept {
        if (failed) return false;
        if (physical == target && reading == forRead) return true;
        // fseek also synchronizes direction changes on an update stream. Split offsets on
        // platforms with 32-bit long, and track the 64-bit position without relying on ftell.
        do {
            auto const step = std::clamp<int64_t>(
                target - physical,
                -std::numeric_limits<long>::max(),
                std::numeric_limits<long>::max()
            );
            if (std::fseek(file.get(), static_cast<long>(step), SEEK_CUR) != 0) return false;
            physical += step;
        } while (physical != target);
        reading = forRead;
        return true;
    }

    static int readPacket(void* opaque, uint8_t* buffer, int count) noexcept {
        auto& cursor = *static_cast<Cursor*>(opaque);
        auto& io     = cursor.io;
        if (!io.positionFile(cursor.position, true)) return io.fail();
        auto const got = std::fread(buffer, 1, static_cast<size_t>(count), io.file.get());
        if (std::ferror(io.file.get())) return io.fail();
        io.physical = cursor.position += static_cast<int64_t>(got);
        return got ? static_cast<int>(got) : AVERROR_EOF;
    }

    static int writePacket(void* opaque, uint8_t const* buffer, int count) noexcept {
        auto& cursor = *static_cast<Cursor*>(opaque);
        auto& io     = cursor.io;
        if (cursor.position > std::numeric_limits<int64_t>::max() - count || !io.positionFile(cursor.position, false)) {
            return io.fail();
        }
        auto const bytes = static_cast<size_t>(count);
        if (std::fwrite(buffer, 1, bytes, io.file.get()) != bytes) return io.fail();
        io.physical = cursor.position += count;
        io.size                        = std::max(io.size, io.physical);
        return count;
    }

    static int64_t seek(void* opaque, int64_t offset, int whence) noexcept {
        auto&   cursor = *static_cast<Cursor*>(opaque);
        int64_t base{};
        switch (whence & ~AVSEEK_FORCE) {
        case AVSEEK_SIZE:
            return cursor.io.size;
        case SEEK_SET:
            break;
        case SEEK_CUR:
            base = cursor.position;
            break;
        case SEEK_END:
            base = cursor.io.size;
            break;
        default:
            return AVERROR(EINVAL);
        }
        if (offset < -base || offset > std::numeric_limits<int64_t>::max() - base) return AVERROR(EINVAL);
        cursor.position = base + offset;
        return cursor.position;
    }

    static AVIOContext* makeContext(Cursor& cursor, bool write) noexcept {
        constexpr int capacity = 64 * 1024;
        auto*         buffer   = static_cast<uint8_t*>(av_malloc(capacity));
        if (!buffer) return nullptr;
        auto* ctx = avio_alloc_context(
            buffer,
            capacity,
            write ? 1 : 0,
            &cursor,
            readPacket,
            write ? writePacket : nullptr,
            seek
        );
        if (!ctx) av_free(buffer);
        return ctx;
    }

    static void freeContext(AVIOContext*& ctx) noexcept {
        av_freep(&ctx->buffer);
        avio_context_free(&ctx);
    }

    static int openReader(AVFormatContext* fmt, AVIOContext** pb, char const*, int flags, AVDictionary**) noexcept {
        if ((flags & AVIO_FLAG_READ_WRITE) != AVIO_FLAG_READ) return AVERROR(EINVAL);
        auto& io           = *static_cast<ExclusiveVideoIo*>(fmt->opaque);
        io.reader.position = 0;
        *pb                = makeContext(io.reader, false);
        return *pb ? 0 : AVERROR(ENOMEM);
    }

    static int closeReader(AVFormatContext*, AVIOContext* pb) noexcept {
        freeContext(pb);
        return 0;
    }

    bool attach(AVFormatContext* fmt, File output) noexcept {
        writer.position = physical = size = 0;
        reading = failed = false;
        fmt->pb          = makeContext(writer, true);
        if (!fmt->pb) return false;
        file            = std::move(output);
        fmt->flags     |= AVFMT_FLAG_CUSTOM_IO;
        fmt->opaque     = this;
        fmt->io_open    = openReader;
        fmt->io_close2  = closeReader;
        return true;
    }

    int close(AVFormatContext* fmt) noexcept {
        avio_flush(fmt->pb);
        int const error = fmt->pb->error;
        freeContext(fmt->pb); // Detach before the shared format deleter can call avio_closep.
        if (std::fflush(file.get()) != 0) failed = true;
        if (std::ferror(file.get())) failed = true;
        if (std::fclose(file.release()) != 0) failed = true;
        return error < 0 ? error : (failed ? AVERROR(EIO) : 0);
    }
};

} // namespace

struct AvVideoSession::Impl {
    ExclusiveVideoIo              output;
    media::AvFormatOutputPtr  fmtCtx;
    media::AvCodecContextPtr  codecCtx;
    media::AvFramePtr         frame;
    media::AvPacketPtr        packet;
    media::SwsContextPtr      swsCtx;
    AVStream*                 stream{nullptr};
    AVPixelFormat             targetPixFmt{AV_PIX_FMT_NONE};
    uint32_t                  width{0};
    uint32_t                  height{0};
    uint32_t                  encodedWidth{0};
    uint32_t                  encodedHeight{0};
    uint64_t                  framesWritten{0};
    bool                      open{false};
    bool                      headerWritten{false};
    std::vector<uint8_t>      paddedRgba;
    std::array<uint32_t, 256> gifPalette{buildGifPalette()};
    std::vector<AvKeyValueOption> muxerOptions;

    ~Impl() { closeResources(); }

    int closeResources() noexcept {
        int closeErr{};
        if (output.file) {
            closeErr = output.close(fmtCtx.get());
        } else if (fmtCtx && fmtCtx->pb && fmtCtx->oformat && (fmtCtx->oformat->flags & AVFMT_NOFILE) == 0) {
            closeErr = avio_closep(&fmtCtx->pb);
        }
        open          = false;
        headerWritten = false;
        stream        = nullptr;
        muxerOptions.clear();
        swsCtx.reset();
        packet.reset();
        frame.reset();
        codecCtx.reset();
        fmtCtx.reset();
        paddedRgba.clear();
        targetPixFmt  = AV_PIX_FMT_NONE;
        width         = 0;
        height        = 0;
        encodedWidth  = 0;
        encodedHeight = 0;
        return closeErr;
    }

    [[nodiscard]] bool writeContainerHeader(std::string& errorOut, media::ScopedAvLogCapture const& logCapture) {
        AVDictionary* rawMuxerOpts = nullptr;
        if (!buildAvDictionary(muxerOptions, rawMuxerOpts, errorOut)) {
            return false;
        }
        int const  hdrErr         = avformat_write_header(fmtCtx.get(), &rawMuxerOpts);
        auto const muxerOptsGuard = media::avDictTake(rawMuxerOpts);
        if (hdrErr < 0) {
            errorOut = formatAvError("Unable to write video container header", hdrErr, logCapture);
            return false;
        }
        headerWritten = true;
        return true;
    }

    [[nodiscard]] bool drainPackets(
        bool                             expectingEof,
        std::string&                     errorOut,
        media::ScopedAvLogCapture const& logCapture
    ) {
        for (;;) {
            int const recvErr = avcodec_receive_packet(codecCtx.get(), packet.get());
            if (recvErr == AVERROR(EAGAIN) || (expectingEof && recvErr == AVERROR_EOF)) {
                return true;
            }
            if (recvErr == AVERROR_EOF) {
                errorOut = "Video encoder ended prematurely";
                return false;
            }
            if (recvErr < 0) {
                errorOut = formatAvError("Failed to receive encoded video packet", recvErr, logCapture);
                return false;
            }

            if (!headerWritten) {
                // Asynchronous encoders may supply global headers only with the first packet.
                size_t      sideSize = 0;
                auto const* sideData = av_packet_get_side_data(packet.get(), AV_PKT_DATA_NEW_EXTRADATA, &sideSize);
                auto* const params   = stream->codecpar;
                if (sideData != nullptr && sideSize > 0 && params->extradata_size == 0) {
                    if (sideSize > std::numeric_limits<int>::max() - AV_INPUT_BUFFER_PADDING_SIZE) {
                        errorOut = "Video encoder extradata is too large";
                        return false;
                    }
                    auto* const data = static_cast<uint8_t*>(av_mallocz(sideSize + AV_INPUT_BUFFER_PADDING_SIZE));
                    if (data == nullptr) {
                        errorOut = "Unable to allocate video encoder extradata";
                        return false;
                    }
                    std::memcpy(data, sideData, sideSize);
                    av_freep(&params->extradata);
                    params->extradata      = data;
                    params->extradata_size = static_cast<int>(sideSize);
                }
                if (!writeContainerHeader(errorOut, logCapture)) return false;
            }

            // The muxer may change the stream time base when writing the header.
            av_packet_rescale_ts(packet.get(), codecCtx->time_base, stream->time_base);
            packet->stream_index = stream->index;

            int const writeErr = av_interleaved_write_frame(fmtCtx.get(), packet.get());
            av_packet_unref(packet.get());
            if (writeErr < 0) {
                errorOut = formatAvError("Failed to write encoded video packet", writeErr, logCapture);
                return false;
            }
        }
    }

    [[nodiscard]] bool sendFrame(
        AVFrame const*                   input,
        std::string&                     errorOut,
        media::ScopedAvLogCapture const& logCapture
    ) {
        bool const flushing = input == nullptr;
        int        sendErr  = avcodec_send_frame(codecCtx.get(), input);
        for (int retry = 0; sendErr == AVERROR(EAGAIN) && retry < 8; ++retry) {
            if (!drainPackets(flushing, errorOut, logCapture)) return false;
            sendErr = avcodec_send_frame(codecCtx.get(), input);
        }
        if (sendErr < 0 && !(flushing && sendErr == AVERROR_EOF)) {
            errorOut = formatAvError(
                flushing ? "Failed to flush video encoder" : "Failed to submit video frame to encoder",
                sendErr,
                logCapture
            );
            return false;
        }
        return true;
    }
};

AvVideoSession::AvVideoSession() : mImpl(std::make_unique<Impl>()) {}

AvVideoSession::~AvVideoSession() = default;

bool AvVideoSession::open(AvVideoSessionConfig const& config, std::string& errorOut) {
    ExclusiveVideoIo::File output(config.exclusiveOutputFile, &std::fclose);
    errorOut.clear();
    mImpl->closeResources();
    mImpl->framesWritten = 0;

    media::ensureAvLoggingConfigured();
    media::ScopedAvLogCapture const logCapture;

    if (config.outputPath.empty()) {
        errorOut = "Video output path is empty";
        return false;
    }
    if (config.width == 0 || config.height == 0) {
        errorOut = "Video frame dimensions must be positive";
        return false;
    }
    if (config.frameRate.numerator <= 0 || config.frameRate.denominator <= 0) {
        errorOut = "Video frame rate must be positive";
        return false;
    }
    if (config.frameRate.numerator > std::numeric_limits<int>::max()
        || config.frameRate.denominator > std::numeric_limits<int>::max()) {
        errorOut = "Video frame rate exceeds supported range";
        return false;
    }
    if (config.plan.encoderName.empty()) {
        errorOut = "Video encoder name is empty";
        return false;
    }

    uint32_t const encodedWidth  = config.plan.padToEven ? (config.width + (config.width & 1u)) : config.width;
    uint32_t const encodedHeight = config.plan.padToEven ? (config.height + (config.height & 1u)) : config.height;
    constexpr auto kMaxInt       = static_cast<uint32_t>(std::numeric_limits<int>::max());
    if (encodedWidth > kMaxInt || encodedHeight > kMaxInt) {
        errorOut = "Video frame dimensions exceed supported range";
        return false;
    }

    AVCodec const* const codec = avcodec_find_encoder_by_name(config.plan.encoderName.c_str());
    if (codec == nullptr) {
        errorOut = "Video encoder '" + config.plan.encoderName + "' was not found in libavcodec";
        return false;
    }

    std::string const utf8Output = core::util::pathToUtf8(config.outputPath);
    char const* const formatName = config.plan.muxerName.empty() ? nullptr : config.plan.muxerName.c_str();
    AVFormatContext*  rawFmtCtx  = nullptr;
    int const         fmtErr     = avformat_alloc_output_context2(&rawFmtCtx, nullptr, formatName, utf8Output.c_str());
    if (fmtErr < 0 || rawFmtCtx == nullptr) {
        errorOut = formatAvError("Unable to allocate output format context", fmtErr, logCapture);
        return false;
    }
    media::AvFormatOutputPtr fmtCtx(rawFmtCtx);

    AVStream* const stream = avformat_new_stream(fmtCtx.get(), nullptr);
    if (stream == nullptr) {
        errorOut = "Unable to create output video stream";
        return false;
    }

    media::AvCodecContextPtr codecCtx(avcodec_alloc_context3(codec));
    if (!codecCtx) {
        errorOut = "Unable to allocate video encoder context";
        return false;
    }

    AVPixelFormat targetPixFmt = AV_PIX_FMT_NONE;
    if (!config.plan.pixelFormatName.empty()) {
        targetPixFmt = av_get_pix_fmt(config.plan.pixelFormatName.c_str());
    }
    if (targetPixFmt == AV_PIX_FMT_NONE) {
        targetPixFmt = AV_PIX_FMT_YUV420P;
    }

    AVRational const fps{static_cast<int>(config.frameRate.numerator), static_cast<int>(config.frameRate.denominator)};
    codecCtx->width     = static_cast<int>(encodedWidth);
    codecCtx->height    = static_cast<int>(encodedHeight);
    codecCtx->pix_fmt   = targetPixFmt;
    codecCtx->framerate = fps;
    codecCtx->time_base = av_inv_q(fps);

    if (targetPixFmt != AV_PIX_FMT_PAL8) {
        codecCtx->color_range     = AVCOL_RANGE_MPEG;
        codecCtx->colorspace      = AVCOL_SPC_BT709;
        codecCtx->color_primaries = AVCOL_PRI_BT709;
        codecCtx->color_trc       = AVCOL_TRC_BT709;
    }
    if (config.plan.profile.has_value()) {
        codecCtx->profile = *config.plan.profile;
    }
    if (config.plan.bitRate.has_value()) {
        codecCtx->bit_rate = *config.plan.bitRate;
    }
    if (fmtCtx->oformat != nullptr && (fmtCtx->oformat->flags & AVFMT_GLOBALHEADER) != 0) {
        codecCtx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    }

    AVDictionary* rawCodecOpts = nullptr;
    if (!buildAvDictionary(config.plan.codecOptions, rawCodecOpts, errorOut)) {
        return false;
    }
    int const  openCodecErr   = avcodec_open2(codecCtx.get(), codec, &rawCodecOpts);
    auto const codecOptsGuard = media::avDictTake(rawCodecOpts);
    if (openCodecErr < 0) {
        errorOut = formatAvError("Unable to open video encoder", openCodecErr, logCapture);
        return false;
    }

    int const paramsErr = avcodec_parameters_from_context(stream->codecpar, codecCtx.get());
    if (paramsErr < 0) {
        errorOut = formatAvError("Unable to copy video encoder parameters", paramsErr, logCapture);
        return false;
    }
    stream->time_base      = codecCtx->time_base;
    stream->avg_frame_rate = codecCtx->framerate;
    stream->r_frame_rate   = codecCtx->framerate;

    media::AvFramePtr frame(av_frame_alloc());
    if (!frame) {
        errorOut = "Unable to allocate video frame";
        return false;
    }
    frame->format    = targetPixFmt;
    frame->width     = static_cast<int>(encodedWidth);
    frame->height    = static_cast<int>(encodedHeight);
    int const bufErr = av_frame_get_buffer(frame.get(), 0);
    if (bufErr < 0) {
        errorOut = formatAvError("Unable to allocate video frame buffers", bufErr, logCapture);
        return false;
    }

    media::AvPacketPtr packet(av_packet_alloc());
    if (!packet) {
        errorOut = "Unable to allocate video packet";
        return false;
    }

    media::SwsContextPtr swsCtx;
    std::vector<uint8_t> paddedRgba;
    if (targetPixFmt != AV_PIX_FMT_PAL8) {
        swsCtx.reset(sws_getContext(
            static_cast<int>(encodedWidth),
            static_cast<int>(encodedHeight),
            AV_PIX_FMT_RGBA,
            static_cast<int>(encodedWidth),
            static_cast<int>(encodedHeight),
            targetPixFmt,
            SWS_BILINEAR,
            nullptr,
            nullptr,
            nullptr
        ));
        if (!swsCtx) {
            errorOut = "Unable to create color space conversion context";
            return false;
        }
        int const* coeffs = sws_getCoefficients(SWS_CS_ITU709);
        if (coeffs != nullptr) {
            (void)sws_setColorspaceDetails(swsCtx.get(), coeffs, 1, coeffs, 0, 0, 1 << 16, 1 << 16);
        }
        if (encodedWidth != config.width || encodedHeight != config.height) {
            paddedRgba.assign(static_cast<size_t>(encodedWidth) * static_cast<size_t>(encodedHeight) * 4u, 0u);
        }
    }

    bool const deferHeader = (codecCtx->flags & AV_CODEC_FLAG_GLOBAL_HEADER) != 0 && stream->codecpar->extradata_size == 0;
    mImpl->muxerOptions    = config.plan.muxerOptions;
    if (fmtCtx->oformat && (fmtCtx->oformat->flags & AVFMT_NOFILE) == 0) {
        if (output) {
            if (!mImpl->output.attach(fmtCtx.get(), std::move(output))) {
                errorOut = "Unable to allocate video output I/O context";
                return false;
            }
        } else {
            int const ioErr = avio_open(&fmtCtx->pb, utf8Output.c_str(), AVIO_FLAG_WRITE);
            if (ioErr < 0) {
                errorOut = formatAvError("Unable to open video output file", ioErr, logCapture);
                return false;
            }
        }
    } else if (output) {
        errorOut = "Video muxer does not accept an exclusive output file";
        return false;
    }
    mImpl->fmtCtx        = std::move(fmtCtx);
    mImpl->codecCtx      = std::move(codecCtx);
    mImpl->frame         = std::move(frame);
    mImpl->packet        = std::move(packet);
    mImpl->swsCtx        = std::move(swsCtx);
    mImpl->stream        = stream;
    mImpl->targetPixFmt  = targetPixFmt;
    mImpl->width         = config.width;
    mImpl->height        = config.height;
    mImpl->encodedWidth  = encodedWidth;
    mImpl->encodedHeight = encodedHeight;
    mImpl->paddedRgba    = std::move(paddedRgba);
    if (!deferHeader && !mImpl->writeContainerHeader(errorOut, logCapture)) {
        mImpl->closeResources();
        return false;
    }
    mImpl->open = true;
    return true;
}

bool AvVideoSession::writeRgbaFrame(uint8_t const* rgba, uint32_t rowPitchBytes, std::string& errorOut) {
    errorOut.clear();
    if (!mImpl->open) {
        errorOut = "Video encoder session is not open";
        return false;
    }
    if (rgba == nullptr || static_cast<uint64_t>(rowPitchBytes) < static_cast<uint64_t>(mImpl->width) * 4u) {
        errorOut = "Invalid RGBA frame buffer passed to video encoder";
        return false;
    }

    media::ScopedAvLogCapture const logCapture;

    int const writableErr = av_frame_make_writable(mImpl->frame.get());
    if (writableErr < 0) {
        errorOut = formatAvError("Unable to make video frame writable", writableErr, logCapture);
        return false;
    }

    if (mImpl->targetPixFmt == AV_PIX_FMT_PAL8) {
        for (uint32_t y = 0; y < mImpl->height; ++y) {
            uint8_t const* srcRow = rgba + static_cast<size_t>(y) * rowPitchBytes;
            uint8_t*       dstRow = mImpl->frame->data[0] + static_cast<size_t>(y) * mImpl->frame->linesize[0];
            for (uint32_t x = 0; x < mImpl->width; ++x) {
                uint8_t const* px = srcRow + static_cast<size_t>(x) * 4u;
                dstRow[x]         = quantizeRgbaToGifPalette(px[0], px[1], px[2], px[3]);
            }
            if (mImpl->encodedWidth > mImpl->width) {
                std::memset(dstRow + mImpl->width, 255, mImpl->encodedWidth - mImpl->width);
            }
        }
        for (uint32_t y = mImpl->height; y < mImpl->encodedHeight; ++y) {
            uint8_t* dstRow = mImpl->frame->data[0] + static_cast<size_t>(y) * mImpl->frame->linesize[0];
            std::memset(dstRow, 255, mImpl->encodedWidth);
        }
        std::memcpy(mImpl->frame->data[1], mImpl->gifPalette.data(), mImpl->gifPalette.size() * sizeof(uint32_t));
    } else {
        uint8_t const* srcPtr    = rgba;
        int            srcStride = 0;
        if (!mImpl->paddedRgba.empty()) {
            size_t const srcRowBytes = static_cast<size_t>(mImpl->width) * 4u;
            size_t const dstRowBytes = static_cast<size_t>(mImpl->encodedWidth) * 4u;
            for (uint32_t y = 0; y < mImpl->height; ++y) {
                std::memcpy(
                    mImpl->paddedRgba.data() + static_cast<size_t>(y) * dstRowBytes,
                    rgba + static_cast<size_t>(y) * rowPitchBytes,
                    srcRowBytes
                );
            }
            srcPtr    = mImpl->paddedRgba.data();
            srcStride = static_cast<int>(dstRowBytes);
        } else {
            if (rowPitchBytes > static_cast<uint32_t>(std::numeric_limits<int>::max())) {
                errorOut = "Video frame row pitch exceeds supported range";
                return false;
            }
            srcStride = static_cast<int>(rowPitchBytes);
        }

        uint8_t const* const srcSlices[1]  = {srcPtr};
        int const            srcStrides[1] = {srcStride};
        int const            scaledRows    = sws_scale(
            mImpl->swsCtx.get(),
            srcSlices,
            srcStrides,
            0,
            static_cast<int>(mImpl->encodedHeight),
            mImpl->frame->data,
            mImpl->frame->linesize
        );
        if (scaledRows <= 0) {
            errorOut = "Color space conversion failed";
            return false;
        }
    }

    mImpl->frame->pts = static_cast<int64_t>(mImpl->framesWritten);
    if (!mImpl->sendFrame(mImpl->frame.get(), errorOut, logCapture)) return false;
    ++mImpl->framesWritten;
    return mImpl->drainPackets(false, errorOut, logCapture);
}

bool AvVideoSession::finish(std::string& errorOut) {
    errorOut.clear();
    if (!mImpl->open) {
        errorOut = "Video encoder session is not open";
        return false;
    }

    media::ScopedAvLogCapture const logCapture;

    if (!mImpl->sendFrame(nullptr, errorOut, logCapture) || !mImpl->drainPackets(true, errorOut, logCapture)) {
        mImpl->closeResources();
        return false;
    }

    if (!mImpl->headerWritten) {
        errorOut = "Video encoder produced no packets for the deferred container header";
        mImpl->closeResources();
        return false;
    }

    int const trailerErr = av_write_trailer(mImpl->fmtCtx.get());
    if (trailerErr < 0) {
        errorOut = formatAvError("Failed to write video container trailer", trailerErr, logCapture);
        mImpl->closeResources();
        return false;
    }

    int const closeErr = mImpl->closeResources();
    if (closeErr < 0) {
        errorOut = formatAvError("Failed to close video output file", closeErr, logCapture);
        return false;
    }
    return true;
}

void AvVideoSession::abort() noexcept { mImpl->closeResources(); }

bool AvVideoSession::isOpen() const noexcept { return mImpl->open; }

uint64_t AvVideoSession::framesWritten() const noexcept { return mImpl->framesWritten; }

} // namespace playback::exporting
