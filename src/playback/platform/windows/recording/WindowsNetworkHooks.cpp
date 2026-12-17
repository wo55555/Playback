#include "WindowsChunkMutationBarrier.h"
#include "WindowsNativeCaptureEvents.h"
#include "WindowsRecordingHooksInternal.h"

#include "playback/core/protocol/PacketIds.h"
#include "playback/packet/PacketLifecycle.h"
#include "playback/platform/windows/game/Services.h"
#include "playback/platform/windows/game/compat/SdkCompat.h"
#include "playback/platform/windows/replay/WindowsReplayHookBridge.h"
#include "playback/platform/windows/runtime/VtablePatch.h"
#include "playback/ports/PlatformHost.h"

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
#include "mc/network/packet/ItemData.h"
#include "mc/network/packet/ItemRegistryPacket.h"
#include "mc/network/packet/ResourcePackStackPacket.h"
#include "mc/network/packet/ResourcePacksInfoPacket.h"
#include "mc/network/packet/StartGamePacket.h"
#include "mc/platform/brstd/function_ref.h"
#include "mc/world/level/block/Block.h"
#include "mc/world/level/block/BlockType.h"
#include "mc/world/level/block/registry/BlockTypeRegistry.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>

namespace playback::platform::windows::recording {
using namespace playback::replay;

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
    bool renderFinalizer{};
    bool packetRead{};
    bool clientWorld{};
    bool clientView{};

    [[nodiscard]] bool resourceHandlersInstalled() const { return resourcePacksInfo && resourcePackStack && startGame; }

    [[nodiscard]] bool resourceHandlersRemoved() const {
        return !resourcePacksInfo && !resourcePackStack && !startGame;
    }
};

NetworkHookState& networkHookState() {
    static NetworkHookState state;
    return state;
}

} // namespace

LL_TYPE_INSTANCE_HOOK(
    PlaybackResourcePacksInfoHook,
    ll::memory::HookPriority::High,
    ClientNetworkHandler,
    &ClientNetworkHandler::$handle,
    void,
    NetworkIdentifier const&       source,
    ResourcePacksInfoPacket const& packet
) {
    if (auto* replayBridge = tryActiveReplayHookBridge(); replayBridge && replayBridge->isIsolatingReplayWorld()) {
        auto recordedInfo = replayBridge->getReplayResourcePacksInfo();
        if (recordedInfo) {
            origin(source, *recordedInfo);
            return;
        }
    }
    origin(source, packet);
}

LL_TYPE_INSTANCE_HOOK(
    PlaybackResourcePackStackHook,
    ll::memory::HookPriority::High,
    ClientNetworkHandler,
    &ClientNetworkHandler::$handle,
    void,
    NetworkIdentifier const&       source,
    ResourcePackStackPacket const& packet
) {
    if (auto* replayBridge = tryActiveReplayHookBridge(); replayBridge && replayBridge->isIsolatingReplayWorld()) {
        auto recordedStack = replayBridge->getReplayResourcePackStack();
        if (recordedStack) {
            origin(source, *recordedStack);
            return;
        }
    }
    origin(source, packet);
}

LL_TYPE_INSTANCE_HOOK(
    PlaybackStartGameHook,
    ll::memory::HookPriority::High,
    LegacyClientNetworkHandler,
    &LegacyClientNetworkHandler::$handle,
    void,
    NetworkIdentifier const& source,
    StartGamePacket const&   packet
) {
    auto* replayBridge = tryActiveReplayHookBridge();
    if (!replayBridge || !replayBridge->isIsolatingReplayWorld()) {
        origin(source, packet);
        return;
    }

    // The local world keeps its own StartGame; the recorded block properties are digested afterwards.
    origin(source, packet);
    replayBridge->applyRecordedBlockRegistry();
}

// Materials are only baked inside this pass, so the recorded blocks must be registered before it runs.
LL_TYPE_INSTANCE_HOOK(
    PlaybackRenderFinalizerHook,
    ll::memory::HookPriority::Normal,
    BlockTypeRegistry,
    &BlockTypeRegistry::finalizeBlockComponentStorageForRendering,
    void,
    brstd::function_ref<void(BlockType&)> finalizer
) {
    if (auto* replayBridge = tryActiveReplayHookBridge(); replayBridge && replayBridge->isIsolatingReplayWorld()) {
        replayBridge->applyRecordedBlockRegistry();
    }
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
            ports::logError(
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
    if (!packet || isIntegratedServer(callback)) {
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
    if (auto* replayBridge = tryActiveReplayHookBridge(); replayBridge && replayBridge->isIsolatingReplayWorld()) {
        auto* replaySession = tryActiveReplaySession();
        // Post-join custom runtime packets are dropped so loaded mods cannot alter the replay world, while the
        // loader's own registration handshake is kept. Its payload is only written when the decision needs it.
        bool const customRuntime = packet->getId() == MinecraftPacketIds::LeviLaminaRuntimePacket;
        bool const injected      = replayBridge->isInjectingPacket(packet.get());
        bool const worldJoined   = replaySession && replaySession->hasJoinedReplayWorld();
        if (customRuntime && !injected && worldJoined && payload.empty()) {
            ensureCustomPayload();
        }
        core::protocol::ReplayPacketIsolationContext context;
        context.replayActive               = true;
        context.worldJoined                = worldJoined;
        context.dimensionTransitionPending = replaySession && replaySession->isDimensionTransitionPending();
        context.injected                   = injected;
        context.customRuntimeRegistration  = customRuntime && playback::packet::isLeviLaminaRegisterPacket(payload);
        context.recordedItemRegistryAvailable =
            packet->getId() == MinecraftPacketIds::ItemRegistryPacket && replayBridge->hasRecordedItemRegistry();
        context.filterMovementPackets       = game::compat::shouldFilterMovePacketsInDispatcher();
        context.dropLocalServerWorldPackets = false;
        if (!gDispatcherCallbacksEnabled.load()) {
            original(dispatcher, source, callback, packet);
            return;
        }
        switch (core::protocol::decideReplayPacketIsolation(context, static_cast<uint16_t>(packet->getId()))) {
        case core::protocol::ReplayPacketIsolation::Drop:
            return;
        case core::protocol::ReplayPacketIsolation::ReplaceWithRecorded:
            // The server's own table carries the data-driven item versions and components (icons) that a table
            // rebuilt from the client registry loses. The client builds its registry from the first table only, so
            // during replay the local world's table is swapped for the recorded one.
            if (auto recorded = replayBridge->takeRecordedItemRegistry()) {
                std::shared_ptr<Packet> swapped = std::const_pointer_cast<ItemRegistryPacket>(recorded);
                original(dispatcher, source, callback, swapped);
                if (gDispatcherCallbacksEnabled.load()) replayBridge->logRecordedItemRegistryApplied(*recorded);
                return;
            }
            break;
        case core::protocol::ReplayPacketIsolation::Forward:
            break;
        }
        if (packet->getId() == MinecraftPacketIds::ChunkRadiusUpdated && !injected
            && gDispatcherCallbacksEnabled.load()) {
            replayBridge->allowServerSubTicks(2);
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
            WindowsNativeCaptureEvents::instance().onReceivedPacket(*received, payload);
        }
    }
    original(dispatcher, source, callback, packet);
    if (gDispatcherCallbacksEnabled.load()) WindowsNativeCaptureEvents::instance().onHandledPacket(*received);
}

// Mods load before the game can create packets, so each dispatcher is wrapped when its first packet is read/created,
// which precedes that packet's dispatch on the same thread.
void wrapDispatcher(IPacketHandlerDispatcher const* dispatcher) {
    if (!dispatcher || !gDispatcherCallbacksEnabled.load() || gDispatcherPatchFailed.load()) return;
    auto const slotIndex = packetDispatchSlot();
    if (slotIndex && packetDispatchers().wrap(dispatcherVtable(dispatcher), *slotIndex, &dispatchPacket)) return;
    if (!gDispatcherPatchFailed.exchange(true)) {
        ports::logError("Unable to patch packet dispatcher; network capture is unhealthy");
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
        if (!restored) ports::logError("Unable to restore all packet dispatcher vtable slots");
    }

    // The patcher's lock is released. A retry can have no wrapped slots but still have calls inside original().
    auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (gActiveDispatcherCalls.load() != 0) {
        if (std::chrono::steady_clock::now() >= deadline) {
            ports::logError("Timed out waiting for active packet dispatcher calls to drain");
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
        return state.resourceHandlersRemoved() && !state.renderFinalizer && !state.packetRead && !state.clientWorld
            && !state.clientView;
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
                                && detail::installHookFlag<PlaybackRenderFinalizerHook>(state.renderFinalizer)
                                && installPacketRead();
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
            ports::logError("Network capture requires teardown before retrying a failed vtable patch");
            return false;
        }
        if (!hookChunkMutationBarrier(true)) {
            bool const removed = rollback();
            ports::logError("Unable to install the chunk mutation barrier hooks (rollback={})", removed);
            return false;
        }

        if (!installAll()) {
            bool const removed = rollback();
            ports::logError(
                "Unable to install replay network hooks (resourceHandlers={}, renderFinalizer={}, packetRead={}, "
                "clientWorld={}, clientView={}, rollback={})",
                state.resourceHandlersInstalled(),
                state.renderFinalizer,
                state.packetRead,
                state.clientWorld,
                state.clientView,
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
        ports::logError(
            "Unable to remove all replay network hooks; runtime restoration={} (resourceHandlers={}, "
            "renderFinalizer={}, packetRead={}, clientWorld={}, clientView={})",
            restored,
            state.resourceHandlersInstalled(),
            state.renderFinalizer,
            state.packetRead,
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
        ports::logError(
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
