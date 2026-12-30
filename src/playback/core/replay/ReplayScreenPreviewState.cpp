#include "playback/core/replay/ReplayScreenPreviewState.h"

#include "playback/core/model/PacketIds.h"
#include "playback/core/protocol/BedrockWireCodec.h"
#include "playback/core/replay/RecordedHudDiversionPolicy.h"
#include "playback/game/caps/SessionCap.h"

#include <algorithm>
#include <array>
#include <utility>

namespace playback::core::replay {
namespace {

std::vector<std::string_view> expectedScreenNames(uint16_t packetId, int type) {
    using namespace protocol::PacketIds;
    if (packetId == ShowModalForm) return {"third_party_server_screen"};
    if (packetId == UpdateEquip) return {"horse_screen"};
    if (packetId == UpdateTrade) return {"trade_screen", "trade2.trade_screen", "trade.trade_screen"};
    if (packetId != ContainerOpen) return {};
    // SharedTypes::Legacy::ContainerType. Unknown types never authorize a native pop.
    switch (type) {
    case 0:
        return {"small_chest_screen", "large_chest_screen", "ender_chest_screen", "barrel_screen", "shulker_box_screen"};
    case 1:  return {"crafting_screen"};
    case 2:  return {"furnace_screen"};
    case 3:  return {"enchanting_screen"};
    case 4:  return {"brewing_stand_screen"};
    case 5:  return {"anvil_screen"};
    case 6:  return {"dispenser_screen"};
    case 7:  return {"dropper_screen"};
    case 8:
    case 11: return {"hopper_screen"};
    case 10:
    case 34: return {"small_chest_screen"};
    case 12: return {"horse_screen"};
    case 13: return {"beacon_screen"};
    case 15: return {"trade_screen", "trade2.trade_screen", "trade.trade_screen"};
    case 24: return {"loom_screen"};
    case 26: return {"grindstone_screen"};
    case 27: return {"blast_furnace_screen"};
    case 28: return {"smoker_screen"};
    case 29: return {"stonecutter_screen"};
    case 30: return {"cartography_screen"};
    case 33: return {"smithing_table_screen"};
    case 36: return {"crafter_screen"};
    default: return {};
    }
}

} // namespace

bool isConfirmedIdleHud(game::SessionState const& top) noexcept {
    return top.inWorld && top.screenName == "hud_screen" && !top.screenOpen && top.scheduledPopCount == 0;
}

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

    RecordedScreen* closed = nullptr;
    for (auto& record : mRecordedScreens) {
        if (record.openTick <= currentTick && closes(record.packetId, record.id)
            && (!closed || record.openTick >= closed->openTick)) closed = &record;
    }
    if (closed && (closed->closeTick < 0 || closed->closeTick > currentTick)) closed->closeTick = currentTick;
    // A previously unseen close can invalidate a preview preserved for an in-place seek.
    return mActive && closes(mActive->packetId, mActive->id) && (!seeking || (closed && mActive->shows(*closed)));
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
    int                   nextOpenTick = -1;
    for (auto& record : mRecordedScreens) {
        if (record.openTick < currentTick && (record.closeTick < 0 || record.closeTick > currentTick)) {
            record.closeTick = currentTick;
        }
        if (record.openTick > currentTick && (nextOpenTick < 0 || record.openTick < nextOpenTick))
            nextOpenTick = record.openTick;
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
                .closeTick = nextOpenTick,
                .payload   = std::string(payload),
            }
        );
    }

    OpenScreenTrackResult result;
    result.screen              = screen;
    result.shouldReplaceActive = mActive && !mActive->shows(*screen) && (!seeking || mActive->openTick <= currentTick);
    result.shouldOpenNow       = !seeking;
    return result;
}

RecordedScreen const* ReplayScreenPreviewState::recordedScreenOpenAt(int tick) const noexcept {
    RecordedScreen const* wanted = nullptr;
    for (auto const& record : mRecordedScreens) {
        if (record.openTick < tick && (record.closeTick < 0 || record.closeTick >= tick)
            && (!wanted || record.openTick >= wanted->openTick)) {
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

void ReplayScreenPreviewState::recordContainerContents(uint16_t packetId, std::string_view payload, int tick) {
    constexpr std::size_t kMaxIntervals       = 64;
    constexpr std::size_t kMaxIntervalPackets = 128;
    constexpr std::size_t kMaxIntervalBytes   = 256 * 1024;
    constexpr std::size_t kMaxTotalPackets    = 256;
    constexpr std::size_t kMaxTotalBytes      = 512 * 1024;
    if ((packetId != kInventoryContentId && packetId != kInventorySlotId) || payload.size() > kMaxIntervalBytes) return;
    auto       remaining = payload;
    auto const id        = protocol::readVarUInt(remaining);
    if (!id || *id > UINT8_MAX || isHudDivertedContainer(static_cast<uint32_t>(*id))) return;

    // The open and its initial contents can arrive in the same tick, before the cursor advances.
    RecordedScreen const* screen = nullptr;
    for (auto const& record : mRecordedScreens) {
        if (record.openTick <= tick && (record.closeTick < 0 || tick < record.closeTick)
            && (!screen || record.openTick >= screen->openTick)) screen = &record;
    }
    if (!screen || !isContainerScreenOpener(screen->packetId) || screen->id != static_cast<int>(*id)) return;

    auto& cache = mContainerContents;
    auto it = std::ranges::find_if(cache, [&](auto const& interval) { return interval.matches(*screen); });
    if (it == cache.end()) {
        cache.push_back({screen->packetId, screen->id, screen->openTick, 0, {}});
    } else {
        std::rotate(it, it + 1, cache.end());
    }
    auto& interval = cache.back();
    auto& packets  = interval.packets;
    if (std::ranges::any_of(packets, [&](auto const& event) {
            return event.tick == tick && event.packetId == packetId && event.payload == payload;
        })) return;
    auto const pos = std::ranges::upper_bound(packets, tick, {}, &ContainerContentPacket::tick);
    packets.insert(pos, ContainerContentPacket{tick, packetId, std::string(payload)});
    interval.bytes += payload.size();

    // Retain older baselines for backward landings while space permits. Under pressure keep
    // the newest baseline and evict the oldest updates first, then whole least-used intervals.
    while (packets.size() > kMaxIntervalPackets || interval.bytes > kMaxIntervalBytes) {
        auto victim = packets.begin();
        if (victim->packetId == kInventoryContentId
            && std::find_if(victim + 1, packets.end(), [](auto const& p) { return p.packetId == kInventoryContentId; })
                == packets.end()) ++victim;
        interval.bytes -= victim->payload.size();
        packets.erase(victim);
    }
    std::size_t bytes = 0, count = 0;
    for (auto const& entry : cache) {
        bytes += entry.bytes;
        count += entry.packets.size();
    }
    while (cache.size() > kMaxIntervals || bytes > kMaxTotalBytes || count > kMaxTotalPackets) {
        bytes -= cache.front().bytes;
        count -= cache.front().packets.size();
        cache.erase(cache.begin());
    }
}

std::span<ContainerContentPacket const>
ReplayScreenPreviewState::containerContentsForInterval(int openTick, int landingTick) const noexcept {
    if (landingTick <= openTick) return {};
    auto const screen = std::find_if(mRecordedScreens.rbegin(), mRecordedScreens.rend(), [&](auto const& record) {
        return record.openTick == openTick && (record.closeTick < 0 || record.closeTick >= landingTick);
    });
    if (screen == mRecordedScreens.rend()) return {};
    for (auto const& interval : mContainerContents) {
        if (!interval.matches(*screen)) continue;
        auto const& packets = interval.packets;
        // Events stamped T take effect when the archive cursor advances to T + 1.
        auto const end = std::ranges::lower_bound(packets, landingTick, {}, &ContainerContentPacket::tick);
        for (auto it = end; it != packets.begin();) {
            if ((--it)->packetId == kInventoryContentId) return {it, end};
        }
        break;
    }
    return {};
}

bool ReplayScreenPreviewState::shouldWaitForChunkLoads(int openTick, Clock::time_point now) {
    if (!mChunkWaitStartedAt || mChunkWaitOpenTick != openTick) {
        mChunkWaitOpenTick  = openTick;
        mChunkWaitStartedAt = now;
        return true;
    }
    return (now - *mChunkWaitStartedAt) < kChunkLoadWaitMax;
}

void ReplayScreenPreviewState::resetChunkLoadWait() noexcept {
    mChunkWaitOpenTick.reset();
    mChunkWaitStartedAt.reset();
}

void ReplayScreenPreviewState::setActive(ActiveScreenPreview preview, Clock::time_point now) {
    if (mClosing) return;
    resetChunkLoadWait();
    preview.nativeOpenObserved  = false;
    preview.openedAt            = now;
    preview.openDeadline        = now + kNativeOpenGraceDuration;
    preview.expectedScreenNames = expectedScreenNames(preview.packetId, preview.type);
    mTriedOpenTick = preview.openTick;
    mLastSkipTick  = -1;
    mLastSkipAction.clear();
    mActive       = std::move(preview);
    mPreviewTicks = 0;
}

void ReplayScreenPreviewState::clearActive() noexcept {
    resetChunkLoadWait();
    mActive.reset();
    mPreviewTicks = 0;
}

PreviewTransition ReplayScreenPreviewState::advanceActive(
    game::SessionState const& top, bool seeking, Clock::time_point now
) noexcept {
    if (!mActive) return PreviewTransition::Unchanged;
    ++mPreviewTicks;
    if (!mActive->nativeOpenObserved) {
        auto const& names = mActive->expectedScreenNames;
        // A pending pop alone can set screenOpen while the HUD is still on top.
        bool const observed = top.screenName.empty() ? top.screenOpen && top.scheduledPopCount <= 0
                                                     : std::ranges::find(names, top.screenName) != names.end();
        if (observed) {
            mActive->nativeOpenObserved = true;
            return PreviewTransition::Observed;
        }
        if (now >= mActive->openDeadline) {
            beginClose();
            return PreviewTransition::TimedOut;
        }
    } else if (!seeking && isConfirmedIdleHud(top)) {
        clearActive();
        return PreviewTransition::Dismissed;
    }
    return PreviewTransition::Unchanged;
}

void ReplayScreenPreviewState::beginClose() noexcept {
    if (!mActive) return;
    resetCloseWaitTicks();
    mClosing = ClosingScreenPreview{
        .packetId            = mActive->packetId,
        .id                  = mActive->id,
        .type                = mActive->type,
        .openTick            = mActive->openTick,
        .expectedScreenNames = std::move(mActive->expectedScreenNames),
        .latePushWatch       = !mActive->nativeOpenObserved,
    };
    clearActive();
}

bool ReplayScreenPreviewState::takeClosePacket() noexcept {
    return mClosing && !std::exchange(mClosing->closePacketSent, true);
}

bool ReplayScreenPreviewState::takeCloseAck(game::SessionState const& top) noexcept {
    // Vanilla can pop the item-stack screen only after the native container manager is gone.
    return mClosing && mClosing->closePacketSent && isContainerScreenOpener(mClosing->packetId)
        && !mClosing->latePushWatch && isConfirmedIdleHud(top) && !std::exchange(mClosing->closeAckSent, true);
}

bool ReplayScreenPreviewState::shouldPopClosingScreen(game::SessionState const& top) noexcept {
    if (!mClosing) return false;
    if (!mClosing->latePushWatch && isConfirmedIdleHud(top)) {
        if (isContainerScreenOpener(mClosing->packetId) && !mClosing->closeAckSent) return false;
        mClosing.reset();
        resetCloseWaitTicks();
        return false;
    }
    if (!waitingForClose()) return false;
    auto const& names = mClosing->expectedScreenNames;
    if (!top.inWorld || std::ranges::find(names, top.screenName) == names.end()) return false;
    mClosing->latePushWatch = false;
    if (top.scheduledPopCount > 0 || mClosing->popAttemptedThisTick || mClosing->popAttempts >= kMaxPopAttempts)
        return false;
    ++mClosing->popAttempts;
    mClosing->popAttemptedThisTick = true;
    return true;
}

bool ReplayScreenPreviewState::blocksMutation(game::SessionState const& top) const noexcept {
    if (!top.screenOpen || !isReplayPoppableScreen(top.screenName)) return false;
    // A matching in-place preview may stay up. Other native menus only authorize waiting.
    if (!mActive) return true;
    auto const& names = mActive->expectedScreenNames;
    return std::ranges::find(names, top.screenName) == names.end();
}

bool ReplayScreenPreviewState::endCloseTick(bool waitForNativeScreen) noexcept {
    if (!mClosing && !waitForNativeScreen) {
        resetCloseWaitTicks();
        return false;
    }
    if (mClosing) mClosing->popAttemptedThisTick = false;
    if (!tryBeginCloseWaitTick() || mCloseWaitTicks < kMaxCloseWaitTicks) return false;
    if (mClosing && isContainerScreenOpener(mClosing->packetId)) {
        // Stop waiting for a late push, but retain the container ID until the HUD confirms the close.
        mClosing->latePushWatch = false;
        return true;
    }
    mClosing.reset();
    // Keep the counter saturated until the menu clears, including repeated gates at a chunk boundary.
    if (!waitForNativeScreen) resetCloseWaitTicks();
    return true;
}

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
    mContainerContents.clear();
    mActive.reset();
    mClosing.reset();
    resetTriedOpenTick();
    mCloseWaitTicks = 0;
    mPreviewTicks   = 0;
    mLastSkipTick   = -1;
    mLastSkipAction.clear();
}

} // namespace playback::core::replay
