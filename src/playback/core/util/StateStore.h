#pragma once

#include <algorithm>
#include <cstdint>
#include <functional>
#include <type_traits>
#include <utility>
#include <vector>

namespace playback::core::util {

template <typename T>
class StateStore {
public:
    using Listener       = std::function<void(T const&)>;
    using SubscriptionId = std::uint64_t;

    explicit StateStore(T initial = {}) : mValue(std::move(initial)) {}

    [[nodiscard]] T const&      value() const noexcept { return mValue; }
    [[nodiscard]] std::uint64_t version() const noexcept { return mVersion; }

    void set(T next) {
        mValue = std::move(next);
        ++mVersion;
        notify();
    }

    template <typename Fn>
    void update(Fn&& fn) {
        using Result = std::invoke_result_t<Fn, T&>;
        if constexpr (std::is_same_v<Result, bool>) {
            if (std::forward<Fn>(fn)(mValue)) {
                ++mVersion;
                notify();
            }
        } else {
            std::forward<Fn>(fn)(mValue);
            ++mVersion;
            notify();
        }
    }

    [[nodiscard]] SubscriptionId subscribe(Listener listener) {
        SubscriptionId const id = mNextId++;
        mListeners.push_back(ListenerEntry{id, std::move(listener)});
        return id;
    }

    void unsubscribe(SubscriptionId id) {
        std::erase_if(mListeners, [id](ListenerEntry const& entry) { return entry.id == id; });
    }

private:
    struct ListenerEntry {
        SubscriptionId id{};
        Listener       listener;
    };

    [[nodiscard]] bool isSubscribed(SubscriptionId id) const noexcept {
        return std::any_of(mListeners.begin(), mListeners.end(), [id](ListenerEntry const& entry) {
            return entry.id == id;
        });
    }

    void notify() {
        if (mListeners.empty()) return;
        auto const snapshot = mListeners;
        for (auto const& entry : snapshot) {
            if (!isSubscribed(entry.id)) continue;
            if (entry.listener) entry.listener(mValue);
        }
    }

    T                          mValue{};
    std::uint64_t              mVersion{0};
    SubscriptionId             mNextId{1};
    std::vector<ListenerEntry> mListeners;
};

} // namespace playback::core::util
