#include "playback/platform/windows/replay/WindowsReplayBackendInternal.h"

#include "playback/core/replay/ReplayEngine.h"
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

#include <atomic>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace playback::platform::windows::replay {
using namespace detail;

namespace {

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
    return core::replay::isContainerScreenOpener(static_cast<uint16_t>(packetId));
}

// ContainerClose does not always dismiss a replay screen (player inventory, or a screen whose backing entity/block
// was cleared). Pop only known container, trade, and form screens so user menus are left alone.
void popReplayScreen() {
    auto client = playback::game::clientInstance();
    if (!client) return;
    auto const name = client->getTopScreenName();
    if (!core::replay::isReplayPoppableScreen(name)) return;
    auto         sceneStackHolder = client->getCurrentSceneStack();
    ISceneStack* sceneStack       = sceneStackHolder.get();
    if (!sceneStack || sceneStack->getScheduledPopCount() > 0) return;
    sceneStack->schedulePopScreenWithExpectedNames(std::vector<std::string>{name});
    getLogger().info("screenPreview pop screen={}", name);
}

} // namespace detail

void WindowsReplayBackend::setMinecraftScreenModel(std::shared_ptr<MinecraftScreenModel> const& screenModel) {
    mScreenModel = screenModel;
}

ports::MutationGateStatus WindowsReplayBackend::prepareMutationForSnapshot() {
    return ensureReplayScreenClosedForMutation("snapshot") ? ports::MutationGateStatus::Ready
                                                           : ports::MutationGateStatus::Wait;
}

ports::MutationGateStatus WindowsReplayBackend::prepareMutationForSeek(int targetTick, bool fastForward) {
    bool const keepOpenForSameScreenFastForward = fastForward && mScreenPreviewState.activeMatchesLanding(targetTick);
    if (keepOpenForSameScreenFastForward) {
        mScreenPreviewState.resetCloseWaitTicks();
        mWaitingForScreenClose.store(false, std::memory_order_release);
        return ports::MutationGateStatus::Ready;
    }
    return ensureReplayScreenClosedForMutation("seek") ? ports::MutationGateStatus::Ready
                                                       : ports::MutationGateStatus::Wait;
}

void WindowsReplayBackend::syncPreviewAfterSeek() { syncScreenPreviewAfterSeek(); }

bool WindowsReplayBackend::dispatchUiPacket(std::shared_ptr<Packet> packet) {
    if (!packet || !mNetworkHandler || !packet->mHandler) return false;
    mInjectingPacket.store(packet.get(), std::memory_order_release);
    InjectionReset reset{mInjectingPacket};
    packet->mHandler->handle(mNetworkHandler->mServerGuid.get(), *mNetworkHandler, packet);
    return true;
}

bool WindowsReplayBackend::hasPoppableReplayScreenOpen() const {
    auto client = playback::game::clientInstance();
    return client && core::replay::isReplayPoppableScreen(client->getTopScreenName());
}

bool WindowsReplayBackend::ensureReplayScreenClosedForMutation(char const* reason) {
    if (mScreenPreviewState.active()) closeScreenPreview(reason);
    if (hasPoppableReplayScreenOpen()) {
        popReplayScreen();
        if (mScreenPreviewState.tryBeginCloseWaitTick()) {
            mWaitingForScreenClose.store(true, std::memory_order_release);
            return false;
        }
        getLogger().warn(
            "Timed out waiting for replay screen to close before {}; proceeding after {} ticks",
            reason,
            mScreenPreviewState.closeWaitTicks()
        );
    }
    mScreenPreviewState.resetCloseWaitTicks();
    mWaitingForScreenClose.store(false, std::memory_order_release);
    return true;
}

// Container screens and server forms are only previewed for a followed, settled replay; every other case skips.
bool WindowsReplayBackend::trackScreenPacket(MinecraftPacketIds packetId, std::string_view payload) {
    auto const rawPacketId = static_cast<uint16_t>(packetId);
    bool const isOpener    = core::replay::isScreenPreviewOpener(rawPacketId);
    int const  currentTick = mEngine ? mEngine->getCurrentTick() : mCurrentTick;
    bool const seeking     = mSeekTargetTick >= 0 || (mEngine && mEngine->activeSeekTarget() >= 0);
    if (!isOpener) {
        std::optional<int> closeId;
        if (packetId == MinecraftPacketIds::ContainerClose) {
            if (auto packet = MinecraftPackets::createPacket(packetId)) {
                ReadOnlyBinaryStream stream(payload, false);
                if (packet->read(stream) && stream.ensureReadCompleted()) {
                    auto const containerId = static_cast<ContainerClosePacket const&>(*packet).mContainerId;
                    if (containerId != ContainerID::None) {
                        closeId = static_cast<int>(containerId);
                    }
                }
            }
        }
        // ContainerClose leaves a form alone and matches its container ID (unless None); ClientboundCloseScreen closes
        // whichever screen is open. A seek records every packet it crosses and decides the screen once, at the landing
        // tick.
        if (mScreenPreviewState.recordClose(rawPacketId, closeId, currentTick, seeking)) {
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

    auto const tracked = mScreenPreviewState.recordOpen(rawPacketId, id, currentTick, payload, seeking);
    if (tracked.shouldDispatchTradeRefresh) {
        (void)dispatchUiPacket(std::move(decodedPacket));
        return true;
    }
    if (tracked.shouldReplaceActive) {
        closeScreenPreview("replaced");
        popReplayScreen();
    }
    if (tracked.shouldOpenNow && tracked.screen) {
        openScreenPreview(*tracked.screen);
    }
    return true;
}

void WindowsReplayBackend::openScreenPreview(core::replay::RecordedScreen const& screen) {
    auto const packetId = static_cast<MinecraftPacketIds>(screen.packetId);
    auto       packet   = MinecraftPackets::createPacket(packetId);
    if (!packet) return;
    ReadOnlyBinaryStream stream(screen.payload, false);
    if (!packet->read(stream) || !stream.ensureReadCompleted()) return;

    auto* const open =
        packetId == MinecraftPacketIds::ContainerOpen ? &static_cast<ContainerOpenPacket&>(*packet) : nullptr;
    auto* const trade =
        packetId == MinecraftPacketIds::UpdateTrade ? &static_cast<UpdateTradePacket&>(*packet) : nullptr;
    auto* const equip =
        packetId == MinecraftPacketIds::UpdateEquip ? &static_cast<UpdateEquipPacket&>(*packet) : nullptr;
    bool const container   = isContainerScreenOpener(packetId);
    int const  type        = open  ? static_cast<int>(open->mType)
                           : trade ? static_cast<int>(trade->mType)
                           : equip ? static_cast<int>(equip->mType)
                                   : -1;
    auto const entityId    = open  ? open->mEntityUniqueID.get()
                           : trade ? trade->mEntityUniqueID.get()
                           : equip ? equip->mEntityUniqueID.get()
                                   : ActorUniqueID{-1};
    auto const entityRaw   = entityId.rawID;
    bool const following   = visuals::isReplaySubjectViewDriven() && visuals::isReplaySubjectRecorder();
    int const  currentTick = mEngine ? mEngine->getCurrentTick() : mCurrentTick;
    bool const seeking = mSeekTargetTick >= 0 || (mEngine && mEngine->activeSeekTarget() >= 0) || mIsProcessingSnapshot
                      || mDimensionTransition.pendingSnapshotApply() || pendingReplayDimension().has_value();
    auto const exportPhase = mEngine ? mEngine->exportPhase() : core::replay::ReplayExportTimelinePhase::Inactive;

    char const* action      = "inject";
    int         blockEntity = -1;
    if (!mReplayPlayer || !mReplayWorldJoined.load(std::memory_order_acquire) || !mNetworkHandler) {
        action = "skip:noWorld";
    } else if (!following) {
        action = "skip:notFollowing";
    } else if (seeking) {
        action = "skip:seeking";
        // The export waits for a menu-free scene while it initializes; onExportInitFinished reopens it.
    } else if (exportPhase == core::replay::ReplayExportTimelinePhase::Initializing) {
        action = "skip:exportInit";
    } else if (mScreenPreviewState.active()) {
        action = "skip:alreadyOpen";
    } else if (open) {
        if (auto const skip = containerPreviewSkip(*mReplayPlayer, *open, blockEntity)) action = skip;
    } else if (trade || equip) {
        if (entityRaw != -1 && entityRaw != 0 && !mReplayPlayer->getLevel().fetchEntity(entityId, false)) {
            action = "skip:entityMissing";
        }
    }

    char const* const screenKind = core::replay::screenPreviewKindName(screen.packetId);
    bool const        injecting  = std::string_view(action) == "inject";
    if (injecting || mScreenPreviewState.shouldLogSkip(screen.openTick, action)) {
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
            currentTick,
            screen.openTick
        );
    }
    if (!injecting) {
        mScreenPreviewState.noteSkipped(screen.openTick, action, std::string_view(action) == "skip:inventory");
        return;
    }

    mScreenPreviewState.setActive(
        core::replay::ActiveScreenPreview{
            .packetId  = screen.packetId,
            .id        = screen.id,
            .type      = type,
            .openTick  = screen.openTick,
            .entityRaw = entityRaw,
        }
    );
    if (container) visuals::setReplayContainerKeepOpen(true);
    (void)dispatchUiPacket(std::move(packet));
}

void WindowsReplayBackend::closeScreenPreview(char const* reason) {
    if (!mScreenPreviewState.active()) return;
    auto const preview     = *mScreenPreviewState.active();
    bool const container   = core::replay::isContainerScreenOpener(preview.packetId);
    int const  currentTick = mEngine ? mEngine->getCurrentTick() : mCurrentTick;
    if (container) visuals::setReplayContainerKeepOpen(false);
    getLogger().info(
        "screenPreview close reason={} screen={} id={} type={} openTick={} tick={} keepOpenOverrides={}",
        reason,
        core::replay::screenPreviewKindName(preview.packetId),
        preview.id,
        preview.type,
        preview.openTick,
        currentTick,
        visuals::replayContainerKeepOpenOverrides()
    );
    if (mReplayPlayer && mReplayWorldJoined.load(std::memory_order_acquire) && mNetworkHandler) {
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
    mScreenPreviewState.clearActive();
}

void WindowsReplayBackend::updateScreenPreview() {
    bool const following   = visuals::isReplaySubjectViewDriven() && visuals::isReplaySubjectRecorder();
    int const  currentTick = mEngine ? mEngine->getCurrentTick() : mCurrentTick;
    bool const seeking     = mSeekTargetTick >= 0 || (mEngine && mEngine->activeSeekTarget() >= 0);
    bool const seekPending = mEngine && mEngine->isSeekPending();
    if (!mScreenPreviewState.active()) {
        // Following the recorder again shows the screen it still has open, tried once per interval.
        if (!following) mScreenPreviewState.resetTriedOpenTick();
        else if (auto const* wanted = recordedScreenOpenAt(currentTick);
                 wanted && wanted->openTick != mScreenPreviewState.triedOpenTick() && !seeking && !seekPending
                 && mScreenPreviewState.closeWaitTicks() == 0) {
            openScreenPreview(*wanted);
        }
        return;
    }
    int const previewTicks = mScreenPreviewState.incrementPreviewTicks();
    // A native screen would keep the dimension loading screen from clearing, so it closes before the transition.
    if (!following) closeScreenPreview("followEnded");
    else if (pendingReplayDimension()) closeScreenPreview("dimension");
    else if (!seeking && previewTicks >= core::replay::ReplayScreenPreviewState::kNativeCloseCheckMinTicks) {
        if (auto client = playback::game::clientInstance(); client && client->getTopScreenName() == "hud_screen") {
            auto const preview = *mScreenPreviewState.active();
            visuals::setReplayContainerKeepOpen(false);
            mScreenPreviewState.clearActive();
            getLogger().info(
                "screenPreview closed natively id={} type={} openTick={} tick={}",
                preview.id,
                preview.type,
                preview.openTick,
                currentTick
            );
            return;
        }
    }
    if (!mScreenPreviewState.active()) popReplayScreen();
}

// The landing tick has applied every action before it, so a screen opened earlier and not yet closed is the one to
// show.
core::replay::RecordedScreen const* WindowsReplayBackend::recordedScreenOpenAt(int tick) const {
    return mScreenPreviewState.recordedScreenOpenAt(tick);
}

void WindowsReplayBackend::syncScreenPreviewAfterSeek() {
    int const   currentTick = mEngine ? mEngine->getCurrentTick() : mCurrentTick;
    auto const* wanted      = recordedScreenOpenAt(currentTick);
    if (mScreenPreviewState.active() && wanted && mScreenPreviewState.active()->shows(*wanted)) return;
    closeScreenPreview("seek");
    if (wanted) openScreenPreview(*wanted);
    else popReplayScreen();
}

} // namespace playback::platform::windows::replay
