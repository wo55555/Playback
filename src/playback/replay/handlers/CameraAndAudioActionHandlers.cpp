#include "playback/replay/ReplaySession.h"

#include "playback/audio/MemorySoundHooks.h"
#include "playback/audio/PreviewAudio.h"
#include "playback/core/replay/ReplayMemorySoundCache.h"
#include "playback/editor/graphics/CameraRenderHooks.h"
#include "playback/game/Services.h"
#include "playback/ports/ZipArchive.h"
#include "playback/replay/ReplaySessionInternal.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/sound/SoundEngine.h"
#include "mc/deps/core/file/Path.h"
#include "mc/world/level/Level.h"

#include <cmath>
#include <cstdint>
#include <format>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace playback::replay {
using namespace detail;

void ReplaySession::onLocalCameraPose(
    float offsetX,
    float offsetY,
    float offsetZ,
    float fov,
    bool  hasView,
    float viewX,
    float viewY,
    float viewZ,
    float viewYaw,
    float viewPitch
) {
    std::optional<visuals::EntityRenderPose> view;
    if (hasView) {
        view = visuals::EntityRenderPose{
            {viewX, viewY, viewZ},
            viewPitch,
            viewYaw,
            viewYaw,
            viewYaw
        };
    }
    visuals::queueReplaySubjectCameraOffset({offsetX, offsetY, offsetZ}, fov, view);
}

void ReplaySession::onLocalViewSamples(std::span<core::format::LocalViewSample const> samples) {
    if (isInSeekBulkCatchUp()) return;
    if (!mRecordedLocalPlayerId || !mReplayPlayer) return;
    auto* actor = mReplayPlayer->getLevel().fetchEntity(*mRecordedLocalPlayerId, false);
    // The observer is the free camera; its view is not the recording's.
    if (!actor || (!mIsPaused && actor == mReplayPlayer)) return;
    auto const renderKey = replayEntityRenderKey(actor->getLevel(), *mRecordedLocalPlayerId);
    if (!renderKey) return;

    std::vector<visuals::LocalViewSample> visualSamples;
    visualSamples.reserve(samples.size());
    for (auto const& sample : samples) {
        visualSamples.push_back({sample.fraction, sample.pitch, sample.yaw});
    }
    visuals::queueReplayLocalViewSamples(*renderKey, std::move(visualSamples));
}

void ReplaySession::onMemorySound(core::format::MemorySoundRecord const& record) {
    bool const pausedNonExport = isPaused() && mExportTimelinePhase != ReplayExportTimelinePhase::Continuous;
    if (isSeekPending() || mIsProcessingSnapshot || pausedNonExport || audio::preview::shouldDropNewSounds()) {
        return;
    }

    float      effectiveVolume = record.volume;
    auto const compatCamera    = resolveEffectiveCompatCamera();
    bool const isFirstPersonRecorderFollow =
        compatCamera.firstPersonFollow && compatCamera.followedSubject.has_value() && mRecordedLocalPlayerId.has_value()
        && resolveReplaySubjectId(*compatCamera.followedSubject) == mRecordedLocalPlayerId;
    if (!isFirstPersonRecorderFollow && !record.is3D) {
        std::optional<Vec3> recorderPos;
        if (auto const sampleTime = getCameraRenderSampleTime()) {
            if (auto const anchor = sampleEntityAnchor(*sampleTime, "")) {
                recorderPos = Vec3{anchor->x, anchor->y, anchor->z};
            }
        }
        if (!recorderPos && mReplayPlayer && mRecordedLocalPlayerId) {
            if (auto* recordedActor = mReplayPlayer->getLevel().fetchEntity(*mRecordedLocalPlayerId, false)) {
                recorderPos = recordedActor->getPosition();
            }
        }
        std::optional<Vec3> cameraPos;
        if (auto const cam = editor::graphics::currentRendererCameraState()) {
            cameraPos = Vec3{cam->x, cam->y, cam->z};
        } else if (mReplayPlayer) {
            cameraPos = mReplayPlayer->getPosition();
        }
        float distanceToRecorder = -1.0f;
        if (recorderPos && cameraPos) {
            float const dx     = cameraPos->x - recorderPos->x;
            float const dy     = cameraPos->y - recorderPos->y;
            float const dz     = cameraPos->z - recorderPos->z;
            distanceToRecorder = std::sqrt(dx * dx + dy * dy + dz * dz);
        }
        effectiveVolume = core::replay::computeMemorySoundVolume(
            record.volume,
            isFirstPersonRecorderFollow,
            record.is3D,
            record.minDistance,
            record.maxDistance,
            distanceToRecorder
        );
        if (effectiveVolume < 0.005f) return;
    }

    auto const* blob = mMemorySoundCache.getOrLoadFromArchive(ports::zipArchive(), mReplayFilePath, record.contentHash);
    if (!blob || blob->empty()) return;

    auto client = playback::game::clientInstance();
    if (!client) return;
    auto const soundEngine = client->getSoundEngine().get();
    if (!soundEngine) return;

    uint8_t const slot = mMemorySoundSlot;
    mMemorySoundSlot   = static_cast<uint8_t>((mMemorySoundSlot + 1) & 7);
    auto const alias   = std::format("playback_mem/{:016x}#{}", record.contentHash, slot);

    audio::MemorySoundReplayScope const replayScope;
    (void)audio::playMemorySound(
        *soundEngine,
        Core::Path(alias),
        reinterpret_cast<char const*>(blob->data()),
        static_cast<uint64_t>(blob->size()),
        record.is3D,
        record.minDistance,
        record.maxDistance,
        effectiveVolume,
        record.pitch,
        record.useLegacyMaxDistance,
        record.isTTS
    );
}

} // namespace playback::replay
