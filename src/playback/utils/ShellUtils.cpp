#include "ShellUtils.h"

#include "playback/ui/HostUi.h"
#include "playback/core/i18n/I18n.h"

#include <utility>

namespace playback::utils {

using namespace playback::i18n::literals;

bool revealInExplorer(std::filesystem::path const& path) { return ui::revealPath(path); }

void requestPickFolder(std::filesystem::path const& initial, core::ui::FilePickCallback callback) {
    core::ui::FilePickRequest request;
    request.mode       = core::ui::FilePickMode::OpenFolder;
    request.initialDir = initial;
    ui::requestFilePick(std::move(request), std::move(callback));
}

void requestPickAudioFile(core::ui::FilePickCallback callback, std::filesystem::path const& initial) {
    core::ui::FilePickRequest request;
    request.mode       = core::ui::FilePickMode::OpenFile;
    request.initialDir = initial;
    request.filters    = {
        {"Audio Files (*.wav;*.mp3;*.ogg;*.flac;*.m4a;*.aac;*.opus)",
         {"wav", "mp3", "ogg", "flac", "m4a", "aac", "opus"}               },
        {"All Files (*.*)",                                           {"*"}},
    };
    ui::requestFilePick(std::move(request), std::move(callback));
}

void requestPickReplayFile(core::ui::FilePickCallback callback, std::filesystem::path const& initial) {
    core::ui::FilePickRequest request;
    request.mode       = core::ui::FilePickMode::OpenFile;
    request.initialDir = initial;
    request.filters    = {
        {"playback.replayBrowser.openDialog.replayFiles"_tr() + " (*.playback;*.zip)", {"playback", "zip"}},
    };
    ui::requestFilePick(std::move(request), std::move(callback));
}

} // namespace playback::utils
