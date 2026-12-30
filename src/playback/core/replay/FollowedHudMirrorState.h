#pragma once

#include "playback/core/replay/ReplayActorAnimPolicy.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>

namespace playback::core::replay {

enum class HudItemFingerprintKind : std::uint8_t { Unknown, Air, ValidItem };

struct HudItemFingerprint {
    HudItemFingerprintKind kind{HudItemFingerprintKind::Unknown};
    std::string            bytes{};

    [[nodiscard]] constexpr bool isAir() const noexcept { return kind == HudItemFingerprintKind::Air; }
    [[nodiscard]] constexpr bool isKnown() const noexcept { return kind != HudItemFingerprintKind::Unknown; }

    [[nodiscard]] bool matches(HudItemFingerprint const& other) const noexcept {
        if (!isKnown() || !other.isKnown()) return false;
        if (isAir() || other.isAir()) return isAir() && other.isAir();
        return !bytes.empty() && bytes == other.bytes;
    }
};

[[nodiscard]] inline bool
sameHudItemFingerprint(HudItemFingerprint const& left, HudItemFingerprint const& right) noexcept {
    return left.matches(right);
}

struct HudSlotMirrorState {
    bool               dirty{};
    bool               hasBaseline{};
    HudItemFingerprint baseline{};
    HudItemFingerprint written{};
};

[[nodiscard]] constexpr bool hasRestorableBaseline(HudSlotMirrorState const& state) noexcept {
    return state.hasBaseline && state.baseline.isKnown();
}

enum class HudBaselineCaptureDecision : std::uint8_t {
    KeepExisting,
    CaptureFromLive,
    CaptureFromOverride,
    RejectDirtyMissing,
    RejectUnknownLive,
};

[[nodiscard]] constexpr HudBaselineCaptureDecision evaluateBaselineCapture(
    HudSlotMirrorState const& state,
    HudItemFingerprint const& live,
    bool                      hasOverride,
    bool                      overrideKnown = false
) noexcept {
    if (hasOverride) {
        return overrideKnown ? HudBaselineCaptureDecision::CaptureFromOverride
                             : HudBaselineCaptureDecision::RejectUnknownLive;
    }
    if (hasRestorableBaseline(state)) {
        return HudBaselineCaptureDecision::KeepExisting;
    }
    // Fail-closed: never fabricate an air baseline for a dirty or missing slot.
    if (state.dirty) return HudBaselineCaptureDecision::RejectDirtyMissing;
    if (!live.isKnown()) return HudBaselineCaptureDecision::RejectUnknownLive;
    return HudBaselineCaptureDecision::CaptureFromLive;
}

template <std::size_t N>
[[nodiscard]] constexpr bool canCaptureBaselineArray(
    std::array<HudSlotMirrorState, N> const& slots,
    std::array<HudItemFingerprint, N> const& live,
    int                                      overrideSlot  = -1,
    bool                                     overrideKnown = false
) noexcept {
    for (std::size_t i = 0; i < N; ++i) {
        bool const isOverride = overrideSlot >= 0 && i == static_cast<std::size_t>(overrideSlot);
        auto const decision   = evaluateBaselineCapture(slots[i], live[i], isOverride, overrideKnown);
        if (decision == HudBaselineCaptureDecision::RejectDirtyMissing
            || decision == HudBaselineCaptureDecision::RejectUnknownLive) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] inline bool shouldRefreshBaselineOnExternalChange(
    HudSlotMirrorState const& state, HudItemFingerprint const& live
) noexcept {
    if (!live.isKnown()) return false;
    return !state.dirty || !state.written.matches(live);
}

[[nodiscard]] inline bool shouldWriteSlot(
    HudSlotMirrorState const& state,
    HudItemFingerprint const& live,
    HudItemFingerprint const& target,
    bool                      forceWrite = false
) noexcept {
    if (!target.isKnown()) return false;
    if (forceWrite) return true;
    if (live.isKnown()) return !live.matches(target);
    if (state.dirty) return !state.written.matches(target);
    if (state.hasBaseline) return !state.baseline.matches(target);
    return false;
}

[[nodiscard]] inline bool shouldRestoreSlot(
    HudSlotMirrorState const& state, HudItemFingerprint const& live
) noexcept {
    if (!state.dirty || !hasRestorableBaseline(state)) return false;
    if (live.isKnown() && live.matches(state.baseline)) return false;
    return true;
}

inline bool recordDivertedBaseline(
    HudSlotMirrorState& state, HudItemFingerprint const& live, HudItemFingerprint recordedBaseline
) {
    if (!recordedBaseline.isKnown()) return false;
    if (!state.dirty && live.isKnown()) {
        state.written = live;
    }
    state.baseline    = std::move(recordedBaseline);
    state.hasBaseline = true;
    state.dirty       = true;
    return true;
}

inline void recordSlotWrite(HudSlotMirrorState& state, HudItemFingerprint written) {
    state.written = std::move(written);
    state.dirty   = true;
}

inline void clearSlotDirty(HudSlotMirrorState& state) noexcept {
    state.dirty = false;
    state.written = {};
}

struct HudSelectionMirrorState {
    bool dirty{};
    bool hasBaseline{};
    int  baseline{-1};
    int  written{-1};

    [[nodiscard]] constexpr bool shouldWrite(int live, int target, bool forceWrite = false) const noexcept {
        if (!isValidHotbarSlot(target)) return false;
        return forceWrite || live != target;
    }

    [[nodiscard]] constexpr bool shouldRestore(int live) const noexcept {
        if (!dirty || !hasBaseline || !isValidHotbarSlot(baseline)) return false;
        return live == written && live != baseline;
    }

    constexpr void recordWrite(int live, int target) noexcept {
        if (!dirty && isValidHotbarSlot(live)) {
            baseline    = live;
            hasBaseline = true;
        }
        written = target;
        dirty   = true;
    }

    constexpr bool recordDivertedBaseline(int live, int recordedBaseline) noexcept {
        if (!isValidHotbarSlot(recordedBaseline)) return false;
        if (!dirty && isValidHotbarSlot(live)) {
            written = live;
        }
        baseline    = recordedBaseline;
        hasBaseline = true;
        dirty       = true;
        return true;
    }

    constexpr void clearDirty() noexcept {
        dirty   = false;
        written = -1;
    }

    constexpr void reset() noexcept { *this = {}; }
};

struct FollowedHudMirrorState {
    bool                                             active{};
    bool                                             hotbarMirrored{};
    bool                                             forceWrite{};
    std::size_t                                      diverted{};
    std::array<HudSlotMirrorState, kHotbarSlotCount> hotbar{};
    std::array<HudSlotMirrorState, kArmorSlotCount>  armor{};
    HudSlotMirrorState                               offhand{};
    HudSelectionMirrorState                          selection{};

    [[nodiscard]] constexpr bool anyHotbarDirty() const noexcept {
        for (auto const& slot : hotbar) {
            if (slot.dirty) return true;
        }
        return false;
    }

    [[nodiscard]] constexpr bool anyArmorDirty() const noexcept {
        for (auto const& slot : armor) {
            if (slot.dirty) return true;
        }
        return false;
    }

    [[nodiscard]] constexpr bool anyDirty() const noexcept {
        return anyHotbarDirty() || anyArmorDirty() || offhand.dirty || selection.dirty;
    }

    [[nodiscard]] constexpr bool hasCompleteArmorBaseline() const noexcept {
        for (auto const& slot : armor) {
            if (!hasRestorableBaseline(slot)) return false;
        }
        return true;
    }

    void reset() noexcept { *this = {}; }
};

} // namespace playback::core::replay
