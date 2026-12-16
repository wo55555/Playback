#include "WindowsNativeCaptureEvents.h"
#include "WindowsRecordingHooksInternal.h"

#include "playback/platform/windows/game/AdaptiveHook.h"
#include "playback/platform/windows/game/Services.h"
#include "playback/platform/windows/replay/WindowsReplayHookBridge.h"
#include "playback/ports/PlatformHost.h"
#include "playback/profiles/ActiveProfile.h"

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

namespace playback::platform::windows::recording {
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
    WindowsNativeCaptureEvents::instance()
        .emitSynthesizedPacket(static_cast<uint16_t>(sound.getId()), std::move(stream.mBuffer), mode);
}

void onClientChunkCompleted(ChunkPos const& pos, Dimension const& dimension) {
    // Integrated server dimensions share this hook in local worlds; only client chunks belong to recorder/replay state.
    if (!dimension.mLevel.isClientSide()) return;
    try {
        WindowsNativeCaptureEvents::instance().onCompletedChunk(pos, dimension);
    } catch (std::exception const& exception) {
        ports::logWarn("Unable to capture completed chunk ({}, {}): {}", pos.x, pos.z, exception.what());
    } catch (...) {
        ports::logWarn("Unable to capture completed chunk ({}, {})", pos.x, pos.z);
    }
    if (auto* replayBridge = tryActiveReplayHookBridge()) replayBridge->onLevelChunkHandled(pos, dimension);
}

void onClientPredictedSound(
    SoundEventValue const&      soundValue,
    Vec3 const&                 pos,
    int                         data,
    ActorSoundIdentifier const& actor,
    bool                        isGlobal,
    std::optional<Vec3> const&  fireAtPosition
) {
    auto& events = WindowsNativeCaptureEvents::instance();
    if (!events.isCaptureActive() || events.isCapturePaused()) return;
    recordSynthesizedSoundEvent(soundValue, pos, data, actor, isGlobal, fireAtPosition);
}

template <typename T = ClientNetworkHandler>
struct WindowsPlaybackClientChunkHandledHook : game::MemberHookBase<
                                                   WindowsPlaybackClientChunkHandledHook<T>,
                                                   T,
                                                   ll::memory::HookPriority::Normal,
                                                   void(NetworkIdentifier const&, ChunkPos const&, Dimension const&)> {
    static auto identifier() { return &T::onChunkHandleCompleted; }

    void detour(NetworkIdentifier const& source, ChunkPos const& pos, Dimension const& dimension) {
        this->origin(source, pos, dimension);
        onClientChunkCompleted(pos, dimension);
    }
};

// 26.40+ inlines network completion; observe the dimension's loaded-column lifecycle instead.
template <typename T = Dimension>
struct WindowsPlaybackDimensionChunkLoadedHook : game::MemberHookBase<
                                                     WindowsPlaybackDimensionChunkLoadedHook<T>,
                                                     T,
                                                     ll::memory::HookPriority::Normal,
                                                     void(ChunkSource&, LevelChunk&)> {
    static auto identifier() { return &T::$onChunkLoaded; }

    void detour(ChunkSource& source, LevelChunk& levelChunk) {
        this->origin(source, levelChunk);
        // `this` points at the LevelListener base here, so the chunk's own back-reference is the usable Dimension.
        onClientChunkCompleted(*levelChunk.mPosition, levelChunk.mDimension);
    }
};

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

bool hookClientWorldChunk(bool enable) {
    if constexpr (profiles::kActiveProfile.quirks.useDimensionChunkLoadedHook) {
        return enable ? WindowsPlaybackDimensionChunkLoadedHook<>::hook() == 0
                      : WindowsPlaybackDimensionChunkLoadedHook<>::unhook();
    } else {
        return enable ? WindowsPlaybackClientChunkHandledHook<>::hook() == 0
                      : WindowsPlaybackClientChunkHandledHook<>::unhook();
    }
}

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

LL_TYPE_INSTANCE_HOOK(
    WindowsPlaybackDimensionConstructorHook,
    ll::memory::HookPriority::Normal,
    Dimension,
    &Dimension::$ctor,
    void*,
    DimensionArguments&& arguments
) {
    if (auto* replayBridge = tryActiveReplayHookBridge()) replayBridge->configureReplayDimension(arguments);
    return origin(std::move(arguments));
}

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
    auto* replayBridge = tryActiveReplayHookBridge();
    if (!replayBridge || !replayBridge->isReplayWorldLevelId(mLevel.getLevelId())) {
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
    auto* replayBridge = tryActiveReplayHookBridge();
    if (replayBridge && replayBridge->shouldIsolateChunkPackets()) {
        replayBridge->captureNetworkContext(*this);
        if (!packet) {
            origin(source, packet);
            return;
        }
        if (!replayBridge->isInjectingPacket(packet.get())) {
            auto const& pos             = *packet->mPos;
            auto const  packetDimension = static_cast<DimensionType const&>(packet->mDimensionId);
            if (replayBridge->shouldSuppressNativeChunk(pos, packetDimension)) {
                return;
            }
        }

        origin(source, packet);
        return;
    }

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
    auto* replayBridge = tryActiveReplayHookBridge();
    if (replayBridge && replayBridge->shouldIsolateChunkPackets()) {
        if (replayBridge->isInjectingPacket(&packet)) {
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
            if (replayBridge->shouldSuppressNativeChunk(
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
    WindowsPlaybackSetTimeHook,
    ll::memory::HookPriority::Normal,
    LegacyClientNetworkHandler,
    &LegacyClientNetworkHandler::$handle,
    void,
    NetworkIdentifier const& source,
    SetTimePacket const&     packet
) {
    auto* replayBridge = tryActiveReplayHookBridge();
    if (replayBridge && replayBridge->isIsolatingReplayWorld() && !replayBridge->isInjectingPacket(&packet)) return;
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
    if (auto* replayBridge = tryActiveReplayHookBridge(); replayBridge && replayBridge->isIsolatingReplayWorld())
        return;
    origin(dimension, type, pos, data, actor, isGlobal);
    auto& events = WindowsNativeCaptureEvents::instance();
    if (!events.isCaptureActive() || events.isCapturePaused()) return;
    recordSynthesizedSoundEvent(SoundEventValue{type}, pos, data, actor, isGlobal, std::nullopt);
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
    auto installAdaptive = [](bool& installed, bool (*hookFn)(bool)) {
        if (!installed) installed = hookFn(true);
        return installed;
    };
    auto removeAdaptive = [](bool& installed, bool (*hookFn)(bool)) {
        if (installed && hookFn(false)) installed = false;
    };
    auto installAll = [&] {
        return installHookFlag<WindowsPlaybackDimensionConstructorHook>(state.dimensionConstructor)
            && installHookFlag<WindowsPlaybackLevelChunkHook>(state.levelChunk)
            && installHookFlag<WindowsPlaybackSubChunkHook>(state.subChunk)
            && installHookFlag<WindowsPlaybackSetTimeHook>(state.setTime)
            && installAdaptive(state.completion, &hookClientWorldChunk)
            && installAdaptive(state.predictedSound, &hookClientWorldPredictedSound)
            && installHookFlag<WindowsPlaybackActorSoundHook>(state.actorSound)
            && installHookFlag<WindowsPlaybackEndTickHook>(state.endTick);
    };
    auto removeAll = [&] {
        removeHookFlag<WindowsPlaybackEndTickHook>(state.endTick);
        removeHookFlag<WindowsPlaybackActorSoundHook>(state.actorSound);
        removeAdaptive(state.predictedSound, &hookClientWorldPredictedSound);
        removeAdaptive(state.completion, &hookClientWorldChunk);
        removeHookFlag<WindowsPlaybackSetTimeHook>(state.setTime);
        removeHookFlag<WindowsPlaybackSubChunkHook>(state.subChunk);
        removeHookFlag<WindowsPlaybackLevelChunkHook>(state.levelChunk);
        removeHookFlag<WindowsPlaybackDimensionConstructorHook>(state.dimensionConstructor);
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
} // namespace playback::platform::windows::recording
