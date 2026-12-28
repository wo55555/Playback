#pragma once
#include "playback/core/events/Subscription.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/game/caps/PacketBridgeCap.h"
#include "playback/game/caps/SessionCap.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string_view>
#include <utility>

namespace playback::core::events {

inline constexpr std::int32_t kClientLocalViewSampleRate = 60;

[[nodiscard]] inline std::optional<game::PacketView> makeClientFormClosePacket(
    game::PacketCaptureMode mode,
    std::string_view        oldScreen,
    std::string_view        nextScreen,
    bool                    sameSession,
    bool                    clientLive
) noexcept {
    if (mode != game::PacketCaptureMode::Recording || !sameSession || !clientLive
        || oldScreen != "third_party_server_screen" || nextScreen == oldScreen) {
        return std::nullopt;
    }
    game::PacketView close{};
    close.packetId  = protocol::PacketIds::ClientboundCloseScreen;
    close.direction = game::PacketDirection::Inbound;
    return close;
}

[[nodiscard]] inline bool acceptsClientCapturePacket(
    game::PacketCaptureMode      mode,
    game::PacketView const&      packet,
    std::optional<std::uint64_t> connection
) noexcept {
    if (mode == game::PacketCaptureMode::Off) return false;
    if (mode == game::PacketCaptureMode::ReplayRequests
        && (packet.direction != game::PacketDirection::Outbound
            || packet.packetId != protocol::PacketIds::SubChunkRequestPacket)) {
        return false;
    }
    if (connection && packet.connectionId && packet.connectionId != *connection) return false;
    return true;
}

class GameBus {
public:
    [[nodiscard]] Subscription subscribeTick(std::function<void(game::TickSample const&)> cb) {
        return mTick.subscribe(std::move(cb));
    }
    [[nodiscard]] Subscription subscribeClientUpdate(std::function<void(game::ClientUpdateSample const&)> cb) {
        return mClientUpdate.subscribe(std::move(cb));
    }
    [[nodiscard]] Subscription subscribePacket(std::function<void(game::PacketView const&)> cb) {
        return mPacket.subscribe(std::move(cb));
    }
    [[nodiscard]] Subscription subscribeLocalViewSample(std::function<void(float)> cb) {
        return mLocalView.subscribe(std::move(cb));
    }
    [[nodiscard]] Subscription subscribeMemorySound(std::function<void(game::MemorySoundEvent const&)> cb) {
        return mMemorySound.subscribe(std::move(cb));
    }

    void publishTick(game::TickSample const& sample) const { mTick.publish(sample); }
    void publishClientUpdate(game::ClientUpdateSample const& sample) const { mClientUpdate.publish(sample); }
    void publishPacket(game::PacketView const& packet) const { mPacket.publish(packet); }
    void publishLocalViewSample(float value) const { mLocalView.publish(value); }
    void publishMemorySound(game::MemorySoundEvent const& event) const { mMemorySound.publish(event); }

    void clear() noexcept {
        mTick.clear();
        mClientUpdate.clear();
        mPacket.clear();
        mLocalView.clear();
        mMemorySound.clear();
    }

    [[nodiscard]] std::size_t subscriberCount() const noexcept {
        return mTick.subscriberCount() + mClientUpdate.subscriberCount() + mPacket.subscriberCount()
             + mLocalView.subscriberCount() + mMemorySound.subscriberCount();
    }

private:
    detail::Channel<game::TickSample const&> mTick;
    detail::Channel<game::ClientUpdateSample const&> mClientUpdate;
    detail::Channel<game::PacketView const&> mPacket;
    detail::Channel<float> mLocalView;
    detail::Channel<game::MemorySoundEvent const&> mMemorySound;
};

class GameBusView {
public:
    explicit GameBusView(GameBus& bus) noexcept : mBus(bus) {}

    [[nodiscard]] Subscription subscribeTick(std::function<void(game::TickSample const&)> cb) const {
        return mBus.subscribeTick(std::move(cb));
    }
    [[nodiscard]] Subscription subscribeClientUpdate(std::function<void(game::ClientUpdateSample const&)> cb) const {
        return mBus.subscribeClientUpdate(std::move(cb));
    }
    [[nodiscard]] Subscription subscribePacket(std::function<void(game::PacketView const&)> cb) const {
        return mBus.subscribePacket(std::move(cb));
    }
    [[nodiscard]] Subscription subscribeLocalViewSample(std::function<void(float)> cb) const {
        return mBus.subscribeLocalViewSample(std::move(cb));
    }
    [[nodiscard]] Subscription subscribeMemorySound(std::function<void(game::MemorySoundEvent const&)> cb) const {
        return mBus.subscribeMemorySound(std::move(cb));
    }
    [[nodiscard]] std::size_t subscriberCount() const noexcept { return mBus.subscriberCount(); }

private:
    GameBus& mBus;
};

} // namespace playback::core::events
