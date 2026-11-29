#include "Recorder.h"

#include "playback/game/compat/AbiCompat.h"
#include "playback/generated/SdkExports.h"
#include "playback/packet/PacketLifecycle.h"
#include "playback/ports/PlatformHost.h"
#include "playback/record/ChunkMutationBarrier.h"
#include "playback/replay/ReplaySession.h"

#include "ll/api/memory/Hook.h"
#include "ll/api/memory/Memory.h"
#include "ll/api/service/Bedrock.h"
#include "ll/api/service/TargetedBedrock.h"

#include "mc/client/network/ClientNetworkHandler.h"
#include "mc/client/network/LegacyClientNetworkHandler.h"
#include "mc/client/renderer/game/GameRenderer.h"
#include "mc/client/renderer/game/LevelRendererPlayer.h"
#include "mc/deps/core/utility/ReadOnlyBinaryStream.h"
#include "mc/network/IPacketHandlerDispatcher.h"
#include "mc/network/MinecraftPacketIds.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/network/NetEventCallback.h"
#include "mc/network/NetworkIdentifier.h"
#include "mc/network/Packet.h"
#include "mc/network/ServerNetworkHandler.h"
#if PLAYBACK_SDK_HAS_MC_PACKET_READ_NO_HEADER
#include "mc/network/packet/CorrectPlayerMovePredictionPacket.h"
#include "mc/network/packet/MovePlayerPacket.h"
#endif
#include "mc/network/packet/InventoryContentPacket.h"
#include "mc/network/packet/InventorySlotPacket.h"
#include "mc/network/packet/ItemData.h"
#include "mc/network/packet/ItemRegistryPacket.h"
#include "mc/network/packet/LevelChunkPacket.h"
#include "mc/network/packet/LevelSoundEventPacket.h"
#include "mc/network/packet/MobEquipmentPacket.h"
#include "mc/network/packet/PlayerHotbarPacket.h"
#include "mc/network/packet/ResourcePackStackPacket.h"
#include "mc/network/packet/ResourcePacksInfoPacket.h"
#include "mc/network/packet/SetTimePacket.h"
#include "mc/network/packet/StartGamePacket.h"
#include "mc/network/packet/SubChunkPacket.h"
#include "mc/platform/brstd/function_ref.h"
#if PLAYBACK_STRATEGY_SOUND_HOOK == PLAYBACK_SOUND_HOOK_EVENT_ID_8ARG
#include "mc/sound/SoundEventIdentifier.h"
#endif
#include "mc/world/actor/ActorDefinitionIdentifier.h"
#include "mc/world/actor/ActorSoundIdentifier.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/LevelSoundManager.h"
#include "mc/world/level/block/Block.h"
#include "mc/world/level/block/BlockType.h"
#include "mc/world/level/block/registry/BlockTypeRegistry.h"
#if PLAYBACK_STRATEGY_CHUNK_HOOK == PLAYBACK_CHUNK_HOOK_DIMENSION_ON_CHUNK_LOADED
#include "mc/world/level/chunk/ChunkSource.h"
#include "mc/world/level/chunk/LevelChunk.h"
#endif
#include "mc/world/level/dimension/Dimension.h"
#include "mc/world/level/dimension/DimensionArguments.h"
#include "mc/world/level/dimension/end/TheEndDimension.h"


#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>

namespace playback::record {
using namespace playback::replay;

namespace {

struct NetworkHookState {
    bool dimensionConstructor{};
    bool levelChunk{};
    bool subChunk{};
    bool setTime{};
#if PLAYBACK_SDK_HAS_MC_PACKET_READ_NO_HEADER
    bool correctPlayerMovePrediction{};
    bool movePlayer{};
#endif
    bool resourcePacksInfo{};
    bool resourcePackStack{};
    bool startGame{};
    bool completion{};
    bool packetRead{};
    bool renderFinalizer{};
    bool renderedFov{};
    bool localViewFrame{};
    bool inventorySlot{};
    bool inventoryContent{};
    bool playerHotbar{};
    bool mobEquipment{};
    bool predictedSound{};
    bool actorSound{};
    bool endTick{};

    [[nodiscard]] bool hudHandlersInstalled() const {
        return inventorySlot && inventoryContent && playerHotbar && mobEquipment;
    }

    [[nodiscard]] bool hudHandlersRemoved() const {
        return !inventorySlot && !inventoryContent && !playerHotbar && !mobEquipment;
    }

    [[nodiscard]] bool soundHandlersInstalled() const { return predictedSound && actorSound; }

    [[nodiscard]] bool soundHandlersRemoved() const { return !predictedSound && !actorSound; }

    [[nodiscard]] bool resourceHandlersInstalled() const { return resourcePacksInfo && resourcePackStack && startGame; }

    [[nodiscard]] bool resourceHandlersRemoved() const {
        return !resourcePacksInfo && !resourcePackStack && !startGame;
    }
};

NetworkHookState& networkHookState() {
    static NetworkHookState state;
    return state;
}

std::atomic<float> gRenderedFov{0.0f};

} // namespace

float latestRenderedFov() noexcept { return gRenderedFov.load(std::memory_order_relaxed); }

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
    PlaybackDimensionConstructorHook,
    ll::memory::HookPriority::Normal,
    Dimension,
    &Dimension::$ctor,
    void*,
    DimensionArguments&& arguments
) {
    replay::ReplaySession::getInstance().configureReplayDimension(arguments);
    return origin(std::move(arguments));
}

// The End of the replay world would run a dragon fight like any other and spawn a dragon. That one is not part of the
// recording: it shows up in the replay with a boss bar of its own, and the replay refuses the spawn of a recorded
// actor that has the same runtime id. The fight is taken out for the tick, so it never runs there.
LL_TYPE_INSTANCE_HOOK(
    PlaybackEndTickHook,
    ll::memory::HookPriority::Normal,
    TheEndDimension,
    &TheEndDimension::$tick,
    void
) {
    if (!replay::ReplaySession::getInstance().isReplayWorldLevelId(mLevel.getLevelId())) {
        origin();
        return;
    }
    // The fight's type is opaque here, so its pointer goes back without ever running a deleter.
    auto* const held = mDragonFight.release();
    origin();
    std::construct_at(&mDragonFight, held);
}

LL_TYPE_INSTANCE_HOOK(
    PlaybackLevelChunkHook,
    ll::memory::HookPriority::Normal,
    LegacyClientNetworkHandler,
    &LegacyClientNetworkHandler::$handle,
    void,
    NetworkIdentifier const&          source,
    std::shared_ptr<LevelChunkPacket> packet // NOLINT
) {
    auto& replaySession = replay::ReplaySession::getInstance();
    if (replaySession.shouldIsolateChunkPackets()) {
        replaySession.captureNetworkContext(*this);
        if (!packet) {
            origin(source, packet);
            return;
        }
        if (!replaySession.isInjectingPacket(packet.get())) {
            auto const& pos             = *packet->mPos;
            auto const  packetDimension = static_cast<DimensionType const&>(packet->mDimensionId);
            if (replaySession.shouldSuppressNativeChunk(pos, packetDimension)) {
                return;
            }
        }

        origin(source, packet);
        return;
    }

    origin(source, packet);
}

LL_TYPE_INSTANCE_HOOK(
    PlaybackSubChunkHook,
    ll::memory::HookPriority::Normal,
    ClientNetworkHandler,
    &ClientNetworkHandler::$handle,
    void,
    NetworkIdentifier const& source,
    SubChunkPacket const&    packet
) {
    auto& replaySession = replay::ReplaySession::getInstance();
    if (replaySession.shouldIsolateChunkPackets()) {
        if (replaySession.isInjectingPacket(&packet)) {
            origin(source, packet);
            return;
        }

        auto        filteredPacket    = packet;
        auto        suppressedPacket  = packet;
        auto const& center            = *packet.mCenterPos;
        auto const  packetDimension   = static_cast<DimensionType const&>(packet.mDimensionType);
        auto&       filteredEntries   = *filteredPacket.mSubChunkData;
        auto&       suppressedEntries = *suppressedPacket.mSubChunkData;
        filteredEntries.clear();
        filteredEntries.reserve(packet.mSubChunkData->size());
        suppressedEntries.clear();
        suppressedEntries.reserve(packet.mSubChunkData->size());
        for (auto const& entry : *packet.mSubChunkData) {
            auto const& offset = *entry.mSubChunkPosOffset;
            if (replaySession.shouldSuppressNativeChunk(
                    ChunkPos{center.x + static_cast<int>(offset.mX), center.z + static_cast<int>(offset.mZ)},
                    packetDimension
                )) {
                suppressedEntries.emplace_back(entry);
            } else {
                filteredEntries.emplace_back(entry);
            }
        }

        if (!suppressedEntries.empty()) {
            auto level = ll::service::getMultiPlayerLevel();
            if (level) level->notifySubChunkRequestManager(suppressedPacket);
        }
        if (filteredEntries.empty()) return;

        origin(source, filteredPacket);
        return;
    }

    origin(source, packet);
}

LL_TYPE_INSTANCE_HOOK(
    PlaybackSetTimeHook,
    ll::memory::HookPriority::Normal,
    LegacyClientNetworkHandler,
    &LegacyClientNetworkHandler::$handle,
    void,
    NetworkIdentifier const& source,
    SetTimePacket const&     packet
) {
    auto& replaySession = replay::ReplaySession::getInstance();
    if (replaySession.isIsolatingReplayWorld() && !replaySession.isInjectingPacket(&packet)) return;
    origin(source, packet);
}

#if PLAYBACK_SDK_HAS_MC_PACKET_READ_NO_HEADER
// The integrated server runs an empty void world without recorded terrain or movement inputs, so its movement
// reconciliation packets inject DynamicRenderOffsetComponent onto the observer and push the first-person camera into
// nearby blocks.
LL_TYPE_INSTANCE_HOOK(
    PlaybackCorrectPlayerMovePredictionHook,
    ll::memory::HookPriority::Normal,
    ClientNetworkHandler,
    &ClientNetworkHandler::$handle,
    void,
    NetworkIdentifier const&                 source,
    CorrectPlayerMovePredictionPacket const& packet
) {
    auto& replaySession = replay::ReplaySession::getInstance();
    if (replaySession.isIsolatingReplayWorld() && !replaySession.isInjectingPacket(&packet)) return;
    origin(source, packet);
}

// Once the replay world is joined, any non-injected MovePlayerPacket outside a dimension transition comes from the
// integrated server (e.g. echoing syncObserverServerPosition at server eye offset) and must not snap the observer.
LL_TYPE_INSTANCE_HOOK(
    PlaybackMovePlayerHook,
    ll::memory::HookPriority::Normal,
    LegacyClientNetworkHandler,
    &LegacyClientNetworkHandler::$handle,
    void,
    NetworkIdentifier const& source,
    MovePlayerPacket const&  packet
) {
    auto& replaySession = replay::ReplaySession::getInstance();
    if (replaySession.isIsolatingReplayWorld() && replaySession.hasJoinedReplayWorld()
        && !replaySession.isDimensionTransitionPending() && !replaySession.isInjectingPacket(&packet)) {
        return;
    }
    origin(source, packet);
}
#endif

// The replay world's own server keeps resyncing the observer's inventory, which overwrites the HUD the replay shows.
// Only recorded (injected) inventory packets may reach the observer while the replay world is isolated.
bool dropLocalHudPacket(Packet const* packet) {
    auto& replaySession = replay::ReplaySession::getInstance();
    return replaySession.isIsolatingReplayWorld() && !replaySession.isInjectingPacket(packet);
}

LL_TYPE_INSTANCE_HOOK(
    PlaybackInventorySlotHook,
    ll::memory::HookPriority::Normal,
    LegacyClientNetworkHandler,
    &LegacyClientNetworkHandler::$handle,
    void,
    NetworkIdentifier const&   source,
    InventorySlotPacket const& packet
) {
    if (dropLocalHudPacket(&packet)) return;
    origin(source, packet);
}

LL_TYPE_INSTANCE_HOOK(
    PlaybackInventoryContentHook,
    ll::memory::HookPriority::Normal,
    LegacyClientNetworkHandler,
    &LegacyClientNetworkHandler::$handle,
    void,
    NetworkIdentifier const&      source,
    InventoryContentPacket const& packet
) {
    if (dropLocalHudPacket(&packet)) return;
    origin(source, packet);
}

LL_TYPE_INSTANCE_HOOK(
    PlaybackPlayerHotbarHook,
    ll::memory::HookPriority::Normal,
    LegacyClientNetworkHandler,
    &LegacyClientNetworkHandler::$handle,
    void,
    NetworkIdentifier const&  source,
    PlayerHotbarPacket const& packet
) {
    if (dropLocalHudPacket(&packet)) return;
    origin(source, packet);
}

LL_TYPE_INSTANCE_HOOK(
    PlaybackMobEquipmentHook,
    ll::memory::HookPriority::Normal,
    LegacyClientNetworkHandler,
    &LegacyClientNetworkHandler::$handle,
    void,
    NetworkIdentifier const&            source,
    std::shared_ptr<MobEquipmentPacket> packet // NOLINT
) {
    if (packet && dropLocalHudPacket(packet.get())) return;
    origin(source, std::move(packet));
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

#if PLAYBACK_STRATEGY_CHUNK_HOOK == PLAYBACK_CHUNK_HOOK_CLIENT_ON_CHUNK_HANDLED
LL_TYPE_INSTANCE_HOOK(
    PlaybackChunkHandleCompletedHook,
    ll::memory::HookPriority::Normal,
    ClientNetworkHandler,
    &ClientNetworkHandler::onChunkHandleCompleted,
    void,
    NetworkIdentifier const& source,
    ChunkPos const&          pos,
    Dimension const&         dimension
) {
    origin(source, pos, dimension);
    try {
        Recorder::getInstance().recordCompletedChunk(pos, dimension);
    } catch (std::exception const& exception) {
        ports::logWarn("Unable to capture completed chunk ({}, {}): {}", pos.x, pos.z, exception.what());
    } catch (...) {
        ports::logWarn("Unable to capture completed chunk ({}, {})", pos.x, pos.z);
    }
    replay::ReplaySession::getInstance().onLevelChunkHandled(pos, dimension);
}
#elif PLAYBACK_STRATEGY_CHUNK_HOOK == PLAYBACK_CHUNK_HOOK_DIMENSION_ON_CHUNK_LOADED
// 26.40+ inlines network completion; observe the dimension's loaded-column lifecycle instead.
LL_TYPE_INSTANCE_HOOK(
    PlaybackChunkHandleCompletedHook,
    ll::memory::HookPriority::Normal,
    Dimension,
    &Dimension::$onChunkLoaded,
    void,
    ChunkSource& source,
    LevelChunk&  levelChunk
) {
    origin(source, levelChunk);
    auto const& pos = *levelChunk.mPosition;
    // `this` points at the LevelListener base here, so the chunk's own back-reference is the usable Dimension.
    Dimension const& dimension = levelChunk.mDimension;
    try {
        Recorder::getInstance().recordCompletedChunk(pos, dimension);
    } catch (std::exception const& exception) {
        ports::logWarn("Unable to capture completed chunk ({}, {}): {}", pos.x, pos.z, exception.what());
    } catch (...) {
        ports::logWarn("Unable to capture completed chunk ({}, {})", pos.x, pos.z);
    }
    replay::ReplaySession::getInstance().onLevelChunkHandled(pos, dimension);
}
#else
#error "Unsupported PLAYBACK_STRATEGY_CHUNK_HOOK"
#endif

// The renderer smooths the FOV per frame (option FOV times the sprint/potion modifier); the final value is what replays
// need. Highest priority runs outer to mod FOV hooks so the stored value captures their final adjustments.
LL_TYPE_INSTANCE_HOOK(
    PlaybackRenderedFovHook,
    ll::memory::HookPriority::Highest,
    LevelRendererPlayer,
    &LevelRendererPlayer::getFov,
    float,
    float amount,
    bool  enableVariableFov
) {
    float const fov = origin(amount, enableVariableFov);
    if (enableVariableFov) gRenderedFov.store(fov, std::memory_order_relaxed);
    return fov;
}

// The local player turns its view once per frame (input is applied while rendering) but moves once per tick.
LL_TYPE_INSTANCE_HOOK(
    PlaybackLocalViewFrameHook,
    ll::memory::HookPriority::Normal,
    GameRenderer,
    &GameRenderer::renderCurrentFrame,
    void,
    float partialTick
) {
    origin(partialTick);
    Recorder::getInstance().recordLocalViewFrame(partialTick);
}

namespace {

template <typename SoundType>
void recordSynthesizedSoundEvent(
    SoundType const&            type,
    Vec3 const&                 pos,
    int                         data,
    ActorSoundIdentifier const& actor,
    bool                        isGlobal,
    std::optional<Vec3> const&  fireAtPosition
) {
    auto packet = MinecraftPackets::createPacket(MinecraftPacketIds::LevelSoundEvent);
    if (!packet) return;
    auto&                            sound      = static_cast<LevelSoundEventPacket&>(*packet);
    ActorDefinitionIdentifier const& definition = actor.mIdentifier;
    sound.mActorIdentifier                      = definition.mCanonicalName->getString();
    sound.mActor                                = actor.mActorId;
    auto applySoundFields = [&](auto& pkt) {
        if constexpr (requires { pkt.mSoundEvent->mSound; }) {
            pkt.mSoundEvent->mSound = type;
        } else {
            pkt.mEventId = type;
        }
        pkt.mPos      = pos;
        pkt.mData     = data;
        pkt.mIsGlobal = isGlobal;
        pkt.mIsBaby   = actor.mIsBaby;
        if constexpr (requires { pkt.mFireAtPosition; }) {
            pkt.mFireAtPosition = fireAtPosition;
        }
    };
    applySoundFields(sound);
    Recorder::getInstance().recordGamePacket(sound);
}

} // namespace

// The client plays the local player's predicted sounds (hits, landing, strong attacks) itself, and the server sends
// them to every other player only, so they never arrive as packets.
#if PLAYBACK_STRATEGY_SOUND_HOOK == PLAYBACK_SOUND_HOOK_EVENT_ID_8ARG
LL_TYPE_INSTANCE_HOOK(
    PlaybackPredictedSoundHook,
    ll::memory::HookPriority::Normal,
    LevelSoundManager,
    &LevelSoundManager::playPredictiveSynchronizedSound,
    void,
    IDimension&                 dimension,
    SoundEventIdentifier const& soundEvent,
    Vec3 const&                 pos,
    Player*                     targetPlayer,
    int                         data,
    ActorSoundIdentifier const& actor,
    bool                        isGlobal,
    std::optional<Vec3> const&  fireAtPosition
) {
    origin(dimension, soundEvent, pos, targetPlayer, data, actor, isGlobal, fireAtPosition);
    auto& recorder = Recorder::getInstance();
    if (!mIsClientSide || !recorder.isActive() || recorder.isPaused()) return;
    recordSynthesizedSoundEvent(soundEvent.mSound, pos, data, actor, isGlobal, fireAtPosition);
}
#elif PLAYBACK_STRATEGY_SOUND_HOOK == PLAYBACK_SOUND_HOOK_LEGACY_8ARG
LL_TYPE_INSTANCE_HOOK(
    PlaybackPredictedSoundHook,
    ll::memory::HookPriority::Normal,
    LevelSoundManager,
    &LevelSoundManager::playPredictiveSynchronizedSound,
    void,
    IDimension&                          dimension,
    SharedTypes::Legacy::LevelSoundEvent type,
    Vec3 const&                          pos,
    Player*                              targetPlayer,
    int                                  data,
    ActorSoundIdentifier const&          actor,
    bool                                 isGlobal,
    std::optional<Vec3> const&           fireAtPosition
) {
    origin(dimension, type, pos, targetPlayer, data, actor, isGlobal, fireAtPosition);
    auto& recorder = Recorder::getInstance();
    if (!mIsClientSide || !recorder.isActive() || recorder.isPaused()) return;
    recordSynthesizedSoundEvent(type, pos, data, actor, isGlobal, fireAtPosition);
}
#elif PLAYBACK_STRATEGY_SOUND_HOOK == PLAYBACK_SOUND_HOOK_LEGACY_7ARG
LL_TYPE_INSTANCE_HOOK(
    PlaybackPredictedSoundHook,
    ll::memory::HookPriority::Normal,
    LevelSoundManager,
    &LevelSoundManager::playPredictiveSynchronizedSound,
    void,
    IDimension&                          dimension,
    SharedTypes::Legacy::LevelSoundEvent type,
    Vec3 const&                          pos,
    Player*                              targetPlayer,
    int                                  data,
    ActorSoundIdentifier const&          actor,
    bool                                 isGlobal
) {
    origin(dimension, type, pos, targetPlayer, data, actor, isGlobal);
    auto& recorder = Recorder::getInstance();
    if (!mIsClientSide || !recorder.isActive() || recorder.isPaused()) return;
    recordSynthesizedSoundEvent(type, pos, data, actor, isGlobal, std::nullopt);
}
#else
#error "Unsupported PLAYBACK_STRATEGY_SOUND_HOOK"
#endif

using DimensionSoundFn = void (Level::*)(
    DimensionType,
    SharedTypes::Legacy::LevelSoundEvent,
    Vec3 const&,
    int,
    ActorSoundIdentifier const&,
    bool
);

// The client plays every actor's own sounds (steps, calls, hurt cries) itself instead of receiving sound packets.
// The replay simulates those actors differently, so its own copies stay silent and the recorded sounds play.
LL_TYPE_INSTANCE_HOOK(
    PlaybackActorSoundHook,
    ll::memory::HookPriority::Normal,
    Level,
    static_cast<DimensionSoundFn>(&Level::$playSound),
    void,
    DimensionType                        dimension,
    SharedTypes::Legacy::LevelSoundEvent type,
    Vec3 const&                          pos,
    int                                  data,
    ActorSoundIdentifier const&          actor,
    bool                                 isGlobal
) {
    if (!mIsClientSide || *actor.mActorId == ActorUniqueID::INVALID_ID()) {
        origin(dimension, type, pos, data, actor, isGlobal);
        return;
    }
    if (ReplaySession::getInstance().isIsolatingReplayWorld()) return;
    origin(dimension, type, pos, data, actor, isGlobal);
    auto& recorder = Recorder::getInstance();
    if (!recorder.isActive() || recorder.isPaused()) return;
    recordSynthesizedSoundEvent(type, pos, data, actor, isGlobal, std::nullopt);
}

namespace {

// Every packet the client handles passes through its type's dispatcher, so recording there keeps each one once, on the
// tick the client applies it, whichever connection delivered it.
using PacketDispatchFn =
    void (*)(IPacketHandlerDispatcher const*, NetworkIdentifier const&, NetEventCallback&, std::shared_ptr<Packet>&);

template <class T>
    requires std::is_member_function_pointer_v<T>
std::optional<size_t> resolveVtableIndex(T memberFn) noexcept {
#if defined(_WIN32) && defined(_MSC_VER) && defined(_M_X64)
    if constexpr (sizeof(T) == sizeof(ll::memory::FuncPtr)) {
        auto const* code = reinterpret_cast<uint8_t const*>(ll::memory::toFuncPtr(memberFn));
        if (!code) return std::nullopt;
        // Follow optional E9 <rel32> jump thunks before decoding the x64 vcall stub.
        for (int depth = 0; depth < 8 && code[0] == 0xE9; ++depth) {
            int32_t rel{};
            std::memcpy(&rel, code + 1, sizeof(rel));
            code += 5 + static_cast<ptrdiff_t>(rel);
        }
        // Both MSVC (cl.exe) and clang-cl start with: mov rax, [rcx] (48 8B 01).
        if (code[0] != 0x48 || code[1] != 0x8B || code[2] != 0x01) {
            return std::nullopt;
        }
        auto const slotFromDisp = [](ptrdiff_t disp) noexcept -> std::optional<size_t> {
            if (disp >= 0 && static_cast<size_t>(disp) % sizeof(void*) == 0) {
                return static_cast<size_t>(disp) / sizeof(void*);
            }
            return std::nullopt;
        };
        // MSVC vcall thunk: jmp qword ptr [rax (+ disp)].
        if (code[3] == 0xFF) {
            if (code[4] == 0x20) return size_t{0};
            if (code[4] == 0x60) return slotFromDisp(static_cast<int8_t>(code[5]));
            if (code[4] == 0xA0) {
                int32_t disp{};
                std::memcpy(&disp, code + 5, sizeof(disp));
                return slotFromDisp(disp);
            }
            return std::nullopt;
        }
        // clang-cl vcall thunk: mov rax, [rax (+ disp)] (48 8B 00/40/80) followed by [48] FF E0 (jmp rax).
        if (code[3] == 0x48 && code[4] == 0x8B) {
            ptrdiff_t disp = 0;
            size_t    next = 0;
            if (code[5] == 0x00) {
                next = 6;
            } else if (code[5] == 0x40) {
                disp = static_cast<int8_t>(code[6]);
                next = 7;
            } else if (code[5] == 0x80) {
                int32_t disp32{};
                std::memcpy(&disp32, code + 6, sizeof(disp32));
                disp = disp32;
                next = 10;
            } else {
                return std::nullopt;
            }
            bool const isJmpRax = (code[next] == 0x48 && code[next + 1] == 0xFF && code[next + 2] == 0xE0)
                               || (code[next] == 0xFF && code[next + 1] == 0xE0);
            if (isJmpRax) return slotFromDisp(disp);
        }
    }
#endif
    return std::nullopt;
}

std::optional<size_t> packetDispatchSlot() {
    static std::optional<size_t> const slot = []() -> std::optional<size_t> {
        auto const index = resolveVtableIndex(&IPacketHandlerDispatcher::handle);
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
struct PacketDispatchers {
    std::shared_mutex                            mutex;
    std::unordered_map<void**, PacketDispatchFn> originals;
};

PacketDispatchers& packetDispatchers() {
    static PacketDispatchers dispatchers;
    return dispatchers;
}

void** dispatcherVtable(IPacketHandlerDispatcher const* dispatcher) {
    return *reinterpret_cast<void** const*>(dispatcher);
}

// Pausing every thread can catch one holding the heap lock, so the slot is swapped in place.
void setVtableSlot(void** vtable, size_t index, void* function) {
    (void)playback::ports::platformHost().patchVtableSlot(&vtable[index], function, nullptr);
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
    PacketDispatchFn original;
    {
        auto&            dispatchers = packetDispatchers();
        std::shared_lock lock(dispatchers.mutex);
        original = dispatchers.originals.at(dispatcherVtable(dispatcher));
    }
    std::string payload;
    if (packet && gReadPacket.packet == packet.get()) payload = std::move(gReadPacket.bytes);
    gReadPacket.packet = nullptr;
    if (!packet || isIntegratedServer(callback)) {
        original(dispatcher, source, callback, packet);
        return;
    }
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
            && !replaySession.isInjectingPacket(packet.get()) && replaySession.hasJoinedReplayWorld()
            && !playback::packet::isLeviLaminaRegisterPacket(payload)) {
            return;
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
    if (received->getId() != MinecraftPacketIds::LeviLaminaRuntimePacket
        || !playback::packet::isLeviLaminaRegisterPacket(payload)) {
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
    auto** const vtable = dispatcherVtable(dispatcher);
    auto* const  detour = reinterpret_cast<void*>(&dispatchPacket);
    if (std::atomic_ref(vtable[*slotIndex]).load(std::memory_order_acquire) == detour) return;
    auto&            dispatchers = packetDispatchers();
    std::unique_lock lock(dispatchers.mutex);
    if (vtable[*slotIndex] == detour) return;
    dispatchers.originals[vtable] = reinterpret_cast<PacketDispatchFn>(vtable[*slotIndex]);
    setVtableSlot(vtable, *slotIndex, detour);
}

void unwrapDispatchers() {
    auto const slotIndex = packetDispatchSlot();
    if (!slotIndex) return;
    auto&            dispatchers = packetDispatchers();
    std::unique_lock lock(dispatchers.mutex);
    // A slot another mod has since taken keeps its chain.
    for (auto const& [vtable, original] : dispatchers.originals) {
        if (vtable[*slotIndex] == reinterpret_cast<void*>(&dispatchPacket)) {
            setVtableSlot(vtable, *slotIndex, reinterpret_cast<void*>(original));
        }
    }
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
        auto const index = resolveVtableIndex(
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
struct PacketReaders {
    std::shared_mutex                        mutex;
    std::unordered_map<void**, PacketReadFn> originals;
};

PacketReaders& packetReaders() {
    static PacketReaders readers;
    return readers;
}

PacketReadSret::ReturnStorage readPacket(
    Packet*                       packet,
    PacketReadSret::Origin const& callOriginal,
    ReadOnlyBinaryStream&         stream,
    cereal::ReflectionCtx const&  reflectionCtx
) {
    PacketReadFn original;
    {
        auto&            readers = packetReaders();
        std::shared_lock lock(readers.mutex);
        original = readers.originals.at(*reinterpret_cast<void** const*>(packet));
    }
    auto const                    begin  = stream.mReadPointer;
    PacketReadSret::ReturnStorage result = callOriginal(original, stream, reflectionCtx);
    if (result) {
        gReadPacket.packet = packet;
        gReadPacket.bytes.assign(stream.mView.data() + begin, stream.mReadPointer - begin);
    }
    return result;
}

void wrapReader(Packet const& packet) {
    auto const slotIndex = packetReadSlot();
    if (!slotIndex) return;
    auto** const vtable = *reinterpret_cast<void** const*>(&packet);
    auto* const  detour = reinterpret_cast<void*>(&PacketReadSret::detour<&readPacket>);
    if (std::atomic_ref(vtable[*slotIndex]).load(std::memory_order_acquire) == detour) return;
    auto&            readers = packetReaders();
    std::unique_lock lock(readers.mutex);
    if (vtable[*slotIndex] == detour) return;
    readers.originals[vtable] = reinterpret_cast<PacketReadFn>(vtable[*slotIndex]);
    setVtableSlot(vtable, *slotIndex, detour);
}

void unwrapReaders() {
    auto const slotIndex = packetReadSlot();
    if (!slotIndex) return;
    auto&            readers = packetReaders();
    std::unique_lock lock(readers.mutex);
    auto* const      detour = reinterpret_cast<void*>(&PacketReadSret::detour<&readPacket>);
    for (auto const& [vtable, original] : readers.originals) {
        if (vtable[*slotIndex] == detour) {
            setVtableSlot(vtable, *slotIndex, reinterpret_cast<void*>(original));
        }
    }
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

template <class Hook>
bool installNetworkHook(bool& installed) {
    if (!installed) installed = Hook::hook() == 0;
    return installed;
}

template <class Hook>
void removeNetworkHook(bool& installed) {
    if (installed && Hook::unhook()) installed = false;
}

bool hookNetwork(bool enable) {
    auto& state = networkHookState();

    auto allInstalled = [&] {
        return state.dimensionConstructor && state.levelChunk && state.subChunk && state.setTime
#if PLAYBACK_SDK_HAS_MC_PACKET_READ_NO_HEADER
            && state.correctPlayerMovePrediction && state.movePlayer
#endif
            && state.resourceHandlersInstalled() && state.completion && state.packetRead && state.renderFinalizer
            && state.renderedFov && state.localViewFrame && state.hudHandlersInstalled()
            && state.soundHandlersInstalled() && state.endTick;
    };
    auto noneInstalled = [&] {
        return !state.dimensionConstructor && !state.levelChunk && !state.subChunk && !state.setTime
#if PLAYBACK_SDK_HAS_MC_PACKET_READ_NO_HEADER
            && !state.correctPlayerMovePrediction && !state.movePlayer
#endif
            && state.resourceHandlersRemoved() && !state.completion && !state.packetRead && !state.renderFinalizer
            && !state.renderedFov && !state.localViewFrame && state.hudHandlersRemoved() && state.soundHandlersRemoved()
            && !state.endTick;
    };
    auto installAll = [&] {
        return installNetworkHook<PlaybackDimensionConstructorHook>(state.dimensionConstructor)
            && installNetworkHook<PlaybackLevelChunkHook>(state.levelChunk)
            && installNetworkHook<PlaybackSubChunkHook>(state.subChunk)
            && installNetworkHook<PlaybackSetTimeHook>(state.setTime)
#if PLAYBACK_SDK_HAS_MC_PACKET_READ_NO_HEADER
            && installNetworkHook<PlaybackCorrectPlayerMovePredictionHook>(state.correctPlayerMovePrediction)
            && installNetworkHook<PlaybackMovePlayerHook>(state.movePlayer)
#endif
            && installNetworkHook<PlaybackResourcePacksInfoHook>(state.resourcePacksInfo)
            && installNetworkHook<PlaybackResourcePackStackHook>(state.resourcePackStack)
            && installNetworkHook<PlaybackStartGameHook>(state.startGame)
            && installNetworkHook<PlaybackChunkHandleCompletedHook>(state.completion)
#if PLAYBACK_SDK_HAS_MC_PACKET_READ_NO_HEADER
            && installNetworkHook<PlaybackPacketReadHook>(state.packetRead)
#else
            && installNetworkHook<PlaybackCreatePacketHook>(state.packetRead)
#endif
            && installNetworkHook<PlaybackRenderFinalizerHook>(state.renderFinalizer)
            && installNetworkHook<PlaybackRenderedFovHook>(state.renderedFov)
            && installNetworkHook<PlaybackLocalViewFrameHook>(state.localViewFrame)
            && installNetworkHook<PlaybackInventorySlotHook>(state.inventorySlot)
            && installNetworkHook<PlaybackInventoryContentHook>(state.inventoryContent)
            && installNetworkHook<PlaybackPlayerHotbarHook>(state.playerHotbar)
            && installNetworkHook<PlaybackMobEquipmentHook>(state.mobEquipment)
            && installNetworkHook<PlaybackPredictedSoundHook>(state.predictedSound)
            && installNetworkHook<PlaybackActorSoundHook>(state.actorSound)
            && installNetworkHook<PlaybackEndTickHook>(state.endTick);
    };
    auto removeAll = [&] {
        removeNetworkHook<PlaybackEndTickHook>(state.endTick);
        removeNetworkHook<PlaybackActorSoundHook>(state.actorSound);
        removeNetworkHook<PlaybackPredictedSoundHook>(state.predictedSound);
        removeNetworkHook<PlaybackMobEquipmentHook>(state.mobEquipment);
        removeNetworkHook<PlaybackPlayerHotbarHook>(state.playerHotbar);
        removeNetworkHook<PlaybackInventoryContentHook>(state.inventoryContent);
        removeNetworkHook<PlaybackInventorySlotHook>(state.inventorySlot);
        removeNetworkHook<PlaybackLocalViewFrameHook>(state.localViewFrame);
        removeNetworkHook<PlaybackRenderedFovHook>(state.renderedFov);
        removeNetworkHook<PlaybackRenderFinalizerHook>(state.renderFinalizer);
#if PLAYBACK_SDK_HAS_MC_PACKET_READ_NO_HEADER
        removeNetworkHook<PlaybackPacketReadHook>(state.packetRead);
        if (!state.packetRead) unwrapDispatchers();
#else
        removeNetworkHook<PlaybackCreatePacketHook>(state.packetRead);
        if (!state.packetRead) {
            unwrapReaders();
            unwrapDispatchers();
        }
#endif
        removeNetworkHook<PlaybackChunkHandleCompletedHook>(state.completion);
        removeNetworkHook<PlaybackStartGameHook>(state.startGame);
        removeNetworkHook<PlaybackResourcePackStackHook>(state.resourcePackStack);
        removeNetworkHook<PlaybackResourcePacksInfoHook>(state.resourcePacksInfo);
#if PLAYBACK_SDK_HAS_MC_PACKET_READ_NO_HEADER
        removeNetworkHook<PlaybackMovePlayerHook>(state.movePlayer);
        removeNetworkHook<PlaybackCorrectPlayerMovePredictionHook>(state.correctPlayerMovePrediction);
#endif
        removeNetworkHook<PlaybackSetTimeHook>(state.setTime);
        removeNetworkHook<PlaybackSubChunkHook>(state.subChunk);
        removeNetworkHook<PlaybackLevelChunkHook>(state.levelChunk);
        removeNetworkHook<PlaybackDimensionConstructorHook>(state.dimensionConstructor);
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
                "Unable to install replay network hooks (dimensionConstructor={}, LevelChunk={}, SubChunk={}, "
                "SetTime={}, resourceHandlers={}, completion={}, packetRead={}, soundHandlers={}, "
                "rollback={})",
                state.dimensionConstructor,
                state.levelChunk,
                state.subChunk,
                state.setTime,
                state.resourceHandlersInstalled(),
                state.completion,
                state.packetRead,
                state.soundHandlersInstalled(),
                removed
            );
            return false;
        }
        return true;
    }

    if (!removeAll()) {
        bool restored = installAll();
        ports::logError(
            "Unable to remove all replay network hooks; runtime restoration={} (dimensionConstructor={}, "
            "LevelChunk={}, SubChunk={}, SetTime={}, resourceHandlers={}, completion={}, packetRead={}, "
            "soundHandlers={})",
            restored,
            state.dimensionConstructor,
            state.levelChunk,
            state.subChunk,
            state.setTime,
            state.resourceHandlersInstalled(),
            state.completion,
            state.packetRead,
            state.soundHandlersInstalled()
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
