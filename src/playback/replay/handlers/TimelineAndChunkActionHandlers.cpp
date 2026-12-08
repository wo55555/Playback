#include "ReplayActionHandlers.h"

#include "playback/integration/CompatClock.h"
#include "playback/io/AsyncReplaySaver.h"
#include "playback/replay/ReplaySessionInternal.h"

#include "mc/world/level/Level.h"

#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string_view>

namespace playback::replay {
using namespace detail;

class ReplaySessionActionAccess::NextTickActionHandler final : public ReplaySessionActionHandler {
public:
    [[nodiscard]] std::string_view name() const noexcept override { return action::ActionNames::NextTick; }

    void handleSession(ReplaySession& session, core::format::ByteBuffer& data) override {
        (void)data;
        if (session.mIsProcessingSnapshot) {
            throw std::runtime_error("Can't go to next tick while processing snapshot");
        }
        if (session.isInSeekBulkCatchUp()) {
            session.mCurrentTick += 1;
            integration::setCompatReplayClock(session.mCurrentTick, false);
            if (session.mReplayTime && session.mRecordedDoDaylightCycle) {
                ++*session.mReplayTime;
            }
            session.mSeekBulkCatchUpDirty = true;
            return;
        }
        // A tick a player did not move still has to settle that player's map bob; the last step would otherwise stick.
        if (session.mReplayPlayer) {
            auto& level = session.mReplayPlayer->getLevel();
            for (auto& [rawId, bobTick] : gReplayHandBobTick) {
                if (bobTick == session.mCurrentTick) continue;
                ActorUniqueID const id{rawId};
                if (!session.mRecordedEntityIds.contains(id)) continue;
                auto* actor = level.fetchEntity(id, false);
                if (!actor || actor == session.mReplayPlayer || !actor->isPlayer()) continue;
                updateReplayHandBob(*actor, 0.0f);
                bobTick = session.mCurrentTick;
            }
            decayIdleReplayWalkAnimation(
                level,
                session.mReplayPlayer,
                session.mRecordedEntityIds,
                session.mEntityRenderKeys,
                session.mCurrentTick
            );
            level.forEachPlayer([&](Player& player) {
                if (&player == session.mReplayPlayer) return true;
                if (!session.mRecordedEntityIds.contains(player.getOrCreateUniqueID())) return true;
                updateReplayGlidingTicks(player, false);
                return true;
            });
        }
        visuals::commitReplayEntityPoses(static_cast<int64_t>(session.mCurrentTick) + 1);
        if (session.mReplayPlayer) {
            visuals::refreshReplayRidingAttachments(
                collectEntityRenderTargets(session.mReplayPlayer->getLevel(), session.mEntityRenderKeys)
            );
        }
        session.mCurrentTick += 1;
        integration::setCompatReplayClock(session.mCurrentTick, false);
        if (session.mReplayTime && session.mRecordedDoDaylightCycle) {
            ++*session.mReplayTime;
        }
        session.enforceReplayWorldTime();
        session.updateReplaySubjectPosture(false);
    }
};

class ReplaySessionActionAccess::SnapshotContextActionHandler final : public ReplaySessionActionHandler {
public:
    [[nodiscard]] std::string_view name() const noexcept override { return action::ActionNames::SnapshotContext; }

    void handleSession(ReplaySession& session, core::format::ByteBuffer& data) override {
        auto const context = io::readSnapshotContext(data);
        if (!session.mIsProcessingSnapshot) {
            throw std::runtime_error("Snapshot context appeared outside a replay snapshot");
        }
        if (session.mReaderIndex >= session.mSnapshotContexts.size()
            || context != session.mSnapshotContexts[session.mReaderIndex]) {
            throw std::runtime_error("Replay snapshot context changed after preflight");
        }
    }
};

class ReplaySessionActionAccess::LevelChunkCachedActionHandler final : public ReplaySessionActionHandler {
public:
    [[nodiscard]] std::string_view name() const noexcept override { return action::ActionNames::LevelChunkCached; }

    void handleSession(ReplaySession& session, core::format::ByteBuffer& data) override {
        int const index = data.getVarInt().value();
        if (session.isCrossVersionMode() && session.mUsingPersistentChunks) return;
        session.enqueueCachedChunkPacket(index, true);
    }
};

class ReplaySessionActionAccess::SubChunkCachedActionHandler final : public ReplaySessionActionHandler {
public:
    [[nodiscard]] std::string_view name() const noexcept override { return action::ActionNames::SubChunkCached; }

    void handleSession(ReplaySession& session, core::format::ByteBuffer& data) override {
        int const index = data.getVarInt().value();
        if (session.isCrossVersionMode() && session.mUsingPersistentChunks) return;
        session.enqueueCachedChunkPacket(index, false);
    }
};

void registerTimelineAndChunkActionHandlers(action::ActionHandlerRegistry& registry) {
    (void)registry.registerHandler(std::make_unique<ReplaySessionActionAccess::NextTickActionHandler>());
    (void)registry.registerHandler(std::make_unique<ReplaySessionActionAccess::SnapshotContextActionHandler>());
    (void)registry.registerHandler(std::make_unique<ReplaySessionActionAccess::LevelChunkCachedActionHandler>());
    (void)registry.registerHandler(std::make_unique<ReplaySessionActionAccess::SubChunkCachedActionHandler>());
}

} // namespace playback::replay

namespace playback::action {

void registerBuiltinReplayActions(ActionHandlerRegistry& registry) {
    replay::registerTimelineAndChunkActionHandlers(registry);
    replay::registerPacketActionHandlers(registry);
    replay::registerEntityMovementActionHandlers(registry);
    replay::registerCameraAndAudioActionHandlers(registry);
    replay::registerPersistentWorldActionHandlers(registry);
    replay::registerModDataActionHandlers(registry);
}

} // namespace playback::action
