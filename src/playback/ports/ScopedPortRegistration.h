#pragma once

#include <type_traits>
#include <utility>

namespace playback::ports {

template <typename T>
bool unregisterPortIfOwner(
    std::type_identity_t<T>* expected,
    T* (*getter)() noexcept,
    void (*setter)(T*) noexcept
) noexcept {
    if (!expected || !getter || !setter || getter() != expected) {
        return false;
    }
    setter(nullptr);
    return true;
}

template <typename T>
class ScopedPortRegistration {
public:
    using Getter = T* (*)() noexcept;
    using Setter = void (*)(T*) noexcept;

    ScopedPortRegistration() noexcept = default;

    ScopedPortRegistration(std::type_identity_t<T>* impl, Getter getter, Setter setter) noexcept
    : mImpl(impl),
      mGetter(getter),
      mSetter(setter) {
        if (mImpl && mSetter) {
            mSetter(mImpl);
        }
    }

    ~ScopedPortRegistration() noexcept { reset(); }

    ScopedPortRegistration(ScopedPortRegistration const&)            = delete;
    ScopedPortRegistration& operator=(ScopedPortRegistration const&) = delete;

    ScopedPortRegistration(ScopedPortRegistration&& other) noexcept
    : mImpl(std::exchange(other.mImpl, nullptr)),
      mGetter(std::exchange(other.mGetter, nullptr)),
      mSetter(std::exchange(other.mSetter, nullptr)) {}

    ScopedPortRegistration& operator=(ScopedPortRegistration&& other) noexcept {
        if (this != &other) {
            reset();
            mImpl   = std::exchange(other.mImpl, nullptr);
            mGetter = std::exchange(other.mGetter, nullptr);
            mSetter = std::exchange(other.mSetter, nullptr);
        }
        return *this;
    }

    void reset() noexcept {
        (void)unregisterPortIfOwner(mImpl, mGetter, mSetter);
        mImpl = nullptr;
    }

    [[nodiscard]] T* get() const noexcept { return mImpl; }

    [[nodiscard]] explicit operator bool() const noexcept { return mImpl != nullptr; }

private:
    T*     mImpl{nullptr};
    Getter mGetter{nullptr};
    Setter mSetter{nullptr};
};

} // namespace playback::ports
