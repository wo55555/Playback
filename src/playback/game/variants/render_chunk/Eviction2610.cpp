#include "playback/game/variants/render_chunk/RenderChunkEvictionVariant.h"

#include "playback/game/Services.h"
#include "playback/ports/PlatformHost.h"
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

// RenderChunkInstanced::clearMeshData is inlined in 26.10; this mirrors its body.
void clearInstancedMeshData(void* instanced) {
    using ll::memory_literals::operator""_sig;
    using ResetIndicesFn                     = void (*)(void*);
    static ResetIndicesFn const resetIndices = [] {
        auto const fn = reinterpret_cast<ResetIndicesFn>(
            "48 89 5C 24 10 48 89 74 24 18 48 89 7C 24 20 41 56 48 83 EC 60 48 8B F1 48 85 C9 74 ? 80 79 10 02"_sig
                .resolve(true)
        );
        if (fn == nullptr) {
            playback::ports::logWarn("Replay world env: RenderChunkInstanced::_resetIndices not found");
        }
        return fn;
    }();
    if (instanced == nullptr) return;
    auto* const bytes     = static_cast<std::uint8_t*>(instanced);
    auto const  resetGeom = [](void* geometry) {
        if (geometry != nullptr) static_cast<::RenderChunkGeometry*>(geometry)->reset();
    };
    if (auto* const shared = *reinterpret_cast<std::uint8_t**>(bytes + 0x10); shared != nullptr) {
        resetGeom(*reinterpret_cast<void**>(shared + 0x28));
    }
    resetGeom(*reinterpret_cast<void**>(bytes + 0x20));
    bytes[8] &= static_cast<std::uint8_t>(~0x10u);
    resetGeom(*reinterpret_cast<void**>(bytes + 0x58));
    resetGeom(*reinterpret_cast<void**>(bytes + 0x68));
    if (resetIndices != nullptr) {
        resetIndices(bytes + 0x30);
        resetIndices(bytes + 0x78);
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
    "48 89 5C 24 10 48 89 6C 24 18 56 57 41 56 48 83 EC 30 48 8B D9 0F B6 41 09 90 3C 01"_sig,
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
