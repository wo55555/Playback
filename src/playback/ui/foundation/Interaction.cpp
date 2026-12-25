#include "playback/ui/foundation/Interaction.h"

#include "playback/ui/foundation/Context.h"

#include <imgui_internal.h>

#include <algorithm>
#include <cmath>
#include <unordered_map>

namespace playback::ui {

namespace {

constexpr bool rectsDiffer(core::ui::RectF a, core::ui::RectF b) noexcept {
    return a.x != b.x || a.y != b.y || a.w != b.w || a.h != b.h;
}

} // namespace

InteractionResult interact(char const* id, core::ui::RectF visualRect, InteractionOptions const& opts) {
    InteractionResult result{};
    ImGuiWindow*      win = ImGui::GetCurrentWindow();
    if (win == nullptr || win->SkipItems) {
        return result;
    }

    ImGuiID const imguiId = win->GetID(id);
    result.imguiId        = imguiId;
    result.visualRect     = visualRect;

    ImRect const visualBB(ImVec2{visualRect.x, visualRect.y}, ImVec2{visualRect.right(), visualRect.bottom()});
    if (opts.advanceCursor) {
        ImGui::ItemSize(visualBB);
    }

    UiContext const& current         = ctx();
    float const      effectiveMinHit = (opts.minHitSizePx > 0.0f)
                                         ? opts.minHitSizePx
                                         : (current.uiMetrics.isTouch() ? current.uiMetrics.minHitSizePx : 0.0f);

    core::ui::RectF const hitRect = (effectiveMinHit > 0.0f)
                                      ? core::ui::expandTouchHitbox(visualRect, effectiveMinHit, opts.hitClipBounds)
                                      : visualRect;
    result.hitRect                = hitRect;

    ImRect const hitBB(ImVec2{hitRect.x, hitRect.y}, ImVec2{hitRect.right(), hitRect.bottom()});
    bool const   visible = ImGui::ItemAdd(hitBB, imguiId);

    if (visible && opts.enabled) {
        if (opts.allowRepeat) {
            ImGui::PushItemFlag(ImGuiItemFlags_ButtonRepeat, true);
        }
        bool       hovered = false;
        bool       held    = false;
        bool const pressed = ImGui::ButtonBehavior(hitBB, imguiId, &hovered, &held, ImGuiButtonFlags_None);
        if (opts.allowRepeat) {
            ImGui::PopItemFlag();
        }
        bool const focused = ImGui::IsItemFocused();

        result.clicked        = pressed;
        bool const mouseInHit = ImGui::IsMousePosValid() && ImGui::IsMouseHoveringRect(hitBB.Min, hitBB.Max, true);
        result.hovered        = mouseInHit && (hovered || ImGui::IsItemHovered());
        result.held           = held;
        result.focused        = focused;
        result.doubleClicked  = result.hovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
        result.rightClicked   = result.hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right);

        if (held) {
            result.state = core::ui::InteractionState::Pressed;
        } else if (result.hovered) {
            result.state = core::ui::InteractionState::Hover;
        } else if (focused) {
            result.state = core::ui::InteractionState::Focus;
        } else {
            result.state = core::ui::InteractionState::None;
        }
    }

    if (current.showHitboxes) {
        if (ImDrawList* fg = ImGui::GetForegroundDrawList()) {
            ImVec2 const hitMin{hitRect.x, hitRect.y};
            ImVec2 const hitMax{hitRect.right(), hitRect.bottom()};
            fg->AddRectFilled(hitMin, hitMax, IM_COL32(56, 189, 248, 28));
            fg->AddRect(hitMin, hitMax, IM_COL32(56, 189, 248, 180), 0.0f, 0, 1.0f);
            if (rectsDiffer(hitRect, visualRect)) {
                fg->AddRect(
                    ImVec2{visualRect.x, visualRect.y},
                    ImVec2{visualRect.right(), visualRect.bottom()},
                    IM_COL32(232, 121, 249, 140),
                    0.0f,
                    0,
                    1.0f
                );
            }
        }
    }

    return result;
}

float animateFloat(ImGuiID id, float target, float durationSec) noexcept {
    thread_local std::unordered_map<ImGuiID, float> sAnimState;

    auto it = sAnimState.find(id);
    if (it == sAnimState.end()) {
        sAnimState.emplace(id, target);
        return target;
    }

    float& cur = it->second;
    if (durationSec <= 0.0f || std::abs(target - cur) < 1e-4f) {
        cur = target;
        return cur;
    }

    float const dt     = std::clamp(ImGui::GetIO().DeltaTime, 0.0f, 0.1f);
    float const alpha  = 1.0f - std::exp(-dt * (4.0f / durationSec));
    cur               += (target - cur) * alpha;
    if (std::abs(target - cur) < 1e-4f) {
        cur = target;
    }
    return cur;
}

} // namespace playback::ui
