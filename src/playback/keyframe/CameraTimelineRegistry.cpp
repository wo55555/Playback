#include "CameraTimelineRegistry.h"
#include "playback/core/replay/ReplaySampleTime.h"

#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>
#include <version>

namespace playback::keyframe {

namespace {

struct Binding {
    CameraTimelineHandle timeline;
};

template <typename T>
class SharedSlot {
public:
    std::shared_ptr<T> load(std::memory_order order = std::memory_order_seq_cst) const noexcept {
#if defined(__cpp_lib_atomic_shared_ptr) && __cpp_lib_atomic_shared_ptr >= 201711L
        return mValue.load(order);
#else
        (void)order;
        std::lock_guard lock(mMutex);
        return mValue;
#endif
    }

    void store(std::shared_ptr<T> value, std::memory_order order = std::memory_order_seq_cst) noexcept {
#if defined(__cpp_lib_atomic_shared_ptr) && __cpp_lib_atomic_shared_ptr >= 201711L
        mValue.store(std::move(value), order);
#else
        (void)order;
        std::lock_guard lock(mMutex);
        mValue = std::move(value);
#endif
    }

    bool compare_exchange_weak(
        std::shared_ptr<T>& expected,
        std::shared_ptr<T>  desired,
        std::memory_order   success = std::memory_order_seq_cst,
        std::memory_order   failure = std::memory_order_seq_cst
    ) noexcept {
#if defined(__cpp_lib_atomic_shared_ptr) && __cpp_lib_atomic_shared_ptr >= 201711L
        return mValue.compare_exchange_weak(expected, std::move(desired), success, failure);
#else
        (void)success;
        (void)failure;
        std::lock_guard lock(mMutex);
        if (mValue == expected) {
            mValue = std::move(desired);
            return true;
        }
        expected = mValue;
        return false;
#endif
    }

private:
#if defined(__cpp_lib_atomic_shared_ptr) && __cpp_lib_atomic_shared_ptr >= 201711L
    std::atomic<std::shared_ptr<T>> mValue;
#else
    mutable std::mutex mMutex;
    std::shared_ptr<T> mValue;
#endif
};

SharedSlot<Binding const>                      gPreview;
SharedSlot<Binding const>                      gExport;
SharedSlot<CameraTimelineRenderContext const>  gPreviewRenderContext;
SharedSlot<CameraTimelineRenderContext const>  gExportRenderContext;
thread_local CameraTimelineRenderContextHandle gRenderContext;
std::atomic_bool                               gPreviewWasApplied{};
std::atomic_uint64_t                           gPreviewGeneration{};

std::mutex                       gPreviewPoseMutex;
std::optional<CameraRenderState> gLastPreviewPose;

SharedSlot<Binding const>& bindingFor(CameraTimelineSource source) {
    return source == CameraTimelineSource::Export ? gExport : gPreview;
}

SharedSlot<CameraTimelineRenderContext const>& renderContextFor(CameraTimelineSource source) {
    return source == CameraTimelineSource::Export ? gExportRenderContext : gPreviewRenderContext;
}

} // namespace

ScopedCameraTimelineRenderContext::ScopedCameraTimelineRenderContext(CameraTimelineRenderContextHandle context) noexcept
: mPrevious(std::move(gRenderContext)) {
    gRenderContext = std::move(context);
}

ScopedCameraTimelineRenderContext::~ScopedCameraTimelineRenderContext() { gRenderContext = std::move(mPrevious); }

void publishCameraTimeline(CameraTimelineSource source, CameraTimelineHandle timeline) {
    if (!timeline) {
        clearCameraTimeline(source);
        return;
    }
    if (source == CameraTimelineSource::Preview) {
        gPreviewWasApplied.store(false, std::memory_order_release);
        gPreviewGeneration.fetch_add(1, std::memory_order_acq_rel);
        // Disabling a track keeps the timeline but invalidates the pose it produced, so parking must not reuse it.
        {
            std::lock_guard lock(gPreviewPoseMutex);
            gLastPreviewPose.reset();
        }
    }
    bindingFor(source).store(std::make_shared<Binding const>(Binding{std::move(timeline)}), std::memory_order_release);
}

void clearCameraTimeline(CameraTimelineSource source, CameraTimelineHandle const& expected) {
    auto& target  = bindingFor(source);
    auto  current = target.load(std::memory_order_acquire);
    while (current && (!expected || current->timeline == expected)) {
        if (target.compare_exchange_weak(current, {}, std::memory_order_acq_rel, std::memory_order_acquire)) {
            if (source == CameraTimelineSource::Preview) {
                gPreviewWasApplied.store(false, std::memory_order_release);
                gPreviewGeneration.fetch_add(1, std::memory_order_acq_rel);
                clearCameraTimelineRenderContext(CameraTimelineSource::Preview);
            }
            return;
        }
    }
    if (!current && source == CameraTimelineSource::Preview && !expected) {
        gPreviewWasApplied.store(false, std::memory_order_release);
        gPreviewGeneration.fetch_add(1, std::memory_order_acq_rel);
        clearCameraTimelineRenderContext(CameraTimelineSource::Preview);
    }
}

CameraTimelineHandle currentCameraTimeline(CameraTimelineSource source) noexcept {
    auto const current = bindingFor(source).load(std::memory_order_acquire);
    return current ? current->timeline : CameraTimelineHandle{};
}

std::optional<CameraTimelineSample> sampleCameraTimeline(
    CameraTimelineSource                  source,
    core::replay::ReplaySampleTime const& time,
    std::string_view                      cameraId
) noexcept {
    try {
        auto const current = bindingFor(source).load(std::memory_order_acquire);
        if (!current || !current->timeline) return std::nullopt;
        auto const evaluation =
            cameraId.empty() ? current->timeline->sample(time) : current->timeline->sampleCameraById(cameraId, time);
        if (!evaluation) return std::nullopt;
        return CameraTimelineSample{evaluation->state, evaluation->cameraId, evaluation->mode, evaluation->subject};
    } catch (...) {
        return std::nullopt;
    }
}

bool hasCameraTimeline(CameraTimelineSource source) noexcept {
    auto const current = bindingFor(source).load(std::memory_order_acquire);
    return current && current->timeline;
}

bool wasPreviewCameraApplied() noexcept { return gPreviewWasApplied.load(std::memory_order_acquire); }

uint64_t previewTimelineGeneration() noexcept { return gPreviewGeneration.load(std::memory_order_acquire); }

void setPreviewCameraApplied(bool applied) noexcept { gPreviewWasApplied.store(applied, std::memory_order_release); }

void setLastPreviewPose(CameraRenderState const& pose) noexcept {
    std::lock_guard lock(gPreviewPoseMutex);
    gLastPreviewPose = pose;
}

std::optional<CameraRenderState> takeLastPreviewPose() noexcept {
    std::lock_guard lock(gPreviewPoseMutex);
    auto            result = std::move(gLastPreviewPose);
    gLastPreviewPose.reset();
    return result;
}

CameraTimelineRenderContextHandle publishCameraTimelineRenderContext(CameraTimelineRenderContext context) {
    auto handle = std::make_shared<CameraTimelineRenderContext const>(std::move(context));
    renderContextFor(handle->source).store(handle, std::memory_order_release);
    return handle;
}

void clearCameraTimelineRenderContext(
    CameraTimelineSource                     source,
    CameraTimelineRenderContextHandle const& expected
) noexcept {
    auto& target = renderContextFor(source);
    if (!expected) {
        target.store({}, std::memory_order_release);
        return;
    }

    auto current = target.load(std::memory_order_acquire);
    while (current == expected
           && !target.compare_exchange_weak(current, {}, std::memory_order_acq_rel, std::memory_order_acquire)) {}
}

CameraTimelineRenderContextHandle currentCameraTimelineRenderContext() noexcept {
    if (gRenderContext) return gRenderContext;
    if (auto context = gExportRenderContext.load(std::memory_order_acquire)) return context;
    return gPreviewRenderContext.load(std::memory_order_acquire);
}

} // namespace playback::keyframe
