#include "playback/platform/windows/mc/Context.h"
#include "mc/client/game/IMinecraftGame.h"
#include "mc/client/gui/GuiData.h"
#include "mc/client/renderer/game/GameRenderer.h"
#include "mc/deps/renderer/ViewportInfo.h"
#include "mc/entity/components/DimensionStateComponent.h"
#include "mc/entity/components/LoadingStateComponent.h"
#include "playback/core/replay/PreviewFramePolicy.h"
#include "playback/exporting/ExportEcoMode.h"
#include "playback/exporting/OfflineRenderTimeHooks.h"
#include "playback/platform/windows/game/compat/EntityCompat.h"
#include "playback/platform/windows/game/compat/RenderCompat.h"
#include "playback/platform/windows/render/ImGuiRenderer.h"
#include "playback/visuals/ReplayWorldEnvHooks.h"
#include <algorithm>

namespace playback::game {
namespace native {
namespace {
using namespace exporting;
template <class F, class T>
void deliver(Context& c, F& f, T value) {
    ++c.renderCallbacks;
    invokeSafe(f, std::move(value));
    --c.renderCallbacks;
}
void finish(Context& c, uint64_t seq, FrameCaptureReceipt receipt) {
    auto node = c.captures.extract(seq);
    if (node.empty()) return;
    auto& cap              = node.mapped();
    auto& r                = cap.request;
    receipt.ticket         = cap.ticket;
    receipt.frameIndex     = r.frameIndex;
    receipt.ptsNumerator   = r.ptsNumerator;
    receipt.ptsDenominator = r.ptsDenominator;
    if (client::sessionState(c).guard != cap.guard) receipt.error = stale("render.requestFrameCapture");
    if (receipt.error.code != ErrorCode::None) receipt.rgbaBytes.clear();
    deliver(c, cap.done, std::move(receipt));
}
void completeStep(Context& c, bool submitted, Error error = {}) {
    if (!c.step) return;
    auto step = std::move(*c.step);
    c.step.reset();
    RenderReceipt receipt;
    receipt.ticket         = step.ticket;
    receipt.frameIndex     = step.sample.frameIndex;
    receipt.clockApplied   = wasOfflineRenderClockSampleApplied(step.clock);
    receipt.sceneSubmitted = submitted && receipt.clockApplied;
    receipt.error          = std::move(error);
    clearOfflineRenderClockSample(step.clock);
    visuals::setExportChunkFadeSkip(false);
    auto const session = client::sessionState(c);
    if (c.renderGuard != session.guard) receipt.error = stale("render.renderSample");
    if (auto ci = clientInstance()) {
        receipt.uiStable = core::replay::isRenderUiStable({
            .clockApplied          = receipt.clockApplied,
            .inWorldNoMenu         = ci->isInWorldAndNotShowingAnyMenuScreens(),
            .noLoadingScreen       = !ci->isShowingLoadingScreen(),
            .noProgressScreen      = !ci->isShowingProgressScreen(),
            .noWorldProgressScreen = !ci->isShowingWorldProgressScreen(),
            .noPendingAck          = !session.waitingForDimensionAck,
        });
        receipt.renderSizeChanged = c.offline && c.offline->width;
        auto m                    = render::surfaceMetrics(c);
        if (auto* surface = std::get_if<SurfaceMetrics>(&m)) receipt.surface = *surface;
        auto stats     = visuals::sampleExportRenderChunkSettle(&*ci, c.renderGuard.dimensionId);
        receipt.chunks = ChunkSettleSample{
            stats.inFlight,
            stats.builtChunks,
            stats.chunkQueueSize,
            stats.terrainChunkQueueSize,
            visuals::getRenderChunkProgressCounter(),
            stats.cullPending
        };
    }
    deliver(c, step.done, std::move(receipt));
}
} // namespace
void sceneComplete(Context& c, bool submitted) {
    if (!c.onOwner()) {
        if (submitted) c.sceneResult.store(1);
        else {
            int empty = -1;
            c.sceneResult.compare_exchange_strong(empty, 0);
        }
        return;
    }
    if (submitted) {
        ++c.frameIndex;
        c.renderedFov.reset();
    }
    if (c.step) completeStep(c, submitted);
    pollFrames(c);
}
void pollFrames(Context& c) {
    if (!c.onOwner() || !c.renderer || c.renderCallbacks) return;
    if (c.thumbnail) {
        std::optional<FrameCaptureReceipt> receipt;
        {
            std::lock_guard l(c.thumbnail->mutex);
            receipt = std::move(c.thumbnail->result);
        }
        if (receipt) {
            c.thumbnail.reset();
            finish(c, receipt->ticket.sequence, std::move(*receipt));
        }
    }
    if (!c.tapOpen || !c.renderer) return;
    while (c.tapOpen) {
        auto frame = c.renderer->collectExportFrame();
        if (!frame) break;
        auto it = std::ranges::find_if(c.captures, [&](auto& kv) {
            auto& cap = kv.second;
            return cap.armed && cap.request.frameIndex == frame->ticket.frameIndex;
        });
        if (it == c.captures.end()) continue;
        FrameCaptureReceipt out;
        out.width      = frame->width;
        out.height     = frame->height;
        out.alphaKeyed = frame->alphaKeyed;
        auto const& request = it->second.request;
        using core::replay::CapturePixelFormat;
        auto const format = frame->pixelFormat == visuals::FramePixelFormat::Bgra8 ? CapturePixelFormat::Bgra8
                                                                                  : CapturePixelFormat::Rgba8;
        if ((request.targetWidth && (request.targetWidth != out.width || request.targetHeight != out.height))
            || (request.alphaKey && !out.alphaKeyed)
            || !core::replay::copyCapturedRowsToRgba(
                frame->pixels, out.width, out.height, frame->rowPitch, format, out.rgbaBytes
            ))
            out.error = failed("render.download");
        finish(c, it->first, std::move(out));
    }
    if (c.tapOpen) {
        auto status = c.renderer->exportCaptureStatus();
        if (status.state == visuals::FrameTapState::Faulted || status.state == visuals::FrameTapState::Cancelled) {
            while (!c.captures.empty()) {
                FrameCaptureReceipt out;
                out.error = error(ErrorCode::Failed, "render.FrameTap", status.message);
                finish(c, c.captures.begin()->first, std::move(out));
            }
        }
    }
}
} // namespace native
namespace render {
namespace {
using namespace native;
using namespace exporting;

core::replay::OfflineRenderSpec offlineSpec(OfflineRenderSettings const& s) noexcept {
    return {s.width, s.height, s.capacity, s.sampleCount};
}

class WindowsRenderDriver final : public game::IRenderCap {
    game::Context& mContext;

public:
    explicit WindowsRenderDriver(game::Context& context) : mContext(context) {}
    Result<SurfaceMetrics> surfaceMetrics() override;
    Result<Ticket> requestFrameCapture(
        WorldGuard, FrameCaptureRequest const&, std::function<void(FrameCaptureReceipt)>
    ) override;
    Status beginOfflineRender(WorldGuard, OfflineRenderSettings const&) override;
    Result<Ticket> renderSample(WorldGuard, RenderSample const&, std::function<void(RenderReceipt)>) override;
    Status endOfflineRender() override;
    Status releaseRenderResources() override;
};

Result<SurfaceMetrics> WindowsRenderDriver::surfaceMetrics() {
    auto& c = mContext;
    if (!c.onOwner()) return wrongThread(__func__);
    auto ci = clientInstance();
    if (!ci) return unavailable(__func__);
    auto const& viewport = ci->getViewportInfo();
    auto        x = viewport.size->x, y = viewport.size->y;
    auto        gui = ci->getGuiData();
    if (!(x >= 1 && y >= 1)) {
        x = gui->mScreenSizeData->totalScreenSize->x;
        y = gui->mScreenSizeData->totalScreenSize->y;
    }
    if (!(x >= 1 && y >= 1 && x <= core::replay::kMaxRenderFrameDimension
          && y <= core::replay::kMaxRenderFrameDimension))
        return unavailable(__func__);
    return SurfaceMetrics{uint32_t(std::lround(x)), uint32_t(std::lround(y)), float(gui->getGuiScale())};
}
Result<Ticket> WindowsRenderDriver::requestFrameCapture(
    WorldGuard                               g,
    FrameCaptureRequest const&               r,
    std::function<void(FrameCaptureReceipt)> done
) {
    auto& c = mContext;
    core::replay::FrameCaptureSpec const spec{
        .isExport       = r.purpose == CapturePurpose::Export,
        .hasCallback    = bool(done),
        .targetWidth    = r.targetWidth,
        .targetHeight   = r.targetHeight,
        .ptsDenominator = r.ptsDenominator,
        .alphaKey       = r.alphaKey,
        .purposeValid   = r.purpose == CapturePurpose::Thumbnail || r.purpose == CapturePurpose::Export,
    };
    if (core::replay::validateFrameCaptureSpec(spec, {}, {}, false) != core::replay::RenderValidationResult::Ok)
        return invalid(__func__);
    if (auto e = check(c, g, __func__); e.code != ErrorCode::None) return e;
    if (!c.renderer) return unavailable(__func__);
    if (c.ending) return busy(__func__);
    std::optional<core::replay::OfflineRenderSpec> activeOffline;
    if (c.offline) activeOffline = offlineSpec(*c.offline);
    if (spec.isExport && (!activeOffline || c.renderGuard != g)) return stale(__func__);
    auto const isExportWork = [](Context::Capture const& cap) {
        return cap.request.purpose == CapturePurpose::Export;
    };
    auto const frameIndexOf = [](Context::Capture const& cap) { return cap.request.frameIndex; };
    core::replay::ReplayCaptureQueueFacts facts{};
    facts.thumbnailPending = bool(c.thumbnail);
    facts.exportOpen       = c.tapOpen;
    facts.ending           = c.ending;
    for (auto const& [_, cap] : c.captures) {
        if (isExportWork(cap)) ++facts.exportCount;
        else facts.thumbnailPending = true;
    }
    if (spec.isExport) {
        facts.duplicateExportFrame = core::replay::hasDuplicateExportFrameIndex(
            c.captures, r.frameIndex, isExportWork, frameIndexOf
        );
    }
    auto const admission = core::replay::planReplayCaptureAdmission(spec, activeOffline, facts);
    if (admission.busy) return busy(__func__);
    if (spec.isExport
        && core::replay::validateFrameCaptureSpec(spec, activeOffline, c.alphaKey, c.tapOpen)
               != core::replay::RenderValidationResult::Ok)
        return invalid(__func__);
    auto ticket          = c.ticket();
    auto request         = r;
    request.targetWidth  = admission.width;
    request.targetHeight = admission.height;
    if (!spec.isExport) {
        auto mailbox = std::make_shared<Context::Thumbnail>();
        if (!c.renderer->requestThumbnailReceipt(ticket.sequence, [mailbox, ticket](FrameCaptureReceipt receipt) {
                receipt.ticket = ticket;
                std::lock_guard l(mailbox->mutex);
                mailbox->result = std::move(receipt);
            }))
            return busy(__func__);
        c.thumbnail = std::move(mailbox);
    } else if (admission.lockKey) {
        if (!c.renderer->openExportCapture(c.offline->capacity, c.offline->sampleCount, request.alphaKey))
            return busy(__func__);
        c.tapOpen  = true;
        c.alphaKey = request.alphaKey;
    }
    c.captures.emplace(ticket.sequence, Context::Capture{ticket, g, request, std::move(done)});
    return ticket;
}
Status WindowsRenderDriver::beginOfflineRender(WorldGuard g, OfflineRenderSettings const& s) {
    auto& c = mContext;
    if (auto e = check(c, g, __func__); e.code != ErrorCode::None) return e;
    if (c.offline || c.ending || c.renderCallbacks) return busy(__func__);
    if (!core::replay::validateOfflineRenderSpec(offlineSpec(s))) return invalid(__func__);
    if (!c.renderer || !isOfflineRenderClockAvailable()) return unavailable(__func__);
    auto metrics = surfaceMetrics();
    if (auto* e = errorOf(metrics)) return *e;
    auto m          = std::get<SurfaceMetrics>(metrics);
    auto ci         = clientInstance();
    auto vp         = ci->getViewportInfo();
    auto gui        = ci->getGuiData();
    auto uiWidth    = int(gui->mScreenSizeData->totalScreenSize->x);
    auto uiHeight   = int(gui->mScreenSizeData->totalScreenSize->y);
    bool throttle   = ci->isClientUpdateAndRenderThrottlingEnabled(),
         low        = ci->getGameRenderer().mUseLowFrequencyUIRender;
    int   threshold = ci->getClientUpdateAndRenderThrottlingThreshold();
    float scalar    = ci->getClientUpdateAndRenderThrottlingScalar();
    c.restoreRender = [=] {
        resetOfflineRenderClock();
        endOfflineRenderTime();
        if (s.ecoMode) applyExportEcoMode(false);
        if (auto current = clientInstance()) {
            if (s.disableThrottling) {
                current->getGameRenderer().mUseLowFrequencyUIRender = low;
                current->setClientUpdateAndRenderThrottling(throttle, threshold, scalar);
            }
            if (s.width) {
                auto& game = current->getMinecraftGame_DEPRECATED();
                game.setRenderingSize(m.width, m.height);
                compat::restoreUiSizeFromExport(game, uiWidth, uiHeight, m.dpiScale);
                current->setViewportInfo(vp);
            }
        }
    };
    try {
        beginOfflineRenderTime();
        if (s.ecoMode) applyExportEcoMode(true);
        if (s.disableThrottling) {
            ci->getGameRenderer().mUseLowFrequencyUIRender = false;
            ci->setClientUpdateAndRenderThrottling(false, threshold, scalar);
        }
        if (s.width) {
            auto  w = int(s.width * s.sampleCount), h = int(s.height * s.sampleCount);
            auto& game = ci->getMinecraftGame_DEPRECATED();
            game.setRenderingSize(w, h);
            compat::setUiSizeForExport(game, w, h);
            vp.size->x   = float(w);
            vp.size->y   = float(h);
            vp.offset->x = 0;
            vp.offset->y = 0;
            ci->setViewportInfo(vp);
        }
        c.renderGuard = g;
        c.offline     = s;
        return okStatus();
    } catch (...) {
        std::exchange(c.restoreRender, {})();
        return failed(__func__);
    }
}
Result<Ticket> WindowsRenderDriver::renderSample(
    WorldGuard g, RenderSample const& s, std::function<void(RenderReceipt)> done
) {
    auto& c = mContext;
    if (auto e = check(c, g, __func__); e.code != ErrorCode::None) return e;
    if (!c.offline || c.renderGuard != g || !c.renderer) return unavailable(__func__);
    if (c.step || c.ending) return busy(__func__);
    if (!core::replay::validateRenderSampleSpec({
            .hasCallback     = bool(done),
            .replayTimeValid = s.replayTime.isValid(),
            .clientTimeValid = s.clientTime.isValid(),
            .hasCapture      = s.capture.has_value(),
            .passValid       = s.pass <= RenderPass::Capture,
            .passIsCapture   = s.pass == RenderPass::Capture,
            .deltaTicks      = s.deltaTicks,
            .wholeTicks      = s.wholeTicks,
        }))
        return invalid(__func__);
    Context::Capture* cap = nullptr;
    if (s.capture) {
        auto it = c.captures.find(s.capture->sequence);
        if (it == c.captures.end() || it->second.ticket != *s.capture || it->second.guard != g
            || it->second.request.frameIndex != s.frameIndex || it->second.request.purpose != CapturePurpose::Export)
            return invalid(__func__);
        cap = &it->second;
    }
    using Kind = OfflineRenderClockKind;
    OfflineRenderClockToken token;
    auto                    result = publishOfflineRenderClockSample(
        {s.replayTime,
                            s.clientTime,
                            s.deltaTicks,
                            s.wholeTicks,
                            s.frameIndex,
         cap                            ? Kind::Capture
                            : s.pass == RenderPass::Warmup ? Kind::Warmup
                                                           : Kind::ExtraRender},
        token
    );
    if (result == OfflineRenderClockPublishResult::Busy) return busy(__func__);
    if (result != OfflineRenderClockPublishResult::Published) return failed(__func__);
    if (cap) {
        auto& r = cap->request;
        if (!cap->armed && !c.renderer->armExportCapture({r.frameIndex, r.ptsNumerator, r.ptsDenominator})) {
            clearOfflineRenderClockSample(token);
            return busy(__func__);
        }
        cap->armed = true;
        markOfflineRenderClockCaptureArmed(token);
    }
    visuals::setExportChunkFadeSkip(s.skipChunkFade);
    if (s.snapChunkFade) visuals::snapLoadedRenderChunkFade(&*clientInstance(), g.dimensionId);
    if (s.forceFinishDimensionLoading) compat::forceFinishDimensionLoadingComponents(local()->getEntityContext());
    auto ticket = c.ticket();
    c.step      = Context::Step{ticket, s, token, std::move(done)};
    return ticket;
}
Status WindowsRenderDriver::endOfflineRender() {
    auto& c = mContext;
    if (!c.onOwner()) return wrongThread(__func__);
    if (c.renderCallbacks || c.ending) return busy(__func__);
    c.ending    = true;
    auto cancel = error(ErrorCode::Cancelled, __func__, "Offline render ended");
    if (c.step) completeStep(c, false, cancel);
    if (c.tapOpen) {
        c.renderer->closeExportCapture();
        c.tapOpen = false;
    }
    for (auto it = c.captures.begin(); it != c.captures.end();) {
        auto& cap = (it++)->second;
        if (cap.request.purpose == CapturePurpose::Export) {
            FrameCaptureReceipt receipt;
            receipt.error = cancel;
            finish(c, cap.ticket.sequence, std::move(receipt));
        }
    }
    if (c.restoreRender) std::exchange(c.restoreRender, {})();
    c.offline.reset();
    c.ending = false;
    return okStatus();
}
Status WindowsRenderDriver::releaseRenderResources() {
    auto& c = mContext;
    auto status = endOfflineRender();
    if (!isOk(status)) return status;
    if (c.thumbnail) {
        c.ending = true;
        struct EndingGuard {
            bool& ending;
            ~EndingGuard() { ending = false; }
        } endingGuard{c.ending};
        auto id = c.captures.begin()->first;
        c.renderer->cancelReplayThumbnailCapture(id);
        pollFrames(c);
        if (c.thumbnail) return busy(__func__);
    }
    return okStatus();
}
} // namespace
} // namespace render
} // namespace playback::game

namespace playback::platform::windows::drivers {
std::unique_ptr<game::IRenderCap> makeRenderDriver(game::Context& c) {
    return std::make_unique<game::render::WindowsRenderDriver>(c);
}
} // namespace playback::platform::windows::drivers
