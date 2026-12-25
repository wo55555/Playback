#include "ReplayHudVisibility.h"
#include "playback/exporting/ExportActivity.h"

#include <atomic>
#include <cstdint>

namespace playback::visuals {

namespace {

constexpr uint32_t bit(HudElement element) noexcept { return 1u << static_cast<uint32_t>(element); }

// A replay starts with the followed player's hotbar and entity name tags shown.
constexpr uint32_t DefaultShownMask =
    bit(HudElement::Hotbar) | bit(HudElement::PlayerNameTags) | bit(HudElement::MobNameTags);

std::atomic<uint32_t>              gShownMask{DefaultShownMask};
std::atomic_bool                   gHiddenForExport{false};
std::atomic_bool                   gHudContextActive{false};
std::atomic<ReplayHudContextProbe> gHudContextProbe{nullptr};

} // namespace

void setHudElementShown(HudElement element, bool shown) {
    if (shown) gShownMask.fetch_or(bit(element), std::memory_order_relaxed);
    else gShownMask.fetch_and(~bit(element), std::memory_order_relaxed);
}

bool isHudElementShown(HudElement element) { return (gShownMask.load(std::memory_order_relaxed) & bit(element)) != 0; }

void setHudHiddenForExport(bool hidden) { gHiddenForExport.store(hidden, std::memory_order_release); }

bool isWholeHudHiddenNow() {
    return gHiddenForExport.load(std::memory_order_acquire) && exporting::isExportActivityActive();
}

void setReplayHudContextProbe(ReplayHudContextProbe probe) noexcept {
    gHudContextProbe.store(probe, std::memory_order_release);
}

void setReplayHudContextActive(bool active) noexcept { gHudContextActive.store(active, std::memory_order_release); }

bool isReplayHudContextActive() {
    if (auto const probe = gHudContextProbe.load(std::memory_order_acquire)) {
        return probe();
    }
    return gHudContextActive.load(std::memory_order_acquire);
}

bool isHudElementHiddenNow(HudElement element) {
    if (!isReplayHudContextActive()) return false;
    return !isHudElementShown(element);
}

bool isNameTagHiddenNow(bool isPlayer) noexcept {
    if (!isReplayHudContextActive()) return false;
    return !isHudElementShown(isPlayer ? HudElement::PlayerNameTags : HudElement::MobNameTags);
}

} // namespace playback::visuals
