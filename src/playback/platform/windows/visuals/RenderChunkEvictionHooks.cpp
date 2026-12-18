#include "playback/platform/windows/visuals/RenderChunkEvictionHooks.h"

#include "playback/platform/windows/game/sym/GameSymbols.h"
#include "playback/platform/windows/game/AdaptiveHook.h"
#include "playback/platform/windows/game/Services.h"
#include "playback/platform/windows/game/sym/SignatureResolve.h"
#include "playback/utils/Log.h"
#include "playback/profiles/ActiveProfile.h"
#include "playback/visuals/ReplayWorldEnvHooks.h"
#include "playback/visuals/ReplayWorldEnvState.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/game/IClientInstance.h"
#include "mc/client/player/LocalPlayer.h"
#include "mc/client/renderer/chunks/RenderChunkBuilder.h"
#include "mc/client/renderer/chunks/RenderChunkCoordinator.h"
#include "mc/client/renderer/chunks/RenderChunkGeometry.h"
#include "mc/client/renderer/chunks/RenderChunkInstanced.h"
#include "mc/client/renderer/chunks/RenderChunkShared.h"
#include "mc/client/renderer/game/LevelRenderer.h"
#include "mc/client/renderer/game/LevelRendererCamera.h"
#include "mc/client/renderer/game/LevelRendererPlayer.h"
#include "mc/deps/minecraft_renderer/renderer/Mesh.h"
#include "mc/world/level/BlockPos.h"
#include "mc/world/level/SubChunkPos.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <utility>
#include <variant>

namespace playback::visuals {

namespace {

std::atomic<bool>          gExportChunkFadeSkip{false};
std::atomic<std::uint64_t> gRenderChunkProgressCounter{0};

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

template <typename InstT>
inline constexpr bool kHasTypedInstancedFields = requires(InstT const& inst) {
    inst.mRenderChunkShared;
    inst.mCurrentRenderChunkGeometry;
    inst.mNextRenderChunkGeometry;
};

template <typename InstT = ::RenderChunkInstanced>
void clearInstancedMeshData(InstT* instanced) {
    if (instanced == nullptr) return;
    if constexpr (profiles::kActiveProfile.hasSignature(game::sig::keys::RenderChunkResetIndices)) {
        // RenderChunkInstanced::clearMeshData is inlined in 26.10; mirror its body using _resetIndices.
        using ResetIndicesFn                     = void (*)(void*);
        static ResetIndicesFn const resetIndices = [] {
            auto const fn =
                reinterpret_cast<ResetIndicesFn>(game::sig::resolveSignature(game::sig::keys::RenderChunkResetIndices));
            if (fn == nullptr) {
                log::warn(game::activeContext(), "Replay world env: RenderChunkInstanced::_resetIndices not found");
            }
            return fn;
        }();
        auto* const bytes     = reinterpret_cast<std::uint8_t*>(instanced);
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
    } else if constexpr (profiles::kActiveProfile.hasSignature(game::sig::keys::RenderChunkClearMeshData)) {
        using ClearMeshDataFn = void (*)(void*);
        static ClearMeshDataFn const fn =
            reinterpret_cast<ClearMeshDataFn>(game::sig::resolveSignature(game::sig::keys::RenderChunkClearMeshData));
        if (fn != nullptr) {
            fn(instanced);
        }
    } else {
        instanced->clearMeshData();
    }
}

template <typename InstT = ::RenderChunkInstanced>
[[nodiscard]] std::shared_ptr<InstT>
getRenderChunkInstancedAtSharedBySig(::LevelRendererCamera const& camera, ::SubChunkPos const& scPos) {
    using GetRenderChunkInstancedAtSharedFn =
        std::shared_ptr<InstT>* (*)(::LevelRendererCamera const*, std::shared_ptr<InstT>*, ::SubChunkPos const&);
    static GetRenderChunkInstancedAtSharedFn const fn = reinterpret_cast<GetRenderChunkInstancedAtSharedFn>(
        game::sig::resolveSignature(game::sig::keys::RenderChunkGetInstancedAtShared)
    );
    if (fn == nullptr) return {};
    alignas(std::shared_ptr<InstT>) std::byte storage[sizeof(std::shared_ptr<InstT>)];
    auto*                                     rawOut = reinterpret_cast<std::shared_ptr<InstT>*>(storage);
    fn(&camera, rawOut, scPos);
    auto*                  constructed = std::launder(rawOut);
    std::shared_ptr<InstT> instanced   = std::move(*constructed);
    std::destroy_at(constructed);
    return instanced;
}

[[maybe_unused]] bool evictStaleInstancedIfSharedEmptyRaw(void* instanced) {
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
            clearInstancedMeshData(static_cast<::RenderChunkInstanced*>(instanced));
            return true;
        }
    }
    return false;
}

template <typename InstT = ::RenderChunkInstanced>
bool evictStaleInstancedIfSharedEmptyTyped(InstT& instanced) {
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

template <typename InstT = ::RenderChunkInstanced, typename CameraT = ::LevelRendererCamera>
void evictEmptySubChunkInstances(::BlockPos const& worldPos) {
    auto client = playback::game::clientInstance();
    if (!client) return;
    auto* renderer = client->getLevelRenderer();
    auto* player   = client->getLocalPlayer();
    if (!renderer || !player) return;
    auto coordinator = renderer->getRenderChunkCoordinator(player->getDimensionId());
    if (!coordinator) return;
    SubChunkPos const scPos{worldPos.x >> 4, worldPos.y >> 4, worldPos.z >> 4};
    for (CameraT* camera : *coordinator->mLevelRendererCameraListenerList) {
        if (!camera) continue;
        if constexpr (profiles::kActiveProfile.hasSignature(game::sig::keys::RenderChunkGetInstancedAtShared)) {
            auto inst = getRenderChunkInstancedAtSharedBySig<InstT>(*camera, scPos);
            if (!inst) continue;
            auto const& instGeom = inst->mCurrentRenderChunkGeometry;
            auto const& nextGeom = inst->mNextRenderChunkGeometry;
            if ((instGeom != nullptr && !isGeometryEmpty(*instGeom))
                || (nextGeom != nullptr && !isGeometryEmpty(*nextGeom))) {
                clearInstancedMeshData(inst.get());
            }
        } else {
            auto* inst = camera->getRenderChunkInstancedAt(scPos);
            if (!inst) continue;
            if constexpr (kHasTypedInstancedFields<InstT>) {
                auto const& instGeom = inst->mCurrentRenderChunkGeometry;
                auto const& nextGeom = inst->mNextRenderChunkGeometry;
                if ((instGeom != nullptr && !isGeometryEmpty(*instGeom))
                    || (nextGeom != nullptr && !isGeometryEmpty(*nextGeom))) {
                    clearInstancedMeshData(inst);
                }
            } else {
                auto const* bytes    = reinterpret_cast<std::uint8_t const*>(inst);
                auto const* instGeom = *reinterpret_cast<::RenderChunkGeometry const* const*>(bytes + 0x20);
                auto const* nextGeom = *reinterpret_cast<::RenderChunkGeometry const* const*>(bytes + 0x68);
                if ((instGeom != nullptr && !isGeometryEmpty(*instGeom))
                    || (nextGeom != nullptr && !isGeometryEmpty(*nextGeom))) {
                    clearInstancedMeshData(inst);
                }
            }
        }
    }
}

void finishChunkRebuild(
    ::RenderChunkGeometry& geometry,
    bool                   active,
    bool                   isBuilding,
    bool                   preEmpty,
    float                  preReadyTime
) {
    gRenderChunkProgressCounter.fetch_add(1, std::memory_order_relaxed);
    if (active && isBuilding && (preEmpty || isGeometryEmpty(geometry))) {
        geometry.reset();
        evictEmptySubChunkInstances(*geometry.mPosition);
    }
    if (gExportChunkFadeSkip.load(std::memory_order_acquire) && preReadyTime == 0.0f && geometry.mReadyTime > 0.0f) {
        geometry.mReadyTime = std::max(0.001f, geometry.mReadyTime - 60.0f);
    }
}

template <typename GeomT, typename FnPtr>
struct RenderChunkGeometryEndRebuildHook;

// 5-arg: (builder, bufferResourceService, isBuilding, renderMetadata, useSplitStream) — 26.10, 26.20, 26.40.
template <typename GeomT, typename A0, typename A1, typename A3>
struct RenderChunkGeometryEndRebuildHook<GeomT, void (GeomT::*)(A0, A1, bool, A3, bool)>
: game::MemberHookBase<
      RenderChunkGeometryEndRebuildHook<GeomT, void (GeomT::*)(A0, A1, bool, A3, bool)>,
      GeomT,
      ll::memory::HookPriority::Normal,
      void(A0, A1, bool, A3, bool)> {
    static auto identifier() { return &GeomT::endRebuild; }

    void detour(A0 builder, A1 bufferResourceService, bool isBuilding, A3 renderMetadata, bool useSplitStream) {
        bool const  active       = isReplayWorldEnvActive();
        bool const  preEmpty     = active && isBuiltMeshEmptyOrInvalid(builder, isBuilding);
        float const preReadyTime = this->mReadyTime;
        this->origin(builder, bufferResourceService, isBuilding, renderMetadata, useSplitStream);
        finishChunkRebuild(*this, active, isBuilding, preEmpty, preReadyTime);
    }
};

// 6-arg: (builder, bufferResourceService, isBuilding, alreadyHadGeometry, renderMetadata, useSplitStream) — 26.50.
template <typename GeomT, typename A0, typename A1, typename A4>
struct RenderChunkGeometryEndRebuildHook<GeomT, void (GeomT::*)(A0, A1, bool, bool, A4, bool)>
: game::MemberHookBase<
      RenderChunkGeometryEndRebuildHook<GeomT, void (GeomT::*)(A0, A1, bool, bool, A4, bool)>,
      GeomT,
      ll::memory::HookPriority::Normal,
      void(A0, A1, bool, bool, A4, bool)> {
    static auto identifier() { return &GeomT::endRebuild; }

    void detour(
        A0   builder,
        A1   bufferResourceService,
        bool isBuilding,
        bool alreadyHadGeometry,
        A4   renderMetadata,
        bool useSplitStream
    ) {
        bool const  active       = isReplayWorldEnvActive();
        bool const  preEmpty     = active && isBuiltMeshEmptyOrInvalid(builder, isBuilding);
        float const preReadyTime = this->mReadyTime;
        this->origin(builder, bufferResourceService, isBuilding, alreadyHadGeometry, renderMetadata, useSplitStream);
        finishChunkRebuild(*this, active, isBuilding, preEmpty, preReadyTime);
    }
};

// 7-arg: (builder, bufferResourceService, streamPlanRegistry, isBuilding, alreadyHadGeometry, renderMetadata,
// useSplitStream) — 26.60+.
template <typename GeomT, typename A0, typename A1, typename A2, typename A5>
struct RenderChunkGeometryEndRebuildHook<GeomT, void (GeomT::*)(A0, A1, A2, bool, bool, A5, bool)>
: game::MemberHookBase<
      RenderChunkGeometryEndRebuildHook<GeomT, void (GeomT::*)(A0, A1, A2, bool, bool, A5, bool)>,
      GeomT,
      ll::memory::HookPriority::Normal,
      void(A0, A1, A2, bool, bool, A5, bool)> {
    static auto identifier() { return &GeomT::endRebuild; }

    void detour(
        A0   builder,
        A1   bufferResourceService,
        A2   streamPlanRegistry,
        bool isBuilding,
        bool alreadyHadGeometry,
        A5   renderMetadata,
        bool useSplitStream
    ) {
        bool const  active       = isReplayWorldEnvActive();
        bool const  preEmpty     = active && isBuiltMeshEmptyOrInvalid(builder, isBuilding);
        float const preReadyTime = this->mReadyTime;
        this->origin(
            builder,
            bufferResourceService,
            streamPlanRegistry,
            isBuilding,
            alreadyHadGeometry,
            renderMetadata,
            useSplitStream
        );
        finishChunkRebuild(*this, active, isBuilding, preEmpty, preReadyTime);
    }
};

template <typename Tag = void>
struct RenderChunkInstancedPromoteSigHook
: game::StaticHookBase<RenderChunkInstancedPromoteSigHook<Tag>, ll::memory::HookPriority::Normal, bool(void*)> {
    static uintptr_t identifier() {
        return game::sig::resolveSignature(game::sig::keys::RenderChunkPromoteSortedGeometry);
    }

    static bool detour(void* instanced) {
        bool const promoted = RenderChunkInstancedPromoteSigHook::origin(instanced);
        gRenderChunkProgressCounter.fetch_add(1, std::memory_order_relaxed);
        if (isReplayWorldEnvActive()) {
            evictStaleInstancedIfSharedEmptyRaw(instanced);
        }
        return promoted;
    }
};

template <typename InstT = ::RenderChunkInstanced>
struct RenderChunkInstancedPromoteDirectHook
: game::MemberHookBase<RenderChunkInstancedPromoteDirectHook<InstT>, InstT, ll::memory::HookPriority::Normal, void()> {
    static auto identifier() { return &InstT::promoteSortedGeometry; }

    void detour() {
        this->origin();
        gRenderChunkProgressCounter.fetch_add(1, std::memory_order_relaxed);
        if (isReplayWorldEnvActive()) {
            evictStaleInstancedIfSharedEmptyTyped(*this);
        }
    }
};

template <typename GeomT = ::RenderChunkGeometry, typename InstT = ::RenderChunkInstanced>
void appendWindowsRenderChunkEvictionHookSlots(std::vector<game::HookSlot>& slots) {
    using EndRebuildHook = RenderChunkGeometryEndRebuildHook<GeomT, decltype(&GeomT::endRebuild)>;
    slots.push_back(game::makeHookSlot<EndRebuildHook>("RenderChunkGeometry::endRebuild"));
    if constexpr (profiles::kActiveProfile.hasSignature(game::sig::keys::RenderChunkPromoteSortedGeometry)) {
        slots.push_back(
            game::makeHookSlot<RenderChunkInstancedPromoteSigHook<>>("RenderChunkInstanced::promoteSortedGeometry")
        );
    } else {
        slots.push_back(
            game::makeHookSlot<RenderChunkInstancedPromoteDirectHook<InstT>>(
                "RenderChunkInstanced::promoteSortedGeometry"
            )
        );
    }
}

template <typename SharedT>
concept kHasTypedRenderChunkSharedFields = requires(SharedT const& chunk) {
    chunk.mBuildState;
    chunk.mVisibilityBuildState;
    chunk.mCurrentRenderChunkGeometry;
    chunk.mBuildingRenderChunkGeometry;
};

template <typename SharedT>
bool chunkBuilding(SharedT const& chunk) noexcept {
    if constexpr (kHasTypedRenderChunkSharedFields<SharedT>) {
        return chunk.mBuildState->load(std::memory_order_acquire) == SharedT::BuildState::Building;
    } else {
        auto const* bytes = reinterpret_cast<std::byte const*>(&chunk);
        auto const* state = reinterpret_cast<std::atomic<int> const*>(bytes + 0x04);
        return state->load(std::memory_order_acquire) == 0;
    }
}

template <typename SharedT>
bool visibilityBuilding(SharedT const& chunk) noexcept {
    if constexpr (kHasTypedRenderChunkSharedFields<SharedT>) {
        using State      = typename SharedT::VisibilityBuildState;
        auto const state = chunk.mVisibilityBuildState->load(std::memory_order_acquire);
        return state == State::Building || state == State::BuildingButDirty;
    } else {
        auto const* bytes = reinterpret_cast<std::byte const*>(&chunk);
        auto const* state = reinterpret_cast<std::atomic<int> const*>(bytes + 0x20);
        int const   value = state->load(std::memory_order_acquire);
        return value == 1 || value == 2;
    }
}

template <typename SharedT>
auto const& currentGeometry(SharedT const& chunk) noexcept {
    if constexpr (kHasTypedRenderChunkSharedFields<SharedT>) {
        return chunk.mCurrentRenderChunkGeometry;
    } else {
        auto const* bytes = reinterpret_cast<std::byte const*>(&chunk);
        return *reinterpret_cast<std::shared_ptr<::RenderChunkGeometry> const*>(bytes + 0x28);
    }
}

template <typename SharedT>
bool hasBuildingGeometry(SharedT const& chunk) noexcept {
    if constexpr (kHasTypedRenderChunkSharedFields<SharedT>) {
        return chunk.mBuildingRenderChunkGeometry != nullptr;
    } else {
        auto const* bytes = reinterpret_cast<std::byte const*>(&chunk);
        return *reinterpret_cast<std::shared_ptr<::RenderChunkGeometry> const*>(bytes + 0x40) != nullptr;
    }
}

bool isBuilt(::RenderChunkGeometry const& geometry) noexcept {
    return geometry.mFlags->test(static_cast<std::size_t>(::RenderChunkGeometry::Bit::Built));
}

} // namespace

void setExportChunkFadeSkip(bool enabled) noexcept { gExportChunkFadeSkip.store(enabled, std::memory_order_release); }

void snapLoadedRenderChunkFade(::IClientInstance* client, int dimensionId) noexcept {
    auto* renderer = client ? client->getLevelRenderer() : nullptr;
    if (!renderer) return;
    auto coordinator = renderer->getRenderChunkCoordinator(DimensionType{dimensionId});
    if (!coordinator) return;
    for (auto const& [_, weak] : *coordinator->mRenderChunkSharedMap) {
        auto chunk = weak.lock();
        if (!chunk || chunkBuilding(*chunk)) continue;
        auto const& geometry = currentGeometry(*chunk);
        if (geometry && isBuilt(*geometry) && geometry->mReadyTime > 0.0f) {
            geometry->mReadyTime = std::max(0.001f, geometry->mReadyTime - 60.0f);
        }
    }
}

ExportRenderChunkSettleSnapshot sampleExportRenderChunkSettle(::IClientInstance* client, int dimensionId) noexcept {
    auto* renderer = client ? client->getLevelRenderer() : nullptr;
    if (!renderer) return {};
    auto coordinator = renderer->getRenderChunkCoordinator(DimensionType{dimensionId});
    if (!coordinator) return {};

    ExportRenderChunkSettleSnapshot snap{};
    snap.inFlight = coordinator->mVisibilityDirtyRenderChunkMap->size();
    if (auto const& camera = renderer->mLevelRendererPlayer; camera) {
        if (camera->mViewAreaChanged) ++snap.inFlight;
        snap.chunkQueueSize = camera->mChunkQueueSize;
        for (auto const& row : camera->mTerrainChunkQueueSize) {
            for (auto size : row) snap.terrainChunkQueueSize += size;
        }
        snap.cullPending = camera->mForceCulling || camera->mRecullWhenNotBusy || camera->mViewAreaChanged;
    }
    for (auto const& [_, weak] : *coordinator->mRenderChunkSharedMap) {
        auto chunk = weak.lock();
        if (!chunk) continue;
        if (chunkBuilding(*chunk) || hasBuildingGeometry(*chunk) || visibilityBuilding(*chunk)) ++snap.inFlight;
        auto const& geometry = currentGeometry(*chunk);
        if (geometry && isBuilt(*geometry)) ++snap.builtChunks;
    }
    return snap;
}

size_t countInFlightRenderChunks(::IClientInstance* client, int dimensionId) noexcept {
    return sampleExportRenderChunkSettle(client, dimensionId).inFlight;
}

std::uint64_t getRenderChunkProgressCounter() noexcept {
    return gRenderChunkProgressCounter.load(std::memory_order_relaxed);
}

void appendRenderChunkEvictionHookSlots(std::vector<game::HookSlot>& slots) {
    if constexpr (profiles::kActiveProfile.osName != "windows") {
        (void)slots;
        return;
    } else {
        appendWindowsRenderChunkEvictionHookSlots(slots);
    }
}

} // namespace playback::visuals
