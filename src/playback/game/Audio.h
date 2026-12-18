#pragma once
#include "playback/game/System.h"

namespace playback::game {
struct AudioFormat { std::uint32_t sampleRate{48000}; std::uint16_t channels{2}; };
struct AudioChunk {
    std::uint64_t sequence{};
    std::int64_t timestampNs{};
    AudioFormat format{};
    std::vector<float> interleavedPcm;
};
struct AudioReceipt {
    Ticket ticket{};
    TaskOutcome outcome{TaskOutcome::Executed};
    std::uint64_t framesDelivered{};
    Error error{};
};
struct AudioListenerData { float x{}, y{}, z{}; bool valid{}, followingRecorder{}; };
struct MemorySoundPlayRequest {
    std::string soundName;
    std::uint64_t contentHash{};
    bool is3D{};
    float minDistance{}, maxDistance{}, volume{1.f}, pitch{1.f};
    bool useLegacyMaxDistance{}, isTTS{};
    std::vector<std::uint8_t> bytes;
};
namespace audio {
[[nodiscard]] Status setListener(Context&, AudioListenerData const&);
[[nodiscard]] Status playMemorySound(Context&, MemorySoundPlayRequest const&);
[[nodiscard]] Result<Ticket> startCapture(Context&, std::function<void(AudioChunk)> onChunk,
                                         std::function<void(AudioReceipt)> completion);
[[nodiscard]] Status stopCapture(Context&);
[[nodiscard]] Status setMasterGain(Context&, std::optional<float> linearGain);
[[nodiscard]] Status drainReceipts(Context&);
[[nodiscard]] Status releaseAudioResources(Context&);
}
}
