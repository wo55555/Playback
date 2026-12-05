#include "playback/platform/PlatformFactory.h"

#if defined(__ANDROID__)

#include "playback/core/replay/PacketReplaySession.h"
#include "playback/platform/android/AndroidPlatformHost.h"
#include "playback/platform/android/runtime/AndroidGameRuntimePort.h"
#include "playback/platform/android/runtime/AndroidReplayStore.h"
#include "playback/platform/common/LibzipArchive.h"
#include "playback/state/EditorLayoutStore.h"

#include <memory>

namespace playback::platform {

PlatformBundle createPlatformBundle(Playback& owner) {
    PlatformBundle bundle;
    bundle.host                = std::make_unique<android::AndroidPlatformHost>(owner);
    bundle.zipArchive          = std::make_unique<common::LibzipArchive>();
    bundle.createReplaySession = []() {
        static android::AndroidGameRuntimePort sRuntimePort;
        auto session = std::make_unique<core::replay::PacketReplaySession>(sRuntimePort);
        session->setWorldPlatformId(2);
        session->setLegacyReplayLoader(&android::AndroidReplayStore::loadLegacyReplay);
        session->setSaveLayoutPreferencesCallback([]() { state::saveEditorLayoutPreferences(); });
        return session;
    };
    return bundle;
}

} // namespace playback::platform

#endif
