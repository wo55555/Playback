#pragma once

#include "playback/exporting/GuiScaleHooks.h"
#include "playback/game/compat/AbiCompat.h"
#include "playback/game/compat/ClientLevelCompat.h"
#include "playback/game/compat/EntityCompat.h"
#include "playback/game/compat/OptionsCompat.h"
#include "playback/game/compat/RenderCompat.h"
#include "playback/game/compat/SdkCompat.h"
#include "playback/game/compat/SubChunkCompat.h"
#include "playback/packet/CustomPacketFilter.h"
#include "playback/ports/PlatformHost.h"
#include "playback/replay/ReplaySession.h"
#include "playback/runtime/VtablePatch.h"

#include "ll/api/memory/Hook.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/settings/DataProvider.h"
#include "mc/client/settings/IBooleanDataProvider.h"
#include "mc/common/Common.h"
#include "mc/deps/core/file/Path.h"
#include "mc/deps/core/string/HashedString.h"
#include "mc/deps/core/utility/ReadOnlyBinaryStream.h"
#include "mc/network/MinecraftPacketIds.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/network/NetworkIdentifier.h"
#include "mc/network/Packet.h"
#include "mc/network/packet/GameRulesChangedPacket.h"
#include "mc/options/option_types/OptionID.h"
#include "mc/resources/IContentAccessibilityProvider.h"
#include "mc/resources/IResourcePackRepository.h"
#include "mc/resources/ResourcePack.h"
#include "mc/resources/ResourcePackManager.h"
#include "mc/resources/ResourcePackRepository.h"
#include "mc/world/actor/Actor.h"
#include "mc/world/actor/provider/SynchedActorDataAccess.h"
#include "mc/world/attribute/Attribute.h"
#include "mc/world/attribute/AttributeInstance.h"
#include "mc/world/attribute/AttributeInstanceConstRef.h"
#include "mc/world/attribute/AttributeInstanceRef.h"
#include "mc/world/attribute/BaseAttributeMap.h"
#include "mc/world/item/ItemStack.h"
#include "mc/world/item/NetworkItemStackDescriptor.h"
#include "mc/world/level/BlockPalette.h"
#include "mc/world/level/DaylightCycle.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/block/Block.h"
#include "mc/world/level/block/BlockRenderLayer.h"
#include "mc/world/level/block/BlockType.h"
#include "mc/world/level/block/TintMethod.h"
#include "mc/world/level/block/components/BlockComponentDescription.h"
#include "mc/world/level/block/components/BlockComponentStorageFinalizer.h"
#include "mc/world/level/block/components/BlockGeometryDescription.h"
#include "mc/world/level/block/components/BlockMaterialInstance.h"
#include "mc/world/level/block/components/BlockMaterialInstancesDescription.h"
#include "mc/world/level/block/components/BlockTypeComponentStorageFinalizer.h"
#include "mc/world/level/block/registry/BlockTypeRegistry.h"
#include "mc/world/level/storage/GameRule.h"
#include "mc/world/level/storage/GameRules.h"
#include "mc/world/level/storage/LevelData.h"
#include "mc/world/level/storage/LevelDataValue.h"

#include <atomic>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace playback::game::variants::sdk {

// --- LevelData / DaylightCycle ---

template <class LevelDataT>
[[nodiscard]] inline bool isDaylightCycleLockedFromValues(LevelDataT const& levelData) {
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

// --- Options ---

template <class ClientT>
[[nodiscard]] inline bool isViewBobbingEnabledImpl(ClientT const& client) {
    return const_cast<ClientT&>(client).getOptions().getBobView();
}

template <class ClientT>
inline void forceFirstPersonViewPerspectiveImpl(ClientT& client) {
    auto& options = client.getOptions();
    if (options.getPlayerViewPerspective() != 0) options.setPlayerViewPerspective(0);
}

template <class OptionsT>
struct HideHudVtableHook {
    using GetHideHudFn = bool (*)(OptionsT const*);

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
                ports::logWarn("Unable to resolve getHideHud vtable slot; mod HUD hide-HUD sync disabled");
                return std::nullopt;
            }
            return resolved;
        }();
        return index;
    }

    static bool detour(OptionsT const* self) {
        GetHideHudFn const original = patcher().findOriginal(*reinterpret_cast<void** const*>(self));
        bool const         hidden   = original ? original(self) : false;
        if (hidden) return true;
        auto const fn = predicate().load(std::memory_order_acquire);
        return fn ? fn() : false;
    }

    static void wrap(OptionsT const& options, bool (*shouldForceHideHud)()) {
        predicate().store(shouldForceHideHud, std::memory_order_release);
        auto const slotIndex = slot();
        if (!slotIndex) return;
        (void)patcher().wrap(*reinterpret_cast<void** const*>(&options), *slotIndex, &detour);
    }

    static void unwrap() {
        predicate().store(nullptr, std::memory_order_release);
        if (patcher().empty()) return;
        auto const slotIndex = slot();
        if (!slotIndex) return;
        patcher().unwrapAll(*slotIndex, &detour);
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

template <class ClientT>
[[nodiscard]] inline compat::EcoModeOptionState queryEcoModeOptionImpl(ClientT& client) {
    using OptionsT = std::remove_cvref_t<decltype(client.getOptions())>;
    EcoModeOption<OptionsT> option{client.getOptions()};
    if (!option.available()) return {false, false};
    return {true, option.get()};
}

template <class ClientT>
[[nodiscard]] inline bool setEcoModeOptionImpl(ClientT& client, bool enabled) {
    using OptionsT = std::remove_cvref_t<decltype(client.getOptions())>;
    EcoModeOption<OptionsT> option{client.getOptions()};
    if (!option.available()) return false;
    return option.set(enabled);
}

// --- SubChunk ---

template <class BlockActorT, class LevelChunkT>
inline void clearBlockEntitiesInSubChunkManual(LevelChunkT& chunk, short absY, ::BlockSource& region) {
    int const                                  minY = static_cast<int>(absY) * 16;
    int const                                  maxY = minY + 15;
    std::vector<std::shared_ptr<BlockActorT>>  removedBlockEntities;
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
inline void touchSubChunkDirtyTicksManual(SubChunkT& sc) {
    auto& dt = *sc.mDirtyTicksCounter;
    if (dt.totalTime < 0) dt.totalTime = 0;
    dt.lastChange = dt.totalTime;
}

template <class RegionT>
inline void fireBlockSourceAreaChangedViaListeners(RegionT& region, ::BlockPos const& minPos, ::BlockPos const& maxPos) {
    for (auto* listener : *region.mListeners) {
        if (listener) {
            listener->onAreaChanged(region, minPos, maxPos);
        }
    }
}

// --- Packet::read vtable capture (26.60+) ---

template <class PacketT>
struct PacketReadVtableCapture {
    using OnPacketReadFn = void (*)(Packet const*, char const*, std::size_t, bool);
    using PacketReadSret =
        compat::MemberSret<Bedrock::Result<void>, PacketT, ReadOnlyBinaryStream&, cereal::ReflectionCtx const&>;
    using PacketReadFn = typename PacketReadSret::FnPtr;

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
                ports::logError("Unable to resolve Packet::read vtable slot; packet read hook disabled");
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
        PacketReadFn const                     original = readers().findOriginal(*reinterpret_cast<void** const*>(packet));
        auto const                             begin    = stream.mReadPointer;
        typename PacketReadSret::ReturnStorage result   = callOriginal(original, stream, reflectionCtx);
        if (auto const fn = callback().load(std::memory_order_acquire)) {
            fn(packet, stream.mView.data() + begin, stream.mReadPointer - begin, static_cast<bool>(result));
        }
        return result;
    }

    static void setCallback(OnPacketReadFn fn) { callback().store(fn, std::memory_order_release); }

    static void wrap(PacketT const& packet) {
        auto const slotIndex = slot();
        if (!slotIndex) return;
        (void)readers().wrap(
            *reinterpret_cast<void** const*>(&packet),
            *slotIndex,
            &PacketReadSret::template detour<&readPacket>
        );
    }

    static void unwrap() {
        if (readers().empty()) return;
        auto const slotIndex = slot();
        if (!slotIndex) return;
        readers().unwrapAll(*slotIndex, &PacketReadSret::template detour<&readPacket>);
    }
};

// --- ResourcePackRepository cache removal ---

template <class RepoT>
inline void finalizeCachePackRemovalFromCache(RepoT& repo) {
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
[[nodiscard]] inline bool isValidAttributeInstanceWithSentinel(AttributeInstance const* ptr) {
    return ptr != nullptr && ptr != &BaseAttrMapT::mInvalidInstance();
}

template <class ActorT, class BaseAttrMapT>
[[nodiscard]] inline AttributeInstance const*
findActorAttributeInstanceWithSentinel(ActorT& actor, Attribute const& attribute) {
    auto const  instance = actor.getAttribute(attribute);
    auto const* ptr      = instance.mPtr;
    return isValidAttributeInstanceWithSentinel<BaseAttrMapT>(ptr) ? ptr : nullptr;
}

// --- Block registration & visual injection ---

template <class LevelT, class RegistryT>
inline void rebuildBlockPaletteFromDefinitionsImpl(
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
[[nodiscard]] inline compat::BlockVisualInjectCounts injectBlockVisualComponentsDirect(
    std::vector<compat::BlockVisualInjectItem> const& items,
    GeometryDescT const*                              legacyFullBlockGeometry
) {
    compat::BlockVisualInjectCounts counts{};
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

template <class ComponentDescT>
[[nodiscard]] inline compat::BlockVisualInjectCounts
injectBlockVisualComponentsWithContext(std::vector<compat::BlockVisualInjectItem> const& items) {
    compat::BlockVisualInjectCounts counts{};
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

template <class GameRulesT>
inline void lockReplayWorldGameRulesDirect(GameRulesT& gameRules) {
    auto& rulesVec = *gameRules.mGameRules;
    for (auto const index : {GameRules::GameRulesIndex::DoDaylightCycle, GameRules::GameRulesIndex::DoWeatherCycle}) {
        if (auto const idx = static_cast<std::size_t>(index); idx < rulesVec.size()) {
            gameRules._setGameRule(
                &rulesVec[idx],
                false,
                GameRule::Type::Bool,
                false,
                nullptr,
                nullptr,
                nullptr
            );
        }
    }
}

} // namespace playback::game::variants::sdk
