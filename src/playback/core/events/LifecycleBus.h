#pragma once
#include "playback/core/events/Subscription.h"
#include "playback/game/System.h"
#include "playback/game/caps/SessionCap.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <utility>

namespace playback::core::events {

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
