#include "playback/exporting/ExportEcoMode.h"

#include "playback/exporting/EcoModeJournal.h"
#include "playback/exporting/ExportEcoModeController.h"
#include "playback/platform/windows/game/Services.h"
#include "playback/platform/windows/game/compat/OptionsCompat.h"
#include "playback/utils/Log.h"

#include "mc/client/game/ClientInstance.h"

#include <string_view>

namespace playback::exporting {

namespace {

class WindowsEcoModePort final : public IEcoModeOptionPort {
public:
    explicit WindowsEcoModePort(ClientInstance& client) noexcept : mClient(client) {}

    [[nodiscard]] EcoModeOptionState query() noexcept override {
        return playback::game::compat::queryEcoModeOption(mClient);
    }

    [[nodiscard]] bool set(bool enabled) noexcept override {
        return playback::game::compat::setEcoModeOption(mClient, enabled);
    }

private:
    ClientInstance& mClient;
};

void logEcoMode(EcoModeLogLevel level, std::string_view message) noexcept {
    auto& ctx = playback::game::activeContext();
    switch (level) {
    case EcoModeLogLevel::Debug:
        playback::log::debug(ctx, message);
        break;
    case EcoModeLogLevel::Info:
        playback::log::info(ctx, message);
        break;
    case EcoModeLogLevel::Warn:
        playback::log::warn(ctx, message);
        break;
    }
}

ExportEcoModeController gEcoModeController{
    EcoModeJournalCallbacks{
        .write           = writeEcoModeJournal,
        .clear           = clearEcoModeJournal,
        .findInterrupted = findInterruptedEcoModeJournals,
        .discard         = discardEcoModeJournals,
    },
    logEcoMode,
};

} // namespace

// After 15 minutes without input, Eco Mode drops the main loop to ~10 FPS and starves the export's GPU work.
void applyExportEcoMode(bool active) noexcept {
    if (!active && !gEcoModeController.isSuspended()) return;

    auto client = playback::game::clientInstance();
    if (!client) return;

    WindowsEcoModePort port(*client);
    gEcoModeController.apply(active, port, true);
}

void recoverEcoModeAfterInterruptedExport() noexcept {
    if (gEcoModeController.isRecoveryChecked()) return;

    auto client = playback::game::clientInstance();
    if (!client) return;

    WindowsEcoModePort port(*client);
    gEcoModeController.recoverInterrupted(port, true);
}

} // namespace playback::exporting
