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

class Level;

namespace playback {
class Playback;
namespace ports {
class IRecordingSession;
}
namespace visuals {
class ReplayThumbnailCaptureProvider;
}
} // namespace playback

namespace playback::platform {

class IRecordingHost {
public:
    virtual ~IRecordingHost() = default;

    [[nodiscard]] virtual bool hookNetwork(bool enable)                                                       = 0;
    virtual void               onLevelStartJoin()                                                             = 0;
    virtual void               onLevelJoined(Level& level)                                                    = 0;
    virtual void               onLevelExit()                                                                  = 0;
    virtual void               attachForEnable(std::function<bool()> isReplayModeProvider)                    = 0;
    virtual void               prepareForDisable()                                                            = 0;
    virtual void               setThumbnailCaptureProvider(visuals::ReplayThumbnailCaptureProvider* provider) = 0;
    [[nodiscard]] virtual ports::IRecordingSession* recordingSession() noexcept                               = 0;
};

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
    std::unique_ptr<IRecordingHost>                         recordingHost;
};

[[nodiscard]] PlatformBundle createPlatformBundle(Playback& owner);

} // namespace playback::platform
