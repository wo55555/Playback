#include "playback/core/replay/ReplayScreenPreviewState.h"

#include "playback/core/protocol/PacketIds.h"

#include <algorithm>
#include <array>

namespace playback::core::replay {

bool isReplayPoppableScreen(std::string_view name) noexcept {
    constexpr std::array<std::string_view, 28> kScreens{
        "inventory_screen",     "crafting_screen",       "trade_screen",       "trade2.trade_screen",
        "trade.trade_screen",   "horse_screen",          "small_chest_screen", "large_chest_screen",
        "ender_chest_screen",   "shulker_box_screen",    "barrel_screen",      "furnace_screen",
        "blast_furnace_screen", "smoker_screen",         "dispenser_screen",   "dropper_screen",
        "hopper_screen",        "brewing_stand_screen",  "beacon_screen",      "anvil_screen",
        "enchanting_screen",    "loom_screen",           "cartography_screen", "grindstone_screen",
        "stonecutter_screen",   "smithing_table_screen", "crafter_screen",     "third_party_server_screen",
    };
    return std::find(kScreens.begin(), kScreens.end(), name) != kScreens.end();
}

bool isContainerScreenOpener(uint16_t packetId) noexcept {
    return packetId == protocol::PacketIds::ContainerOpen || packetId == protocol::PacketIds::UpdateTrade
        || packetId == protocol::PacketIds::UpdateEquip;
}

bool isScreenPreviewOpener(uint16_t packetId) noexcept {
    return isContainerScreenOpener(packetId) || packetId == protocol::PacketIds::ShowModalForm;
}

bool isScreenPreviewCloser(uint16_t packetId) noexcept {
    return packetId == protocol::PacketIds::ContainerClose || packetId == protocol::PacketIds::ClientboundCloseScreen;
}

bool isScreenPreviewPacket(uint16_t packetId) noexcept {
    return isScreenPreviewOpener(packetId) || isScreenPreviewCloser(packetId);
}

char const* screenPreviewKindName(uint16_t packetId) noexcept {
    switch (packetId) {
    case protocol::PacketIds::ContainerOpen:
        return "container";
    case protocol::PacketIds::UpdateTrade:
        return "trade";
    case protocol::PacketIds::UpdateEquip:
        return "equip";
    default:
        return "form";
    }
}

bool ReplayScreenPreviewState::recordClose(
    uint16_t           packetId,
    std::optional<int> closeContainerId,
    int                currentTick,
    bool               seeking
) noexcept {
    auto const closes = [&](uint16_t opener, int openId) noexcept {
        if (packetId != protocol::PacketIds::ContainerClose) {
            return true;
        }
        if (!isContainerScreenOpener(opener)) {
            return false;
        }
        return !closeContainerId.has_value() || *closeContainerId == -1 || openId == *closeContainerId;
    };

    for (auto it = mRecordedScreens.rbegin(); it != mRecordedScreens.rend(); ++it) {
        if (it->openTick > currentTick || !closes(it->packetId, it->id)) {
            continue;
        }
        if (it->closeTick < 0) {
            it->closeTick = currentTick;
        }
        break;
    }

    return !seeking && mActive.has_value() && closes(mActive->packetId, mActive->id);
}

OpenScreenTrackResult ReplayScreenPreviewState::recordOpen(
    uint16_t         packetId,
    int              id,
    int              currentTick,
    std::string_view payload,
    bool             seeking
) {
    if (packetId == protocol::PacketIds::UpdateTrade) {
        // Trade offer refreshes arrive as additional UpdateTrade packets on the same container ID; update in place
        // instead of creating duplicate intervals or reopening the screen.
        for (auto it = mRecordedScreens.rbegin(); it != mRecordedScreens.rend(); ++it) {
            if (it->packetId == protocol::PacketIds::UpdateTrade && it->id == id && it->openTick <= currentTick
                && (it->closeTick < 0 || it->closeTick > currentTick)) {
                it->payload = std::string(payload);
                OpenScreenTrackResult result;
                result.screen              = &*it;
                result.updatedTradeInPlace = true;
                if (!seeking) {
                    if (mActive && mActive->packetId == protocol::PacketIds::UpdateTrade && mActive->id == id) {
                        result.shouldDispatchTradeRefresh = true;
                    } else {
                        result.shouldReplaceActive = mActive.has_value();
                        result.shouldOpenNow       = true;
                    }
                }
                return result;
            }
        }
    }

    // Reads repeat after a backward seek, so an interval is only recorded once.
    RecordedScreen const* screen = nullptr;
    for (auto& record : mRecordedScreens) {
        if (record.closeTick < 0 && record.openTick < currentTick) {
            record.closeTick = currentTick;
        }
        if (record.packetId == packetId && record.id == id && record.openTick == currentTick) {
            screen = &record;
        }
    }
    if (!screen) {
        screen = &mRecordedScreens.emplace_back(
            RecordedScreen{
                .packetId  = packetId,
                .id        = id,
                .openTick  = currentTick,
                .closeTick = -1,
                .payload   = std::string(payload),
            }
        );
    }

    OpenScreenTrackResult result;
    result.screen = screen;
    if (!seeking) {
        result.shouldReplaceActive = mActive.has_value() && !mActive->shows(*screen);
        result.shouldOpenNow       = true;
    }
    return result;
}

RecordedScreen const* ReplayScreenPreviewState::recordedScreenOpenAt(int tick) const noexcept {
    RecordedScreen const* wanted = nullptr;
    for (auto const& record : mRecordedScreens) {
        if (record.openTick < tick && (record.closeTick < 0 || record.closeTick >= tick)) {
            wanted = &record;
        }
    }
    return wanted;
}

bool ReplayScreenPreviewState::activeMatchesLanding(int tick) const noexcept {
    auto const* landing = recordedScreenOpenAt(tick);
    return mActive.has_value() && landing != nullptr && mActive->shows(*landing);
}

bool ReplayScreenPreviewState::shouldCloseForRemovedActor(int64_t entityRaw) const noexcept {
    return mActive.has_value() && mActive->entityRaw != -1 && mActive->entityRaw == entityRaw;
}

void ReplayScreenPreviewState::setActive(ActiveScreenPreview preview) noexcept {
    mTriedOpenTick = preview.openTick;
    mLastSkipTick  = -1;
    mLastSkipAction.clear();
    mActive       = preview;
    mPreviewTicks = 0;
}

void ReplayScreenPreviewState::clearActive() noexcept {
    mActive.reset();
    mPreviewTicks = 0;
}

int ReplayScreenPreviewState::incrementPreviewTicks() noexcept { return ++mPreviewTicks; }

bool ReplayScreenPreviewState::shouldLogSkip(int openTick, std::string_view action) const noexcept {
    return openTick != mLastSkipTick || action != mLastSkipAction;
}

void ReplayScreenPreviewState::noteSkipped(int openTick, std::string_view action, bool markTried) {
    if (markTried) {
        mTriedOpenTick = openTick;
    }
    mLastSkipTick   = openTick;
    mLastSkipAction = std::string(action);
}

bool ReplayScreenPreviewState::tryBeginCloseWaitTick() noexcept {
    if (mCloseWaitTicks < kMaxCloseWaitTicks) {
        ++mCloseWaitTicks;
        return true;
    }
    return false;
}

void ReplayScreenPreviewState::reset() noexcept {
    mRecordedScreens.clear();
    mActive.reset();
    mTriedOpenTick  = -1;
    mCloseWaitTicks = 0;
    mPreviewTicks   = 0;
    mLastSkipTick   = -1;
    mLastSkipAction.clear();
}

} // namespace playback::core::replay
