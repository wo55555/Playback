#include "playback/exporting/ExportPresets.h"

#include "playback/ports/PlatformHost.h"

#include <mutex>

namespace playback::exporting {

namespace {

std::mutex gStoreMutex;

ExportPresetStore& unlockedUserExportPresets() {
    static ExportPresetStore store = [] {
        auto const configDir = ports::platformHost().configDir();
        auto const path = configDir.empty() ? ExportPresetStore::defaultPath() : (configDir / "export-presets.json");
        ExportPresetStore loaded(path, [](std::string const& message) { ports::logWarn("{}", message); });
        (void)loaded.load();
        return loaded;
    }();
    return store;
}

} // namespace

LockedUserExportPresets lockUserExportPresets() {
    std::unique_lock lock(gStoreMutex);
    return LockedUserExportPresets(unlockedUserExportPresets(), std::move(lock));
}

ExportStats userExportStats() {
    auto locked = lockUserExportPresets();
    return locked->stats();
}

void recordExportThroughput(uint64_t workPixels, double wallSeconds) {
    if (workPixels == 0 || !(wallSeconds > 0.0)) return;
    auto locked = lockUserExportPresets();
    locked->recordThroughput(static_cast<double>(workPixels) / wallSeconds);
    (void)locked->save();
}

void recordExportSize(std::string const& key, uint64_t actualVideoBytes, uint64_t estimatedMidpointBytes) {
    if (actualVideoBytes == 0 || estimatedMidpointBytes == 0) return;
    auto locked = lockUserExportPresets();
    locked->recordSize(key, actualVideoBytes, estimatedMidpointBytes);
    (void)locked->save();
}

} // namespace playback::exporting
