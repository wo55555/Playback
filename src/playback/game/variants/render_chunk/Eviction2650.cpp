#include "playback/game/variants/render_chunk/RenderChunkEvictionVariant.h"

#include "playback/game/Services.h"
#include "playback/visuals/ReplayWorldEnvState.h"

#include "ll/api/memory/Hook.h"
#include "mc/client/game/ClientInstance.h"
#include "mc/client/player/LocalPlayer.h"
#include "mc/client/renderer/chunks/RenderChunkBuilder.h"
#include "mc/client/renderer/chunks/RenderChunkCoordinator.h"
#include "mc/client/renderer/chunks/RenderChunkGeometry.h"
#include "mc/client/renderer/chunks/RenderChunkInstanced.h"
#include "mc/client/renderer/chunks/RenderChunkShared.h"
#include "mc/client/renderer/game/LevelRenderer.h"
#include "mc/client/renderer/game/LevelRendererCamera.h"
#include "mc/deps/minecraft_renderer/renderer/Mesh.h"
#include "mc/world/level/BlockPos.h"
#include "mc/world/level/SubChunkPos.h"

#include <cstddef>
#include <variant>

namespace playback::game::variants {

namespace {

[[nodiscard]] bool isBuiltMeshEmptyOrInvalid(::RenderChunkBuilder const& builder, bool isBuilding) {
    if (!isBuilding) return false;
    ::mce::Mesh const* mesh = builder.mBuiltMesh.get();
    return mesh == nullptr || !mesh->isValid();
}

[[nodiscard]] bool isGeometryEmpty(::RenderChunkGeometry const& geometry) {
    return std::holds_alternative<std::monostate>(geometry.mMeshData.get());
}

[[nodiscard]] bool hasRenderableMesh(::RenderChunkGeometry const& geometry) {
    return !isGeometryEmpty(geometry)
        && geometry.mFlags.get().test(static_cast<std::size_t>(::RenderChunkGeometry::Bit::CanRender));
}

bool evictStaleInstancedIfSharedEmpty(::RenderChunkInstanced& instanced) {
    auto const& shared   = instanced.mRenderChunkShared;
    auto const& instGeom = instanced.mCurrentRenderChunkGeometry;
    if (!instGeom) return false;
    auto const* const sharedGeom = shared ? shared->mCurrentRenderChunkGeometry.get() : nullptr;
    if (sharedGeom == nullptr || !hasRenderableMesh(*sharedGeom)) {
        if (instGeom.get() != sharedGeom || !isGeometryEmpty(*instGeom)) {
            instanced.clearMeshData();
            return true;
        }
    }
    return false;
}

void evictEmptySubChunkInstances(::BlockPos const& worldPos) {
    auto client = playback::game::clientInstance();
    if (!client) return;
    auto* renderer = client->getLevelRenderer();
    auto* player   = client->getLocalPlayer();
    if (!renderer || !player) return;
    auto coordinator = renderer->getRenderChunkCoordinator(player->getDimensionId());
    if (!coordinator) return;
    SubChunkPos const scPos{worldPos.x >> 4, worldPos.y >> 4, worldPos.z >> 4};
    for (auto* camera : *coordinator->mLevelRendererCameraListenerList) {
        if (!camera) continue;
        auto* inst = camera->getRenderChunkInstancedAt(scPos);
        if (!inst) continue;
        auto const& instGeom = inst->mCurrentRenderChunkGeometry;
        auto const& nextGeom = inst->mNextRenderChunkGeometry;
        if ((instGeom != nullptr && !isGeometryEmpty(*instGeom))
            || (nextGeom != nullptr && !isGeometryEmpty(*nextGeom))) {
            inst->clearMeshData();
        }
    }
}

LL_TYPE_INSTANCE_HOOK(
    RenderChunkGeometryEndRebuildHook,
    ll::memory::HookPriority::Normal,
    RenderChunkGeometry,
    &RenderChunkGeometry::endRebuild,
    void,
    ::RenderChunkBuilder&           builder,
    ::mce::BufferResourceService&   bufferResourceService,
    bool                            isBuilding,
    bool                            alreadyHadGeometry,
    ::dragon::RenderMetadata const& renderMetadata,
    bool                            useSplitStream
) {
    bool const active   = playback::visuals::isReplayWorldEnvActive();
    bool const preEmpty = active && isBuiltMeshEmptyOrInvalid(builder, isBuilding);
    origin(builder, bufferResourceService, isBuilding, alreadyHadGeometry, renderMetadata, useSplitStream);
    if (active && isBuilding && (preEmpty || isGeometryEmpty(*this))) {
        this->reset();
        evictEmptySubChunkInstances(*this->mPosition);
    }
}

LL_TYPE_INSTANCE_HOOK(
    RenderChunkInstancedPromoteHook,
    ll::memory::HookPriority::Normal,
    RenderChunkInstanced,
    &RenderChunkInstanced::promoteSortedGeometry,
    void
) {
    origin();
    if (playback::visuals::isReplayWorldEnvActive()) {
        evictStaleInstancedIfSharedEmpty(*this);
    }
}

} // namespace

void appendRenderChunkEvictionHookSlots(std::vector<HookSlot>& slots) {
    slots.push_back(makeHookSlot<RenderChunkGeometryEndRebuildHook>("RenderChunkGeometry::endRebuild"));
    slots.push_back(makeHookSlot<RenderChunkInstancedPromoteHook>("RenderChunkInstanced::promoteSortedGeometry"));
}

} // namespace playback::game::variants
