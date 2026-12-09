#pragma once

#include "ExportTypes.h"
#include "OfflineRenderClockHooks.h"

#include "playback/visuals/FrameCaptureTypes.h"

#include <cstdint>
#include <optional>
#include <string>

namespace playback::exporting {

enum class OfflineRenderFrameExecutionResult : uint8_t { Waiting, Executed, Failed };

struct OfflineRenderFrameExecutorStatus {
    bool        open{};
    bool        renderSizeChanged{};
    bool        uiStable{};
    uint32_t    renderWidth{};
    uint32_t    renderHeight{};
    std::string message;
};

class IOfflineRenderFrameExecutor {
public:
    virtual ~IOfflineRenderFrameExecutor() = default;

    [[nodiscard]] virtual bool open(
        ExportSettings const&                        settings,
        state::editing::model::EditorStateExt const& project,
        std::optional<std::string>                   cameraFallback = std::nullopt
    )                    = 0;
    virtual void close() = 0;

    [[nodiscard]] virtual OfflineRenderFrameExecutionResult
    executeSample(ExportFramePlan const& frame, OfflineRenderClockToken clockToken)                            = 0;
    [[nodiscard]] virtual OfflineRenderFrameExecutionResult executeWarmup(OfflineRenderClockToken clockToken)  = 0;
    virtual void                                            completeWarmup()                                   = 0;
    virtual void                                            completeSample(visuals::FrameTicket const& ticket) = 0;
    virtual void                                            pollCapture()                                      = 0;
    [[nodiscard]] virtual uint32_t                          extraRenders() const                               = 0;

    [[nodiscard]] virtual OfflineRenderFrameExecutorStatus status() const                      = 0;
    [[nodiscard]] virtual bool                             isUiStable() const                  = 0;
    virtual bool                                           forceFinishDimensionLoading() const = 0;
};

} // namespace playback::exporting
