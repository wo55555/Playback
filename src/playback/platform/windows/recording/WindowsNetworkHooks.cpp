#include "WindowsChunkMutationBarrier.h"
#include "WindowsRecordingHooksInternal.h"

#include "playback/core/model/PacketIds.h"
#include "playback/core/protocol/PacketLifecycle.h"
#include "playback/core/model/ReplayWorldSpec.h"
#include "playback/core/replay/SimulationModePolicy.h"
#include "playback/platform/windows/drivers/WorldInternal.h"
#include "playback/platform/windows/game/Services.h"
#include "playback/platform/windows/game/compat/ClientLevelCompat.h"
#include "playback/platform/windows/game/compat/SdkCompat.h"
#include "playback/platform/windows/mc/Context.h"
#include "playback/platform/windows/runtime/VtablePatch.h"
#include "playback/utils/Log.h"

#include "ll/api/memory/Hook.h"
#include "ll/api/memory/Memory.h"

#include "mc/client/network/ClientNetworkHandler.h"
#include "mc/client/network/LegacyClientNetworkHandler.h"
#include "mc/deps/core/utility/BinaryStream.h"
#include "mc/deps/core/utility/ReadOnlyBinaryStream.h"
#include "mc/network/IPacketHandlerDispatcher.h"
#include "mc/network/MinecraftPacketIds.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/network/NetEventCallback.h"
#include "mc/network/NetworkIdentifier.h"
#include "mc/network/Packet.h"
#include "mc/network/ServerNetworkHandler.h"
#include "mc/network/packet/ChangeDimensionPacket.h"
#include "mc/network/packet/ContainerClosePacket.h"
#include "mc/network/packet/ItemData.h"
#include "mc/network/packet/ItemRegistryPacket.h"
#include "mc/network/packet/LevelChunkPacket.h"
#include "mc/network/packet/SubChunkPacket.h"
#include "mc/network/packet/ResourcePackStackPacket.h"
#include "mc/network/packet/ResourcePacksInfoPacket.h"
#include "mc/network/packet/StartGamePacket.h"
#include "mc/network/packet/UpdateBlockPacket.h"
#include "mc/network/packet/UpdateBlockSyncedPacket.h"
#include "mc/network/packet/UpdateSubChunkBlocksPacket.h"
#include "mc/network/packet/UpdateSubChunkNetworkBlockInfo.h"
#include "mc/platform/brstd/function_ref.h"
#include "mc/world/level/BlockPalette.h"
#include "mc/world/level/block/Block.h"
#include "mc/world/level/block/BlockType.h"
#include "mc/world/level/block/registry/BlockTypeRegistry.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>

namespace playback::game::world::internal {
void beginRecordedCustomBlocks(Context&);
}

namespace playback::platform::windows::mc {
// Launch and transition metadata belong to the client thread. During the pack handshake only the
// integrated server may have published its level; once joined, require the live client level.
bool matchesReplayWorld(game::Context& c, bool joined) {
    if (!c.onOwner() || !core::replay::isReplayWorldId(c.launch.levelId)
        || (c.launch.progress != game::NativeProgress::Pending && c.launch.progress != game::NativeProgress::Ready))
        return false;
    if (auto level = game::clientLevel()) return level->getLevelId() == c.launch.levelId;
    if (joined) return false;
    auto server = game::serverLevel();
    return server && server->getLevelId() == c.launch.levelId;
}

core::protocol::ReplayPacketIsolationContext replayIsolationContext(::Packet const& packet, game::SimulationMode const& mode) {
    core::protocol::ReplayPacketIsolationContext result;
    auto& c = game::activeContext();
    result.injected = &packet == game::Context::syntheticPacket;
    if (!mode.isolated || result.injected || !matchesReplayWorld(c, mode.joined)) return result;
    auto const session = game::client::sessionState(c);
    result.replayActive = true;
    result.worldJoined = mode.joined;
    result.filterMovementPackets = !playback::core::replay::isNonSpectatorInteractiveSession(session, mode);
    result.dimensionTransitionPending = session.waitingForDimensionAck;
    result.dropLocalServerWorldPackets = true;
    auto const id = static_cast<uint32_t>(packet.getId());
    if (id == core::protocol::PacketIds::ContainerClose) {
        result.containerCloseIsAck = !static_cast<ContainerClosePacket const&>(packet).mServerInitiatedClose;
    }
    if (id == core::protocol::PacketIds::FullChunkData || id == core::protocol::PacketIds::SubChunkPacket) {
        auto const dimension = id == core::protocol::PacketIds::FullChunkData
            ? static_cast<DimensionType const&>(static_cast<LevelChunkPacket const&>(packet).mDimensionId)
            : static_cast<DimensionType const&>(static_cast<SubChunkPacket const&>(packet).mDimensionType);
        std::lock_guard lock(c.mutex);
        auto const target = core::protocol::replayTransitionChunkTarget(
            c.transition,
            c.session.guard.sessionId,
            mode.dimensionTransitionPending,
            session.waitingForDimensionAck,
            c.transitionTargetSession
        );
        result.transitionChunkAllowed = target.allows(game::compat::dimensionIdValue(dimension));
    }
    return result;
}
} // namespace playback::platform::windows::mc

namespace playback::platform::windows::recording {

namespace internal = playback::game::world::internal;

namespace {

std::atomic<bool> gNetworkHooksInstalled{false};
std::atomic_bool  gDispatcherPatchFailed{false};
std::atomic_bool  gDispatcherCallbacksEnabled{false};
std::atomic_uint  gActiveDispatcherCalls{0};

struct ActiveDispatcherCall {
    ActiveDispatcherCall() noexcept { gActiveDispatcherCalls.fetch_add(1); }
    ~ActiveDispatcherCall() { gActiveDispatcherCalls.fetch_sub(1); }

    ActiveDispatcherCall(ActiveDispatcherCall const&)            = delete;
    ActiveDispatcherCall& operator=(ActiveDispatcherCall const&) = delete;
};

[[nodiscard]] bool packetPatchesHealthy() noexcept {
    return !gDispatcherPatchFailed.load() && game::compat::packetReadPatchesHealthy();
}

struct NetworkHookState {
    bool resourcePacksInfo{};
    bool resourcePackStack{};
    bool startGame{};
    bool packetRead{};
    bool renderFinalizer{};
    bool clientWorld{};
    bool clientView{};
};

NetworkHookState& networkHookState() {
    static NetworkHookState state;
    return state;
}

bool nativeReplayJoin(void const* packet) {
    auto const mode = mc::simulationMode();
    return mode.isolated && !mode.joined && packet != game::Context::syntheticPacket
        && mc::matchesReplayWorld(game::activeContext(), false);
}

// Each launch publishes a fresh immutable pair. Keep only its identity between owner-thread callbacks.
std::weak_ptr<game::ReplayPackPackets const> gHandshakePacks;

void applyStartedBlocks(game::Context& c) {
    if (auto level = game::clientLevel()) {
        auto status = internal::applyRecordedCustomBlocks(c, *level);
        if (auto* e = game::errorOf(status))
            log::error(c, "Replay custom block registration: {}", e->reason);
    }
}

} // namespace

LL_TYPE_INSTANCE_HOOK(
    PlaybackResourcePacksInfoHook,
    ll::memory::HookPriority::Normal,
    ClientNetworkHandler,
    &ClientNetworkHandler::$handle,
    void,
    NetworkIdentifier const&       source,
    ResourcePacksInfoPacket const& packet
) {
    if (nativeReplayJoin(&packet)) {
        auto packs = internal::activeReplayPackPackets(game::activeContext());
        gHandshakePacks = packs;
        if (packs && packs->info && packs->stack) return origin(source, *packs->info);
    }
    origin(source, packet);
}

LL_TYPE_INSTANCE_HOOK(
    PlaybackResourcePackStackHook,
    ll::memory::HookPriority::Normal,
    ClientNetworkHandler,
    &ClientNetworkHandler::$handle,
    void,
    NetworkIdentifier const&       source,
    ResourcePackStackPacket const& packet
) {
    if (nativeReplayJoin(&packet)) {
        auto packs = internal::activeReplayPackPackets(game::activeContext());
        if (packs && packs == gHandshakePacks.lock() && packs->info && packs->stack) return origin(source, *packs->stack);
    }
    origin(source, packet);
}

LL_TYPE_INSTANCE_HOOK(
    PlaybackStartGameHook,
    ll::memory::HookPriority::Normal,
    LegacyClientNetworkHandler,
    &LegacyClientNetworkHandler::$handle,
    void,
    NetworkIdentifier const& source,
    StartGamePacket const&   packet
) {
    auto& c = game::activeContext();
    if (c.onOwner()) c.networkHandler = this;
    if (nativeReplayJoin(&packet)) {
        internal::beginRecordedCustomBlocks(c);
        origin(source, packet);
        applyStartedBlocks(c);
    } else {
        origin(source, packet);
    }
    if (c.onOwner() && &packet != game::Context::syntheticPacket) game::native::refresh(c, true);
}

LL_TYPE_INSTANCE_HOOK(
    PlaybackRenderFinalizerHook,
    ll::memory::HookPriority::Normal,
    BlockTypeRegistry,
    &BlockTypeRegistry::finalizeBlockComponentStorageForRendering,
    void,
    brstd::function_ref<void(BlockType&)> finalizer
) {
    auto const mode = mc::simulationMode();
    if (!mode.isolated || mode.joined || game::Context::syntheticPacket) return origin(finalizer);
    applyStartedBlocks(game::activeContext());
    origin(finalizer);
}

namespace {

// Every packet the client handles passes through its type's dispatcher, so recording there keeps each one once, on the
// tick the client applies it, whichever connection delivered it.
using PacketDispatchFn =
    void (*)(IPacketHandlerDispatcher const*, NetworkIdentifier const&, NetEventCallback&, std::shared_ptr<Packet>&);

std::optional<size_t> packetDispatchSlot() {
    static std::optional<size_t> const slot = []() -> std::optional<size_t> {
        auto const index = runtime::resolveVtableIndex(&IPacketHandlerDispatcher::handle);
        if (!index) {
            log::error(game::activeContext(),
                "Unable to resolve IPacketHandlerDispatcher::handle vtable slot; packet dispatch hook disabled"
            );
            return std::nullopt;
        }
        return index;
    }();
    return slot;
}

// Entries are never erased, so a dispatch already past its lookup can still call its original.
runtime::VtableSlotPatcher<PacketDispatchFn>& packetDispatchers() {
    static runtime::VtableSlotPatcher<PacketDispatchFn> dispatchers;
    return dispatchers;
}

void** dispatcherVtable(IPacketHandlerDispatcher const* dispatcher) {
    return *reinterpret_cast<void** const*>(dispatcher);
}

struct ReadPacket {
    Packet const* packet{};
    std::string   bytes;
};

// A decoded packet cannot always be written back out, so the bytes it was read from are kept until its dispatch,
// which follows on the same thread.
thread_local ReadPacket gReadPacket;

bool isIntegratedServer(NetEventCallback const& callback) {
    auto server = playback::game::serverNetworkHandler();
    return server && &callback == static_cast<NetEventCallback const*>(server.as_ptr());
}

bool makeBlockNetworkIdsPortable(Packet& packet, BlockPalette const& palette) {
    auto const& blocks = *palette.mBlockFromNetworkId;
    auto rewrite = [&](uint& runtimeId) {
        if (runtimeId >= blocks.size()) return false;
        auto const* block = blocks[runtimeId];
        if (!block) return false;
        uint const hash = block->mSerializationIdHashForNetwork;
        if (!hash || hash == runtimeId) return false;
        runtimeId = hash;
        return true;
    };
    switch (packet.getId()) {
    case MinecraftPacketIds::UpdateBlock:
        return rewrite(static_cast<UpdateBlockPacket&>(packet).mRuntimeId);
    case MinecraftPacketIds::UpdateBlockSynced:
        return rewrite(static_cast<UpdateBlockSyncedPacket&>(packet).mRuntimeId);
    case MinecraftPacketIds::UpdateSubChunkBlocks: {
        auto& changed = *static_cast<UpdateSubChunkBlocksPacket&>(packet).mBlocksChanged;
        bool  updated = false;
        for (auto& info : *changed.mStandards) updated |= rewrite(info.mRuntimeId);
        for (auto& info : *changed.mExtras) updated |= rewrite(info.mRuntimeId);
        return updated;
    }
    default:
        return false;
    }
}

void normalizeBlockPayload(MinecraftPacketIds id, std::string& bytes) try {
    auto level = playback::game::clientLevel();
    if (!level || level->blockNetworkIdsAreHashes()) return;

    // Only the recording copy can use hashes while the live level expects palette indices.
    auto                 copy = MinecraftPackets::createPacket(id);
    ReadOnlyBinaryStream input(bytes, false);
    if (!copy || copy->getId() != id || !copy->read(input) || !input.ensureReadCompleted()) {
        log::warn(game::activeContext(), "Unable to decode block update for network ID normalization");
        return;
    }
    if (!makeBlockNetworkIdsPortable(*copy, level->getBlockPalette())) return;
    BinaryStream output;
    copy->write(output);
    if (!output.mBuffer.empty()) bytes = std::move(output.mBuffer);
} catch (std::exception const& e) {
    log::warn(game::activeContext(), "Block network ID normalization failed: {}", e.what());
}

template <class P>
bool observe(P const& packet, std::string& bytes, game::PacketDirection direction) try {
    auto& c = game::activeContext();
    if (&packet == game::Context::syntheticPacket) return false;
    auto const mode = mc::captureMode();
    if (mode == game::PacketCaptureMode::Off) return false;
    bool accepted = false;
    game::PacketView event{};
    event.direction = direction;
    auto const id = packet.getId();
    event.packetId = static_cast<uint32_t>(id);
    if (direction == game::PacketDirection::Outbound) {
        if (mode != game::PacketCaptureMode::ReplayRequests
            || event.packetId != core::protocol::PacketIds::SubChunkRequestPacket) return false;
        if (c.onOwner()) event.replayRequestAccepted = &accepted;
    } else if (mode == game::PacketCaptureMode::ReplayRequests) return false;
    if constexpr (requires { packet.getSerializationMode(); })
        event.serializationMode = static_cast<uint32_t>(packet.getSerializationMode());
    if constexpr (requires { static_cast<uint8_t>(packet.mSenderSubId); })
        event.subClientId = static_cast<uint8_t>(packet.mSenderSubId);
    if (bytes.empty()) {
        BinaryStream stream;
        packet.write(stream);
        bytes = std::move(stream.mBuffer);
    }
    if (id == MinecraftPacketIds::UpdateBlock || id == MinecraftPacketIds::UpdateBlockSynced
        || id == MinecraftPacketIds::UpdateSubChunkBlocks) {
        normalizeBlockPayload(id, bytes);
    } else if (id == MinecraftPacketIds::ChangeDimension) {
        auto const& change = static_cast<ChangeDimensionPacket const&>(packet);
        game::native::emit(c, &game::Events::dimensionPending, game::compat::dimensionIdValue(*change.mDimensionId));
    }
    event.payload = bytes;
    game::native::dispatchPacket(c, event, &packet);
    return accepted;
} catch (std::exception const& e) {
    log::warn(game::activeContext(), "Packet observation failed: {}", e.what());
    return false;
}

void dispatchPacket(
    IPacketHandlerDispatcher const* dispatcher,
    NetworkIdentifier const&        source,
    NetEventCallback&               callback,
    std::shared_ptr<Packet>&        packet
) {
    ActiveDispatcherCall   activeCall;
    PacketDispatchFn const original = packetDispatchers().findOriginal(dispatcherVtable(dispatcher));
    if (!original) return;
    if (!gDispatcherCallbacksEnabled.load()) {
        original(dispatcher, source, callback, packet);
        return;
    }
    std::string payload;
    if (packet && gReadPacket.packet == packet.get()) payload = std::move(gReadPacket.bytes);
    gReadPacket.packet = nullptr;
    if (!packet) return original(dispatcher, source, callback, packet);
    if (isIntegratedServer(callback)) {
        bool const accepted = observe(*packet, payload, game::PacketDirection::Outbound);
        constexpr auto requestId = core::protocol::PacketIds::SubChunkRequestPacket;
        if (packet.get() != game::Context::syntheticPacket && static_cast<uint32_t>(packet->getId()) == requestId) {
            // The integrated server can dispatch on a different thread. Only the client owner can verify the launch.
            auto& c = game::activeContext();
            core::protocol::ReplayOutboundContext context;
            {
                std::lock_guard lock(c.mutex);
                context.replayActive               = c.simulation.isolated;
                context.worldJoined                = c.simulation.joined;
                context.dimensionTransitionPending = c.simulation.dimensionTransitionPending;
                context.waitingForDimensionAck     = c.session.waitingForDimensionAck;
            }
            context.matchesReplayWorld = context.replayActive && context.worldJoined && c.onOwner()
                                      && mc::matchesReplayWorld(c, context.worldJoined);
            if (accepted) context.delivery = core::protocol::ReplayRequestDelivery::ServedByReplay;
            if (core::protocol::shouldDropClientToServerPacketDuringReplay(requestId, context)) return;
        }
        original(dispatcher, source, callback, packet);
        return;
    }
    auto ensureCustomPayload = [&] {
        if (packet->getId() == MinecraftPacketIds::LeviLaminaRuntimePacket && payload.empty()) {
            BinaryStream stream;
            packet->write(stream);
            payload = std::move(stream.mBuffer);
        }
    };
    if (auto mode = mc::simulationMode(); mode.isolated) {
        // Post-join custom runtime packets are dropped so loaded mods cannot alter the replay world, while the
        // loader's own registration handshake is kept. Its payload is only written when the decision needs it.
        bool const customRuntime = packet->getId() == MinecraftPacketIds::LeviLaminaRuntimePacket;
        bool const injected      = packet.get() == game::Context::syntheticPacket;
        bool const worldJoined   = mode.joined;
        if (customRuntime && !injected && worldJoined && payload.empty()) {
            ensureCustomPayload();
        }
        auto&      ctx          = game::activeContext();
        auto context = mc::replayIsolationContext(*packet, mode);
        if (!context.replayActive) return original(dispatcher, source, callback, packet);
        context.customRuntimeRegistration  = customRuntime && playback::packet::isLeviLaminaRegisterPacket(payload);
        context.filterMovementPackets &= game::compat::shouldFilterMovePacketsInDispatcher();
        context.recordedItemRegistryAvailable = internal::hasRecordedItemRegistry(ctx);
        if (!gDispatcherCallbacksEnabled.load()) {
            original(dispatcher, source, callback, packet);
            return;
        }
        auto const id = static_cast<uint32_t>(packet->getId());
        using core::protocol::ReplayPacketIsolation;
        auto const decision = id <= UINT16_MAX
            ? core::protocol::decideReplayPacketIsolation(context, static_cast<uint16_t>(id))
            : ReplayPacketIsolation::Forward;
        if (decision == ReplayPacketIsolation::Drop) return;
        if (decision == ReplayPacketIsolation::ReplaceWithRecorded) {
            if (auto claimed = internal::claimPendingItemRegistry(ctx)) {
                std::shared_ptr<Packet> replacement;
                try {
                    replacement = internal::decodePendingItemRegistry(*claimed);
                    if (!replacement) internal::restorePendingItemRegistry(ctx, std::move(*claimed));
                } catch (std::exception const& e) {
                    log::warn(ctx, "Recorded item registry decode failed: {}", e.what());
                }
                // Keep native dispatch outside the decode catch: a throwing handler must never run twice.
                if (replacement) return original(dispatcher, source, callback, replacement);
            }
        }
        original(dispatcher, source, callback, packet);
        return;
    }
    auto const received = packet;
    ensureCustomPayload();
    if (received->getId() != MinecraftPacketIds::LeviLaminaRuntimePacket
        || (!playback::packet::isLeviLaminaRegisterPacket(payload)
            && !playback::packet::isIgnoredCustomPacket(payload))) {
        if (gDispatcherCallbacksEnabled.load()) {
            observe(*received, payload, game::PacketDirection::Inbound);
        }
    }
    original(dispatcher, source, callback, packet);
}

// Mods load before the game can create packets, so each dispatcher is wrapped when its first packet is read/created,
// which precedes that packet's dispatch on the same thread.
void wrapDispatcher(IPacketHandlerDispatcher const* dispatcher) {
    if (!dispatcher || !gDispatcherCallbacksEnabled.load() || gDispatcherPatchFailed.load()) return;
    auto const slotIndex = packetDispatchSlot();
    if (slotIndex && packetDispatchers().wrap(dispatcherVtable(dispatcher), *slotIndex, &dispatchPacket)) return;
    if (!gDispatcherPatchFailed.exchange(true)) {
        log::error(game::activeContext(), "Unable to patch packet dispatcher; network capture is unhealthy");
    }
}

[[nodiscard]] bool unwrapDispatchers() {
    // A failed reader drain leaves teardown pending even if no dispatcher slots are wrapped.
    if (networkHookState().packetRead) return false;
    // Packet-read hooks have stopped publishing new wraps. Keep originals available even on a failed restore.
    bool restored = true;
    if (!packetDispatchers().empty()) {
        auto const slotIndex = packetDispatchSlot();
        restored             = slotIndex && packetDispatchers().unwrapAll(*slotIndex, &dispatchPacket);
        if (!restored) log::error(game::activeContext(), "Unable to restore all packet dispatcher vtable slots");
    }

    // The patcher's lock is released. A retry can have no wrapped slots but still have calls inside original().
    auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (gActiveDispatcherCalls.load() != 0) {
        if (std::chrono::steady_clock::now() >= deadline) {
            log::error(game::activeContext(), "Timed out waiting for active packet dispatcher calls to drain");
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return restored;
}

void onCapturedPacketRead(Packet const* packet, char const* data, size_t size, bool ok) {
    if (!gDispatcherCallbacksEnabled.load()) return;
    if (ok) {
        gReadPacket.packet = packet;
        gReadPacket.bytes.assign(data, size);
    } else {
        gReadPacket.packet = nullptr;
        gReadPacket.bytes.clear();
    }
}

constexpr game::compat::PacketReadHooksCallbacks kPacketReadCallbacks{
    &wrapDispatcher,
    &onCapturedPacketRead,
};

} // namespace

bool detail::isNetworkHooksInstalled() noexcept {
    return gNetworkHooksInstalled.load(std::memory_order_acquire) && packetPatchesHealthy();
}

bool hookNetwork(bool enable) {
    static std::mutex lifecycleMutex;
    std::scoped_lock  lock(lifecycleMutex);

    auto& state = networkHookState();

    auto noneInstalled = [&] {
        return !state.resourcePacksInfo && !state.resourcePackStack && !state.startGame && !state.packetRead
            && !state.renderFinalizer && !state.clientWorld && !state.clientView;
    };
    auto installPacketRead = [&] {
        gDispatcherCallbacksEnabled.store(true);
        if (!state.packetRead) state.packetRead = game::compat::hookPacketReadCapture(true, kPacketReadCallbacks);
        return state.packetRead;
    };
    auto installAll = [&] {
        if (!packetDispatchSlot() || !packetPatchesHealthy()) return false;
        bool const coreInstalled = detail::installHookFlag<PlaybackResourcePacksInfoHook>(state.resourcePacksInfo)
                                && detail::installHookFlag<PlaybackResourcePackStackHook>(state.resourcePackStack)
                                && detail::installHookFlag<PlaybackStartGameHook>(state.startGame)
                                && installPacketRead()
                                && detail::installHookFlag<PlaybackRenderFinalizerHook>(state.renderFinalizer);
        if (!coreInstalled) return false;
        state.clientWorld = detail::hookClientWorld(true);
        if (!state.clientWorld) return false;
        state.clientView = detail::hookClientView(true);
        return state.clientView && packetPatchesHealthy();
    };
    auto removeAll = [&] {
        gDispatcherCallbacksEnabled.store(false);
        state.clientView  = !detail::hookClientView(false);
        state.clientWorld = !detail::hookClientWorld(false);
        detail::removeHookFlag<PlaybackRenderFinalizerHook>(state.renderFinalizer);
        // An eager failure can leave a source hook or reader slots even if enable returned false.
        state.packetRead              = !game::compat::hookPacketReadCapture(false, kPacketReadCallbacks);
        bool const dispatchersRemoved = unwrapDispatchers();
        gDispatcherPatchFailed.store(!dispatchersRemoved);
        detail::removeHookFlag<PlaybackStartGameHook>(state.startGame);
        detail::removeHookFlag<PlaybackResourcePackStackHook>(state.resourcePackStack);
        detail::removeHookFlag<PlaybackResourcePacksInfoHook>(state.resourcePacksInfo);
        return dispatchersRemoved && noneInstalled();
    };

    auto rollback = [&] {
        bool const networkRemoved = removeAll();
        bool const barrierRemoved = hookChunkMutationBarrier(false);
        return networkRemoved && barrierRemoved;
    };

    if (enable) {
        if (detail::isNetworkHooksInstalled()) return true;
        if (!packetPatchesHealthy()) {
            log::error(game::activeContext(), "Network capture requires teardown before retrying a failed vtable patch");
            return false;
        }
        if (!hookChunkMutationBarrier(true)) {
            bool const removed = rollback();
            log::error(game::activeContext(), "Unable to install the chunk mutation barrier hooks (rollback={})", removed);
            return false;
        }

        if (!installAll()) {
            auto const installed = state;
            bool const removed = rollback();
            log::error(game::activeContext(),
                "Unable to install replay network hooks (packsInfo={}, packStack={}, startGame={}, packetRead={}, renderFinalizer={}, "
                "clientWorld={}, clientView={}, rollback={})",
                installed.resourcePacksInfo,
                installed.resourcePackStack,
                installed.startGame,
                installed.packetRead,
                installed.renderFinalizer,
                installed.clientWorld,
                installed.clientView,
                removed
            );
            return false;
        }
        gNetworkHooksInstalled.store(true, std::memory_order_release);
        return true;
    }

    bool const wasInstalled = gNetworkHooksInstalled.exchange(false, std::memory_order_acq_rel);
    if (!wasInstalled) return rollback();
    if (!removeAll()) {
        bool const restored = packetPatchesHealthy() && installAll();
        if (!restored && packetPatchesHealthy()) rollback();
        gNetworkHooksInstalled.store(restored, std::memory_order_release);
        log::error(game::activeContext(),
            "Unable to remove all replay network hooks; runtime restoration={} (packsInfo={}, packStack={}, "
            "startGame={}, packetRead={}, renderFinalizer={}, clientWorld={}, clientView={})",
            restored,
            state.resourcePacksInfo,
            state.resourcePackStack,
            state.startGame,
            state.packetRead,
            state.renderFinalizer,
            state.clientWorld,
            state.clientView
        );
        return false;
    }

    if (!hookChunkMutationBarrier(false)) {
        bool barrierRestored = hookChunkMutationBarrier(true);
        bool networkRestored = barrierRestored && installAll();
        if (!networkRestored) rollback();
        gNetworkHooksInstalled.store(networkRestored, std::memory_order_release);
        log::error(game::activeContext(),
            "Unable to remove all chunk mutation barrier hooks; runtime restoration={} (barrier={}, network={})",
            barrierRestored && networkRestored,
            barrierRestored,
            networkRestored
        );
        return false;
    }
    return true;
}

} // namespace playback::platform::windows::recording
