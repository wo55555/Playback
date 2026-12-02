#include "playback/game/variants/render_chunk/RenderChunkEvictionVariant.h"

#include "playback/game/Services.h"
#include "playback/visuals/ReplayWorldEnvState.h"

#include "ll/api/memory/Hook.h"
#include "ll/api/memory/Signature.h"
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
#include <memory>
#include <new>
#include <utility>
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

void clearInstancedMeshData(::RenderChunkInstanced* instanced) {
    using ll::memory_literals::operator""_sig;
    using ClearMeshDataFn           = void (*)(::RenderChunkInstanced*);
    static ClearMeshDataFn const fn = reinterpret_cast<ClearMeshDataFn>(
        "56 48 83 EC 20 48 89 CE 48 8B 41 10 48 85 C0 74 ? 48 8B 48 28"_sig.resolve(true)
    );
    if (fn != nullptr && instanced != nullptr) {
        fn(instanced);
    }
}

[[nodiscard]] std::shared_ptr<::RenderChunkInstanced>
getRenderChunkInstancedAtSharedBySig(::LevelRendererCamera const& camera, ::SubChunkPos const& scPos) {
    using ll::memory_literals::operator""_sig;
    using GetRenderChunkInstancedAtSharedFn = std::shared_ptr<::RenderChunkInstanced>* (*)(
        ::LevelRendererCamera const*,
        std::shared_ptr<::RenderChunkInstanced>*,
        ::SubChunkPos const&
    );
    static GetRenderChunkInstancedAtSharedFn const fn = reinterpret_cast<GetRenderChunkInstancedAtSharedFn>(
        "41 57 41 56 41 55 41 54 56 57 55 53 48 89 D0 4C 8B 89 E8 05 00 00"_sig.resolve(true)
    );
    if (fn == nullptr) return {};
    alignas(std::shared_ptr<::RenderChunkInstanced>) std::byte storage[sizeof(std::shared_ptr<::RenderChunkInstanced>)];
    auto* rawOut = reinterpret_cast<std::shared_ptr<::RenderChunkInstanced>*>(storage);
    fn(&camera, rawOut, scPos);
    auto*                                   constructed = std::launder(rawOut);
    std::shared_ptr<::RenderChunkInstanced> instanced   = std::move(*constructed);
    std::destroy_at(constructed);
    return instanced;
}

bool evictStaleInstancedIfSharedEmpty(::RenderChunkInstanced& instanced) {
    auto const& shared   = instanced.mRenderChunkShared;
    auto const& instGeom = instanced.mCurrentRenderChunkGeometry;
    if (!instGeom) return false;
    auto const* const sharedGeom = shared ? shared->mCurrentRenderChunkGeometry.get() : nullptr;
    if (sharedGeom == nullptr || !hasRenderableMesh(*sharedGeom)) {
        if (instGeom.get() != sharedGeom || !isGeometryEmpty(*instGeom)) {
            clearInstancedMeshData(&instanced);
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
        auto inst = getRenderChunkInstancedAtSharedBySig(*camera, scPos);
        if (!inst) continue;
        auto const& instGeom = inst->mCurrentRenderChunkGeometry;
        auto const& nextGeom = inst->mNextRenderChunkGeometry;
        if ((instGeom != nullptr && !isGeometryEmpty(*instGeom))
            || (nextGeom != nullptr && !isGeometryEmpty(*nextGeom))) {
            clearInstancedMeshData(inst.get());
        }
    }
}

LL_TYPE_INSTANCE_HOOK(
    RenderChunkGeometryEndRebuildHook,
    ll::memory::HookPriority::Normal,
    RenderChunkGeometry,
    &RenderChunkGeometry::endRebuild,
    void,
    ::RenderChunkBuilder&                                                    builder,
    ::mce::BufferResourceService&                                            bufferResourceService,
    ::RenderChunkVertexStreaming::RenderChunkVertexStreamPlanRegistry const& renderChunkVertexStreamPlanRegistry,
    bool                                                                     isBuilding,
    bool                                                                     alreadyHadGeometry,
    ::dragon::RenderMetadata const&                                          renderMetadata,
    bool                                                                     useSplitStream
) {
    bool const active   = playback::visuals::isReplayWorldEnvActive();
    bool const preEmpty = active && isBuiltMeshEmptyOrInvalid(builder, isBuilding);
    origin(
        builder,
        bufferResourceService,
        renderChunkVertexStreamPlanRegistry,
        isBuilding,
        alreadyHadGeometry,
        renderMetadata,
        useSplitStream
    );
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
