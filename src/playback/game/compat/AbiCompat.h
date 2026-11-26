#pragma once

#include <bit>
#include <cstdint>
#include <cstring>
#include <type_traits>
#include <utility>

#if defined(_WIN32) && !defined(_M_ARM64)
#define PB_F_CALLBACK __stdcall
#else
#define PB_F_CALLBACK
#endif

#if defined(_WIN32)
#define PB_CDECL __cdecl
#else
#define PB_CDECL
#endif

#if defined(_MSC_VER) && defined(_M_X64)
#define PB_ABI_MSVC_X64_SRET 1
#else
#define PB_ABI_MSVC_X64_SRET 0
#endif

namespace playback::game::compat {

// Constructs a non-virtual member function pointer from a raw code address across ABIs:
//   - Microsoft x64 ABI (single inheritance): 1 pointer word (`sizeof(MemFn) == sizeof(uintptr_t)`).
//   - Itanium C++ ABI / ARM64: 2 pointer words `{ptr = addr, adj = 0}` (`sizeof(MemFn) == 2 * sizeof(uintptr_t)`).
template <class MemFn>
    requires std::is_member_function_pointer_v<MemFn>
[[nodiscard]] inline MemFn makeMemberFnPtr(uintptr_t addr) noexcept {
    static_assert(
        sizeof(MemFn) == sizeof(uintptr_t) || sizeof(MemFn) == 2 * sizeof(uintptr_t),
        "Unsupported member function pointer layout"
    );
    if constexpr (sizeof(MemFn) == sizeof(uintptr_t)) {
        return std::bit_cast<MemFn>(addr);
    } else {
        struct ItaniumMemFn {
            uintptr_t ptr;
            uintptr_t adj;
        };
        static_assert(sizeof(ItaniumMemFn) == sizeof(MemFn));
        ItaniumMemFn raw{addr, 0};
        MemFn        fn{};
        std::memcpy(&fn, &raw, sizeof(fn));
        return fn;
    }
}

// Abstracts `sret` calling convention differences for virtual/member detours returning non-trivial/oversized UDTs
// such as `Bedrock::Result<void>`:
//   - Microsoft x64 ABI (`_MSC_VER && _M_X64`): `this` is passed in `RCX` and the caller-allocated `sret` pointer is
//     passed as a hidden 2nd parameter in `RDX` (and returned in `RAX`), whereas a free function returning `Ret` by
//     value would put `sret` in `RCX` and `this` in `RDX`. Detours therefore use `Ret* (*)(Obj*, Ret*, Args...)`.
//   - Itanium C++ ABI / AAPCS64 (ARM64): `sret` uses a dedicated indirect result register (`X8`), so a free function
//     `Ret (*)(Obj*, Args...)` matches the member function ABI directly.
template <class Ret, class Obj, class... Args>
struct MemberSret {
#if PB_ABI_MSVC_X64_SRET
    using FnPtr         = Ret* (*)(Obj*, Ret*, Args...);
    using ReturnStorage = Ret&;

    struct Origin {
        Obj* self;
        Ret* sret;

        Ret& operator()(FnPtr original, Args... args) const {
            return *original(self, sret, std::forward<Args>(args)...);
        }
    };

    template <ReturnStorage (*Handler)(Obj*, Origin const&, Args...)>
    static Ret* detour(Obj* self, Ret* sret, Args... args) {
        (void)Handler(self, Origin{self, sret}, std::forward<Args>(args)...);
        return sret;
    }
#else
    using FnPtr         = Ret (*)(Obj*, Args...);
    using ReturnStorage = Ret;

    struct Origin {
        Obj* self;

        Ret operator()(FnPtr original, Args... args) const {
            return original(self, std::forward<Args>(args)...);
        }
    };

    template <ReturnStorage (*Handler)(Obj*, Origin const&, Args...)>
    static Ret detour(Obj* self, Args... args) {
        return Handler(self, Origin{self}, std::forward<Args>(args)...);
    }
#endif
};

} // namespace playback::game::compat
