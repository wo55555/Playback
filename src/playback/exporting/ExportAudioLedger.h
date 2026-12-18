#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <span>
#include <vector>

namespace playback::core::exporting {

inline constexpr int64_t kDefaultAudioSampleRate    = 48000;
inline constexpr int     kDefaultAudioBlockFrames   = 512;
inline constexpr int     kDefaultExtraMixesPerFrame = 8;

// Downmix any interleaved input layout to stereo, appending frames * 2 floats to outStereo.
// Channel order follows FMOD: FL FR FC LFE SL SR [BL BR]; LFE is dropped.
void downmixInterleavedToStereo(float const* in, std::size_t frames, int inChannels, std::vector<float>& outStereo);

// Equal-weight stereo-to-mono fold: 0.5f * (L + R). Safe when outMono aliases stereoInterleaved.
void foldStereoToMono(std::span<float const> stereoInterleaved, std::vector<float>& outMono);

enum class AudioFrameTransition : uint8_t {
    FirstFrame,
    HardCut,
    Normal,
    DuplicateIgnored,
};

struct AudioConsumedSlice {
    int64_t  gotSamples{0};
    int64_t  paddedSamples{0};
    uint64_t padTargetTotalSamples{0};
    float    peak{0.0f};
    double   sumSq{0.0};
    int64_t  sqCount{0};
};

// Pure sample-ledger and PCM queue for non-real-time export audio capture.
// Owns the frame-to-sample rounding ledger, pad-debt tracking, frame dedup/transitions, and downmixed stereo PCM queue.
class ExportAudioLedger {
public:
    ExportAudioLedger()                                    = default;
    ExportAudioLedger(ExportAudioLedger const&)            = delete;
    ExportAudioLedger& operator=(ExportAudioLedger const&) = delete;
    ExportAudioLedger(ExportAudioLedger&&)                 = delete;
    ExportAudioLedger& operator=(ExportAudioLedger&&)      = delete;

    void reset(int64_t frameNum, int64_t frameDen, bool stereo, int64_t sampleRate = kDefaultAudioSampleRate) noexcept;

    void pushCapturedBlock(float const* in, std::size_t frames, int inChannels);
    void clearQueuedPcm() noexcept;
    void resetPadDebt() noexcept;
    void resetTimelineAfterFirstFrameFlush() noexcept;

    [[nodiscard]] int64_t queuedFrames() const noexcept;
    [[nodiscard]] int64_t idealSamples(int64_t acceptedFrames) const noexcept;

    // Classify an incoming accepted frame before flushing/committing.
    // On FirstFrame, clears the first-frame flag; caller flushes and calls resetTimelineAfterFirstFrameFlush(),
    // then calls commitFrameAccepted(frameIndex).
    [[nodiscard]] AudioFrameTransition beginFrame(uint64_t frameIndex, bool hardCut) noexcept;
    void                               commitFrameAccepted(uint64_t frameIndex) noexcept;

    [[nodiscard]] int64_t samplesNeededForCurrentFrame() const noexcept;
    [[nodiscard]] bool    needsMoreSamples(int64_t need) const noexcept;

    [[nodiscard]] static int maxExtraMixesFor(
        int64_t need,
        int     blockFrames          = kDefaultAudioBlockFrames,
        int     extraUpdatesPerFrame = kDefaultExtraMixesPerFrame
    ) noexcept;

    // Clear queued PCM and pad debt, advance written samples by max(0, need), and return the new written total
    // (or 0 if need <= 0).
    [[nodiscard]] uint64_t consumeMutedFrame(int64_t need) noexcept;

    // Drop owed pad-debt samples, pop up to need stereo frames, compute stereo level stats, emit stereo or
    // equal-weight mono samples into outSamples, and advance pad debt and written samples.
    [[nodiscard]] AudioConsumedSlice consumeCapturedFrame(int64_t need, std::vector<float>& outSamples);

    [[nodiscard]] uint64_t tailPadTarget() const noexcept;

    [[nodiscard]] int64_t acceptedFrames() const noexcept { return mAcceptedFrames; }
    [[nodiscard]] int64_t writtenSamples() const noexcept { return mWritten; }
    [[nodiscard]] int64_t padDebt() const noexcept { return mPadDebt; }
    [[nodiscard]] bool    isStereo() const noexcept { return mStereo; }
    [[nodiscard]] int64_t frameNum() const noexcept { return mFrameNum; }
    [[nodiscard]] int64_t frameDen() const noexcept { return mFrameDen; }
    [[nodiscard]] int64_t sampleRate() const noexcept { return mSampleRate; }
    [[nodiscard]] float   frameDurationSeconds() const noexcept {
        return static_cast<float>(mFrameDen) / static_cast<float>(mFrameNum);
    }

private:
    mutable std::mutex mPcmMutex;
    std::vector<float> mPcm; // stereo interleaved, captured but not yet consumed

    int64_t  mSampleRate{kDefaultAudioSampleRate};
    int64_t  mFrameNum{60};
    int64_t  mFrameDen{1};
    bool     mStereo{true};
    bool     mFirstFrame{true};
    uint64_t mLastFrameIndex{0};
    int64_t  mAcceptedFrames{0};
    int64_t  mWritten{0};
    int64_t  mPadDebt{0};
};

} // namespace playback::core::exporting
