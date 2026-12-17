#include "ExportAudioMuxer.h"

#include "playback/core/util/PathUtf8.h"
#include "playback/exporting/EncoderCatalog.h"
#include "playback/media/AvRaii.h"
#include "playback/media/AvSupport.h"
#include "playback/ports/PlatformHost.h"

extern "C" {
#include <libavutil/channel_layout.h>
#include <libavutil/mathematics.h>
#include <libavutil/mem.h>
}

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace playback::audio::exportmux {

namespace {

struct ScopedChannelLayout {
    AVChannelLayout layout{};

    ScopedChannelLayout() noexcept = default;
    ~ScopedChannelLayout() { av_channel_layout_uninit(&layout); }

    ScopedChannelLayout(ScopedChannelLayout const&)            = delete;
    ScopedChannelLayout& operator=(ScopedChannelLayout const&) = delete;
    ScopedChannelLayout(ScopedChannelLayout&&)                 = delete;
    ScopedChannelLayout& operator=(ScopedChannelLayout&&)      = delete;
};

[[nodiscard]] AVSampleFormat
pickAudioSampleFormat(AVCodecContext const* encCtx, AVCodec const* encoder, exporting::AudioCodec codec) noexcept {
    AVSampleFormat const* supported = nullptr;
    int                   count     = 0;
    if (avcodec_get_supported_config(
            encCtx,
            encoder,
            AV_CODEC_CONFIG_SAMPLE_FORMAT,
            0,
            reinterpret_cast<void const**>(&supported),
            &count
        ) >= 0
        && supported != nullptr && count > 0) {
        constexpr std::array<AVSampleFormat, 3> Preferred{
            AV_SAMPLE_FMT_FLTP,
            AV_SAMPLE_FMT_FLT,
            AV_SAMPLE_FMT_S16,
        };
        for (AVSampleFormat const pref : Preferred) {
            for (int i = 0; i < count; ++i) {
                if (supported[i] == pref) {
                    return pref;
                }
            }
        }
        return supported[0];
    }

    switch (codec) {
    case exporting::AudioCodec::Opus:
        return AV_SAMPLE_FMT_FLT;
    case exporting::AudioCodec::Flac:
        return AV_SAMPLE_FMT_S16;
    case exporting::AudioCodec::Aac:
    default:
        return AV_SAMPLE_FMT_FLTP;
    }
}

[[nodiscard]] int drainAudioPackets(
    AVCodecContext*  encCtx,
    AVFormatContext* outCtx,
    AVStream*        outAudioStream,
    AVPacket*        outPkt,
    bool&            wroteAudio
) {
    for (;;) {
        int const recvErr = avcodec_receive_packet(encCtx, outPkt);
        if (recvErr == AVERROR(EAGAIN) || recvErr == AVERROR_EOF) {
            return 0;
        }
        if (recvErr < 0) {
            return recvErr;
        }
        av_packet_rescale_ts(outPkt, encCtx->time_base, outAudioStream->time_base);
        outPkt->stream_index = outAudioStream->index;
        outPkt->pos          = -1;
        bool const hasData   = outPkt->size > 0;
        int const  writeErr  = av_interleaved_write_frame(outCtx, outPkt);
        av_packet_unref(outPkt);
        if (writeErr < 0) {
            return writeErr;
        }
        if (hasData) wroteAudio = true;
    }
}

[[nodiscard]] int pushResampledToFifo(
    SwrContext*            swrCtx,
    AVAudioFifo*           fifo,
    AVCodecContext const*  encCtx,
    AVFrame*               resampledFrame,
    AVFrame const*         decodedFrame,
    std::optional<int64_t> maxAudioSamples,
    int64_t&               samplesPushedToFifo
) {
    if (maxAudioSamples.has_value() && samplesPushedToFifo >= *maxAudioSamples) {
        return 0;
    }
    int const inSamples = decodedFrame != nullptr ? decodedFrame->nb_samples : 0;
    if (decodedFrame != nullptr && inSamples <= 0) {
        return 0;
    }
    int const rawCap = swr_get_out_samples(swrCtx, inSamples);
    if (rawCap < 0) {
        return rawCap;
    }
    int const outCap = decodedFrame != nullptr ? rawCap : std::max(rawCap, 256);
    if (outCap == 0) {
        return 0;
    }

    av_frame_unref(resampledFrame);
    resampledFrame->format      = encCtx->sample_fmt;
    resampledFrame->sample_rate = encCtx->sample_rate;
    resampledFrame->nb_samples  = outCap;
    int err                     = av_channel_layout_copy(&resampledFrame->ch_layout, &encCtx->ch_layout);
    if (err < 0) {
        return err;
    }
    err = av_frame_get_buffer(resampledFrame, 0);
    if (err < 0) {
        av_frame_unref(resampledFrame);
        return err;
    }

    uint8_t const** inData =
        decodedFrame != nullptr ? const_cast<uint8_t const**>(decodedFrame->extended_data) : nullptr;
    int const converted = swr_convert(swrCtx, resampledFrame->data, outCap, inData, inSamples);
    if (converted <= 0) {
        av_frame_unref(resampledFrame);
        return converted;
    }

    int toWrite = converted;
    if (maxAudioSamples.has_value()) {
        int64_t const remainingCap = std::max<int64_t>(0, *maxAudioSamples - samplesPushedToFifo);
        toWrite                    = static_cast<int>(std::min<int64_t>(toWrite, remainingCap));
    }
    if (toWrite > 0) {
        if (av_audio_fifo_space(fifo) < toWrite) {
            err = av_audio_fifo_realloc(fifo, av_audio_fifo_size(fifo) + toWrite);
            if (err < 0) {
                av_frame_unref(resampledFrame);
                return err;
            }
        }
        int const written = av_audio_fifo_write(fifo, reinterpret_cast<void**>(resampledFrame->data), toWrite);
        if (written != toWrite) {
            av_frame_unref(resampledFrame);
            return written < 0 ? written : AVERROR_BUG;
        }
        samplesPushedToFifo += written;
    }
    av_frame_unref(resampledFrame);
    return converted;
}

[[nodiscard]] int encodeFifoFrame(
    AVAudioFifo*     fifo,
    AVCodecContext*  encCtx,
    AVFormatContext* outCtx,
    AVStream*        outAudioStream,
    AVFrame*         encFrame,
    AVPacket*        outPkt,
    int              readSamples,
    int              frameSamples,
    int64_t&         nextAudioPts,
    bool&            wroteAudio
) {
    av_frame_unref(encFrame);
    encFrame->format      = encCtx->sample_fmt;
    encFrame->sample_rate = encCtx->sample_rate;
    encFrame->nb_samples  = frameSamples;
    int err               = av_channel_layout_copy(&encFrame->ch_layout, &encCtx->ch_layout);
    if (err < 0) {
        return err;
    }
    err = av_frame_get_buffer(encFrame, 0);
    if (err < 0) {
        av_frame_unref(encFrame);
        return err;
    }
    if (frameSamples > readSamples) {
        err = av_samples_set_silence(
            encFrame->data,
            readSamples,
            frameSamples - readSamples,
            encCtx->ch_layout.nb_channels,
            encCtx->sample_fmt
        );
        if (err < 0) {
            av_frame_unref(encFrame);
            return err;
        }
    }
    int const read = av_audio_fifo_read(fifo, reinterpret_cast<void**>(encFrame->data), readSamples);
    if (read < 0 || read != readSamples) {
        av_frame_unref(encFrame);
        return read < 0 ? read : AVERROR_BUG;
    }
    encFrame->pts  = nextAudioPts;
    nextAudioPts  += frameSamples;

    err = avcodec_send_frame(encCtx, encFrame);
    av_frame_unref(encFrame);
    if (err < 0) {
        return err;
    }
    return drainAudioPackets(encCtx, outCtx, outAudioStream, outPkt, wroteAudio);
}

// As in AvVideoSession, MOV faststart needs a second cursor for reading during the trailer.
// Both cursors must use the exclusively created file, including when FFmpeg calls io_open.
struct MuxScratch {
    struct Cursor {
        MuxScratch& io;
        int64_t     position{};
    };

    std::filesystem::path                              path;
    std::unique_ptr<std::FILE, decltype(&std::fclose)> file{nullptr, &std::fclose};
    media::AvFormatOutputPtr                           format;
    Cursor                                             writer{*this};
    Cursor                                             reader{*this};
    int64_t                                            physical{};
    int64_t                                            size{};
    bool                                               reading{};
    bool                                               failed{};
    bool                                               published{};

    ~MuxScratch() {
        close();
        if (!published && !path.empty()) {
            std::error_code ignored;
            std::filesystem::remove(path, ignored);
        }
    }

    bool open(std::filesystem::path const& target, std::error_code& ec) {
        auto const extension = target.extension();
        auto const extUtf8   = core::util::pathToUtf8(extension);
        if (target.native().find(std::filesystem::path::value_type{}) != std::filesystem::path::string_type::npos
            || extUtf8.find_first_of("<>:\"/\\|?*") != std::string::npos
            || std::any_of(extUtf8.begin(), extUtf8.end(), [](unsigned char c) { return c < 32; })) {
            ec = std::make_error_code(std::errc::invalid_argument);
            return false;
        }
        static std::atomic<uint64_t> sequence{};
        auto const                   token = std::chrono::steady_clock::now().time_since_epoch().count();
        auto const                   base  = target.parent_path() / target.stem();
        for (int attempt = 0; attempt < 64; ++attempt) {
            auto const id         = sequence.fetch_add(1, std::memory_order_relaxed);
            auto       candidate  = base;
            candidate            += ".mux." + std::to_string(token) + "-" + std::to_string(id);
            candidate            += extension;
            file.reset(ports::openExclusiveBinaryFile(candidate, ec));
            if (file) {
                path = std::move(candidate);
                return true;
            }
            if (ec != std::errc::file_exists) break;
        }
        return false;
    }

    int fail() noexcept {
        failed = true;
        return AVERROR(EIO);
    }

    bool positionFile(int64_t target, bool forRead) noexcept {
        if (failed) return false;
        if (physical == target && reading == forRead) return true;
        // Split relative seeks for 32-bit long. A zero step synchronizes changes of direction.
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
        auto& io           = *static_cast<MuxScratch*>(fmt->opaque);
        io.reader.position = 0;
        *pb                = makeContext(io.reader, false);
        return *pb ? 0 : AVERROR(ENOMEM);
    }

    static int closeReader(AVFormatContext*, AVIOContext* pb) noexcept {
        freeContext(pb);
        return 0;
    }

    bool attach() noexcept {
        format->pb = makeContext(writer, true);
        if (!format->pb) return false;
        format->flags     |= AVFMT_FLAG_CUSTOM_IO;
        format->opaque     = this;
        format->io_open    = openReader;
        format->io_close2  = closeReader;
        return true;
    }

    int close() noexcept {
        int error{};
        if (format && format->pb) {
            avio_flush(format->pb);
            error = format->pb->error;
            freeContext(format->pb); // Detach before the shared format deleter can call avio_closep.
        }
        format.reset();
        if (file) {
            if (std::fflush(file.get()) != 0) failed = true;
            if (std::ferror(file.get())) failed = true;
            if (std::fclose(file.release()) != 0) failed = true;
        }
        return error < 0 ? error : (failed ? AVERROR(EIO) : 0);
    }
};

struct VideoStamp {
    std::uintmax_t                  size;
    std::filesystem::file_time_type modified;

    bool operator==(VideoStamp const&) const = default;
};

std::optional<VideoStamp> videoStamp(std::filesystem::path const& path) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(std::filesystem::symlink_status(path, ec))) return std::nullopt;
    auto const size = std::filesystem::file_size(path, ec);
    if (ec || !size) return std::nullopt;
    auto const modified = std::filesystem::last_write_time(path, ec);
    if (ec) return std::nullopt;
    return VideoStamp{size, modified};
}

bool mux(
    std::filesystem::path const& videoPath,
    std::filesystem::path const& sidecarWav,
    std::filesystem::path const* newOutput,
    exporting::ExportContainer   container,
    exporting::AudioCodec        codec,
    uint32_t                     bitrateKbps
) {
    media::ensureAvLoggingConfigured();
    media::ScopedAvLogCapture const logCapture;

    std::error_code ec;
    auto const      videoPathUtf8  = core::util::pathToUtf8(videoPath);
    auto const      sidecarWavUtf8 = core::util::pathToUtf8(sidecarWav);
    auto const      original       = videoStamp(videoPath);
    if (!original || !std::filesystem::is_regular_file(std::filesystem::symlink_status(sidecarWav, ec))) {
        ports::logWarn("Export audio mux: video or sidecar missing (video={}, wav={})", videoPathUtf8, sidecarWavUtf8);
        return false;
    }

    auto const plan = exporting::buildAudioEncoderPlan(container, codec, bitrateKbps);
    if (plan.encoderName.empty() || plan.muxerName.empty()) {
        ports::logWarn(
            "Export audio mux: container/codec unsupported for audio mux; keeping silent video and sidecar {}",
            sidecarWavUtf8
        );
        return false;
    }

    MuxScratch  scratch;
    auto const& target = newOutput ? *newOutput : videoPath;
    if (!scratch.open(target, ec)) {
        ports::logWarn("Export audio mux: cannot reserve scratch file: {} (video={})", ec.message(), videoPathUtf8);
        return false;
    }
    auto const muxedUtf8 = core::util::pathToUtf8(scratch.path);

    media::AvFormatInputPtr  inVideoCtx;
    media::AvFormatInputPtr  inAudioCtx;
    media::AvCodecContextPtr decCtx;
    auto&                    outCtx = scratch.format;
    media::AvCodecContextPtr encCtx;
    media::SwrContextPtr     swrCtx;
    media::AvAudioFifoPtr    fifo;

    auto closeAll = [&]() noexcept {
        fifo.reset();
        swrCtx.reset();
        encCtx.reset();
        decCtx.reset();
        int const closeErr = scratch.close();
        inAudioCtx.reset();
        inVideoCtx.reset();
        return closeErr;
    };

    auto failMsg = [&](std::string_view reason, std::optional<int> errCode = std::nullopt) -> bool {
        closeAll();
        std::string detail;
        if (errCode.has_value()) {
            detail = media::avErrorString(*errCode);
        }
        if (auto const captured = logCapture.message(); !captured.empty()) {
            if (!detail.empty()) {
                detail += " | ";
            }
            detail += captured;
        }
        if (detail.empty()) {
            ports::logWarn("Export audio mux: {}; keeping silent video and sidecar {}", reason, sidecarWavUtf8);
        } else {
            ports::logWarn(
                "Export audio mux: {} ({}); keeping silent video and sidecar {}",
                reason,
                detail,
                sidecarWavUtf8
            );
        }
        return false;
    };

    AVFormatContext* rawVideoCtx = nullptr;
    int              err         = avformat_open_input(&rawVideoCtx, videoPathUtf8.c_str(), nullptr, nullptr);
    if (err < 0) {
        return failMsg("failed to open video input", err);
    }
    inVideoCtx.reset(rawVideoCtx);

    err = avformat_find_stream_info(inVideoCtx.get(), nullptr);
    if (err < 0) {
        return failMsg("failed to inspect video stream info", err);
    }

    int const inVideoStreamIdx = av_find_best_stream(inVideoCtx.get(), AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (inVideoStreamIdx < 0) {
        return failMsg("no video stream found in input", inVideoStreamIdx);
    }
    AVStream const* inVideoStream = inVideoCtx->streams[inVideoStreamIdx];
    if (inVideoStream == nullptr || inVideoStream->codecpar == nullptr) {
        return failMsg("video stream has missing codec parameters");
    }

    AVFormatContext* rawAudioCtx = nullptr;
    err                          = avformat_open_input(&rawAudioCtx, sidecarWavUtf8.c_str(), nullptr, nullptr);
    if (err < 0) {
        return failMsg("failed to open sidecar WAV input", err);
    }
    inAudioCtx.reset(rawAudioCtx);

    err = avformat_find_stream_info(inAudioCtx.get(), nullptr);
    if (err < 0) {
        return failMsg("failed to inspect sidecar WAV stream info", err);
    }

    AVCodec const* audioDecoder = nullptr;
    int const inAudioStreamIdx  = av_find_best_stream(inAudioCtx.get(), AVMEDIA_TYPE_AUDIO, -1, -1, &audioDecoder, 0);
    if (inAudioStreamIdx < 0) {
        return failMsg("no audio stream found in sidecar WAV", inAudioStreamIdx);
    }
    if (audioDecoder == nullptr) {
        return failMsg("no decoder available for sidecar WAV");
    }
    AVStream const* inAudioStream = inAudioCtx->streams[inAudioStreamIdx];
    if (inAudioStream == nullptr || inAudioStream->codecpar == nullptr) {
        return failMsg("sidecar WAV stream has missing codec parameters");
    }

    decCtx.reset(avcodec_alloc_context3(audioDecoder));
    if (!decCtx) {
        return failMsg("failed to allocate audio decoder context");
    }
    err = avcodec_parameters_to_context(decCtx.get(), inAudioStream->codecpar);
    if (err < 0) {
        return failMsg("failed to copy audio decoder parameters", err);
    }
    err = avcodec_open2(decCtx.get(), audioDecoder, nullptr);
    if (err < 0) {
        return failMsg("failed to open audio decoder", err);
    }
    if (decCtx->sample_rate <= 0 || decCtx->sample_fmt == AV_SAMPLE_FMT_NONE || decCtx->ch_layout.nb_channels <= 0) {
        return failMsg("sidecar WAV has invalid audio format parameters");
    }

    ScopedChannelLayout inputLayout;
    if (decCtx->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC) {
        av_channel_layout_default(&inputLayout.layout, decCtx->ch_layout.nb_channels);
    } else {
        err = av_channel_layout_copy(&inputLayout.layout, &decCtx->ch_layout);
        if (err < 0) {
            return failMsg("failed to copy WAV channel layout", err);
        }
    }
    if (av_channel_layout_check(&inputLayout.layout) == 0) {
        AVChannelLayout const stereo = AV_CHANNEL_LAYOUT_STEREO;
        err                          = av_channel_layout_copy(&inputLayout.layout, &stereo);
        if (err < 0) {
            return failMsg("failed to initialize fallback stereo channel layout", err);
        }
    }

    AVFormatContext* rawOutCtx = nullptr;
    err = avformat_alloc_output_context2(&rawOutCtx, nullptr, plan.muxerName.c_str(), muxedUtf8.c_str());
    if (err < 0 || rawOutCtx == nullptr) {
        return failMsg("failed to allocate output mux context", err < 0 ? std::optional<int>{err} : std::nullopt);
    }
    outCtx.reset(rawOutCtx);

    AVStream* outVideoStream = avformat_new_stream(outCtx.get(), nullptr);
    if (outVideoStream == nullptr) {
        return failMsg("failed to allocate output video stream");
    }
    err = avcodec_parameters_copy(outVideoStream->codecpar, inVideoStream->codecpar);
    if (err < 0) {
        return failMsg("failed to copy video stream parameters", err);
    }
    outVideoStream->codecpar->codec_tag = 0;
    outVideoStream->time_base           = inVideoStream->time_base;
    outVideoStream->avg_frame_rate      = inVideoStream->avg_frame_rate;
    outVideoStream->r_frame_rate        = inVideoStream->r_frame_rate;

    AVCodec const* audioEncoder = avcodec_find_encoder_by_name(plan.encoderName.c_str());
    if (audioEncoder == nullptr) {
        return failMsg("audio encoder not found: " + plan.encoderName);
    }

    AVStream* outAudioStream = avformat_new_stream(outCtx.get(), nullptr);
    if (outAudioStream == nullptr) {
        return failMsg("failed to allocate output audio stream");
    }
    encCtx.reset(avcodec_alloc_context3(audioEncoder));
    if (!encCtx) {
        return failMsg("failed to allocate audio encoder context");
    }

    constexpr int TargetSampleRate = 48000;
    encCtx->sample_fmt             = pickAudioSampleFormat(encCtx.get(), audioEncoder, codec);
    encCtx->sample_rate            = TargetSampleRate;
    encCtx->time_base              = AVRational{1, TargetSampleRate};
    encCtx->strict_std_compliance  = plan.experimental ? FF_COMPLIANCE_EXPERIMENTAL : FF_COMPLIANCE_NORMAL;
    if (plan.bitRate.has_value()) {
        encCtx->bit_rate = *plan.bitRate;
    }
    err = av_channel_layout_copy(&encCtx->ch_layout, &inputLayout.layout);
    if (err < 0) {
        AVChannelLayout const stereo = AV_CHANNEL_LAYOUT_STEREO;
        err                          = av_channel_layout_copy(&encCtx->ch_layout, &stereo);
        if (err < 0) {
            return failMsg("failed to configure encoder channel layout", err);
        }
    }
    if ((outCtx->oformat->flags & AVFMT_GLOBALHEADER) != 0) {
        encCtx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    }

    err = avcodec_open2(encCtx.get(), audioEncoder, nullptr);
    if (err < 0) {
        return failMsg("failed to open audio encoder", err);
    }
    err = avcodec_parameters_from_context(outAudioStream->codecpar, encCtx.get());
    if (err < 0) {
        return failMsg("failed to copy audio encoder parameters", err);
    }
    outAudioStream->time_base = encCtx->time_base;

    if ((outCtx->oformat->flags & AVFMT_NOFILE) != 0) {
        return failMsg("muxer requires a file-backed output");
    }
    if (!scratch.attach()) {
        return failMsg("failed to allocate mux output IO", AVERROR(ENOMEM));
    }

    AVDictionary* rawMuxOpts = nullptr;
    for (auto const& opt : plan.muxerOptions) {
        err = media::setAvDictOption(&rawMuxOpts, opt.key.c_str(), opt.value.c_str());
        if (err < 0) {
            media::AvDictionaryPtr const cleanupDict(rawMuxOpts);
            return failMsg("failed to set muxer option", err);
        }
    }
    err                                      = avformat_write_header(outCtx.get(), &rawMuxOpts);
    media::AvDictionaryPtr unconsumedMuxOpts = media::avDictTake(rawMuxOpts);
    if (err < 0) {
        return failMsg("failed to write output header", err);
    }

    media::AvPacketPtr pkt(av_packet_alloc());
    media::AvPacketPtr encodedPkt(av_packet_alloc());
    media::AvFramePtr  decFrame(av_frame_alloc());
    media::AvFramePtr  resampledFrame(av_frame_alloc());
    media::AvFramePtr  encFrame(av_frame_alloc());
    if (!pkt || !encodedPkt || !decFrame || !resampledFrame || !encFrame) {
        return failMsg("failed to allocate packet or frames");
    }

    // Copy all video packets first and track duration so audio matches -shortest.
    int64_t  minVideoTs       = AV_NOPTS_VALUE;
    int64_t  maxVideoEndTs    = AV_NOPTS_VALUE;
    uint64_t videoPacketCount = 0;
    for (;;) {
        err = av_read_frame(inVideoCtx.get(), pkt.get());
        if (err == AVERROR_EOF) {
            break;
        }
        if (err < 0) {
            return failMsg("failed to read video packet", err);
        }
        if (pkt->stream_index != inVideoStreamIdx) {
            av_packet_unref(pkt.get());
            continue;
        }
        bool const    hasData = pkt->size > 0;
        int64_t const ts      = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts;
        if (ts != AV_NOPTS_VALUE) {
            if (minVideoTs == AV_NOPTS_VALUE || ts < minVideoTs) {
                minVideoTs = ts;
            }
            int64_t const dur   = pkt->duration > 0 ? pkt->duration : 0;
            int64_t const endTs = ts + dur;
            if (maxVideoEndTs == AV_NOPTS_VALUE || endTs > maxVideoEndTs) {
                maxVideoEndTs = endTs;
            }
        }
        av_packet_rescale_ts(pkt.get(), inVideoStream->time_base, outVideoStream->time_base);
        pkt->stream_index = outVideoStream->index;
        pkt->pos          = -1;
        err               = av_interleaved_write_frame(outCtx.get(), pkt.get());
        av_packet_unref(pkt.get());
        if (err < 0) {
            return failMsg("failed to write video packet", err);
        }
        if (hasData) ++videoPacketCount;
    }
    if (videoPacketCount == 0) {
        return failMsg("no video packets written");
    }

    double videoDurationSec = 0.0;
    if (minVideoTs != AV_NOPTS_VALUE && maxVideoEndTs != AV_NOPTS_VALUE && maxVideoEndTs > minVideoTs) {
        videoDurationSec = static_cast<double>(maxVideoEndTs - minVideoTs) * av_q2d(inVideoStream->time_base);
    }
    if (videoDurationSec <= 0.0 && inVideoStream->duration != AV_NOPTS_VALUE && inVideoStream->duration > 0) {
        videoDurationSec = static_cast<double>(inVideoStream->duration) * av_q2d(inVideoStream->time_base);
    }
    if (videoDurationSec <= 0.0 && inVideoCtx->duration != AV_NOPTS_VALUE && inVideoCtx->duration > 0) {
        videoDurationSec = static_cast<double>(inVideoCtx->duration) / static_cast<double>(AV_TIME_BASE);
    }
    if (videoDurationSec <= 0.0 && videoPacketCount > 0 && inVideoStream->avg_frame_rate.num > 0
        && inVideoStream->avg_frame_rate.den > 0) {
        videoDurationSec = static_cast<double>(videoPacketCount) * av_q2d(av_inv_q(inVideoStream->avg_frame_rate));
    }

    std::optional<int64_t> maxAudioSamples;
    if (videoDurationSec > 0.0) {
        maxAudioSamples = std::max<int64_t>(
            0,
            static_cast<int64_t>(std::llround(videoDurationSec * static_cast<double>(TargetSampleRate)))
        );
    }

    SwrContext* rawSwr = nullptr;
    err                = swr_alloc_set_opts2(
        &rawSwr,
        &encCtx->ch_layout,
        encCtx->sample_fmt,
        encCtx->sample_rate,
        &inputLayout.layout,
        decCtx->sample_fmt,
        decCtx->sample_rate,
        0,
        nullptr
    );
    swrCtx.reset(rawSwr);
    if (err < 0 || !swrCtx) {
        return failMsg("failed to configure audio resampler", err);
    }
    err = swr_init(swrCtx.get());
    if (err < 0) {
        return failMsg("failed to initialize audio resampler", err);
    }

    int const encFrameSize = encCtx->frame_size > 0 ? encCtx->frame_size : 1024;
    fifo.reset(av_audio_fifo_alloc(encCtx->sample_fmt, encCtx->ch_layout.nb_channels, encFrameSize * 2));
    if (!fifo) {
        return failMsg("failed to allocate audio FIFO");
    }

    int64_t samplesPushedToFifo = 0;
    int64_t nextAudioPts        = 0;
    bool    wroteAudio          = false;

    auto drainReadyFifoChunks = [&]() -> int {
        while (av_audio_fifo_size(fifo.get()) >= encFrameSize) {
            int const stepErr = encodeFifoFrame(
                fifo.get(),
                encCtx.get(),
                outCtx.get(),
                outAudioStream,
                encFrame.get(),
                encodedPkt.get(),
                encFrameSize,
                encFrameSize,
                nextAudioPts,
                wroteAudio
            );
            if (stepErr < 0) {
                return stepErr;
            }
        }
        return 0;
    };

    auto drainDecodedAudio = [&](bool& receivedFrame) -> std::optional<std::string> {
        for (;;) {
            int const recvErr = avcodec_receive_frame(decCtx.get(), decFrame.get());
            if (recvErr == AVERROR(EAGAIN) || recvErr == AVERROR_EOF) {
                return std::nullopt;
            }
            if (recvErr < 0) {
                err = recvErr;
                return "failed to receive decoded audio frame";
            }
            receivedFrame = true;
            int const res = pushResampledToFifo(
                swrCtx.get(),
                fifo.get(),
                encCtx.get(),
                resampledFrame.get(),
                decFrame.get(),
                maxAudioSamples,
                samplesPushedToFifo
            );
            av_frame_unref(decFrame.get());
            if (res < 0) {
                err = res;
                return "failed to resample decoded audio frame";
            }
            int const encErr = drainReadyFifoChunks();
            if (encErr < 0) {
                err = encErr;
                return "failed to encode audio frame";
            }
            if (maxAudioSamples.has_value() && samplesPushedToFifo >= *maxAudioSamples) {
                return std::nullopt;
            }
        }
    };

    while (!maxAudioSamples.has_value() || samplesPushedToFifo < *maxAudioSamples) {
        err                 = av_read_frame(inAudioCtx.get(), pkt.get());
        bool const flushing = err == AVERROR_EOF;
        if (err < 0 && !flushing) {
            return failMsg("failed to read sidecar WAV packet", err);
        }
        if (!flushing && pkt->stream_index != inAudioStreamIdx) {
            av_packet_unref(pkt.get());
            continue;
        }
        // EAGAIN leaves this packet unconsumed. Draining uses encodedPkt so pkt survives the retry.
        for (;;) {
            int const sendErr = avcodec_send_packet(decCtx.get(), flushing ? nullptr : pkt.get());
            if (sendErr < 0 && sendErr != AVERROR(EAGAIN) && !(flushing && sendErr == AVERROR_EOF)) {
                return failMsg(flushing ? "failed to flush audio decoder" : "failed to send WAV packet", sendErr);
            }
            bool receivedFrame = false;
            if (auto const failure = drainDecodedAudio(receivedFrame); failure.has_value()) {
                return failMsg(*failure, err);
            }
            if (sendErr != AVERROR(EAGAIN) || (maxAudioSamples && samplesPushedToFifo >= *maxAudioSamples)) break;
            if (!receivedFrame) return failMsg("audio decoder made no progress", sendErr);
        }
        av_packet_unref(pkt.get());
        if (flushing) break;
    }

    while (!maxAudioSamples.has_value() || samplesPushedToFifo < *maxAudioSamples) {
        int const res = pushResampledToFifo(
            swrCtx.get(),
            fifo.get(),
            encCtx.get(),
            resampledFrame.get(),
            nullptr,
            maxAudioSamples,
            samplesPushedToFifo
        );
        if (res < 0) {
            return failMsg("failed to flush audio resampler", res);
        }
        if (res == 0) {
            break;
        }
        int const encErr = drainReadyFifoChunks();
        if (encErr < 0) {
            return failMsg("failed to encode resampled audio frame", encErr);
        }
    }

    int const preTailErr = drainReadyFifoChunks();
    if (preTailErr < 0) {
        return failMsg("failed to drain buffered audio frames", preTailErr);
    }

    if (int const remaining = av_audio_fifo_size(fifo.get()); remaining > 0) {
        bool const fixedFrameSize =
            encCtx->frame_size > 0 && (audioEncoder->capabilities & AV_CODEC_CAP_VARIABLE_FRAME_SIZE) == 0;
        int const targetSamples = fixedFrameSize ? encFrameSize : remaining;
        err                     = encodeFifoFrame(
            fifo.get(),
            encCtx.get(),
            outCtx.get(),
            outAudioStream,
            encFrame.get(),
            encodedPkt.get(),
            remaining,
            targetSamples,
            nextAudioPts,
            wroteAudio
        );
        if (err < 0) {
            return failMsg("failed to encode trailing audio frame", err);
        }
    }

    err = avcodec_send_frame(encCtx.get(), nullptr);
    if (err < 0 && err != AVERROR_EOF) {
        return failMsg("failed to flush audio encoder", err);
    }
    err = drainAudioPackets(encCtx.get(), outCtx.get(), outAudioStream, encodedPkt.get(), wroteAudio);
    if (err < 0) {
        return failMsg("failed to drain flushed audio packets", err);
    }
    if (!wroteAudio) {
        return failMsg("no audio packets written");
    }

    err = av_write_trailer(outCtx.get());
    if (err < 0) {
        return failMsg("failed to write output trailer", err);
    }

    if (!outCtx->pb) {
        return failMsg("missing mux output file handle");
    }
    // Release all format/file handles before publishing or replacing videoPath.
    err = closeAll();
    if (err < 0) {
        return failMsg("failed to close output file", err);
    }

    if (!videoStamp(scratch.path)) return false;
    if (newOutput) {
        if (!publishNewOutput(scratch.path, target, ec)) {
            ports::logWarn("Export audio mux: unable to publish {} ({})", core::util::pathToUtf8(target), ec.message());
            return false;
        }
        scratch.published = true;
        return true;
    }
    if (videoStamp(videoPath) != original) {
        ports::logWarn("Export audio mux: video changed during mux, refusing to replace {}", videoPathUtf8);
        return false;
    }
    std::filesystem::rename(scratch.path, videoPath, ec);
    if (ec) {
        ports::logWarn("Export audio mux: unable to replace {} ({})", videoPathUtf8, ec.message());
        return false;
    }
    scratch.published = true;
    ports::logInfo("Export audio muxed into {}", videoPathUtf8);
    return true;
}

} // namespace

bool publishNewOutput(std::filesystem::path const& source, std::filesystem::path const& output, std::error_code& ec) {
    return ports::publishFileNoReplace(source, output, ec);
}

bool muxToNewOutput(
    std::filesystem::path const& videoPath,
    std::filesystem::path const& sidecarWav,
    std::filesystem::path const& outputPath,
    exporting::ExportContainer   container,
    exporting::AudioCodec        codec,
    uint32_t                     bitrateKbps
) {
    return mux(videoPath, sidecarWav, &outputPath, container, codec, bitrateKbps);
}

bool muxAudioIntoVideo(
    std::filesystem::path const& videoPath,
    std::filesystem::path const& sidecarWav,
    exporting::ExportContainer   container,
    exporting::AudioCodec        codec,
    uint32_t                     bitrateKbps
) {
    return mux(videoPath, sidecarWav, nullptr, container, codec, bitrateKbps);
}

} // namespace playback::audio::exportmux
