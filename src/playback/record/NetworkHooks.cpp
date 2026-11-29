#include "RecordHooksInternal.h"
#include "Recorder.h"

#include "playback/game/compat/AbiCompat.h"
#include "playback/generated/SdkExports.h"
#include "playback/packet/PacketLifecycle.h"
#include "playback/ports/PlatformHost.h"
#include "playback/record/ChunkMutationBarrier.h"
#include "playback/replay/ReplaySession.h"
#include "playback/runtime/VtablePatch.h"

#include "ll/api/memory/Hook.h"
#include "ll/api/memory/Memory.h"
#include "ll/api/service/Bedrock.h"
#include "ll/api/service/TargetedBedrock.h"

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

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace playback::record {
using namespace playback::replay;

namespace {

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
    ll::memory::HookPriority::Normal,
    ClientNetworkHandler,
    &ClientNetworkHandler::$handle,
    void,
    NetworkIdentifier const&       source,
    ResourcePacksInfoPacket const& packet
) {
    auto& replaySession = ReplaySession::getInstance();
    if (replaySession.isIsolatingReplayWorld()) {
        auto recordedInfo = replaySession.getReplayResourcePacksInfo();
        if (recordedInfo) {
            origin(source, *recordedInfo);
            return;
        }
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
    auto& replaySession = ReplaySession::getInstance();
    if (replaySession.isIsolatingReplayWorld()) {
        auto recordedStack = replaySession.getReplayResourcePackStack();
        if (recordedStack) {
            origin(source, *recordedStack);
            return;
        }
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
    auto& replaySession = ReplaySession::getInstance();
    if (!replaySession.isIsolatingReplayWorld()) {
        origin(source, packet);
        return;
    }

    // The local world keeps its own StartGame; the recorded block properties are digested afterwards.
    origin(source, packet);
    replaySession.applyRecordedBlockRegistry();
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
    auto& replaySession = ReplaySession::getInstance();
    if (replaySession.isIsolatingReplayWorld()) replaySession.applyRecordedBlockRegistry();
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
    auto server = ll::service::getServerNetworkHandler();
    return server && &callback == static_cast<NetEventCallback const*>(server.as_ptr());
}

void dispatchPacket(
    IPacketHandlerDispatcher const* dispatcher,
    NetworkIdentifier const&        source,
    NetEventCallback&               callback,
    std::shared_ptr<Packet>&        packet
) {
    PacketDispatchFn const original = packetDispatchers().findOriginal(dispatcherVtable(dispatcher));
    if (!original) return;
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
    if (auto& replaySession = ReplaySession::getInstance(); replaySession.isIsolatingReplayWorld()) {
#if !PLAYBACK_SDK_HAS_MC_PACKET_READ_NO_HEADER
        if (packet->getId() == MinecraftPacketIds::CorrectPlayerMovePredictionPacket
            && !replaySession.isInjectingPacket(packet.get())) {
            return;
        }
        if (packet->getId() == MinecraftPacketIds::MovePlayer && replaySession.hasJoinedReplayWorld()
            && !replaySession.isDimensionTransitionPending() && !replaySession.isInjectingPacket(packet.get())) {
            return;
        }
#endif
        // Post-join integrated-server custom runtime packets are dropped so loaded mods cannot alter the replay world,
        // while keeping LeviLamina's own registration handshake intact.
        if (packet->getId() == MinecraftPacketIds::LeviLaminaRuntimePacket
            && !replaySession.isInjectingPacket(packet.get()) && replaySession.hasJoinedReplayWorld()) {
            ensureCustomPayload();
            if (!playback::packet::isLeviLaminaRegisterPacket(payload)) {
                return;
            }
        }
        // The server's own table carries the data-driven item versions and components (icons) that a table rebuilt
        // from the client registry loses. The client builds its registry from the first table only, so during replay
        // the local world's table is swapped for the recorded one.
        if (packet->getId() == MinecraftPacketIds::ItemRegistryPacket
            && !replaySession.isInjectingPacket(packet.get())) {
            if (auto recorded = replaySession.takeRecordedItemRegistry()) {
                std::shared_ptr<Packet> swapped = std::const_pointer_cast<ItemRegistryPacket>(recorded);
                original(dispatcher, source, callback, swapped);
                replaySession.logRecordedItemRegistryApplied(*recorded);
                return;
            }
        }
        original(dispatcher, source, callback, packet);
        return;
    }
    auto const received = packet;
    auto&      recorder = Recorder::getInstance();
    ensureCustomPayload();
    if (received->getId() != MinecraftPacketIds::LeviLaminaRuntimePacket
        || (!playback::packet::isLeviLaminaRegisterPacket(payload)
            && !playback::packet::isIgnoredCustomPacket(payload))) {
        recorder.recordReceivedPacket(*received, payload);
    }
    original(dispatcher, source, callback, packet);
    recorder.recordHandledPacket(*received);
}

// Mods load before the game can create packets, so each dispatcher is wrapped when its first packet is read/created,
// which precedes that packet's dispatch on the same thread.
void wrapDispatcher(IPacketHandlerDispatcher const* dispatcher) {
    if (!dispatcher) return;
    auto const slotIndex = packetDispatchSlot();
    if (!slotIndex) return;
    (void)packetDispatchers().wrap(dispatcherVtable(dispatcher), *slotIndex, &dispatchPacket);
}

void unwrapDispatchers() {
    if (packetDispatchers().empty()) return;
    auto const slotIndex = packetDispatchSlot();
    if (!slotIndex) return;
    packetDispatchers().unwrapAll(*slotIndex, &dispatchPacket);
}

#if PLAYBACK_SDK_HAS_MC_PACKET_READ_NO_HEADER
// Highest priority runs outer to mod packet-read hooks so custom runtime packets get wrapped cleanly.
LL_TYPE_INSTANCE_HOOK(
    PlaybackPacketReadHook,
    ll::memory::HookPriority::Highest,
    Packet,
    &Packet::readNoHeader,
    Bedrock::Result<void>,
    ReadOnlyBinaryStream&        stream,
    cereal::ReflectionCtx const& reflectionCtx,
    SubClientId const&           subId
) {
    wrapDispatcher(mHandler);
    auto const begin  = stream.mReadPointer;
    auto       result = origin(stream, reflectionCtx, subId);
    if (result) {
        gReadPacket.packet = this;
        gReadPacket.bytes.assign(stream.mView.data() + begin, stream.mReadPointer - begin);
    } else {
        gReadPacket.packet = nullptr;
        gReadPacket.bytes.clear();
    }
    return result;
}
#else
// The client reads each received packet through Packet::read(ReadOnlyBinaryStream&, cereal::ReflectionCtx const&),
// then dispatches it on the same thread. `MemberSret` abstracts the `sret` ABI difference between MSVC x64 and
// Itanium/AAPCS64.
using PacketReadSret = playback::game::compat::MemberSret<
    Bedrock::Result<void>,
    Packet,
    ReadOnlyBinaryStream&,
    cereal::ReflectionCtx const&>;
using PacketReadFn = PacketReadSret::FnPtr;

std::optional<size_t> packetReadSlot() {
    static std::optional<size_t> const slot = []() -> std::optional<size_t> {
        auto const index = runtime::resolveVtableIndex(
            static_cast<Bedrock::Result<void> (Packet::*)(ReadOnlyBinaryStream&, cereal::ReflectionCtx const&)>(
                &Packet::read
            )
        );
        if (!index) {
            ports::logError("Unable to resolve Packet::read vtable slot; packet read hook disabled");
            return std::nullopt;
        }
        return index;
    }();
    return slot;
}

// Entries are never erased, so a read already past its lookup can still call its original.
runtime::VtableSlotPatcher<PacketReadFn>& packetReaders() {
    static runtime::VtableSlotPatcher<PacketReadFn> readers;
    return readers;
}

PacketReadSret::ReturnStorage readPacket(
    Packet*                       packet,
    PacketReadSret::Origin const& callOriginal,
    ReadOnlyBinaryStream&         stream,
    cereal::ReflectionCtx const&  reflectionCtx
) {
    PacketReadFn const            original = packetReaders().findOriginal(*reinterpret_cast<void** const*>(packet));
    auto const                    begin    = stream.mReadPointer;
    PacketReadSret::ReturnStorage result   = callOriginal(original, stream, reflectionCtx);
    if (result) {
        gReadPacket.packet = packet;
        gReadPacket.bytes.assign(stream.mView.data() + begin, stream.mReadPointer - begin);
    } else {
        gReadPacket.packet = nullptr;
        gReadPacket.bytes.clear();
    }
    return result;
}

void wrapReader(Packet const& packet) {
    auto const slotIndex = packetReadSlot();
    if (!slotIndex) return;
    (void)packetReaders().wrap(
        *reinterpret_cast<void** const*>(&packet),
        *slotIndex,
        &PacketReadSret::detour<&readPacket>
    );
}

void unwrapReaders() {
    if (packetReaders().empty()) return;
    auto const slotIndex = packetReadSlot();
    if (!slotIndex) return;
    packetReaders().unwrapAll(*slotIndex, &PacketReadSret::detour<&readPacket>);
}

// Highest priority runs outer to mod packet-creation hooks so custom runtime packets get wrapped cleanly.
LL_STATIC_HOOK(
    PlaybackCreatePacketHook,
    ll::memory::HookPriority::Highest,
    &MinecraftPackets::createPacket,
    std::shared_ptr<Packet>,
    MinecraftPacketIds id
) {
    auto packet = origin(id);
    if (packet) {
        wrapDispatcher(packet->mHandler);
        wrapReader(*packet);
    }
    return packet;
}
#endif

} // namespace

bool hookNetwork(bool enable) {
    auto& state = networkHookState();

    auto allInstalled = [&] {
        return state.resourceHandlersInstalled() && state.renderFinalizer && state.packetRead && state.clientWorld
            && state.clientView;
    };
    auto noneInstalled = [&] {
        return state.resourceHandlersRemoved() && !state.renderFinalizer && !state.packetRead && !state.clientWorld
            && !state.clientView;
    };
    auto installAll = [&] {
        bool const coreInstalled =
            detail::installHookFlag<PlaybackResourcePacksInfoHook>(state.resourcePacksInfo)
            && detail::installHookFlag<PlaybackResourcePackStackHook>(state.resourcePackStack)
            && detail::installHookFlag<PlaybackStartGameHook>(state.startGame)
            && detail::installHookFlag<PlaybackRenderFinalizerHook>(state.renderFinalizer)
#if PLAYBACK_SDK_HAS_MC_PACKET_READ_NO_HEADER
            && detail::installHookFlag<PlaybackPacketReadHook>(state.packetRead);
#else
            && detail::installHookFlag<PlaybackCreatePacketHook>(state.packetRead);
#endif
        if (!coreInstalled) return false;
        state.clientWorld = detail::hookClientWorld(true);
        if (!state.clientWorld) return false;
        state.clientView = detail::hookClientView(true);
        return state.clientView;
    };
    auto removeAll = [&] {
        if (detail::hookClientView(false)) state.clientView = false;
        if (detail::hookClientWorld(false)) state.clientWorld = false;
        detail::removeHookFlag<PlaybackRenderFinalizerHook>(state.renderFinalizer);
#if PLAYBACK_SDK_HAS_MC_PACKET_READ_NO_HEADER
        detail::removeHookFlag<PlaybackPacketReadHook>(state.packetRead);
        if (!state.packetRead) unwrapDispatchers();
#else
        detail::removeHookFlag<PlaybackCreatePacketHook>(state.packetRead);
        if (!state.packetRead) {
            unwrapReaders();
            unwrapDispatchers();
        }
#endif
        detail::removeHookFlag<PlaybackStartGameHook>(state.startGame);
        detail::removeHookFlag<PlaybackResourcePackStackHook>(state.resourcePackStack);
        detail::removeHookFlag<PlaybackResourcePacksInfoHook>(state.resourcePacksInfo);
        return noneInstalled();
    };

    if (enable) {
        if (!hookChunkMutationBarrier(true)) {
            ports::logError("Unable to install the chunk mutation barrier hooks");
            return false;
        }
        if (allInstalled()) return true;

        if (!installAll()) {
            bool removed = removeAll();
            if (removed) (void)hookChunkMutationBarrier(false);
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
        return true;
    }

    if (!removeAll()) {
        bool restored = installAll();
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

} // namespace playback::record
