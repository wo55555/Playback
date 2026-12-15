#include "playback/platform/PlatformFactory.h"

#if defined(_WIN32)

#include "playback/platform/io/LibzipArchive.h"
#include "playback/platform/windows/WindowsFfmpegRuntime.h"
#include "playback/platform/windows/WindowsFmodGainStage.h"
#include "playback/platform/windows/WindowsNativePacketCodec.h"
#include "playback/platform/windows/WindowsPlatformHost.h"
#include "playback/platform/windows/WindowsProcessIdentity.h"
#include "playback/platform/windows/WindowsReplaySessionAdapter.h"
#include "playback/platform/windows/WindowsWaveOutAudioOutput.h"

#include <memory>

namespace playback::platform {

PlatformBundle createPlatformBundle(Playback& owner) {
    PlatformBundle bundle;
    bundle.host                = std::make_unique<windows::WindowsPlatformHost>(owner);
    windows::preloadBundledFfmpegDlls(bundle.host->modDir());
    bundle.zipArchive          = std::make_unique<io::LibzipArchive>();
    bundle.processIdentity     = std::make_unique<windows::WindowsProcessIdentity>();
    bundle.pcmAudioOutput      = std::make_unique<windows::WindowsWaveOutAudioOutput>();
    bundle.gameAudioGainStage  = std::make_unique<windows::WindowsFmodGainStage>();
    bundle.packetCodec         = std::make_unique<windows::WindowsNativePacketCodec>();
    bundle.createReplaySession = []() -> std::unique_ptr<ports::IReplaySession> {
        return std::make_unique<windows::WindowsReplaySessionAdapter>();
    };
    return bundle;
}

} // namespace playback::platform

#endif
