#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

namespace playback::core::events {

namespace detail {
template <class... Args> class Channel;
}

class Subscription {
public:
    Subscription() noexcept = default;
    explicit Subscription(std::function<void()> unsubscribe) noexcept : mUnsubscribe(std::move(unsubscribe)) {}
    Subscription(Subscription const&) = delete;
    Subscription& operator=(Subscription const&) = delete;

    Subscription(Subscription&& other) noexcept
    : mUnsubscribe(std::exchange(other.mUnsubscribe, nullptr)), mActive(std::move(other.mActive)) {}

    Subscription& operator=(Subscription&& other) noexcept {
        if (this != &other) {
            reset();
            mUnsubscribe = std::exchange(other.mUnsubscribe, nullptr);
            mActive = std::move(other.mActive);
        }
        return *this;
    }

    ~Subscription() noexcept { reset(); }

    // Abandon the handle without touching the channel or its active snapshots.
    void detach() noexcept {
        mUnsubscribe = nullptr;
        mActive.reset();
    }

    void reset() noexcept {
        auto unsubscribe = std::exchange(mUnsubscribe, nullptr);
        mActive.reset();
        if (!unsubscribe) return;
        try {
            unsubscribe();
        } catch (...) {
            // Destruction must remain safe even if a custom unsubscribe action throws.
        }
    }

    [[nodiscard]] bool active() const noexcept {
        if (!mUnsubscribe) return false;
        if (!mActive) return true;
        auto flag = mActive->lock();
        return flag && flag->load(std::memory_order_acquire);
    }

    explicit operator bool() const noexcept { return active(); }

private:
    template <class... Args> friend class detail::Channel;
    std::function<void()> mUnsubscribe;
    std::optional<std::weak_ptr<std::atomic<bool>>> mActive;
};

namespace detail {

template <class... Args> class Channel {
    using Callback = std::function<void(Args...)>;
    struct Entry {
        std::uint64_t id{};
        std::atomic<bool> active{true};
        Callback fn;
    };
    using Snapshot = std::vector<std::shared_ptr<Entry>>;
    using View = std::shared_ptr<Snapshot const>;

    struct State {
        mutable std::mutex mutex;
        View snapshot;
        std::uint64_t nextId{};

        // The last state owner needs no lock. Retire entries still held by dispatches.
        ~State() {
            if (!snapshot) return;
            for (auto const& entry : *snapshot) entry->active.store(false, std::memory_order_release);
        }

        [[nodiscard]] View read() const noexcept {
            std::lock_guard lock(mutex);
            return snapshot;
        }

        void unsubscribe(std::uint64_t id) {
            // Release retired callbacks after unlocking: their captures can own subscriptions.
            View retired;
            std::lock_guard lock(mutex);
            if (!snapshot) return;
            for (auto const& entry : *snapshot) {
                if (entry->id != id) continue;
                // Even if cloning fails, older dispatches must skip this callback.
                entry->active.store(false, std::memory_order_release);
                auto next = std::make_shared<Snapshot>();
                next->reserve(snapshot->size() - 1);
                for (auto const& item : *snapshot) {
                    if (item->active.load(std::memory_order_acquire)) next->push_back(item);
                }
                retired = std::exchange(snapshot, std::move(next));
                return;
            }
        }
    };

    std::shared_ptr<State> mState = std::make_shared<State>();

public:
    Channel() = default;
    Channel(Channel const&) = delete;
    Channel& operator=(Channel const&) = delete;

    [[nodiscard]] Subscription subscribe(Callback cb) {
        if (!cb) return {};
        auto entry = std::make_shared<Entry>();
        entry->fn = std::move(cb);
        std::lock_guard lock(mState->mutex);
        entry->id = mState->nextId++;
        auto next = mState->snapshot ? std::make_shared<Snapshot>(*mState->snapshot) : std::make_shared<Snapshot>();
        next->push_back(entry);
        Subscription token([weak = std::weak_ptr<State>(mState), id = entry->id] {
            if (auto state = weak.lock()) state->unsubscribe(id);
        });
        token.mActive.emplace(std::shared_ptr<std::atomic<bool>>(entry, &entry->active));
        mState->snapshot = std::move(next);
        return token;
    }

    void publish(Args... args) const {
        auto snap = mState->read();
        if (!snap) return;
        for (auto const& entry : *snap) {
            if (entry->active.load(std::memory_order_acquire)) entry->fn(args...);
        }
    }

    void clear() noexcept {
        View retired;
        std::lock_guard lock(mState->mutex);
        retired = std::move(mState->snapshot);
        if (!retired) return;
        for (auto const& entry : *retired) entry->active.store(false, std::memory_order_release);
    }

    [[nodiscard]] std::size_t subscriberCount() const noexcept {
        auto snap = mState->read();
        std::size_t count = 0;
        if (snap) {
            for (auto const& entry : *snap) count += entry->active.load(std::memory_order_acquire);
        }
        return count;
    }
};

} // namespace detail
} // namespace playback::core::events
