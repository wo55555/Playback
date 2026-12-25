#pragma once

#include "playback/audio/AudioHooks.h"
#include "playback/game/PlatformHost.h"

namespace playback::audio::exportcap {

// Platform bootstrap and hook teardown still query capture lifetime.
bool               install() noexcept;
[[nodiscard]] bool uninstall() noexcept;
[[nodiscard]] bool hasRetainedState() noexcept;
[[nodiscard]] bool isAvailable(game::IPlatformHost& host);
[[nodiscard]] bool isAvailable(game::Context& context = game::activeContext());

[[nodiscard]] game::Result<game::Ticket> startCapture(
    game::IPlatformHost&                    host,
    std::function<void(game::AudioChunk)>   onChunk,
    std::function<void(game::AudioReceipt)> completion
);
[[nodiscard]] game::Result<game::Ticket> startCapture(
    game::Context&                          context,
    std::function<void(game::AudioChunk)>   onChunk,
    std::function<void(game::AudioReceipt)> completion
);

enum class FrameStep { Buffered, Mixed, Failed };
// The ledger owns excess block samples and applies mute after consuming the exact frame slice.
[[nodiscard]] FrameStep
stepFrame(game::Ticket ticket, bool flush, double durationSeconds, std::function<bool()> const& needsSamples);
[[nodiscard]] game::Status stopCapture(game::IPlatformHost& host, game::Ticket ticket);
[[nodiscard]] game::Status stopCapture(game::Context& context, game::Ticket ticket);

namespace detail {
// The shared library is also linked into executables that have no hook implementation. Bind the
// entry points only in the translation unit that defines the registry, including lease destruction.
struct MixerHooks {
    decltype(&hooks::fmodApi)               api;
    decltype(&hooks::origUpdateFn)          update;
    decltype(&hooks::origUpdateFloatFn)     tick;
    decltype(&hooks::origEnableFn)          enable;
    decltype(&hooks::origSetOutputDeviceFn) device;
    decltype(&hooks::setPolicy)             policy;
    decltype(&hooks::setGateUpdateFloat)    gate;
    decltype(&hooks::systemStatus)          status;
    decltype(&hooks::soundSystemFor)        wrapper;
    std::shared_ptr<hooks::SystemLease> (*lease)(void*, uint64_t);
    void (*drive)(hooks::OrigUpdateFloatFn, void*, float);
};
inline MixerHooks const* mixer{};
namespace {
[[maybe_unused]] bool const registered = []<class Registry>() {
    if constexpr (requires { sizeof(Registry); }) {
        static constexpr MixerHooks backend{
            &hooks::fmodApi,
            &hooks::origUpdateFn,
            &hooks::origUpdateFloatFn,
            &hooks::origEnableFn,
            &hooks::origSetOutputDeviceFn,
            &hooks::setPolicy,
            &hooks::setGateUpdateFloat,
            &hooks::systemStatus,
            &hooks::soundSystemFor,
            [](void* system, uint64_t generation) {
                auto lease =
                    system ? hooks::acquireSystemLease(system, generation) : hooks::acquireCurrentSystemLease();
                return lease ? std::make_shared<hooks::SystemLease>(std::move(lease)) : nullptr;
            },
            [](hooks::OrigUpdateFloatFn tick, void* wrapper, float dt) {
                hooks::UpdateFloatDriveScope drive;
                tick(wrapper, dt);
            }
        };
        mixer = &backend;
    }
    return true;
}.operator()<hooks::detail::SystemRegistry>();
} // namespace
} // namespace detail
} // namespace playback::audio::exportcap
