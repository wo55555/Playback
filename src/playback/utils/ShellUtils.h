#pragma once

#include "playback/ui/HostUi.h"

#include <filesystem>

namespace playback::utils {

// Opens Explorer / platform file manager on `path`: selects it when it is a file, opens it when it is a folder.
bool revealInExplorer(std::filesystem::path const& path);

// Asynchronous folder picker.
void requestPickFolder(std::filesystem::path const& initial, core::ui::FilePickCallback callback);

// Asynchronous audio file picker.
void requestPickAudioFile(core::ui::FilePickCallback callback, std::filesystem::path const& initial = {});

// Asynchronous replay archive picker.
void requestPickReplayFile(core::ui::FilePickCallback callback, std::filesystem::path const& initial = {});

} // namespace playback::utils
