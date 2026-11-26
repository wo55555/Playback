#pragma once

#include "playback/ports/PlatformHost.h"

#include <filesystem>

namespace playback::utils {

// Opens Explorer / platform file manager on `path`: selects it when it is a file, opens it when it is a folder.
bool revealInExplorer(std::filesystem::path const& path);

// Asynchronous folder picker via platformHost().
void requestPickFolder(std::filesystem::path const& initial, ports::FilePickCallback callback);

// Asynchronous audio file picker via platformHost().
void requestPickAudioFile(ports::FilePickCallback callback, std::filesystem::path const& initial = {});

// Asynchronous replay archive picker via platformHost().
void requestPickReplayFile(ports::FilePickCallback callback, std::filesystem::path const& initial = {});

} // namespace playback::utils
