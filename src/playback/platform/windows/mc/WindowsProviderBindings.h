#pragma once

#include "playback/game/Client.h"
#include "playback/game/Render.h"
#include "playback/ports/IGameRuntime.h"
#include "playback/ports/NativeRecordingPorts.h"
#include "playback/ports/NativeReplayPorts.h"

namespace playback::platform::windows::mc {

// Borrowed from the recording host. Stop producers and drain both queues before detaching
// on the game thread. Keep the sources alive through callback quiescence.
struct WindowsRecordingBindings {
    ports::IGameRuntime*                       runtime{};
    ports::NativeRecordingPorts                recordingPorts{};
    std::function<void(std::function<void()>)> enqueueGameThread{};
    std::function<bool()>                      isOnGameThread{};
    // The frame index identifies the recording session. False rejects without a receipt.
    std::function<bool(std::uint64_t, std::function<void(game::FrameCaptureReceipt)>)> requestThumbnailCapture{};
    std::function<std::int32_t()>                                                      protocolVersion{};
    std::function<bool()>                                                              networkReady{};
    std::function<bool()>                                                              hasThumbnailCapture{};
};

void attachWindowsBindings(game::Context&, WindowsRecordingBindings);
void detachWindowsBindings(game::Context&);

// Borrowed from the replay host. Quiesce producers before detaching on the game thread.
struct WindowsReplayBindings {
    ports::IGameRuntime*                       runtime{nullptr};
    ports::NativeReplayPorts                   replayPorts{};
    std::function<void(std::function<void()>)> enqueueGameThread;
    std::function<bool()>                      isOnGameThread;
};

void attachWindowsReplayBindings(game::Context&, WindowsReplayBindings);
void detachWindowsReplayBindings(game::Context&);

// Called by the existing event sources. The caller owns all views until dispatch returns.
void dispatchClientTick(game::Context&, const game::TickSample&);
void dispatchClientUpdate(game::Context&, const game::ClientUpdateSample&);
void dispatchPacket(game::Context&, const game::PacketView&);
void dispatchSessionChanged(game::Context&, const game::SessionState&);
void dispatchDimensionTransitionPending(game::Context&, std::int32_t);
void dispatchLocalViewFrame(game::Context&, float);
void dispatchMemorySound(game::Context&, const game::MemorySoundEvent&);
void pumpPendingGameTasks(game::Context&);

} // namespace playback::platform::windows::mc
