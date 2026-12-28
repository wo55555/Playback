#pragma once
#include "playback/core/events/LifecycleBus.h"
#include "playback/game/System.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>

namespace playback::core::events {

inline void resolveClientCapabilityDependencies(game::CapabilitySnapshot& snapshot) {
    for (game::CapabilityState const* dep : std::array<game::CapabilityState const*, 7>{
             &snapshot.readColumnState,
             &snapshot.serializeItemRegistry,
             &snapshot.installDimensionDefinition,
             &snapshot.registerDimension,
             &snapshot.readDimensionDefinitions,
             &snapshot.inventoryAndHud,
             &snapshot.packetCodec,
         }) {
        if (!dep->available) {
            snapshot.worldSnapshot = *dep;
            break;
        }
    }
    for (game::CapabilityState const* dep : std::array<game::CapabilityState const*, 3>{
             &snapshot.readColumnState,
             &snapshot.columnRetention,
             &snapshot.packetReplay,
         }) {
        if (!dep->available) {
            snapshot.chunkInjection = *dep;
            break;
        }
    }
    snapshot.persistentChunks = snapshot.readColumnState;
    snapshot.offlineRender    = snapshot.exportClock.available ? snapshot.frameCapture : snapshot.exportClock;
    snapshot.asyncExport      = snapshot.offlineRender;
}

class HotPathCapabilityTracker {
public:
    [[nodiscard]] bool has(game::CapBit bit) const noexcept {
        if (mInvalidated.load(std::memory_order_acquire)) return false;
        return game::CapabilityBits{mReadyMask.load(std::memory_order_acquire), 0}.has(bit);
    }

    [[nodiscard]] game::CapabilityBits bits() const noexcept {
        if (mInvalidated.load(std::memory_order_acquire)) return {};
        for (int attempt = 0; attempt < 64; ++attempt) {
            auto const seq = mSeq.load(std::memory_order_acquire);
            if (seq & 1) continue;
            // Observing either new field also makes the writer's odd sequence visible.
            auto const mask = mReadyMask.load(std::memory_order_acquire);
            auto const rev = mRevision.load(std::memory_order_acquire);
            if (mSeq.load(std::memory_order_acquire) == seq) return {mask, rev};
        }
        if (mInvalidated.load(std::memory_order_acquire)) return {};
        std::lock_guard lock(mWriteMutex);
        if (mInvalidated.load(std::memory_order_acquire)) return {};
        return {mReadyMask.load(std::memory_order_relaxed), mRevision.load(std::memory_order_relaxed)};
    }

    [[nodiscard]] std::uint64_t revision() const noexcept {
        if (mInvalidated.load(std::memory_order_acquire)) return 0;
        return mRevision.load(std::memory_order_acquire);
    }

    void invalidate() noexcept { mInvalidated.store(true, std::memory_order_release); }

    bool update(game::CapabilityBits bits) noexcept {
        if (mInvalidated.load(std::memory_order_acquire)) return false;
        std::lock_guard lock(mWriteMutex);
        if (mInvalidated.load(std::memory_order_acquire)) return false;
        if (mInitialized && bits.readyMask == mReadyMask.load(std::memory_order_relaxed)
            && bits.revision == mRevision.load(std::memory_order_relaxed)) {
            return false;
        }
        write(bits);
        mInitialized = true;
        return true;
    }

    bool syncAndPublish(game::CapabilityBits bits, LifecycleBus const& bus, game::CapabilitySnapshot const& snapshot) {
        if (!update(bits)) return false;
        bus.publishCapabilitiesChanged(snapshot);
        return true;
    }

    void reset() noexcept {
        std::lock_guard lock(mWriteMutex);
        write({});
        mInitialized = false;
        mInvalidated.store(false, std::memory_order_release);
    }

private:
    void write(game::CapabilityBits bits) noexcept {
        mSeq.fetch_add(1, std::memory_order_relaxed);
        mReadyMask.store(bits.readyMask, std::memory_order_release);
        mRevision.store(bits.revision, std::memory_order_release);
        mSeq.fetch_add(1, std::memory_order_release);
    }

    mutable std::mutex mWriteMutex;
    std::atomic<bool> mInvalidated{false};
    std::atomic<std::uint64_t> mSeq{0};
    std::atomic<std::uint64_t> mReadyMask{0};
    std::atomic<std::uint64_t> mRevision{0};
    bool mInitialized{false};
};

} // namespace playback::core::events
