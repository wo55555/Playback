#pragma once

#include "playback/editor/ui/EditorFrameContext.h"
#include "playback/editor/ui/components/CameraPathOverlay.h"
#include "playback/editor/ui/components/Splitter.h"

#include "imgui.h"

#include <cstdint>
#include <optional>
#include <string>

namespace playback::editor::ui {

class ViewportPanel {
public:
    void               draw(EditorFrameContext const& ctx, bool maximized = false);
    void               setGameTexture(ImTextureID texture);
    void               clearCameraPath() { mCameraPath.clear(); }
    [[nodiscard]] Rect videoRect() const { return mVideoRect; }
    // Floating transport capsule over the video; empty when the viewport is not maximized.
    [[nodiscard]] Rect        overlayRect() const { return mOverlayRect; }
    [[nodiscard]] ImTextureID gameTexture() const { return mGameTexture; }
    [[nodiscard]] bool        hasGameTexture() const { return mGameTexture != ImTextureID{}; }

private:
    void drawToolbar(EditorFrameContext const& ctx);
    void drawCompositionGuides(ImDrawList* drawList, core::ui::guides::GuideSet const& guides) const;
    void drawInfoOverlay(EditorFrameContext const& ctx, ImVec2 const& videoMin, ImDrawList* drawList) const;
    void drawFloatingTransport(EditorFrameContext const& ctx, ImVec2 const& sceneMin, ImVec2 const& sceneMax);
    // Nearest entity whose projected box covers the mouse in the last rendered view.
    [[nodiscard]] std::optional<state::ViewportEntityView>
         pickEntityAt(EditorFrameContext const& ctx, ImVec2 const& mouse) const;
    void pickCoordsAt(EditorFrameContext const& ctx, ImVec2 const& mouse);
    void drawEntityPickMenu(EditorFrameContext const& ctx);

    ImTextureID       mGameTexture{};
    Rect              mVideoRect{};
    Rect              mOverlayRect{};
    CameraPathOverlay mCameraPath;
    // Entity under the cursor when the viewport was right-clicked; the menu acts on it.
    std::optional<state::ViewportEntityView> mPickedEntity;
    // Empty-space menu: the block under the cursor, else the rendered camera position, as command-ready text.
    std::string               mPickedCoords;
    bool                      mPickedCoordsIsBlock{};
    uint64_t                  mPendingBlockPickToken{0};
    std::optional<ImVec2>     mEntityMenuPos;
};

} // namespace playback::editor::ui
