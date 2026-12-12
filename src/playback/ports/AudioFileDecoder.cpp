#include "playback/ports/AudioFileDecoder.h"

#include <atomic>

namespace playback::ports {

namespace {

class NullAudioFileDecoder final : public IAudioFileDecoder {
public:
    [[nodiscard]] std::optional<std::string>
    decodeFile(std::filesystem::path const&, DecodedPcmStream&, uint64_t) const override {
        return std::string("Platform audio decoder unavailable");
    }
};

std::atomic<IAudioFileDecoder*> gAudioFileDecoder{nullptr};

} // namespace

void setAudioFileDecoder(IAudioFileDecoder* decoder) noexcept {
    gAudioFileDecoder.store(decoder, std::memory_order_release);
}

bool hasAudioFileDecoder() noexcept { return gAudioFileDecoder.load(std::memory_order_acquire) != nullptr; }

IAudioFileDecoder* tryAudioFileDecoder() noexcept { return gAudioFileDecoder.load(std::memory_order_acquire); }

IAudioFileDecoder& audioFileDecoder() noexcept {
    if (auto* decoder = gAudioFileDecoder.load(std::memory_order_acquire)) {
        return *decoder;
    }
    static NullAudioFileDecoder fallback;
    return fallback;
}

} // namespace playback::ports
