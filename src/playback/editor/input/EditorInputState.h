#pragma once

#include "playback/editor/input/EditorInput.h"

namespace playback::editor::input::detail {

void               storeUiVisible(bool visible) noexcept;
[[nodiscard]] bool exchangeGameInputCaptured(bool captured) noexcept;
void               resetVisibilityAtomics() noexcept;

} // namespace playback::editor::input::detail
