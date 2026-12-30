#include "playback/core/replay/PreviewFramePolicy.h"
#include "playback/platform/android/mc/Context.h"
#include "playback/platform/android/renderer/AndroidEglOverlay.h"
#include <algorithm>

namespace playback::game {
namespace {
using Overlay = platform::android::AndroidEglOverlay;
Error busy() { return failure(ErrorCode::Busy, "renderSample", "Render work in flight"); }
Error invalid(char const* name) { return failure(ErrorCode::InvalidArgument, name, "Invalid render request"); }
Error cancelled() { return failure(ErrorCode::Cancelled, "requestFrameCapture", "Capture cancelled"); }
void  convert(FrameCaptureReceipt& r, FrameCaptureRequest const& q) {
    r.frameIndex     = q.frameIndex;
    r.ptsNumerator   = q.ptsNumerator;
    r.ptsDenominator = q.ptsDenominator;
    if (r.error.code != ErrorCode::None) {
        r.rgbaBytes.clear();
        return;
    }
    auto w = q.targetWidth ? q.targetWidth : r.width, h = q.targetHeight ? q.targetHeight : r.height;
    if (!w || !h || w > r.width || h > r.height || r.width > core::replay::kMaxRenderFrameDimension
        || r.height > core::replay::kMaxRenderFrameDimension
        || r.rgbaBytes.size() != size_t(r.width) * r.height * 4) {
        r.error = invalid("requestFrameCapture");
        r.rgbaBytes.clear();
        return;
    }
    if (q.alphaKey) {
        core::replay::applyChromaKeyRgba(r.rgbaBytes, *q.alphaKey);
        r.alphaKeyed = true;
    }
    if (w == r.width && h == r.height) return;
    if (!core::replay::boxDownsampleRgba(r.rgbaBytes, r.width, r.height, w, h, r.rgbaBytes)) {
        r.error = failure(ErrorCode::Failed, "requestFrameCapture", "Pixel conversion failed");
        r.rgbaBytes.clear();
        return;
    }
    r.width  = w;
    r.height = h;
}
void finishCapture(Context& c, Ticket id, FrameCaptureReceipt r) {
    CaptureWork work;
    {
        std::lock_guard lock(c.mutex);
        auto            node = c.captures.extract(id.sequence);
        if (!node) return;
        work = std::move(node.mapped());
        ++c.renderCallbacks;
    }
    r.ticket = id;
    if (work.guard != currentGuard(c))
        r.error = failure(ErrorCode::StaleSession, "requestFrameCapture", "World changed");
    try {
        convert(r, work.request);
    } catch (...) {
        r.error = failure(ErrorCode::Failed, "requestFrameCapture", "Pixel conversion failed");
        r.rgbaBytes.clear();
    }
    try {
        work.done(std::move(r));
    } catch (...) {}
    std::lock_guard lock(c.mutex);
    --c.renderCallbacks;
}
void cancelCaptures(Context& c, bool all) {
    std::vector<Ticket> ids;
    {
        std::lock_guard lock(c.mutex);
        for (auto const& [seq, w] : c.captures)
            if (all || w.request.purpose == CapturePurpose::Export) ids.push_back({c.generation, seq});
    }
    for (auto id : ids) {
        FrameCaptureReceipt r;
        r.error = cancelled();
        finishCapture(c, id, std::move(r));
    }
}
} // namespace
void completeNativeScene(Context& c) {
    std::optional<RenderWork> step;
    std::optional<Ticket>     capture;
    uint64_t                  frame{};
    uint32_t                  renderWidth{}, renderHeight{};
    uint32_t                  targetWidth{}, targetHeight{};
    Error                     stepError{};
    auto&                     rt = runtime();
    {
        std::lock_guard lock(c.mutex);
        step = std::exchange(c.step, {});
        if (step) {
            ++c.renderCallbacks;
            // Android advances time synchronously before publishing c.step. This native
            // scene callback is its completion signal; there is no separate clock token.
            if (!c.offline || step->id.generation != c.generation || c.renderGuard != currentGuard(c))
                stepError = failure(ErrorCode::StaleSession, "renderSample", "World changed");
            else if (!rt.isExportClockHooksInstalled() || rt.isStopping())
                stepError = unavailable("renderSample", "Offline clock inactive");
            else {
                capture      = step->sample.capture;
                renderWidth  = c.offline->width * c.offline->sampleCount;
                renderHeight = c.offline->height * c.offline->sampleCount;
            }
        }
        if (auto const selected = core::replay::selectReplayCaptureSequence(
                capture ? std::optional<uint64_t>(capture->sequence) : std::nullopt,
                c.captures,
                [](CaptureWork const& work) {
                    return work.request.purpose == CapturePurpose::Thumbnail && !work.submitted;
                }
            )) {
            if (!capture) capture = Ticket{c.generation, *selected};
        }
        if (capture) {
            auto it = c.captures.find(capture->sequence);
            if (it == c.captures.end() || it->second.submitted) capture.reset();
            else {
                it->second.submitted = true;
                auto const& request  = it->second.request;
                frame                = request.frameIndex;
                if (core::replay::canUseDirectThumbnailScale(
                        request.purpose == CapturePurpose::Thumbnail,
                        request.alphaKey,
                        request.targetWidth,
                        request.targetHeight
                    )) {
                    targetWidth  = request.targetWidth;
                    targetHeight = request.targetHeight;
                }
            }
        }
    }
    bool submitted = true;
    if (capture) {
        // Both purposes use the pre-UI EGL readback. It is armed only by the native scene hook.
        bool const exporting = step && step->sample.capture == capture;
        submitted = Overlay::instance().requestThumbnailRgba(
            frame,
            [&c, id = *capture, exporting, renderWidth, renderHeight](FrameCaptureReceipt r) {
                if (exporting && renderWidth && r.error.code == ErrorCode::None
                    && (r.width != renderWidth || r.height != renderHeight))
                    r.error = failure(ErrorCode::Failed, "requestFrameCapture", "Unexpected export framebuffer size");
                finishCapture(c, id, std::move(r));
            },
            targetWidth,
            targetHeight
        );
        if (!submitted) {
            std::lock_guard lock(c.mutex);
            if (auto it = c.captures.find(capture->sequence); it != c.captures.end()) it->second.submitted = false;
        }
    }
    if (!step) return;
    rt.finishOfflineRenderTime();
    RenderReceipt receipt;
    receipt.ticket            = step->id;
    receipt.frameIndex        = step->sample.frameIndex;
    receipt.error             = std::move(stepError);
    receipt.clockApplied      = receipt.error.code == ErrorCode::None;
    receipt.sceneSubmitted    = receipt.clockApplied
                             && (!step->sample.capture || (capture == step->sample.capture && submitted));
    auto const transition     = rt.readDimensionTransitionSnapshot();
    // Android exposes a single transition screen for loading and progress.
    receipt.uiStable = core::replay::isRenderUiStable({
        .clockApplied          = receipt.clockApplied,
        .inWorldNoMenu         = transition.readyToRender && transition.playerAvailable && transition.clientAvailable,
        .noLoadingScreen       = !transition.loadingScreenVisible,
        .noProgressScreen      = !transition.loadingScreenVisible,
        .noWorldProgressScreen = !transition.loadingScreenVisible,
        .noPendingAck          = !transition.waitingForAck,
    });
    receipt.renderSizeChanged = renderWidth && rt.isExportRenderSizeActive();
    auto metrics              = render::surfaceMetrics(c);
    if (auto e = errorOf(metrics)) {
        if (receipt.error.code == ErrorCode::None) receipt.error = *e;
    } else {
        receipt.surface = std::get<0>(metrics);
        if (receipt.renderSizeChanged) {
            receipt.surface.width  = renderWidth;
            receipt.surface.height = renderHeight;
        }
    }
    if (receipt.clockApplied && rt.isRenderChunkHooksInstalled()) {
        // Android exposes completed rebuilds only; the exporter tracks progress between samples.
        receipt.chunks = ChunkSettleSample{.progressCounter = rt.renderChunkRebuildCount()};
    }
    try {
        step->done(std::move(receipt));
    } catch (...) {}
    std::lock_guard lock(c.mutex);
    --c.renderCallbacks;
}
namespace render {
namespace {
core::replay::OfflineRenderSpec offlineSpec(OfflineRenderSettings const& settings) {
    return {settings.width, settings.height, settings.capacity, settings.sampleCount};
}

class AndroidRenderDriver final : public game::IRenderCap {
    Context& mContext;
    // EGL readbacks are per-frame. Keep the first export's key (including no key) under mContext.mutex.
    core::replay::ReplayCaptureKey mExportKey{};
    bool                           mEnding{};

public:
    explicit AndroidRenderDriver(Context& c) noexcept : mContext(c) {}
    Result<SurfaceMetrics> surfaceMetrics() override;
    Result<Ticket> requestFrameCapture(
        WorldGuard, FrameCaptureRequest const&, std::function<void(FrameCaptureReceipt)>
    ) override;
    Status beginOfflineRender(WorldGuard, OfflineRenderSettings const&) override;
    Result<Ticket> renderSample(WorldGuard, RenderSample const&, std::function<void(RenderReceipt)>) override;
    Status endOfflineRender() override;
    Status releaseRenderResources() override;
};

Result<SurfaceMetrics> AndroidRenderDriver::surfaceMetrics() {
    auto& overlay = Overlay::instance();
    auto  w = overlay.surfaceWidth(), h = overlay.surfaceHeight();
    if (!overlay.isEglReady() || w <= 0 || h <= 0) return unavailable("surfaceMetrics", "EGL surface lost");
    return SurfaceMetrics{uint32_t(w), uint32_t(h), std::max(1.f, runtime().gameGuiScale())};
}
Result<Ticket> AndroidRenderDriver::requestFrameCapture(
    WorldGuard                               g,
    FrameCaptureRequest const&               q,
    std::function<void(FrameCaptureReceipt)> done
) {
    auto& c = mContext;
    core::replay::FrameCaptureSpec const spec{
        .isExport       = q.purpose == CapturePurpose::Export,
        .hasCallback    = bool(done),
        .targetWidth    = q.targetWidth,
        .targetHeight   = q.targetHeight,
        .ptsDenominator = q.ptsDenominator,
        .alphaKey       = q.alphaKey,
        .purposeValid   = q.purpose == CapturePurpose::Thumbnail || q.purpose == CapturePurpose::Export,
    };
    if (core::replay::validateFrameCaptureSpec(spec, {}, {}, false) != core::replay::RenderValidationResult::Ok)
        return invalid("requestFrameCapture");
    if (&c != &activeContext() || !g.sessionId || g != currentGuard(c))
        return failure(ErrorCode::StaleSession, "requestFrameCapture", "Invalid session");
    if (!isOk(surfaceMetrics()) || !runtime().isExportClockHooksInstalled()) return unavailable("requestFrameCapture");
    std::lock_guard lock(c.mutex);
    if (mEnding) return busy();
    std::optional<core::replay::OfflineRenderSpec> activeOffline;
    if (c.offline) activeOffline = offlineSpec(*c.offline);
    if (spec.isExport && (!activeOffline || c.renderGuard != g))
        return unavailable("requestFrameCapture", "Offline session inactive");
    auto const isExportWork = [](CaptureWork const& work) {
        return work.request.purpose == CapturePurpose::Export;
    };
    auto const frameIndexOf = [](CaptureWork const& work) { return work.request.frameIndex; };
    core::replay::ReplayCaptureQueueFacts facts{};
    facts.exportOpen = mExportKey.locked;
    facts.ending     = mEnding;
    for (auto const& [_, work] : c.captures) {
        if (isExportWork(work)) ++facts.exportCount;
        else facts.thumbnailPending = true;
    }
    if (spec.isExport) {
        facts.duplicateExportFrame = core::replay::hasDuplicateExportFrameIndex(
            c.captures, q.frameIndex, isExportWork, frameIndexOf
        );
    }
    auto const admission = core::replay::planReplayCaptureAdmission(spec, activeOffline, facts);
    if (admission.busy) return busy();
    if (spec.isExport) {
        auto const result = core::replay::validateFrameCaptureSpec(
            spec, activeOffline, mExportKey.value, mExportKey.locked
        );
        if (result != core::replay::RenderValidationResult::Ok) return invalid("requestFrameCapture");
    }
    auto request         = q;
    request.targetWidth  = admission.width;
    request.targetHeight = admission.height;
    auto id              = c.ticket();
    c.captures.emplace(id.sequence, CaptureWork{g, request, std::move(done)});
    if (admission.lockKey) core::replay::commitReplayCaptureKey(mExportKey, spec);
    return id;
}
Status AndroidRenderDriver::beginOfflineRender(WorldGuard g, OfflineRenderSettings const& settings) {
    auto& c = mContext;
    return onGameThread(c, "beginOfflineRender", g, [&](Runtime& rt) -> Status {
        if (!core::replay::validateOfflineRenderSpec(offlineSpec(settings))) return invalid("beginOfflineRender");
        auto const renderWidth  = uint64_t(settings.width) * settings.sampleCount;
        auto const renderHeight = uint64_t(settings.height) * settings.sampleCount;
        if (&c != &activeContext() || !isOk(surfaceMetrics())) return unavailable("beginOfflineRender");
        {
            std::lock_guard lock(c.mutex);
            if (c.offline || mEnding || c.renderCallbacks) return busy();
        }
        bool install = !rt.isExportClockHooksInstalled();
        if (install && !rt.setExportClockHooksEnabled(true)) return unavailable("exportClock");
        if (!rt.isOfflineRenderClockAvailable()
             || (renderWidth && !rt.configureExportRenderSize(uint32_t(renderWidth), uint32_t(renderHeight)))) {
            rt.restoreExportRenderSize();
            if (install) rt.setExportClockHooksEnabled(false);
            return unavailable("beginOfflineRender", "Clock or render size unavailable");
        }
        rt.beginOfflineRenderTime();
        rt.setExportThrottlingDisabled(settings.disableThrottling);
        rt.applyExportEcoMode(settings.ecoMode);
        std::lock_guard lock(c.mutex);
        c.offline      = settings;
        c.renderGuard  = g;
        c.firstFrame   = true;
        c.restoreClock = install;
        return okStatus();
    });
}
Result<Ticket> AndroidRenderDriver::renderSample(
    WorldGuard g, RenderSample const& sample, std::function<void(RenderReceipt)> done
) {
    auto& c = mContext;
    return onGameThread<Ticket>(c, "renderSample", g, [&](Runtime& rt) -> Result<Ticket> {
        core::replay::RenderSampleSpec const spec{
            .hasCallback     = bool(done),
            .replayTimeValid = sample.replayTime.isValid(),
            .clientTimeValid = sample.clientTime.isValid(),
            .hasCapture      = sample.capture.has_value(),
            .passValid       = sample.pass <= RenderPass::Capture,
            .passIsCapture   = sample.pass == RenderPass::Capture,
            .deltaTicks      = sample.deltaTicks,
            .wholeTicks      = sample.wholeTicks,
        };
        if (!core::replay::validateRenderSampleSpec(spec)) return invalid("renderSample");
        if (!isOk(surfaceMetrics()) || !rt.isExportClockHooksInstalled()) return unavailable("renderSample");
        std::unique_lock lock(c.mutex);
        auto validate = [&]() -> std::optional<Error> {
            if (!c.offline || c.renderGuard != g) return unavailable("renderSample");
            if (c.step || mEnding) return busy();
            if (!sample.capture) return {};
            auto it = c.captures.find(sample.capture->sequence);
            if (sample.capture->generation != c.generation || it == c.captures.end() || it->second.guard != g
                || it->second.request.purpose != CapturePurpose::Export
                || it->second.request.frameIndex != sample.frameIndex || it->second.submitted)
                return invalid("renderSample");
            return {};
        };
        if (auto error = validate()) return *error;
        if (sample.forceFinishDimensionLoading) {
            // Sending an ACK can re-enter packet callbacks. Never hold the render mutex across it.
            lock.unlock();
            auto const transition = rt.readDimensionTransitionSnapshot();
            if (!rt.anchors().hasDimensionTransitionScreenHooks() || rt.anchors().dimensionWaitComponentStride <= 0)
                return unavailable("renderSample", "Dimension loading state unavailable");
            if (transition.localDimensionId != g.dimensionId || !transition.playerAvailable || !transition.clientAvailable)
                return busy();
            if (transition.waitingForAck) {
                if (!rt.anchors().hasDimensionAckHooks()) return unavailable("renderSample", "Dimension ACK unavailable");
                if (!rt.sendDimensionChangeAck()) return failure(ErrorCode::Failed, "renderSample", "Dimension ACK failed");
            }
            // Keep rendering warmup frames while the native loader and chunk rebuilds settle.
            if (currentGuard(c) != g) return failure(ErrorCode::StaleSession, "renderSample", "World changed");
            lock.lock();
            if (auto error = validate()) return *error;
        }
        using Kind = exporting::OfflineRenderClockKind;
        auto kind  = sample.pass == RenderPass::Capture     ? Kind::Capture
                   : sample.pass == RenderPass::ExtraRender ? Kind::ExtraRender
                                                            : Kind::Warmup;
        // Android has no chunk fade override. Leave fades under engine control during warmup and capture.
        rt.advanceOfflineRenderTime(kind, sample.deltaTicks, std::exchange(c.firstFrame, false));
        auto id = c.ticket();
        c.step.emplace(RenderWork{id, sample, std::move(done)});
        return id;
    });
}
Status AndroidRenderDriver::endOfflineRender() {
    auto& c = mContext;
    std::optional<RenderWork> step;
    bool                      restore{};
    {
        std::lock_guard lock(c.mutex);
        if (c.renderCallbacks || mEnding) return busy();
        if (!c.offline) return okStatus();
        mEnding = true;
        c.offline.reset();
        mExportKey = {};
        step    = std::exchange(c.step, {});
        restore = c.restoreClock;
    }
    struct EndingGuard {
        Context& ctx;
        bool&    ending;
        ~EndingGuard() {
            std::lock_guard lock(ctx.mutex);
            ending = false;
        }
    } endingGuard{c, mEnding};
    auto& rt = runtime();
    if (step) rt.finishOfflineRenderTime();
    rt.endOfflineRenderTime();
    rt.restoreExportRenderSize();
    rt.setExportThrottlingDisabled(false);
    if (rt.isOnGameThread()) {
        rt.applyExportEcoMode(false);
    } else {
        rt.enqueueGameThreadCallback([] { runtime().applyExportEcoMode(false); });
    }
    if (restore) rt.setExportClockHooksEnabled(false);
    if (step) {
        RenderReceipt r;
        r.ticket     = step->id;
        r.frameIndex = step->sample.frameIndex;
        r.error      = cancelled();
        try {
            step->done(std::move(r));
        } catch (...) {}
    }
    cancelCaptures(c, false);
    std::lock_guard lock(c.mutex);
    if (c.renderCallbacks) return busy();
    return okStatus();
}
Status AndroidRenderDriver::releaseRenderResources() {
    auto& c = mContext;
    auto status = endOfflineRender();
    if (!isOk(status)) return status;
    {
        std::lock_guard lock(c.mutex);
        if (c.renderCallbacks || mEnding) return busy();
        mEnding = true;
    }
    {
        struct EndingGuard {
            Context& ctx;
            bool&    ending;
            ~EndingGuard() {
                std::lock_guard lock(ctx.mutex);
                ending = false;
            }
        } endingGuard{c, mEnding};
        cancelCaptures(c, true);
    }
    {
        std::lock_guard lock(c.mutex);
        if (c.renderCallbacks) return busy();
    }
    if (c.ownsSceneHook) {
        if (!runtime().setExportClockHooksEnabled(false)) return busy();
        c.ownsSceneHook = false;
    }
    return okStatus();
}
} // namespace
} // namespace render
} // namespace playback::game

namespace playback::platform::android::drivers {
std::unique_ptr<game::IRenderCap> makeRenderDriver(game::Context& c) {
    return std::make_unique<game::render::AndroidRenderDriver>(c);
}
} // namespace playback::platform::android::drivers
