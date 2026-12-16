#pragma once
#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/ports/PacketCodec.h"
#include <optional>
#include <string>
#include <vector>

class LocalPlayer;

namespace playback::platform::windows::recording {

struct SnapshotEntityCaptureResult {
    bool                                        ok{false};
    std::optional<std::string>                  localPlayerPayload;
    std::vector<core::format::SerializedPacket> entityPackets;
    std::string                                 error;
};

[[nodiscard]] SnapshotEntityCaptureResult
captureWorldSnapshotEntities(LocalPlayer& finalPlayer, ports::LocalPlayerRemapSpec const& remapSpec);

} // namespace playback::platform::windows::recording
