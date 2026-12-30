#include "playback/editor/input/KeyMap.h"

#include "imgui.h"

#include <string_view>

namespace playback::editor::input {

namespace {

struct KeyBinding {
    EditorKeybind    id;
    std::string_view action;
    ImGuiKey         key;
    bool             ctrl;
    bool             shift;
    bool             alt;
};

constexpr KeyBinding kBindings[] = {
    {EditorKeybind::NamedOnly,               "playback.editor.openReplay",        ImGuiKey_O,            true,  false, false},
    {EditorKeybind::SaveProject,             "playback.editor.saveProject",       ImGuiKey_S,            true,  false, false},
    {EditorKeybind::OpenExport,              "playback.editor.export",            ImGuiKey_E,            true,  false, false},
    {EditorKeybind::Undo,                    "playback.editor.undo",              ImGuiKey_Z,            true,  false, false},
    {EditorKeybind::Redo,                    "playback.editor.redo",              ImGuiKey_Y,            true,  false, false},
    {EditorKeybind::Redo,                    "playback.editor.redo",              ImGuiKey_Z,            true,  true,  false},
    {EditorKeybind::DeleteSelection,         "playback.editor.delete",            ImGuiKey_Delete,       false, false, false},
    {EditorKeybind::DeleteSelection,         "playback.editor.delete",            ImGuiKey_Backspace,    false, false, false},
    {EditorKeybind::SelectAll,               "playback.editor.selectAll",         ImGuiKey_A,            true,  false, false},
    {EditorKeybind::ClearSelection,          "playback.editor.cancel",            ImGuiKey_Escape,       false, false, false},
    {EditorKeybind::NamedOnly,               "playback.editor.cut",               ImGuiKey_X,            true,  false, false},
    {EditorKeybind::Copy,                    "playback.editor.copy",              ImGuiKey_C,            true,  false, false},
    {EditorKeybind::Paste,                   "playback.editor.paste",             ImGuiKey_V,            true,  false, false},
    {EditorKeybind::TogglePlayback,          "playback.editor.playPause",         ImGuiKey_Space,        false, false, false},
    {EditorKeybind::JumpStart,               "playback.editor.jumpStart",         ImGuiKey_Home,         false, false, false},
    {EditorKeybind::JumpEnd,                 "playback.editor.jumpEnd",           ImGuiKey_End,          false, false, false},
    {EditorKeybind::SeekSecondLeft,          "playback.editor.stepSecondLeft",    ImGuiKey_LeftArrow,    false, false, false},
    {EditorKeybind::SeekSecondRight,         "playback.editor.stepSecondRight",   ImGuiKey_RightArrow,   false, false, false},
    {EditorKeybind::SeekTickLeft,            "playback.editor.stepLeft",          ImGuiKey_LeftArrow,    true,  false, false},
    {EditorKeybind::SeekTickRight,           "playback.editor.stepRight",         ImGuiKey_RightArrow,   true,  false, false},
    {EditorKeybind::PreviousEditPoint,       "playback.editor.previousPoint",     ImGuiKey_DownArrow,    false, false, false},
    {EditorKeybind::NextEditPoint,           "playback.editor.nextPoint",         ImGuiKey_UpArrow,      false, false, false},
    {EditorKeybind::DecreaseSpeed,           "playback.editor.decreaseSpeed",     ImGuiKey_J,            false, false, false},
    {EditorKeybind::IncreaseSpeed,           "playback.editor.increaseSpeed",     ImGuiKey_L,            false, false, false},
    {EditorKeybind::AddKeyframe,             "playback.editor.addKeyframe",       ImGuiKey_K,            false, false, false},
    {EditorKeybind::AddCameraTrack,          "playback.editor.addCameraTrack",    ImGuiKey_N,            true,  true,  false},
    {EditorKeybind::SelectCamera1,           "playback.editor.camera1",           ImGuiKey_1,            false, false, false},
    {EditorKeybind::SelectCamera2,           "playback.editor.camera2",           ImGuiKey_2,            false, false, false},
    {EditorKeybind::SelectCamera3,           "playback.editor.camera3",           ImGuiKey_3,            false, false, false},
    {EditorKeybind::MarkExportIn,            "playback.editor.setInPoint",        ImGuiKey_I,            false, false, false},
    {EditorKeybind::MarkExportOut,           "playback.editor.setOutPoint",       ImGuiKey_O,            false, false, false},
    {EditorKeybind::JumpExportIn,            "playback.editor.jumpExportIn",      ImGuiKey_I,            false, true,  false},
    {EditorKeybind::JumpExportOut,           "playback.editor.jumpExportOut",     ImGuiKey_O,            false, true,  false},
    {EditorKeybind::InsertMarker,            "playback.editor.insertMarker",      ImGuiKey_M,            false, false, false},
    {EditorKeybind::PreviousMarker,          "playback.editor.jumpPrevMarker",    ImGuiKey_LeftBracket,  false, false, false},
    {EditorKeybind::NextMarker,              "playback.editor.jumpNextMarker",    ImGuiKey_RightBracket, false, false, false},
    {EditorKeybind::SelectTool,              "playback.editor.selectTool",        ImGuiKey_V,            false, false, false},
    {EditorKeybind::BoxSelectTool,           "playback.editor.boxSelectTool",     ImGuiKey_B,            false, false, false},
    {EditorKeybind::RazorTool,               "playback.editor.razorTool",         ImGuiKey_C,            false, false, false},
    {EditorKeybind::PenTool,                 "playback.editor.penTool",           ImGuiKey_P,            false, false, false},
    {EditorKeybind::SplitClip,               "playback.editor.splitClip",         ImGuiKey_K,            true,  false, false},
    {EditorKeybind::SplitClip,               "playback.editor.splitClip",         ImGuiKey_B,            true,  false, false},
    {EditorKeybind::ToggleClipExport,        "playback.editor.toggleClipExport",  ImGuiKey_E,            false, true,  false},
    {EditorKeybind::TrimClipInToPlayhead,    "playback.editor.trimClipIn",        ImGuiKey_LeftBracket,  false, false, true },
    {EditorKeybind::TrimClipOutToPlayhead,   "playback.editor.trimClipOut",       ImGuiKey_RightBracket, false, false, true },
    {EditorKeybind::ClearExportRange,        "playback.editor.clearExportRange",  ImGuiKey_X,            false, false, true },
    {EditorKeybind::ZoomInTimeline,          "playback.editor.zoomInTimeline",    ImGuiKey_Equal,        false, false, false},
    {EditorKeybind::ZoomOutTimeline,         "playback.editor.zoomOutTimeline",   ImGuiKey_Minus,        false, false, false},
    {EditorKeybind::ResetTimelineZoom,       "playback.editor.resetZoom",         ImGuiKey_Backslash,    false, false, false},
    {EditorKeybind::IncreaseUiScale,         "playback.editor.increaseUiScale",   ImGuiKey_Equal,          true,  false, false},
    {EditorKeybind::IncreaseUiScale,         "playback.editor.increaseUiScale",   ImGuiKey_KeypadAdd,      true,  false, false},
    {EditorKeybind::IncreaseUiScale,         "playback.editor.increaseUiScale",   ImGuiKey_Equal,          true,  true,  false},
    {EditorKeybind::DecreaseUiScale,         "playback.editor.decreaseUiScale",   ImGuiKey_Minus,          true,  false, false},
    {EditorKeybind::DecreaseUiScale,         "playback.editor.decreaseUiScale",   ImGuiKey_KeypadSubtract, true,  false, false},
    {EditorKeybind::DecreaseUiScale,         "playback.editor.decreaseUiScale",   ImGuiKey_Minus,          true,  true,  false},
    {EditorKeybind::ResetUiScale,            "playback.editor.resetUiScale",      ImGuiKey_0,              true,  false, false},
    {EditorKeybind::ResetUiScale,            "playback.editor.resetUiScale",      ImGuiKey_Keypad0,        true,  false, false},
    {EditorKeybind::ResetUiScale,            "playback.editor.resetUiScale",      ImGuiKey_0,              true,  true,  false},
    {EditorKeybind::ToggleViewportMaximized, "playback.editor.maximizeViewport",  ImGuiKey_F,            true,  true,  false},
    {EditorKeybind::ToggleEditorUi,          "playback.editor.toggleUI",          ImGuiKey_F1,           false, false, false},
    {EditorKeybind::ToggleFollowPerspective, "playback.editor.togglePerspective", ImGuiKey_F5,           false, false, false},
    {EditorKeybind::RollLeft,                "playback.editor.rollLeft",          ImGuiKey_Q,            false, false, false},
    {EditorKeybind::RollRight,               "playback.editor.rollRight",         ImGuiKey_E,            false, false, false},
    {EditorKeybind::ResetCameraRoll,         "playback.editor.resetCameraRoll",   ImGuiKey_R,            false, false, false},
    {EditorKeybind::RotateCameraLeft,        "playback.editor.rotateCameraLeft",  ImGuiKey_Keypad4,      false, false, false},
    {EditorKeybind::RotateCameraRight,       "playback.editor.rotateCameraRight", ImGuiKey_Keypad6,      false, false, false},
    {EditorKeybind::RotateCameraUp,          "playback.editor.rotateCameraUp",    ImGuiKey_Keypad8,      false, false, false},
    {EditorKeybind::RotateCameraDown,        "playback.editor.rotateCameraDown",  ImGuiKey_Keypad2,      false, false, false},
};

[[nodiscard]] bool modifiersMatch(KeyBinding const& binding, bool ctrl, bool shift, bool alt) {
    return binding.ctrl == ctrl && binding.shift == shift && binding.alt == alt;
}

[[nodiscard]] std::string keyDisplayName(ImGuiKey key) {
    if (key >= ImGuiKey_A && key <= ImGuiKey_Z) {
        return std::string(1, static_cast<char>('A' + (static_cast<int>(key) - static_cast<int>(ImGuiKey_A))));
    }
    if (key >= ImGuiKey_0 && key <= ImGuiKey_9) {
        return std::string(1, static_cast<char>('0' + (static_cast<int>(key) - static_cast<int>(ImGuiKey_0))));
    }
    switch (key) {
    case ImGuiKey_Backspace:
        return "Backspace";
    case ImGuiKey_Space:
        return "Space";
    case ImGuiKey_Home:
        return "Home";
    case ImGuiKey_End:
        return "End";
    case ImGuiKey_LeftArrow:
        return "Left";
    case ImGuiKey_RightArrow:
        return "Right";
    case ImGuiKey_UpArrow:
        return "Up";
    case ImGuiKey_DownArrow:
        return "Down";
    case ImGuiKey_Delete:
        return "Delete";
    case ImGuiKey_Escape:
        return "Esc";
    case ImGuiKey_Equal:
        return "=";
    case ImGuiKey_Minus:
        return "-";
    case ImGuiKey_KeypadAdd:
        return "Num+";
    case ImGuiKey_KeypadSubtract:
        return "Num-";
    case ImGuiKey_Keypad0:
        return "Num0";
    case ImGuiKey_Keypad2:
        return "Num2";
    case ImGuiKey_Keypad4:
        return "Num4";
    case ImGuiKey_Keypad6:
        return "Num6";
    case ImGuiKey_Keypad8:
        return "Num8";
    case ImGuiKey_LeftBracket:
        return "[";
    case ImGuiKey_Backslash:
        return "\\";
    case ImGuiKey_RightBracket:
        return "]";
    case ImGuiKey_F1:
        return "F1";
    case ImGuiKey_F5:
        return "F5";
    default:
        return {};
    }
}

template <class Predicate>
[[nodiscard]] bool anyBinding(Predicate&& predicate) {
    for (auto const& binding : kBindings) {
        if (predicate(binding)) return true;
    }
    return false;
}

template <class Predicate>
[[nodiscard]] std::string bindingDisplayString(Predicate&& predicate) {
    std::string result;
    for (auto const& binding : kBindings) {
        if (!predicate(binding)) continue;
        std::string display;
        if (binding.ctrl) display += "Ctrl+";
        if (binding.shift) display += "Shift+";
        if (binding.alt) display += "Alt+";
        display += keyDisplayName(binding.key);
        if (display.empty()) continue;
        if (!result.empty()) result += " / ";
        result += display;
    }
    return result;
}

} // namespace

void KeyMap::initialize() {}

bool KeyMap::pressed(EditorKeybind bindingId, bool repeat) {
    if (!ImGui::GetCurrentContext()) return false;
    ImGuiIO const& io = ImGui::GetIO();
    return anyBinding([&](KeyBinding const& binding) {
        if (binding.id != bindingId || !modifiersMatch(binding, io.KeyCtrl, io.KeyShift, io.KeyAlt)) return false;
        return binding.key != ImGuiKey_None && ImGui::IsKeyPressed(binding.key, repeat);
    });
}

std::string KeyMap::displayString(const std::string& actionName) {
    return bindingDisplayString([&](KeyBinding const& binding) { return binding.action == actionName; });
}

std::string KeyMap::displayString(EditorKeybind bindingId) {
    return bindingDisplayString([&](KeyBinding const& binding) { return binding.id == bindingId; });
}

} // namespace playback::editor::input
