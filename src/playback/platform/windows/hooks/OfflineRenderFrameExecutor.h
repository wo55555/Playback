#pragma once

#include "playback/exporting/IOfflineRenderFrameExecutor.h"

#include <cstdint>
#include <optional>
#include <string>

namespace playback::ports {
class IReplaySession;
}

namespace playback::visuals {
class IExportFrameCapture;
}

namespace playback::exporting {

class OfflineRenderFrameExecutor final : public IOfflineRenderFrameExecutor {
public:
    OfflineRenderFrameExecutor(ports::IReplaySession& replay, visuals::IExportFrameCapture& capture);
    ~OfflineRenderFrameExecutor();

    OfflineRenderFrameExecutor()                                             = delete;
    OfflineRenderFrameExecutor(OfflineRenderFrameExecutor const&)            = delete;
    OfflineRenderFrameExecutor& operator=(OfflineRenderFrameExecutor const&) = delete;

    [[nodiscard]] bool open(
        ExportSettings const&                        settings,
        state::editing::model::EditorStateExt const& project,
        std::optional<std::string>                   cameraFallback = std::nullopt
    ) override;
    void close() override;

    [[nodiscard]] OfflineRenderFrameExecutionResult
    executeSample(ExportFramePlan const& frame, OfflineRenderClockToken clockToken) override;
    [[nodiscard]] OfflineRenderFrameExecutionResult executeWarmup(OfflineRenderClockToken clockToken) override;
    void                                            completeWarmup() override;
    void                                            completeSample(visuals::FrameTicket const& ticket) override;
    void                                            pollCapture() override;
    [[nodiscard]] uint32_t                          extraRenders() const override;

    [[nodiscard]] OfflineRenderFrameExecutorStatus status() const override;
    [[nodiscard]] bool                             isUiStable() const override;
    bool                                           forceFinishDimensionLoading() const override;

private:
    [[nodiscard]] bool configureRenderSize(ExportSettings const& settings);
    void               restoreRenderSize();
    [[nodiscard]] bool configureClientThrottling();
    void               restoreClientThrottling();
    [[nodiscard]] bool prepareNativeRender();
    void               fail(std::string message);

    ports::IReplaySession&              mReplay;
    visuals::IExportFrameCapture&       mCapture;
    std::optional<visuals::FrameTicket> mPendingTicket;
    uint32_t                            mRestoreRenderWidth{};
    uint32_t                            mRestoreRenderHeight{};
    uint32_t                            mRestoreUiWidth{};
    uint32_t                            mRestoreUiHeight{};
    uint32_t                            mRenderWidth{};
    uint32_t                            mRenderHeight{};
    float                               mRestoreGuiScale{};
    float                               mRestoreViewportWidth{};
    float                               mRestoreViewportHeight{};
    float                               mRestoreViewportOffsetX{};
    float                               mRestoreViewportOffsetY{};
    float                               mRestoreViewportMinDepth{};
    float                               mRestoreViewportMaxDepth{};
    int                                 mRestoreThrottleThreshold{};
    float                               mRestoreThrottleScalar{};
    bool                                mOpen{};
    bool                                mRenderSizeChanged{};
    bool                                mUiStable{};
    bool                                mRestoreLowFrequencyUiRender{};
    bool                                mRestoreThrottleEnabled{};
    bool                                mClientThrottlingConfigured{};
    bool                                mSampleRenderInvoked{};
    bool                                mWarmupRenderInvoked{};
    uint32_t                            mExtraRenders{};
    std::string                         mMessage;
};

} // namespace playback::exporting
