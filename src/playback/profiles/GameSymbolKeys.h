#pragma once

#include <array>
#include <string_view>

namespace playback::game::sym {

// Stable symbol keys resolved against the active TargetProfile when an MC/LL symbol is not exported.
namespace keys {

inline constexpr std::string_view HasFinishedLoading                     = "mc.loading.has_finished";
inline constexpr std::string_view ContainerScreenIsStillValid            = "mc.screen.container_is_still_valid";
inline constexpr std::string_view DataDrivenModelSetupAttachableNoChecks = "mc.model.setup_attachable_no_checks";
inline constexpr std::string_view BgfxContextShutdownBegin               = "mc.bgfx.context_shutdown_begin";
inline constexpr std::string_view GameRulesSetGameRule                   = "mc.game_rules.set_game_rule";

} // namespace keys

} // namespace playback::game::sym

namespace playback::game::sig {

// Stable byte-signature keys resolved against the active TargetProfile.
namespace keys {

inline constexpr std::string_view RenderChunkResetIndices          = "mc.render_chunk.reset_indices";
inline constexpr std::string_view RenderChunkClearMeshData         = "mc.render_chunk.clear_mesh_data";
inline constexpr std::string_view RenderChunkPromoteSortedGeometry = "mc.render_chunk.promote_sorted_geometry";
inline constexpr std::string_view RenderChunkGetInstancedAtShared  = "mc.render_chunk.get_instanced_at_shared";
inline constexpr std::string_view SubChunkReset                    = "mc.sub_chunk.reset";
inline constexpr std::string_view ActorBatchAdd                    = "mc.actor_render.batch_add";
inline constexpr std::string_view ActorRenderEffects               = "mc.actor_render.effects";
inline constexpr std::string_view LevelRendererCameraRenderClouds  = "mc.renderer.render_clouds";
inline constexpr std::string_view SceneClearPass                   = "mc.renderer.scene_clear_pass";

} // namespace keys

} // namespace playback::game::sig

namespace playback::game::sym {

// Symbols and byte signatures whose callsites have a sanctioned fallback or clean degradation
// and need not be bound in every TargetProfile.
using sig::keys::ActorBatchAdd;
using sig::keys::ActorRenderEffects;
using sig::keys::LevelRendererCameraRenderClouds;
using sig::keys::SceneClearPass;

inline constexpr std::array<std::string_view, 5> kOptionalKeys{
    keys::HasFinishedLoading,
    ActorBatchAdd,
    ActorRenderEffects,
    LevelRendererCameraRenderClouds,
    SceneClearPass,
};

} // namespace playback::game::sym
