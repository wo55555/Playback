#include "ReplayActionHandlers.h"

#include "playback/audio/MemorySoundAttenuation.h"
#include "playback/audio/MemorySoundHooks.h"
#include "playback/audio/PreviewAudio.h"
#include "playback/core/util/PathUtf8.h"
#include "playback/editor/graphics/CameraRenderHooks.h"
#include "playback/game/Services.h"
#include "playback/replay/ReplaySessionInternal.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/sound/SoundEngine.h"
#include "mc/deps/core/file/Path.h"
#include "mc/world/level/Level.h"

#include "zip.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <format>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace playback::replay {
using namespace detail;

class ReplaySessionActionAccess::LocalCameraOffsetActionHandler final : public ReplaySessionActionHandler {
public:
    [[nodiscard]] std::string_view name() const noexcept override { return action::ActionNames::LocalCameraOffset; }

    void handleSession(ReplaySession& session, core::format::ByteBuffer& data) override {
        (void)session;
        float const                              x         = data.getFloat().value();
        float const                              y         = data.getFloat().value();
        float const                              z         = data.getFloat().value();
        float const                              fov       = data.getFloat().value();
        bool const                               hasView   = data.getBool().value();
        float const                              viewX     = data.getFloat().value();
        float const                              viewY     = data.getFloat().value();
        float const                              viewZ     = data.getFloat().value();
        float const                              viewYaw   = data.getFloat().value();
        float const                              viewPitch = data.getFloat().value();
        std::optional<visuals::EntityRenderPose> view;
        if (hasView)
            view = visuals::EntityRenderPose{
                {viewX, viewY, viewZ},
                viewPitch,
                viewYaw,
                viewYaw,
                viewYaw
            };
        visuals::queueReplaySubjectCameraOffset({x, y, z}, fov, view);
    }
};

class ReplaySessionActionAccess::LocalViewSamplesActionHandler final : public ReplaySessionActionHandler {
public:
    [[nodiscard]] std::string_view name() const noexcept override { return action::ActionNames::LocalViewSamples; }

    void handleSession(ReplaySession& session, core::format::ByteBuffer& data) override {
        // The recorder writes at most 32; anything far larger is a corrupt stream.
        constexpr int MaxSamples = 1024;
        auto const    count      = data.getVarInt().value();
        if (count < 0 || count > MaxSamples) throw std::runtime_error("Local view sample count is out of range");
        if (session.isInSeekBulkCatchUp()) {
            for (int index = 0; index < count; ++index) {
                (void)data.getFloat().value();
                (void)data.getFloat().value();
                (void)data.getFloat().value();
            }
            return;
        }
        std::vector<visuals::LocalViewSample> samples;
        samples.reserve(static_cast<size_t>(count));
        for (int index = 0; index < count; ++index) {
            float const fraction = data.getFloat().value();
            float const pitch    = data.getFloat().value();
            float const yaw      = data.getFloat().value();
            samples.push_back({fraction, pitch, yaw});
        }

        if (!session.mRecordedLocalPlayerId || !session.mReplayPlayer) return;
        auto* actor = session.mReplayPlayer->getLevel().fetchEntity(*session.mRecordedLocalPlayerId, false);
        // The observer is the free camera; its view is not the recording's.
        if (!actor || (!session.mIsPaused && actor == session.mReplayPlayer)) return;
        auto const renderKey = replayEntityRenderKey(actor->getLevel(), *session.mRecordedLocalPlayerId);
        if (!renderKey) return;
        visuals::queueReplayLocalViewSamples(*renderKey, std::move(samples));
    }
};

class ReplaySessionActionAccess::MemorySoundActionHandler final : public ReplaySessionActionHandler {
public:
    [[nodiscard]] std::string_view name() const noexcept override { return action::ActionNames::MemorySound; }

    void handleSession(ReplaySession& session, core::format::ByteBuffer& data) override {
        constexpr uint64_t MaxMemorySoundNameLength = 65536;

        uint64_t const    contentHash          = data.getUnsignedInt64().value();
        std::string const soundName            = data.getString(MaxMemorySoundNameLength).value();
        bool const        is3D                 = data.getBool().value();
        float const       minDistance          = data.getFloat().value();
        float const       maxDistance          = data.getFloat().value();
        float const       volume               = data.getFloat().value();
        float const       pitch                = data.getFloat().value();
        bool const        useLegacyMaxDistance = data.getBool().value();
        bool const        isTTS                = data.getBool().value();
        (void)soundName;

        bool const pausedNonExport =
            session.isPaused() && session.mExportTimelinePhase != ReplayExportTimelinePhase::Continuous;
        if (session.isSeekPending() || session.mIsProcessingSnapshot || pausedNonExport
            || audio::preview::shouldDropNewSounds()) {
            return;
        }

        float      effectiveVolume = volume;
        auto const compatCamera    = session.resolveEffectiveCompatCamera();
        bool const isFirstPersonRecorderFollow =
            compatCamera.firstPersonFollow && compatCamera.followedSubject.has_value()
            && session.mRecordedLocalPlayerId.has_value()
            && session.resolveReplaySubjectId(*compatCamera.followedSubject) == session.mRecordedLocalPlayerId;
        if (!isFirstPersonRecorderFollow && !is3D) {
            std::optional<Vec3> recorderPos;
            if (auto const sampleTime = session.getCameraRenderSampleTime()) {
                if (auto const anchor = session.sampleEntityAnchor(*sampleTime, "")) {
                    recorderPos = Vec3{anchor->x, anchor->y, anchor->z};
                }
            }
            if (!recorderPos && session.mReplayPlayer && session.mRecordedLocalPlayerId) {
                if (auto* recordedActor =
                        session.mReplayPlayer->getLevel().fetchEntity(*session.mRecordedLocalPlayerId, false)) {
                    recorderPos = recordedActor->getPosition();
                }
            }
            std::optional<Vec3> cameraPos;
            if (auto const cam = editor::graphics::currentRendererCameraState()) {
                cameraPos = Vec3{cam->x, cam->y, cam->z};
            } else if (session.mReplayPlayer) {
                cameraPos = session.mReplayPlayer->getPosition();
            }
            float distanceToRecorder = -1.0f;
            if (recorderPos && cameraPos) {
                float const dx     = cameraPos->x - recorderPos->x;
                float const dy     = cameraPos->y - recorderPos->y;
                float const dz     = cameraPos->z - recorderPos->z;
                distanceToRecorder = std::sqrt(dx * dx + dy * dy + dz * dz);
            }
            effectiveVolume = audio::computeMemorySoundVolume(
                volume,
                isFirstPersonRecorderFollow,
                is3D,
                minDistance,
                maxDistance,
                distanceToRecorder
            );
            if (effectiveVolume < 0.005f) return;
        }

        constexpr size_t MaxMemorySoundCacheBytes  = 64u * 1024u * 1024u;
        constexpr size_t MaxSingleMemorySoundBytes = 16u * 1024u * 1024u;

        auto it = session.mMemorySoundCache.find(contentHash);
        if (it == session.mMemorySoundCache.end()) {
            std::shared_ptr<std::string> loaded;
            if (!session.mReplayFilePath.empty()) {
                auto const archivePath = core::util::pathToUtf8(session.mReplayFilePath);
                int        errorCode   = 0;
                if (auto* rawArchive = zip_open(archivePath.c_str(), ZIP_RDONLY, &errorCode)) {
                    std::unique_ptr<zip_t, decltype(&zip_close)> archive(rawArchive, &zip_close);
                    auto const entryName = std::format("sounds/{:016x}.bin", contentHash);
                    if (auto dataBytes = detail::readArchiveEntry(archive.get(), entryName, MaxSingleMemorySoundBytes);
                        dataBytes && !dataBytes->empty()) {
                        loaded = std::make_shared<std::string>(std::move(*dataBytes));
                    }
                }
            }
            if (loaded) {
                if (loaded->size() > MaxMemorySoundCacheBytes) {
                    loaded.reset();
                } else {
                    size_t totalCachedBytes = 0;
                    for (auto const& [cachedHash, cachedClip] : session.mMemorySoundCache) {
                        (void)cachedHash;
                        if (cachedClip) totalCachedBytes += cachedClip->size();
                    }
                    if (totalCachedBytes > MaxMemorySoundCacheBytes - loaded->size()) {
                        session.mMemorySoundCache.clear();
                    }
                }
            }
            it = session.mMemorySoundCache.emplace(contentHash, std::move(loaded)).first;
        }

        auto const& clip = it->second;
        if (!clip || clip->empty()) return;

        auto client = playback::game::clientInstance();
        if (!client) return;
        auto const soundEngine = client->getSoundEngine().get();
        if (!soundEngine) return;

        uint8_t const slot       = session.mMemorySoundSlot;
        session.mMemorySoundSlot = static_cast<uint8_t>((session.mMemorySoundSlot + 1) & 7);
        auto const alias         = std::format("playback_mem/{:016x}#{}", contentHash, slot);

        audio::MemorySoundReplayScope const replayScope;
        (void)audio::playMemorySound(
            *soundEngine,
            Core::Path(alias),
            clip->data(),
            static_cast<uint64_t>(clip->size()),
            is3D,
            minDistance,
            maxDistance,
            effectiveVolume,
            pitch,
            useLegacyMaxDistance,
            isTTS
        );
    }
};

void registerCameraAndAudioActionHandlers(action::ActionHandlerRegistry& registry) {
    (void)registry.registerHandler(std::make_unique<ReplaySessionActionAccess::LocalCameraOffsetActionHandler>());
    (void)registry.registerHandler(std::make_unique<ReplaySessionActionAccess::LocalViewSamplesActionHandler>());
    (void)registry.registerHandler(std::make_unique<ReplaySessionActionAccess::MemorySoundActionHandler>());
}

} // namespace playback::replay
