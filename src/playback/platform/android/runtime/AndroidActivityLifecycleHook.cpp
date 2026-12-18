#include "playback/platform/android/runtime/AndroidActivityLifecycleHook.h"

#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
#include "playback/utils/Log.h"

#include <dlfcn.h>
#include <jni.h>
#include <link.h>
#include <pl/memory/Hook.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <utility>
#endif

namespace playback::platform::android {

#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
namespace {

struct Methods {
    void* pause{};
    void* resume{};
};

// Bound speculative reads to the image containing GameActivity_register.
size_t available(dl_phdr_info const& image, uintptr_t address, unsigned flags) {
    for (size_t i = 0; i < image.dlpi_phnum; ++i) {
        auto const& ph = image.dlpi_phdr[i];
        if (ph.p_type != PT_LOAD || (ph.p_flags & flags) != flags) {
            continue;
        }
        auto const offset = address - (image.dlpi_addr + ph.p_vaddr);
        if (offset < ph.p_memsz) {
            return ph.p_memsz - offset;
        }
    }
    return 0;
}

template <size_t N>
bool matches(dl_phdr_info const& image, char const* value, char const (&expected)[N]) {
    return available(image, reinterpret_cast<uintptr_t>(value), PF_R) >= N && std::memcmp(value, expected, N) == 0;
}

Methods readMethods(dl_phdr_info const& image, uintptr_t address, size_t count) {
    if (address % alignof(JNINativeMethod) || available(image, address, PF_R) < count * sizeof(JNINativeMethod)) {
        return {};
    }
    auto const* table = reinterpret_cast<JNINativeMethod const*>(address);
    Methods     result;
    for (size_t i = 0; i < count; ++i) {
        auto const& method = table[i];
        auto const  fn     = reinterpret_cast<uintptr_t>(method.fnPtr);
        if (!fn || fn % 4 || available(image, fn, PF_X) < 4 || !matches(image, method.signature, "(J)V")) {
            continue;
        }
        if (matches(image, method.name, "onPauseNative")) {
            result.pause = method.fnPtr;
        } else if (matches(image, method.name, "onResumeNative")) {
            result.resume = method.fnPtr;
        }
    }
    return result;
}

Methods scanRegister(dl_phdr_info const& image, uintptr_t entry) {
    auto const* code = reinterpret_cast<uint32_t const*>(entry);
    auto const  size = std::min<size_t>(1024, available(image, entry, PF_R | PF_X) / sizeof(uint32_t));
    for (size_t i = 0; i < size; ++i) {
        auto const insn = code[i];
        // LDR Xt, [Xn, #offsetof(JNINativeInterface, RegisterNatives)]
        if ((insn & 0xffc00000u) != 0xf9400000u || ((insn >> 10) & 0xfffu) != 0x6b8u / 8u) {
            continue;
        }
        auto const begin = i < 16 ? 0 : i - 16;
        auto const end   = std::min(size, i + 5);
        uintptr_t  page  = 0;
        uintptr_t  table = 0;
        unsigned   count = 0;
        for (size_t j = begin; j < end; ++j) {
            auto const op = code[j];
            if ((op & 0x9f00001fu) == 0x90000002u) { // ADRP X2, page
                auto const imm21 = ((op >> 3) & 0x1ffffcu) | ((op >> 29) & 3u);
                auto const pages = static_cast<int64_t>(imm21 ^ 0x100000u) - 0x100000;
                page             = (reinterpret_cast<uintptr_t>(code + j) & ~uintptr_t{0xfff}) + pages * 4096;
                table            = 0;
            } else if (page && (op & 0xffc003ffu) == 0x91000042u) { // ADD X2, X2, #lo12
                table = page + ((op >> 10) & 0xfffu);
                page  = 0;
            } else if ((op & 0xffe0001fu) == 0x52800003u) { // MOVZ W3, #count
                count = (op >> 5) & 0xffffu;
            } else {
                continue;
            }
            if (table && count >= 1 && count <= 128) {
                auto const methods = readMethods(image, table, count);
                if (methods.pause && methods.resume && methods.pause != methods.resume) {
                    return methods;
                }
            }
        }
    }
    return {};
}

Methods discoverMethods() {
    void* lib = ::dlopen("libminecraftpe.so", RTLD_NOW | RTLD_NOLOAD);
    void* sym = lib ? ::dlsym(lib, "GameActivity_register") : nullptr;
    if (!sym) {
        sym = ::dlsym(RTLD_DEFAULT, "GameActivity_register");
    }
    struct Search {
        uintptr_t entry;
        Methods   methods;
    } search{reinterpret_cast<uintptr_t>(sym), {}};
    if (sym && search.entry % 4 == 0) {
        ::dl_iterate_phdr(
            [](dl_phdr_info* image, size_t, void* data) {
                auto& query = *static_cast<Search*>(data);
                if (!available(*image, query.entry, PF_X)) {
                    return 0;
                }
                query.methods = scanRegister(*image, query.entry);
                return 1;
            },
            &search
        );
    }
    if (lib) {
        ::dlclose(lib);
    }
    return search.methods;
}

std::mutex              gDispatchMutex;
std::condition_variable gDispatchChanged;
std::atomic<unsigned>   gActiveDetourCalls{0};
unsigned                gActiveTrampolineCalls{};
bool                    gUnhooking{};
thread_local int        gLifecycleDepth{};

} // namespace

struct AndroidActivityLifecycleHook::State {
    using Native = void (*)(JNIEnv*, jobject, jlong);

    struct Endpoint {
        void*                 target{};
        void*                 original{};
        void*                 detour{};
        std::function<void()> callback;

        bool attach(void* address, Native entry, std::function<void()> handler) {
            target   = address;
            callback = std::move(handler);
            auto* fn = reinterpret_cast<pl::memory::FuncPtr>(entry);
            if (pl::memory::hook(target, fn, &original, pl::memory::HookPriority::Normal) != 0) {
                return false;
            }
            detour = fn;
            return __atomic_load_n(&original, __ATOMIC_ACQUIRE) != nullptr;
        }

        bool detach() {
            if (detour && !pl::memory::unhook(target, detour)) {
                return false;
            }
            detour = nullptr;
            __atomic_store_n(&original, nullptr, __ATOMIC_RELEASE);
            return true;
        }
    } pause, resume;

    static inline std::weak_ptr<State> active;
    bool                               stopping{false};
    bool                               draining{false};

    static void dispatch(bool pausing, JNIEnv* env, jobject thiz, jlong handle) {
        // Include detours already waiting on the dispatch lock in the drain.
        struct Guard {
            bool usedTrampoline{};
            Guard() { ++gActiveDetourCalls; }
            ~Guard() {
                --gLifecycleDepth;
                std::lock_guard lock(gDispatchMutex);
                bool const      lastLease = usedTrampoline && --gActiveTrampolineCalls == 0;
                if (--gActiveDetourCalls == 0 || lastLease) {
                    gDispatchChanged.notify_all();
                }
            }
        } guard;
        std::unique_lock lock(gDispatchMutex);
        // A nested call must be able to complete its parent's trampoline lease.
        gDispatchChanged.wait(lock, [] { return !gUnhooking || gLifecycleDepth > 0; });
        auto state = active.lock();
        if (!state) {
            lock.unlock();
            ++gLifecycleDepth;
            return;
        }
        auto& endpoint       = pausing ? state->pause : state->resume;
        guard.usedTrampoline = endpoint.detour != nullptr;
        if (guard.usedTrampoline) {
            ++gActiveTrampolineCalls;
        }
        auto* original = guard.usedTrampoline ? __atomic_load_n(&endpoint.original, __ATOMIC_ACQUIRE) : endpoint.target;
        lock.unlock();
        ++gLifecycleDepth;
        auto notify = [&] {
            try {
                std::unique_lock callbackLock(gDispatchMutex);
                if (!guard.usedTrampoline || state->stopping || !endpoint.callback) {
                    return;
                }
                auto callback = endpoint.callback;
                callbackLock.unlock();
                callback();
            } catch (...) {
                // A mod callback must never interrupt the Java activity lifecycle.
            }
        };
        if (pausing) {
            notify();
        }
        if (original) {
            reinterpret_cast<Native>(original)(env, thiz, handle);
        }
        if (!pausing) {
            notify();
        }
    }

    static void onPauseDetour(JNIEnv* env, jobject thiz, jlong handle) { dispatch(true, env, thiz, handle); }
    static void onResumeDetour(JNIEnv* env, jobject thiz, jlong handle) { dispatch(false, env, thiz, handle); }
};

AndroidActivityLifecycleHook::~AndroidActivityLifecycleHook() {
    if (!uninstall() && mState) {
        // Even destruction inside a callback must prevent future admission before pinning.
        std::lock_guard lock(gDispatchMutex);
        mState->stopping = true;
        (void)new std::shared_ptr<State>(std::move(mState));
    }
}

bool AndroidActivityLifecycleHook::install(std::function<void()> onPause, std::function<void()> onResume) {
    if (gLifecycleDepth > 0) {
        return false;
    }
    auto const methods = discoverMethods();
    if (!methods.pause || !methods.resume) {
        return false;
    }
    std::unique_lock lock(gDispatchMutex);
    if (auto active = State::active.lock()) {
        return active == mState && !active->stopping;
    }
    mState        = std::make_shared<State>();
    State::active = mState;
    if (!mState->pause.attach(methods.pause, &State::onPauseDetour, std::move(onPause))
        || !mState->resume.attach(methods.resume, &State::onResumeDetour, std::move(onResume))) {
        mState->stopping = true;
        lock.unlock();
        (void)uninstall(); // Roll back a partially attached pair through the checked drain.
        return false;
    }
    return true;
}

bool AndroidActivityLifecycleHook::uninstall() {
    if (gLifecycleDepth > 0) {
        return false;
    }
    std::unique_lock lock(gDispatchMutex);
    if (!mState) {
        return true;
    }
    if (mState->draining) {
        return false;
    }
    auto state      = mState;
    state->draining = true;
    state->stopping = true;
    // Release callback captures outside the dispatch lock.
    auto       pauseCallback  = std::move(state->pause.callback);
    auto       resumeCallback = std::move(state->resume.callback);
    using namespace std::chrono_literals;
    auto const deadline = std::chrono::steady_clock::now() + 1000ms;
    // PreLoader frees the last trampoline inside unhook, before it returns.
    gUnhooking               = true;
    bool const idle          = gDispatchChanged.wait_until(lock, deadline, [] { return gActiveTrampolineCalls == 0; });
    bool const pauseRemoved  = idle && state->pause.detach();
    bool const resumeRemoved = idle && state->resume.detach();
    gUnhooking               = false;
    gDispatchChanged.notify_all();
    if (!pauseRemoved || !resumeRemoved
        || !gDispatchChanged.wait_until(lock, deadline, [] { return gActiveDetourCalls.load() == 0; })) {
        state->draining   = false;
        auto const active = gActiveDetourCalls.load();
        lock.unlock();
        log::error(
            game::activeContext(),
            "AndroidActivityLifecycleHook: retaining state (pauseRemoved={}, resumeRemoved={}, active={})",
            pauseRemoved,
            resumeRemoved,
            active
        );
        return false;
    }
    if (mState == state) {
        State::active.reset();
        mState.reset();
    }
    lock.unlock();
    return true;
}

bool AndroidActivityLifecycleHook::isInstalled() const noexcept {
    std::lock_guard lock(gDispatchMutex);
    return mState && !mState->stopping;
}

bool AndroidActivityLifecycleHook::hasRetainedState() const noexcept {
    std::lock_guard lock(gDispatchMutex);
    return mState != nullptr;
}

#else

AndroidActivityLifecycleHook::~AndroidActivityLifecycleHook() = default;
bool AndroidActivityLifecycleHook::install(std::function<void()>, std::function<void()>) { return false; }
bool AndroidActivityLifecycleHook::uninstall() { return true; }
bool AndroidActivityLifecycleHook::isInstalled() const noexcept { return false; }
bool AndroidActivityLifecycleHook::hasRetainedState() const noexcept { return false; }

#endif

} // namespace playback::platform::android
