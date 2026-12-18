#pragma once

#include "playback/game/System.h"

namespace playback::game {

struct AudioFormat {
    std::uint32_t sampleRate{48000};
    std::uint16_t channels{2};
};

struct AudioChunk {
    std::uint64_t      sequence{0};
    std::int64_t       timestampNs{0};
    AudioFormat        format{};
    std::vector<float> interleavedPcm;
};

struct AudioReceipt {
    Ticket        ticket{};
    TaskOutcome   outcome{TaskOutcome::Executed};
    std::uint64_t framesDelivered{0};
    Error         error{};
};

struct AudioListenerData {
    float x{0.0f};
    float y{0.0f};
    float z{0.0f};
    bool  valid{false};
    bool  followingRecorder{false};
};

struct MemorySoundPlayRequest {
    std::string               soundName;
    std::uint64_t             contentHash{0};
    bool                      is3D{false};
    float                     minDistance{0.0f};
    float                     maxDistance{0.0f};
    float                     volume{1.0f};
    float                     pitch{1.0f};
    bool                      useLegacyMaxDistance{false};
    bool                      isTTS{false};
    std::vector<std::uint8_t> bytes;
};

namespace audio {

[[nodiscard]] Status setListener(Context&, const AudioListenerData& listener);
[[nodiscard]] Status playMemorySound(Context&, const MemorySoundPlayRequest& request);
[[nodiscard]] Status clearMemorySoundCache(Context&);

// Audio control thread except thread-safe pending counts. The capture worker transfers owned
// chunks in sequence with steady timestamps. Stop closes production idempotently. After the last
// chunk callback returns, deliver one control-thread receipt per ticket, even on failure or shutdown.
[[nodiscard]] Result<Ticket>
startCapture(Context&, std::function<void(AudioChunk)> onChunk, std::function<void(AudioReceipt)> completion);
[[nodiscard]] Status stopCapture(Context&);
// Gain must be finite and nonnegative. Flush restores the gain saved before the first override.
[[nodiscard]] Status      setMasterGain(Context&, float linearGain);
[[nodiscard]] Status      flushGainRelease(Context&);
[[nodiscard]] std::size_t pendingReceiptCount(Context&);
// Drain outside callbacks after stop. Release only after gain restoration and all receipts settle.
[[nodiscard]] Status drainReceipts(Context&);
[[nodiscard]] Status releaseAudioResources(Context&);

} // namespace audio
} // namespace playback::game
