#include "playback/core/recording/LocalViewTracker.h"

#include <algorithm>
#include <cmath>
#include <ranges>
#include <utility>

namespace playback::core::recording {

namespace {

[[nodiscard]] int clampSampleRate(int rate) noexcept {
    int const step = (rate + 10) / 20 * 20;
    return step < 20 ? 20 : (step > 120 ? 120 : step);
}

} // namespace

void LocalViewTracker::configureRate(int samplesPerSecond) {
    int const        clamped = clampSampleRate(samplesPerSecond);
    std::scoped_lock lock(mMutex);
    mSampleRate.store(clamped, std::memory_order_release);
    if (clamped <= kDefaultSampleRate) {
        mFrames.clear();
        mGap = true;
    }
}

void LocalViewTracker::recordFrame(float fraction, float pitch, float yaw) {
    std::scoped_lock lock(mMutex);
    if (mSampleRate.load(std::memory_order_acquire) <= kDefaultSampleRate) {
        mFrames.clear();
        mGap = true;
        return;
    }
    if (mFrames.size() >= kMaxBufferedFrames) {
        mGap = true;
        return;
    }
    if (!std::isfinite(fraction) || !std::isfinite(pitch) || !std::isfinite(yaw)) {
        return;
    }
    mFrames.push_back(Sample{fraction, pitch, yaw});
}

void LocalViewTracker::noteMissingPlayerFrame() {
    std::scoped_lock lock(mMutex);
    mGap = true;
}

void LocalViewTracker::discardFrames() {
    std::scoped_lock lock(mMutex);
    mFrames.clear();
    mGap = true;
    mPrevious.reset();
}

std::vector<LocalViewTracker::Sample> LocalViewTracker::takeTickSamples() { return takeTickSamplesImpl(std::nullopt); }

std::vector<LocalViewTracker::Sample> LocalViewTracker::takeTickSamples(float currentPitch, float currentYaw) {
    if (!std::isfinite(currentPitch) || !std::isfinite(currentYaw)) {
        discardFrames();
        return {};
    }
    return takeTickSamplesImpl(Sample{1.0f, currentPitch, currentYaw});
}

std::vector<LocalViewTracker::Sample> LocalViewTracker::takeTickSamplesImpl(std::optional<Sample> explicitCurrent) {
    int const rate = mSampleRate.load(std::memory_order_acquire);
    if (rate <= kDefaultSampleRate) {
        discardFrames();
        return {};
    }

    std::vector<Sample>   frames;
    std::optional<Sample> previous;
    Sample                current;
    bool                  gap = false;
    {
        std::scoped_lock lock(mMutex);
        frames.swap(mFrames);
        gap = std::exchange(mGap, false);
        if (explicitCurrent.has_value()) {
            current = *explicitCurrent;
        } else if (!frames.empty()) {
            current = Sample{1.0f, frames.back().pitch, frames.back().yaw};
        } else {
            mPrevious.reset();
            return {};
        }
        previous = std::exchange(mPrevious, current);
    }

    if (gap || !previous.has_value() || frames.empty()) {
        return {};
    }

    std::erase_if(frames, [](Sample const& frame) { return !(frame.fraction > 0.0f && frame.fraction < 1.0f); });
    if (frames.empty()) {
        return {};
    }

    std::stable_sort(frames.begin(), frames.end(), [](Sample const& a, Sample const& b) {
        return a.fraction < b.fraction;
    });
    frames.erase(
        std::unique(
            frames.begin(),
            frames.end(),
            [](Sample const& a, Sample const& b) { return a.fraction == b.fraction; }
        ),
        frames.end()
    );

    float const yawSpan = std::remainder(current.yaw - previous->yaw, 360.0f);
    bool const  curved  = std::ranges::any_of(frames, [&](Sample const& frame) {
        float const lineYaw   = previous->yaw + yawSpan * frame.fraction;
        float const linePitch = std::lerp(previous->pitch, current.pitch, frame.fraction);
        return std::abs(std::remainder(frame.yaw - lineYaw, 360.0f)) > kCurveThreshold
            || std::abs(frame.pitch - linePitch) > kCurveThreshold;
    });
    if (!curved) {
        return {};
    }

    int const           slots = rate / kDefaultSampleRate;
    std::vector<Sample> picked;
    picked.reserve(static_cast<size_t>(slots - 1));
    for (int slot = 1; slot < slots; ++slot) {
        float const target  = static_cast<float>(slot) / static_cast<float>(slots);
        auto const  nearest = std::ranges::min_element(frames, {}, [&](Sample const& frame) {
            return std::abs(frame.fraction - target);
        });
        if (picked.empty() || picked.back().fraction != nearest->fraction) {
            picked.push_back(*nearest);
        }
    }

    mRecordedTicks.fetch_add(1, std::memory_order_relaxed);
    mRecordedSamples.fetch_add(static_cast<uint64_t>(picked.size()), std::memory_order_relaxed);
    return picked;
}

void LocalViewTracker::clear() {
    std::scoped_lock lock(mMutex);
    mFrames.clear();
    mPrevious.reset();
    mGap = false;
    mRecordedTicks.store(0, std::memory_order_release);
    mRecordedSamples.store(0, std::memory_order_release);
}

uint64_t LocalViewTracker::recordedTicks() const noexcept { return mRecordedTicks.load(std::memory_order_acquire); }

uint64_t LocalViewTracker::recordedSamples() const noexcept { return mRecordedSamples.load(std::memory_order_acquire); }

int LocalViewTracker::sampleRate() const noexcept { return mSampleRate.load(std::memory_order_acquire); }

} // namespace playback::core::recording
