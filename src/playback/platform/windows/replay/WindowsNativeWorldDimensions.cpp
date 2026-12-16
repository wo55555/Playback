#include "playback/platform/windows/replay/WindowsNativeWorldLaunch.h"

#include "playback/platform/windows/game/compat/DimensionCompat.h"
#include "playback/ports/PortLogger.h"

#include "mc/client/network/LegacyClientNetworkHandler.h"
#include "mc/deps/core/utility/ReadOnlyBinaryStream.h"
#include "mc/network/IPacketHandlerDispatcher.h"
#include "mc/network/MinecraftPacketIds.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/network/packet/DimensionDataPacket.h"
#include "mc/world/actor/player/Player.h"
#include "mc/world/level/DimensionManager.h"
#include "mc/world/level/GeneratorType.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/dimension/Dimension.h"
#include "mc/world/level/dimension/DimensionArguments.h"
#if __has_include("mc/world/level/dimension/DimensionIdType.h")
#include "mc/world/level/dimension/DimensionIdType.h"
#elif __has_include("mc/common/DimensionIdType.h")
#include "mc/common/DimensionIdType.h"
#endif

#include <algorithm>
#include <format>
#include <limits>
#include <stdexcept>
#include <unordered_map>

namespace playback::platform::windows::replay {
namespace {

using core::replay::RecordedDimensionHeightRange;
using game::compat::dimensionIdValue;
using game::compat::makeDimensionType;
using ports::portLogger;

constexpr int32_t kFirstCustomDimensionId = 1000;

struct DimensionIdTypeHash {
    size_t operator()(DimensionIdType const& id) const noexcept { return static_cast<size_t>(dimensionIdValue(id)); }
};

struct DimensionBidirectionalMapLayout {
    std::unordered_map<std::string, DimensionIdType>                      mRight;
    std::unordered_map<DimensionIdType, std::string, DimensionIdTypeHash> mLeft;

    [[nodiscard]] bool contains(std::string const& name) const { return mRight.contains(name); }
    [[nodiscard]] bool contains(DimensionIdType const& id) const { return mLeft.contains(id); }

    void emplace(std::string const& name, DimensionIdType const& id) {
        mRight.emplace(name, id);
        mLeft.emplace(id, name);
    }
};

struct DimensionNameIdStoreLayout {
    DimensionIdType                 mFirstCustomId;
    DimensionIdType                 mMaxId;
    DimensionIdType                 mNextCustomId;
    DimensionBidirectionalMapLayout mNameIdMap;
    DimensionBidirectionalMapLayout mUnclaimedNameIdMap;
};

#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-W"                                                                                  \
                                 "invalid-"                                                                            \
                                 "offsetof"
#endif
static_assert(offsetof(DimensionNameIdStoreLayout, mFirstCustomId) == 0);
static_assert(offsetof(DimensionNameIdStoreLayout, mMaxId) == 2);
static_assert(offsetof(DimensionNameIdStoreLayout, mNextCustomId) == 4);
static_assert(offsetof(DimensionNameIdStoreLayout, mNameIdMap) == 8);
static_assert(offsetof(DimensionNameIdStoreLayout, mUnclaimedNameIdMap) == 136);
#ifdef __clang__
#pragma clang diagnostic pop
#endif
static_assert(sizeof(DimensionNameIdStoreLayout) == 264);

template <typename Store>
[[nodiscard]] auto* resolveDimensionNameIdStore(Store* rawStore) noexcept {
    if constexpr (requires {
                      rawStore->mNameIdMap.mRight;
                      rawStore->mNameIdMap.mLeft;
                      rawStore->mNextCustomId;
                      rawStore->mMaxId;
                  }) {
        static_assert(sizeof(Store) == sizeof(DimensionNameIdStoreLayout));
        return rawStore;
    } else {
        return reinterpret_cast<DimensionNameIdStoreLayout*>(rawStore);
    }
}

template <typename Def>
[[nodiscard]] std::optional<RecordedDimensionHeightRange>
extractDimensionDefinitionHeightRange(Def const& def) noexcept {
    int32_t minimum{};
    int64_t maximum{};
    if constexpr (requires {
                      def.mMinY;
                      def.mHeightRange;
                  }) {
        if (def.mHeightRange <= 0) return std::nullopt;
        minimum = def.mMinY;
        maximum = static_cast<int64_t>(def.mMinY) + static_cast<int64_t>(def.mHeightRange);
    } else {
        minimum = def.mHeightMinimum;
        maximum = static_cast<int64_t>(def.mHeightMaximum);
    }
    if (!std::in_range<int32_t>(maximum)) return std::nullopt;
    auto const end = static_cast<int32_t>(maximum);
    if (!core::replay::isValidRecordedHeightRange(minimum, end)) return std::nullopt;
    return RecordedDimensionHeightRange{minimum, end};
}

template <typename Def>
void applyDimensionDefinitionFields(
    Def&                                                   def,
    ReplayDimensionProfile::RecordedCustomDimension const& custom,
    Def const*                                             src = nullptr
) {
    if constexpr (requires {
                      def.mMinY;
                      def.mHeightRange;
                  }) {
        def.mMinY        = custom.minHeight;
        def.mHeightRange = custom.maxHeight - custom.minHeight;
    } else {
        def.mHeightMinimum = custom.minHeight;
        def.mHeightMaximum = custom.maxHeight;
    }
    if constexpr (requires { def.mCloudHeight; }) {
        if (src) def.mCloudHeight = src->mCloudHeight;
        else def.mCloudHeight = 128;
    }
    if constexpr (requires { def.mRenderClouds; }) {
        if (src) def.mRenderClouds = src->mRenderClouds;
    }
    if constexpr (requires { def.mPackId; }) {
        if (src) def.mPackId = src->mPackId;
    }
    if constexpr (requires { def.mDefaultBiome; }) {
        if (src) def.mDefaultBiome = src->mDefaultBiome;
        if (def.mDefaultBiome->empty()) def.mDefaultBiome = std::string{"minecraft:ocean"};
    }
    def.mGeneratorType = GeneratorType::Void;
    if constexpr (requires { def.mDimensionType; }) def.mDimensionType = makeDimensionType(custom.dimensionId);
}

} // namespace

void WindowsNativeWorldLaunch::prepareCustomDimensions(
    ConfigurationPackets                                   configPackets,
    std::span<core::format::PlaybackSnapshotContext const> snapshotContexts
) {
    auto profile = std::make_shared<ReplayDimensionProfile>();
    for (auto const& snapshot : snapshotContexts) {
        auto const id      = snapshot.dimensionId;
        auto const minimum = snapshot.dimensionMinHeight;
        auto const maximum = snapshot.dimensionMaxHeight;
        if (!core::replay::isValidRecordedHeightRange(minimum, maximum)) {
            throw std::runtime_error(
                std::format("Replay dimension {} has invalid recorded height range [{}, {})", id, minimum, maximum)
            );
        }
        if (!snapshot.dimensionName.empty()) profile->names.insert_or_assign(id, snapshot.dimensionName);

        RecordedDimensionHeightRange const range{minimum, maximum};
        auto const [it, inserted] = profile->heightRanges.emplace(id, range);
        if (!inserted && it->second != range) {
            throw std::runtime_error(
                std::format(
                    "Replay dimension {} has conflicting recorded height ranges [{}, {}) and [{}, {})",
                    id,
                    it->second.minimum,
                    it->second.maximum,
                    minimum,
                    maximum
                )
            );
        }
    }

    std::vector<core::replay::RecordedDimensionDataPayload> payloads;
    extractRecordedCustomDimensions(configPackets, *profile, payloads);
    for (auto const& snapshot : snapshotContexts) {
        auto const id = snapshot.dimensionId;
        if (id < kFirstCustomDimensionId) continue;
        auto [it, inserted] = profile->customDimensions.try_emplace(id);
        if (!inserted) continue;

        auto& fallback       = it->second;
        fallback.dimensionId = id;
        fallback.name = snapshot.dimensionName.empty() ? std::format("playback:custom_{}", id) : snapshot.dimensionName;
        fallback.minHeight = snapshot.dimensionMinHeight;
        fallback.maxHeight = snapshot.dimensionMaxHeight;
        applyDimensionDefinitionFields(fallback.definition, fallback);
        profile->names.insert_or_assign(id, fallback.name);
    }

    std::scoped_lock lock(mContext.stateMutex);
    profile->replayLevelId       = mContext.replayLevelId();
    mReplayDimensionDataPayloads = std::move(payloads);
    mContext.dimensionProfile.store(std::move(profile), std::memory_order_release);
}

void WindowsNativeWorldLaunch::configureReplayDimension(DimensionArguments& args) const {
    auto const profile = mContext.dimensionProfile.load(std::memory_order_acquire);
    if (!profile || profile->replayLevelId.empty() || args.mDerived->mLevel.getLevelId() != profile->replayLevelId)
        return;

    auto const id = dimensionIdValue(*args.mDimId);
    if (auto const name = profile->names.find(id); name != profile->names.end()) args.mName = name->second;

    auto const range = profile->heightRanges.find(id);
    if (range == profile->heightRanges.end()) return;
    args.mHeightRange->mMin = static_cast<short>(range->second.minimum);
    args.mHeightRange->mMax = static_cast<short>(range->second.maximum);
}

void WindowsNativeWorldLaunch::extractRecordedCustomDimensions(
    ConfigurationPackets                                     packets,
    ReplayDimensionProfile&                                  profile,
    std::vector<core::replay::RecordedDimensionDataPayload>& outPayloads
) {
    for (auto const& packet : packets) {
        if (packet.packetId != static_cast<uint16_t>(MinecraftPacketIds::DimensionDataPacket)) continue;
        auto pkt = MinecraftPackets::createPacket(MinecraftPacketIds::DimensionDataPacket);
        if (!pkt) {
            portLogger().warn("Unable to create DimensionDataPacket while inspecting recorded dimensions");
            continue;
        }
        ReadOnlyBinaryStream stream(packet.payload, false);
        if (!pkt->read(stream) || !stream.ensureReadCompleted()) {
            portLogger().warn("Unable to decode recorded DimensionDataPacket");
            continue;
        }
        if (std::ranges::none_of(outPayloads, [&](auto const& entry) { return entry.payload == packet.payload; })) {
            outPayloads.push_back({packet.payload, false});
        }

        auto const& data = static_cast<DimensionDataPacket const&>(*pkt);
        for (auto const& [name, def] : data.mDimensionDefinitionGroup->mDimensionDefinitions.get()) {
            [&](auto const& definition) {
                if constexpr (requires { definition.mDimensionType; }) {
                    auto const id = dimensionIdValue(*definition.mDimensionType);
                    if (id < kFirstCustomDimensionId || id >= std::numeric_limits<uint16_t>::max() || name.empty()) {
                        return;
                    }

                    // Snapshots describe the actual recorded terrain, even if the packet's range is invalid.
                    auto range = profile.heightRanges.find(id);
                    if (range == profile.heightRanges.end()) {
                        auto const packetRange = extractDimensionDefinitionHeightRange(definition);
                        if (!packetRange) {
                            portLogger().warn(
                                "Skipping recorded custom dimension '{}' (id={}) with invalid height range",
                                name,
                                id
                            );
                            return;
                        }
                        range = profile.heightRanges.emplace(id, *packetRange).first;
                    }
                    auto& recorded       = profile.customDimensions[id];
                    recorded.dimensionId = id;
                    recorded.name        = name;
                    recorded.minHeight   = range->second.minimum;
                    recorded.maxHeight   = range->second.maximum;
                    applyDimensionDefinitionFields(recorded.definition, recorded, &definition);
                    profile.names.insert_or_assign(id, name);
                }
            }(def);
        }
    }
}

void WindowsNativeWorldLaunch::applyRecordedDimensionDataToClient() {
    LegacyClientNetworkHandler* handler;
    {
        std::scoped_lock lock(mContext.stateMutex);
        handler = mContext.networkHandler;
    }
    if (!handler) return;

    for (auto& entry : mReplayDimensionDataPayloads) {
        if (entry.applied) continue;
        auto                 packet = MinecraftPackets::createPacket(MinecraftPacketIds::DimensionDataPacket);
        ReadOnlyBinaryStream stream(entry.payload, false);
        if (!packet || !packet->mHandler || !packet->read(stream) || !stream.ensureReadCompleted()) {
            portLogger().warn("Unable to pre-apply recorded DimensionDataPacket to replay client");
            continue;
        }
        WindowsReplayContext::InjectionGuard guard(mContext, packet.get());
        packet->mHandler->handle(handler->mServerGuid.get(), *handler, packet);
        entry.applied = true;
    }

    Player* player;
    {
        std::scoped_lock lock(mContext.stateMutex);
        player = mContext.replayPlayer;
    }
    auto const profile = mContext.dimensionProfile.load(std::memory_order_acquire);
    if (!player || !profile) return;
    auto& level = player->getLevel();
    for (auto const& [id, custom] : profile->customDimensions) {
        (void)id;
        registerCustomDimension(level, custom, "client");
    }
}

void WindowsNativeWorldLaunch::registerCustomDimension(
    Level&                                                 level,
    ReplayDimensionProfile::RecordedCustomDimension const& custom,
    std::string_view                                       side
) {
    auto const id = custom.dimensionId;
    if (id < kFirstCustomDimensionId || id >= std::numeric_limits<uint16_t>::max() || custom.name.empty()) return;

    [&](auto& mgr) {
        if constexpr (requires(std::string const& name, DimensionType dimType) {
                          mgr.mDimensionDefinitionGroup;
                          mgr.mDimensionNameIdStore;
                          mgr._registerCustomDimensionWithFactory(name, dimType);
                      }) {
            auto const dimId = DimensionIdType{static_cast<uint16_t>(id)};
            auto*      store = resolveDimensionNameIdStore(mgr.mDimensionNameIdStore.get().get());
            if (store) {
                auto const& map    = store->mNameIdMap;
                auto const  byName = map.mRight.find(custom.name);
                auto const  byId   = map.mLeft.find(dimId);
                if (byName != map.mRight.end() && dimensionIdValue(byName->second) != id) {
                    portLogger().warn(
                        "Skipping custom dimension '{}' (id={}) on replay {}: name already mapped to id={}",
                        custom.name,
                        id,
                        side,
                        dimensionIdValue(byName->second)
                    );
                    return;
                }
                if (byId != map.mLeft.end() && byId->second != custom.name) {
                    portLogger().warn(
                        "Skipping custom dimension '{}' (id={}) on replay {}: id already mapped to '{}'",
                        custom.name,
                        id,
                        side,
                        byId->second
                    );
                    return;
                }
                if (byName != map.mRight.end() && byId != map.mLeft.end()) return;
            }

            auto [it, inserted] = mgr.mDimensionDefinitionGroup->mDimensionDefinitions.get().try_emplace(custom.name);
            if (inserted) {
                applyDimensionDefinitionFields(it->second, custom, &custom.definition);
            } else {
                portLogger().debug(
                    "Dimension definition for '{}' (id={}) was already present on replay {}",
                    custom.name,
                    id,
                    side
                );
            }
            if (store && !store->mNameIdMap.contains(custom.name) && !store->mNameIdMap.contains(dimId)) {
                store->mNameIdMap.emplace(custom.name, dimId);
                if (dimensionIdValue(store->mNextCustomId) <= id && id < dimensionIdValue(store->mMaxId)) {
                    store->mNextCustomId = DimensionIdType{static_cast<uint16_t>(id + 1)};
                }
            }
            mgr._registerCustomDimensionWithFactory(custom.name, makeDimensionType(id));
            portLogger().info(
                "Registered replay custom dimension '{}' (id={}, height=[{}, {})) on replay {}",
                custom.name,
                id,
                custom.minHeight,
                custom.maxHeight,
                side
            );
        } else {
            portLogger().debug(
                "Skipping custom dimension '{}' (id={}) registration on replay {}: unsupported DimensionManager layout",
                custom.name,
                id,
                side
            );
        }
    }(level.getDimensionManager());
}

} // namespace playback::platform::windows::replay
