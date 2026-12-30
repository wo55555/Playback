#include "playback/platform/windows/visuals/RenderChunkEvictionHooks.h"

#include "playback/platform/windows/game/sym/GameSymbols.h"
#include "playback/platform/windows/game/AdaptiveHook.h"
#include "playback/platform/windows/game/Services.h"
#include "playback/platform/windows/game/compat/McSdkCompat.h"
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
#include <cstring>
#include <memory>
#include <new>
#include <type_traits>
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

// Legacy chunk headers omit the fields. Borrow only the stored pointer while
// the renderer holds the owner; never load or modify the control block.
template <class T, std::size_t Offset>
[[nodiscard]] T* borrowChunkTarget(void const* owner) noexcept {
    static_assert(sizeof(std::shared_ptr<T>) == 2 * sizeof(T*));
    static_assert(alignof(std::shared_ptr<T>) == alignof(T*) && Offset % alignof(T*) == 0);
    T* target{};
    if (owner) std::memcpy(&target, static_cast<std::byte const*>(owner) + Offset, sizeof(target));
    return target;
}

using MeshCleanupFn = void (*)(void*);

template <typename InstT>
[[nodiscard]] MeshCleanupFn resolveMeshCleanup() {
    if constexpr (profiles::kActiveProfile.hasSignature(game::sig::keys::RenderChunkResetIndices)) {
        return reinterpret_cast<MeshCleanupFn>(
            game::sig::resolveSignature(game::sig::keys::RenderChunkResetIndices, false)
        );
    } else if constexpr (profiles::kActiveProfile.hasSignature(game::sig::keys::RenderChunkClearMeshData)) {
        return reinterpret_cast<MeshCleanupFn>(
            game::sig::resolveSignature(game::sig::keys::RenderChunkClearMeshData, false)
        );
    } else {
        // A declaration alone does not guarantee that the SDK exports clearMeshData.
        constexpr auto& direct = profiles::detail::kDirectSdkKeys;
        if constexpr (std::ranges::find(direct, game::sig::keys::RenderChunkClearMeshData) != direct.end()
                      && requires(InstT& inst) { inst.clearMeshData(); }) {
            return [](void* inst) { static_cast<InstT*>(inst)->clearMeshData(); };
        }
        return nullptr;
    }
}

[[nodiscard]] MeshCleanupFn meshCleanup() {
    static auto const fn = resolveMeshCleanup<::RenderChunkInstanced>();
    return fn;
}

bool clearInstancedMeshData(::RenderChunkInstanced* instanced) {
    auto const cleanup = meshCleanup();
    if (!instanced || !cleanup) return false;
    if constexpr (profiles::kActiveProfile.hasSignature(game::sig::keys::RenderChunkResetIndices)) {
        // RenderChunkInstanced::clearMeshData is inlined in 26.10; mirror its body using _resetIndices.
        auto* const bytes     = reinterpret_cast<std::uint8_t*>(instanced);
        auto const  resetGeom = [](::RenderChunkGeometry* geometry) {
            if (geometry) geometry->reset();
        };
        auto* shared = borrowChunkTarget<::RenderChunkShared, 0x10>(instanced);
        resetGeom(borrowChunkTarget<::RenderChunkGeometry, 0x28>(shared));
        resetGeom(borrowChunkTarget<::RenderChunkGeometry, 0x20>(instanced));
        bytes[8] &= static_cast<std::uint8_t>(~0x10u);
        resetGeom(borrowChunkTarget<::RenderChunkGeometry, 0x58>(instanced));
        resetGeom(borrowChunkTarget<::RenderChunkGeometry, 0x68>(instanced));
        cleanup(bytes + 0x30);
        cleanup(bytes + 0x78);
    } else {
        cleanup(instanced);
    }
    return true;
}

template <typename InstT, typename CameraT>
[[nodiscard]] std::shared_ptr<InstT>
getRenderChunkInstancedAtSharedBySig(CameraT const& camera, ::SubChunkPos const& scPos) {
    using Owner = std::shared_ptr<InstT>;
    if constexpr (requires { &CameraT::getRenderChunkInstancedAtShared; }) {
        using Getter = Owner (CameraT::*)(::SubChunkPos const&) const;
        static_assert(std::is_same_v<decltype(&CameraT::getRenderChunkInstancedAtShared), Getter>);
    }
    static_assert(sizeof(Owner) == 16 && alignof(Owner) == 8 && std::is_nothrow_move_constructible_v<Owner>);
    using GetRenderChunkInstancedAtSharedFn = void* (*)(CameraT const*, void*, ::SubChunkPos const&);
    static GetRenderChunkInstancedAtSharedFn const fn = reinterpret_cast<GetRenderChunkInstancedAtSharedFn>(
        game::sig::resolveSignature(game::sig::keys::RenderChunkGetInstancedAtShared)
    );
    if (fn == nullptr) return {};
    // The member sret slot follows this. Keep the returned strong reference
    // alive through eviction and release it through the original control block.
    alignas(Owner) std::byte storage[sizeof(Owner)];
    fn(&camera, storage, scPos);
    auto* constructed = std::launder(reinterpret_cast<Owner*>(storage));
    Owner instanced   = std::move(*constructed);
    std::destroy_at(constructed);
    return instanced;
}

[[maybe_unused]] bool evictStaleInstancedIfSharedEmptyRaw(void* instanced) {
    if (instanced == nullptr) return false;
    auto const* shared   = borrowChunkTarget<::RenderChunkShared, 0x10>(instanced);
    auto const* instGeom = borrowChunkTarget<::RenderChunkGeometry, 0x20>(instanced);
    if (instGeom == nullptr) return false;
    auto const* sharedGeom = borrowChunkTarget<::RenderChunkGeometry, 0x28>(shared);
    if (sharedGeom == nullptr || !hasRenderableMesh(*sharedGeom)) {
        if (instGeom != sharedGeom || !isGeometryEmpty(*instGeom)) {
            return clearInstancedMeshData(static_cast<::RenderChunkInstanced*>(instanced));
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
            return clearInstancedMeshData(&instanced);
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
                auto const* instGeom = borrowChunkTarget<::RenderChunkGeometry, 0x20>(inst);
                auto const* nextGeom = borrowChunkTarget<::RenderChunkGeometry, 0x68>(inst);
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
        auto lease = renderChunkEvictionGroup().tryEnter();
        if (!lease) return this->origin(builder, bufferResourceService, isBuilding, renderMetadata, useSplitStream);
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
        auto lease = renderChunkEvictionGroup().tryEnter();
        if (!lease) {
            return this->origin(
                builder, bufferResourceService, isBuilding, alreadyHadGeometry, renderMetadata, useSplitStream
            );
        }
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
        auto lease = renderChunkEvictionGroup().tryEnter();
        if (!lease) {
            return this->origin(
                builder,
                bufferResourceService,
                streamPlanRegistry,
                isBuilding,
                alreadyHadGeometry,
                renderMetadata,
                useSplitStream
            );
        }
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
        auto lease = renderChunkEvictionGroup().tryEnter();
        if (!lease) return RenderChunkInstancedPromoteSigHook::origin(instanced);
        bool const promoted = RenderChunkInstancedPromoteSigHook::origin(instanced);
        if (promoted) gRenderChunkProgressCounter.fetch_add(1, std::memory_order_relaxed);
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
        auto lease = renderChunkEvictionGroup().tryEnter();
        if (!lease) return this->origin();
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
    auto endRebuild = game::makeHookSlot<EndRebuildHook>("RenderChunkGeometry::endRebuild");
    endRebuild.hook = [] {
        if (!meshCleanup()) {
            auto const* method = "clearMeshData";
            if constexpr (profiles::kActiveProfile.hasSignature(game::sig::keys::RenderChunkResetIndices)) {
                method = "_resetIndices";
            }
            log::error(
                game::activeContext(),
                "Cannot install render chunk eviction for {}: required RenderChunkInstanced::{} is unavailable",
                profiles::kActiveProfile.targetId,
                method
            );
            return false;
        }
        return EndRebuildHook::hook() == 0;
    };
    slots.push_back(endRebuild);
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
::RenderChunkGeometry* currentGeometry(SharedT const& chunk) noexcept {
    if constexpr (kHasTypedRenderChunkSharedFields<SharedT>) {
        return chunk.mCurrentRenderChunkGeometry.get();
    } else {
        return borrowChunkTarget<::RenderChunkGeometry, 0x28>(&chunk);
    }
}

template <typename SharedT>
bool hasBuildingGeometry(SharedT const& chunk) noexcept {
    if constexpr (kHasTypedRenderChunkSharedFields<SharedT>) {
        return chunk.mBuildingRenderChunkGeometry != nullptr;
    } else {
        return borrowChunkTarget<::RenderChunkGeometry, 0x40>(&chunk) != nullptr;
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
        auto* geometry = currentGeometry(*chunk);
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
        auto const* geometry = currentGeometry(*chunk);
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
