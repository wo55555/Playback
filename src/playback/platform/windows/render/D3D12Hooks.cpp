#include "playback/platform/windows/render/D3D12Hooks.h"

#include "playback/editor/graphics/CameraRenderHooks.h"
#include "playback/exporting/ExportActivity.h"
#include "playback/exporting/OfflineRenderClockHooks.h"
#include "playback/platform/windows/game/field/FieldAccess.h"
#include "playback/platform/windows/game/sym/GameSymbols.h"
#include "playback/platform/windows/game/AdaptiveHook.h"
#include "playback/platform/windows/render/ImGuiRenderer.h"
#include "playback/utils/Log.h"
#include "playback/profiles/ActiveProfile.h"

#include "ll/api/memory/Hook.h"

#include "mc/external/bgfx/Context.h"
#include "mc/external/bgfx/Frame.h"
#include "mc/external/bgfx/RenderDraw.h"
#include "mc/external/bgfx/RendererContextD3D11.h"
#include "mc/external/bgfx/RendererContextD3D12.h"


#include <atomic>
#include <chrono>
#include <concepts>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace playback::editor::graphics {

namespace {

constexpr DWORD DetourWaitTimeoutMsLocal = 2000;

std::atomic<bool> gTimelineHooksStopping{true};
std::atomic<bool> gRendererInitHookStopping{true};
std::atomic<bool> gD3D12RendererActive{false};

std::atomic<uint32_t>   gActiveDetours{};
std::mutex              gActiveDetoursMutex;
std::condition_variable gActiveDetoursChanged;

std::atomic<uint32_t>   gActiveRendererInitDetours{};
std::mutex              gActiveRendererInitDetoursMutex;
std::condition_variable gActiveRendererInitDetoursChanged;
std::mutex              gRendererInitHookMutex;

std::recursive_mutex gTimelineHookMutex;

class ActiveDetour {
public:
    ActiveDetour() { gActiveDetours.fetch_add(1, std::memory_order_acq_rel); }
    ~ActiveDetour() {
        if (gActiveDetours.fetch_sub(1, std::memory_order_acq_rel) == 1) gActiveDetoursChanged.notify_all();
    }
};

class ActiveRendererInitDetour {
public:
    ActiveRendererInitDetour() { gActiveRendererInitDetours.fetch_add(1, std::memory_order_acq_rel); }
    ~ActiveRendererInitDetour() {
        if (gActiveRendererInitDetours.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            gActiveRendererInitDetoursChanged.notify_all();
        }
    }
};

// A failure here repeats every frame, so each distinct message is logged once until a different one comes along.
void logDetourFailure(std::string_view message) noexcept {
    try {
        static std::mutex  mutex;
        static std::string last;
        std::scoped_lock   lock(mutex);
        if (last == message) return;
        last = message;
        playback::log::error(game::activeContext(), "Replay editor frame failed: {}", message);
    } catch (...) {}
}

template <class Callback>
void runDetourInstrumentation(Callback&& callback) noexcept {
    try {
        std::forward<Callback>(callback)();
    } catch (std::exception const& error) {
        logDetourFailure(error.what());
    } catch (...) {
        logDetourFailure("unknown exception");
    }
}


constexpr uint32_t BgfxResetVsync         = 0x00000080u;
constexpr int32_t  BgfxFatalDeviceRemoved = 4;
constexpr int32_t  BgfxFatalCount         = 5;

struct BgfxResolutionLayout {
    uint32_t width{};
    uint32_t height{};
    uint32_t reset{};
};

struct BgfxFatalErrorLayout {
    int32_t type{};
    HRESULT hr{};
};

static_assert(sizeof(BgfxResolutionLayout) == sizeof(bgfx::d3d12::RendererContextD3D12::m_resolution));
static_assert(sizeof(BgfxResolutionLayout) == sizeof(bgfx::d3d11::RendererContextD3D11::m_resolution));
static_assert(sizeof(BgfxFatalErrorLayout) == sizeof(bgfx::d3d12::RendererContextD3D12::m_fatalError));
static_assert(sizeof(BgfxFatalErrorLayout) == sizeof(bgfx::d3d11::RendererContextD3D11::m_fatalError));

BgfxFatalErrorLayout readFatalError(bgfx::FatalError const& error) noexcept {
    BgfxFatalErrorLayout layout{};
    std::memcpy(&layout, &error, sizeof(layout));
    return layout;
}

class ScopedDisableVsync {
public:
    ScopedDisableVsync(bgfx::Resolution* resolution, bool disable) noexcept {
        if (!disable || !resolution || !exporting::isOfflineRenderActivityActive()) return;
        auto* const layout = reinterpret_cast<BgfxResolutionLayout*>(resolution);
        if ((layout->reset & BgfxResetVsync) == 0) return;
        mLayout         = layout;
        mPreviousReset  = layout->reset;
        layout->reset  &= ~BgfxResetVsync;
    }
    ~ScopedDisableVsync() {
        if (mLayout) mLayout->reset = mPreviousReset;
    }
    ScopedDisableVsync(ScopedDisableVsync const&)            = delete;
    ScopedDisableVsync& operator=(ScopedDisableVsync const&) = delete;

private:
    BgfxResolutionLayout* mLayout{};
    uint32_t              mPreviousReset{};
};

void ensureD3D12SwapChainQueue(bgfx::d3d12::RendererContextD3D12* ctx, IDXGISwapChain* swapChain) {
    if (!ctx || !swapChain || getSwapChainQueue(swapChain)) return;
    // m_cmd stores its active ID3D12CommandQueue* at offset 0.
    if (auto* const queuePtr = *reinterpret_cast<IUnknown* const*>(&ctx->m_cmd.get())) {
        ComPtr<ID3D12CommandQueue> queue;
        if (getDirectCommandQueue(queuePtr, queue)) {
            bindSwapChainQueue(swapChain, queue.Get());
        }
    }
}

bool renderPresentFrame(IDXGISwapChain* swapChain) {
    if (!swapChain) return false;
    // A native dimension wait pauses offline rendering mid-export; the export UI must stay on its window-sized layer.
    if (!exporting::isOfflineRenderActivityActive() && !exporting::isExportActivityActive()) {
        return gImGuiRenderer.render(swapChain);
    }
    // Captures before drawing the overlay, so the export frame holds the bare world.
    return gImGuiRenderer.renderExportOverlay(swapChain);
}

// m_renderItem is a union slot array and RenderDraw is only one of its members, so stride comes from the array.
constexpr size_t RenderItemCount  = 65536u;
constexpr size_t RenderItemStride = sizeof(bgfx::Frame::m_renderItem) / RenderItemCount;
static_assert(sizeof(bgfx::Frame::m_renderItem) % RenderItemCount == 0);
static_assert(RenderItemStride >= sizeof(bgfx::RenderDraw));

// Every submission carries exactly one draw with this declaration, overlay or not, so it cannot mark a scene.
constexpr uint32_t SharedVertexDeclIndex  = 4;
constexpr uint32_t InvalidVertexDeclIndex = 0xFFFFu;

uint32_t readRenderItemCount(bgfx::Frame const* render) {
    if (!render) return 0;
    auto const& profile = profiles::activeTargetProfile();
    if (!profile.quirks.bgfxFrameLayoutTrusted) {
        if (auto const off = game::field::offsetOf("bgfx.frame.num_render_items_from_render_item")) {
            return game::field::atOffset<uint32_t>(&render->m_renderItem[0].get(), *off);
        }
    }
    return static_cast<uint32_t>(render->m_numRenderItems);
}

// Only world geometry brings its own vertex formats; measured overlay submissions never do.
exporting::SceneSubmissionKind classifySubmission(bgfx::Frame const* render) {
    if (!render) return exporting::SceneSubmissionKind::OverlayOnly;
    auto const items = readRenderItemCount(render);
    if (items == 0 || items > RenderItemCount) return exporting::SceneSubmissionKind::OverlayOnly;
    auto const* base = reinterpret_cast<std::byte const*>(&render->m_renderItem[0].get());
    for (uint32_t i = 0; i < items; ++i) {
        auto const& draw = *reinterpret_cast<bgfx::RenderDraw const*>(base + i * RenderItemStride);
        auto const  decl = static_cast<uint32_t>(draw.m_stream[0].get().m_decl.get().idx);
        if (decl != InvalidVertexDeclIndex && decl != SharedVertexDeclIndex) {
            return exporting::SceneSubmissionKind::Scene;
        }
    }
    return exporting::SceneSubmissionKind::OverlayOnly;
}

LL_TYPE_INSTANCE_HOOK(
    OfflineRenderSubmitHook,
    ll::memory::HookPriority::Highest,
    bgfx::d3d12::RendererContextD3D12,
    &bgfx::d3d12::RendererContextD3D12::$submit,
    void,
    bgfx::Frame*               render,
    bgfx::ClearQuad&           clearQuad,
    bgfx::TextVideoMemBlitter& textVideoMemBlitter
) {
    ActiveDetour activeDetour;
    auto const   entry = exporting::offlineRenderSceneSubmissionTicket();
    // Only this hook sees the BGFX render thread submit world geometry; updateGraphics returning does not.
    bool const carriesScene = !gTimelineHooksStopping.load(std::memory_order_acquire)
                           && exporting::isOfflineRenderActivityActive()
                           && classifySubmission(render) == exporting::SceneSubmissionKind::Scene;
    origin(render, clearQuad, textVideoMemBlitter);
    useSubmittedCameraProjection();
    // The back buffer is complete here. Its Present only comes with the next frame the game sends, so capturing now
    // spares the export a second pass of the game loop for every frame.
    if (exporting::finishOfflineRenderSceneSubmission(entry, carriesScene)) {
        (void)gImGuiRenderer.captureSubmittedScene();
    }
}

LL_TYPE_INSTANCE_HOOK(
    OfflineRenderSubmitD3D11Hook,
    ll::memory::HookPriority::Highest,
    bgfx::d3d11::RendererContextD3D11,
    &bgfx::d3d11::RendererContextD3D11::$submit,
    void,
    bgfx::Frame*               render,
    bgfx::ClearQuad&           clearQuad,
    bgfx::TextVideoMemBlitter& textVideoMemBlitter
) {
    ActiveDetour activeDetour;
    auto const   entry        = exporting::offlineRenderSceneSubmissionTicket();
    bool const   carriesScene = !gTimelineHooksStopping.load(std::memory_order_acquire)
                           && exporting::isOfflineRenderActivityActive()
                           && classifySubmission(render) == exporting::SceneSubmissionKind::Scene;
    origin(render, clearQuad, textVideoMemBlitter);
    useSubmittedCameraProjection();
    if (exporting::finishOfflineRenderSceneSubmission(entry, carriesScene)) {
        (void)gImGuiRenderer.captureSubmittedScene();
    }
}

LL_TYPE_INSTANCE_HOOK(
    RendererFlipHook,
    ll::memory::HookPriority::Highest,
    bgfx::d3d12::RendererContextD3D12,
    &bgfx::d3d12::RendererContextD3D12::$flip,
    void
) {
    ActiveDetour    activeDetour;
    IDXGISwapChain* swapChain{};
    bool            hadDeviceLost{};
    bool            disableVsync{};
    runDetourInstrumentation([&] {
        auto const fatalError = readFatalError(this->m_fatalError.get());
        hadDeviceLost         = fatalError.type == BgfxFatalDeviceRemoved;
        if (gTimelineHooksStopping.load(std::memory_order_acquire)
            || gRendererInitHookStopping.load(std::memory_order_acquire)) {
            return;
        }
        swapChain = static_cast<IDXGISwapChain*>(this->m_swapChain);
        if (!swapChain || this->m_fatal || fatalError.type < BgfxFatalCount) return;
        gD3D12RendererActive.store(true, std::memory_order_release);
        ensureD3D12SwapChainQueue(this, swapChain);
        (void)renderPresentFrame(swapChain);
        disableVsync = exporting::isOfflineRenderActivityActive();
    });
    {
        ScopedDisableVsync vsyncGuard(&this->m_resolution.get(), disableVsync);
        origin();
    }
    runDetourInstrumentation([&] {
        if (!swapChain || hadDeviceLost) return;
        auto const fatalError = readFatalError(this->m_fatalError.get());
        if (fatalError.type == BgfxFatalDeviceRemoved) {
            gImGuiRenderer.onDeviceLost(swapChain, fatalError.hr);
        }
    });
}

LL_TYPE_INSTANCE_HOOK(
    RendererFlipD3D11Hook,
    ll::memory::HookPriority::Highest,
    bgfx::d3d11::RendererContextD3D11,
    &bgfx::d3d11::RendererContextD3D11::$flip,
    void
) {
    ActiveDetour    activeDetour;
    IDXGISwapChain* swapChain{};
    bool            hadDeviceLost{};
    bool            disableVsync{};
    runDetourInstrumentation([&] {
        auto const fatalError = readFatalError(this->m_fatalError.get());
        hadDeviceLost         = fatalError.type == BgfxFatalDeviceRemoved;
        if (gTimelineHooksStopping.load(std::memory_order_acquire)
            || gRendererInitHookStopping.load(std::memory_order_acquire)) {
            return;
        }
        swapChain = static_cast<IDXGISwapChain*>(this->m_swapChain);
        if (!swapChain || this->m_fatal || !this->m_needPresent || fatalError.type < BgfxFatalCount) return;
        gD3D12RendererActive.store(false, std::memory_order_release);
        (void)renderPresentFrame(swapChain);
        disableVsync = exporting::isOfflineRenderActivityActive();
    });
    {
        ScopedDisableVsync vsyncGuard(&this->m_resolution.get(), disableVsync);
        origin();
    }
    runDetourInstrumentation([&] {
        if (!swapChain || hadDeviceLost) return;
        auto const fatalError = readFatalError(this->m_fatalError.get());
        if (fatalError.type == BgfxFatalDeviceRemoved) {
            gImGuiRenderer.onDeviceLost(swapChain, fatalError.hr);
        }
    });
}

LL_TYPE_INSTANCE_HOOK(
    RendererPreResetHook,
    ll::memory::HookPriority::Highest,
    bgfx::d3d12::RendererContextD3D12,
    &bgfx::d3d12::RendererContextD3D12::preReset,
    void,
    bool swapChainReset
) {
    ActiveRendererInitDetour activeDetour;
    if (!gRendererInitHookStopping.load(std::memory_order_acquire) && !gImGuiRenderer.beforeRendererReset()) {
        playback::log::error(game::activeContext(), "D3D12 reset: overlay GPU work did not drain; preview/capture remain suspended");
    }
    origin(swapChainReset);
}

LL_TYPE_INSTANCE_HOOK(
    RendererPostResetHook,
    ll::memory::HookPriority::Highest,
    bgfx::d3d12::RendererContextD3D12,
    &bgfx::d3d12::RendererContextD3D12::postReset,
    void,
    bool swapChainReset
) {
    ActiveRendererInitDetour activeDetour;
    origin(swapChainReset);
    if (!gRendererInitHookStopping.load(std::memory_order_acquire)) {
        if (auto* const swapChain = static_cast<IDXGISwapChain*>(this->m_swapChain)) {
            ensureD3D12SwapChainQueue(this, swapChain);
        }
        gImGuiRenderer.afterRendererReset();
    }
}

LL_TYPE_INSTANCE_HOOK(
    RendererShutdownHook,
    ll::memory::HookPriority::Highest,
    bgfx::d3d12::RendererContextD3D12,
    &bgfx::d3d12::RendererContextD3D12::$shutdown,
    void
) {
    ActiveRendererInitDetour activeDetour;
    gD3D12RendererActive.store(false, std::memory_order_release);
    if (!gRendererInitHookStopping.load(std::memory_order_acquire) && !gImGuiRenderer.beforeRendererReset(true)) {
        playback::log::error(game::activeContext(), "D3D12 shutdown: overlay GPU work did not drain");
    }
    if (auto* const swapChain = static_cast<IDXGISwapChain*>(this->m_swapChain)) {
        unbindSwapChainQueue(swapChain);
    }
    origin();
}

LL_TYPE_INSTANCE_HOOK(
    RendererInitHook,
    ll::memory::HookPriority::Highest,
    bgfx::d3d12::RendererContextD3D12,
    &bgfx::d3d12::RendererContextD3D12::$init,
    bool,
    bgfx::Init const& init
) {
    ActiveRendererInitDetour activeDetour;
    if (!gRendererInitHookStopping.load(std::memory_order_acquire) && !hookD3D12(true)) {
        playback::log::error(game::activeContext(), "Unable to install replay ImGui timeline hooks before D3D12 renderer initialization");
    }
    bool const initialized = origin(init);
    gD3D12RendererActive.store(initialized, std::memory_order_release);
    if (initialized) {
        if (auto* const swapChain = static_cast<IDXGISwapChain*>(this->m_swapChain)) {
            ensureD3D12SwapChainQueue(this, swapChain);
        }
        if (!gRendererInitHookStopping.load(std::memory_order_acquire)) {
            gImGuiRenderer.afterRendererReset();
        }
    }
    return initialized;
}

LL_TYPE_INSTANCE_HOOK(
    RendererD3D11PreResetHook,
    ll::memory::HookPriority::Highest,
    bgfx::d3d11::RendererContextD3D11,
    &bgfx::d3d11::RendererContextD3D11::preReset,
    void
) {
    ActiveRendererInitDetour activeDetour;
    if (!gRendererInitHookStopping.load(std::memory_order_acquire) && !gImGuiRenderer.beforeRendererReset()) {
        playback::log::error(game::activeContext(), "D3D11 reset: overlay GPU work did not drain; preview/capture remain suspended");
    }
    origin();
}

LL_TYPE_INSTANCE_HOOK(
    RendererD3D11PostResetHook,
    ll::memory::HookPriority::Highest,
    bgfx::d3d11::RendererContextD3D11,
    &bgfx::d3d11::RendererContextD3D11::postReset,
    void
) {
    ActiveRendererInitDetour activeDetour;
    origin();
    if (!gRendererInitHookStopping.load(std::memory_order_acquire)) gImGuiRenderer.afterRendererReset();
}

template <typename T>
concept HasD3D11InitShutdown = requires(T& ctx, bgfx::Init const& init) {
    { ctx.init(init) } -> std::same_as<bool>;
    { ctx.shutdown() } -> std::same_as<void>;
};

template <typename T = ::bgfx::d3d11::RendererContextD3D11>
struct RendererD3D11ShutdownHook
: game::MemberHookBase<RendererD3D11ShutdownHook<T>, T, ll::memory::HookPriority::Highest, void()> {
    using Base = game::MemberHookBase<RendererD3D11ShutdownHook<T>, T, ll::memory::HookPriority::Highest, void()>;

    static constexpr typename Base::OriginFn identifier() noexcept { return &T::shutdown; }

    void detour() {
        ActiveRendererInitDetour activeDetour;
        if (!gRendererInitHookStopping.load(std::memory_order_acquire) && !gImGuiRenderer.beforeRendererReset(true)) {
            playback::log::error(game::activeContext(), "D3D11 shutdown: overlay GPU work did not drain");
        }
        this->origin();
    }
};

template <typename T = ::bgfx::d3d11::RendererContextD3D11>
struct RendererD3D11InitHook
: game::MemberHookBase<RendererD3D11InitHook<T>, T, ll::memory::HookPriority::Highest, bool(bgfx::Init const&)> {
    using Base =
        game::MemberHookBase<RendererD3D11InitHook<T>, T, ll::memory::HookPriority::Highest, bool(bgfx::Init const&)>;

    static constexpr typename Base::OriginFn identifier() noexcept { return &T::init; }

    bool detour(bgfx::Init const& init) {
        ActiveRendererInitDetour activeDetour;
        if (!gRendererInitHookStopping.load(std::memory_order_acquire) && !hookD3D12(true)) {
            playback::log::error(game::activeContext(), "Unable to install replay ImGui timeline hooks before D3D11 renderer initialization");
        }
        bool const initialized = this->origin(init);
        if (initialized) {
            gD3D12RendererActive.store(false, std::memory_order_release);
            if (!gRendererInitHookStopping.load(std::memory_order_acquire)) {
                gImGuiRenderer.afterRendererReset();
            }
        }
        return initialized;
    }
};

template <typename T = ::bgfx::Context>
struct BgfxInitFinalizeHook
: game::MemberHookBase<BgfxInitFinalizeHook<T>, T, ll::memory::HookPriority::Highest, bool()> {
    using Base = game::MemberHookBase<BgfxInitFinalizeHook<T>, T, ll::memory::HookPriority::Highest, bool()>;

    static constexpr typename Base::OriginFn identifier() noexcept { return &T::_initFinalize; }

    bool detour() {
        ActiveRendererInitDetour activeDetour;
        if (!gRendererInitHookStopping.load(std::memory_order_acquire) && !hookD3D12(true)) {
            playback::log::error(game::activeContext(), "Unable to install replay ImGui timeline hooks before BGFX renderer initialization");
        }
        bool const initialized = this->origin();
        if (initialized && !gRendererInitHookStopping.load(std::memory_order_acquire)) {
            gImGuiRenderer.afterRendererReset();
        }
        return initialized;
    }
};

template <typename T = ::bgfx::Context>
struct BgfxShutdownBeginDirectHook
: game::MemberHookBase<BgfxShutdownBeginDirectHook<T>, T, ll::memory::HookPriority::Highest, void()> {
    using Base = game::MemberHookBase<BgfxShutdownBeginDirectHook<T>, T, ll::memory::HookPriority::Highest, void()>;

    static constexpr typename Base::OriginFn identifier() noexcept { return &T::_shutdownBegin; }

    void detour() {
        ActiveRendererInitDetour activeDetour;
        if (!gRendererInitHookStopping.load(std::memory_order_acquire) && !gImGuiRenderer.beforeRendererReset(true)) {
            playback::log::error(game::activeContext(), "BGFX shutdown: overlay GPU work did not drain");
        }
        this->origin();
    }
};

template <typename T = ::bgfx::Context>
struct BgfxShutdownBeginSymbolHook
: game::MemberHookBase<BgfxShutdownBeginSymbolHook<T>, T, ll::memory::HookPriority::Highest, void()> {
    static uintptr_t identifier() noexcept {
        return game::sym::resolveAddress(game::sym::keys::BgfxContextShutdownBegin);
    }

    void detour() {
        ActiveRendererInitDetour activeDetour;
        if (!gRendererInitHookStopping.load(std::memory_order_acquire) && !gImGuiRenderer.beforeRendererReset(true)) {
            playback::log::error(game::activeContext(), "BGFX shutdown: overlay GPU work did not drain");
        }
        this->origin();
    }
};

template <typename D3D11T = ::bgfx::d3d11::RendererContextD3D11, typename ContextT = ::bgfx::Context>
bool installBgfxLifecycleInitHook() {
    if constexpr (HasD3D11InitShutdown<D3D11T>) {
        return RendererD3D11InitHook<D3D11T>::hook() == 0;
    } else {
        return BgfxInitFinalizeHook<ContextT>::hook() == 0;
    }
}

template <typename D3D11T = ::bgfx::d3d11::RendererContextD3D11, typename ContextT = ::bgfx::Context>
bool uninstallBgfxLifecycleInitHook() {
    if constexpr (HasD3D11InitShutdown<D3D11T>) {
        return RendererD3D11InitHook<D3D11T>::unhook();
    } else {
        return BgfxInitFinalizeHook<ContextT>::unhook();
    }
}

template <typename D3D11T = ::bgfx::d3d11::RendererContextD3D11, typename ContextT = ::bgfx::Context>
bool installBgfxLifecycleShutdownHook() {
    if constexpr (HasD3D11InitShutdown<D3D11T>) {
        return RendererD3D11ShutdownHook<D3D11T>::hook() == 0;
    } else if constexpr (profiles::kActiveProfile.hasSymbol(game::sym::keys::BgfxContextShutdownBegin)) {
        return BgfxShutdownBeginSymbolHook<ContextT>::hook() == 0;
    } else {
        return BgfxShutdownBeginDirectHook<ContextT>::hook() == 0;
    }
}

template <typename D3D11T = ::bgfx::d3d11::RendererContextD3D11, typename ContextT = ::bgfx::Context>
bool uninstallBgfxLifecycleShutdownHook() {
    if constexpr (HasD3D11InitShutdown<D3D11T>) {
        return RendererD3D11ShutdownHook<D3D11T>::unhook();
    } else if constexpr (profiles::kActiveProfile.hasSymbol(game::sym::keys::BgfxContextShutdownBegin)) {
        return BgfxShutdownBeginSymbolHook<ContextT>::unhook();
    } else {
        return BgfxShutdownBeginDirectHook<ContextT>::unhook();
    }
}

} // namespace

bool isTimelineRenderingEnabled() { return !gTimelineHooksStopping.load(std::memory_order_acquire); }

bool isD3D12RendererActive() { return gD3D12RendererActive.load(std::memory_order_acquire); }

bool waitForActiveDetours() {
    std::unique_lock lock(gActiveDetoursMutex);
    return gActiveDetoursChanged.wait_for(lock, std::chrono::milliseconds(DetourWaitTimeoutMsLocal), [] {
        return gActiveDetours.load(std::memory_order_acquire) == 0;
    });
}

bool waitForActiveRendererInitDetours() {
    std::unique_lock lock(gActiveRendererInitDetoursMutex);
    return gActiveRendererInitDetoursChanged.wait_for(lock, std::chrono::milliseconds(DetourWaitTimeoutMsLocal), [] {
        return gActiveRendererInitDetours.load(std::memory_order_acquire) == 0;
    });
}

bool getDirectCommandQueue(IUnknown* object, ComPtr<ID3D12CommandQueue>& queue) {
    queue.Reset();
    if (!object || FAILED(object->QueryInterface(IID_PPV_ARGS(&queue)))) return false;
    if (queue->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT) return true;
    queue.Reset();
    return false;
}

void bindSwapChainQueue(IDXGISwapChain* swapChain, IUnknown* queueObject) {
    if (!swapChain) return;
    ComPtr<ID3D12CommandQueue> queue;
    if (getDirectCommandQueue(queueObject, queue)) {
        swapChain->SetPrivateDataInterface(SwapChainQueueGuid, queue.Get());
    } else {
        swapChain->SetPrivateDataInterface(SwapChainQueueGuid, nullptr);
    }
}

ComPtr<ID3D12CommandQueue> getSwapChainQueue(IDXGISwapChain* swapChain) {
    if (!swapChain) return nullptr;
    ComPtr<IUnknown> queueObject;
    UINT             dataSize = sizeof(IUnknown*);
    if (SUCCEEDED(swapChain->GetPrivateData(SwapChainQueueGuid, &dataSize, queueObject.GetAddressOf()))
        && dataSize == sizeof(IUnknown*)) {
        ComPtr<ID3D12CommandQueue> queue;
        if (getDirectCommandQueue(queueObject.Get(), queue)) {
            return queue;
        }
    }
    return nullptr;
}

void unbindSwapChainQueue(IDXGISwapChain* swapChain) {
    if (swapChain) swapChain->SetPrivateDataInterface(SwapChainQueueGuid, nullptr);
}

bool hookRendererInit(bool enable) {
    std::scoped_lock lock(gRendererInitHookMutex);
    static bool      initInstalled{};
    static bool      preResetInstalled{};
    static bool      preResetD3D11Installed{};
    static bool      postResetInstalled{};
    static bool      postResetD3D11Installed{};
    static bool      shutdownInstalled{};
    static bool      submitInstalled{};
    static bool      submitD3D11Installed{};
    static bool      flipInstalled{};
    static bool      flipD3D11Installed{};
    static bool      variantInitInstalled{};
    static bool      variantShutdownInstalled{};

    if (enable) {
        std::vector<std::pair<bool*, bool (*)()>> installedInCall;
        auto                                      rollbackCall = [&] {
            gRendererInitHookStopping.store(true, std::memory_order_release);
            for (auto it = installedInCall.rbegin(); it != installedInCall.rend(); ++it) {
                if ((*it->second)()) {
                    *it->first = false;
                }
            }
        };
        auto installHook = [&](bool& installed, bool (*hookFn)(), bool (*unhookFn)(), char const* errorMsg = nullptr) {
            if (installed) return true;
            if (!hookFn()) {
                if (errorMsg) playback::log::error(game::activeContext(), "{}", errorMsg);
                rollbackCall();
                return false;
            }
            installed = true;
            installedInCall.emplace_back(&installed, unhookFn);
            return true;
        };

        if (!initInstalled) {
            gRendererInitHookStopping.store(true, std::memory_order_release);
            if (!installHook(
                    initInstalled,
                    [] { return RendererInitHook::hook() == 0; },
                    [] { return RendererInitHook::unhook(); }
                )) {
                return false;
            }
        }
        if (!installHook(
                variantInitInstalled,
                [] { return installBgfxLifecycleInitHook(); },
                [] { return uninstallBgfxLifecycleInitHook(); }
            )) {
            return false;
        }
        if (!installHook(
                preResetInstalled,
                [] { return RendererPreResetHook::hook() == 0; },
                [] { return RendererPreResetHook::unhook(); }
            )) {
            return false;
        }
        if (!installHook(
                preResetD3D11Installed,
                [] { return RendererD3D11PreResetHook::hook() == 0; },
                [] { return RendererD3D11PreResetHook::unhook(); }
            )) {
            return false;
        }
        if (!installHook(
                postResetInstalled,
                [] { return RendererPostResetHook::hook() == 0; },
                [] { return RendererPostResetHook::unhook(); }
            )) {
            return false;
        }
        if (!installHook(
                postResetD3D11Installed,
                [] { return RendererD3D11PostResetHook::hook() == 0; },
                [] { return RendererD3D11PostResetHook::unhook(); }
            )) {
            return false;
        }
        if (!installHook(
                shutdownInstalled,
                [] { return RendererShutdownHook::hook() == 0; },
                [] { return RendererShutdownHook::unhook(); }
            )) {
            return false;
        }
        if (!installHook(
                variantShutdownInstalled,
                [] { return installBgfxLifecycleShutdownHook(); },
                [] { return uninstallBgfxLifecycleShutdownHook(); }
            )) {
            return false;
        }
        // Both backend hooks are installed up front; only the backend BGFX actually selected will run.
        if (!installHook(
                submitInstalled,
                [] { return OfflineRenderSubmitHook::hook() == 0; },
                [] { return OfflineRenderSubmitHook::unhook(); },
                "Unable to install the BGFX D3D12 scene submission capture hook"
            )) {
            return false;
        }
        if (!installHook(
                submitD3D11Installed,
                [] { return OfflineRenderSubmitD3D11Hook::hook() == 0; },
                [] { return OfflineRenderSubmitD3D11Hook::unhook(); },
                "Unable to install the BGFX D3D11 scene submission capture hook"
            )) {
            return false;
        }
        if (!installHook(
                flipInstalled,
                [] { return RendererFlipHook::hook() == 0; },
                [] { return RendererFlipHook::unhook(); },
                "Unable to install the BGFX D3D12 flip overlay hook"
            )) {
            return false;
        }
        if (!installHook(
                flipD3D11Installed,
                [] { return RendererFlipD3D11Hook::hook() == 0; },
                [] { return RendererFlipD3D11Hook::unhook(); },
                "Unable to install the BGFX D3D11 flip overlay hook"
            )) {
            return false;
        }

        gRendererInitHookStopping.store(false, std::memory_order_release);
        return true;
    }

    gRendererInitHookStopping.store(true, std::memory_order_release);
    gD3D12RendererActive.store(false, std::memory_order_release);
    if (flipD3D11Installed) {
        if (RendererFlipD3D11Hook::unhook()) flipD3D11Installed = false;
        else return false;
    }
    if (flipInstalled) {
        if (RendererFlipHook::unhook()) flipInstalled = false;
        else return false;
    }
    if (variantShutdownInstalled) {
        if (uninstallBgfxLifecycleShutdownHook()) variantShutdownInstalled = false;
        else return false;
    }
    if (shutdownInstalled) {
        if (RendererShutdownHook::unhook()) shutdownInstalled = false;
        else return false;
    }
    if (postResetD3D11Installed) {
        if (RendererD3D11PostResetHook::unhook()) postResetD3D11Installed = false;
        else return false;
    }
    if (postResetInstalled) {
        if (RendererPostResetHook::unhook()) postResetInstalled = false;
        else return false;
    }
    if (preResetD3D11Installed) {
        if (RendererD3D11PreResetHook::unhook()) preResetD3D11Installed = false;
        else return false;
    }
    if (preResetInstalled) {
        if (RendererPreResetHook::unhook()) preResetInstalled = false;
        else return false;
    }
    if (submitD3D11Installed) {
        if (OfflineRenderSubmitD3D11Hook::unhook()) submitD3D11Installed = false;
        else return false;
    }
    if (submitInstalled) {
        if (OfflineRenderSubmitHook::unhook()) submitInstalled = false;
        else return false;
    }
    if (variantInitInstalled) {
        if (uninstallBgfxLifecycleInitHook()) variantInitInstalled = false;
        else return false;
    }
    if (initInstalled) {
        if (RendererInitHook::unhook()) initInstalled = false;
        else return false;
    }
    if (!waitForActiveRendererInitDetours()) return false;
    return waitForActiveDetours();
}

bool hookD3D12(bool enable) {
    std::scoped_lock lock(gTimelineHookMutex);
    if (enable) {
        gTimelineHooksStopping.store(false, std::memory_order_release);
        return true;
    }

    gTimelineHooksStopping.store(true, std::memory_order_release);
    if (!waitForActiveDetours()) {
        playback::log::error(game::activeContext(), "Timed out while waiting for replay ImGui timeline detours to finish");
        return false;
    }
    if (!gImGuiRenderer.shutdown()) {
        playback::log::error(game::activeContext(), "Unable to release replay ImGui timeline resources during shutdown");
        return false;
    }
    return true;
}

} // namespace playback::editor::graphics
