#pragma once

#include "playback/ports/AudioFileDecoder.h"
#include "playback/ports/GameAudioGainStage.h"
#include "playback/ports/IPreferencesStore.h"
#include "playback/ports/IReplaySession.h"
#include "playback/ports/ImageCodec.h"
#include "playback/ports/PacketCodec.h"
#include "playback/ports/PcmAudioOutput.h"
#include "playback/ports/PlatformHost.h"
#include "playback/ports/ProcessIdentity.h"
#include "playback/ports/ZipArchive.h"

#include <functional>
#include <memory>

namespace playback {
class Playback;
} // namespace playback

namespace playback::platform {

struct PlatformBundle {
    std::unique_ptr<ports::IPlatformHost>                   host;
    std::unique_ptr<ports::IZipArchive>                     zipArchive;
    std::unique_ptr<ports::IImageCodec>                     imageCodec;
    std::unique_ptr<ports::IAudioFileDecoder>               audioFileDecoder;
    std::unique_ptr<ports::IPreferencesStore>               preferencesStore;
    std::unique_ptr<ports::IProcessIdentity>                processIdentity;
    std::unique_ptr<ports::IPcmAudioOutput>                 pcmAudioOutput;
    std::unique_ptr<ports::IGameAudioGainStage>             gameAudioGainStage;
    std::unique_ptr<ports::IPacketCodec>                    packetCodec;
    std::function<std::unique_ptr<ports::IReplaySession>()> createReplaySession;
};

[[nodiscard]] PlatformBundle createPlatformBundle(Playback& owner);

} // namespace playback::platform
