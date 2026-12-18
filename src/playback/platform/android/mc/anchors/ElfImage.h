#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace playback::platform::android::anchors_detail {

struct RuntimeImage;

#ifndef PLAYBACK_OFFLINE_ELF_LOADER

void locateRuntimeImage(RuntimeImage& img);

#else // PLAYBACK_OFFLINE_ELF_LOADER

struct MappedElfImage {
    std::vector<uint8_t> storage;
    uint8_t*             ptr  = nullptr;
    size_t               size = 0;

    bool allocateAligned(size_t spanSize);
};

[[nodiscard]] bool
loadOfflineElf64(std::string const& elfPath, MappedElfImage& mapped, RuntimeImage& img, std::string& errOut);

#endif // PLAYBACK_OFFLINE_ELF_LOADER

} // namespace playback::platform::android::anchors_detail
