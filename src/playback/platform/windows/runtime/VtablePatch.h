#pragma once

#include "ll/api/memory/Memory.h"

#include <Windows.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <type_traits>
#include <unordered_map>

namespace playback::runtime {

// Decodes an x64 MSVC or clang-cl virtual-call thunk to recover the slot index of a single-inheritance member function.
template <class T>
    requires std::is_member_function_pointer_v<T>
[[nodiscard]] inline std::optional<size_t> resolveVtableIndex(T memberFn) noexcept {
#if defined(_WIN32) && defined(_MSC_VER) && defined(_M_X64)
    if constexpr (sizeof(T) == sizeof(ll::memory::FuncPtr)) {
        auto const* code = reinterpret_cast<uint8_t const*>(ll::memory::toFuncPtr(memberFn));
        if (!code) return std::nullopt;
        // Follow optional E9 <rel32> jump thunks before decoding the x64 vcall stub.
        for (int depth = 0; depth < 8 && code[0] == 0xE9; ++depth) {
            int32_t rel{};
            std::memcpy(&rel, code + 1, sizeof(rel));
            code += 5 + static_cast<ptrdiff_t>(rel);
        }
        // Both MSVC (cl.exe) and clang-cl start with: mov rax, [rcx] (48 8B 01).
        if (code[0] != 0x48 || code[1] != 0x8B || code[2] != 0x01) {
            return std::nullopt;
        }
        auto const slotFromDisp = [](ptrdiff_t disp) noexcept -> std::optional<size_t> {
            if (disp >= 0 && static_cast<size_t>(disp) % sizeof(void*) == 0) {
                return static_cast<size_t>(disp) / sizeof(void*);
            }
            return std::nullopt;
        };
        // MSVC vcall thunk: jmp qword ptr [rax (+ disp)].
        if (code[3] == 0xFF) {
            if (code[4] == 0x20) return size_t{0};
            if (code[4] == 0x60) return slotFromDisp(static_cast<int8_t>(code[5]));
            if (code[4] == 0xA0) {
                int32_t disp{};
                std::memcpy(&disp, code + 5, sizeof(disp));
                return slotFromDisp(disp);
            }
            return std::nullopt;
        }
        // clang-cl vcall thunk: mov rax, [rax (+ disp)] (48 8B 00/40/80) followed by [48] FF E0 (jmp rax).
        if (code[3] == 0x48 && code[4] == 0x8B) {
            ptrdiff_t disp = 0;
            size_t    next = 0;
            if (code[5] == 0x00) {
                next = 6;
            } else if (code[5] == 0x40) {
                disp = static_cast<int8_t>(code[6]);
                next = 7;
            } else if (code[5] == 0x80) {
                int32_t disp32{};
                std::memcpy(&disp32, code + 6, sizeof(disp32));
                disp = disp32;
                next = 10;
            } else {
                return std::nullopt;
            }
            bool const isJmpRax = (code[next] == 0x48 && code[next + 1] == 0xFF && code[next + 2] == 0xE0)
                               || (code[next] == 0xFF && code[next + 1] == 0xE0);
            if (isJmpRax) return slotFromDisp(disp);
        }
    }
#elif defined(__aarch64__) || defined(__x86_64__)
    struct ItaniumMemPtr {
        uintptr_t ptr;
        ptrdiff_t adj;
    };
    static_assert(sizeof(T) == sizeof(ItaniumMemPtr));
    ItaniumMemPtr decoded{};
    std::memcpy(&decoded, &memberFn, sizeof(decoded));
    if ((decoded.ptr & 1u) != 0) {
        uintptr_t const vtableOffset = decoded.ptr - 1u;
        return (vtableOffset % sizeof(void*) == 0) ? std::optional<size_t>{vtableOffset / sizeof(void*)} : std::nullopt;
    }
#endif
    return std::nullopt;
}

// Different hook types can share a protection page. Never pause game threads or exchange a slot unconditionally.
inline std::mutex vtableProtectionMutex;

template <typename FnPtr>
class VtableSlotPatcher {
    struct Entry {
        FnPtr original{};
        bool  wrapped{};
        bool  verifyRestored{};
        DWORD pendingProtection{};

        [[nodiscard]] bool active() const { return wrapped || verifyRestored || pendingProtection != 0; }

        [[nodiscard]] bool restoreProtection(void** slot) {
            if (!pendingProtection) return true;
            DWORD ignored{};
            if (!VirtualProtect(slot, sizeof(void*), pendingProtection, &ignored)) return false;
            pendingProtection = 0;
            return true;
        }

        [[nodiscard]] bool swap(void** slot, void* detour, bool installing) {
            std::lock_guard lock(vtableProtectionMutex);
            // A prior CAS may have succeeded even though the final VirtualProtect failed.
            if (!restoreProtection(slot)) return false;
            auto const originalPtr = reinterpret_cast<void*>(original);
            auto       value       = std::atomic_ref<void*>(*slot);
            if (!installing && !wrapped) {
                if (verifyRestored && value.load(std::memory_order_acquire) != originalPtr) return false;
                verifyRestored = false;
                return true;
            }
            void* expected = installing ? originalPtr : detour;
            if (value.load(std::memory_order_acquire) != expected) return false;
            DWORD previous{};
            if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &previous)) return false;
            pendingProtection   = previous;
            void* const desired = installing ? detour : originalPtr;
            bool const  changed = value.compare_exchange_strong(expected, desired, std::memory_order_acq_rel);
            if (changed) {
                wrapped        = installing;
                verifyRestored = !installing;
            }
            if (!restoreProtection(slot) || !changed || value.load(std::memory_order_acquire) != desired) return false;
            verifyRestored = false;
            return true;
        }
    };

public:
    [[nodiscard]] bool empty() const {
        std::shared_lock lock(mMutex);
        for (auto const& [_, entry] : mEntries) {
            if (entry.active()) return false;
        }
        return true;
    }

    [[nodiscard]] FnPtr findOriginal(void** vtable) const {
        if (!vtable) return nullptr;
        std::shared_lock lock(mMutex);
        auto const       it = mEntries.find(vtable);
        return it != mEntries.end() ? it->second.original : nullptr;
    }

    [[nodiscard]] bool wrap(void** vtable, size_t slotIndex, FnPtr detour) {
        if (!vtable || !detour) return false;
        auto* const detourPtr = reinterpret_cast<void*>(detour);
        if (std::atomic_ref<void*>(vtable[slotIndex]).load(std::memory_order_acquire) == detourPtr) {
            std::shared_lock lock(mMutex);
            auto const       it = mEntries.find(vtable);
            return it != mEntries.end() && it->second.wrapped && !it->second.pendingProtection
                && std::atomic_ref<void*>(vtable[slotIndex]).load(std::memory_order_acquire) == detourPtr;
        }
        std::unique_lock lock(mMutex);
        void* const      current = std::atomic_ref<void*>(vtable[slotIndex]).load(std::memory_order_acquire);
        auto&            entry   = mEntries[vtable];
        if (entry.active()) return entry.wrapped && !entry.pendingProtection && current == detourPtr;
        if (!current || current == detourPtr) return false;
        entry.original = reinterpret_cast<FnPtr>(current);
        return entry.swap(&vtable[slotIndex], detourPtr, true);
    }

    [[nodiscard]] bool unwrapAll(size_t slotIndex, FnPtr detour) {
        std::unique_lock lock(mMutex);
        auto* const detourPtr = reinterpret_cast<void*>(detour);
        bool             restored  = true;
        for (auto& [vtable, entry] : mEntries) {
            if (!entry.active()) continue;
            if (!detour || !entry.original || !entry.swap(&vtable[slotIndex], detourPtr, false)) restored = false;
        }
        return restored;
    }

private:
    mutable std::shared_mutex         mMutex;
    std::unordered_map<void**, Entry> mEntries;
};

} // namespace playback::runtime
