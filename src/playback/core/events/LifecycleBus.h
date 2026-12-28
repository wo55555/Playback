#pragma once
#include "playback/core/events/Subscription.h"
#include "playback/game/System.h"
#include "playback/game/caps/SessionCap.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <utility>

namespace playback::core::events {

struct ClientWorldReadyInputs {
    bool identity{};
    bool tickReady{};
    bool chunkReady{};
    bool dimensionValid{};
};

[[nodiscard]] inline bool
isClientWorldReady(game::SessionState const& state, ClientWorldReadyInputs const& in) noexcept {
    return state.inWorld && state.playerAvailable && state.clientAvailable && state.readyToRender
        && !state.loadingScreenVisible && !state.waitingForDimensionAck && in.identity && in.tickReady && in.chunkReady
        && in.dimensionValid;
}

[[nodiscard]] inline bool isClientWorldReadyForDimensionTransition(
    game::SessionState const& state, ClientWorldReadyInputs const& in, bool allowPendingAck
) noexcept {
    if (allowPendingAck) {
        return state.inWorld && state.playerAvailable && state.clientAvailable && state.readyToRender
            && !state.loadingScreenVisible && in.identity && in.tickReady && in.chunkReady && in.dimensionValid;
    }
    return isClientWorldReady(state, in);
}

enum class ClientConnectionAction : std::uint8_t { Keep, Advance, Clear };

struct ClientRefreshFacts {
    bool          newConnection{};
    bool          newDimension{};
    bool          levelChanged{};
    bool          hasLevel{};
    std::uint64_t transitionSession{};
    std::int32_t  targetDimension{};
};

struct ClientRefreshPlan {
    ClientConnectionAction connection{ClientConnectionAction::Keep};
    bool                   advanceEpoch{};
    bool                   bindTransition{};
};

[[nodiscard]] inline ClientRefreshPlan planClientRefresh(
    game::SessionState const& oldState,
    game::SessionState const& nextState,
    ClientRefreshFacts const& facts
) noexcept {
    ClientRefreshPlan plan{};
    if (facts.newConnection || (!oldState.connectionId && (nextState.inWorld || nextState.inServer))) {
        plan.connection = ClientConnectionAction::Advance;
    } else if (!oldState.inWorld || nextState.inWorld) {
        plan.connection = ClientConnectionAction::Keep;
    } else {
        plan.connection = ClientConnectionAction::Clear;
    }
    plan.advanceEpoch = facts.newDimension || facts.newConnection || facts.levelChanged
                     || oldState.guard.dimensionId != nextState.guard.dimensionId
                     || oldState.levelId != nextState.levelId;
    plan.bindTransition = plan.advanceEpoch && facts.transitionSession == oldState.guard.sessionId
                       && nextState.guard.dimensionId == facts.targetDimension && facts.hasLevel
                       && !facts.newConnection;
    return plan;
}

[[nodiscard]] inline bool shouldAnnounceClientCapabilities(
    game::CapabilitySnapshot const& oldCaps,
    game::CapabilitySnapshot const& nextCaps,
    bool                            force,
    bool                            sessionChanged
) noexcept {
    return force || sessionChanged || !oldCaps.revision
        || nextCaps.fmodCapture.available != oldCaps.fmodCapture.available
        || nextCaps.frameCapture.available != oldCaps.frameCapture.available
        || nextCaps.worldLaunch.available != oldCaps.worldLaunch.available
        || nextCaps.exportClock.available != oldCaps.exportClock.available;
}

class LifecycleBus {
public:
    [[nodiscard]] Subscription subscribeSessionChanged(std::function<void(game::SessionState const&)> cb) {
        return mSession.subscribe(std::move(cb));
    }
    [[nodiscard]] Subscription subscribeCapabilitiesChanged(std::function<void(game::CapabilitySnapshot const&)> cb) {
        return mCapabilities.subscribe(std::move(cb));
    }
    [[nodiscard]] Subscription subscribeDimensionPending(std::function<void(std::int32_t)> cb) {
        return mDimension.subscribe(std::move(cb));
    }

    void publishSessionChanged(game::SessionState const& state) const { mSession.publish(state); }
    void publishCapabilitiesChanged(game::CapabilitySnapshot const& snapshot) const { mCapabilities.publish(snapshot); }
    void publishDimensionPending(std::int32_t dimensionId) const { mDimension.publish(dimensionId); }

    void clear() noexcept {
        mSession.clear();
        mCapabilities.clear();
        mDimension.clear();
    }

    [[nodiscard]] std::size_t subscriberCount() const noexcept {
        return mSession.subscriberCount() + mCapabilities.subscriberCount() + mDimension.subscriberCount();
    }

private:
    detail::Channel<game::SessionState const&> mSession;
    detail::Channel<game::CapabilitySnapshot const&> mCapabilities;
    detail::Channel<std::int32_t> mDimension;
};

class LifecycleBusView {
public:
    explicit LifecycleBusView(LifecycleBus& bus) noexcept : mBus(bus) {}

    [[nodiscard]] Subscription subscribeSessionChanged(std::function<void(game::SessionState const&)> cb) const {
        return mBus.subscribeSessionChanged(std::move(cb));
    }
    [[nodiscard]] Subscription subscribeCapabilitiesChanged(std::function<void(game::CapabilitySnapshot const&)> cb) const {
        return mBus.subscribeCapabilitiesChanged(std::move(cb));
    }
    [[nodiscard]] Subscription subscribeDimensionPending(std::function<void(std::int32_t)> cb) const {
        return mBus.subscribeDimensionPending(std::move(cb));
    }
    [[nodiscard]] std::size_t subscriberCount() const noexcept { return mBus.subscriberCount(); }

private:
    LifecycleBus& mBus;
};

} // namespace playback::core::events
