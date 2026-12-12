#include "ShellUtils.h"

#include "playback/core/i18n/I18n.h"
#include "playback/ports/PlatformHost.h"

#include <utility>

namespace playback::utils {

using namespace playback::i18n::literals;

bool revealInExplorer(std::filesystem::path const& path) { return ports::platformHost().revealPath(path); }

void requestPickFolder(std::filesystem::path const& initial, ports::FilePickCallback callback) {
    ports::FilePickRequest request;
    request.mode       = ports::FilePickMode::OpenFolder;
    request.initialDir = initial;
    ports::platformHost().requestFilePick(std::move(request), std::move(callback));
}

void requestPickAudioFile(ports::FilePickCallback callback, std::filesystem::path const& initial) {
    ports::FilePickRequest request;
    request.mode       = ports::FilePickMode::OpenFile;
    request.initialDir = initial;
    request.filters    = {
        {"Audio Files (*.wav;*.mp3;*.ogg;*.flac;*.m4a;*.aac;*.opus)",
         {"wav", "mp3", "ogg", "flac", "m4a", "aac", "opus"}               },
        {"All Files (*.*)",                                           {"*"}},
    };
    ports::platformHost().requestFilePick(std::move(request), std::move(callback));
}

void requestPickReplayFile(ports::FilePickCallback callback, std::filesystem::path const& initial) {
    ports::FilePickRequest request;
    request.mode       = ports::FilePickMode::OpenFile;
    request.initialDir = initial;
    request.filters    = {
        {"playback.replayBrowser.openDialog.replayFiles"_tr() + " (*.playback;*.zip)", {"playback", "zip"}},
    };
    ports::platformHost().requestFilePick(std::move(request), std::move(callback));
}

} // namespace playback::utils
