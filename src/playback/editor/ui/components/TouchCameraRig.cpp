#include "playback/editor/ui/components/TouchCameraRig.h"

#include "playback/core/i18n/I18n.h"
#include "playback/core/ui/TouchJoystickModel.h"
#include "playback/editor/ui/EditorTheme.h"
#include "playback/editor/ui/components/Widgets.h"
#include "playback/ui/foundation/Interaction.h"

#include "imgui.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>
#include <string>

namespace playback::editor::ui {

using namespace playback::i18n::literals;

namespace {

constexpr float kBaseFlySpeed = 10.0f; // blocks per second at 1.0x

constexpr ImU32 kGlassRigBg = IM_COL32(15, 18, 25, 188); // translucent virtual camera rig

constexpr std::array<char const*, 3> kFlySpeedTags{"0.5x", "1.0x", "2.0x"};

struct RigButtonResult {
    bool clicked{false};
    bool held{false};
};

[[nodiscard]] constexpr float flySpeedMultiplier(int tier) noexcept {
    switch (tier) {
    case 0:
        return 0.5f;
    case 2:
        return 2.0f;
    case 1:
    default:
        return 1.0f;
    }
}

void drawArrowGlyph(ImDrawList* drawList, ImVec2 center, float size, bool pointUp, ImU32 color, float dp) {
    float const dir    = pointUp ? -1.0f : 1.0f;
    float const stemH  = size * 0.28f;
    float const headW  = size * 0.22f;
    float const stroke = std::max(1.6f, 1.8f * dp);
    drawList->AddLine({center.x, center.y - stemH}, {center.x, center.y + stemH}, color, stroke);
    std::array<ImVec2, 3> const head{
        {
         {center.x - headW, center.y + dir * (stemH - headW)},
         {center.x, center.y + dir * stemH},
         {center.x + headW, center.y + dir * (stemH - headW)},
         }
    };
    drawList->AddPolyline(head.data(), static_cast<int>(head.size()), color, ImDrawFlags_None, stroke);
}

} // namespace

void TouchCameraRig::reset() noexcept { mLastDrawnBounds = {}; }

void TouchCameraRig::draw(
    PanelContext const&                   ctx,
    core::ui::EditorLayoutSolution const& solution,
    core::ui::RectF const&                safeViewportRect,
    bool                                  exportActive
) {
    if (safeViewportRect.empty()) {
        reset();
        return;
    }

    mLastDrawnBounds                  = {};
    mLastDrawnBounds.valid            = true;
    mLastDrawnBounds.layoutClass      = solution.layoutClass;
    mLastDrawnBounds.safeViewportRect = safeViewportRect;
    mLastDrawnBounds.topChromeRect    = solution.topChromeRect;
    mLastDrawnBounds.timelineRect     = solution.timelineRect;
    mLastDrawnBounds.contextStripRect = solution.contextStripRect;
    mLastDrawnBounds.inspectorRect    = solution.inspectorRect;
    mLastDrawnBounds.jogWheelRect     = solution.jogWheelRect;

    if (!solution.showVirtualCameraRig || exportActive || ctx.state.followingRecordedPlayer
        || !ctx.commands.isTouchVirtualJoystickEnabled()) {
        return;
    }

    float const dp = std::max(ctx.displayMetrics.effectiveDpi(), metrics::scale());

    float left   = safeViewportRect.x;
    float top    = safeViewportRect.y;
    float right  = safeViewportRect.right();
    float bottom = safeViewportRect.bottom();

    if (!solution.safeRect.empty()) {
        left   = std::max(left, solution.safeRect.x);
        top    = std::max(top, solution.safeRect.y);
        right  = std::min(right, solution.safeRect.right());
        bottom = std::min(bottom, solution.safeRect.bottom());
    }

    if (solution.layoutClass == core::ui::LayoutClass::Compact) {
        if (!solution.topChromeRect.empty()) {
            top = std::max(top, solution.topChromeRect.bottom() + std::round(6.0f * dp));
        }
        if (!solution.contextStripRect.empty()) {
            bottom = std::min(bottom, solution.contextStripRect.y - std::round(16.0f * dp));
        } else if (!solution.timelineRect.empty()) {
            bottom = std::min(bottom, solution.timelineRect.y - std::round(16.0f * dp));
        }
        if (!solution.inspectorRect.empty() && solution.inspectorRect.x > solution.safeRect.x) {
            right = std::min(right, solution.inspectorRect.x);
        }
    } else {
        // Non-compact shells draw ViewportPanel's toolbar at the top of viewportRect.
        float const toolbarClearance  = metrics::control() + std::round(8.0f * metrics::scale());
        top                          += toolbarClearance;
        if (solution.inspectorPresentation == core::ui::SurfacePresentation::OverlayDrawer
            && !solution.inspectorRect.empty()) {
            right = std::min(right, solution.inspectorRect.x);
        }
    }

    float const marginX     = std::round(14.0f * dp);
    float const marginY     = std::round(12.0f * dp);
    float const topLimit    = top + std::round(6.0f * dp);
    float const bottomLimit = bottom - marginY;
    float const rightBottomLimit =
        (solution.layoutClass == core::ui::LayoutClass::Compact && !solution.jogWheelRect.empty())
            ? std::min(bottomLimit, solution.jogWheelRect.y - std::round(36.0f * dp))
            : bottomLimit;

    if (right - left < marginX * 2.0f + 60.0f * dp || bottomLimit - topLimit < 56.0f * dp) {
        return;
    }

    ImGuiIO const& io        = ImGui::GetIO();
    bool const     popupOpen = ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId);
    // Do NOT set NoBringToFrontOnFocus on floating overlay rigs: ImGui push_front's such windows behind the viewport.
    ImGuiWindowFlags const overlayFlags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize
                                        | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar
                                        | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoSavedSettings
                                        | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoFocusOnAppearing;
    ImGuiWindowFlags const inputBlock = popupOpen ? ImGuiWindowFlags_NoInputs : ImGuiWindowFlags_None;

    float const speed = kBaseFlySpeed * flySpeedMultiplier(mFlySpeedTier);
    float const dt    = std::clamp(io.DeltaTime, 0.0f, 0.1f);

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);

    // 1. Lower-Left Virtual Thumbstick
    float stickX   = left + marginX;
    float diameter = 0.0f;
    {
        float const availH   = std::max(48.0f * dp, bottomLimit - topLimit);
        float const maxHalfW = std::max(26.0f * dp, (right - left - marginX * 2.0f) * 0.24f);
        float const maxStick = std::min(availH * 0.44f, maxHalfW);
        float const stickR   = std::clamp(50.0f * dp, std::min(34.0f * dp, maxStick), maxStick);
        diameter             = stickR * 2.0f;
        float const idealY   = topLimit + (bottomLimit - topLimit - diameter) * 0.64f;
        float const stickY   = std::clamp(idealY, topLimit, std::max(topLimit, bottomLimit - diameter));

        mLastDrawnBounds.stickRect = {stickX, stickY, diameter, diameter};
        ImGui::SetNextWindowPos({stickX, stickY});
        ImGui::SetNextWindowSize({diameter, diameter});
        ImGui::Begin("##TouchCamVirtualJoystick", nullptr, overlayFlags | inputBlock);

        ImVec2 const winOrigin = ImGui::GetWindowPos();
        ImVec2 const center{winOrigin.x + stickR, winOrigin.y + stickR};
        ImGui::SetCursorPos({0.0f, 0.0f});
        ImGui::InvisibleButton("##touch-cam-stick", {diameter, diameter});
        bool const active  = !popupOpen && ImGui::IsItemActive() && ImGui::IsMouseDown(ImGuiMouseButton_Left);
        bool const hovered = ImGui::IsItemHovered();

        core::ui::JoystickOutput joyOut{};
        ImVec2                   knobPos   = center;
        float const              maxThumbR = stickR * 0.62f;
        if (active) {
            float const dx = io.MousePos.x - center.x;
            float const dy = io.MousePos.y - center.y;
            joyOut         = core::ui::evaluateVirtualJoystick(dx, dy, maxThumbR);
            knobPos        = ImVec2{center.x + joyOut.thumbOffsetX, center.y + joyOut.thumbOffsetY};
            if (joyOut.magnitude > 0.0f && dt > 0.0f) {
                ctx.commands.adjustFreeCamera(joyOut.forward * speed * dt, joyOut.right * speed * dt, 0.0f, 0.0f, 0.0f);
            }
        }

        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddCircleFilled(center, stickR, kGlassRigBg, 40);
        dl->PathClear();
        dl->PathArcTo(
            center,
            std::max(1.0f, stickR - 1.0f),
            -std::numbers::pi_v<float> * 0.78f,
            -std::numbers::pi_v<float> * 0.22f,
            18
        );
        dl->PathStroke(theme::kGlassTopSheen, ImDrawFlags_None, 1.0f);
        dl->AddCircle(
            center,
            stickR,
            active    ? theme::withAlpha(theme::kAccent, 0xe0)
            : hovered ? theme::kGlassBorderHi
                      : theme::kGlassBorder,
            40,
            active ? 1.5f : 1.0f
        );
        dl->AddCircle(center, stickR * 0.56f, IM_COL32(0xff, 0xff, 0xff, 0x20), 32, 1.0f);

        // 4 subtle cardinal ticks.
        float const tickInner = stickR * 0.78f;
        float const tickOuter = stickR * 0.90f;
        for (int i = 0; i < 4; ++i) {
            float const a = static_cast<float>(i) * (std::numbers::pi_v<float> * 0.5f);
            dl->AddLine(
                {center.x + std::cos(a) * tickInner, center.y + std::sin(a) * tickInner},
                {center.x + std::cos(a) * tickOuter, center.y + std::sin(a) * tickOuter},
                IM_COL32(0xff, 0xff, 0xff, 0x48),
                1.4f
            );
        }

        if (!active) {
            std::string const stickLabel = "playback.refactorEditor.compactShell.moveStick"_tr();
            ImVec2 const      labelSize  = ImGui::CalcTextSize(stickLabel.c_str());
            if (labelSize.x <= diameter * 0.92f) {
                dl->AddText(
                    {center.x - labelSize.x * 0.5f, winOrigin.y + diameter - labelSize.y - 6.0f * dp},
                    IM_COL32(0xe6, 0xec, 0xf5, 0xc8),
                    stickLabel.c_str()
                );
            }
        }

        // Glowing blue inner thumb knob.
        float const knobR = stickR * 0.34f;
        dl->AddCircleFilled(
            knobPos,
            knobR + (active ? 6.0f : 3.5f) * dp,
            theme::withAlpha(theme::kAccent, active ? 0x58 : 0x30),
            28
        );
        dl->AddCircleFilled(knobPos, knobR, active ? theme::kButtonPrimaryHover : theme::kAccent, 28);
        dl->AddCircle(knobPos, knobR, IM_COL32(0xff, 0xff, 0xff, active ? 0xee : 0xa8), 28, 1.4f);

        ImGui::End();
    }

    // 2. Right Thumb-Edge Vertical Stack: [Up] [Down] [0.5x / 1.0x / 2.0x]
    {
        float const stackGap   = std::round(8.0f * dp);
        float const availStack = rightBottomLimit - topLimit;
        float const maxBtnForH = (availStack - stackGap * 2.0f) / 3.0f;
        float const btnD   = std::clamp(44.0f * dp, std::min(38.0f * dp, maxBtnForH), std::min(48.0f * dp, maxBtnForH));
        float const stackH = btnD * 3.0f + stackGap * 2.0f;
        float const stackX = right - marginX - btnD;

        if (maxBtnForH >= 26.0f * dp && stackX > stickX + diameter + std::round(12.0f * dp)) {
            float const idealY = topLimit + (availStack - stackH) * 0.65f;
            float const stackY = std::clamp(idealY, topLimit, std::max(topLimit, rightBottomLimit - stackH));

            mLastDrawnBounds.stackRect = {stackX, stackY, btnD, stackH};
            ImGui::SetNextWindowPos({stackX, stackY});
            ImGui::SetNextWindowSize({btnD, stackH});
            ImGui::Begin("##TouchCamAltitudeStack", nullptr, overlayFlags | inputBlock);
            ImDrawList* dl = ImGui::GetWindowDrawList();

            auto drawCircleRigButton = [&](char const* id, float localY, bool accent, auto&& drawContent) {
                ImGui::SetCursorPos({0.0f, localY});
                ImVec2 const pos = ImGui::GetCursorScreenPos();
                auto const   res = playback::ui::interact(
                    id,
                    core::ui::RectF{pos.x, pos.y, btnD, btnD},
                    playback::ui::InteractionOptions{.enabled = !popupOpen, .advanceCursor = true}
                );
                bool const   clicked = res.clicked;
                bool const   hovered = res.hovered;
                bool const   held    = res.held;
                ImVec2 const centre{pos.x + btnD * 0.5f, pos.y + btnD * 0.5f};
                float const  r = btnD * 0.5f;

                ImU32 const fill = held    ? theme::withAlpha(theme::kAccent, 0x62)
                                 : accent  ? theme::withAlpha(theme::kAccent, 0x38)
                                 : hovered ? IM_COL32(22, 27, 37, 230)
                                           : theme::kGlassBg;
                ImU32 const rim  = (held || accent) ? theme::withAlpha(theme::kAccent, 0xd8)
                                 : hovered          ? theme::kGlassBorderHi
                                                    : theme::kGlassBorder;
                dl->AddCircleFilled(centre, r, fill, 28);
                dl->PathClear();
                dl->PathArcTo(
                    centre,
                    std::max(1.0f, r - 1.0f),
                    -std::numbers::pi_v<float> * 0.78f,
                    -std::numbers::pi_v<float> * 0.22f,
                    14
                );
                dl->PathStroke(theme::kGlassTopSheen, ImDrawFlags_None, 1.0f);
                dl->AddCircle(centre, r, rim, 28, (held || accent) ? 1.25f : 1.0f);
                drawContent(centre, held || hovered || accent);
                return RigButtonResult{clicked, held};
            };

            // [Up] Ascend
            auto const asc = drawCircleRigButton("##rig-ascend", 0.0f, false, [&](ImVec2 centre, bool lit) {
                drawArrowGlyph(dl, centre, btnD * 0.58f, true, lit ? theme::kIconHighlight : theme::kIconActive, dp);
            });
            if (asc.held && dt > 0.0f) {
                ctx.commands.adjustFreeCamera(0.0f, 0.0f, speed * dt, 0.0f, 0.0f);
            }

            // [Down] Descend
            auto const desc =
                drawCircleRigButton("##rig-descend", btnD + stackGap, false, [&](ImVec2 centre, bool lit) {
                    drawArrowGlyph(
                        dl,
                        centre,
                        btnD * 0.58f,
                        false,
                        lit ? theme::kIconHighlight : theme::kIconActive,
                        dp
                    );
                });
            if (desc.held && dt > 0.0f) {
                ctx.commands.adjustFreeCamera(0.0f, 0.0f, -speed * dt, 0.0f, 0.0f);
            }

            // [0.5x / 1.0x / 2.0x] Fly speed tier cycle
            char const* const tierLabel = kFlySpeedTags[static_cast<size_t>(std::clamp(mFlySpeedTier, 0, 2))];
            auto const        tier      = drawCircleRigButton(
                "##rig-fly-speed",
                (btnD + stackGap) * 2.0f,
                mFlySpeedTier != 1,
                [&](ImVec2 centre, bool lit) {
                    ImVec2 const ts = ImGui::CalcTextSize(tierLabel);
                    dl->AddText(
                        {centre.x - ts.x * 0.5f, widgets::textYForCentre(centre.y, tierLabel)},
                        lit ? theme::kIconHighlight : theme::kText,
                        tierLabel
                    );
                }
            );
            if (tier.clicked) {
                mFlySpeedTier = (mFlySpeedTier + 1) % 3;
            }

            ImGui::End();
        }
    }

    ImGui::PopStyleVar(2);
}

} // namespace playback::editor::ui
