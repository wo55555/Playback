#include "playback/game/variants/screen/ScreenHooksCommon.h"
#include "playback/game/variants/screen/ScreenHooksContainerDirect.h"
#include "playback/game/variants/screen/ScreenHooksModernUi.h"

namespace playback::game::variants {

bool supportsGuiScaleHook() noexcept { return false; }

bool installGuiScaleHook() { return true; }

bool uninstallGuiScaleHook() { return true; }

} // namespace playback::game::variants
