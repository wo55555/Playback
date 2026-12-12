#pragma once

namespace playback::editor::ui::widgets {

struct EscapeState {
    bool pressed{};
    // A text field has the keyboard: Esc leaves the field first.
    bool textInput{};
    int  openPopups{};
    // The topmost popup's window exists; it does not on the frame it was opened.
    bool topKnown{};
    // Modal dialogs answer Esc with their own cancel button.
    bool topModal{};
};

// Whether an Esc press closes the topmost open popup or menu. Keyboard navigation is off in the editor, so ImGui
// itself never closes popups on Esc.
[[nodiscard]] constexpr bool escapeClosesTopPopup(EscapeState state) {
    return state.pressed && !state.textInput && state.openPopups > 0 && state.topKnown && !state.topModal;
}

} // namespace playback::editor::ui::widgets
