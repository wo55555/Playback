#include "playback/exporting/ExportEcoMode.h"

#include "playback/exporting/EcoModeJournal.h"
#include "playback/platform/windows/game/Services.h"
#include "playback/platform/windows/game/compat/OptionsCompat.h"
#include "playback/utils/Log.h"

#include "mc/client/game/ClientInstance.h"

#include <atomic>

namespace playback::exporting {

namespace {

std::atomic_bool gEcoModeSuspended{false};

} // namespace

// After 15 minutes without input, Eco Mode drops the main loop to ~10 FPS and starves the export's GPU work.
void applyExportEcoMode(bool active) noexcept {
    if (!active && !gEcoModeSuspended.load(std::memory_order_acquire)) return;

    auto client = playback::game::clientInstance();
    if (!client) return;

    auto const state = playback::game::compat::queryEcoModeOption(*client);
    if (!state.available) {
        if (active)
            playback::log::warn(
                playback::game::activeContext(),
                "Eco Mode is not available; a long export may slow down after 15 minutes idle"
            );
        return;
    }

    if (active) {
        if (!state.enabled) return;
        if (!writeEcoModeJournal()) {
            playback::log::warn(
                playback::game::activeContext(),
                "Eco Mode was left on because its restore marker could not be written"
            );
            return;
        }
        if (!playback::game::compat::setEcoModeOption(*client, false)) {
            clearEcoModeJournal();
            playback::log::warn(playback::game::activeContext(), "Eco Mode could not be switched off for the export");
            return;
        }
        gEcoModeSuspended.store(true, std::memory_order_release);
        playback::log::debug(playback::game::activeContext(), "Eco Mode suspended for the export");
        return;
    }

    if (!gEcoModeSuspended.exchange(false, std::memory_order_acq_rel)) return;
    if (!playback::game::compat::setEcoModeOption(*client, true)) {
        playback::log::warn(
            playback::game::activeContext(),
            "Eco Mode could not be restored after the export; it will be retried on the next launch"
        );
        return;
    }
    clearEcoModeJournal();
    playback::log::debug(playback::game::activeContext(), "Eco Mode restored after the export");
}

void recoverEcoModeAfterInterruptedExport() noexcept {
    static bool checked = false;
    if (checked) return;

    auto client = playback::game::clientInstance();
    if (!client) return;
    checked = true;

    auto const interrupted = findInterruptedEcoModeJournals();
    if (interrupted.empty()) return;

    auto const state = playback::game::compat::queryEcoModeOption(*client);
    if (!state.available) {
        playback::log::warn(
            playback::game::activeContext(),
            "An interrupted export may have left Eco Mode off, and it cannot be restored on this version"
        );
        return;
    }

    bool const wasOff = !state.enabled;
    if (wasOff && !playback::game::compat::setEcoModeOption(*client, true)) {
        playback::log::warn(
            playback::game::activeContext(),
            "Eco Mode could not be restored after an interrupted export; retrying on the next launch"
        );
        return;
    }
    discardEcoModeJournals(interrupted);
    if (wasOff) playback::log::info(playback::game::activeContext(), "Eco Mode restored after an interrupted export");
}

} // namespace playback::exporting
