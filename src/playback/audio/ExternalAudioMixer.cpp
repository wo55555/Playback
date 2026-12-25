#include "ExternalAudioMixer.h"

#include "playback/audio/ExportAudioWav.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <system_error>

namespace playback::audio::external {

namespace {

constexpr size_t BlockFrames = 16384;
constexpr auto   SampleRate  = exportcap::WavWriter::SampleRate;
static_assert(SampleRate == DecodedAudioAsset::SampleRate);

uint16_t le16(uint8_t const* p) { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }
uint32_t le32(uint8_t const* p) { return le16(p) | (uint32_t{le16(p + 2)} << 16); }

void addFrame(float* out, uint16_t channels, float left, float right) {
    if (channels == 2) {
        out[0] += left;
        out[1] += right;
    } else {
        out[0] += (left + right) * 0.5f;
    }
}

// Native capture is already at export rate. Never pass this potentially multi-hour stream to the clip decoder.
struct GameWav {
    std::ifstream        file;
    std::vector<uint8_t> bytes;
    uint16_t             channels{}, stride{}, width{};
    bool                 floating{};

    bool open(std::filesystem::path const& path, size_t frames) {
        file.open(path, std::ios::binary | std::ios::ate);
        auto const length = static_cast<std::streamoff>(file.tellg());
        uint8_t    buf[18]{};
        auto       read = [&](int n) { return bool(file.read(reinterpret_cast<char*>(buf), n)); };
        if (length < 44 || !file.seekg(0) || !read(12) || std::memcmp(buf, "RIFF", 4) || std::memcmp(buf + 8, "WAVE", 4)
            || int64_t{le32(buf + 4)} + 8 != length)
            return false;

        int64_t dataOffset = 0;
        for (int64_t pos = 12; pos < length;) {
            if (length - pos < 8 || !file.seekg(pos) || !read(8)) return false;
            pos                  += 8;
            int64_t const size    = le32(buf + 4);
            int64_t const padded  = size + (size & 1);
            if (padded > length - pos) return false;
            if (!std::memcmp(buf, "fmt ", 4)) {
                if (stride || (size != 16 && size != 18) || !read(static_cast<int>(size))
                    || (size == 18 && le16(buf + 16)))
                    return false;
                auto const format = le16(buf);
                channels          = le16(buf + 2);
                stride            = le16(buf + 12);
                auto const bits   = le16(buf + 14);
                floating          = format == 3;
                if (floating ? bits != 32 : (format != 1 || !bits || bits > 32 || bits % 8)) return false;
                width = bits / 8;
                if (!channels || channels > 2 || stride != channels * width || le32(buf + 4) != SampleRate
                    || le32(buf + 8) != SampleRate * stride)
                    return false;
            } else if (!std::memcmp(buf, "data", 4)) {
                if (!stride || dataOffset || size % stride || static_cast<uint64_t>(size / stride) < frames)
                    return false;
                dataOffset = pos;
            }
            pos += padded;
        }
        return dataOffset && file.seekg(dataOffset);
    }

    float sample(uint8_t const* p) const {
        if (floating) return std::bit_cast<float>(le32(p));
        if (width == 1) return (p[0] - 128) / 128.0f;
        // Left-align signed PCM in a 32-bit word before scaling.
        uint32_t value = 0;
        for (unsigned i = 0; i < width; ++i) value = (value >> 8) | (uint32_t{p[i]} << 24);
        return static_cast<float>(std::bit_cast<int32_t>(value)) / 2147483648.0f;
    }

    bool mix(float* out, size_t frames, uint16_t outChannels) {
        bytes.resize(frames * stride);
        if (!file.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()))) return false;
        for (size_t i = 0; i < frames; ++i) {
            auto const* p    = bytes.data() + i * stride;
            float const left = sample(p);
            addFrame(out + i * outChannels, outChannels, left, channels == 2 ? sample(p + width) : left);
        }
        return true;
    }
};

bool isTrackPlayable(state::editing::model::AudioTrack const& track) noexcept {
    return track.enabled && !track.muted && std::isfinite(track.volume) && track.volume > 0.0f;
}

bool isClipPlayable(state::editing::model::AudioClip const& clip) noexcept {
    return !clip.muted && std::isfinite(clip.volume) && clip.volume > 0.0f && !clip.filePath.empty();
}

double replayTickAtFrame(exporting::CompiledExportPlan const& plan, uint64_t frameIndex) {
    auto const fp = plan.frame(frameIndex);
    if (!fp || fp->replayTickDenominator <= 0) return 0.0;
    return static_cast<double>(fp->replayTickNumerator) / static_cast<double>(fp->replayTickDenominator);
}

bool resolveClipStartInSegment(
    exporting::CompiledExportPlan const&    plan,
    exporting::CompiledExportSegment const& seg,
    int                                     clipStartTick,
    double                                  frameDurSec,
    double&                                 outStartSec
) {
    if (clipStartTick < seg.inTick || clipStartTick >= seg.outTick || seg.frameCount == 0) {
        return false;
    }

    uint64_t const lo         = seg.firstFrame;
    uint64_t const hi         = seg.firstFrame + seg.frameCount;
    double const   targetTick = static_cast<double>(clipStartTick);

    uint64_t left  = lo;
    uint64_t right = hi;
    while (left < right) {
        uint64_t const mid = left + (right - left) / 2;
        if (replayTickAtFrame(plan, mid) < targetTick) {
            left = mid + 1;
        } else {
            right = mid;
        }
    }

    uint64_t const idx = left;
    if (idx == lo) {
        outStartSec = static_cast<double>(lo) * frameDurSec;
    } else if (idx < hi) {
        double const tPrev = replayTickAtFrame(plan, idx - 1);
        double const tCurr = replayTickAtFrame(plan, idx);
        double const frac  = (tCurr > tPrev) ? std::clamp((targetTick - tPrev) / (tCurr - tPrev), 0.0, 1.0) : 0.0;
        outStartSec        = (static_cast<double>(idx - 1) + frac) * frameDurSec;
    } else {
        double const tLast = replayTickAtFrame(plan, hi - 1);
        double const tEnd  = static_cast<double>(seg.outTick);
        double const frac  = (tEnd > tLast) ? std::clamp((targetTick - tLast) / (tEnd - tLast), 0.0, 1.0) : 0.0;
        outStartSec        = (static_cast<double>(hi - 1) + frac) * frameDurSec;
    }
    return true;
}

double computePreStartElapsedSeconds(exporting::CompiledExportPlan const& plan, int clipStartTick) {
    auto const&   settings   = plan.settings;
    auto const&   first      = plan.segments.front();
    int64_t const deltaTicks = first.inTick - static_cast<int64_t>(clipStartTick);
    if (deltaTicks <= 0) return 0.0;
    if (settings.timelapse && settings.timelapseIntervalMs > 0 && settings.frameRate.denominator > 0) {
        double const ticksPerOutputSec =
            (static_cast<double>(settings.timelapseIntervalMs) / 50.0)
            * (static_cast<double>(settings.frameRate.numerator) / static_cast<double>(settings.frameRate.denominator));
        if (ticksPerOutputSec > 0.0) {
            return static_cast<double>(deltaTicks) / ticksPerOutputSec;
        }
    }
    // The driver has already integrated pre-roll against the original keyframes. Standalone callers
    // only have the exported frames, so extend their initial rate backwards for constant-speed plans.
    if (!plan.precomputedFrames.empty() && first.frameCount > 1) {
        double const step = replayTickAtFrame(plan, first.firstFrame + 1) - replayTickAtFrame(plan, first.firstFrame);
        if (step > 0.0) {
            return static_cast<double>(deltaTicks) * settings.frameRate.denominator
                 / (step * settings.frameRate.numerator);
        }
    }
    return static_cast<double>(deltaTicks) / 20.0;
}

} // namespace

double effectiveAudioClipDurationSeconds(
    state::editing::model::AudioClip const& clip,
    DecodedAudioAsset const*                asset
) noexcept {
    double const requested = std::isfinite(clip.durationSeconds) ? std::max(0.0, clip.durationSeconds) : 0.0;
    if (!asset || asset->state != AudioLoadState::Ready) {
        return requested;
    }
    double const trimStart = std::isfinite(clip.trimStartSeconds) ? std::max(0.0, clip.trimStartSeconds) : 0.0;
    double const remaining = std::max(0.0, asset->durationSeconds - trimStart);
    if (requested > 0.0) {
        return std::min(requested, remaining);
    }
    return remaining;
}

bool hasPlayableExternalAudio(std::vector<state::editing::model::AudioTrack> const& tracks) noexcept {
    for (auto const& track : tracks) {
        if (!isTrackPlayable(track)) continue;
        for (auto const& clip : track.clips) {
            if (isClipPlayable(clip)) return true;
        }
    }
    return false;
}

bool mixExternalAudioForExportWithLoader(
    exporting::CompiledExportPlan const&                  plan,
    std::vector<state::editing::model::AudioTrack> const& tracks,
    std::filesystem::path const&                          gameAudioSidecarWav,
    std::filesystem::path const&                          outputWavPath,
    AudioAssetLoaderFn const&                             loader,
    std::string&                                          error
) {
    error.clear();
    auto fail = [&](std::string const& message) {
        error = message;
        return false;
    };
    if (!plan.frameCount || plan.settings.frameRate.numerator <= 0 || plan.settings.frameRate.denominator <= 0) {
        return fail("Invalid audio export frame count or rate");
    }

    long double const frameDurLd = static_cast<long double>(plan.settings.frameRate.denominator)
                                 / static_cast<long double>(plan.settings.frameRate.numerator);
    uint16_t const outChannels = plan.settings.audioStereo ? 2 : 1;
    auto const     rounded     = std::round(
        static_cast<long double>(plan.frameCount) * SampleRate * plan.settings.frameRate.denominator
        / plan.settings.frameRate.numerator
    );
    if (rounded < 1 || rounded > (uint64_t{UINT32_MAX} - 36) / sizeof(float) / outChannels) {
        return fail("Mixed WAV duration is empty or exceeds the RIFF size limit");
    }
    size_t const totalSamples = static_cast<size_t>(rounded);
    bool const   hasGame      = !gameAudioSidecarWav.empty();
    if (!hasGame && plan.settings.audio) return fail("Missing required game audio WAV path");
    GameWav game;
    if (hasGame && !game.open(gameAudioSidecarWav, totalSamples)) {
        return fail("Unable to open game WAV or invalid/truncated 48 kHz PCM or float sidecar");
    }

    struct ClipRange {
        state::editing::model::AudioClip const*  clip;
        size_t                                   start;
        double                                   elapsed;
        float                                    gain;
        std::shared_ptr<DecodedAudioAsset const> asset{};
        size_t                                   source{}, end{};
    };
    std::vector<ClipRange> ranges;
    if (!plan.segments.empty()) {
        auto const& firstSeg = plan.segments.front();
        for (auto const& track : tracks) {
            if (!isTrackPlayable(track)) continue;
            for (auto const& clip : track.clips) {
                if (!isClipPlayable(clip)) continue;

                double elapsed = 0.0, startSec = 0.0;
                if (clip.startTick < firstSeg.inTick) {
                    elapsed = computePreStartElapsedSeconds(plan, clip.startTick);
                    // Zero duration means play to EOF, so only an explicit end can rule out overlap here.
                    if (clip.durationSeconds > 0 && clip.durationSeconds <= elapsed) continue;
                } else if (std::none_of(plan.segments.begin(), plan.segments.end(), [&](auto const& seg) {
                               return resolveClipStartInSegment(
                                   plan,
                                   seg,
                                   clip.startTick,
                                   static_cast<double>(frameDurLd),
                                   startSec
                               );
                           })) {
                    continue;
                }
                auto const start = std::round(startSec * SampleRate);
                if (start < totalSamples)
                    ranges.push_back({&clip, static_cast<size_t>(start), elapsed, track.volume * clip.volume});
            }
        }
    }

    // Some containers keep the mix at the original sidecar path. Stage it until the input is closed.
    std::error_code ec;
    bool const      inPlace = hasGame
                      && (gameAudioSidecarWav == outputWavPath
                          || std::filesystem::equivalent(gameAudioSidecarWav, outputWavPath, ec));
    auto               target  = outputWavPath;
    auto               staging = outputWavPath;
    std::vector<float> mixBuffer(BlockFrames * outChannels);
    if (inPlace) {
        staging += ".mix-tmp";
        if (!std::filesystem::create_directory(staging, ec)) return fail("Unable to stage in-place audio mix");
        target = staging / "audio.wav";
    }
    exportcap::WavWriter writer;
    bool const           ready    = writer.open(target, outChannels);
    bool const           created  = writer.isOpen();
    auto                 abortMix = [&](std::string const& message) {
        (void)writer.finalize();
        if (created && std::filesystem::is_regular_file(target, ec)) std::filesystem::remove(target, ec);
        if (inPlace) std::filesystem::remove(staging, ec);
        return fail(message);
    };
    if (!ready) return abortMix("Unable to open mixed WAV for writing");
    for (size_t base = 0; base < totalSamples; base += BlockFrames) {
        size_t const count = std::min(BlockFrames, totalSamples - base);
        mixBuffer.assign(count * outChannels, 0.0f);
        if (hasGame && !game.mix(mixBuffer.data(), count, outChannels)) return abortMix("Game WAV read failed");
        for (auto& range : ranges) {
            if (range.start >= base + count) continue;
            if (!range.asset) {
                auto const& clip = *range.clip;
                try {
                    if (loader) range.asset = loader(clip.filePath);
                } catch (...) {
                    return abortMix("External audio loader failed: " + clip.filePath);
                }
                auto const* asset = range.asset.get();
                if (!asset || asset->state != AudioLoadState::Ready || !asset->frameCount()
                    || asset->pcmInterleaved.size() % 2 || !std::isfinite(asset->durationSeconds)
                    || asset->durationSeconds <= 0) {
                    return abortMix(
                        "Unable to decode external audio: " + clip.filePath + (asset ? " " + asset->errorMessage : "")
                    );
                }
                double const duration = effectiveAudioClipDurationSeconds(clip, asset) - range.elapsed;
                double const trim   = std::isfinite(clip.trimStartSeconds) ? std::max(0.0, clip.trimStartSeconds) : 0.0;
                auto const   source = std::round((trim + range.elapsed) * SampleRate);
                if (duration <= 0 || source >= static_cast<double>(asset->frameCount())) {
                    range.start = totalSamples;
                    range.asset.reset();
                    continue;
                }
                range.source = static_cast<size_t>(source);
                size_t const available =
                    std::min(totalSamples - range.start, asset->pcmInterleaved.size() / 2 - range.source);
                range.end =
                    range.start
                    + static_cast<size_t>(std::min(static_cast<double>(available), std::round(duration * SampleRate)));
            }
            for (size_t i = std::max(base, range.start); i < std::min(base + count, range.end); ++i) {
                auto const* src = range.asset->pcmInterleaved.data() + (range.source + i - range.start) * 2;
                addFrame(
                    mixBuffer.data() + (i - base) * outChannels,
                    outChannels,
                    src[0] * range.gain,
                    src[1] * range.gain
                );
            }
            if (range.end <= base + count) {
                range.start = totalSamples;
                range.asset.reset();
            }
        }
        for (float& s : mixBuffer) s = std::isfinite(s) ? std::clamp(s, -1.0f, 1.0f) : 0.0f;
        if (!writer.append(mixBuffer.data(), mixBuffer.size())) return abortMix("Mixed WAV write failed");
    }
    if (hasGame) {
        game.file.close();
        if (game.file.fail()) return abortMix("Failed to close game WAV");
    }
    if (!writer.finalize()) return abortMix("Mixed WAV finalization failed");
    if (inPlace) {
        std::filesystem::rename(target, outputWavPath, ec);
        if (ec) return abortMix("Failed to replace game WAV with mixed WAV");
        std::filesystem::remove(staging, ec);
    }
    return true;
}

} // namespace playback::audio::external
