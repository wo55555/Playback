#include "ExternalAudioPreview.h"

#include "playback/audio/ExternalAudioCache.h"
#include "playback/audio/ExternalAudioMixer.h"
#include "playback/keyframe/SpeedTimelineEvaluator.h"
#include "playback/ports/PcmAudioOutput.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <vector>

namespace playback::audio::external {

namespace {

constexpr uint32_t kSampleRate             = 48000;
constexpr uint16_t kChannels               = 2;
constexpr uint16_t kBitsPerSample          = 16;
constexpr size_t   kBufferCount            = 4;
constexpr size_t   kFramesPerBuffer        = 960; // 20 ms at 48 kHz
constexpr size_t   kSamplesPerBuffer       = kFramesPerBuffer * kChannels;
constexpr double   kBufferDurationSec      = static_cast<double>(kFramesPerBuffer) / static_cast<double>(kSampleRate);
constexpr double   kClockDriftThresholdSec = 0.08;

bool sameSpeedTrack(state::editing::model::SpeedTrack const& a, state::editing::model::SpeedTrack const& b) noexcept {
    if (a.present != b.present || a.enabled != b.enabled || a.locked != b.locked
        || a.keysByTick.size() != b.keysByTick.size()) {
        return false;
    }
    auto itA = a.keysByTick.begin();
    auto itB = b.keysByTick.begin();
    for (; itA != a.keysByTick.end(); ++itA, ++itB) {
        if (itA->first != itB->first) return false;
        auto const& ka = itA->second;
        auto const& kb = itB->second;
        if (ka.speed != kb.speed || ka.interpolationType != kb.interpolationType || ka.bezierCtrl1.x != kb.bezierCtrl1.x
            || ka.bezierCtrl1.y != kb.bezierCtrl1.y || ka.bezierCtrl2.x != kb.bezierCtrl2.x
            || ka.bezierCtrl2.y != kb.bezierCtrl2.y) {
            return false;
        }
    }
    return true;
}

} // namespace

class ExternalAudioPreview::Impl {
public:
    Impl() : mScratchPcm(kSamplesPerBuffer, 0) {}

    void startup() {
        std::lock_guard lock(mMutex);
        mPreviewShutDown = false;
    }

    void update(
        state::editing::model::EditorStateExt const& project,
        long double                                  replayTick,
        bool                                         playing,
        bool                                         seeking,
        bool                                         exporting,
        float                                        masterVolume,
        bool                                         masterMuted
    ) {
        std::lock_guard lock(mMutex);
        if (mPreviewShutDown) return;
        if (!playing || seeking || exporting || masterMuted || !hasPlayableExternalAudio(project.audioTracks)) {
            stopLocked();
            return;
        }

        if (!ports::hasPcmAudioOutput()) {
            return;
        }
        if (!ensureMapping(project)) {
            return;
        }

        auto& output = ports::pcmAudioOutput();
        if (!ensureDeviceOpen(output)) {
            return;
        }

        output.reclaimCompleted();

        double const nowOutSec     = mMapping->unscaledTicksAt(replayTick) / 20.0;
        size_t const inFlightCount = output.inFlightCount();
        double const approxPlaySec = mNextWriteOutSec - static_cast<double>(inFlightCount) * kBufferDurationSec;

        if (!mStreamAnchored || std::abs(nowOutSec - approxPlaySec) > kClockDriftThresholdSec) {
            output.reset();
            mNextWriteOutSec = nowOutSec;
            mStreamAnchored  = true;
        } else if (inFlightCount == 0 && nowOutSec > mNextWriteOutSec) {
            mNextWriteOutSec = nowOutSec;
        }

        float const safeMasterVol = std::isfinite(masterVolume) ? std::clamp(masterVolume, 0.0f, 2.0f) : 1.0f;
        if (mScratchPcm.size() != kSamplesPerBuffer) {
            mScratchPcm.resize(kSamplesPerBuffer);
        }

        size_t const availableSlots = output.availableSlotCount();
        for (size_t i = 0; i < availableSlots; ++i) {
            fillBufferLocked(project, mNextWriteOutSec, safeMasterVol, mScratchPcm);
            if (!output.submitBuffer(mScratchPcm.data(), mScratchPcm.size())) {
                output.close();
                mStreamAnchored = false;
                return;
            }
            mNextWriteOutSec += kBufferDurationSec;
        }
    }

    void stop() {
        std::lock_guard lock(mMutex);
        if (!mPreviewShutDown) stopLocked();
    }

    void shutdown() {
        std::lock_guard lock(mMutex);
        if (mPreviewShutDown) return;
        mPreviewShutDown = true;
        if (auto* output = ports::tryPcmAudioOutput()) {
            output->close();
        }
        mScratchPcm.clear();
        mMapping.reset();
        mCachedSpeedTrack     = {};
        mCachedTimelapseTrack = {};
        mCachedTotalTicks     = -1;
        mStreamAnchored       = false;
        mNextWriteOutSec      = 0.0;
    }

private:
    void stopLocked() {
        if (auto* output = ports::tryPcmAudioOutput()) {
            if (output->isOpen() && (mStreamAnchored || output->inFlightCount() > 0)) {
                output->reset();
            }
        }
        mStreamAnchored  = false;
        mNextWriteOutSec = 0.0;
    }

    bool ensureMapping(state::editing::model::EditorStateExt const& project) {
        if (!mMapping || mCachedTotalTicks != project.totalTicks
            || !sameSpeedTrack(mCachedSpeedTrack, project.speedTrack)
            || !(mCachedTimelapseTrack == project.timelapseTrack)) {
            mCachedSpeedTrack     = project.speedTrack;
            mCachedTimelapseTrack = project.timelapseTrack;
            mCachedTotalTicks     = project.totalTicks;
            mMapping.emplace(project);
        }
        return mMapping.has_value();
    }

    static bool ensureDeviceOpen(ports::IPcmAudioOutput& output) {
        if (output.isOpen()) return true;

        ports::PcmAudioSpec spec{};
        spec.sampleRate      = kSampleRate;
        spec.channels        = kChannels;
        spec.bitsPerSample   = kBitsPerSample;
        spec.framesPerBuffer = static_cast<uint32_t>(kFramesPerBuffer);
        spec.bufferCount     = static_cast<uint32_t>(kBufferCount);
        return output.open(spec);
    }

    void fillBufferLocked(
        state::editing::model::EditorStateExt const& project,
        double                                       bufStartOutSec,
        float                                        masterVolume,
        std::vector<int16_t>&                        outPcm
    ) {
        std::array<float, kSamplesPerBuffer> mixFloat{};
        double const                         bufEndOutSec = bufStartOutSec + kBufferDurationSec;

        for (auto const& track : project.audioTracks) {
            if (!track.enabled || track.muted || !std::isfinite(track.volume) || track.volume <= 0.0f) continue;
            for (auto const& clip : track.clips) {
                if (clip.muted || !std::isfinite(clip.volume) || clip.volume <= 0.0f || clip.filePath.empty()) {
                    continue;
                }

                auto const asset = getOrRequestAudioAsset(clip.filePath);
                if (!asset || asset->state != AudioLoadState::Ready || asset->frameCount() == 0) {
                    continue;
                }

                double const effectiveDur = effectiveAudioClipDurationSeconds(clip, asset.get());
                if (effectiveDur <= 0.0) continue;

                double const clipStartOutSec =
                    mMapping->unscaledTicksAt(static_cast<long double>(clip.startTick)) / 20.0;
                double const clipEndOutSec = clipStartOutSec + effectiveDur;
                if (clipEndOutSec <= bufStartOutSec || clipStartOutSec >= bufEndOutSec) {
                    continue;
                }

                double const trimStart =
                    std::isfinite(clip.trimStartSeconds) ? std::max(0.0, clip.trimStartSeconds) : 0.0;
                float const gain = track.volume * clip.volume * masterVolume;
                if (!std::isfinite(gain) || gain <= 0.0f) continue;

                for (size_t f = 0; f < kFramesPerBuffer; ++f) {
                    double const sampleOutSec =
                        bufStartOutSec + (static_cast<double>(f) + 0.5) / static_cast<double>(kSampleRate);
                    double const tInClip = sampleOutSec - clipStartOutSec;
                    if (tInClip < 0.0 || tInClip >= effectiveDur) continue;

                    int64_t const srcIdxSigned =
                        std::llround((trimStart + tInClip) * static_cast<double>(DecodedAudioAsset::SampleRate));
                    if (srcIdxSigned < 0) continue;
                    size_t const srcIdx = static_cast<size_t>(srcIdxSigned);
                    if (srcIdx >= asset->frameCount()) continue;

                    mixFloat[f * 2]     += asset->pcmInterleaved[srcIdx * 2] * gain;
                    mixFloat[f * 2 + 1] += asset->pcmInterleaved[srcIdx * 2 + 1] * gain;
                }
            }
        }

        for (size_t i = 0; i < kSamplesPerBuffer; ++i) {
            float const clamped = std::isfinite(mixFloat[i]) ? std::clamp(mixFloat[i], -1.0f, 1.0f) : 0.0f;
            long const  scaled  = std::lround(clamped * 32767.0f);
            outPcm[i]           = static_cast<int16_t>(std::clamp(scaled, -32767L, 32767L));
        }
    }

    std::mutex                                mMutex;
    std::vector<int16_t>                      mScratchPcm;
    bool                                      mPreviewShutDown{false};
    bool                                      mStreamAnchored{false};
    double                                    mNextWriteOutSec{0.0};
    std::optional<keyframe::SpeedTimeMapping> mMapping;
    state::editing::model::SpeedTrack         mCachedSpeedTrack;
    state::editing::model::TimelapseTrack     mCachedTimelapseTrack;
    int                                       mCachedTotalTicks{-1};
};

ExternalAudioPreview::ExternalAudioPreview() : mImpl(std::make_unique<Impl>()) {}

ExternalAudioPreview::~ExternalAudioPreview() { shutdown(); }

ExternalAudioPreview& ExternalAudioPreview::instance() {
    // Explicit shutdown on disable; never lock or close audio ports during static destruction.
    static auto* sInstance = new ExternalAudioPreview();
    return *sInstance;
}

void ExternalAudioPreview::startup() { mImpl->startup(); }

void ExternalAudioPreview::shutdown() { mImpl->shutdown(); }

void ExternalAudioPreview::stop() { mImpl->stop(); }

void ExternalAudioPreview::update(
    state::editing::model::EditorStateExt const& project,
    long double                                  replayTick,
    bool                                         playing,
    bool                                         seeking,
    bool                                         exporting,
    float                                        masterVolume,
    bool                                         masterMuted
) {
    mImpl->update(project, replayTick, playing, seeking, exporting, masterVolume, masterMuted);
}

void updatePreview(
    state::editing::model::EditorStateExt const& project,
    long double                                  replayTick,
    bool                                         playing,
    bool                                         seeking,
    bool                                         exporting,
    float                                        masterVolume,
    bool                                         masterMuted
) {
    ExternalAudioPreview::instance()
        .update(project, replayTick, playing, seeking, exporting, masterVolume, masterMuted);
}

void stopPreview() { ExternalAudioPreview::instance().stop(); }

void startupPreview() { ExternalAudioPreview::instance().startup(); }

void shutdownPreview() { ExternalAudioPreview::instance().shutdown(); }

} // namespace playback::audio::external
