#pragma once

#include "playback/ports/PlatformHost.h"

#include "ll/api/memory/Memory.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>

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

// Pausing every thread can catch one holding the heap lock, so the slot is swapped in place.
[[nodiscard]] inline bool setVtableSlot(void** vtable, size_t index, void* function) {
    return playback::ports::platformHost().patchVtableSlot(&vtable[index], function, nullptr);
}

template <typename FnPtr>
class VtableSlotPatcher {
public:
    [[nodiscard]] bool empty() const {
        std::shared_lock lock(mMutex);
        return mActiveWrapped.empty();
    }

    [[nodiscard]] FnPtr findOriginal(void** vtable) const {
        if (!vtable) return nullptr;
        std::shared_lock lock(mMutex);
        auto const       it = mOriginals.find(vtable);
        return it != mOriginals.end() ? it->second : nullptr;
    }

    bool wrap(void** vtable, size_t slotIndex, FnPtr detour) {
        if (!vtable || !detour) return false;
        auto* const detourPtr = reinterpret_cast<void*>(detour);
        if (std::atomic_ref<void*>(vtable[slotIndex]).load(std::memory_order_acquire) == detourPtr) {
            return true;
        }
        std::unique_lock lock(mMutex);
        void* const      current = std::atomic_ref<void*>(vtable[slotIndex]).load(std::memory_order_acquire);
        if (current == detourPtr) {
            mActiveWrapped.insert(vtable);
            return true;
        }
        auto const [it, inserted] = mOriginals.try_emplace(vtable, reinterpret_cast<FnPtr>(current));
        if (!setVtableSlot(vtable, slotIndex, detourPtr)) {
            if (inserted) mOriginals.erase(it);
            return false;
        }
        mActiveWrapped.insert(vtable);
        return true;
    }

    void unwrapAll(size_t slotIndex, FnPtr detour) {
        std::unique_lock lock(mMutex);
        if (mActiveWrapped.empty()) return;
        auto* const detourPtr = reinterpret_cast<void*>(detour);
        for (auto it = mActiveWrapped.begin(); it != mActiveWrapped.end();) {
            void** const vtable = *it;
            auto const   origIt = mOriginals.find(vtable);
            if (origIt == mOriginals.end()) {
                it = mActiveWrapped.erase(it);
                continue;
            }
            void* const current = std::atomic_ref<void*>(vtable[slotIndex]).load(std::memory_order_acquire);
            if (current != detourPtr || setVtableSlot(vtable, slotIndex, reinterpret_cast<void*>(origIt->second))) {
                it = mActiveWrapped.erase(it);
            } else {
                ++it;
            }
        }
    }

private:
    mutable std::shared_mutex         mMutex;
    std::unordered_map<void**, FnPtr> mOriginals;
    std::unordered_set<void**>        mActiveWrapped;
};

} // namespace playback::runtime
