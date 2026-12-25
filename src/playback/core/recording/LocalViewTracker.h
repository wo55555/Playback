#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <vector>

namespace playback::core::recording {

// Thread-safe sub-tick local view sampler with curve detection and rate-limited downsampling.
class LocalViewTracker final {
public:
    static constexpr int    kDefaultSampleRate = 20;
    static constexpr size_t kMaxBufferedFrames = 512;
    static constexpr float  kCurveThreshold    = 0.01f;

    struct Sample {
        float fraction{};
        float pitch{};
        float yaw{};
    };

    LocalViewTracker()  = default;
    ~LocalViewTracker() = default;

    LocalViewTracker(LocalViewTracker const&)            = delete;
    LocalViewTracker& operator=(LocalViewTracker const&) = delete;
    LocalViewTracker(LocalViewTracker&&)                 = delete;
    LocalViewTracker& operator=(LocalViewTracker&&)      = delete;

    void configureRate(int samplesPerSecond);

    void recordFrame(float fraction, float pitch, float yaw);

    // The local player is gone for this frame. Keep the buffered frames and the previous
    // sample; only mark the current tick as a gap so its frames are not written.
    void noteMissingPlayerFrame();

    void discardFrames();

    [[nodiscard]] std::vector<Sample> takeTickSamples();
    [[nodiscard]] std::vector<Sample> takeTickSamples(float currentPitch, float currentYaw);

    void clear();

    [[nodiscard]] uint64_t recordedTicks() const noexcept;
    [[nodiscard]] uint64_t recordedSamples() const noexcept;
    [[nodiscard]] int      sampleRate() const noexcept;

private:
    [[nodiscard]] std::vector<Sample> takeTickSamplesImpl(std::optional<Sample> explicitCurrent);

    std::mutex            mMutex;
    std::vector<Sample>   mFrames;
    std::optional<Sample> mPrevious;
    bool                  mGap{false};
    std::atomic<int>      mSampleRate{kDefaultSampleRate};
    std::atomic<uint64_t> mRecordedTicks{0};
    std::atomic<uint64_t> mRecordedSamples{0};
};

} // namespace playback::core::recording
