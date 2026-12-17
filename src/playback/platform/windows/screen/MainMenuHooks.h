#pragma once

#include <atomic>
#include <cstddef>
#include <utility>

namespace playback::screen {

[[nodiscard]] bool hookMainMenu(bool enable);
[[nodiscard]] bool isMainMenuHooksReady() noexcept;

namespace detail {

// ScreenController has no matching unregister API. Count both the callable stored by
// Bedrock (including its DLL-resident deleter) and each invocation: a handler can
// synchronously close its own screen. Never wait for the UI thread during disable.
class ScreenCallbackGate {
    std::atomic<bool>        mActive{};
    std::atomic<std::size_t> mOutstanding{};

public:
    class Lease {
        ScreenCallbackGate& mGate;

    public:
        explicit Lease(ScreenCallbackGate& gate) noexcept : mGate(gate) { ++mGate.mOutstanding; }
        Lease(Lease const& other) noexcept : Lease(other.mGate) {}
        ~Lease() { --mGate.mOutstanding; }

        explicit operator bool() const noexcept { return mGate.active(); }
    };

    [[nodiscard]] bool active() const noexcept { return mActive.load(); }
    [[nodiscard]] bool idle() const noexcept { return mOutstanding.load() == 0; }
    void               open() noexcept { mActive.store(true); }
    void               close() noexcept { mActive.store(false); }

    template <class F>
    auto wrap(F fn) {
        return [retained = Lease(*this), fn = std::move(fn)](auto&&... args) {
            Lease call(retained);
            if (!call) return decltype(fn(std::forward<decltype(args)>(args)...)){};
            return fn(std::forward<decltype(args)>(args)...);
        };
    }
};

} // namespace detail

} // namespace playback::screen
