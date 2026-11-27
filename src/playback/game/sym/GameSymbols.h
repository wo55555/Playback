#pragma once

#include "playback/game/compat/AbiCompat.h"

#include <cstdint>
#include <string_view>
#include <type_traits>

namespace playback::game::sym {

// Stable symbol keys resolved against the active TargetProfile when an MC/LL symbol is not exported.
namespace keys {

inline constexpr std::string_view HasFinishedLoading                       = "mc.loading.has_finished";
inline constexpr std::string_view ResourceLocationGetFullPath              = "mc.resource.location_full_path";
inline constexpr std::string_view UpdateAttributesPacketConstructor        = "mc.packet.update_attributes_ctor";
inline constexpr std::string_view UpdateAttributesPacketPayloadConstructor = "mc.packet.update_attributes_payload_ctor";
inline constexpr std::string_view MapGetFullDataPacket                     = "mc.map.get_full_data_packet";
inline constexpr std::string_view GetCameraPosition                        = "mc.camera.get_position";
inline constexpr std::string_view UpdateAttribute                          = "mc.actor.update_attribute";
inline constexpr std::string_view AttributeDataConstructor                 = "mc.actor.attribute_data_ctor";
inline constexpr std::string_view AttributeDataDestructor                  = "mc.actor.attribute_data_dtor";
inline constexpr std::string_view MapDataApplyToMap                        = "mc.map.data_apply_to_map";
inline constexpr std::string_view NetworkItemStackDescriptorGetItemStack   = "mc.item.network_descriptor_to_stack";
inline constexpr std::string_view PlayerIsScoping                          = "mc.player.is_scoping";
inline constexpr std::string_view HudShowSurvivalUi                        = "mc.hud.show_survival_ui";
inline constexpr std::string_view PlayPredictiveSynchronizedSound          = "mc.sound.play_predictive_sync";
inline constexpr std::string_view ActorRenderDispatcherRender              = "mc.render.actor_dispatcher_render";
inline constexpr std::string_view HudScreenTick                            = "mc.hud.screen_tick";
inline constexpr std::string_view ContainerScreenIsStillValid              = "mc.screen.container_is_still_valid";
inline constexpr std::string_view RenderItemInHand                         = "mc.hand.render_item_in_hand";
inline constexpr std::string_view ShouldRenderFirstPersonObjects           = "mc.hand.should_render_fp_objects";
inline constexpr std::string_view RenderTransparentFirstPerson3DObjects    = "mc.hand.render_transparent_fp_3d";
inline constexpr std::string_view GetCameraTargetActor                     = "mc.camera.get_target_actor";
inline constexpr std::string_view HudVignetteRender                        = "mc.hud.vignette_render";
inline constexpr std::string_view TryGetPortalData                         = "mc.portal.try_get_data";
inline constexpr std::string_view ActorIsOnFire                            = "mc.actor.is_on_fire";
inline constexpr std::string_view ClientOnTick                             = "mc.client.on_tick";
inline constexpr std::string_view DataDrivenModelSetupAttachableNoChecks   = "mc.model.setup_attachable_no_checks";
inline constexpr std::string_view WeatherTick                              = "mc.weather.tick";
inline constexpr std::string_view WeatherGetRainLevel                      = "mc.weather.get_rain_level";
inline constexpr std::string_view WeatherGetLightningLevel                 = "mc.weather.get_lightning_level";
inline constexpr std::string_view WeatherIsRaining                         = "mc.weather.is_raining";
inline constexpr std::string_view WeatherIsLightning                       = "mc.weather.is_lightning";
inline constexpr std::string_view WeatherShouldSnow                        = "mc.weather.should_snow";
inline constexpr std::string_view WeatherGetTopSnowBlockPos                = "mc.weather.get_top_snow_block_pos";
inline constexpr std::string_view WeatherGetTopRainBlockPos                = "mc.weather.get_top_rain_block_pos";
inline constexpr std::string_view LevelChunkGetTopRainBlockPos             = "mc.level_chunk.get_top_rain_block_pos";
inline constexpr std::string_view BiomeCanHaveSnowfall                     = "mc.biome.can_have_snowfall";
inline constexpr std::string_view BiomeRegistryGetBiomesInDimension        = "mc.biome.registry_get_biomes_in_dim";
inline constexpr std::string_view LevelRendererPlayerTickRain              = "mc.render.level_player_tick_rain";
inline constexpr std::string_view BgfxD3D12Flip                            = "mc.bgfx.d3d12_flip";
inline constexpr std::string_view BgfxD3D11Flip                            = "mc.bgfx.d3d11_flip";
inline constexpr std::string_view BgfxD3D11PreReset                        = "mc.bgfx.d3d11_pre_reset";
inline constexpr std::string_view BgfxD3D11PostReset                       = "mc.bgfx.d3d11_post_reset";
inline constexpr std::string_view BgfxD3D11Shutdown                        = "mc.bgfx.d3d11_shutdown";
inline constexpr std::string_view BgfxD3D11Init                            = "mc.bgfx.d3d11_init";
inline constexpr std::string_view BgfxContextInitFinalize                  = "mc.bgfx.context_init_finalize";
inline constexpr std::string_view BgfxContextShutdownBegin                 = "mc.bgfx.context_shutdown_begin";
inline constexpr std::string_view GameRulesSetGameRule                     = "mc.game_rules.set_game_rule";
inline constexpr std::string_view LevelDataSetDaylightCycle                = "mc.level_data.set_daylight_cycle";

} // namespace keys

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

} // namespace playback::game::sym
