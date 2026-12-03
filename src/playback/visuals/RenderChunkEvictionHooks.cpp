#include "RenderChunkEvictionHooks.h"

#include "ReplayWorldEnvState.h"
#include "playback/game/AdaptiveHook.h"
#include "playback/game/Services.h"
#include "playback/game/sym/GameSymbols.h"
#include "playback/game/sym/SignatureResolve.h"
#include "playback/ports/PlatformHost.h"
#include "playback/profiles/ActiveProfile.h"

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
#include <cstdint>
#include <memory>
#include <new>
#include <utility>
#include <variant>

namespace playback::visuals {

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
                ports::logWarn("Replay world env: RenderChunkInstanced::_resetIndices not found");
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
        bool const active   = isReplayWorldEnvActive();
        bool const preEmpty = active && isBuiltMeshEmptyOrInvalid(builder, isBuilding);
        this->origin(builder, bufferResourceService, isBuilding, renderMetadata, useSplitStream);
        if (active && isBuilding && (preEmpty || isGeometryEmpty(*this))) {
            this->reset();
            evictEmptySubChunkInstances(*this->mPosition);
        }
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
        bool const active   = isReplayWorldEnvActive();
        bool const preEmpty = active && isBuiltMeshEmptyOrInvalid(builder, isBuilding);
        this->origin(builder, bufferResourceService, isBuilding, alreadyHadGeometry, renderMetadata, useSplitStream);
        if (active && isBuilding && (preEmpty || isGeometryEmpty(*this))) {
            this->reset();
            evictEmptySubChunkInstances(*this->mPosition);
        }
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
        bool const active   = isReplayWorldEnvActive();
        bool const preEmpty = active && isBuiltMeshEmptyOrInvalid(builder, isBuilding);
        this->origin(
            builder,
            bufferResourceService,
            streamPlanRegistry,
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
};

template <typename Tag = void>
struct RenderChunkInstancedPromoteSigHook
: game::StaticHookBase<RenderChunkInstancedPromoteSigHook<Tag>, ll::memory::HookPriority::Normal, bool(void*)> {
    static uintptr_t identifier() {
        return game::sig::resolveSignature(game::sig::keys::RenderChunkPromoteSortedGeometry);
    }

    static bool detour(void* instanced) {
        bool const promoted = RenderChunkInstancedPromoteSigHook::origin(instanced);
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

} // namespace

void appendRenderChunkEvictionHookSlots(std::vector<game::HookSlot>& slots) {
    if constexpr (profiles::kActiveProfile.osName != "windows") {
        (void)slots;
        return;
    } else {
        appendWindowsRenderChunkEvictionHookSlots(slots);
    }
}

} // namespace playback::visuals
