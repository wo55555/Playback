#pragma once

#include "playback/game/Audio.h"
#include "playback/game/Client.h"
#include "playback/game/Render.h"

#include <cstdint>
#include <functional>

namespace playback::platform::android::mc {

struct AndroidProviderCallbacks {
    std::function<std::int32_t()> protocolVersion;
    // The argument is the frame index. Return false only if no receipt will be delivered.
    std::function<bool(std::uint64_t, std::function<void(game::FrameCaptureReceipt)>)> requestThumbnailCapture;
    std::function<bool()>                                                              hasPacketCodec;
    // The default Android bindings share one memory sound cache for this attachment.
    std::function<bool()>                                     hasMemoryAudio{};
    std::function<bool(const game::MemorySoundPlayRequest&)>  playMemorySound{};
    std::function<void()>                                     clearMemorySoundCache{};
    std::function<std::optional<std::int64_t>(std::uint64_t)> resolveActorUniqueId{};
};

void attachAndroidBindings(game::Context&, AndroidProviderCallbacks);
void detachAndroidBindings(game::Context&);

// Forward events from the existing runtime callbacks. Borrowed data expires on return.
// Offline completion requires a synchronously delivered tick.
bool dispatchClientTick(game::Context&, const game::TickSample&);
void dispatchClientUpdate(game::Context&, const game::ClientUpdateSample&);
void dispatchPacket(game::Context&, const game::PacketView&);
void dispatchSessionChanged(game::Context&, const game::SessionState&);
void dispatchMemorySound(game::Context&, const game::MemorySoundEvent&);
void dispatchDimensionTransitionPending(game::Context&, std::int32_t dimensionId);
void dispatchLocalViewFrame(game::Context&, float deltaSeconds);

} // namespace playback::platform::android::mc
