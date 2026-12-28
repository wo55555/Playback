#include "WindowsRecordingHooksInternal.h"

#include "playback/platform/windows/game/AdaptiveHook.h"
#include "playback/platform/windows/game/Services.h"
#include "playback/core/model/PacketIds.h"
#include "playback/core/protocol/PacketLifecycle.h"
#include "playback/core/model/ReplayWorldSpec.h"
#include "playback/platform/windows/mc/Context.h"
#include "playback/utils/Log.h"

#include "ll/api/memory/Hook.h"

#include "mc/client/network/ClientNetworkHandler.h"
#include "mc/client/network/LegacyClientNetworkHandler.h"
#include "mc/deps/core/math/Vec3.h"
#include "mc/deps/core/utility/BinaryStream.h"
#include "mc/deps/shared_types/legacy/LevelSoundEvent.h"
#include "mc/network/MinecraftPacketIds.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/network/NetworkIdentifier.h"
#include "mc/network/packet/LevelChunkPacket.h"
#include "mc/network/packet/LevelSoundEventPacket.h"
#include "mc/network/packet/SetTimePacket.h"
#include "mc/network/packet/SubChunkPacket.h"
#if __has_include("mc/sound/SoundEventIdentifier.h")
#define PLAYBACK_HAS_SOUND_EVENT_IDENTIFIER 1
#include "mc/sound/SoundEventIdentifier.h"
#else
#define PLAYBACK_HAS_SOUND_EVENT_IDENTIFIER 0
#endif
#include "mc/world/actor/ActorDefinitionIdentifier.h"
#include "mc/world/actor/ActorSoundIdentifier.h"
#include "mc/world/level/ChunkPos.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/LevelSoundManager.h"
#include "mc/world/level/chunk/ChunkSource.h"
#include "mc/world/level/chunk/LevelChunk.h"
#include "mc/world/level/dimension/Dimension.h"
#include "mc/world/level/dimension/DimensionArguments.h"
#include "mc/world/level/dimension/end/TheEndDimension.h"

#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>

namespace playback::platform::windows::mc {
core::protocol::ReplayPacketIsolationContext replayIsolationContext(::Packet const&, game::SimulationMode const&);
}

namespace playback::platform::windows::recording {

namespace {

bool dropNativePacket(::Packet const& packet, uint16_t id) {
    auto const context = mc::replayIsolationContext(packet, mc::simulationMode());
    return core::protocol::decideReplayPacketIsolation(context, id) == core::protocol::ReplayPacketIsolation::Drop;
}

struct ClientWorldHookState {
    bool levelChunk{};
    bool subChunk{};
    bool setTime{};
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

using SoundEventValue = std::variant<std::monostate, SharedTypes::Legacy::LevelSoundEvent, std::string>;

template <typename SoundPacket>
std::optional<uint32_t> soundSerializationMode(SoundPacket& sound) {
    if constexpr (requires { sound.getSerializationMode(); }) {
        return static_cast<uint32_t>(sound.getSerializationMode());
    }
    return std::nullopt;
}

void recordSynthesizedSoundEvent(
    SoundEventValue const&      soundValue,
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
    auto applySoundFields                       = [&](auto& pkt) {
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
    BinaryStream stream;
    sound.write(stream);
    auto const mode = soundSerializationMode(sound);
    game::PacketView event{};
    event.packetId = static_cast<uint32_t>(sound.getId());
    event.payload = stream.mBuffer;
    event.serializationMode = mode;
    game::native::dispatchPacket(game::activeContext(), event, &sound);
}

void onClientPredictedSound(
    SoundEventValue const&      soundValue,
    Vec3 const&                 pos,
    int                         data,
    ActorSoundIdentifier const& actor,
    bool                        isGlobal,
    std::optional<Vec3> const&  fireAtPosition
) {
    if (mc::captureMode() != game::PacketCaptureMode::Recording) return;
    recordSynthesizedSoundEvent(soundValue, pos, data, actor, isGlobal, fireAtPosition);
}

#if PLAYBACK_HAS_SOUND_EVENT_IDENTIFIER
template <typename T>
inline constexpr bool kHasSoundEventId8Arg = requires {
    static_cast<void (T::*)(
        IDimension&,
        SoundEventIdentifier const&,
        Vec3 const&,
        Player*,
        int,
        ActorSoundIdentifier const&,
        bool,
        std::optional<Vec3> const&
    )>(&T::playPredictiveSynchronizedSound);
};

// The client plays the local player's predicted sounds (hits, landing, strong attacks) itself, and the server sends
// them to every other player only, so they never arrive as packets.
template <typename T = LevelSoundManager>
struct WindowsPlaybackPredictedSoundEventId8ArgHook : game::MemberHookBase<
                                                          WindowsPlaybackPredictedSoundEventId8ArgHook<T>,
                                                          T,
                                                          ll::memory::HookPriority::Normal,
                                                          void(
                                                              IDimension&,
                                                              SoundEventIdentifier const&,
                                                              Vec3 const&,
                                                              Player*,
                                                              int,
                                                              ActorSoundIdentifier const&,
                                                              bool,
                                                              std::optional<Vec3> const&
                                                          )> {
    using Fn = void (T::*)(
        IDimension&,
        SoundEventIdentifier const&,
        Vec3 const&,
        Player*,
        int,
        ActorSoundIdentifier const&,
        bool,
        std::optional<Vec3> const&
    );

    static Fn identifier() { return static_cast<Fn>(&T::playPredictiveSynchronizedSound); }

    void detour(
        IDimension&                 dimension,
        SoundEventIdentifier const& soundEvent,
        Vec3 const&                 pos,
        Player*                     targetPlayer,
        int                         data,
        ActorSoundIdentifier const& actor,
        bool                        isGlobal,
        std::optional<Vec3> const&  fireAtPosition
    ) {
        this->origin(dimension, soundEvent, pos, targetPlayer, data, actor, isGlobal, fireAtPosition);
        if (!this->mIsClientSide) return;
        onClientPredictedSound(soundEvent.mSound.get(), pos, data, actor, isGlobal, fireAtPosition);
    }
};
#endif

template <typename T>
inline constexpr bool kHasLegacySound8Arg = requires {
    static_cast<void (T::*)(
        IDimension&,
        SharedTypes::Legacy::LevelSoundEvent,
        Vec3 const&,
        Player*,
        int,
        ActorSoundIdentifier const&,
        bool,
        std::optional<Vec3> const&
    )>(&T::playPredictiveSynchronizedSound);
};

template <typename T = LevelSoundManager>
struct WindowsPlaybackPredictedSoundLegacy8ArgHook : game::MemberHookBase<
                                                         WindowsPlaybackPredictedSoundLegacy8ArgHook<T>,
                                                         T,
                                                         ll::memory::HookPriority::Normal,
                                                         void(
                                                             IDimension&,
                                                             SharedTypes::Legacy::LevelSoundEvent,
                                                             Vec3 const&,
                                                             Player*,
                                                             int,
                                                             ActorSoundIdentifier const&,
                                                             bool,
                                                             std::optional<Vec3> const&
                                                         )> {
    using Fn = void (T::*)(
        IDimension&,
        SharedTypes::Legacy::LevelSoundEvent,
        Vec3 const&,
        Player*,
        int,
        ActorSoundIdentifier const&,
        bool,
        std::optional<Vec3> const&
    );

    static Fn identifier() { return static_cast<Fn>(&T::playPredictiveSynchronizedSound); }

    void detour(
        IDimension&                          dimension,
        SharedTypes::Legacy::LevelSoundEvent type,
        Vec3 const&                          pos,
        Player*                              targetPlayer,
        int                                  data,
        ActorSoundIdentifier const&          actor,
        bool                                 isGlobal,
        std::optional<Vec3> const&           fireAtPosition
    ) {
        this->origin(dimension, type, pos, targetPlayer, data, actor, isGlobal, fireAtPosition);
        if (!this->mIsClientSide) return;
        onClientPredictedSound(SoundEventValue{type}, pos, data, actor, isGlobal, fireAtPosition);
    }
};

template <typename T = LevelSoundManager>
struct WindowsPlaybackPredictedSoundLegacy7ArgHook : game::MemberHookBase<
                                                         WindowsPlaybackPredictedSoundLegacy7ArgHook<T>,
                                                         T,
                                                         ll::memory::HookPriority::Normal,
                                                         void(
                                                             IDimension&,
                                                             SharedTypes::Legacy::LevelSoundEvent,
                                                             Vec3 const&,
                                                             Player*,
                                                             int,
                                                             ActorSoundIdentifier const&,
                                                             bool
                                                         )> {
    using Fn = void (T::*)(
        IDimension&,
        SharedTypes::Legacy::LevelSoundEvent,
        Vec3 const&,
        Player*,
        int,
        ActorSoundIdentifier const&,
        bool
    );

    static Fn identifier() { return static_cast<Fn>(&T::playPredictiveSynchronizedSound); }

    void detour(
        IDimension&                          dimension,
        SharedTypes::Legacy::LevelSoundEvent type,
        Vec3 const&                          pos,
        Player*                              targetPlayer,
        int                                  data,
        ActorSoundIdentifier const&          actor,
        bool                                 isGlobal
    ) {
        this->origin(dimension, type, pos, targetPlayer, data, actor, isGlobal);
        if (!this->mIsClientSide) return;
        onClientPredictedSound(SoundEventValue{type}, pos, data, actor, isGlobal, std::nullopt);
    }
};

bool hookClientWorldPredictedSound(bool enable) {
#if PLAYBACK_HAS_SOUND_EVENT_IDENTIFIER
    if constexpr (kHasSoundEventId8Arg<LevelSoundManager>) {
        return enable ? WindowsPlaybackPredictedSoundEventId8ArgHook<>::hook() == 0
                      : WindowsPlaybackPredictedSoundEventId8ArgHook<>::unhook();
    } else
#endif
        if constexpr (kHasLegacySound8Arg<LevelSoundManager>) {
        return enable ? WindowsPlaybackPredictedSoundLegacy8ArgHook<>::hook() == 0
                      : WindowsPlaybackPredictedSoundLegacy8ArgHook<>::unhook();
    } else {
        return enable ? WindowsPlaybackPredictedSoundLegacy7ArgHook<>::hook() == 0
                      : WindowsPlaybackPredictedSoundLegacy7ArgHook<>::unhook();
    }
}

} // namespace

// The End of the replay world would run a dragon fight like any other and spawn a dragon. That one is not part of the
// recording: it shows up in the replay with a boss bar of its own, and the replay refuses the spawn of a recorded
// actor that has the same runtime id. The fight is taken out for the tick, so it never runs there.
LL_TYPE_INSTANCE_HOOK(
    WindowsPlaybackEndTickHook,
    ll::memory::HookPriority::Normal,
    TheEndDimension,
    &TheEndDimension::$tick,
    void
) {
    if (!core::replay::isReplayWorldId(mLevel.getLevelId())) {
        origin();
        return;
    }
    // The fight's type is opaque here, so its pointer goes back without ever running a deleter.
    auto* const held = mDragonFight.release();
    origin();
    std::construct_at(&mDragonFight, held);
}

LL_TYPE_INSTANCE_HOOK(
    WindowsPlaybackLevelChunkHook,
    ll::memory::HookPriority::Normal,
    LegacyClientNetworkHandler,
    &LegacyClientNetworkHandler::$handle,
    void,
    NetworkIdentifier const&          source,
    std::shared_ptr<LevelChunkPacket> packet // NOLINT
) {
    auto& c = game::activeContext();
    if (c.onOwner()) c.networkHandler = this;
    if (packet && dropNativePacket(*packet, core::protocol::PacketIds::FullChunkData)) return;
    origin(source, packet);
}

LL_TYPE_INSTANCE_HOOK(
    WindowsPlaybackSubChunkHook,
    ll::memory::HookPriority::Normal,
    ClientNetworkHandler,
    &ClientNetworkHandler::$handle,
    void,
    NetworkIdentifier const& source,
    SubChunkPacket const&    packet
) {
    if (dropNativePacket(packet, core::protocol::PacketIds::SubChunkPacket)) {
        if (auto level = game::clientLevel()) level->notifySubChunkRequestManager(packet);
        return;
    }

    origin(source, packet);
}

LL_TYPE_INSTANCE_HOOK(
    WindowsPlaybackSetTimeHook,
    ll::memory::HookPriority::Normal,
    LegacyClientNetworkHandler,
    &LegacyClientNetworkHandler::$handle,
    void,
    NetworkIdentifier const& source,
    SetTimePacket const&     packet
) {
    if (dropNativePacket(packet, core::protocol::PacketIds::SetTime)) return;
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
    WindowsPlaybackActorSoundHook,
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
    if (mc::simulationMode().isolated) return;
    origin(dimension, type, pos, data, actor, isGlobal);
    if (mc::captureMode() != game::PacketCaptureMode::Recording) return;
    recordSynthesizedSoundEvent(SoundEventValue{type}, pos, data, actor, isGlobal, std::nullopt);
}

namespace detail {

bool hookClientWorld(bool enable) {
    auto& state = clientWorldHookState();

    auto allInstalled = [&] {
        return state.levelChunk && state.subChunk && state.setTime
            && state.soundHandlersInstalled() && state.endTick;
    };
    auto noneInstalled = [&] {
        return !state.levelChunk && !state.subChunk && !state.setTime && state.soundHandlersRemoved() && !state.endTick;
    };
    auto installAdaptive = [](bool& installed, bool (*hookFn)(bool)) {
        if (!installed) installed = hookFn(true);
        return installed;
    };
    auto removeAdaptive = [](bool& installed, bool (*hookFn)(bool)) {
        if (installed && hookFn(false)) installed = false;
    };
    auto installAll = [&] {
        return installHookFlag<WindowsPlaybackLevelChunkHook>(state.levelChunk)
            && installHookFlag<WindowsPlaybackSubChunkHook>(state.subChunk)
            && installHookFlag<WindowsPlaybackSetTimeHook>(state.setTime)
            && installAdaptive(state.predictedSound, &hookClientWorldPredictedSound)
            && installHookFlag<WindowsPlaybackActorSoundHook>(state.actorSound)
            && installHookFlag<WindowsPlaybackEndTickHook>(state.endTick);
    };
    auto removeAll = [&] {
        removeHookFlag<WindowsPlaybackEndTickHook>(state.endTick);
        removeHookFlag<WindowsPlaybackActorSoundHook>(state.actorSound);
        removeAdaptive(state.predictedSound, &hookClientWorldPredictedSound);
        removeHookFlag<WindowsPlaybackSetTimeHook>(state.setTime);
        removeHookFlag<WindowsPlaybackSubChunkHook>(state.subChunk);
        removeHookFlag<WindowsPlaybackLevelChunkHook>(state.levelChunk);
        return noneInstalled();
    };

    if (enable) {
        if (allInstalled()) return true;
        if (!installAll()) {
            bool removed = removeAll();
            log::error(game::activeContext(),
                "Unable to install client world hooks (LevelChunk={}, SubChunk={}, "
                "SetTime={}, soundHandlers={}, endTick={}, rollback={})",
                state.levelChunk,
                state.subChunk,
                state.setTime,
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
        log::error(game::activeContext(),
            "Unable to remove all client world hooks; runtime restoration={} "
            "(LevelChunk={}, SubChunk={}, SetTime={}, soundHandlers={}, endTick={})",
            restored,
            state.levelChunk,
            state.subChunk,
            state.setTime,
            state.soundHandlersInstalled(),
            state.endTick
        );
        return false;
    }
    return true;
}

} // namespace detail
} // namespace playback::platform::windows::recording
