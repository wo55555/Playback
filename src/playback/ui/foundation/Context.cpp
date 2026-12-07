#include "playback/ui/foundation/Context.h"

namespace playback::ui {

namespace {

UiContext makeDefaultContext() noexcept {
    UiContext defaultCtx{};
    defaultCtx.uiMetrics = core::ui::buildUiMetrics(defaultCtx.displayMetrics);
    defaultCtx.theme     = core::ui::buildThemeSpec(defaultCtx.uiMetrics);
    return defaultCtx;
}

thread_local UiContext* gActiveCtx        = nullptr;
thread_local bool       gDebugShowHitboxes = false;

UiContext& fallbackContext() noexcept {
    thread_local UiContext gFallbackCtx = makeDefaultContext();
    gFallbackCtx.showHitboxes           = gDebugShowHitboxes;
    return gFallbackCtx;
}

} // namespace

FrameScope::FrameScope(
    core::ui::DisplayMetrics const& dm,
    core::ui::UiMetrics const&      uiMetrics,
    core::ui::ThemeSpec const&      theme
)
    : mPrev(gActiveCtx) {
    mCurrent.displayMetrics = dm;
    mCurrent.uiMetrics      = uiMetrics;
    mCurrent.theme          = theme;
    mCurrent.showHitboxes   = gDebugShowHitboxes;
    gActiveCtx              = &mCurrent;
}

FrameScope::FrameScope(core::ui::DisplayMetrics const& dm, core::ui::UiMetrics const& uiMetrics)
    : FrameScope(dm, uiMetrics, core::ui::buildThemeSpec(uiMetrics)) {}

FrameScope::~FrameScope() {
    gActiveCtx = mPrev;
}

ContentColorScope::ContentColorScope(core::ui::Rgba8 color) {
    ctx().contentColorStack.push_back(color);
    ImGui::PushStyleColor(ImGuiCol_Text, toImU32(color));
    mPushed = true;
}

ContentColorScope::~ContentColorScope() {
    if (!mPushed) {
        return;
    }
    ImGui::PopStyleColor();
    auto& stack = ctx().contentColorStack;
    if (!stack.empty()) {
        stack.pop_back();
    }
}

UiContext& ctx() noexcept {
    return (gActiveCtx != nullptr) ? *gActiveCtx : fallbackContext();
}

bool hasFrameScope() noexcept {
    return gActiveCtx != nullptr;
}

core::ui::Rgba8 currentContentColor() noexcept {
    UiContext const& current = ctx();
    if (!current.contentColorStack.empty()) {
        return current.contentColorStack.back();
    }
    return current.theme.colors.onSurface;
}

void setDebugShowHitboxes(bool enabled) noexcept {
    gDebugShowHitboxes = enabled;
    if (gActiveCtx != nullptr) {
        gActiveCtx->showHitboxes = enabled;
    }
}

bool debugShowHitboxes() noexcept {
    return (gActiveCtx != nullptr) ? gActiveCtx->showHitboxes : gDebugShowHitboxes;
}

ImU32 toImU32(core::ui::Rgba8 color) noexcept {
    return IM_COL32(color.r, color.g, color.b, color.a);
}

ImVec4 toImVec4(core::ui::Rgba8 color) noexcept {
    constexpr float kInv255 = 1.0f / 255.0f;
    return ImVec4{
        static_cast<float>(color.r) * kInv255,
        static_cast<float>(color.g) * kInv255,
        static_cast<float>(color.b) * kInv255,
        static_cast<float>(color.a) * kInv255,
    };
}

} // namespace playback::ui
