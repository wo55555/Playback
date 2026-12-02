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
#include "mc/client/renderer/game/LevelRenderer.h"
#include "mc/client/renderer/game/LevelRendererCamera.h"
#include "mc/deps/minecraft_renderer/renderer/Mesh.h"
#include "mc/world/level/BlockPos.h"
#include "mc/world/level/SubChunkPos.h"

#include <cstddef>
#include <cstdint>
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

void clearInstancedMeshData(void* instanced) {
    using ll::memory_literals::operator""_sig;
    using ClearMeshDataFn           = void (*)(void*);
    static ClearMeshDataFn const fn = reinterpret_cast<ClearMeshDataFn>(
        "56 48 83 EC 20 48 89 CE 48 8B 41 10 48 85 C0 74 0E 48 8B 48 28 48 85 C9"_sig.resolve(true)
    );
    if (fn != nullptr && instanced != nullptr) {
        fn(instanced);
    }
}

bool evictStaleInstancedIfSharedEmpty(void* instanced) {
    if (instanced == nullptr) return false;
    auto const* const     bytes           = static_cast<std::uint8_t const*>(instanced);
    constexpr std::size_t kInstGeomOffset = 0x20;
    auto const* const     shared          = *reinterpret_cast<void* const*>(bytes + 0x10);
    auto const* const     instGeom = *reinterpret_cast<::RenderChunkGeometry const* const*>(bytes + kInstGeomOffset);
    if (instGeom == nullptr) return false;
    auto const* const sharedGeom =
        shared != nullptr
            ? *reinterpret_cast<::RenderChunkGeometry const* const*>(static_cast<std::uint8_t const*>(shared) + 0x28)
            : nullptr;
    if (sharedGeom == nullptr || !hasRenderableMesh(*sharedGeom)) {
        if (instGeom != sharedGeom || !isGeometryEmpty(*instGeom)) {
            clearInstancedMeshData(instanced);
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
        auto const* bytes    = reinterpret_cast<std::uint8_t const*>(inst);
        auto const* instGeom = *reinterpret_cast<::RenderChunkGeometry const* const*>(bytes + 0x20);
        auto const* nextGeom = *reinterpret_cast<::RenderChunkGeometry const* const*>(bytes + 0x68);
        if ((instGeom != nullptr && !isGeometryEmpty(*instGeom))
            || (nextGeom != nullptr && !isGeometryEmpty(*nextGeom))) {
            clearInstancedMeshData(inst);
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
    ::dragon::RenderMetadata const& renderMetadata,
    bool                            useSplitStream
) {
    bool const active   = playback::visuals::isReplayWorldEnvActive();
    bool const preEmpty = active && isBuiltMeshEmptyOrInvalid(builder, isBuilding);
    origin(builder, bufferResourceService, isBuilding, renderMetadata, useSplitStream);
    if (active && isBuilding && (preEmpty || isGeometryEmpty(*this))) {
        this->reset();
        evictEmptySubChunkInstances(*this->mPosition);
    }
}

using ::ll::memory_literals::operator""_sig;
struct RenderChunkInstancedPromoteHookTag {};
LL_TYPE_STATIC_HOOK(
    RenderChunkInstancedPromoteHook,
    ll::memory::HookPriority::Normal,
    RenderChunkInstancedPromoteHookTag,
    "56 57 53 48 83 EC 40 48 8B 05 ?? ?? ?? ?? 48 31 E0 48 89 44 24 38 0F B6 41 09 3C 01"_sig,
    bool,
    void* instanced
) {
    bool const promoted = origin(instanced);
    if (playback::visuals::isReplayWorldEnvActive()) {
        evictStaleInstancedIfSharedEmpty(instanced);
    }
    return promoted;
}

} // namespace

void appendRenderChunkEvictionHookSlots(std::vector<HookSlot>& slots) {
    slots.push_back(makeHookSlot<RenderChunkGeometryEndRebuildHook>("RenderChunkGeometry::endRebuild"));
    slots.push_back(makeHookSlot<RenderChunkInstancedPromoteHook>("RenderChunkInstanced::promoteSortedGeometry"));
}

} // namespace playback::game::variants
