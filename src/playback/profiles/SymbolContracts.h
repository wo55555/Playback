#pragma once

#include "playback/profiles/GameSymbolKeys.h"
#include "playback/profiles/TargetProfile.h"

#include <array>
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

namespace playback::profiles {

enum class TargetAbi : uint8_t { WinX64, AndroidArm64 };
enum class ContractScope : uint8_t { Shared, WindowsOnly, AndroidOnly };

struct LogicalContract {
    std::string_view logical;
    ContractScope    scope;
    bool             required;
    std::string_view winKey;
    std::string_view androidKey;
    std::string_view description;
};

namespace detail {

constexpr LogicalContract windowsContract(std::string_view key, std::string_view description) noexcept {
    bool required = true;
    for (auto optional : game::sym::kOptionalKeys) {
        if (key == optional) required = false;
    }
    return {key.substr(3), ContractScope::WindowsOnly, required, key, {}, description};
}

constexpr LogicalContract androidContract(
    std::string_view logical, std::string_view key, std::string_view description
) noexcept {
    return {logical, ContractScope::AndroidOnly, true, {}, key, description};
}

} // namespace detail

inline constexpr std::array<LogicalContract, 38> kLogicalContracts = {{
    // The client update hook binds directly on Windows and through a virtual slot on Android.
    {"client.update", ContractScope::Shared, false, "ClientInstance::$update", "android.slot.ci_update", "Update client"},
    detail::windowsContract(game::sym::keys::HasFinishedLoading, "Check loading completion"),
    detail::windowsContract(game::sym::keys::ContainerScreenIsStillValid, "Check container screen validity"),
    detail::windowsContract(game::sym::keys::DataDrivenModelSetupAttachableNoChecks, "Set up attachable model"),
    detail::windowsContract(game::sym::keys::BgfxContextShutdownBegin, "Begin render context shutdown"),
    detail::windowsContract(game::sym::keys::GameRulesSetGameRule, "Set game rule"),
    detail::windowsContract(game::sig::keys::RenderChunkResetIndices, "Reset chunk indices"),
    detail::windowsContract(game::sig::keys::RenderChunkClearMeshData, "Clear chunk mesh data"),
    detail::windowsContract(game::sig::keys::RenderChunkPromoteSortedGeometry, "Promote sorted chunk geometry"),
    detail::windowsContract(game::sig::keys::RenderChunkGetInstancedAtShared, "Get shared chunk instance"),
    detail::windowsContract(game::sig::keys::SubChunkReset, "Reset subchunk"),
    detail::windowsContract(game::sig::keys::ActorBatchAdd, "Add actor to render batch"),
    detail::windowsContract(game::sig::keys::ActorRenderEffects, "Render actor effects"),
    detail::windowsContract(game::sig::keys::LevelRendererCameraRenderClouds, "Render clouds"),
    detail::windowsContract(game::sig::keys::SceneClearPass, "Clear scene"),
    detail::androidContract("client.game", "android.ci.m_minecraft_game", "Client game instance"),
    detail::androidContract("client.engine", "android.ci.m_minecraft", "Client engine instance"),
    detail::androidContract("client.level_renderer", "android.ci.m_level_renderer", "Client level renderer"),
    detail::androidContract("client.camera", "android.ci.m_camera_entity", "Camera entity"),
    detail::androidContract("client.camera_target", "android.ci.m_camera_target_entity", "Camera target entity"),
    detail::androidContract("client.options", "android.ci.m_options", "Client options"),
    detail::androidContract("clock.sim_timer", "android.mc.m_sim_timer", "Simulation timer"),
    detail::androidContract("clock.timer_inlined", "android.mc.timer_inlined", "Timer storage layout"),
    detail::androidContract("actor.state_vector", "android.actor.m_state_vector", "Actor state vector"),
    detail::androidContract("actor.rotation", "android.actor.m_rotation", "Actor rotation"),
    detail::androidContract("renderer.player", "android.lr.m_level_renderer_player", "Player renderer"),
    detail::androidContract("camera.position", "android.lrc.m_camera_pos", "Camera position"),
    detail::androidContract("camera.forward", "android.lrc.m_camera_forward", "Camera forward vector"),
    detail::androidContract("client.get_local_player", "android.slot.ci_get_local_player", "Get local player"),
    detail::androidContract("client.get_level", "android.slot.ci_get_level", "Get level"),
    detail::androidContract("client.get_options", "android.slot.ci_get_options", "Get options"),
    detail::androidContract("client.get_level_renderer", "android.slot.ci_get_level_renderer", "Get level renderer"),
    detail::androidContract("level.tick", "android.slot.level_tick", "Advance level simulation"),
    detail::androidContract("options.set_perspective", "android.slot.options_set_perspective", "Set perspective"),
    detail::androidContract("options.get_perspective", "android.slot.options_get_perspective", "Get perspective"),
    detail::androidContract("network.move_player", "android.slot.nec_move_player", "Handle player movement"),
    detail::androidContract("network.level_chunk", "android.slot.nec_level_chunk", "Handle level chunk"),
    detail::androidContract("screen.top", "android.slot.scenestack_top_screen", "Get top screen"),
}};

[[nodiscard]] constexpr bool contractAppliesTo(LogicalContract const& c, TargetAbi abi) noexcept {
    return c.scope == ContractScope::Shared || (abi == TargetAbi::WinX64 && c.scope == ContractScope::WindowsOnly)
        || (abi == TargetAbi::AndroidArm64 && c.scope == ContractScope::AndroidOnly);
}

static_assert([] {
    for (std::size_t i = 0; i < kLogicalContracts.size(); ++i) {
        auto const& c = kLogicalContracts[i];
        if (c.logical.empty() || c.description.empty()) return false;
        if (contractAppliesTo(c, TargetAbi::WinX64) != !c.winKey.empty()) return false;
        if (contractAppliesTo(c, TargetAbi::AndroidArm64) != !c.androidKey.empty()) return false;
        for (std::size_t j = 0; j < i; ++j) {
            if (kLogicalContracts[j].logical == c.logical) return false;
        }
    }
    return true;
}(), "Invalid or duplicate logical contract");

[[nodiscard]] constexpr std::optional<LogicalContract> findContract(std::string_view logical) noexcept {
    for (auto const& c : kLogicalContracts) {
        if (c.logical == logical) return c;
    }
    return std::nullopt;
}

[[nodiscard]] constexpr std::optional<std::string_view> resolve(std::string_view logical, TargetAbi abi) noexcept {
    auto const c = findContract(logical);
    if (!c || !contractAppliesTo(*c, abi)) return std::nullopt;
    return abi == TargetAbi::WinX64 ? c->winKey : c->androidKey;
}

[[nodiscard]] constexpr std::optional<std::string_view>
findLogicalForKey(std::string_view platformKey, TargetAbi abi) noexcept {
    for (auto const& c : kLogicalContracts) {
        if (contractAppliesTo(c, abi) && platformKey == (abi == TargetAbi::WinX64 ? c.winKey : c.androidKey)) {
            return c.logical;
        }
    }
    return std::nullopt;
}

[[nodiscard]] inline std::vector<std::string_view> missingRequiredContracts(TargetProfile const& profile, TargetAbi abi) {
    std::vector<std::string_view> missing;
    for (auto const& c : kLogicalContracts) {
        if (!c.required || !contractAppliesTo(c, abi)) continue;
        auto const key = abi == TargetAbi::WinX64 ? c.winKey : c.androidKey;
        if (!profile.hasSymbol(key) && !profile.hasSignature(key)) missing.push_back(c.logical);
    }
    return missing;
}

} // namespace playback::profiles
