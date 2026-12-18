#include "WindowsReplayUI.h"

#include "playback/platform/windows/editor/ReplayUI.h"
#include "playback/platform/windows/render/D3D12Hooks.h"
#include "playback/platform/windows/render/WindowsReplayMouseHook.h"
#include "playback/platform/windows/replay/WindowsReplayHookBridge.h"
#include "playback/ports/IWorldPicker.h"

namespace playback::platform::windows::editor {
namespace graphics = playback::editor::graphics;

namespace {

class WindowsWorldPicker final : public ports::IWorldPicker {
public:
    [[nodiscard]] std::optional<std::array<int, 3>> pickBlock(
        std::array<float, 3> const& origin,
        std::array<float, 3> const& direction,
        float                       maxDistance
    ) const override {
        auto* bridge = playback::replay::tryActiveReplayHookBridge();
        if (!bridge) {
            return std::nullopt;
        }
        return bridge
            ->pickBlock({origin[0], origin[1], origin[2]}, {direction[0], direction[1], direction[2]}, maxDistance);
    }

    [[nodiscard]] std::uint64_t requestBlockPick(
        std::array<float, 3> const& origin,
        std::array<float, 3> const& direction,
        float                       maxDistance
    ) override {
        auto* bridge = playback::replay::tryActiveReplayHookBridge();
        if (!bridge) {
            return 0;
        }
        return bridge->requestBlockPick(
            {origin[0], origin[1], origin[2]},
            {direction[0], direction[1], direction[2]},
            maxDistance
        );
    }

    [[nodiscard]] ports::BlockPickResult pollBlockPick(std::uint64_t token) const override {
        if (token == 0) return {};
        auto* bridge = playback::replay::tryActiveReplayHookBridge();
        if (!bridge) return {};
        return bridge->pollBlockPickPort(token);
    }
};

WindowsWorldPicker gWindowsWorldPicker;

} // namespace

void installWindowsReplayUIBindings() {
    playback::editor::setPlatformOverlayBindings(
        &gWindowsWorldPicker,
        {
            .hookRendererInit      = graphics::hookRendererInit,
            .hookOverlay           = graphics::hookD3D12,
            .hookInput             = graphics::hookReplayMouse,
            .onTickObserverPreview = [] {
                if (auto* bridge = playback::replay::tryActiveReplayHookBridge()) {
                    bridge->updateObserverPreview();
                }
            },
        }
    );
}

void resetWindowsReplayUIBindings() { playback::editor::setPlatformOverlayBindings(nullptr, {}); }

} // namespace playback::platform::windows::editor
