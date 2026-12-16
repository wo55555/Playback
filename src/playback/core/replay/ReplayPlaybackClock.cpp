#include "playback/core/replay/ReplayPlaybackClock.h"

#include "playback/core/replay/ReplayClock.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace playback::core::replay {

ReplayPlaybackClock::ReplayPlaybackClock(ReplayPlaybackClock&& other) noexcept
: mPlaybackSpeed{other.playbackSpeed()},
  mClipSpeedScale{other.clipSpeedScale()},
  mTickAccumulator{other.mTickAccumulator},
  mTickAdvancedAt{other.mTickAdvancedAt.load(std::memory_order_acquire)},
  mFrozenPartial{other.mFrozenPartial.load(std::memory_order_acquire)} {}

ReplayPlaybackClock& ReplayPlaybackClock::operator=(ReplayPlaybackClock&& other) noexcept {
    if (this == &other) return *this;
    mPlaybackSpeed.store(other.playbackSpeed(), std::memory_order_relaxed);
    mClipSpeedScale.store(other.clipSpeedScale(), std::memory_order_relaxed);
    mTickAccumulator = other.mTickAccumulator;
    mTickAdvancedAt.store(other.mTickAdvancedAt.load(std::memory_order_acquire), std::memory_order_release);
    mFrozenPartial.store(other.mFrozenPartial.load(std::memory_order_acquire), std::memory_order_release);
    return *this;
}

float ReplayPlaybackClock::effectiveSpeed() const noexcept {
    float const speed = playbackSpeed();
    float const base  = speed > 0.0f ? speed : 1.0f;
    return std::clamp(base * clipSpeedScale(), 0.01f, 32.0f);
}

void ReplayPlaybackClock::setClipSpeedScale(float scale) noexcept {
    mClipSpeedScale.store(std::isfinite(scale) ? std::clamp(scale, 0.01f, 32.0f) : 1.0f, std::memory_order_relaxed);
}

bool ReplayPlaybackClock::adjustPlaybackSpeed(int direction) noexcept {
    if (direction == 0) return false;
    mPlaybackSpeed.store(ReplayClock::stepPlaybackSpeed(playbackSpeed(), direction), std::memory_order_relaxed);
    mTickAccumulator = 0.0f;
    return true;
}

bool ReplayPlaybackClock::setPlaybackSpeed(float speed) noexcept {
    if (!std::isfinite(speed)) return false;
    float const snapped = ReplayClock::snapPlaybackSpeed(speed);
    if (std::abs(snapped - playbackSpeed()) < 0.0001f) return false;
    mPlaybackSpeed.store(snapped, std::memory_order_relaxed);
    mTickAccumulator = 0.0f;
    return true;
}

void ReplayPlaybackClock::reset() noexcept {
    mPlaybackSpeed.store(1.0f, std::memory_order_relaxed);
    mClipSpeedScale.store(1.0f, std::memory_order_relaxed);
    mTickAccumulator = 0.0f;
    mTickAdvancedAt.store(TimePoint{}, std::memory_order_release);
    mFrozenPartial.store(-1.0f, std::memory_order_release);
}

int ReplayPlaybackClock::accumulateClientTick() noexcept {
    float const speed         = effectiveSpeed();
    mTickAccumulator         += speed;
    int const ticksToAdvance  = static_cast<int>(mTickAccumulator);
    mTickAccumulator         -= static_cast<float>(ticksToAdvance);
    return ticksToAdvance;
}

bool ReplayPlaybackClock::nextClientTickWillAdvance() const noexcept {
    return mTickAccumulator + effectiveSpeed() >= 1.0f;
}

void ReplayPlaybackClock::resetAccumulator() noexcept { mTickAccumulator = 0.0f; }

void ReplayPlaybackClock::markTickAdvanced(TimePoint now) noexcept {
    mTickAdvancedAt.store(now, std::memory_order_release);
    mFrozenPartial.store(-1.0f, std::memory_order_release);
}

void ReplayPlaybackClock::freezePartial(float partial) noexcept {
    mFrozenPartial.store(partial, std::memory_order_release);
}

void ReplayPlaybackClock::pause(TimePoint now) noexcept {
    mFrozenPartial.store(previewPartialTick(now), std::memory_order_release);
}

void ReplayPlaybackClock::resume(TimePoint now) noexcept {
    auto const frozen = mFrozenPartial.exchange(-1.0f, std::memory_order_acq_rel);
    auto const speed  = effectiveSpeed();
    auto const offset = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
        std::chrono::duration<float>(std::max(0.0f, frozen) / (20.0f * speed))
    );
    mTickAdvancedAt.store(now - offset, std::memory_order_release);
}

float ReplayPlaybackClock::previewPartialTick(TimePoint now) const noexcept {
    auto const frozen = mFrozenPartial.load(std::memory_order_acquire);
    if (frozen >= 0.0f) return frozen;

    auto const advancedAt = mTickAdvancedAt.load(std::memory_order_acquire);
    if (advancedAt == TimePoint{}) return 0.0f;

    auto const speed = effectiveSpeed();
    auto const elapsed =
        std::chrono::duration_cast<std::chrono::duration<float>>(now - advancedAt).count(); // injected, not now()
    constexpr float SecondsPerTick = 1.0f / 20.0f;
    return std::clamp(elapsed * speed / SecondsPerTick, 0.0f, 1.0f);
}

std::optional<ReplaySampleTime> ReplayPlaybackClock::cameraSample(int playhead, float partial) noexcept {
    return ReplaySampleTime::fromPreview(std::max(0, playhead), partial);
}

std::optional<ReplaySampleTime> ReplayPlaybackClock::entitySample(int appliedTick, float partial) noexcept {
    if (appliedTick == 0) return std::nullopt;
    return ReplaySampleTime::fromPreview(appliedTick - 1, partial);
}

} // namespace playback::core::replay
