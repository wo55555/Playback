#include "playback/ports/IPreferencesStore.h"

#include <atomic>

namespace playback::ports {

namespace {

std::atomic<IPreferencesStore*> gPreferencesStore{nullptr};

} // namespace

void setPreferencesStore(IPreferencesStore* store) noexcept {
    gPreferencesStore.store(store, std::memory_order_release);
}

bool hasPreferencesStore() noexcept { return gPreferencesStore.load(std::memory_order_acquire) != nullptr; }

IPreferencesStore* tryPreferencesStore() noexcept { return gPreferencesStore.load(std::memory_order_acquire); }

} // namespace playback::ports
