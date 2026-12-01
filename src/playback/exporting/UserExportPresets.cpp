#include "playback/exporting/ExportPresets.h"

#include "playback/Playback.h"

#include <mutex>

namespace playback::exporting {

namespace {

std::mutex gStoreMutex;

} // namespace

ExportPresetStore& userExportPresets() {
    static ExportPresetStore store = [] {
        ExportPresetStore loaded(ExportPresetStore::defaultPath(), [](std::string const& message) {
            Playback::getInstance().getSelf().getLogger().warn("{}", message);
        });
        (void)loaded.load();
        return loaded;
    }();
    return store;
}

void recordExportThroughput(uint64_t workPixels, double wallSeconds) {
    if (workPixels == 0 || !(wallSeconds > 0.0)) return;
    std::scoped_lock lock(gStoreMutex);
    auto&            store = userExportPresets();
    store.recordThroughput(static_cast<double>(workPixels) / wallSeconds);
    (void)store.save();
}

} // namespace playback::exporting
