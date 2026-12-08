#pragma once

#include <string>
#include <string_view>

namespace playback::ports {

class IRecordingSession {
public:
    virtual ~IRecordingSession() = default;
    [[nodiscard]] virtual bool        isReplayMode() const                        = 0;
    [[nodiscard]] virtual bool        isActive() const                            = 0;
    [[nodiscard]] virtual bool        hasPendingRecording() const                 = 0;
    [[nodiscard]] virtual std::string pendingRecordingName() const                = 0;
    virtual bool                      savePendingRecording(std::string_view name) = 0;
    virtual void                      discard()                                   = 0;
    virtual void                      discardPendingRecording()                   = 0;
};

} // namespace playback::ports
