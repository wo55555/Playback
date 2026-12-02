#include "RecordHooksInternal.h"
#include "Recorder.h"

#include "playback/game/Services.h"
#include "playback/game/variants/chunk/ChunkHookVariant.h"
#include "playback/game/variants/sound/SoundHookVariant.h"
#include "playback/ports/PlatformHost.h"
#include "playback/replay/ReplaySession.h"

#include "ll/api/memory/Hook.h"

#include "mc/client/network/ClientNetworkHandler.h"
#include "mc/client/network/LegacyClientNetworkHandler.h"
#include "mc/network/MinecraftPacketIds.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/network/NetworkIdentifier.h"
#include "mc/network/packet/LevelChunkPacket.h"
#include "mc/network/packet/LevelSoundEventPacket.h"
#include "mc/network/packet/SetTimePacket.h"
#include "mc/network/packet/SubChunkPacket.h"
#include "mc/world/actor/ActorDefinitionIdentifier.h"
#include "mc/world/actor/ActorSoundIdentifier.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/dimension/Dimension.h"
#include "mc/world/level/dimension/DimensionArguments.h"
#include "mc/world/level/dimension/end/TheEndDimension.h"

#include <exception>
#include <memory>
#include <optional>
#include <utility>
#include <variant>

namespace playback::record {
using namespace playback::replay;

namespace {

struct ClientWorldHookState {
    bool dimensionConstructor{};
    bool levelChunk{};
    bool subChunk{};
    bool setTime{};
    bool completion{};
    bool predictedSound{};
    bool actorSound{};
    bool endTick{};

    [[nodiscard]] bool soundHandlersInstalled() const { return predictedSound && actorSound; }

    [[nodiscard]] bool soundHandlersRemoved() const { return !predictedSound && !actorSound; }
};

ClientWorldHookState& clientWorldHookState() {
    static ClientWorldHookState state;
    return state;
}

void recordSynthesizedSoundEvent(
    game::variants::SoundEventValue const& soundValue,
    Vec3 const&                            pos,
    int                                    data,
    ActorSoundIdentifier const&            actor,
    bool                                   isGlobal,
    std::optional<Vec3> const&             fireAtPosition
) {
    auto packet = MinecraftPackets::createPacket(MinecraftPacketIds::LevelSoundEvent);
    if (!packet) return;
    auto&                            sound      = static_cast<LevelSoundEventPacket&>(*packet);
    ActorDefinitionIdentifier const& definition = actor.mIdentifier;
    sound.mActorIdentifier                      = definition.mCanonicalName->getString();
    sound.mActor                                = actor.mActorId;
    auto applySoundFields = [&](auto& pkt) {
        if constexpr (requires { pkt.mSoundEvent->mSound; }) {
            pkt.mSoundEvent->mSound = soundValue;
        } else {
            auto const* legacy = std::get_if<SharedTypes::Legacy::LevelSoundEvent>(&soundValue);
            if (!legacy) return false;
            pkt.mEventId = *legacy;
        }
        pkt.mPos      = pos;
        pkt.mData     = data;
        pkt.mIsGlobal = isGlobal;
        pkt.mIsBaby   = actor.mIsBaby;
        if constexpr (requires { pkt.mFireAtPosition; }) {
            pkt.mFireAtPosition = fireAtPosition;
        }
        return true;
    };
    if (!applySoundFields(sound)) return;
    Recorder::getInstance().recordGamePacket(sound);
}

void onClientChunkCompleted(ChunkPos const& pos, Dimension const& dimension) {
    try {
        Recorder::getInstance().recordCompletedChunk(pos, dimension);
    } catch (std::exception const& exception) {
        ports::logWarn("Unable to capture completed chunk ({}, {}): {}", pos.x, pos.z, exception.what());
    } catch (...) {
        ports::logWarn("Unable to capture completed chunk ({}, {})", pos.x, pos.z);
    }
    replay::ReplaySession::getInstance().onLevelChunkHandled(pos, dimension);
}

void onClientPredictedSound(
    game::variants::SoundEventValue const& soundValue,
    Vec3 const&                            pos,
    int                                    data,
    ActorSoundIdentifier const&            actor,
    bool                                   isGlobal,
    std::optional<Vec3> const&             fireAtPosition
) {
    auto& recorder = Recorder::getInstance();
    if (!recorder.isActive() || recorder.isPaused()) return;
    recordSynthesizedSoundEvent(soundValue, pos, data, actor, isGlobal, fireAtPosition);
}

} // namespace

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
            auto level = playback::game::clientLevel();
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
    recordSynthesizedSoundEvent(game::variants::SoundEventValue{type}, pos, data, actor, isGlobal, std::nullopt);
}

namespace detail {

bool hookClientWorld(bool enable) {
    auto& state = clientWorldHookState();

    auto allInstalled = [&] {
        return state.dimensionConstructor && state.levelChunk && state.subChunk && state.setTime && state.completion
            && state.soundHandlersInstalled() && state.endTick;
    };
    auto noneInstalled = [&] {
        return !state.dimensionConstructor && !state.levelChunk && !state.subChunk && !state.setTime
            && !state.completion && state.soundHandlersRemoved() && !state.endTick;
    };
    auto installVariant = [](bool& installed, bool (*hookFn)(bool)) {
        if (!installed) installed = hookFn(true);
        return installed;
    };
    auto removeVariant = [](bool& installed, bool (*hookFn)(bool)) {
        if (installed && hookFn(false)) installed = false;
    };
    auto installAll = [&] {
        game::variants::setClientChunkCompletedCallback(&onClientChunkCompleted);
        game::variants::setClientPredictedSoundCallback(&onClientPredictedSound);
        return installHookFlag<PlaybackDimensionConstructorHook>(state.dimensionConstructor)
            && installHookFlag<PlaybackLevelChunkHook>(state.levelChunk)
            && installHookFlag<PlaybackSubChunkHook>(state.subChunk)
            && installHookFlag<PlaybackSetTimeHook>(state.setTime)
            && installVariant(state.completion, &game::variants::hookClientWorldChunk)
            && installVariant(state.predictedSound, &game::variants::hookClientWorldSound)
            && installHookFlag<PlaybackActorSoundHook>(state.actorSound)
            && installHookFlag<PlaybackEndTickHook>(state.endTick);
    };
    auto removeAll = [&] {
        removeHookFlag<PlaybackEndTickHook>(state.endTick);
        removeHookFlag<PlaybackActorSoundHook>(state.actorSound);
        removeVariant(state.predictedSound, &game::variants::hookClientWorldSound);
        removeVariant(state.completion, &game::variants::hookClientWorldChunk);
        removeHookFlag<PlaybackSetTimeHook>(state.setTime);
        removeHookFlag<PlaybackSubChunkHook>(state.subChunk);
        removeHookFlag<PlaybackLevelChunkHook>(state.levelChunk);
        removeHookFlag<PlaybackDimensionConstructorHook>(state.dimensionConstructor);
        return noneInstalled();
    };

    if (enable) {
        if (allInstalled()) return true;
        if (!installAll()) {
            bool removed = removeAll();
            ports::logError(
                "Unable to install client world hooks (dimensionConstructor={}, LevelChunk={}, SubChunk={}, "
                "SetTime={}, completion={}, soundHandlers={}, endTick={}, rollback={})",
                state.dimensionConstructor,
                state.levelChunk,
                state.subChunk,
                state.setTime,
                state.completion,
                state.soundHandlersInstalled(),
                state.endTick,
                removed
            );
            return false;
        }
        return true;
    }

    if (!removeAll()) {
        bool restored = installAll();
        ports::logError(
            "Unable to remove all client world hooks; runtime restoration={} (dimensionConstructor={}, "
            "LevelChunk={}, SubChunk={}, SetTime={}, completion={}, soundHandlers={}, endTick={})",
            restored,
            state.dimensionConstructor,
            state.levelChunk,
            state.subChunk,
            state.setTime,
            state.completion,
            state.soundHandlersInstalled(),
            state.endTick
        );
        return false;
    }
    return true;
}

} // namespace detail
} // namespace playback::record
