#pragma once

#include "playback/core/ui/AdaptiveLayoutSolver.h"
#include "playback/core/ui/GestureRecognizer.h"
#include "playback/editor/graphics/CameraRenderHooks.h"
#include "playback/editor/graphics/ReplayUILayout.h"
#include "playback/ports/IWorldPicker.h"
#include "playback/state/EditorAction.h"
#include "playback/state/EditorState.h"
#include "playback/state/editor/EditorUiAction.h"
#include "playback/state/editor/EditorUiState.h"
#include "playback/state/editor/EditorViewModel.h"

#include <memory>
#include <optional>
#include <utility>

namespace playback::editor::ui {

struct EditorFrameContext {
    state::editor::EditorViewModel&                 vm;
    state::editor::EditorUiState const&             ui;
    state::EditorState const&                       state;
    state::editing::model::SelectionModel&          selection;
    std::optional<graphics::RenderCameraProjection> cameraProjection;
    std::optional<keyframe::CameraRenderState>      rendererCamera;
    core::ui::DisplayMetrics                        displayMetrics{};
    core::ui::UiMetrics                             uiMetrics{};
    core::ui::EditorLayoutSolution                  layoutSolution{};
    core::ui::GestureOutput                         gesture{};

    void dispatch(state::editor::EditorUiAction action) const { vm.dispatch(std::move(action)); }

    void submitAction(state::EditorAction action) const {
        vm.dispatch(state::editor::actions::SubmitDomain{std::move(action)});
    }

    [[nodiscard]] std::shared_ptr<state::editing::model::EditorStateExt const> project() const { return state.project; }

    [[nodiscard]] ports::IWorldPicker* worldPicker() const noexcept { return vm.worldPicker(); }
};

} // namespace playback::editor::ui
