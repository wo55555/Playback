// Unified Minecraft SDK compatibility layer across 26.10..26.60+.
// Uses compile-time SDK capability detection (`requires` / `__has_include`) and `profiles::kActiveProfile`
// bindings instead of per-version source variants.

// Must precede any mc/ header that forward-declares or references IOptionRegistry.
// On 26.20, the SDK ships an empty stub for mc/client/options/IOptionRegistry.h, so use the repo-local header.
#if __has_include("mc/client/options/IOptions.h")
#include "mc/client/options/IOptions.h"
#elif __has_include("mc/world/effect/MobEffectIds.h")
#include "mc/client/options/IOptionRegistry.h"
#else
#include "mc-external/IOptionRegistry.h"
#endif

#include "playback/core/protocol/PacketIds.h"
#include "playback/utils/AbiCompat.h"
#include "playback/platform/windows/game/compat/OptionsCompat.h"
#include "playback/platform/windows/game/sym/GameSymbols.h"
#include "playback/core/protocol/CustomPacketFilter.h"
#include "playback/platform/windows/game/AdaptiveHook.h"
#include "playback/platform/windows/game/compat/ClientLevelCompat.h"
#include "playback/platform/windows/game/compat/EntityCompat.h"
#include "playback/platform/windows/game/compat/McSdkCompat.h"
#include "playback/platform/windows/game/compat/RenderCompat.h"
#include "playback/platform/windows/game/compat/SdkCompat.h"
#include "playback/platform/windows/game/compat/SubChunkCompat.h"
#include "playback/platform/windows/game/sym/SignatureResolve.h"
#include "playback/platform/windows/hooks/GuiScaleHooks.h"
#include "playback/platform/windows/mc/Context.h"
#include "playback/platform/windows/runtime/VtablePatch.h"
#include "playback/utils/Log.h"
#include "playback/profiles/ActiveProfile.h"

#include "ll/api/memory/Hook.h"
#if __has_include("ll/api/network/packet/Packet.h")
#include "ll/api/network/packet/Packet.h"
#endif
#if __has_include("ll/api/utils/HashUtils.h")
#include "ll/api/utils/HashUtils.h"
#endif

#include "mc/client/game/ClientInstance.h"
#if __has_include("mc/client/network/ClientNetworkHandler.h")
#include "mc/client/network/ClientNetworkHandler.h"
#endif
#if __has_include("mc/client/network/LegacyClientNetworkHandler.h")
#include "mc/client/network/LegacyClientNetworkHandler.h"
#endif
#include "mc/client/settings/DataProvider.h"
#include "mc/client/settings/IBooleanDataProvider.h"
#include "mc/common/Common.h"
#if __has_include("mc/common/StringConstants.h")
#include "mc/common/StringConstants.h"
#endif
#include "mc/deps/core/file/Path.h"
#if __has_include("mc/deps/core/file/PathView.h")
#include "mc/deps/core/file/PathView.h"
#endif
#include "mc/deps/core/math/Vec3.h"
#include "mc/deps/core/string/HashedString.h"
#include "mc/deps/core/utility/ReadOnlyBinaryStream.h"
#include "mc/deps/ecs/gamerefs_entity/GameRefsEntity.h"
#if __has_include("mc/entity/components/InsideBlockComponent.h")
#include "mc/entity/components/InsideBlockComponent.h"
#endif
#include "mc/entity/systems/ClientLoadingProgressTickingSystem.h"
#include "mc/network/MinecraftPacketIds.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/network/NetworkIdentifier.h"
#include "mc/network/Packet.h"
#if __has_include("mc/network/packet/CorrectPlayerMovePredictionPacket.h")
#include "mc/network/packet/CorrectPlayerMovePredictionPacket.h"
#endif
#include "mc/network/packet/GameRulesChangedPacket.h"
#if __has_include("mc/network/packet/MovePlayerPacket.h")
#include "mc/network/packet/MovePlayerPacket.h"
#endif
#include "mc/options/option_types/OptionID.h"
#include "mc/resources/IContentAccessibilityProvider.h"
#include "mc/resources/IResourcePackRepository.h"
#include "mc/resources/PackInstance.h"
#include "mc/resources/ResourcePack.h"
#include "mc/resources/ResourcePackManager.h"
#include "mc/resources/ResourcePackRepository.h"
#include "mc/world/actor/Actor.h"
#if __has_include("mc/world/actor/player/SerializedSkinImpl.h")
#include "mc/world/actor/player/SerializedSkinImpl.h"
#endif
#if __has_include("mc/world/actor/player/TrustedSkinFlag.h")
#include "mc/world/actor/player/TrustedSkinFlag.h"
#endif
#include "mc/world/actor/provider/SynchedActorDataAccess.h"
#include "mc/world/attribute/Attribute.h"
#include "mc/world/attribute/AttributeInstance.h"
#include "mc/world/attribute/AttributeInstanceConstRef.h"
#include "mc/world/attribute/AttributeInstanceRef.h"
#include "mc/world/attribute/BaseAttributeMap.h"
#if __has_include("mc/world/effect/MobEffectIds.h")
#include "mc/world/effect/MobEffectIds.h"
#endif
#include "mc/world/item/ItemStack.h"
#include "mc/world/item/NetworkItemStackDescriptor.h"
#include "mc/world/level/BlockPalette.h"
#include "mc/world/level/BlockSourceListener.h"
#include "mc/world/level/DaylightCycle.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/block/Block.h"
#include "mc/world/level/block/BlockRenderLayer.h"
#include "mc/world/level/block/BlockType.h"
#include "mc/world/level/block/TintMethod.h"
#if __has_include("mc/world/level/block/VanillaBlockTypeIds.h")
#include "mc/world/level/block/VanillaBlockTypeIds.h"
#endif
#include "mc/world/level/block/actor/BlockActor.h"
#include "mc/world/level/block/components/BlockComponentDescription.h"
#include "mc/world/level/block/components/BlockComponentStorageFinalizer.h"
#include "mc/world/level/block/components/BlockGeometryDescription.h"
#include "mc/world/level/block/components/BlockMaterialInstance.h"
#include "mc/world/level/block/components/BlockMaterialInstancesDescription.h"
#if __has_include("mc/world/level/block/components/BlockRendererDescription.h")
#include "mc/world/level/block/components/BlockRendererDescription.h"
#endif
#if __has_include("mc/world/level/block/components/BlockRendererName.h")
#include "mc/world/level/block/components/BlockRendererName.h"
#endif
#if __has_include("mc/world/level/block/components/BlockTransformationComponent.h")
#include "mc/world/level/block/components/BlockTransformationComponent.h"
#endif
#include "mc/world/level/block/components/BlockTypeComponentStorageFinalizer.h"
#include "mc/world/level/block/registry/BlockTypeRegistry.h"
#if __has_include("mc/world/level/chunk/SubChunkStorage.h")
#include "mc/world/level/chunk/SubChunkStorage.h"
#endif
#include "mc/world/level/storage/GameRule.h"
#include "mc/world/level/storage/GameRules.h"
#include "mc/world/level/storage/LevelData.h"
#include "mc/world/level/storage/LevelDataValue.h"

#include <array>
#include <atomic>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <set>
#include <shared_mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace playback::game::compat {

namespace {

#if __has_include("ll/api/network/packet/runtime/RuntimePacket.h")
static_assert(
    playback::packet::hashCustomPacketId("levilamina:register", 0) == ll::hash_utils::doHash("levilamina:register")
);
static_assert(
    playback::packet::hashCustomPacketId("compat:test", 3)
    == static_cast<uint64_t>(
        ll::hash_utils::HashCombiner{ll::hash_utils::doHash("compat:test")}.add(uint32_t{3}).hash()
    )
);
#else
static_assert(
    playback::packet::hashCustomPacketId("levilamina:register", 0)
    == ll::network::makePacketRuntimeId("levilamina:register", 0)
);
static_assert(
    playback::packet::hashCustomPacketId("compat:test", 3) == ll::network::makePacketRuntimeId("compat:test", 3)
);
#endif

// --- LevelData / DaylightCycle ---

template <class LevelDataT>
[[nodiscard]] bool isDaylightCycleLockedFromValues(LevelDataT const& levelData) {
    auto const findDaylightCycle = [](auto const& values) -> std::optional<DaylightCycle> {
        for (auto const& [key, entry] : values) {
            if (auto const* cycle = std::get_if<DaylightCycle>(&entry.mValue.get())) {
                return *cycle;
            }
        }
        return std::nullopt;
    };
    auto const          overrideCycle = findDaylightCycle(*levelData.mOverrides);
    DaylightCycle const daylightCycle =
        overrideCycle ? *overrideCycle : findDaylightCycle(*levelData.mValues).value_or(DaylightCycle::Normal);
    return daylightCycle != DaylightCycle::Normal;
}

struct ActiveVtableCall {
    explicit ActiveVtableCall(std::atomic_uint& calls) noexcept : count(calls) { count.fetch_add(1); }
    ~ActiveVtableCall() { count.fetch_sub(1); }

    ActiveVtableCall(ActiveVtableCall const&)            = delete;
    ActiveVtableCall& operator=(ActiveVtableCall const&) = delete;

private:
    std::atomic_uint& count;
};

// unwrapAll keeps originals available and releases the patcher lock. Even with no slots left to
// restore, a retry must wait for detours still executing the original or their callback.
[[nodiscard]] bool waitForVtableCalls(std::atomic_uint const& calls) {
    auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (calls.load() != 0) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

// --- Options ---

using OptionsInterface = std::remove_cvref_t<decltype(std::declval<ClientInstance&>().getOptions())>;

template <class OptionsT>
struct HideHudVtableHook {
    using GetHideHudFn = bool (*)(OptionsT const*);

    inline static std::atomic_uint activeCalls{0};

    static runtime::VtableSlotPatcher<GetHideHudFn>& patcher() {
        static runtime::VtableSlotPatcher<GetHideHudFn> instance;
        return instance;
    }

    static std::atomic<bool (*)()>& predicate() {
        static std::atomic<bool (*)()> fn{nullptr};
        return fn;
    }

    static std::optional<std::size_t> slot() {
        static std::optional<std::size_t> const index = []() -> std::optional<std::size_t> {
            auto const resolved = runtime::resolveVtableIndex(&OptionsT::getHideHud);
            if (!resolved) {
                playback::log::warn(game::activeContext(), "Unable to resolve getHideHud vtable slot; mod HUD hide-HUD sync disabled");
                return std::nullopt;
            }
            return resolved;
        }();
        return index;
    }

    static bool detour(OptionsT const* self) {
        ActiveVtableCall   activeCall(activeCalls);
        GetHideHudFn const original = patcher().findOriginal(*reinterpret_cast<void** const*>(self));
        bool const         hidden   = original ? original(self) : false;
        if (hidden) return true;
        auto const fn = predicate().load(std::memory_order_acquire);
        return fn ? fn() : false;
    }

    [[nodiscard]] static bool wrap(OptionsT const& options, bool (*shouldForceHideHud)()) {
        auto const slotIndex = slot();
        if (!slotIndex || !patcher().wrap(*reinterpret_cast<void** const*>(&options), *slotIndex, &detour)) {
            predicate().store(nullptr, std::memory_order_release);
            return false;
        }
        predicate().store(shouldForceHideHud, std::memory_order_release);
        return true;
    }

    [[nodiscard]] static bool unwrap() {
        if (!patcher().empty()) {
            auto const slotIndex = slot();
            if (!slotIndex || !patcher().unwrapAll(*slotIndex, &detour)) return false;
        }
        if (!waitForVtableCalls(activeCalls)) {
            playback::log::error(game::activeContext(), "Timed out waiting for active getHideHud calls to drain");
            return false;
        }
        predicate().store(nullptr, std::memory_order_release);
        return true;
    }
};

template <class T>
concept HasEcoModeAccessor = requires(T& options, bool value) {
    options.setEcoMode(value);
    { options.getEcoMode() } -> std::convertible_to<bool>;
};

template <class Id>
concept HasEcoModeId = requires { Id::EcoMode; };

template <class O>
class EcoModeOption {
public:
    explicit EcoModeOption(O& options) : mOptions(options) {
        if constexpr (!HasEcoModeAccessor<O>) openProvider(options);
    }

    [[nodiscard]] bool available() const {
        if constexpr (HasEcoModeAccessor<O>) return true;
        else return mProvider != nullptr;
    }

    [[nodiscard]] bool get() {
        if constexpr (HasEcoModeAccessor<O>) return mOptions.getEcoMode();
        else return mProvider->getValue();
    }

    [[nodiscard]] bool set(bool value) {
        if constexpr (HasEcoModeAccessor<O>) {
            mOptions.setEcoMode(value);
            return mOptions.getEcoMode() == value;
        } else {
            mProvider->setValue(value);
            return mProvider->getValue() == value;
        }
    }

private:
    template <class Id = OptionID>
    void openProvider(O& options) {
        if constexpr (HasEcoModeId<Id>) {
            auto provider = Settings::DataProvider::createBooleanDataProvider(Id::EcoMode, options);
            if (provider && *provider && (*provider)->canModify()) mProvider = std::move(*provider);
        }
    }

    O&                                              mOptions;
    std::unique_ptr<Settings::IBooleanDataProvider> mProvider;
};

// --- SubChunk ---

template <class BlockActorT, class LevelChunkT>
void clearBlockEntitiesInSubChunkManual(LevelChunkT& chunk, short absY, ::BlockSource& region) {
    int const                                 minY = static_cast<int>(absY) * 16;
    int const                                 maxY = minY + 15;
    std::vector<std::shared_ptr<BlockActorT>> removedBlockEntities;
    {
        std::lock_guard lock(*chunk.mBlockEntityAccessLock);
        auto const&     blockEntities = chunk.mBlockEntities->mMap.get();
        if (!blockEntities.empty()) {
            ::BlockPos const        chunkMin = *chunk.mMin;
            std::vector<::BlockPos> positions;
            for (auto const& [localPos, actor] : blockEntities) {
                ::BlockPos const worldPos = actor ? actor->getPosition()
                                                  : ::BlockPos{
                                                        chunkMin.x + static_cast<int>(localPos.x),
                                                        chunkMin.y + static_cast<int>(localPos.y.mVal),
                                                        chunkMin.z + static_cast<int>(localPos.z),
                                                    };
                if (worldPos.y >= minY && worldPos.y <= maxY) {
                    positions.emplace_back(worldPos);
                }
            }
            removedBlockEntities.reserve(positions.size());
            for (auto const& pos : positions) {
                if (auto removed = chunk.removeBlockEntity(pos)) {
                    removedBlockEntities.emplace_back(std::move(removed));
                }
            }
        }
    }
    for (auto const& removed : removedBlockEntities) {
        if (removed) {
            removed->onRemoved(region);
        }
    }
}

template <class SubChunkT>
void touchSubChunkDirtyTicksManual(SubChunkT& sc) {
    auto& dt = *sc.mDirtyTicksCounter;
    if (dt.totalTime < 0) dt.totalTime = 0;
    dt.lastChange = dt.totalTime;
}

template <class RegionT>
void fireBlockSourceAreaChangedViaListeners(RegionT& region, ::BlockPos const& minPos, ::BlockPos const& maxPos) {
    for (auto* listener : *region.mListeners) {
        if (listener) {
            listener->onAreaChanged(region, minPos, maxPos);
        }
    }
}

// --- Packet read & client move-isolation hooks ---

PacketReadHooksCallbacks gPacketReadCallbacks{};
std::shared_mutex        gPacketReadMutex;
std::atomic_bool         gPacketReadPatchFailed{false};

template <class PacketT>
struct PacketReadVtableCapture {
    using OnPacketReadFn = void (*)(::Packet const*, char const*, std::size_t, bool);
    using PacketReadSret =
        compat::MemberSret<Bedrock::Result<void>, PacketT, ReadOnlyBinaryStream&, cereal::ReflectionCtx const&>;
    using PacketReadFn = typename PacketReadSret::FnPtr;

    inline static std::atomic_uint activeCalls{0};

    static std::atomic<OnPacketReadFn>& callback() {
        static std::atomic<OnPacketReadFn> fn{nullptr};
        return fn;
    }

    static std::optional<std::size_t> slot() {
        static std::optional<std::size_t> const index = []() -> std::optional<std::size_t> {
            auto const resolved = runtime::resolveVtableIndex(
                static_cast<Bedrock::Result<void> (PacketT::*)(ReadOnlyBinaryStream&, cereal::ReflectionCtx const&)>(
                    &PacketT::read
                )
            );
            if (!resolved) {
                playback::log::error(game::activeContext(), "Unable to resolve Packet::read vtable slot; packet read hook disabled");
                return std::nullopt;
            }
            return resolved;
        }();
        return index;
    }

    static runtime::VtableSlotPatcher<PacketReadFn>& readers() {
        static runtime::VtableSlotPatcher<PacketReadFn> instance;
        return instance;
    }

    static typename PacketReadSret::ReturnStorage readPacket(
        PacketT*                               packet,
        typename PacketReadSret::Origin const& callOriginal,
        ReadOnlyBinaryStream&                  stream,
        cereal::ReflectionCtx const&           reflectionCtx
    ) {
        PacketReadFn const original = readers().findOriginal(*reinterpret_cast<void** const*>(packet));
        auto const         begin    = stream.mReadPointer;
        typename PacketReadSret::ReturnStorage result = callOriginal(original, stream, reflectionCtx);
        if (auto const fn = callback().load(std::memory_order_acquire);
            fn && stream.mView.data() && begin <= stream.mReadPointer && stream.mReadPointer <= stream.mView.size()) {
            fn(packet, stream.mView.data() + begin, stream.mReadPointer - begin, static_cast<bool>(result));
        }
        return result;
    }

    // Deduce the exact ABI from PacketReadFn so the guard also spans the outer sret thunk.
    template <class Result, class... Args>
    static Result detour(Args... args) {
        ActiveVtableCall activeCall(activeCalls);
        return PacketReadSret::template detour<&readPacket>(std::forward<Args>(args)...);
    }

    static void setCallback(OnPacketReadFn fn) { callback().store(fn, std::memory_order_release); }

    [[nodiscard]] static bool wrap(PacketT const& packet) {
        auto const slotIndex = slot();
        return slotIndex && readers().wrap(*reinterpret_cast<void** const*>(&packet), *slotIndex, &detour);
    }

    [[nodiscard]] static bool unwrap() {
        if (!readers().empty()) {
            auto const slotIndex = slot();
            if (!slotIndex || !readers().unwrapAll(*slotIndex, &detour)) return false;
        }
        if (!waitForVtableCalls(activeCalls)) {
            playback::log::error(game::activeContext(), "Timed out waiting for active Packet::read calls to drain");
            return false;
        }
        setCallback(nullptr);
        return true;
    }
};

struct PlaybackCreatePacketHook : game::StaticHookBase<
                                      PlaybackCreatePacketHook,
                                      ll::memory::HookPriority::Highest,
                                      std::shared_ptr<::Packet>(MinecraftPacketIds)> {
    using Base = game::StaticHookBase<
        PlaybackCreatePacketHook,
        ll::memory::HookPriority::Highest,
        std::shared_ptr<::Packet>(MinecraftPacketIds)>;

    static constexpr typename Base::OriginFn identifier() noexcept { return &MinecraftPackets::createPacket; }

    static std::shared_ptr<::Packet> detour(MinecraftPacketIds id) {
        auto packet = PlaybackCreatePacketHook::origin(id);
        if (packet) {
            std::shared_lock lock(gPacketReadMutex);
            if (!gPacketReadCallbacks.wrapDispatcher || gPacketReadPatchFailed.load()) return packet;
            gPacketReadCallbacks.wrapDispatcher(packet->mHandler);
            if (!PacketReadVtableCapture<::Packet>::wrap(*packet) && !gPacketReadPatchFailed.exchange(true)) {
                playback::log::error(game::activeContext(), "Unable to patch Packet::read; network capture is unhealthy");
            }
        }
        return packet;
    }
};

template <typename PacketT = ::Packet>
struct PlaybackPacketReadHook
: game::MemberHookBase<
      PlaybackPacketReadHook<PacketT>,
      PacketT,
      ll::memory::HookPriority::Highest,
      Bedrock::Result<void>(ReadOnlyBinaryStream&, cereal::ReflectionCtx const&, SubClientId const&)> {
    using Base = game::MemberHookBase<
        PlaybackPacketReadHook<PacketT>,
        PacketT,
        ll::memory::HookPriority::Highest,
        Bedrock::Result<void>(ReadOnlyBinaryStream&, cereal::ReflectionCtx const&, SubClientId const&)>;

    static constexpr typename Base::OriginFn identifier() noexcept { return &PacketT::readNoHeader; }

    Bedrock::Result<void>
    detour(ReadOnlyBinaryStream& stream, cereal::ReflectionCtx const& reflectionCtx, SubClientId const& subId) {
        {
            std::shared_lock lock(gPacketReadMutex);
            if (gPacketReadCallbacks.wrapDispatcher) gPacketReadCallbacks.wrapDispatcher(this->mHandler);
        }
        auto const begin  = stream.mReadPointer;
        auto       result = this->origin(stream, reflectionCtx, subId);
        std::shared_lock lock(gPacketReadMutex);
        if (gPacketReadCallbacks.onPacketRead && stream.mView.data() && begin <= stream.mReadPointer
            && stream.mReadPointer <= stream.mView.size()) {
            gPacketReadCallbacks.onPacketRead(
                this,
                stream.mView.data() + begin,
                stream.mReadPointer - begin,
                static_cast<bool>(result)
            );
        }
        return result;
    }
};

#if __has_include("mc/client/network/ClientNetworkHandler.h")                                                          \
                  && __has_include("mc/client/network/LegacyClientNetworkHandler.h") && __has_include("mc/network/packet/CorrectPlayerMovePredictionPacket.h") && __has_include("mc/network/packet/MovePlayerPacket.h")
template <typename HandlerT = ::ClientNetworkHandler>
struct PlaybackCorrectPlayerMovePredictionHook
: game::MemberHookBase<
      PlaybackCorrectPlayerMovePredictionHook<HandlerT>,
      HandlerT,
      ll::memory::HookPriority::High,
      void(NetworkIdentifier const&, CorrectPlayerMovePredictionPacket const&)> {
    using Base = game::MemberHookBase<
        PlaybackCorrectPlayerMovePredictionHook<HandlerT>,
        HandlerT,
        ll::memory::HookPriority::High,
        void(NetworkIdentifier const&, CorrectPlayerMovePredictionPacket const&)>;

    static constexpr typename Base::OriginFn identifier() noexcept { return &HandlerT::$handle; }

    void detour(NetworkIdentifier const& source, CorrectPlayerMovePredictionPacket const& packet) {
        core::protocol::ReplayPacketIsolationContext context;
        context.replayActive = platform::windows::mc::isolate(&packet);
        if (context.replayActive) {
            bool const nonSpectator       = game::isNonSpectatorSession(game::client::sessionState(game::activeContext()));
            context.filterMovementPackets = !nonSpectator;
        }
        if (core::protocol::decideReplayPacketIsolation(
                context,
                static_cast<uint16_t>(MinecraftPacketIds::CorrectPlayerMovePredictionPacket)
            )
            == core::protocol::ReplayPacketIsolation::Drop) {
            return;
        }
        this->origin(source, packet);
    }
};

template <typename HandlerT = ::LegacyClientNetworkHandler>
struct PlaybackMovePlayerHook : game::MemberHookBase<
                                    PlaybackMovePlayerHook<HandlerT>,
                                    HandlerT,
                                    ll::memory::HookPriority::High,
                                    void(NetworkIdentifier const&, MovePlayerPacket const&)> {
    using Base = game::MemberHookBase<
        PlaybackMovePlayerHook<HandlerT>,
        HandlerT,
        ll::memory::HookPriority::High,
        void(NetworkIdentifier const&, MovePlayerPacket const&)>;

    static constexpr typename Base::OriginFn identifier() noexcept { return &HandlerT::$handle; }

    void detour(NetworkIdentifier const& source, MovePlayerPacket const& packet) {
        auto const mode = platform::windows::mc::simulationMode();
        core::protocol::ReplayPacketIsolationContext context;
        context.replayActive               = mode.isolated;
        context.worldJoined                = mode.joined;
        context.dimensionTransitionPending = mode.joined && mode.dimensionTransitionPending;
        context.injected                   = game::Context::syntheticPacket == &packet;
        if (context.replayActive && !context.injected) {
            bool const nonSpectator       = game::isNonSpectatorSession(game::client::sessionState(game::activeContext()));
            context.filterMovementPackets = !nonSpectator;
        }
        if (core::protocol::decideReplayPacketIsolation(context, static_cast<uint16_t>(MinecraftPacketIds::MovePlayer))
            == core::protocol::ReplayPacketIsolation::Drop) {
            return;
        }
        this->origin(source, packet);
    }
};
#endif

// --- ResourcePackRepository cache removal ---

template <class RepoT>
void finalizeCachePackRemovalFromCache(RepoT& repo) {
    using MapT = std::remove_cvref_t<decltype(*repo.mTempCacheContentKeys)>;
    using KeyT = typename MapT::key_type;
    if constexpr (std::is_default_constructible_v<std::hash<KeyT>>) {
        auto contentKeys = *repo.mTempCacheContentKeys;
        repo.removePacksLoadedFromCache();
        *repo.mTempCacheContentKeys = std::move(contentKeys);
        repo.mContentAccessibility->setTempContentKeys(*repo.mTempCacheContentKeys);
    } else {
        repo.removePacksLoadedFromCache();
    }
}

// --- Attributes ---

template <class BaseAttrMapT>
[[nodiscard]] bool isValidAttributeInstanceWithSentinel(AttributeInstance const* ptr) {
    return ptr != nullptr && ptr != &BaseAttrMapT::mInvalidInstance();
}

template <class ActorT, class BaseAttrMapT>
[[nodiscard]] AttributeInstance const*
findActorAttributeInstanceWithSentinel(ActorT& actor, Attribute const& attribute) {
    auto const  instance = actor.getAttribute(attribute);
    auto const* ptr      = instance.mPtr;
    return isValidAttributeInstanceWithSentinel<BaseAttrMapT>(ptr) ? ptr : nullptr;
}

// --- Block registration & visual injection ---

template <class LevelT, class RegistryT>
void rebuildBlockPaletteFromDefinitionsImpl(
    LevelT&                         level,
    RegistryT&                      registry,
    std::vector<std::string> const& blockNames
) {
    auto& palette = level.getBlockPalette();
    palette.initFromBlockDefinitions();
    palette.cacheBlockComponentData();
    for (auto const& name : blockNames) {
        auto blockType = registry.lookupByName(HashedString{name}, false);
        if (!blockType) continue;
        for (auto const& permutation : *blockType->mBlockPermutations) {
            if (permutation) permutation->cacheComponentData();
        }
    }
}

template <class GeometryDescT, class MaterialDescT>
[[nodiscard]] BlockVisualInjectCounts injectBlockVisualComponentsDirect(
    std::vector<BlockVisualInjectItem> const& items,
    GeometryDescT const*                      legacyFullBlockGeometry
) {
    BlockVisualInjectCounts counts{};
    for (auto const& item : items) {
        if (!item.blockType) continue;
        auto& type = *item.blockType;

        auto inject = [&type](auto const& description) {
            type.mComponents->mAllowComponentReplacement = true;
            description.$initializeComponent(*type.mComponents);
            BlockTypeComponentStorageFinalizer{}.finalizeComponentData(type);

            for (auto const& permutation : *type.mBlockPermutations) {
                if (!permutation) continue;
                permutation->mComponents->mAllowComponentReplacement = true;
                description.$initializeComponent(*permutation->mComponents);
                BlockComponentStorageFinalizer{}.finalizeComponentData(*permutation);
            }
        };

        if (item.materialDescription) {
            if (item.geometryDescription) {
                inject(*reinterpret_cast<GeometryDescT const*>(item.geometryDescription));
            }
            inject(*reinterpret_cast<MaterialDescT const*>(item.materialDescription));
            ++counts.modern;
            continue;
        }

        if (!item.legacyTexture) continue;

        MaterialDescT const material{
            *item.legacyTexture,
            BlockRenderLayer::RenderlayerOpaque,
            1.0f,
            true,
            TintMethod::None,
            false,
            false,
            false,
            false
        };
        if (legacyFullBlockGeometry) {
            inject(*legacyFullBlockGeometry);
        }
        inject(material);
        ++counts.legacy;
    }
    return counts;
}

#if __has_include("mc/world/level/block/components/BlockRendererDescription.h")                                        \
                  && __has_include("mc/world/level/block/components/BlockRendererName.h") && __has_include("mc/world/level/block/components/BlockTransformationComponent.h")
template <class GeometryDescT, class MaterialDescT>
[[nodiscard]] BlockVisualInjectCounts
injectBlockVisualComponentsLegacyFullBlock(std::vector<BlockVisualInjectItem> const& items) {
    // Geometry-less blocks fall back to BlockGraphics on 26.10, so legacy cubes get full_block geometry.
    alignas(16) std::array<std::byte, 512> fullBlockGeometryStorage{};
    auto&              fullBlockGeometry = *reinterpret_cast<GeometryDescT*>(fullBlockGeometryStorage.data());
    HashedString const noCullingName;
    std::variant<bool, std::set<HashedString>> const uvLock{false};
    BlockRendererDescription const                   renderer{
        BlockRendererName::Default,
        ::Vec3{},
        BlockTransformationComponent::RotationType{0, 0, 0, ::Vec3{0.5f}},
        ::Vec3::ONE()
    };
    fullBlockGeometry.$ctor(
        GeometryDescT::FULL_BLOCK_GEO_NAME(),
        noCullingName,
        GeometryDescT::CULLING_SHAPE_DEFAULT(),
        GeometryDescT::CULLING_LAYER_UNDEFINED(),
        uvLock,
        renderer,
        false
    );
    struct FullBlockGeometryGuard {
        GeometryDescT& desc;
        ~FullBlockGeometryGuard() { desc.$dtor(); }
    } guard{fullBlockGeometry};

    return injectBlockVisualComponentsDirect<GeometryDescT, MaterialDescT>(items, &fullBlockGeometry);
}
#endif

template <class ComponentDescT>
[[nodiscard]] BlockVisualInjectCounts
injectBlockVisualComponentsWithContext(std::vector<BlockVisualInjectItem> const& items) {
    BlockVisualInjectCounts counts{};
    for (auto const& item : items) {
        if (!item.blockType) continue;
        auto& type = *item.blockType;

        auto inject = [&type](ComponentDescT const& description) {
            auto initialize = [&](BlockComponentStorage& storage) {
                struct {
                    BlockComponentStorage* storage;
                    BlockType*             blockType;
                } layout{&storage, &type};
                static_assert(sizeof(layout) == sizeof(typename ComponentDescT::InitializationContext));
                description.initializeComponent(
                    *reinterpret_cast<typename ComponentDescT::InitializationContext*>(&layout)
                );
            };

            type.mComponents->mAllowComponentReplacement = true;
            initialize(*type.mComponents);
            BlockTypeComponentStorageFinalizer{}.finalizeComponentData(type);

            for (auto const& permutation : *type.mBlockPermutations) {
                if (!permutation) continue;
                permutation->mComponents->mAllowComponentReplacement = true;
                initialize(*permutation->mComponents);
                BlockComponentStorageFinalizer{}.finalizeComponentData(*permutation);
            }
        };

        if (item.materialDescription) {
            if (item.geometryDescription) inject(*item.geometryDescription);
            inject(*item.materialDescription);
            ++counts.modern;
            continue;
        }

        if (!item.legacyTexture) continue;

        BlockMaterialInstancesDescription const material{
            *item.legacyTexture,
            BlockRenderLayer::RenderlayerOpaque,
            1.0f,
            true,
            TintMethod::None,
            false,
            false,
            false,
            false
        };
        inject(material);
        ++counts.legacy;
    }
    return counts;
}

// --- GameRules ---

// The address-bound setter has the same declaration as the imported setter.
// On x64 its trivial value occupies one register; the packet owner is constructed
// in a hidden return slot immediately after this. Never copy its control state.
using RuleValue = std::variant<cereal::NullType, bool, int, float>;
using RulePacket = std::unique_ptr<GameRulesChangedPacket>;
using RuleSetter = RulePacket (GameRules::*)(
    GameRule*, RuleValue, GameRule::Type, bool, bool*, bool*, GameRule::ValidationError*
);
static_assert(std::is_same_v<decltype(&GameRules::_setGameRule), RuleSetter>);
static_assert(std::is_trivially_copyable_v<RuleValue> && sizeof(RuleValue) == 8 && alignof(RuleValue) == 4);
static_assert(sizeof(RulePacket) == 8 && alignof(RulePacket) == 8);
static_assert(std::has_virtual_destructor_v<::Packet>);

struct alignas(RuleValue) NativeRuleValue {
    std::byte bytes[sizeof(RuleValue)];
};
static_assert(sizeof(NativeRuleValue) == sizeof(RuleValue));

using NativeRuleSetter = void* (*)(
    GameRules*, void*, GameRule*, NativeRuleValue, GameRule::Type, bool, bool*, bool*, GameRule::ValidationError*
);

void disableResolvedRule(NativeRuleSetter setter, GameRules& rules, GameRule& rule) {
    if (!setter) {
        rule.mValue = false;
        return;
    }
    RuleValue const value{false};
    NativeRuleValue native;
    std::memcpy(native.bytes, &value, sizeof(value));
    alignas(RulePacket) std::byte result[sizeof(RulePacket)];
    setter(&rules, result, &rule, native, GameRule::Type::Bool, false, nullptr, nullptr, nullptr);
    // returnPacket=false normally yields an empty owner. End its lifetime even
    // if the game supplies a packet; its virtual destructor owns deallocation.
    std::destroy_at(std::launder(reinterpret_cast<RulePacket*>(result)));
}

template <class GameRulesT>
void lockReplayWorldGameRulesDirect(GameRulesT& gameRules) {
    auto& rulesVec = *gameRules.mGameRules;
    for (auto const index : {GameRules::GameRulesIndex::DoDaylightCycle, GameRules::GameRulesIndex::DoWeatherCycle}) {
        if (auto const idx = static_cast<std::size_t>(index); idx < rulesVec.size()) {
            gameRules._setGameRule(&rulesVec[idx], false, GameRule::Type::Bool, false, nullptr, nullptr, nullptr);
        }
    }
}

} // namespace

// --- ClientLevelCompat ---

bool isDaylightCycleLocked(LevelData const& levelData) {
    return []<class LevelDataT = LevelData>(LevelDataT const& data) {
        if constexpr (requires {
                          data.isAlwaysDay();
                          data.getDaylightCycle();
                      }) {
            return data.isAlwaysDay() || data.getDaylightCycle() != DaylightCycle::Normal;
        } else if constexpr (requires { data.isAlwaysDay(); }) {
            return isDaylightCycleLockedFromValues(data) || data.isAlwaysDay();
        } else {
            return isDaylightCycleLockedFromValues(data);
        }
    }(levelData);
}

// --- EntityCompat ---

namespace detail_actor_flag_fallback {
template <class... Args>
void setActorFlag(Args&&...) = delete;
} // namespace detail_actor_flag_fallback

namespace detail_actor_flag {
using namespace SynchedActorDataAccess;
using namespace detail_actor_flag_fallback;
} // namespace detail_actor_flag

void setActorStatusFlag(Actor& actor, ActorFlags flag, bool value) {
    [&]<class ActorT = Actor>(ActorT& a) {
        if constexpr (requires { a.setStatusFlag(flag, value); }) {
            a.setStatusFlag(flag, value);
        } else {
            detail_actor_flag::setActorFlag(a.getEntityContext(), flag, value);
        }
    }(actor);
}

bool isActorInsidePortal(Actor const& actor) {
    return []<class ActorT = Actor>(ActorT const& a) {
        if constexpr (requires { a.isInsidePortal(); }) {
            return a.isInsidePortal();
        } else {
#if __has_include("mc/entity/components/InsideBlockComponent.h")                                                       \
                  && __has_include("mc/world/level/block/VanillaBlockTypeIds.h")
            auto const*  inside = a.getEntityContext().template tryGetComponent<InsideBlockComponent>().as_ptr();
            Block const* block  = inside ? inside->mInsideBlock : nullptr;
            if (!block) return false;
            auto const& name = block->getBlockType().mNameInfo->mFullName.get();
            return name == VanillaBlockTypeIds::Portal() || name == VanillaBlockTypeIds::EndPortal();
#else
            return false;
#endif
        }
    }(actor);
}

MobEffect* confusionMobEffect() {
#if __has_include("mc/world/effect/MobEffectIds.h")
    return MobEffect::mMobEffects()[MobEffectIds::Confusion].get();
#else
    return MobEffect::CONFUSION();
#endif
}

bool hasFinishedDimensionLoading(EntityContext const& context) {
    return []<class SystemT = ClientLoadingProgressTickingSystem>(EntityContext const& ctx) {
        if constexpr (requires { SystemT::hasFinishedLoading(ctx); }) {
            return SystemT::hasFinishedLoading(ctx);
        } else {
            if (auto const fn = game::sym::resolveOptionalFunction<bool (*)(EntityContext const&)>(
                    game::sym::keys::HasFinishedLoading
                )) {
                return fn(ctx);
            }
            auto const* loadingState = ctx.tryGetComponent<LoadingStateComponent>().as_ptr();
            return !loadingState || loadingState->mLoadingState == LoadingState::Done;
        }
    }(context);
}

// --- OptionsCompat ---

bool isViewBobbingEnabled(ClientInstance const& client) {
    return const_cast<ClientInstance&>(client).getOptions().getBobView();
}

void forceFirstPersonViewPerspective(ClientInstance& client) {
    auto& options = client.getOptions();
    if (options.getPlayerViewPerspective() != 0) options.setPlayerViewPerspective(0);
}

[[nodiscard]] bool tryWrapOptionsHideHud(ClientInstance& client, bool (*shouldForceHideHud)()) {
    return HideHudVtableHook<OptionsInterface>::wrap(client.getOptions(), shouldForceHideHud);
}

[[nodiscard]] bool tryUnwrapOptionsHideHud() { return HideHudVtableHook<OptionsInterface>::unwrap(); }

void wrapOptionsHideHud(ClientInstance& client, bool (*shouldForceHideHud)()) {
    if (!tryWrapOptionsHideHud(client, shouldForceHideHud)) playback::log::error(game::activeContext(), "Unable to patch getHideHud");
}

void unwrapOptionsHideHud() {
    if (!tryUnwrapOptionsHideHud()) playback::log::error(game::activeContext(), "Unable to restore getHideHud");
}

EcoModeOptionState queryEcoModeOption(ClientInstance& client) {
    EcoModeOption<OptionsInterface> option{client.getOptions()};
    if (!option.available()) return {false, false};
    return {true, option.get()};
}

bool setEcoModeOption(ClientInstance& client, bool enabled) {
    EcoModeOption<OptionsInterface> option{client.getOptions()};
    if (!option.available()) return false;
    return option.set(enabled);
}

// --- RenderCompat ---

::glm::mat4x4 cameraProjectionMatrix(mce::Camera& camera) noexcept {
    return []<class CameraT = mce::Camera>(CameraT& cam) noexcept {
        if constexpr (requires { cam.getProjectionMatrix(); }
                      && !profiles::kActiveProfile.quirks.useVtablePacketReadCapture) {
            return cam.getProjectionMatrix();
        } else {
            return detail::readMatrixStackTop(*cam.projectionMatrixStack);
        }
    }(camera);
}

void setUiSizeForExport(IMinecraftGame& game, int width, int height) {
    [&]<class GameT = IMinecraftGame>(GameT& g) {
        if constexpr (requires { g.setUISizeAndScale(width, height, 0.0f); }) {
            g.setUISizeAndScale(width, height, 0.0f);
        } else {
            exporting::clearForcedGuiScale();
            g.setUISize(width, height);
        }
    }(game);
}

void restoreUiSizeFromExport(IMinecraftGame& game, int width, int height, float guiScale) {
    [&]<class GameT = IMinecraftGame>(GameT& g) {
        if constexpr (requires { g.setUISizeAndScale(width, height, guiScale); }) {
            g.setUISizeAndScale(width, height, guiScale);
        } else {
            exporting::forceGuiScale(guiScale);
            g.setUISize(width, height);
        }
    }(game);
}

// --- SubChunkCompat ---

void clearBlockEntitiesInSubChunk(::LevelChunk& chunk, short absY, ::BlockSource& region) {
    [&]<class LevelChunkT = ::LevelChunk>(LevelChunkT& lc) {
        if constexpr (profiles::kActiveProfile.quirks.useVtablePacketReadCapture) {
            clearBlockEntitiesInSubChunkManual<::BlockActor>(lc, absY, region);
        } else {
            lc.clearBlockEntitiesInSubChunk(static_cast<schar>(absY), nullptr, &region);
        }
    }(chunk);
}

bool subChunkNeedsAirReset(::SubChunk const& sc, ::Block const& airBlock) {
    return [&]<class SubChunkT = ::SubChunk>(SubChunkT const& subChunk) {
        if constexpr (requires { subChunk.isReadPtrEmpty(::SubChunk::BlockLayer::Extra); }) {
            return !subChunk.isUniform(airBlock) || !subChunk.isReadPtrEmpty(::SubChunk::BlockLayer::Extra);
        } else {
#if __has_include("mc/world/effect/MobEffectIds.h")
            return subChunk.mBlocksReadPtr[0] == nullptr || !subChunk.isUniform(airBlock)
                || subChunk.mBlocksReadPtr[1] != nullptr;
#else
            auto const* extraLayer = subChunk.mBlocksReadPtr[static_cast<std::size_t>(::SubChunk::BlockLayer::Extra)];
            return !subChunk.isUniform(airBlock) || (extraLayer && !extraLayer->isUniform(airBlock));
#endif
        }
    }(sc);
}

void resetSubChunkToAir(::SubChunk* sc, ::Block const* airBlock) {
    if (!sc || !airBlock) return;
    [&]<class SubChunkT = ::SubChunk>(SubChunkT* subChunk) {
        if constexpr (profiles::kActiveProfile.hasSignature(game::sig::keys::SubChunkReset)) {
            using SubChunkResetFn = void (*)(::SubChunk*, ::Block const*, bool, bool);
            static SubChunkResetFn const resetFn =
                reinterpret_cast<SubChunkResetFn>(game::sig::resolveSignature(game::sig::keys::SubChunkReset, true));
            if (resetFn != nullptr) {
                resetFn(subChunk, airBlock, true, false);
            } else {
                subChunk->setBlocksToUniform(*airBlock, true, false);
            }
            subChunk->mHashDirty = true;
        } else if constexpr (profiles::kActiveProfile.quirks.useVtablePacketReadCapture) {
            subChunk->setBlocksToUniform(*airBlock, true, false);
            subChunk->mHashDirty = true;
        } else {
            subChunk->reset(airBlock, true, false);
        }
    }(sc);
}

void touchSubChunkDirtyTicks(::SubChunk& sc) {
    [&]<class SubChunkT = ::SubChunk>(SubChunkT& subChunk) {
        if constexpr (requires { subChunk.mDirtyTicksCounter->touch(); }) {
            subChunk.mDirtyTicksCounter->touch();
        } else {
            touchSubChunkDirtyTicksManual(subChunk);
        }
    }(sc);
}

void fireBlockSourceAreaChanged(::BlockSource& region, ::BlockPos const& minPos, ::BlockPos const& maxPos) {
    [&]<class RegionT = ::BlockSource>(RegionT& r) {
        if constexpr (requires { r.fireAreaChanged(minPos, maxPos); }) {
            r.fireAreaChanged(minPos, maxPos);
        } else {
            fireBlockSourceAreaChangedViaListeners(r, minPos, maxPos);
        }
    }(region);
}

// --- SdkCompat ---

std::string currentGameVersionString() {
#if __has_include("mc/common/StringConstants.h")
    return Common::_buildStringConstants().mGameVersionString;
#else
    return Common::getGameVersionString();
#endif
}

bool hookClientMoveIsolation(bool enable) {
    if constexpr (profiles::kActiveProfile.quirks.useVtablePacketReadCapture) {
        (void)enable;
        return true;
    } else {
#if __has_include("mc/client/network/ClientNetworkHandler.h")                                                          \
                  && __has_include("mc/client/network/LegacyClientNetworkHandler.h") && __has_include("mc/network/packet/CorrectPlayerMovePredictionPacket.h") && __has_include("mc/network/packet/MovePlayerPacket.h")
        using CorrectMoveHook            = PlaybackCorrectPlayerMovePredictionHook<::ClientNetworkHandler>;
        using MovePlayerHook             = PlaybackMovePlayerHook<::LegacyClientNetworkHandler>;
        static bool correctMoveInstalled = false;
        static bool movePlayerInstalled  = false;
        if (enable) {
            if (!correctMoveInstalled) {
                correctMoveInstalled = CorrectMoveHook::hook() == 0;
            }
            if (correctMoveInstalled && !movePlayerInstalled) {
                movePlayerInstalled = MovePlayerHook::hook() == 0;
            }
            if (correctMoveInstalled && movePlayerInstalled) return true;
            if (movePlayerInstalled && MovePlayerHook::unhook()) movePlayerInstalled = false;
            if (correctMoveInstalled && CorrectMoveHook::unhook()) correctMoveInstalled = false;
            return false;
        }
        if (movePlayerInstalled && MovePlayerHook::unhook()) movePlayerInstalled = false;
        if (correctMoveInstalled && CorrectMoveHook::unhook()) correctMoveInstalled = false;
        return !correctMoveInstalled && !movePlayerInstalled;
#else
        (void)enable;
        return true;
#endif
    }
}

bool shouldFilterMovePacketsInDispatcher() noexcept {
    return profiles::kActiveProfile.quirks.useVtablePacketReadCapture;
}

[[nodiscard]] bool packetReadPatchesHealthy() noexcept { return !gPacketReadPatchFailed.load(); }

bool hookPacketReadCapture(bool enable, PacketReadHooksCallbacks const& callbacks) {
    static bool    sourceInstalled = false;
    constexpr bool useVtable       = profiles::kActiveProfile.quirks.useVtablePacketReadCapture;
    using Capture                  = PacketReadVtableCapture<::Packet>;
    using PacketReadHook           = PlaybackPacketReadHook<::Packet>;
    if (enable) {
        if (!callbacks.wrapDispatcher || !callbacks.onPacketRead || !packetReadPatchesHealthy()) return false;
        if constexpr (useVtable) {
            if (!Capture::slot()) return false;
        }
        {
            std::unique_lock lock(gPacketReadMutex);
            gPacketReadCallbacks = callbacks;
            if constexpr (useVtable) Capture::setCallback(callbacks.onPacketRead);
        }
        if (!sourceInstalled) {
            if constexpr (useVtable) sourceInstalled = PlaybackCreatePacketHook::hook() == 0;
            else sourceInstalled = PacketReadHook::hook() == 0;
        }
        if (sourceInstalled) return packetReadPatchesHealthy();
    }
    if (sourceInstalled) {
        if constexpr (useVtable) sourceInstalled = !PlaybackCreatePacketHook::unhook();
        else sourceInstalled = !PacketReadHook::unhook();
        if (sourceInstalled) return false;
    }
    // Drain any in-flight lazy wraps before the network owner restores dispatcher slots.
    {
        std::unique_lock lock(gPacketReadMutex);
        gPacketReadCallbacks = {};
    }
    if constexpr (useVtable) {
        if (!Capture::unwrap()) {
            gPacketReadPatchFailed.store(true);
            playback::log::error(game::activeContext(), "Unable to restore and drain all Packet::read vtable hooks");
            return false;
        }
    }
    gPacketReadPatchFailed.store(false);
    return !enable;
}

void inspectAndRemoveCachePacks(
    ResourcePackRepository&                         repo,
    std::function<bool(ResourcePack const&)> const& predicate
) {
    [&]<class RepoT = ResourcePackRepository>(RepoT& r) {
        if constexpr (requires { r._removePacksIf(predicate); }) {
            r._removePacksIf(predicate);
        } else {
            r.forEachPack([&](ResourcePack const& pack) { (void)predicate(pack); });
        }
    }(repo);
}

void finalizeCachePackRemoval(ResourcePackRepository& repo) {
    [&]<class RepoT = ResourcePackRepository>(RepoT& r) {
        if constexpr (!requires(std::function<bool(ResourcePack const&)> const& pred) { r._removePacksIf(pred); }) {
            finalizeCachePackRemovalFromCache(r);
        }
    }(repo);
}

bool isValidAttributeInstance(AttributeInstance const* ptr) {
    if constexpr (profiles::kActiveProfile.quirks.useVtablePacketReadCapture) {
        return ptr != nullptr;
    } else {
        return isValidAttributeInstanceWithSentinel<BaseAttributeMap>(ptr);
    }
}

AttributeInstance const* findActorAttributeInstance(Actor& actor, Attribute const& attribute) {
    return [&]<class ActorT = Actor>(ActorT& a) -> AttributeInstance const* {
        if constexpr (profiles::kActiveProfile.quirks.useVtablePacketReadCapture) {
            auto const instance = a.getAttributes()->getMutableInstance(attribute);
            return instance.mPtr;
        } else {
            return findActorAttributeInstanceWithSentinel<ActorT, BaseAttributeMap>(a, attribute);
        }
    }(actor);
}

SerializedSkinRef createTrustedDefaultSkin() {
    return []<class SkinT = SerializedSkinRef>() {
        if constexpr (requires { SkinT::createTrustedDefaultSerializedSkin(); }) {
            return SkinT::createTrustedDefaultSerializedSkin();
        } else {
            SkinT skin{};
#if __has_include("mc/world/actor/player/SerializedSkinImpl.h")                                                        \
                  && __has_include("mc/world/actor/player/TrustedSkinFlag.h")
            if (skin.mSkinImpl) skin.mSkinImpl->mObject.mIsTrustedSkin = TrustedSkinFlag::True;
#endif
            return skin;
        }
    }();
}

ItemStack itemFromDescriptor(NetworkItemStackDescriptor const& descriptor, BlockPalette& palette) {
    return ItemStack::fromDescriptor(descriptor, palette, true);
}

void forEachBlocksJsonResource(ClientInstance& client, std::function<void(std::string const&)> const& onContent) {
    [&]<class PackT = PackInstance>() {
        if constexpr (requires(PackT const& pack, std::string& content) {
                          pack.getResource(Core::Path{"blocks.json"}, content);
                      }) {
            client.getResourcePackManager().iteratePacks([&](PackT const& pack) {
                std::string content;
                if (pack.getResource(Core::Path{"blocks.json"}, content)) onContent(content);
            });
        } else {
            client.getResourcePackRepository().forEachPack([&](ResourcePack const& pack) {
                std::string content;
                if (pack.getResource(Core::Path{"blocks.json"}, content, 0)) onContent(content);
            });
        }
    }();
}

void setupDirectAccessBlocksIfSupported(BlockTypeRegistry& registry) {
    [&]<class RegistryT = BlockTypeRegistry>(RegistryT& reg) {
        if constexpr (requires { reg.setupDirectAccessBlocks(); }) {
            reg.setupDirectAccessBlocks();
        }
    }(registry);
}

void rebuildBlockPaletteFromDefinitions(
    Level&                          level,
    BlockTypeRegistry&              registry,
    std::vector<std::string> const& blockNames
) {
    [&]<class LevelT = Level>(LevelT& lvl) {
        if constexpr (requires { lvl.getBlockPalette().initFromBlockDefinitions(); }) {
            rebuildBlockPaletteFromDefinitionsImpl(lvl, registry, blockNames);
        }
    }(level);
}

BlockVisualInjectCounts injectBlockVisualComponents(std::vector<BlockVisualInjectItem> const& items) {
    return [&]<class ComponentDescT = BlockComponentDescription>() {
        if constexpr (requires { typename ComponentDescT::InitializationContext; }) {
            return injectBlockVisualComponentsWithContext<ComponentDescT>(items);
        } else {
#if __has_include("mc/client/options/IOptions.h")                                                                      \
                  && __has_include("mc/world/level/block/components/BlockRendererDescription.h") && __has_include("mc/world/level/block/components/BlockRendererName.h") && __has_include("mc/world/level/block/components/BlockTransformationComponent.h")
            return injectBlockVisualComponentsLegacyFullBlock<
                BlockGeometryDescription,
                BlockMaterialInstancesDescription>(items);
#else
            return injectBlockVisualComponentsDirect<BlockGeometryDescription, BlockMaterialInstancesDescription>(
                items,
                nullptr
            );
#endif
        }
    }();
}

void lockReplayWorldGameRules(GameRules& gameRules) {
    if constexpr (profiles::kActiveProfile.hasSymbol(game::sym::keys::GameRulesSetGameRule)) {
        static auto const setter = game::sym::resolveFunction<NativeRuleSetter>(game::sym::keys::GameRulesSetGameRule);
        auto& rulesVec = *gameRules.mGameRules;
        for (auto const index :
             {GameRules::GameRulesIndex::DoDaylightCycle, GameRules::GameRulesIndex::DoWeatherCycle}) {
            if (auto const idx = static_cast<std::size_t>(index); idx < rulesVec.size()) {
                disableResolvedRule(setter, gameRules, rulesVec[idx]);
            }
        }
    } else if constexpr (profiles::kActiveProfile.quirks.useVtablePacketReadCapture) {
        auto& rulesVec = *gameRules.mGameRules;
        for (auto const index :
             {GameRules::GameRulesIndex::DoDaylightCycle, GameRules::GameRulesIndex::DoWeatherCycle}) {
            if (auto const idx = static_cast<std::size_t>(index); idx < rulesVec.size()) {
                rulesVec[idx].mValue = false;
            }
        }
    } else {
        lockReplayWorldGameRulesDirect(gameRules);
    }
}

bool isSolidSkyRendererSupported(ClientInstance const& client) {
    auto& options = const_cast<ClientInstance&>(client).getOptions();
    return [&]<class OptsT>(OptsT& opts) -> bool {
        bool deferred = false;
        if constexpr (requires { static_cast<bool>(opts.getDeferred()); }) {
            deferred = static_cast<bool>(opts.getDeferred());
        }
        bool rayTracing = false;
        if constexpr (requires { static_cast<bool>(opts.getRayTracing()); }) {
            rayTracing = static_cast<bool>(opts.getRayTracing());
        }
        return !deferred && !rayTracing;
    }(options);
}

} // namespace playback::game::compat
