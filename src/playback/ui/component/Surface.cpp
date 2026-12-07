#include "playback/ui/component/Surface.h"

#include "playback/ui/component/Button.h"
#include "playback/ui/foundation/Context.h"
#include "playback/ui/foundation/Interaction.h"
#include "playback/ui/icon/Icons.h"

#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <memory>
#include <vector>

namespace playback::ui {

namespace {

struct CardFrame {
    CardFrame()                            = default;
    CardFrame(CardFrame const&)            = delete;
    CardFrame& operator=(CardFrame const&) = delete;
    CardFrame(CardFrame&&)                 = delete;
    CardFrame& operator=(CardFrame&&)      = delete;

    ImDrawList*           dl{nullptr};
    ImDrawListSplitter    splitter{};
    core::ui::SurfaceRole surface{core::ui::SurfaceRole::Low};
    ImVec2                minPos{};
    float                 width{0.0f};
    float                 pad{0.0f};
    float                 prevWorkMaxX{0.0f};
    float                 prevContentMaxX{0.0f};
    bool                  bodyOpen{false};
};

std::vector<std::unique_ptr<CardFrame>>& cardStack() {
    static thread_local std::vector<std::unique_ptr<CardFrame>> stack;
    return stack;
}

} // namespace

bool beginCard(char const* id, CardProps const& props, core::ui::RectF* outHeaderTrailingRect) {
    auto const& theme = ctx().theme;
    float const u     = theme.unit();
    float const pad   = theme.dimens.cardPadding;
    float const cardW = std::max(ImGui::GetContentRegionAvail().x, pad * 2.0f + 1.0f);
    ImVec2 const startPos = ImGui::GetCursorScreenPos();

    ImGui::PushID(id);

    bool open = true;
    if (props.collapsible) {
        if (props.openState != nullptr) {
            open = *props.openState;
        } else {
            ImGuiID const stateId = ImGui::GetID("##card_open");
            open                  = ImGui::GetStateStorage()->GetBool(stateId, props.defaultOpen);
        }
    }

    auto frame      = std::make_unique<CardFrame>();
    frame->dl       = ImGui::GetWindowDrawList();
    frame->surface  = props.surface;
    frame->minPos   = startPos;
    frame->width    = cardW;
    frame->pad      = pad;
    frame->splitter.Split(frame->dl, 2);
    frame->splitter.SetCurrentChannel(frame->dl, 1);

    ImGui::BeginGroup();
    ImGui::SetCursorScreenPos(ImVec2(startPos.x + pad, startPos.y + pad));

    bool const hasHeader = !props.title.empty() || props.icon != nullptr || props.collapsible ||
                           props.headerTrailingReservePx > 0.0f;

    if (hasHeader) {
        float const headerH = std::max(
            ImGui::GetTextLineHeight() + 4.0f * u,
            props.collapsible ? theme.dimens.listItemHeight : (24.0f * u)
        );
        float const reserveW = std::max(props.headerTrailingReservePx, 0.0f);
        float const headerW  = std::max(cardW - pad * 2.0f - reserveW, 1.0f);

        core::ui::RectF const headerRect{startPos.x + pad, startPos.y + pad, headerW, headerH};
        if (outHeaderTrailingRect != nullptr) {
            if (reserveW > 0.0f) {
                *outHeaderTrailingRect =
                    core::ui::RectF{headerRect.right(), headerRect.y, reserveW, headerH};
            } else {
                *outHeaderTrailingRect = core::ui::RectF{};
            }
        }

        if (props.collapsible) {
            InteractionOptions opts{};
            opts.enabled       = true;
            opts.advanceCursor = false;
            auto const res     = interact("##card_header", headerRect, opts);
            if (res.state != core::ui::InteractionState::None) {
                auto const hoverCol = theme.colors.applyInteractionState(
                    core::ui::Rgba8{0, 0, 0, 0},
                    theme.colors.onSurface,
                    res.state
                );
                frame->dl->AddRectFilled(
                    ImVec2(headerRect.x, headerRect.y),
                    ImVec2(headerRect.right(), headerRect.bottom()),
                    toImU32(hoverCol),
                    theme.shapes.small
                );
            }
            if (res.clicked) {
                open = !open;
                if (props.openState != nullptr) {
                    *props.openState = open;
                } else {
                    ImGui::GetStateStorage()->SetBool(ImGui::GetID("##card_open"), open);
                }
            }
        }

        float cx = headerRect.x;
        if (props.collapsible) {
            char const*  chevron   = open ? ICON_CHEVRON_DOWN : ">";
            ImVec2 const chevronSz = ImGui::CalcTextSize(chevron);
            frame->dl->AddText(
                ImVec2(cx, headerRect.y + (headerH - chevronSz.y) * 0.5f),
                toImU32(theme.colors.onSurfaceVariant),
                chevron
            );
            cx += chevronSz.x + theme.dimens.spaceXs;
        }
        if (props.icon != nullptr && props.icon[0] != '\0') {
            ImVec2 const iconSz = ImGui::CalcTextSize(props.icon);
            frame->dl->AddText(
                ImVec2(cx, headerRect.y + (headerH - iconSz.y) * 0.5f),
                toImU32(theme.colors.onSurfaceVariant),
                props.icon
            );
            cx += iconSz.x + theme.dimens.spaceXs;
        }
        if (!props.title.empty()) {
            ImVec4 const clipRect(headerRect.x, headerRect.y, headerRect.right(), headerRect.bottom());
            frame->dl->AddText(
                ImGui::GetFont(),
                ImGui::GetFontSize(),
                ImVec2(cx, headerRect.y + (headerH - ImGui::GetTextLineHeight()) * 0.5f),
                toImU32(theme.colors.onSurface),
                props.title.data(),
                props.title.data() + props.title.size(),
                0.0f,
                &clipRect
            );
        }

        float const nextY =
            headerRect.bottom() + (open ? theme.dimens.spaceSm : 0.0f);
        ImGui::SetCursorScreenPos(ImVec2(startPos.x + pad, nextY));
    } else if (outHeaderTrailingRect != nullptr) {
        *outHeaderTrailingRect = core::ui::RectF{};
    }

    frame->bodyOpen = open;

    ImGuiWindow* const win       = ImGui::GetCurrentWindow();
    frame->prevWorkMaxX          = win->WorkRect.Max.x;
    frame->prevContentMaxX       = win->ContentRegionRect.Max.x;
    float const innerMaxX        = startPos.x + cardW - pad;
    win->WorkRect.Max.x          = std::min(win->WorkRect.Max.x, innerMaxX);
    win->ContentRegionRect.Max.x = std::min(win->ContentRegionRect.Max.x, innerMaxX);

    cardStack().push_back(std::move(frame));

    ImGui::Indent(pad);
    return open;
}

void endCard() {
    auto& stack = cardStack();
    if (stack.empty()) {
        return;
    }

    auto frame = std::move(stack.back());
    stack.pop_back();

    ImGuiWindow* const win = ImGui::GetCurrentWindow();
    win->WorkRect.Max.x          = frame->prevWorkMaxX;
    win->ContentRegionRect.Max.x = frame->prevContentMaxX;

    ImGui::Unindent(frame->pad);
    ImGui::Dummy(ImVec2(frame->width, frame->pad));
    ImGui::EndGroup();

    auto const& theme  = ctx().theme;
    float const bottom = std::max(ImGui::GetItemRectMax().y, frame->minPos.y + frame->pad * 2.0f);

    frame->splitter.SetCurrentChannel(frame->dl, 0);
    frame->dl->AddRectFilled(
        frame->minPos,
        ImVec2(frame->minPos.x + frame->width, bottom),
        toImU32(theme.colors.surfaceColor(frame->surface)),
        theme.shapes.medium
    );
    frame->dl->AddRect(
        frame->minPos,
        ImVec2(frame->minPos.x + frame->width, bottom),
        toImU32(theme.colors.borderHairline),
        theme.shapes.medium,
        0,
        1.0f
    );
    frame->splitter.Merge(frame->dl);

    ImGui::PopID();
}

bool beginFrostedCapsule(
    char const*         id,
    ImVec2              pos,
    ImVec2              pivot,
    CapsuleProps const& props,
    float*              outInnerRadiusPx
) {
    auto const& theme  = ctx().theme;
    float const u      = theme.unit();
    float const pad    = props.paddingDp * u;
    float const innerR = props.innerItemHeightPx > 0.0f
                             ? (props.innerItemHeightPx * 0.5f)
                             : (theme.dimens.buttonHeight(core::ui::ButtonSize::Sm) * 0.5f);
    float const outerR = core::ui::concentricOuterRadius(innerR, pad);
    if (outInnerRadiusPx != nullptr) {
        *outInnerRadiusPx = innerR;
    }

    ImGui::SetNextWindowPos(pos, ImGuiCond_Always, pivot);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(pad, pad));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, outerR);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, toImVec4(theme.colors.surfaceColor(props.surface)));
    ImGui::PushStyleColor(ImGuiCol_Border, toImVec4(theme.colors.outlineVariant));

    ImGuiWindowFlags const flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                   ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove;
    return ImGui::Begin(id, nullptr, flags);
}

void endFrostedCapsule() {
    ImGui::End();
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(3);
}

bool drawModalScrim(char const* id, core::ui::RectF viewportRect, bool dismissOnClick) {
    if (viewportRect.empty()) {
        return false;
    }
    auto const& theme = ctx().theme;

    ImGui::SetNextWindowPos(ImVec2(viewportRect.x, viewportRect.y));
    ImGui::SetNextWindowSize(ImVec2(viewportRect.w, viewportRect.h));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, toImVec4(theme.colors.scrim));

    ImGuiWindowFlags const flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                   ImGuiWindowFlags_NoSavedSettings |
                                   ImGuiWindowFlags_NoBringToFrontOnFocus;
    bool clicked = false;
    if (ImGui::Begin(id, nullptr, flags)) {
        if (ImGui::InvisibleButton("##scrim_hit", ImVec2(viewportRect.w, viewportRect.h)) &&
            dismissOnClick) {
            clicked = true;
        }
    }
    ImGui::End();
    ImGui::PopStyleColor(1);
    ImGui::PopStyleVar(2);
    return clicked;
}

bool beginSheet(
    char const*                   id,
    core::ui::RectF               rect,
    core::ui::SurfacePresentation presentation,
    std::string_view              title,
    bool*                         outCloseClicked
) {
    if (outCloseClicked != nullptr) {
        *outCloseClicked = false;
    }

    auto const& theme = ctx().theme;
    float const u     = theme.unit();
    float const rounding =
        (presentation == core::ui::SurfacePresentation::BottomSheet)
            ? theme.shapes.extraLarge
            : theme.shapes.large;

    ImGui::SetNextWindowPos(ImVec2(rect.x, rect.y));
    ImGui::SetNextWindowSize(ImVec2(rect.w, rect.h));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(theme.dimens.spaceLg, theme.dimens.spaceMd));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, rounding);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, toImVec4(theme.colors.surfaceContainerHigh));
    ImGui::PushStyleColor(ImGuiCol_Border, toImVec4(theme.colors.outlineVariant));

    ImGuiWindowFlags const flags =
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings;
    bool const opened = ImGui::Begin(id, nullptr, flags);
    if (!opened) {
        return false;
    }

    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (presentation == core::ui::SurfacePresentation::BottomSheet) {
        float const handleW = 36.0f * u;
        float const handleH = 4.0f * u;
        ImVec2 const winPos = ImGui::GetWindowPos();
        float const  hx     = winPos.x + (rect.w - handleW) * 0.5f;
        float const  hy     = winPos.y + theme.dimens.spaceSm;
        dl->AddRectFilled(
            ImVec2(hx, hy),
            ImVec2(hx + handleW, hy + handleH),
            toImU32(theme.colors.onSurfaceMuted.withAlpha(0.45f)),
            handleH * 0.5f
        );
        ImGui::Dummy(ImVec2(0.0f, handleH + theme.dimens.spaceXs));
    }

    float const headerH = std::max(
        theme.dimens.buttonHeight(core::ui::ButtonSize::Sm),
        ImGui::GetTextLineHeight() + 4.0f * u
    );
    ImVec2 const headerPos = ImGui::GetCursorScreenPos();
    float const  availW    = std::max(ImGui::GetContentRegionAvail().x, 1.0f);
    float const  closeBtnW = theme.dimens.buttonHeight(core::ui::ButtonSize::Sm);

    if (!title.empty()) {
        ImVec4 const clipRect(
            headerPos.x,
            headerPos.y,
            std::max(headerPos.x, headerPos.x + availW - closeBtnW - theme.dimens.spaceSm),
            headerPos.y + headerH
        );
        dl->AddText(
            ImGui::GetFont(),
            ImGui::GetFontSize(),
            ImVec2(headerPos.x, headerPos.y + (headerH - ImGui::GetTextLineHeight()) * 0.5f),
            toImU32(theme.colors.onSurface),
            title.data(),
            title.data() + title.size(),
            0.0f,
            &clipRect
        );
    }

    ImGui::SetCursorScreenPos(ImVec2(
        headerPos.x + std::max(availW - closeBtnW, 0.0f),
        headerPos.y + (headerH - closeBtnW) * 0.5f
    ));
    bool const closeClicked = iconButton("##sheet_close", ICON_CLOSE);
    if (outCloseClicked != nullptr) {
        *outCloseClicked = closeClicked;
    }

    ImGui::SetCursorScreenPos(ImVec2(headerPos.x, headerPos.y + headerH + theme.dimens.spaceXs));
    float const divY = ImGui::GetCursorScreenPos().y;
    dl->AddLine(
        ImVec2(headerPos.x, divY),
        ImVec2(headerPos.x + availW, divY),
        toImU32(theme.colors.borderHairline),
        1.0f
    );
    ImGui::Dummy(ImVec2(0.0f, theme.dimens.spaceSm));

    return true;
}

void endSheet() {
    ImGui::End();
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(3);
}

} // namespace playback::ui
