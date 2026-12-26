#pragma once

#include "playback/core/ui/HostTypes.h"

namespace playback::ui {

[[nodiscard]] core::ui::PlatformTraits traits() noexcept;
void               requestFilePick(core::ui::FilePickRequest request, core::ui::FilePickCallback callback);
[[nodiscard]] bool revealPath(std::filesystem::path const& path);
[[nodiscard]] core::ui::UiFontPaths uiFontPaths();
[[nodiscard]] bool                  requestDeferredWindowClose();
[[nodiscard]] bool                  requestDeferredWindowClose(void* window);

} // namespace playback::ui
