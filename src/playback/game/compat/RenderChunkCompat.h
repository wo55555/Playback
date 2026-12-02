#pragma once

#if defined(_WIN32)                                                                                            \
    && (PLAYBACK_MC_CODE == 2610 || PLAYBACK_MC_CODE == 2620 || PLAYBACK_MC_CODE == 2640                       \
        || PLAYBACK_MC_CODE == 2650 || PLAYBACK_MC_CODE == 2660)
#define PLAYBACK_HAS_RENDER_CHUNK_EVICTION_HOOKS 1
#else
#define PLAYBACK_HAS_RENDER_CHUNK_EVICTION_HOOKS 0
#endif

#if PLAYBACK_HAS_RENDER_CHUNK_EVICTION_HOOKS

#include "playback/ports/PlatformHost.h"

#include "ll/api/memory/Hook.h"
#if PLAYBACK_MC_CODE != 2650
#include "ll/api/memory/Signature.h"
#endif
#include "ll/api/service/Bedrock.h"
#include "mc/client/game/ClientInstance.h"
#include "mc/client/player/LocalPlayer.h"
#include "mc/client/renderer/chunks/RenderChunkBuilder.h"
#include "mc/client/renderer/chunks/RenderChunkCoordinator.h"
#include "mc/client/renderer/chunks/RenderChunkGeometry.h"
#if PLAYBACK_MC_CODE >= 2650
#include "mc/client/renderer/chunks/RenderChunkInstanced.h"
#include "mc/client/renderer/chunks/RenderChunkShared.h"
#endif
#include "mc/client/renderer/game/LevelRenderer.h"
#include "mc/client/renderer/game/LevelRendererCamera.h"
#include "mc/deps/minecraft_renderer/renderer/Mesh.h"
#include "mc/world/level/BlockPos.h"
#include "mc/world/level/SubChunkPos.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <variant>

namespace playback::game::compat {

[[nodiscard]] inline bool isBuiltMeshEmptyOrInvalid(::RenderChunkBuilder const& builder, bool isBuilding) {
    if (!isBuilding) return false;
    ::mce::Mesh const* mesh = builder.mBuiltMesh.get();
    return mesh == nullptr || !mesh->isValid();
}

[[nodiscard]] inline bool isGeometryEmpty(::RenderChunkGeometry const& geometry) {
    return std::holds_alternative<std::monostate>(geometry.mMeshData.get());
}

[[nodiscard]] inline bool hasRenderableMesh(::RenderChunkGeometry const& geometry) {
    return !isGeometryEmpty(geometry)
        && geometry.mFlags.get().test(static_cast<std::size_t>(::RenderChunkGeometry::Bit::CanRender));
}

#if PLAYBACK_MC_CODE == 2610

// RenderChunkInstanced::clearMeshData is inlined in 26.10; this mirrors its body.
inline void clearInstancedMeshData(void* instanced) {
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

#elif PLAYBACK_MC_CODE == 2620 || PLAYBACK_MC_CODE == 2640

inline void clearInstancedMeshData(void* instanced) {
    using ll::memory_literals::operator""_sig;
    using ClearMeshDataFn           = void (*)(void*);
    static ClearMeshDataFn const fn = reinterpret_cast<ClearMeshDataFn>(
        "56 48 83 EC 20 48 89 CE 48 8B 41 10 48 85 C0 74 0E 48 8B 48 28 48 85 C9"_sig.resolve(true)
    );
    if (fn != nullptr && instanced != nullptr) {
        fn(instanced);
    }
}

#elif PLAYBACK_MC_CODE == 2660

inline void clearInstancedMeshData(::RenderChunkInstanced* instanced) {
    using ll::memory_literals::operator""_sig;
    using ClearMeshDataFn           = void (*)(::RenderChunkInstanced*);
    static ClearMeshDataFn const fn = reinterpret_cast<ClearMeshDataFn>(
        "56 48 83 EC 20 48 89 CE 48 8B 41 10 48 85 C0 74 ? 48 8B 48 28"_sig.resolve(true)
    );
    if (fn != nullptr && instanced != nullptr) {
        fn(instanced);
    }
}

[[nodiscard]] inline std::shared_ptr<::RenderChunkInstanced>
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

#endif

#if PLAYBACK_MC_CODE <= 2640

inline bool evictStaleInstancedIfSharedEmpty(void* instanced) {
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

inline void evictEmptySubChunkInstances(::BlockPos const& worldPos) {
    auto client = ll::service::getClientInstance();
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

#else

inline bool evictStaleInstancedIfSharedEmpty(::RenderChunkInstanced& instanced) {
    auto const& shared   = instanced.mRenderChunkShared;
    auto const& instGeom = instanced.mCurrentRenderChunkGeometry;
    if (!instGeom) return false;
    auto const* const sharedGeom = shared ? shared->mCurrentRenderChunkGeometry.get() : nullptr;
    if (sharedGeom == nullptr || !hasRenderableMesh(*sharedGeom)) {
        if (instGeom.get() != sharedGeom || !isGeometryEmpty(*instGeom)) {
#if PLAYBACK_MC_CODE == 2650
            instanced.clearMeshData();
#else
            clearInstancedMeshData(&instanced);
#endif
            return true;
        }
    }
    return false;
}

inline void evictEmptySubChunkInstances(::BlockPos const& worldPos) {
    auto client = ll::service::getClientInstance();
    if (!client) return;
    auto* renderer = client->getLevelRenderer();
    auto* player   = client->getLocalPlayer();
    if (!renderer || !player) return;
    auto coordinator = renderer->getRenderChunkCoordinator(player->getDimensionId());
    if (!coordinator) return;
    SubChunkPos const scPos{worldPos.x >> 4, worldPos.y >> 4, worldPos.z >> 4};
    for (auto* camera : *coordinator->mLevelRendererCameraListenerList) {
        if (!camera) continue;
#if PLAYBACK_MC_CODE == 2650
        auto* inst = camera->getRenderChunkInstancedAt(scPos);
#else
        auto inst = getRenderChunkInstancedAtSharedBySig(*camera, scPos);
#endif
        if (!inst) continue;
        auto const& instGeom = inst->mCurrentRenderChunkGeometry;
        auto const& nextGeom = inst->mNextRenderChunkGeometry;
        if ((instGeom != nullptr && !isGeometryEmpty(*instGeom))
            || (nextGeom != nullptr && !isGeometryEmpty(*nextGeom))) {
#if PLAYBACK_MC_CODE == 2650
            inst->clearMeshData();
#else
            clearInstancedMeshData(inst.get());
#endif
        }
    }
}

#endif

} // namespace playback::game::compat

#if PLAYBACK_MC_CODE <= 2640

#define PLAYBACK_DEFINE_RENDER_CHUNK_END_REBUILD_HOOK(HookName, IsActiveFn)                                            \
    LL_TYPE_INSTANCE_HOOK(                                                                                             \
        HookName,                                                                                                      \
        ll::memory::HookPriority::Normal,                                                                              \
        RenderChunkGeometry,                                                                                           \
        &RenderChunkGeometry::endRebuild,                                                                              \
        void,                                                                                                          \
        ::RenderChunkBuilder&           builder,                                                                       \
        ::mce::BufferResourceService&   bufferResourceService,                                                         \
        bool                            isBuilding,                                                                    \
        ::dragon::RenderMetadata const& renderMetadata,                                                                \
        bool                            useSplitStream                                                                 \
    ) {                                                                                                                \
        bool const active = IsActiveFn();                                                                              \
        bool const preEmpty =                                                                                          \
            active && ::playback::game::compat::isBuiltMeshEmptyOrInvalid(builder, isBuilding);                        \
        origin(builder, bufferResourceService, isBuilding, renderMetadata, useSplitStream);                            \
        if (active && isBuilding && (preEmpty || ::playback::game::compat::isGeometryEmpty(*this))) {                  \
            this->reset();                                                                                             \
            ::playback::game::compat::evictEmptySubChunkInstances(*this->mPosition);                                   \
        }                                                                                                              \
    }

#elif PLAYBACK_MC_CODE == 2650

#define PLAYBACK_DEFINE_RENDER_CHUNK_END_REBUILD_HOOK(HookName, IsActiveFn)                                            \
    LL_TYPE_INSTANCE_HOOK(                                                                                             \
        HookName,                                                                                                      \
        ll::memory::HookPriority::Normal,                                                                              \
        RenderChunkGeometry,                                                                                           \
        &RenderChunkGeometry::endRebuild,                                                                              \
        void,                                                                                                          \
        ::RenderChunkBuilder&           builder,                                                                       \
        ::mce::BufferResourceService&   bufferResourceService,                                                         \
        bool                            isBuilding,                                                                    \
        bool                            alreadyHadGeometry,                                                            \
        ::dragon::RenderMetadata const& renderMetadata,                                                                \
        bool                            useSplitStream                                                                 \
    ) {                                                                                                                \
        bool const active = IsActiveFn();                                                                              \
        bool const preEmpty =                                                                                          \
            active && ::playback::game::compat::isBuiltMeshEmptyOrInvalid(builder, isBuilding);                        \
        origin(builder, bufferResourceService, isBuilding, alreadyHadGeometry, renderMetadata, useSplitStream);        \
        if (active && isBuilding && (preEmpty || ::playback::game::compat::isGeometryEmpty(*this))) {                  \
            this->reset();                                                                                             \
            ::playback::game::compat::evictEmptySubChunkInstances(*this->mPosition);                                   \
        }                                                                                                              \
    }

#elif PLAYBACK_MC_CODE == 2660

#define PLAYBACK_DEFINE_RENDER_CHUNK_END_REBUILD_HOOK(HookName, IsActiveFn)                                            \
    LL_TYPE_INSTANCE_HOOK(                                                                                             \
        HookName,                                                                                                      \
        ll::memory::HookPriority::Normal,                                                                              \
        RenderChunkGeometry,                                                                                           \
        &RenderChunkGeometry::endRebuild,                                                                              \
        void,                                                                                                          \
        ::RenderChunkBuilder&                                                    builder,                              \
        ::mce::BufferResourceService&                                            bufferResourceService,                \
        ::RenderChunkVertexStreaming::RenderChunkVertexStreamPlanRegistry const& renderChunkVertexStreamPlanRegistry,  \
        bool                                                                     isBuilding,                           \
        bool                                                                     alreadyHadGeometry,                   \
        ::dragon::RenderMetadata const&                                          renderMetadata,                       \
        bool                                                                     useSplitStream                        \
    ) {                                                                                                                \
        bool const active = IsActiveFn();                                                                              \
        bool const preEmpty =                                                                                          \
            active && ::playback::game::compat::isBuiltMeshEmptyOrInvalid(builder, isBuilding);                        \
        origin(                                                                                                        \
            builder,                                                                                                   \
            bufferResourceService,                                                                                     \
            renderChunkVertexStreamPlanRegistry,                                                                       \
            isBuilding,                                                                                                \
            alreadyHadGeometry,                                                                                        \
            renderMetadata,                                                                                            \
            useSplitStream                                                                                             \
        );                                                                                                             \
        if (active && isBuilding && (preEmpty || ::playback::game::compat::isGeometryEmpty(*this))) {                  \
            this->reset();                                                                                             \
            ::playback::game::compat::evictEmptySubChunkInstances(*this->mPosition);                                   \
        }                                                                                                              \
    }

#endif

#if PLAYBACK_MC_CODE == 2610
#define PLAYBACK_RENDER_CHUNK_PROMOTE_SIG                                                                              \
    "48 89 5C 24 10 48 89 6C 24 18 56 57 41 56 48 83 EC 30 48 8B D9 0F B6 41 09 90 3C 01"_sig
#elif PLAYBACK_MC_CODE == 2620
#define PLAYBACK_RENDER_CHUNK_PROMOTE_SIG                                                                              \
    "56 57 53 48 83 EC 40 48 8B 05 ?? ?? ?? ?? 48 31 E0 48 89 44 24 38 0F B6 41 09 3C 01"_sig
#elif PLAYBACK_MC_CODE == 2640
#define PLAYBACK_RENDER_CHUNK_PROMOTE_SIG                                                                              \
    "56 57 53 48 83 EC ?? 48 8B 05 ?? ?? ?? ?? 48 31 E0 48 89 44 24 ?? 0F B6 41 09 3C 01"_sig
#endif

#if PLAYBACK_MC_CODE <= 2640

#define PLAYBACK_DEFINE_RENDER_CHUNK_PROMOTE_HOOK(HookName, IsActiveFn)                                                \
    using ::ll::memory_literals::operator""_sig;                                                                       \
    struct HookName##Tag {};                                                                                           \
    LL_TYPE_STATIC_HOOK(                                                                                               \
        HookName,                                                                                                      \
        ll::memory::HookPriority::Normal,                                                                              \
        HookName##Tag,                                                                                                 \
        PLAYBACK_RENDER_CHUNK_PROMOTE_SIG,                                                                             \
        bool,                                                                                                          \
        void* instanced                                                                                                \
    ) {                                                                                                                \
        bool const promoted = origin(instanced);                                                                       \
        if (IsActiveFn()) {                                                                                            \
            ::playback::game::compat::evictStaleInstancedIfSharedEmpty(instanced);                                     \
        }                                                                                                              \
        return promoted;                                                                                               \
    }

#else

#define PLAYBACK_DEFINE_RENDER_CHUNK_PROMOTE_HOOK(HookName, IsActiveFn)                                                \
    LL_TYPE_INSTANCE_HOOK(                                                                                             \
        HookName,                                                                                                      \
        ll::memory::HookPriority::Normal,                                                                              \
        RenderChunkInstanced,                                                                                          \
        &RenderChunkInstanced::promoteSortedGeometry,                                                                  \
        void                                                                                                           \
    ) {                                                                                                                \
        origin();                                                                                                      \
        if (IsActiveFn()) {                                                                                            \
            ::playback::game::compat::evictStaleInstancedIfSharedEmpty(*this);                                         \
        }                                                                                                              \
    }

#endif

#endif // PLAYBACK_HAS_RENDER_CHUNK_EVICTION_HOOKS
