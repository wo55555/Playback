#pragma once

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/audio_fifo.h>
#include <libavutil/dict.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/log.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

#include <memory>

namespace playback::media {

namespace detail {

struct AvFormatInputDeleter {
    void operator()(AVFormatContext* ctx) const noexcept {
        if (ctx != nullptr) {
            avformat_close_input(&ctx);
        }
    }
};

struct AvFormatOutputDeleter {
    void operator()(AVFormatContext* ctx) const noexcept {
        if (ctx == nullptr) {
            return;
        }
        if (ctx->oformat != nullptr && (ctx->oformat->flags & AVFMT_NOFILE) == 0 && ctx->pb != nullptr) {
            avio_closep(&ctx->pb);
        }
        avformat_free_context(ctx);
    }
};

struct AvCodecContextDeleter {
    void operator()(AVCodecContext* ctx) const noexcept {
        if (ctx != nullptr) {
            avcodec_free_context(&ctx);
        }
    }
};

struct AvFrameDeleter {
    void operator()(AVFrame* frame) const noexcept {
        if (frame != nullptr) {
            av_frame_free(&frame);
        }
    }
};

struct AvPacketDeleter {
    void operator()(AVPacket* pkt) const noexcept {
        if (pkt != nullptr) {
            av_packet_free(&pkt);
        }
    }
};

struct SwsContextDeleter {
    void operator()(SwsContext* ctx) const noexcept {
        if (ctx != nullptr) {
            sws_freeContext(ctx);
        }
    }
};

struct SwrContextDeleter {
    void operator()(SwrContext* ctx) const noexcept {
        if (ctx != nullptr) {
            swr_free(&ctx);
        }
    }
};

struct AvDictionaryDeleter {
    void operator()(AVDictionary* dict) const noexcept {
        if (dict != nullptr) {
            av_dict_free(&dict);
        }
    }
};

struct AvAudioFifoDeleter {
    void operator()(AVAudioFifo* fifo) const noexcept {
        if (fifo != nullptr) {
            av_audio_fifo_free(fifo);
        }
    }
};

} // namespace detail

using AvFormatInputPtr  = std::unique_ptr<AVFormatContext, detail::AvFormatInputDeleter>;
using AvFormatOutputPtr = std::unique_ptr<AVFormatContext, detail::AvFormatOutputDeleter>;
using AvCodecContextPtr = std::unique_ptr<AVCodecContext, detail::AvCodecContextDeleter>;
using AvFramePtr        = std::unique_ptr<AVFrame, detail::AvFrameDeleter>;
using AvPacketPtr       = std::unique_ptr<AVPacket, detail::AvPacketDeleter>;
using SwsContextPtr     = std::unique_ptr<SwsContext, detail::SwsContextDeleter>;
using SwrContextPtr     = std::unique_ptr<SwrContext, detail::SwrContextDeleter>;
using AvDictionaryPtr   = std::unique_ptr<AVDictionary, detail::AvDictionaryDeleter>;
using AvAudioFifoPtr    = std::unique_ptr<AVAudioFifo, detail::AvAudioFifoDeleter>;

inline int setAvDictOption(AVDictionary** dict, char const* key, char const* value) noexcept {
    return av_dict_set(dict, key, value, 0);
}

[[nodiscard]] inline AvDictionaryPtr avDictTake(AVDictionary*& raw) noexcept {
    AvDictionaryPtr ptr(raw);
    raw = nullptr;
    return ptr;
}

} // namespace playback::media
