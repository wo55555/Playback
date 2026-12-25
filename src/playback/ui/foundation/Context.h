#pragma once

#include "playback/core/ui/DisplayMetrics.h"
#include "playback/core/ui/ThemeSpec.h"
#include "playback/core/ui/UiMetrics.h"

#include <imgui.h>

#include <vector>

namespace playback::ui {

struct UiContext {
    core::ui::DisplayMetrics     displayMetrics{};
    core::ui::UiMetrics          uiMetrics{};
    core::ui::ThemeSpec          theme{};
    bool                         showHitboxes{false};
    std::vector<core::ui::Rgba8> contentColorStack{};
};

class FrameScope {
public:
    FrameScope(
        core::ui::DisplayMetrics const& dm,
        core::ui::UiMetrics const&      uiMetrics,
        core::ui::ThemeSpec const&      theme
    );
    FrameScope(core::ui::DisplayMetrics const& dm, core::ui::UiMetrics const& uiMetrics);
    ~FrameScope();
    FrameScope(FrameScope const&)            = delete;
    FrameScope& operator=(FrameScope const&) = delete;

private:
    UiContext* mPrev{nullptr};
    UiContext  mCurrent{};
};

class ContentColorScope {
public:
    explicit ContentColorScope(core::ui::Rgba8 color);
    ~ContentColorScope();
    ContentColorScope(ContentColorScope const&)            = delete;
    ContentColorScope& operator=(ContentColorScope const&) = delete;

private:
    bool mPushed{false};
};

[[nodiscard]] UiContext&      ctx() noexcept;
[[nodiscard]] bool            hasFrameScope() noexcept;
[[nodiscard]] core::ui::Rgba8 currentContentColor() noexcept;
void                          setDebugShowHitboxes(bool enabled) noexcept;
[[nodiscard]] bool            debugShowHitboxes() noexcept;
[[nodiscard]] ImU32           toImU32(core::ui::Rgba8 color) noexcept;
[[nodiscard]] ImVec4          toImVec4(core::ui::Rgba8 color) noexcept;

} // namespace playback::ui
