#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <thread>
#include <utility>

namespace playback::screen {

[[nodiscard]] bool hookMainMenu(bool enable);
[[nodiscard]] bool isMainMenuHooksReady() noexcept;

namespace detail {

// Bedrock can retain handlers past disable (the DLL stays mapped). Those bindings
// block reinstallation, but only executing calls must drain before state teardown.
class ScreenCallbackGate {
    std::atomic<bool>        mActive{};
    std::atomic<std::size_t> mRetained{};
    std::atomic<std::size_t> mInFlight{};

public:
    class CallScope {
        ScreenCallbackGate* mGate{};

    public:
        explicit CallScope(ScreenCallbackGate& gate) noexcept {
            if (!gate.active()) return;
            // Publish before rechecking: either close wins or the drain sees this call.
            ++gate.mInFlight;
            if (gate.active()) mGate = &gate;
            else --gate.mInFlight;
        }
        CallScope(CallScope const&)            = delete;
        CallScope& operator=(CallScope const&) = delete;
        ~CallScope() {
            if (mGate) --mGate->mInFlight;
        }

        // Hooks also check this after origin(), which may have triggered shutdown.
        explicit operator bool() const noexcept { return mGate && mGate->active(); }
    };

    [[nodiscard]] CallScope enterCall() noexcept { return CallScope(*this); }

    class Lease {
        ScreenCallbackGate& mGate;

    public:
        explicit Lease(ScreenCallbackGate& gate) noexcept : mGate(gate) { ++mGate.mRetained; }
        Lease(Lease const& other) noexcept : Lease(other.mGate) {}
        ~Lease() { --mGate.mRetained; }

        [[nodiscard]] CallScope enterCall() const noexcept { return mGate.enterCall(); }
    };

    [[nodiscard]] Lease acquireRetained() noexcept { return Lease(*this); }
    [[nodiscard]] bool  active() const noexcept { return mActive.load(); }
    [[nodiscard]] bool  idle() const noexcept { return mInFlight.load() == 0 && mRetained.load() == 0; }
    void                open() noexcept { mActive.store(true); }
    void                close() noexcept { mActive.store(false); }

    [[nodiscard]] bool
    waitCallsIdle(std::chrono::milliseconds timeout = std::chrono::milliseconds{250}) const noexcept {
        auto const deadline = std::chrono::steady_clock::now() + timeout;
        while (mInFlight.load() != 0) {
            if (std::chrono::steady_clock::now() >= deadline) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
        return true;
    }

    template <class F>
    auto wrap(F fn) {
        return [retained = acquireRetained(), fn = std::move(fn)](auto&&... args) {
            auto call = retained.enterCall();
            if (!call) return decltype(fn(std::forward<decltype(args)>(args)...)){};
            return fn(std::forward<decltype(args)>(args)...);
        };
    }
};

} // namespace detail

} // namespace playback::screen
