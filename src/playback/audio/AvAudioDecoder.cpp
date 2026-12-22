#include "playback/audio/AvAudioDecoder.h"

#include "playback/audio/ExternalAudioCache.h"
#include "playback/audio/WavDecode.h"
#include "playback/utils/PathUtf8.h"
#include "playback/media/AvRaii.h"
#include "playback/media/AvSupport.h"

extern "C" {
#include <libavutil/channel_layout.h>
#include <libavutil/mathematics.h>
}

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace playback::audio::external {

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

[[nodiscard]] std::optional<std::string> appendResampledSamples(
    float const*        samples,
    int                 frameCount,
    std::vector<float>& outPcmInterleaved,
    uint64_t            maxFramesAt48k
) {
    if (frameCount <= 0) {
        return std::nullopt;
    }
    uint64_t const framesToAdd   = static_cast<uint64_t>(frameCount);
    uint64_t const currentFrames = outPcmInterleaved.size() / DecodedAudioAsset::Channels;
    if (framesToAdd > maxFramesAt48k || currentFrames + framesToAdd > maxFramesAt48k) {
        outPcmInterleaved.clear();
        return std::string("Audio duration exceeds maximum decoded frame limit");
    }

    size_t const sampleCount = static_cast<size_t>(frameCount) * DecodedAudioAsset::Channels;
    outPcmInterleaved.reserve(outPcmInterleaved.size() + sampleCount);
    for (size_t i = 0; i < sampleCount; ++i) {
        outPcmInterleaved.push_back(sanitizeSample(samples[i]));
    }
    return std::nullopt;
}

} // namespace

std::optional<std::string> decodeAudioFileTo48kStereoFloat(
    std::filesystem::path const& filePath,
    std::vector<float>&          outPcmInterleaved,
    uint64_t                     maxFramesAt48k
) {
    media::ensureAvLoggingConfigured();
    media::ScopedAvLogCapture logCapture;
    outPcmInterleaved.clear();

    std::string const utf8Path = core::util::pathToUtf8(filePath);
    if (utf8Path.empty()) {
        return "Audio file path is empty";
    }

    AVFormatContext* rawFormatCtx = nullptr;
    int              err          = avformat_open_input(&rawFormatCtx, utf8Path.c_str(), nullptr, nullptr);
    if (err < 0) {
        return formatAvError("Failed to open audio file", err, logCapture);
    }
    media::AvFormatInputPtr formatCtx(rawFormatCtx);

    err = avformat_find_stream_info(formatCtx.get(), nullptr);
    if (err < 0) {
        return formatAvError("Failed to read audio stream info", err, logCapture);
    }

    AVCodec const* decoder     = nullptr;
    int const      streamIndex = av_find_best_stream(formatCtx.get(), AVMEDIA_TYPE_AUDIO, -1, -1, &decoder, 0);
    if (streamIndex < 0) {
        return formatAvError("No decodable audio stream found", streamIndex, logCapture);
    }
    if (decoder == nullptr) {
        return "No decoder available for audio stream";
    }

    AVStream const* audioStream = formatCtx->streams[streamIndex];
    if (audioStream == nullptr || audioStream->codecpar == nullptr) {
        return "Audio stream has missing codec parameters";
    }

    media::AvCodecContextPtr codecCtx(avcodec_alloc_context3(decoder));
    if (!codecCtx) {
        return "Failed to allocate audio decoder context";
    }

    err = avcodec_parameters_to_context(codecCtx.get(), audioStream->codecpar);
    if (err < 0) {
        return formatAvError("Failed to copy audio codec parameters", err, logCapture);
    }

    err = avcodec_open2(codecCtx.get(), decoder, nullptr);
    if (err < 0) {
        return formatAvError("Failed to open audio decoder", err, logCapture);
    }

    if (codecCtx->sample_rate <= 0) {
        return "Audio stream has invalid sample rate";
    }
    if (codecCtx->sample_fmt == AV_SAMPLE_FMT_NONE) {
        return "Audio stream has unknown sample format";
    }
    if (codecCtx->ch_layout.nb_channels <= 0) {
        return "Audio stream has invalid channel count";
    }

    ScopedChannelLayout inputLayout;
    if (codecCtx->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC) {
        av_channel_layout_default(&inputLayout.layout, codecCtx->ch_layout.nb_channels);
    } else {
        err = av_channel_layout_copy(&inputLayout.layout, &codecCtx->ch_layout);
        if (err < 0) {
            return formatAvError("Failed to copy input channel layout", err, logCapture);
        }
    }

    AVChannelLayout outLayout = AV_CHANNEL_LAYOUT_STEREO;
    SwrContext*     rawSwr    = nullptr;
    err                       = swr_alloc_set_opts2(
        &rawSwr,
        &outLayout,
        AV_SAMPLE_FMT_FLT,
        static_cast<int>(DecodedAudioAsset::SampleRate),
        &inputLayout.layout,
        codecCtx->sample_fmt,
        codecCtx->sample_rate,
        0,
        nullptr
    );
    media::SwrContextPtr swrCtx(rawSwr);
    if (err < 0 || !swrCtx) {
        return formatAvError("Failed to configure audio resampler", err, logCapture);
    }

    err = swr_init(swrCtx.get());
    if (err < 0) {
        return formatAvError("Failed to initialize audio resampler", err, logCapture);
    }

    media::AvPacketPtr packet(av_packet_alloc());
    media::AvFramePtr  frame(av_frame_alloc());
    if (!packet || !frame) {
        return "Failed to allocate FFmpeg packet or frame";
    }

    std::vector<float> resampleBuf;

    auto resampleFrame = [&](AVFrame const* decodedFrame) -> std::optional<std::string> {
        int const outCap = swr_get_out_samples(swrCtx.get(), decodedFrame->nb_samples);
        if (outCap < 0) {
            return formatAvError("Failed to estimate resampled audio frame count", outCap, logCapture);
        }
        if (outCap == 0) {
            return std::nullopt;
        }

        resampleBuf.resize(static_cast<size_t>(outCap) * DecodedAudioAsset::Channels);
        uint8_t*  outData[1] = {reinterpret_cast<uint8_t*>(resampleBuf.data())};
        int const converted  = swr_convert(
            swrCtx.get(),
            outData,
            outCap,
            const_cast<uint8_t const**>(decodedFrame->extended_data),
            decodedFrame->nb_samples
        );
        if (converted < 0) {
            return formatAvError("Failed to resample decoded audio frame", converted, logCapture);
        }
        return appendResampledSamples(resampleBuf.data(), converted, outPcmInterleaved, maxFramesAt48k);
    };

    auto drainDecoderFrames = [&](bool& receivedFrame) -> std::optional<std::string> {
        for (;;) {
            int const recvErr = avcodec_receive_frame(codecCtx.get(), frame.get());
            if (recvErr == AVERROR(EAGAIN) || recvErr == AVERROR_EOF) {
                return std::nullopt;
            }
            if (recvErr < 0) {
                return formatAvError("Failed to receive decoded audio frame", recvErr, logCapture);
            }
            receivedFrame = true;
            auto resampleErr = resampleFrame(frame.get());
            av_frame_unref(frame.get());
            if (resampleErr.has_value()) {
                return resampleErr;
            }
        }
    };

    auto sendAndDrain = [&](AVPacket const* input) -> std::optional<std::string> {
        for (;;) {
            int const sendErr = avcodec_send_packet(codecCtx.get(), input);
            if (sendErr < 0 && sendErr != AVERROR(EAGAIN) && !(!input && sendErr == AVERROR_EOF)) {
                return formatAvError(
                    input ? "Failed to send audio packet to decoder" : "Failed to flush audio decoder", sendErr, logCapture
                );
            }
            bool receivedFrame = false;
            if (auto failure = drainDecoderFrames(receivedFrame)) return failure;
            if (sendErr != AVERROR(EAGAIN)) return std::nullopt;
            if (!receivedFrame) return "Audio decoder made no progress while retrying input";
        }
    };

    for (;;) {
        int const readErr = av_read_frame(formatCtx.get(), packet.get());
        if (readErr == AVERROR_EOF) {
            break;
        }
        if (readErr < 0) {
            outPcmInterleaved.clear();
            return formatAvError("Failed to read audio packet", readErr, logCapture);
        }

        if (packet->stream_index != streamIndex) {
            av_packet_unref(packet.get());
            continue;
        }

        if (auto failure = sendAndDrain(packet.get())) {
            outPcmInterleaved.clear();
            return failure;
        }
        av_packet_unref(packet.get());
    }

    if (auto failure = sendAndDrain(nullptr)) {
        outPcmInterleaved.clear();
        return failure;
    }

    for (;;) {
        int const outCap = std::max(swr_get_out_samples(swrCtx.get(), 0), 256);
        resampleBuf.resize(static_cast<size_t>(outCap) * DecodedAudioAsset::Channels);
        uint8_t*  outData[1] = {reinterpret_cast<uint8_t*>(resampleBuf.data())};
        int const converted  = swr_convert(swrCtx.get(), outData, outCap, nullptr, 0);
        if (converted < 0) {
            outPcmInterleaved.clear();
            return formatAvError("Failed to flush audio resampler", converted, logCapture);
        }
        if (converted == 0) {
            break;
        }
        if (auto appendErr = appendResampledSamples(resampleBuf.data(), converted, outPcmInterleaved, maxFramesAt48k);
            appendErr.has_value()) {
            outPcmInterleaved.clear();
            return appendErr;
        }
    }

    if (outPcmInterleaved.empty()) {
        return "Audio file contains no decodable audio frames";
    }

    return std::nullopt;
}

std::optional<std::string> AvAudioFileDecoder::decodeFile(
    std::filesystem::path const& filePath,
    media::DecodedPcmStream&     outStream,
    uint64_t                     maxFramesAt48k
) const {
    outStream = {};
    if (auto err = decodeAudioFileTo48kStereoFloat(filePath, outStream.pcmInterleaved, maxFramesAt48k);
        err.has_value()) {
        return err;
    }
    outStream.sampleRate = 48000;
    outStream.channels   = 2;
    return std::nullopt;
}

} // namespace playback::audio::external

namespace playback::media {
std::optional<std::string>
decodeFile(std::filesystem::path const& filePath, DecodedPcmStream& outStream, uint64_t maxFramesAt48k) {
    return audio::external::AvAudioFileDecoder{}.decodeFile(filePath, outStream, maxFramesAt48k);
}
} // namespace playback::media
