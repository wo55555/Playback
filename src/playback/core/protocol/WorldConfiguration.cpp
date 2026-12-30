#include "playback/core/protocol/WorldConfiguration.h"

#include "playback/core/protocol/BedrockWireCodec.h"
#include "playback/core/utils/Utf8Truncate.h"
#include "playback/utils/PathUtf8.h"
#include <algorithm>
#include <map>
#include <set>

namespace playback::core::protocol {
namespace {


bool fail(std::string* error, char const* message) {
    if (error) *error = message;
    return false;
}

bool isDefaultVanillaBounds(int32_t id, DimensionHeightBounds const& bounds) noexcept {
    if (id == 0) return bounds.minY == -64 && bounds.maxY == 320;
    if (id == 1) return bounds.minY == 0 && bounds.maxY == 128;
    if (id == 2) return bounds.minY == 0 && bounds.maxY == 256;
    return false;
}


} // namespace
std::vector<DimensionProfile> WorldConfigurationStore::customRegistrationPlan() const {
    std::vector<DimensionProfile> plan;
    for (auto const& p : mProfiles)
        if (p.dimensionId >= kFirstCustomDimensionId) plan.push_back(p);
    std::ranges::sort(plan, {}, &DimensionProfile::dimensionId);
    return plan;
}

std::vector<DimensionProfile> WorldConfigurationStore::dimensionDefinitionPlan() const {
    std::vector<DimensionProfile> plan;
    for (auto const& p : mProfiles) {
        if (p.dimensionId < 0) continue;
        if (isDefaultVanillaBounds(p.dimensionId, p.bounds)
            && (p.name.empty() || p.name == worldVanillaDimensionName(p.dimensionId))) continue;
        plan.push_back(p);
    }
    std::ranges::sort(plan, {}, &DimensionProfile::dimensionId);
    return plan;
}

bool WorldConfigurationStore::setStartGamePacket(std::string_view payload, std::string* outError) {
    if (!validateStartGamePacket(payload, outError)) return false;
    mStartGame.assign(payload);
    return true;
}

bool WorldConfigurationStore::setItemRegistryPacket(std::string_view payload, std::string* outError) {
    if (!validateItemRegistryPacket(payload, outError)) return false;
    mItemRegistry.assign(payload);
    return true;
}

bool WorldConfigurationStore::setDimensionDataPacket(std::string_view payload, std::string* outError) {
    if (!parseDimensionDataPacket(payload, mProfiles, outError)) return false;
    mDimensionData.assign(payload);
    return true;
}

bool WorldConfigurationStore::applyRecordedDimensions(
    std::span<DimensionProfile const> dimensions,
    std::string*                      error
) {
    if (error) error->clear();
    std::map<int32_t, DimensionProfile> recorded;
    for (auto const& p : dimensions) {
        auto const  id = p.dimensionId;
        auto const& b  = p.bounds;
        if (classifyWorldDimension(id) == WorldDimensionKind::Invalid || b.degraded
            || !DimensionHeightBounds::validRange(b.minY, b.maxY) || b.minY % 16 || b.maxY % 16)
            return fail(error, "Invalid recorded dimension or height range");
        auto [it, inserted] = recorded.emplace(id, p);
        auto& prior         = it->second;
        if (!inserted
            && (prior.bounds.minY != b.minY || prior.bounds.maxY != b.maxY
                || (!prior.name.empty() && !p.name.empty() && prior.name != p.name)))
            return fail(error, "Conflicting recorded dimension profiles");
        if (prior.name.empty()) prior.name = p.name;
    }
    auto                  profiles = mProfiles;
    std::set<std::string> recordedNames;
    for (auto& [id, p] : recorded) {
        if (!p.name.empty() && !recordedNames.insert(p.name).second)
            return fail(error, "Duplicate recorded dimension name");
        p.bounds.custom = id >= kFirstCustomDimensionId;
        auto it         = std::ranges::find_if(profiles, [&](auto const& original) {
            return p.bounds.custom && !p.name.empty() ? original.name == p.name : original.dimensionId == id;
        });
        if (it != profiles.end()) {
            if (it->bounds.custom != p.bounds.custom) return fail(error, "Invalid recorded dimension name");
            it->dimensionId = id;
            it->bounds      = p.bounds;
            if (!p.name.empty()) it->name = p.name;
        } else {
            if (p.name.empty() && p.bounds.custom) p.name = "playback:custom_" + std::to_string(id);
            profiles.push_back(std::move(p));
        }
    }
    std::set<int32_t>          ids;
    std::set<std::string_view> names;
    for (auto const& p : profiles) {
        if (!ids.insert(p.dimensionId).second || (!p.name.empty() && !names.insert(p.name).second))
            return fail(error, "Conflicting recorded dimension identity");
    }
    mProfiles = std::move(profiles);
    return true;
}

DimensionHeightBounds WorldConfigurationStore::resolveHeightBounds(
    int32_t                                    id,
    std::optional<std::pair<int32_t, int32_t>> live
) const noexcept {
    if (id >= 0 && live && DimensionHeightBounds::validRange(live->first, live->second))
        return {live->first, live->second, id >= 3, false};
    for (auto const& p : mProfiles) {
        if (p.dimensionId == id) return p.bounds;
    }
    if (id == 0) return {};
    if (id == 1) return {0, 128};
    if (id == 2) return {0, 256};
    return {-64, 320, id >= 3, true};
}

core::replay::ReplayWorldSpec makeReplayLaunchSpec(LaunchWorldRequest const& request, std::filesystem::path replayFile) {
    core::replay::ReplayWorldSpec spec;
    if (!request.worldName.empty()) spec.levelName = request.worldName;
    spec.initialDimensionId = request.initialDimensionId;
    spec.spawnX             = request.spawnX;
    spec.spawnY             = request.spawnY;
    spec.spawnZ             = request.spawnZ;
    spec.timeOfDay          = request.worldTime;
    spec.randomSeed         = request.seed;
    spec.useVoidGenerator   = request.voidGenerator;
    spec.networkVersion     = request.networkVersion;
    if (request.enableServerResourcePacks) spec.replayFile = std::move(replayFile);
    return spec;
}

std::optional<core::replay::ReplayWorldSpec>
WorldConfigurationStore::buildReplayWorldSpec(LaunchWorldRequest const& request, std::string* outError) const {
    if (outError) outError->clear();
    if (!core::replay::isReplayWorldId(request.levelId)) {
        fail(outError, "Invalid replay world id");
        return std::nullopt;
    }
    auto const bounds = resolveHeightBounds(request.initialDimensionId);
    if (bounds.degraded) {
        fail(outError, "Invalid or unregistered initial dimension");
        return std::nullopt;
    }
    if (request.networkVersion < 0) {
        fail(outError, "Invalid network version");
        return std::nullopt;
    }
    auto spec = makeReplayLaunchSpec(
        request,
        request.enableServerResourcePacks ? core::util::utf8ToPath(request.replayFilePath) : std::filesystem::path{}
    );
    spec.levelName = core::utils::sanitizeWorldDisplayName(request.worldName, 256);
    // LaunchWorldRequest already uses integer block positions. The upper height is exclusive.
    spec.spawnX = std::clamp(request.spawnX, -30000000, 30000000);
    spec.spawnY = std::clamp(request.spawnY, bounds.minY, bounds.maxY - 1);
    spec.spawnZ = std::clamp(request.spawnZ, -30000000, 30000000);
    return spec;
}

} // namespace playback::core::protocol
