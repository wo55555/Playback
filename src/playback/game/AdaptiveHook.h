#pragma once

#include "ll/api/memory/Hook.h"

#include <cstdint>
#include <utility>

namespace playback::game {

// CRTP member-function hook base usable inside templates and `if constexpr` branches.
// Equivalent at runtime to LL_TYPE_INSTANCE_HOOK without macro namespace-scope limits.
template <typename Derived, typename ClassT, ll::memory::HookPriority Priority, typename FnSig>
struct MemberHookBase;

template <typename Derived, typename ClassT, ll::memory::HookPriority Priority, typename Ret, typename... Args>
struct MemberHookBase<Derived, ClassT, Priority, Ret(Args...)> : public ClassT {
    using OriginFn = Ret (ClassT::*)(Args...);

    inline static ll::memory::FuncPtr target{};
    inline static OriginFn            original{};

    template <typename... CallArgs>
    Ret origin(CallArgs&&... args) {
        return (this->*original)(std::forward<CallArgs>(args)...);
    }

    static int hook(bool suspendThreads = true) {
        if (!target) {
            target = ll::memory::resolveIdentifier<OriginFn>(Derived::identifier());
        }
        if (!target) return -1;
        return ll::memory::hookEx(
            target,
            ll::memory::toFuncPtr(&Derived::detour),
            reinterpret_cast<ll::memory::FuncPtr*>(&original),
            Priority,
            ll::memory::RegisterSaveOptions::SaveNone,
            suspendThreads
        );
    }

    static bool unhook(bool suspendThreads = true) {
        if (!target) return false;
        return ll::memory::unhook(target, ll::memory::toFuncPtr(&Derived::detour), suspendThreads);
    }

    static void resetTarget() noexcept { target = nullptr; }
};

template <typename Derived, typename ClassT, ll::memory::HookPriority Priority, typename Ret, typename... Args>
struct MemberHookBase<Derived, ClassT, Priority, Ret(Args...) const> : public ClassT {
    using OriginFn = Ret (ClassT::*)(Args...) const;

    inline static ll::memory::FuncPtr target{};
    inline static OriginFn            original{};

    template <typename... CallArgs>
    Ret origin(CallArgs&&... args) const {
        return (static_cast<ClassT const*>(this)->*original)(std::forward<CallArgs>(args)...);
    }

    static int hook(bool suspendThreads = true) {
        if (!target) {
            target = ll::memory::resolveIdentifier<OriginFn>(Derived::identifier());
        }
        if (!target) return -1;
        return ll::memory::hookEx(
            target,
            ll::memory::toFuncPtr(&Derived::detour),
            reinterpret_cast<ll::memory::FuncPtr*>(&original),
            Priority,
            ll::memory::RegisterSaveOptions::SaveNone,
            suspendThreads
        );
    }

    static bool unhook(bool suspendThreads = true) {
        if (!target) return false;
        return ll::memory::unhook(target, ll::memory::toFuncPtr(&Derived::detour), suspendThreads);
    }

    static void resetTarget() noexcept { target = nullptr; }
};

// CRTP static/free-function hook base usable inside templates and `if constexpr` branches.
// Equivalent at runtime to LL_STATIC_HOOK / LL_TYPE_STATIC_HOOK.
template <typename Derived, ll::memory::HookPriority Priority, typename FnSig>
struct StaticHookBase;

template <typename Derived, ll::memory::HookPriority Priority, typename Ret, typename... Args>
struct StaticHookBase<Derived, Priority, Ret(Args...)> {
    using OriginFn = Ret (*)(Args...);

    inline static ll::memory::FuncPtr target{};
    inline static OriginFn            original{};

    template <typename... CallArgs>
    static Ret origin(CallArgs&&... args) {
        return original(std::forward<CallArgs>(args)...);
    }

    static int hook(bool suspendThreads = true) {
        if (!target) {
            target = ll::memory::resolveIdentifier<OriginFn>(Derived::identifier());
        }
        if (!target) return -1;
        return ll::memory::hookEx(
            target,
            ll::memory::toFuncPtr(&Derived::detour),
            reinterpret_cast<ll::memory::FuncPtr*>(&original),
            Priority,
            ll::memory::RegisterSaveOptions::SaveNone,
            suspendThreads
        );
    }

    static bool unhook(bool suspendThreads = true) {
        if (!target) return false;
        return ll::memory::unhook(target, ll::memory::toFuncPtr(&Derived::detour), suspendThreads);
    }

    static void resetTarget() noexcept { target = nullptr; }
};

} // namespace playback::game
