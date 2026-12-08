#pragma once

#include "playback/editor/ui/PanelContext.h"
#include "playback/editor/ui/components/CameraPathOverlay.h"
#include "playback/editor/ui/components/Splitter.h"

#include "imgui.h"

#include <cstdint>
#include <optional>
#include <string>

namespace playback::editor::ui {

class ViewportPanel {
public:
    void               draw(PanelContext const& ctx, bool maximized = false);
    void               setGameTexture(ImTextureID texture);
    void               setVideoAspectRatio(float aspectRatio);
    void               clearCameraPath() { mCameraPath.clear(); }
    [[nodiscard]] Rect videoRect() const { return mVideoRect; }
    // Floating transport capsule over the video; empty when the viewport is not maximized.
    [[nodiscard]] Rect        overlayRect() const { return mOverlayRect; }
    [[nodiscard]] ImTextureID gameTexture() const { return mGameTexture; }
    [[nodiscard]] bool        hasGameTexture() const { return mGameTexture != ImTextureID{}; }

    [[nodiscard]] bool isInfoOverlayVisible() const { return mInfoOverlayVisible; }
    void               setInfoOverlayVisible(bool visible) { mInfoOverlayVisible = visible; }
    [[nodiscard]] bool isAutoPreviewEnabled() const { return mAutoPreview; }
    void               setAutoPreviewEnabled(bool enabled) { mAutoPreview = enabled; }
    [[nodiscard]] core::ui::guides::GuideSet compositionGuides() const { return mGuides; }
    void                                     setCompositionGuides(core::ui::guides::GuideSet set) { mGuides = set; }
    [[nodiscard]] core::ui::guides::GuideSet& guides() { return mGuides; }

private:
    void drawToolbar(PanelContext const& ctx);
    void drawCompositionGuides(ImDrawList* drawList) const;
    void drawInfoOverlay(PanelContext const& ctx, ImVec2 const& videoMin, ImDrawList* drawList) const;
    void drawFloatingTransport(PanelContext const& ctx, ImVec2 const& sceneMin, ImVec2 const& sceneMax);
    // Nearest entity whose projected box covers the mouse in the last rendered view.
    [[nodiscard]] std::optional<state::ViewportEntityView>
         pickEntityAt(PanelContext const& ctx, ImVec2 const& mouse) const;
    void pickCoordsAt(PanelContext const& ctx, ImVec2 const& mouse);
    void drawEntityPickMenu(PanelContext const& ctx);

    ImTextureID       mGameTexture{};
    float             mVideoAspectRatio{16.0f / 9.0f};
    Rect              mVideoRect{};
    Rect              mOverlayRect{};
    CameraPathOverlay mCameraPath;
    bool              mInfoOverlayVisible{true};
    bool              mAutoPreview{true};
    core::ui::guides::GuideSet mGuides{};
    // Entity under the cursor when the viewport was right-clicked; the menu acts on it.
    std::optional<state::ViewportEntityView> mPickedEntity;
    // Empty-space menu: the block under the cursor, else the rendered camera position, as command-ready text.
    std::string mPickedCoords;
    bool        mPickedCoordsIsBlock{};
    uint64_t    mPendingBlockPickToken{0};
};

} // namespace playback::editor::ui
