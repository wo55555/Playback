#pragma once

#include "playback/game/compat/AbiCompat.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <type_traits>

namespace playback::game::sym {

// Stable symbol keys resolved against the active TargetProfile when an MC/LL symbol is not exported.
namespace keys {

inline constexpr std::string_view HasFinishedLoading                     = "mc.loading.has_finished";
inline constexpr std::string_view NetworkItemStackDescriptorGetItemStack = "mc.item.network_descriptor_to_stack";
inline constexpr std::string_view ContainerScreenIsStillValid            = "mc.screen.container_is_still_valid";
inline constexpr std::string_view DataDrivenModelSetupAttachableNoChecks = "mc.model.setup_attachable_no_checks";
inline constexpr std::string_view BgfxContextShutdownBegin               = "mc.bgfx.context_shutdown_begin";
inline constexpr std::string_view GameRulesSetGameRule                   = "mc.game_rules.set_game_rule";

} // namespace keys

struct VerifiedGameImage {
    uintptr_t base{0};
    size_t    size{0};
};

// Verifies the active target's binary fingerprint (when specified) and returns the game image base and size, or {} on mismatch.
[[nodiscard]] VerifiedGameImage verifiedGameImage() noexcept;

// Verifies the active target's binary fingerprint (when specified) and returns the game image base, or 0 on mismatch.
[[nodiscard]] uintptr_t verifiedGameImageBase() noexcept;

// Resolves a named symbol from activeTargetProfile(), returning 0 if unbound or if the binary fingerprint mismatches.
[[nodiscard]] uintptr_t resolveAddress(std::string_view key) noexcept;

template <class Fn>
    requires std::is_function_v<std::remove_pointer_t<Fn>>
[[nodiscard]] Fn resolveFunction(std::string_view key) noexcept {
    return reinterpret_cast<Fn>(resolveAddress(key));
}

// Members must be invoked as members: a class return goes through a hidden pointer after `this`.
template <class Fn>
    requires std::is_member_function_pointer_v<Fn>
[[nodiscard]] Fn resolveMember(std::string_view key) noexcept {
    return playback::game::compat::makeMemberFnPtr<Fn>(resolveAddress(key));
}

// Explicit optional-resolution helpers for callsites that provide a sanctioned non-symbol fallback.
[[nodiscard]] inline uintptr_t resolveOptionalAddress(std::string_view key) noexcept {
    return resolveAddress(key);
}

template <class Fn>
    requires std::is_function_v<std::remove_pointer_t<Fn>>
[[nodiscard]] Fn resolveOptionalFunction(std::string_view key) noexcept {
    return resolveFunction<Fn>(key);
}

template <class Fn>
    requires std::is_member_function_pointer_v<Fn>
[[nodiscard]] Fn resolveOptionalMember(std::string_view key) noexcept {
    return resolveMember<Fn>(key);
}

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
inline constexpr std::string_view EntityShadowExtract              = "mc.actor_shadow.extract";
inline constexpr std::string_view EntityShadowPosition             = "mc.actor_shadow.position";
inline constexpr std::string_view SceneClearPass                   = "mc.renderer.scene_clear_pass";

} // namespace keys

// Returns the byte signature pattern bound for `key` in activeTargetProfile(), or empty if unbound.
[[nodiscard]] std::string_view signaturePattern(std::string_view key) noexcept;

} // namespace playback::game::sig

namespace playback::game::sym {

// Symbols and byte signatures whose callsites have a sanctioned fallback or clean degradation
// and need not be bound in every TargetProfile.
using sig::keys::ActorBatchAdd;
using sig::keys::EntityShadowExtract;
using sig::keys::EntityShadowPosition;
using sig::keys::SceneClearPass;

inline constexpr std::array<std::string_view, 5> kOptionalKeys{
    keys::HasFinishedLoading,
    ActorBatchAdd,
    EntityShadowExtract,
    EntityShadowPosition,
    SceneClearPass,
};

} // namespace playback::game::sym
