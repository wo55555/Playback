#include "playback/exporting/ExportEcoMode.h"

#include "playback/exporting/ExportActivity.h"

#include "playback/exporting/EcoModeJournal.h"
#include "playback/game/Services.h"
#include "playback/game/compat/OptionsCompat.h"
#include "playback/ports/PlatformHost.h"

#include "mc/client/game/ClientInstance.h"

#include <atomic>

namespace playback::exporting {

namespace {

struct ExportEcoModeInstaller {
    ExportEcoModeInstaller() noexcept { gApplyExportEcoMode.store(&applyExportEcoMode, std::memory_order_release); }
};

ExportEcoModeInstaller const gExportEcoModeInstaller{};

} // namespace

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
        if (active) ports::logWarn("Eco Mode is not available; a long export may slow down after 15 minutes idle");
        return;
    }

    if (active) {
        if (!state.enabled) return;
        if (!writeEcoModeJournal()) {
            ports::logWarn("Eco Mode was left on because its restore marker could not be written");
            return;
        }
        if (!playback::game::compat::setEcoModeOption(*client, false)) {
            clearEcoModeJournal();
            ports::logWarn("Eco Mode could not be switched off for the export");
            return;
        }
        gEcoModeSuspended.store(true, std::memory_order_release);
        ports::logDebug("Eco Mode suspended for the export");
        return;
    }

    if (!gEcoModeSuspended.exchange(false, std::memory_order_acq_rel)) return;
    if (!playback::game::compat::setEcoModeOption(*client, true)) {
        ports::logWarn("Eco Mode could not be restored after the export; it will be retried on the next launch");
        return;
    }
    clearEcoModeJournal();
    ports::logDebug("Eco Mode restored after the export");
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
        ports::logWarn("An interrupted export may have left Eco Mode off, and it cannot be restored on this version");
        return;
    }

    bool const wasOff = !state.enabled;
    if (wasOff && !playback::game::compat::setEcoModeOption(*client, true)) {
        ports::logWarn("Eco Mode could not be restored after an interrupted export; retrying on the next launch");
        return;
    }
    discardEcoModeJournals(interrupted);
    if (wasOff) ports::logInfo("Eco Mode restored after an interrupted export");
}

} // namespace playback::exporting
