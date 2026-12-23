#include "playback/core/replay/ReplayPlaybackClock.h"

#include "playback/core/replay/ReplayClock.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace playback::core::replay {

ReplayPlaybackClock::ReplayPlaybackClock(ReplayPlaybackClock&& other) noexcept { *this = std::move(other); }

ReplayPlaybackClock& ReplayPlaybackClock::operator=(ReplayPlaybackClock&& other) noexcept {
    if (this == &other) return *this;
    mPlaybackSpeed.store(other.playbackSpeed(), std::memory_order_relaxed);
    mClipSpeedScale.store(other.clipSpeedScale(), std::memory_order_relaxed);
    mTickAccumulator = other.mTickAccumulator;
    publishPreview(other.readPreview());
    return *this;
}

float ReplayPlaybackClock::effectiveSpeed() const noexcept {
    float const speed = playbackSpeed();
    float const base  = speed > 0.0f ? speed : 1.0f;
    return std::clamp(base * clipSpeedScale(), 0.01f, 32.0f);
}

void ReplayPlaybackClock::setClipSpeedScale(float scale, TimePoint now) noexcept {
    float const next = std::isfinite(scale) ? std::clamp(scale, 0.01f, 32.0f) : 1.0f;
    if (next == clipSpeedScale()) return;
    mClipSpeedScale.store(next, std::memory_order_relaxed);
    updatePreviewSpeed(now);
}

bool ReplayPlaybackClock::adjustPlaybackSpeed(int direction, TimePoint now) noexcept {
    if (direction == 0) return false;
    (void)setPlaybackSpeed(ReplayClock::stepPlaybackSpeed(playbackSpeed(), direction), now);
    return true;
}

bool ReplayPlaybackClock::setPlaybackSpeed(float speed, TimePoint now) noexcept {
    if (!std::isfinite(speed)) return false;
    float const snapped = ReplayClock::snapPlaybackSpeed(speed);
    if (std::abs(snapped - playbackSpeed()) < 0.0001f) return false;
    mPlaybackSpeed.store(snapped, std::memory_order_relaxed);
    mTickAccumulator = 0.0f;
    updatePreviewSpeed(now);
    return true;
}

void ReplayPlaybackClock::publishPreview(PreviewAnchor anchor) noexcept {
    // Replayer serializes writers. Publish the new fraction first so a render callback never waits.
    auto const revision = mPreviewStamp.load(std::memory_order_relaxed).revision;
    mPreviewStamp.store({revision + 1u, anchor.start.partial}, std::memory_order_release);
    mPreviewAt.store(anchor.at, std::memory_order_release);
    mPreviewSpeed.store(anchor.speed, std::memory_order_release);
    mCameraOffset.store(anchor.start.cameraOffset, std::memory_order_release);
    mCameraLimit.store(anchor.cameraLimit, std::memory_order_release);
    mPreviewStamp.store({revision + 2u, anchor.start.partial}, std::memory_order_release);
}

ReplayPlaybackClock::PreviewAnchor ReplayPlaybackClock::readPreview() const noexcept {
    auto const before = mPreviewStamp.load(std::memory_order_acquire);
    auto const at     = mPreviewAt.load(std::memory_order_acquire);
    auto const speed  = mPreviewSpeed.load(std::memory_order_acquire);
    auto const offset = mCameraOffset.load(std::memory_order_acquire);
    auto const limit  = mCameraLimit.load(std::memory_order_acquire);
    auto const after  = mPreviewStamp.load(std::memory_order_acquire);
    // A concurrent publish can only fall back to a bounded fraction, never a mixed time and rate.
    if ((before.revision & 1u) || before.revision != after.revision)
        return {
            {},
            {after.partial, after.partial}
        };
    return {
        at,
        {after.partial, offset},
        speed,
        limit
    };
}

void ReplayPlaybackClock::startPreview(TimePoint now, PreviewProgress start) noexcept {
    float const speed = effectiveSpeed();
    // A slowdown can put the displayed camera ahead of the new horizon. Hold it until playback catches up.
    publishPreview({now, start, speed, std::max(start.cameraOffset, mTickAccumulator + speed)});
}

void ReplayPlaybackClock::updatePreviewSpeed(TimePoint now) noexcept {
    auto const anchor = readPreview();
    if (anchor.speed == 0.0f || effectiveSpeed() == anchor.speed) return;
    now = std::max(now, anchor.at);
    startPreview(now, anchor.sample(now));
}

void ReplayPlaybackClock::reset() noexcept {
    mPlaybackSpeed.store(1.0f, std::memory_order_relaxed);
    mClipSpeedScale.store(1.0f, std::memory_order_relaxed);
    mTickAccumulator = 0.0f;
    publishPreview({});
}

int ReplayPlaybackClock::accumulateClientTick() noexcept {
    float const speed         = effectiveSpeed();
    mTickAccumulator         += speed;
    int const ticksToAdvance  = static_cast<int>(mTickAccumulator);
    mTickAccumulator          -= static_cast<float>(ticksToAdvance);
    // Slow playback can spend several client ticks on one playhead without a markTickAdvanced call.
    if (!ticksToAdvance) {
        auto const start = mCameraOffset.load(std::memory_order_relaxed);
        mCameraLimit.store(std::max(start, mTickAccumulator + speed), std::memory_order_release);
    }
    return ticksToAdvance;
}

bool ReplayPlaybackClock::nextClientTickWillAdvance() const noexcept {
    return mTickAccumulator + effectiveSpeed() >= 1.0f;
}

void ReplayPlaybackClock::resetAccumulator() noexcept {
    mTickAccumulator = 0.0f;
    // A seek to the current world tick can land without a new markTickAdvanced call.
    auto anchor               = readPreview();
    anchor.start.cameraOffset = anchor.cameraLimit = 0.0f;
    publishPreview(anchor);
}

void ReplayPlaybackClock::markTickAdvanced(TimePoint now) noexcept { startPreview(now, {0.0f, mTickAccumulator}); }

void ReplayPlaybackClock::freezePartial(float partial) noexcept {
    publishPreview({
        {},
        {partial, partial}
    });
}

void ReplayPlaybackClock::pause(TimePoint now) noexcept { publishPreview({now, previewProgress(now)}); }

void ReplayPlaybackClock::resume(TimePoint now) noexcept { startPreview(now, readPreview().start); }

ReplayPlaybackClock::PreviewProgress ReplayPlaybackClock::PreviewAnchor::sample(TimePoint now) const noexcept {
    if (speed == 0.0f) return start;
    double const ticks = std::chrono::duration<double>(std::max(now, at) - at).count() * speed * 20.0;
    return {
        static_cast<float>(std::clamp(start.partial + ticks, 0.0, 1.0)),
        std::min(cameraLimit, static_cast<float>(start.cameraOffset + ticks)),
    };
}

ReplayPlaybackClock::PreviewProgress ReplayPlaybackClock::previewProgress(TimePoint now) const noexcept {
    return readPreview().sample(now);
}

float ReplayPlaybackClock::previewPartialTick(TimePoint now) const noexcept { return previewProgress(now).partial; }

std::optional<ReplaySampleTime> ReplayPlaybackClock::cameraSample(int playhead, float partial) noexcept {
    return ReplaySampleTime::fromPreview(std::max(0, playhead), partial);
}

std::optional<ReplaySampleTime> ReplayPlaybackClock::entitySample(int appliedTick, float partial) noexcept {
    if (appliedTick == 0) return std::nullopt;
    return ReplaySampleTime::fromPreview(appliedTick - 1, partial);
}

} // namespace playback::core::replay
