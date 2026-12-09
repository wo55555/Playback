#include "ReplaySessionInternal.h"

#include "playback/game/Services.h"
#include "playback/visuals/ReplayContainerKeepOpenHook.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/gui/screens/interfaces/ISceneStack.h"
#include "mc/client/network/LegacyClientNetworkHandler.h"
#include "mc/deps/core/utility/ReadOnlyBinaryStream.h"
#include "mc/network/IPacketHandlerDispatcher.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/network/packet/ContainerClosePacket.h"
#include "mc/network/packet/ContainerOpenPacket.h"
#include "mc/network/packet/UpdateEquipPacket.h"
#include "mc/network/packet/UpdateTradePacket.h"
#include "mc/world/ContainerID.h"
#include "mc/world/level/BlockSource.h"
#include "mc/world/level/Level.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace playback::replay {
using namespace detail;

namespace {

bool isReplayPoppableScreen(std::string_view name) {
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

// The replay observer cannot use every container the recorder opened, so some are not previewed.
char const* containerPreviewSkip(Player& observer, ContainerOpenPacket& open, int& blockEntity) {
    using Type     = SharedTypes::Legacy::ContainerType;
    auto const raw = open.mEntityUniqueID.get().rawID;
    // The player inventory screen does not follow the recorded player yet, so it is not previewed.
    if (open.mType == Type::Inventory) return "skip:inventory";
    if (raw != -1 && raw != 0) {
        return observer.getLevel().fetchEntity(open.mEntityUniqueID.get(), false) ? nullptr : "skip:entityMissing";
    }
    auto const kind             = open.mType;
    bool const needsBlockEntity = kind == Type::Container || kind == Type::Furnace || kind == Type::BrewingStand
                               || kind == Type::Dispenser || kind == Type::Dropper || kind == Type::Hopper
                               || kind == Type::BlastFurnace || kind == Type::Smoker;
    if (!needsBlockEntity) return nullptr;
    blockEntity = observer.getDimensionBlockSource().getBlockEntity(open.mPos.get()) ? 1 : 0;
    return blockEntity ? nullptr : "skip:noBlockEntity";
}

} // namespace

namespace detail {

bool isContainerScreenOpener(MinecraftPacketIds packetId) {
    return packetId == MinecraftPacketIds::ContainerOpen || packetId == MinecraftPacketIds::UpdateTrade
        || packetId == MinecraftPacketIds::UpdateEquip;
}

// ContainerClose does not always dismiss a replay screen (player inventory, or a screen whose backing entity/block
// was cleared). Pop only known container, trade, and form screens so user menus are left alone.
void popReplayScreen() {
    auto client = playback::game::clientInstance();
    if (!client) return;
    auto const name = client->getTopScreenName();
    if (!isReplayPoppableScreen(name)) return;
    auto         sceneStackHolder = client->getCurrentSceneStack();
    ISceneStack* sceneStack       = sceneStackHolder.get();
    if (!sceneStack || sceneStack->getScheduledPopCount() > 0) return;
    sceneStack->schedulePopScreenWithExpectedNames(std::vector<std::string>{name});
    getLogger().info("screenPreview pop screen={}", name);
}

} // namespace detail

bool ReplaySession::dispatchUiPacket(std::shared_ptr<Packet> packet) {
    if (!packet || !mNetworkHandler || !packet->mHandler) return false;
    mInjectingPacket.store(packet.get(), std::memory_order_release);
    InjectionReset reset{mInjectingPacket};
    packet->mHandler->handle(mNetworkHandler->mServerGuid.get(), *mNetworkHandler, packet);
    return true;
}

bool ReplaySession::hasPoppableReplayScreenOpen() const {
    auto client = playback::game::clientInstance();
    return client && isReplayPoppableScreen(client->getTopScreenName());
}

bool ReplaySession::ensureReplayScreenClosedForMutation(char const* reason) {
    if (mScreenPreview) closeScreenPreview(reason);
    if (hasPoppableReplayScreenOpen()) {
        popReplayScreen();
        if (mScreenCloseWaitTicks < 20) {
            ++mScreenCloseWaitTicks;
            mWaitingForScreenClose.store(true, std::memory_order_release);
            return false;
        }
        getLogger().warn(
            "Timed out waiting for replay screen to close before {}; proceeding after {} ticks",
            reason,
            mScreenCloseWaitTicks
        );
    }
    mScreenCloseWaitTicks = 0;
    mWaitingForScreenClose.store(false, std::memory_order_release);
    return true;
}

// Container screens and server forms are only previewed for a followed, settled replay; every other case skips.
bool ReplaySession::trackScreenPacket(MinecraftPacketIds packetId, std::string_view payload) {
    bool const isOpener = isContainerScreenOpener(packetId) || packetId == MinecraftPacketIds::ShowModalForm;
    if (!isOpener) {
        int closeId = static_cast<int>(ContainerID::None);
        if (packetId == MinecraftPacketIds::ContainerClose) {
            if (auto packet = MinecraftPackets::createPacket(packetId)) {
                ReadOnlyBinaryStream stream(payload, false);
                if (packet->read(stream) && stream.ensureReadCompleted()) {
                    closeId = static_cast<int>(static_cast<ContainerClosePacket const&>(*packet).mContainerId);
                }
            }
        }
        // ContainerClose leaves a form alone and matches its container ID (unless None); ClientboundCloseScreen closes
        // whichever screen is open.
        auto const closes = [&](MinecraftPacketIds opener, int openId) {
            if (packetId != MinecraftPacketIds::ContainerClose) return true;
            if (!isContainerScreenOpener(opener)) return false;
            return closeId == static_cast<int>(ContainerID::None) || openId == closeId;
        };
        for (auto it = mRecordedScreens.rbegin(); it != mRecordedScreens.rend(); ++it) {
            if (it->openTick > mCurrentTick || !closes(it->packetId, it->id)) continue;
            if (it->closeTick < 0) it->closeTick = mCurrentTick;
            break;
        }
        // A seek records every packet it crosses and decides the screen once, at the landing tick.
        if (mSeekTargetTick < 0 && mScreenPreview && closes(mScreenPreview->packetId, mScreenPreview->id)) {
            closeScreenPreview(packetId == MinecraftPacketIds::ContainerClose ? "recordedClose" : "closeScreen");
            popReplayScreen();
        }
        return true;
    }

    int                     id = 0;
    std::shared_ptr<Packet> decodedPacket;
    if (isContainerScreenOpener(packetId)) {
        decodedPacket = MinecraftPackets::createPacket(packetId);
        if (!decodedPacket) return true;
        ReadOnlyBinaryStream stream(payload, false);
        if (!decodedPacket->read(stream) || !stream.ensureReadCompleted()) return true;
        if (packetId == MinecraftPacketIds::ContainerOpen) {
            auto const& open = static_cast<ContainerOpenPacket const&>(*decodedPacket);
            // The player inventory screen is not previewed and must not enter mRecordedScreens or close active ones.
            if (open.mType == SharedTypes::Legacy::ContainerType::Inventory) return true;
            id = static_cast<int>(open.mContainerId);
        } else if (packetId == MinecraftPacketIds::UpdateTrade) {
            id = static_cast<int>(static_cast<UpdateTradePacket const&>(*decodedPacket).mContainerId);
        } else if (packetId == MinecraftPacketIds::UpdateEquip) {
            id = static_cast<int>(static_cast<UpdateEquipPacket const&>(*decodedPacket).mContainerId);
        }
    }

    if (packetId == MinecraftPacketIds::UpdateTrade) {
        // Trade offer refreshes arrive as additional UpdateTrade packets on the same container ID; update in place
        // instead of creating duplicate intervals or reopening the screen.
        for (auto it = mRecordedScreens.rbegin(); it != mRecordedScreens.rend(); ++it) {
            if (it->packetId == MinecraftPacketIds::UpdateTrade && it->id == id && it->openTick <= mCurrentTick
                && (it->closeTick < 0 || it->closeTick > mCurrentTick)) {
                it->payload = std::string(payload);
                if (mSeekTargetTick < 0) {
                    if (mScreenPreview && mScreenPreview->packetId == MinecraftPacketIds::UpdateTrade
                        && mScreenPreview->id == id) {
                        (void)dispatchUiPacket(std::move(decodedPacket));
                    } else {
                        if (mScreenPreview) {
                            closeScreenPreview("replaced");
                            popReplayScreen();
                        }
                        openScreenPreview(*it);
                    }
                }
                return true;
            }
        }
    }

    // Reads repeat after a backward seek, so an interval is only recorded once.
    RecordedScreen const* screen = nullptr;
    for (auto& record : mRecordedScreens) {
        if (record.closeTick < 0 && record.openTick < mCurrentTick) record.closeTick = mCurrentTick;
        if (record.packetId == packetId && record.id == id && record.openTick == mCurrentTick) screen = &record;
    }
    if (!screen) screen = &mRecordedScreens.emplace_back(packetId, id, mCurrentTick, -1, std::string(payload));

    if (mSeekTargetTick >= 0) return true;
    if (mScreenPreview && !mScreenPreview->shows(*screen)) {
        closeScreenPreview("replaced");
        popReplayScreen();
    }
    openScreenPreview(*screen);
    return true;
}

void ReplaySession::openScreenPreview(RecordedScreen const& screen) {
    auto packet = MinecraftPackets::createPacket(screen.packetId);
    if (!packet) return;
    ReadOnlyBinaryStream stream(screen.payload, false);
    if (!packet->read(stream) || !stream.ensureReadCompleted()) return;

    auto* const open =
        screen.packetId == MinecraftPacketIds::ContainerOpen ? &static_cast<ContainerOpenPacket&>(*packet) : nullptr;
    auto* const trade =
        screen.packetId == MinecraftPacketIds::UpdateTrade ? &static_cast<UpdateTradePacket&>(*packet) : nullptr;
    auto* const equip =
        screen.packetId == MinecraftPacketIds::UpdateEquip ? &static_cast<UpdateEquipPacket&>(*packet) : nullptr;
    bool const container = isContainerScreenOpener(screen.packetId);
    int const  type      = open  ? static_cast<int>(open->mType)
                         : trade ? static_cast<int>(trade->mType)
                         : equip ? static_cast<int>(equip->mType)
                                 : -1;
    auto const entityId  = open  ? open->mEntityUniqueID.get()
                         : trade ? trade->mEntityUniqueID.get()
                         : equip ? equip->mEntityUniqueID.get()
                                 : ActorUniqueID{-1};
    auto const entityRaw = entityId.rawID;
    bool const following = visuals::isReplaySubjectViewDriven() && visuals::isReplaySubjectRecorder();

    char const* action      = "inject";
    int         blockEntity = -1;
    if (!mReplayPlayer || !mReplayWorldJoined || !mNetworkHandler) action = "skip:noWorld";
    else if (!following) action = "skip:notFollowing";
    else if (mSeekTargetTick >= 0 || mIsProcessingSnapshot || mDimensionTransition.pendingSnapshotApply()
             || pendingReplayDimension())
        action = "skip:seeking";
    // The export waits for a menu-free scene while it initializes; finishExportTimelineInitialization reopens it.
    else if (mExportTimelinePhase == ReplayExportTimelinePhase::Initializing) action = "skip:exportInit";
    else if (mScreenPreview) action = "skip:alreadyOpen";
    else if (open) {
        if (auto const skip = containerPreviewSkip(*mReplayPlayer, *open, blockEntity)) action = skip;
    } else if (trade || equip) {
        if (entityRaw != -1 && entityRaw != 0 && !mReplayPlayer->getLevel().fetchEntity(entityId, false)) {
            action = "skip:entityMissing";
        }
    }

    char const* const screenKind = open ? "container" : trade ? "trade" : equip ? "equip" : "form";
    bool const        injecting  = std::string_view(action) == "inject";
    if (injecting || screen.openTick != mLastScreenSkipTick || action != mLastScreenSkipAction) {
        getLogger().info(
            "screenPreview open action={} screen={} id={} type={} entity={} blockEntity={} following={} tick={} "
            "openTick={}",
            action,
            screenKind,
            screen.id,
            type,
            entityRaw,
            blockEntity,
            following,
            mCurrentTick,
            screen.openTick
        );
    }
    if (!injecting) {
        if (std::string_view(action) == "skip:inventory") mTriedScreenOpenTick = screen.openTick;
        mLastScreenSkipTick   = screen.openTick;
        mLastScreenSkipAction = action;
        return;
    }

    mTriedScreenOpenTick = screen.openTick;
    mLastScreenSkipTick  = -1;
    mLastScreenSkipAction.clear();
    mScreenPreview      = ScreenPreview{screen.packetId, screen.id, type, screen.openTick, entityRaw};
    mScreenPreviewTicks = 0;
    if (container) visuals::setReplayContainerKeepOpen(true);
    (void)dispatchUiPacket(std::move(packet));
}

void ReplaySession::closeScreenPreview(char const* reason) {
    if (!mScreenPreview) return;
    auto const preview   = *mScreenPreview;
    bool const container = isContainerScreenOpener(preview.packetId);
    if (container) visuals::setReplayContainerKeepOpen(false);
    char const* const screenKind = preview.packetId == MinecraftPacketIds::ContainerOpen ? "container"
                                 : preview.packetId == MinecraftPacketIds::UpdateTrade   ? "trade"
                                 : preview.packetId == MinecraftPacketIds::UpdateEquip   ? "equip"
                                                                                         : "form";
    getLogger().info(
        "screenPreview close reason={} screen={} id={} type={} openTick={} tick={} keepOpenOverrides={}",
        reason,
        screenKind,
        preview.id,
        preview.type,
        preview.openTick,
        mCurrentTick,
        visuals::replayContainerKeepOpenOverrides()
    );
    if (mReplayPlayer && mReplayWorldJoined && mNetworkHandler) {
        if (!container) {
            if (auto packet = MinecraftPackets::createPacket(MinecraftPacketIds::ClientboundCloseScreen)) {
                (void)dispatchUiPacket(std::move(packet));
            }
        } else if (auto packet = MinecraftPackets::createPacket(MinecraftPacketIds::ContainerClose)) {
            auto& close                 = static_cast<ContainerClosePacket&>(*packet);
            close.mContainerId          = static_cast<ContainerID>(preview.id);
            close.mContainerType        = static_cast<SharedTypes::Legacy::ContainerType>(preview.type);
            close.mServerInitiatedClose = true;
            (void)dispatchUiPacket(std::move(packet));
        }
    }
    mScreenPreview.reset();
    mScreenPreviewTicks = 0;
}

void ReplaySession::updateScreenPreview() {
    bool const following = visuals::isReplaySubjectViewDriven() && visuals::isReplaySubjectRecorder();
    if (!mScreenPreview) {
        // Following the recorder again shows the screen it still has open, tried once per interval.
        if (!following) mTriedScreenOpenTick = -1;
        else if (auto const* wanted = recordedScreenOpenAt(mCurrentTick);
                 wanted && wanted->openTick != mTriedScreenOpenTick && mSeekTargetTick < 0
                 && mRequestedSeekTick.load(std::memory_order_acquire) < 0 && mScreenCloseWaitTicks == 0) {
            openScreenPreview(*wanted);
        }
        return;
    }
    ++mScreenPreviewTicks;
    // A native screen would keep the dimension loading screen from clearing, so it closes before the transition.
    if (!following) closeScreenPreview("followEnded");
    else if (pendingReplayDimension()) closeScreenPreview("dimension");
    else if (mSeekTargetTick < 0 && mScreenPreviewTicks >= 4) {
        if (auto client = playback::game::clientInstance(); client && client->getTopScreenName() == "hud_screen") {
            auto const preview = *mScreenPreview;
            visuals::setReplayContainerKeepOpen(false);
            mScreenPreview.reset();
            mScreenPreviewTicks = 0;
            getLogger().info(
                "screenPreview closed natively id={} type={} openTick={} tick={}",
                preview.id,
                preview.type,
                preview.openTick,
                mCurrentTick
            );
            return;
        }
    }
    if (!mScreenPreview) popReplayScreen();
}

// The landing tick has applied every action before it, so a screen opened earlier and not yet closed is the one to
// show.
ReplaySession::RecordedScreen const* ReplaySession::recordedScreenOpenAt(int tick) const {
    RecordedScreen const* wanted = nullptr;
    for (auto const& record : mRecordedScreens) {
        if (record.openTick < tick && (record.closeTick < 0 || record.closeTick >= tick)) wanted = &record;
    }
    return wanted;
}

void ReplaySession::syncScreenPreviewAfterSeek() {
    auto const* wanted = recordedScreenOpenAt(mCurrentTick);
    if (mScreenPreview && wanted && mScreenPreview->shows(*wanted)) return;
    closeScreenPreview("seek");
    if (wanted) openScreenPreview(*wanted);
    else popReplayScreen();
}

} // namespace playback::replay
