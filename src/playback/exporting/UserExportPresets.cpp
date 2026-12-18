#include "playback/exporting/ExportPresets.h"

#include "playback/utils/PathUtf8.h"
#include "playback/game/System.h"
#include "playback/utils/Log.h"

#include <mutex>
#include <variant>

namespace playback::exporting {

namespace {

std::mutex gStoreMutex;

LockedUserExportPresets lockStore(bool retryFailed) {
    std::unique_lock         lock(gStoreMutex);
    static ExportPresetStore store = [] {
        auto const paths = game::system::storagePaths(game::activeContext());
        auto       path  = ExportPresetStore::defaultPath();
        if (auto const* dirs = std::get_if<game::StoragePaths>(&paths); dirs && !dirs->config.empty()) {
            path = core::util::utf8ToPath(dirs->config) / "export-presets.json";
        }
        return ExportPresetStore(path, [](std::string const& message) { log::warn(game::activeContext(), message); });
    }();
    // Retry before recording statistics, not on every frame the presets UI is visible.
    auto const status = store.loadStatus();
    if (status == PresetLoadStatus::NotLoaded || (retryFailed && status == PresetLoadStatus::LoadFailed)) {
        (void)store.load();
    }
    return LockedUserExportPresets(store, std::move(lock));
}

} // namespace

LockedUserExportPresets lockUserExportPresets() { return lockStore(false); }

ExportStats userExportStats() {
    auto locked = lockUserExportPresets();
    return locked->stats();
}

void recordExportThroughput(uint64_t workPixels, double wallSeconds) {
    if (workPixels == 0 || !(wallSeconds > 0.0)) return;
    auto locked = lockStore(true);
    if (locked->loadStatus() == PresetLoadStatus::LoadFailed) return;
    locked->recordThroughput(static_cast<double>(workPixels) / wallSeconds);
    (void)locked->save();
}

void recordExportSize(std::string const& key, uint64_t actualVideoBytes, uint64_t estimatedMidpointBytes) {
    if (actualVideoBytes == 0 || estimatedMidpointBytes == 0) return;
    auto locked = lockStore(true);
    if (locked->loadStatus() == PresetLoadStatus::LoadFailed) return;
    locked->recordSize(key, actualVideoBytes, estimatedMidpointBytes);
    (void)locked->save();
}

} // namespace playback::exporting
