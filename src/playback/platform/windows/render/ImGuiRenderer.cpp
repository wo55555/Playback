#include "playback/platform/windows/render/ImGuiRenderer.h"

#include "playback/editor/graphics/ReplayMouseHook.h"
#include "playback/platform/windows/render/D3D11FrameTapBackend.h"
#include "playback/platform/windows/render/D3D12Compat.h"
#include "playback/platform/windows/render/D3D12FrameTapBackend.h"
#include "playback/platform/windows/render/D3D12Hooks.h"
#include "playback/platform/windows/render/WindowsReplayMouseHook.h"

#include "playback/Playback.h"
#include "playback/editor/EditorRuntimeHost.h"
#include "playback/editor/ui/EditorRootView.h"
#include "playback/platform/windows/mc/Context.h"
#include "playback/core/replay/ReplayScreenPreviewState.h"
#include "playback/core/replay/SimulationModePolicy.h"
#include "playback/core/ui/OverlayFramePolicy.h"
#include "playback/game/caps/SessionCap.h"
#include "playback/editor/graphics/CameraRenderHooks.h"
#include "playback/editor/graphics/ReplayUILayout.h"
#include "playback/editor/graphics/SeekFreezeHooks.h"
#include "playback/editor/input/EditorInput.h"
#include "playback/exporting/ExportActivity.h"
#include "playback/exporting/OfflineRenderClockHooks.h"
#include "playback/utils/Log.h"
#include "playback/state/EditorContext.h"
#include "playback/state/ReplayBrowserViewModel.h"
#include "playback/state/editor/EditorViewModel.h"
#include "playback/state/RecordingViewModel.h"
#include "playback/ui/foundation/Context.h"
#include "playback/ui/foundation/UiFontLoader.h"
#include "playback/visuals/CaptureArbitrator.h"
#include "playback/visuals/ReplayThumbnail.h"
#include "playback/visuals/ThumbnailCacheIndex.h"


#include "imgui.h"
#include "imgui_impl_dx11.h"
#include "imgui_impl_dx12.h"

#include <d3d11.h>
#include <dcomp.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

namespace playback::editor::input {
// Defined in EditorInput.cpp until hoisted to playback/editor/input/EditorInput.h.
void setEditorConsumesEscape(bool consumes);
void setBlockNativePause(bool block);
void setNativeMenuOpen(bool open);
void setEditorUiHidden(bool hidden);
void requestNativePauseMenu();
} // namespace playback::editor::input

namespace playback::editor::graphics {
using namespace playback::state;

namespace {

// The export overlay is a full-window opaque screen.
constexpr float OpaqueBlack[]{0.0f, 0.0f, 0.0f, 1.0f};

constexpr UINT ExportSurfaceBufferCount = 2;

constexpr auto ExportSurfaceRetryDelay = std::chrono::seconds(1);

// Our own surface also goes through the DXGI hooks, which must not re-enter the renderer lock.
std::atomic<IDXGISwapChain*> gExportSurfaceSwapChain{};

bool isExportSurfaceSwapChain(IDXGISwapChain* swapChain) {
    return swapChain && swapChain == gExportSurfaceSwapChain.load(std::memory_order_acquire);
}

class ImGuiContextRestore {
public:
    ImGuiContextRestore() : mPrevious(ImGui::GetCurrentContext()) {}
    ~ImGuiContextRestore() { ImGui::SetCurrentContext(mPrevious); }

private:
    ImGuiContext* mPrevious;
};

void syncReplayUiInput() {
    setReplayUIActive(true);
    input::setUiVisible(true);
    input::syncFrame();
}

class MouseInputAttempt {
public:
    ~MouseInputAttempt() {
        if (!mCommitted) {
            setReplayUIActive(false);
            setReplayThirdPersonOrbitMode(false);
        }
    }
    void commit() { mCommitted = true; }

private:
    bool mCommitted{};
};

struct ImGuiSurfaceMetrics {
    ImVec2 displaySize;
    ImVec2 framebufferScale;
};

ImGuiSurfaceMetrics getImGuiSurfaceMetrics(IDXGISwapChain* swapChain, uint32_t width, uint32_t height) {
    ImGuiSurfaceMetrics metrics{
        ImVec2(static_cast<float>(width), static_cast<float>(height)),
        ImVec2(1.0f, 1.0f),
    };

    DXGI_SWAP_CHAIN_DESC swapChainDesc{};
    RECT                 clientRect{};
    if (!swapChain || FAILED(swapChain->GetDesc(&swapChainDesc))) {
        return metrics;
    }

    HWND window = swapChainDesc.OutputWindow;
    if (!window) {
        HWND const foreground = GetForegroundWindow();
        DWORD      processId{};
        if (foreground && GetWindowThreadProcessId(foreground, &processId) != 0 && processId == GetCurrentProcessId()) {
            window = foreground;
        }
    }
    if (!window || !GetClientRect(window, &clientRect)) return metrics;

    auto const clientWidth  = clientRect.right - clientRect.left;
    auto const clientHeight = clientRect.bottom - clientRect.top;
    if (clientWidth <= 0 || clientHeight <= 0) return metrics;

    metrics.displaySize = ImVec2(static_cast<float>(clientWidth), static_cast<float>(clientHeight));
    metrics.framebufferScale =
        ImVec2(static_cast<float>(width) / metrics.displaySize.x, static_cast<float>(height) / metrics.displaySize.y);
    return metrics;
}

HWND getSwapChainWindow(IDXGISwapChain* swapChain) {
    DXGI_SWAP_CHAIN_DESC desc{};
    return swapChain && SUCCEEDED(swapChain->GetDesc(&desc)) ? desc.OutputWindow : nullptr;
}

struct SwapChainGeometry {
    UINT        width{};
    UINT        height{};
    UINT        bufferCount{};
    DXGI_FORMAT format{};

    [[nodiscard]] uint64_t area() const noexcept { return static_cast<uint64_t>(width) * height; }

    bool operator==(SwapChainGeometry const&) const = default;
};

// Query the swap-chain descriptor directly so checking for resizes never holds an extra back-buffer reference.
std::optional<SwapChainGeometry> querySwapChainGeometry(IDXGISwapChain* swapChain) {
    if (!swapChain) return std::nullopt;
    ComPtr<IDXGISwapChain1> swapChain1;
    if (SUCCEEDED(swapChain->QueryInterface(IID_PPV_ARGS(&swapChain1)))) {
        DXGI_SWAP_CHAIN_DESC1 desc1{};
        if (SUCCEEDED(swapChain1->GetDesc1(&desc1))) {
            return SwapChainGeometry{desc1.Width, desc1.Height, desc1.BufferCount, desc1.Format};
        }
    }
    DXGI_SWAP_CHAIN_DESC desc{};
    if (SUCCEEDED(swapChain->GetDesc(&desc))) {
        return SwapChainGeometry{
            desc.BufferDesc.Width,
            desc.BufferDesc.Height,
            desc.BufferCount,
            desc.BufferDesc.Format,
        };
    }
    return std::nullopt;
}

// Text + merged icon font. Rasterised once at kBaseFontSize; imgui 1.92 re-rasterises on demand when
// style.FontScaleMain changes, so scaling the editor does not blur glyphs.
void loadReplayUIFonts() { playback::ui::loadReplayUiFonts(ImGui::GetIO(), ui::kBaseFontSize); }

// Applied every frame: FontSizeBase stays at the rasterised size and FontScaleMain carries the tier.
void applyReplayUIScale(float displayHeight) {
    auto& style         = ImGui::GetStyle();
    style.FontSizeBase  = ui::kBaseFontSize;
    style.FontScaleMain = ui::calculateEffectiveReplayUIScale(
        ui::currentUiScaleTier(),
        ui::currentCustomUiScaleFactor(),
        displayHeight
    );
}

constexpr auto SwapChainReplacementDelay = std::chrono::milliseconds(500);

bool waitForFence(UINT64 val, ComPtr<ID3D12Fence> const& fence, HANDLE event) {
    if (!fence) return val == 0;
    auto completed = fence->GetCompletedValue();
    if (completed == UINT64_MAX) return false; // Device removed.
    if (completed >= val) return true;

    auto const deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(GpuWaitTimeoutMs);
    if (!event || FAILED(fence->SetEventOnCompletion(val, event))) return false;
    // A timed-out registration can still wake this auto-reset event. Our registration stays
    // armed across stale wakes; only the fence value proves completion.
    while (completed < val) {
        auto const remaining =
            std::chrono::ceil<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        if (remaining.count() <= 0) return false;
        if (WaitForSingleObject(event, static_cast<DWORD>(remaining.count())) != WAIT_OBJECT_0) return false;
        completed = fence->GetCompletedValue();
        if (completed == UINT64_MAX) return false;
    }
    return true;
}

struct FrameResources {
    ComPtr<ID3D12CommandAllocator>    commandAllocator;
    ComPtr<ID3D12GraphicsCommandList> commandList;
    ComPtr<ID3D12Resource>            backBuffer;
    ComPtr<ID3D12Resource>            gameTexture;
    D3D12_CPU_DESCRIPTOR_HANDLE       rtv{};
    D3D12_CPU_DESCRIPTOR_HANDLE       gameSrvCpu{};
    D3D12_GPU_DESCRIPTOR_HANDLE       gameSrvGpu{};
    UINT64                            fenceValue{};
};

void allocateSrv(
    std::array<bool, SrvDescriptorCount>& used,
    ID3D12DescriptorHeap*                 heap,
    UINT                                  descSize,
    D3D12_CPU_DESCRIPTOR_HANDLE&          cpu,
    D3D12_GPU_DESCRIPTOR_HANDLE&          gpu
) {
    cpu.ptr = 0;
    gpu.ptr = 0;
    if (!heap || descSize == 0) return;
    auto it = std::ranges::find(used, false);
    if (it == used.end()) return;
    *it         = true;
    size_t idx  = static_cast<size_t>(std::distance(used.begin(), it));
    cpu         = heap->GetCPUDescriptorHandleForHeapStart();
    gpu         = heap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr    += static_cast<SIZE_T>(idx) * static_cast<SIZE_T>(descSize);
    gpu.ptr    += static_cast<UINT64>(idx) * static_cast<UINT64>(descSize);
}

void freeSrv(
    std::array<bool, SrvDescriptorCount>& used,
    ID3D12DescriptorHeap*                 heap,
    UINT                                  descSize,
    D3D12_CPU_DESCRIPTOR_HANDLE           cpuHandle
) {
    if (!heap || descSize == 0 || cpuHandle.ptr == 0) return;
    SIZE_T base = heap->GetCPUDescriptorHandleForHeapStart().ptr;
    if (cpuHandle.ptr < base) return;
    SIZE_T off = cpuHandle.ptr - base;
    if (off % descSize != 0) return;
    size_t idx = static_cast<size_t>(off / descSize);
    if (idx < used.size()) used[idx] = false;
}

using ThumbnailCompletion = std::function<void(game::FrameCaptureReceipt)>;

// Declare before the capture lock so cancellation never calls the receiver under that lock.
struct ThumbnailCancellation {
    ThumbnailCompletion completion;

    ~ThumbnailCancellation() {
        if (!completion) return;
        try {
            game::FrameCaptureReceipt receipt;
            receipt.error = game::makeError(
                game::ErrorCode::Cancelled,
                game::system::gameVersion(game::activeContext()),
                "render.requestFrameCapture",
                "Thumbnail capture cancelled"
            );
            completion(std::move(receipt));
        } catch (...) {
            playback::log::warn(game::activeContext(), "Thumbnail cancellation callback failed");
        }
    }
};

game::FrameCaptureReceipt thumbnailReceipt(visuals::CapturedFrame const& frame) {
    game::FrameCaptureReceipt receipt;
    if (!frame.width || !frame.height || uint64_t{frame.width} * 4 > frame.rowPitch
        || uint64_t{frame.rowPitch} * frame.height > frame.pixels.size()) {
        receipt.error = game::makeError(
            game::ErrorCode::Failed,
            game::system::gameVersion(game::activeContext()),
            "render.requestFrameCapture",
            "Invalid thumbnail readback"
        );
        return receipt;
    }
    receipt.width  = visuals::kReplayThumbnailWidth;
    receipt.height = visuals::kReplayThumbnailHeight;
    receipt.rgbaBytes.resize(size_t{receipt.width} * receipt.height * 4);
    auto const* pixels = reinterpret_cast<uint8_t const*>(frame.pixels.data());
    for (uint32_t y = 0; y < receipt.height; ++y) {
        auto const* row = pixels + (uint64_t{y} * frame.height / receipt.height) * frame.rowPitch;
        for (uint32_t x = 0; x < receipt.width; ++x) {
            auto const* source = row + (uint64_t{x} * frame.width / receipt.width) * 4;
            auto*       target = receipt.rgbaBytes.data() + (size_t{y} * receipt.width + x) * 4;
            std::memcpy(target, source, 4);
            if (frame.pixelFormat == visuals::FramePixelFormat::Bgra8) std::swap(target[0], target[2]);
        }
    }
    return receipt;
}

} // namespace

struct ImGuiRenderer::Impl {
    std::mutex mutex;

    visuals::FrameTap                       frameTap;
    D3D11FrameTapBackend                    d3d11FrameTap{frameTap};
    D3D12FrameTapBackend                    d3d12FrameTap{frameTap};
    std::mutex                              captureMutex;
    std::optional<visuals::FrameTapSession> captureSession;
    uint64_t                                thumbnailSessionId{0};
    ThumbnailCompletion                     thumbnailCompletion;
    visuals::CaptureArbitrator              captureArbitrator;
    uint32_t                                exportCaptureCapacity{};
    uint32_t                                exportCaptureDownsample{1};
    std::optional<uint32_t>                 exportCaptureAlphaKey;
    uint32_t                                exportCaptureReopenCapacity{};

    void cancelCaptureLocked(ThumbnailCancellation& cancelled) {
        cancelled.completion.swap(thumbnailCompletion);
        if (captureSession) {
            frameTap.cancel(*captureSession);
            frameTap.close(*captureSession);
            captureSession.reset();
        }
        thumbnailSessionId = 0;
    }

    void collectThumbnail() {
        ThumbnailCancellation                 pending;
        std::optional<visuals::CapturedFrame> frame;
        {
            std::scoped_lock lock(captureMutex);
            if (!thumbnailCompletion || !captureSession) return;
            auto const status = frameTap.status(*captureSession);
            if (status.state == visuals::FrameTapState::Active && !status.bufferedFrames) return;
            frame = frameTap.tryPop(*captureSession);
            cancelCaptureLocked(pending);
        }
        if (!frame) return;
        auto receipt  = thumbnailReceipt(*frame);
        auto complete = std::exchange(pending.completion, {});
        complete(std::move(receipt));
    }

    void syncCaptureArbitratorLocked() noexcept {
        captureArbitrator.setExportActive(exportCaptureCapacity != 0 || exportCaptureReopenCapacity != 0);
    }
    EditorContext*                editorContext{};
    state::recording::RecordingViewModel* recordingVm{};
    state::editor::EditorViewModel* editorVm{};
    ui::EditorRootView* editorRoot{};
    // Set by renderInternal (render thread) so the D3D11/D3D12 draw paths below see it.
    bool                                 recordDialogActive{};
    bool                                 wasPauseScreenOpen{};
    bool                                 wasNativeMenuOpen{};
    IDXGISwapChain*                      swapChain{};
    ComPtr<IDXGISwapChain3>              swapChain3;
    ComPtr<ID3D12Device>                 device;
    ComPtr<ID3D12CommandQueue>           commandQueue;
    ComPtr<ID3D12DescriptorHeap>         rtvHeap;
    ComPtr<ID3D12DescriptorHeap>         srvHeap;
    ComPtr<ID3D12Fence>                  fence;
    std::vector<FrameResources>          frames;
    std::vector<UINT64>                  frameFences;
    std::array<bool, SrvDescriptorCount> srvUsed{};
    HANDLE                               fenceEvent{};
    ImGuiContext*                        imguiCtx{};
    DXGI_FORMAT                          rtvFormat{};
    UINT                                 rtvDescSize{};
    UINT                                 srvDescSize{};
    UINT64                               lastFenceValue{};
    size_t                               frameCursor{};
    SwapChainGeometry                    d3d12Geometry{};
    std::optional<UINT>                  lastGameTextureIndex;
    // Export resizes the game swap chain, so its UI goes to a window-sized composition layer above it.
    struct ExportSurface {
        HWND                                                              window{};
        ComPtr<IDCompositionDevice>                                       composition;
        ComPtr<IDCompositionTarget>                                       target;
        ComPtr<IDCompositionVisual>                                       visual;
        ComPtr<IDXGISwapChain3>                                           swapChain;
        ComPtr<ID3D12DescriptorHeap>                                      rtvHeap;
        std::array<ComPtr<ID3D12Resource>, ExportSurfaceBufferCount>      buffers;
        std::array<D3D12_CPU_DESCRIPTOR_HANDLE, ExportSurfaceBufferCount> rtvs{};
        ComPtr<ID3D11RenderTargetView>                                    d3d11Rtv;
        UINT                                                              width{};
        UINT                                                              height{};
        bool                                                              d3d11{};
        bool                                                              committed{};
        bool                                                              retiring{};
    };
    ExportSurface                         exportSurface;
    std::chrono::steady_clock::time_point exportSurfaceRetryAt{};
    bool                                  exportSurfaceErrorLogged{};
    bool                                  unfenced{};
    bool                                  initialized{};
    bool                                  backendInit{};
    bool                                  renderingDisabled{};
    bool                                  initFailed{};
    bool                                  missingQueue{};
    bool                                  nativeRendererResetting{};
    bool                                  nativeRendererResetReady{true};
    std::chrono::steady_clock::time_point lastInitAttempt{};
    std::chrono::steady_clock::time_point lastFrameTime{};
    std::chrono::steady_clock::time_point lastPresent{};

    ComPtr<ID3D11Device>             d3d11Device;
    ComPtr<ID3D11DeviceContext>      d3d11Context;
    ComPtr<ID3D11Texture2D>          d3d11BackBuffer;
    ComPtr<ID3D11RenderTargetView>   d3d11Rtv;
    ComPtr<ID3D11Texture2D>          d3d11GameTexture;
    ComPtr<ID3D11ShaderResourceView> d3d11GameSrv;
    IDXGISwapChain*                  d3d11SwapChain{};
    SwapChainGeometry                d3d11Geometry{};
    ImGuiContext*                    d3d11ImguiCtx{};
    bool                             d3d11BackendInit{};
    bool                             d3d11Initialized{};
    bool                             d3d11FirstFrameLogged{};
    struct D3D11ThumbnailTexture {
        ComPtr<ID3D11Texture2D>          texture;
        ComPtr<ID3D11ShaderResourceView> srv;
        ComPtr<ID3D11Query>              lastUseQuery;
        UINT64                           bytes{};
        uint64_t                         lastUsedFrame{};
        bool                             stale{};
    };
    std::unordered_map<std::string, D3D11ThumbnailTexture> d3d11ThumbnailTextures;

    struct D3D12ThumbnailTexture {
        ComPtr<ID3D12Resource>            resource;
        D3D12_CPU_DESCRIPTOR_HANDLE       srvCpu{};
        D3D12_GPU_DESCRIPTOR_HANDLE       srvGpu{};
        ComPtr<ID3D12Resource>            upload;
        ComPtr<ID3D12CommandAllocator>    uploadAllocator;
        ComPtr<ID3D12GraphicsCommandList> uploadList;
        UINT64                            bytes{};
        UINT64                            uploadBytes{};
        UINT64                            uploadFence{};
        UINT64                            lastUseFence{};
        uint64_t                          lastUsedFrame{};
        bool                              stale{};
    };
    std::unordered_map<std::string, D3D12ThumbnailTexture> d3d12ThumbnailTextures;

    static visuals::ThumbnailStampMap thumbnailStamps(playback::state::ReplayBrowserSnapshot const* snapshot) {
        visuals::ThumbnailStampMap stamps;
        if (!snapshot) return stamps;
        for (auto const& replay : snapshot->replays) {
            stamps.emplace(
                replay.path.generic_string(),
                visuals::ThumbnailStamp{
                    static_cast<int64_t>(replay.lastModified.time_since_epoch().count()),
                    static_cast<uint64_t>(replay.fileSize)
                }
            );
        }
        return stamps;
    }

    visuals::ThumbnailStampMap     browserThumbnailStamps;
    std::uint64_t                  browserSnapshotRevision{};
    bool                           browserVisible{};
    visuals::ReplayThumbnailLoader thumbnailLoader;
    visuals::ThumbnailFrameBudget  thumbnailBudget;

    bool thumbnailComplete(D3D11ThumbnailTexture const& texture) const {
        return !texture.lastUseQuery
            || (d3d11Context
                && d3d11Context->GetData(texture.lastUseQuery.Get(), nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH)
                       == S_OK);
    }

    void collectThumbnailTextures() {
        std::erase_if(d3d11ThumbnailTextures, [this](auto const& entry) {
            return entry.second.stale && thumbnailComplete(entry.second);
        });
        if (!fence || unfenced) return;
        auto const completed = fence->GetCompletedValue();
        if (completed == UINT64_MAX) return;
        for (auto it = d3d12ThumbnailTextures.begin(); it != d3d12ThumbnailTextures.end();) {
            auto& texture = it->second;
            if (texture.upload && texture.uploadFence <= completed) {
                texture.upload.Reset();
                texture.uploadAllocator.Reset();
                texture.uploadList.Reset();
                texture.bytes       -= texture.uploadBytes;
                texture.uploadBytes  = 0;
            }
            if (texture.stale && texture.lastUseFence <= completed) {
                freeSrv(srvUsed, srvHeap.Get(), srvDescSize, texture.srvCpu);
                it = d3d12ThumbnailTextures.erase(it);
            } else {
                ++it;
            }
        }
    }

    bool makeD3D11ThumbnailRoom(UINT64 bytes) {
        return visuals::makeThumbnailCacheRoom(
            d3d11ThumbnailTextures,
            bytes,
            thumbnailBudget.currentFrame,
            visuals::ThumbnailCacheLimits{},
            [](D3D11ThumbnailTexture const& texture) { return texture.bytes; },
            [](D3D11ThumbnailTexture const& texture) { return texture.lastUsedFrame; },
            [this](D3D11ThumbnailTexture const& texture) { return thumbnailComplete(texture); },
            [this](auto it) { d3d11ThumbnailTextures.erase(it); }
        );
    }

    bool makeD3D12ThumbnailRoom(UINT64 bytes) {
        if (bytes > visuals::kThumbnailMemoryBudget || !fence || unfenced) return false;
        auto const completed = fence->GetCompletedValue();
        if (completed == UINT64_MAX) return false;
        return visuals::makeThumbnailCacheRoom(
            d3d12ThumbnailTextures,
            bytes,
            thumbnailBudget.currentFrame,
            visuals::ThumbnailCacheLimits{},
            [](D3D12ThumbnailTexture const& texture) { return texture.bytes; },
            [](D3D12ThumbnailTexture const& texture) { return texture.lastUsedFrame; },
            [completed](D3D12ThumbnailTexture const& texture) { return texture.lastUseFence <= completed; },
            [this](auto it) {
                freeSrv(srvUsed, srvHeap.Get(), srvDescSize, it->second.srvCpu);
                d3d12ThumbnailTextures.erase(it);
            }
        );
    }

    void drawOverlayUiFrame(EditorState const& state, float dtSeconds, bool allowEditor, ImTextureID gameTexture) {
        playback::ui::FrameScope uiFrame(ui::currentDisplayMetrics(), ui::currentUiMetrics());
        beginThumbnailFrame();
        bool const editorOpen = !state.browser.visible && allowEditor && editorRoot && editorVm;
        if (editorOpen) editorRoot->setGameTexture(gameTexture);
        auto const& io = ImGui::GetIO();
        platform::windows::mc::activePlayback().draw(
            {static_cast<uint32_t>(io.DisplaySize.x), static_cast<uint32_t>(io.DisplaySize.y), io.DisplayFramebufferScale.x},
            dtSeconds
        );
        if (editorOpen) {
            bool const exportActive = exporting::isExportActive(state.exportStatus.state);
            if (exportActive) {
                setReplayGameViewport(0.0f, 0.0f, 0.0f, 0.0f);
                setReplayGameViewportExclusion(0.0f, 0.0f, 0.0f, 0.0f);
            } else {
                auto const viewport = editorRoot->viewportVideoRect(editorVm->uiState());
                setReplayGameViewport(viewport.min.x, viewport.min.y, viewport.max.x, viewport.max.y);
                auto const overlay = editorRoot->viewportOverlayRect();
                setReplayGameViewportExclusion(overlay.min.x, overlay.min.y, overlay.max.x, overlay.max.y);
            }
            setReplayThirdPersonOrbitMode(!exportActive && editorVm->uiState().thirdPersonOrbitModeActive);
            input::setEditorConsumesEscape(!exportActive && editorRoot->consumesEscape());
        } else {
            setReplayThirdPersonOrbitMode(false);
            input::setEditorConsumesEscape(false);
        }
    }

    void beginThumbnailFrame() {
        thumbnailBudget.beginFrame();
        collectThumbnailTextures();
        thumbnailLoader.beginFrame();
    }

    void clearBrowserThumbnailTextures() {
        thumbnailLoader.reset();
        for (auto& [_, texture] : d3d12ThumbnailTextures) texture.stale = true;
        for (auto& [_, texture] : d3d11ThumbnailTextures) texture.stale = true;
        collectThumbnailTextures();
    }

    // A new snapshot only drops thumbnails whose replay file vanished or changed, so deleting one keeps the rest.
    void retainBrowserThumbnailTextures(visuals::ThumbnailStampMap const& stamps) {
        for (auto& [key, texture] : d3d12ThumbnailTextures) {
            if (!visuals::isThumbnailStampUnchanged(browserThumbnailStamps, stamps, key)) texture.stale = true;
        }
        for (auto& [key, texture] : d3d11ThumbnailTextures) {
            if (!visuals::isThumbnailStampUnchanged(browserThumbnailStamps, stamps, key)) texture.stale = true;
        }
        // Pending or decoded pixels may belong to a file that changed under the same path.
        if (visuals::hasRewrittenThumbnailStamp(browserThumbnailStamps, stamps)) thumbnailLoader.reset();
        collectThumbnailTextures();
    }

    bool initD3D11(IDXGISwapChain* sc) {
        auto const geometry = querySwapChainGeometry(sc);
        if (!geometry || geometry->width == 0 || geometry->height == 0) return false;
        ComPtr<ID3D11Device> dev;
        if (FAILED(sc->GetDevice(IID_PPV_ARGS(&dev)))) return false;
        ComPtr<ID3D11Texture2D> backBuffer;
        if (FAILED(sc->GetBuffer(0, IID_PPV_ARGS(&backBuffer)))) return false;
        D3D11_TEXTURE2D_DESC desc{};
        backBuffer->GetDesc(&desc);
        if (desc.Width < 320 || desc.Height < 180 || desc.SampleDesc.Count != 1) return false;

        ComPtr<ID3D11DeviceContext> context;
        dev->GetImmediateContext(&context);
        if (!context || FAILED(dev->CreateRenderTargetView(backBuffer.Get(), nullptr, &d3d11Rtv))) return false;

        auto gameDesc           = desc;
        gameDesc.BindFlags      = D3D11_BIND_SHADER_RESOURCE;
        gameDesc.CPUAccessFlags = 0;
        gameDesc.MiscFlags      = 0;
        gameDesc.Usage          = D3D11_USAGE_DEFAULT;
        if (FAILED(dev->CreateTexture2D(&gameDesc, nullptr, &d3d11GameTexture))
            || FAILED(dev->CreateShaderResourceView(d3d11GameTexture.Get(), nullptr, &d3d11GameSrv))) {
            d3d11Rtv.Reset();
            d3d11GameTexture.Reset();
            return false;
        }

        IMGUI_CHECKVERSION();
        d3d11ImguiCtx = ImGui::CreateContext();
        if (!d3d11ImguiCtx) return false;
        ImGui::SetCurrentContext(d3d11ImguiCtx);
        auto& io               = ImGui::GetIO();
        io.IniFilename         = nullptr;
        io.LogFilename         = nullptr;
        io.BackendPlatformName = "playback_d3d11_overlay";
        loadReplayUIFonts();
        ImGui::StyleColorsDark();
        auto& style            = ImGui::GetStyle();
        style.AntiAliasedLines = true;
        style.AntiAliasedFill  = true;
        if (!ImGui_ImplDX11_Init(dev.Get(), context.Get())) {
            ImGui::DestroyContext(d3d11ImguiCtx);
            d3d11ImguiCtx = nullptr;
            return false;
        }

        d3d11Device           = std::move(dev);
        d3d11Context          = std::move(context);
        d3d11BackBuffer       = std::move(backBuffer);
        d3d11SwapChain        = sc;
        d3d11Geometry         = *geometry;
        d3d11BackendInit      = true;
        d3d11Initialized      = true;
        d3d11FirstFrameLogged = false;
        lastFrameTime         = std::chrono::steady_clock::now();
        lastPresent           = lastFrameTime;
        initFailed            = false;
        reopenExportCaptureAfterRebuild();
        return true;
    }

    void shutdownD3D11(
        visuals::FrameTapError frameTapError   = visuals::FrameTapError::BackendUnavailable,
        std::string            frameTapMessage = "D3D11 frame capture backend was released"
    ) {
        if (exportSurface.d3d11) destroyExportSurface();
        if (d3d11Initialized) d3d11FrameTap.reset(frameTapError, std::move(frameTapMessage));
        if (d3d11Context) d3d11Context->ClearState();
        if (d3d11ImguiCtx) {
            auto* previous = ImGui::GetCurrentContext();
            ImGui::SetCurrentContext(d3d11ImguiCtx);
            if (d3d11BackendInit) ImGui_ImplDX11_Shutdown();
            ImGui::DestroyContext(d3d11ImguiCtx);
            ImGui::SetCurrentContext(previous == d3d11ImguiCtx ? nullptr : previous);
        }
        d3d11BackendInit = false;
        d3d11ImguiCtx    = nullptr;
        d3d11GameSrv.Reset();
        d3d11ThumbnailTextures.clear();
        d3d11GameTexture.Reset();
        d3d11Rtv.Reset();
        d3d11BackBuffer.Reset();
        d3d11Context.Reset();
        d3d11Device.Reset();
        d3d11SwapChain        = nullptr;
        d3d11Geometry         = {};
        d3d11Initialized      = false;
        d3d11FirstFrameLogged = false;
    }

    bool createExportSurfaceViews() {
        auto& s = exportSurface;
        if (s.d3d11) {
            // Flip-model D3D11 swap chains always render through buffer 0.
            ComPtr<ID3D11Texture2D> buffer;
            return SUCCEEDED(s.swapChain->GetBuffer(0, IID_PPV_ARGS(&buffer)))
                && SUCCEEDED(d3d11Device->CreateRenderTargetView(buffer.Get(), nullptr, &s.d3d11Rtv));
        }
        auto rtv = s.rtvHeap->GetCPUDescriptorHandleForHeapStart();
        for (UINT i = 0; i < ExportSurfaceBufferCount; ++i) {
            if (FAILED(s.swapChain->GetBuffer(i, IID_PPV_ARGS(&s.buffers[i])))) return false;
            s.rtvs[i] = rtv;
            device->CreateRenderTargetView(s.buffers[i].Get(), nullptr, rtv);
            rtv.ptr += static_cast<SIZE_T>(rtvDescSize);
        }
        return true;
    }

    void releaseExportSurfaceViews() {
        auto& s = exportSurface;
        if (s.d3d11 && d3d11Context) {
            d3d11Context->OMSetRenderTargets(0, nullptr, nullptr);
            d3d11Context->Flush();
        }
        s.d3d11Rtv.Reset();
        for (auto& buffer : s.buffers) buffer.Reset();
    }

    HRESULT
    createExportSurface(
        IDXGISwapChain* gameSwapChain,
        HWND            window,
        UINT            width,
        UINT            height,
        bool            d3d11,
        DXGI_FORMAT     format
    ) {
        auto&                 s = exportSurface;
        ComPtr<IDXGIFactory2> factory;
        if (auto hr = gameSwapChain->GetParent(IID_PPV_ARGS(&factory)); FAILED(hr)) return hr;
        s.d3d11 = d3d11;

        DXGI_SWAP_CHAIN_DESC1 desc{};
        desc.Width            = width;
        desc.Height           = height;
        desc.Format           = format;
        desc.SampleDesc.Count = 1;
        desc.BufferUsage      = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount      = ExportSurfaceBufferCount;
        desc.Scaling          = DXGI_SCALING_STRETCH;
        desc.SwapEffect       = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        desc.AlphaMode        = DXGI_ALPHA_MODE_IGNORE;

        IUnknown* const         presenter = d3d11 ? static_cast<IUnknown*>(d3d11Device.Get()) : commandQueue.Get();
        ComPtr<IDXGISwapChain1> swapChain1;
        if (auto hr = factory->CreateSwapChainForComposition(presenter, &desc, nullptr, &swapChain1); FAILED(hr)) {
            return hr;
        }
        if (auto hr = swapChain1.As(&s.swapChain); FAILED(hr)) return hr;
        gExportSurfaceSwapChain.store(s.swapChain.Get(), std::memory_order_release);

        if (!d3d11) {
            D3D12_DESCRIPTOR_HEAP_DESC heap{};
            heap.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
            heap.NumDescriptors = ExportSurfaceBufferCount;
            if (auto hr = device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&s.rtvHeap)); FAILED(hr)) return hr;
        }
        if (!createExportSurfaceViews()) return E_FAIL;

        // A topmost composition visual draws over the game's own swap chain and is invisible to hit testing.
        if (auto hr = DCompositionCreateDevice(nullptr, IID_PPV_ARGS(&s.composition)); FAILED(hr)) return hr;
        if (auto hr = s.composition->CreateTargetForHwnd(window, TRUE, &s.target); FAILED(hr)) return hr;
        if (auto hr = s.composition->CreateVisual(&s.visual); FAILED(hr)) return hr;
        if (auto hr = s.visual->SetContent(s.swapChain.Get()); FAILED(hr)) return hr;
        if (auto hr = s.target->SetRoot(s.visual.Get()); FAILED(hr)) return hr;
        s.window    = window;
        s.width     = width;
        s.height    = height;
        s.committed = false;
        return S_OK;
    }

    // Recorded D3D12 frames may still draw into the surface buffers.
    bool exportSurfaceIdle() const {
        if (exportSurface.d3d11) return true;
        if (unfenced) return false;
        if (exportSurface.retiring && fence) {
            // After a timeout poll on subsequent Presents instead of blocking the render thread again.
            auto const completed = fence->GetCompletedValue();
            return completed != UINT64_MAX && completed >= lastFenceValue;
        }
        return waitForFence(lastFenceValue, fence, fenceEvent);
    }

    bool destroyExportSurface() {
        auto& s = exportSurface;
        if (!s.swapChain && !s.composition) return true;
        if (!exportSurfaceIdle() && (!device || device->GetDeviceRemovedReason() == S_OK)) {
            // Quarantine in place: keep the surface, frame allocators, queue and fence together.
            s.retiring = true;
            return false;
        }
        releaseExportSurfaceViews();
        if (s.target && s.composition) {
            s.target->SetRoot(nullptr);
            s.composition->Commit();
        }
        gExportSurfaceSwapChain.store(nullptr, std::memory_order_release);
        s = {};
        return true;
    }

    bool resetExportSurface() {
        if (!destroyExportSurface()) return false;
        exportSurfaceRetryAt     = {};
        exportSurfaceErrorLogged = false;
        return true;
    }

    void failExportSurface(char const* step, HRESULT hr) {
        if (!exportSurfaceErrorLogged) {
            playback::log::error(game::activeContext(), "Export UI layer failed ({}: HRESULT=0x{:08X}); retrying", step, static_cast<uint32_t>(hr));
            exportSurfaceErrorLogged = true;
        }
        destroyExportSurface();
        exportSurfaceRetryAt = std::chrono::steady_clock::now() + ExportSurfaceRetryDelay;
    }

    bool ensureExportSurface(IDXGISwapChain* gameSwapChain, bool d3d11, DXGI_FORMAT format) {
        if (std::chrono::steady_clock::now() < exportSurfaceRetryAt) return false;
        DXGI_SWAP_CHAIN_DESC gameDesc{};
        if (FAILED(gameSwapChain->GetDesc(&gameDesc)) || !gameDesc.OutputWindow) return false;
        RECT client{};
        if (!GetClientRect(gameDesc.OutputWindow, &client)) return false;
        // A minimized window has nothing to show.
        if (client.right <= client.left || client.bottom <= client.top) return false;
        auto const width  = static_cast<UINT>(client.right - client.left);
        auto const height = static_cast<UINT>(client.bottom - client.top);

        auto& s = exportSurface;
        if (s.swapChain && (s.window != gameDesc.OutputWindow || s.d3d11 != d3d11) && !destroyExportSurface()) {
            return false;
        }
        if (!s.swapChain) {
            auto const hr = createExportSurface(gameSwapChain, gameDesc.OutputWindow, width, height, d3d11, format);
            if (FAILED(hr)) failExportSurface("create", hr);
            return SUCCEEDED(hr);
        }
        if (s.width == width && s.height == height) return true;
        if (!exportSurfaceIdle()) {
            s.retiring = true;
            return false;
        }
        releaseExportSurfaceViews();
        if (auto hr = s.swapChain->ResizeBuffers(ExportSurfaceBufferCount, width, height, DXGI_FORMAT_UNKNOWN, 0);
            FAILED(hr)) {
            failExportSurface("resize", hr);
            return false;
        }
        if (!createExportSurfaceViews()) {
            failExportSurface("resize", E_FAIL);
            return false;
        }
        s.width  = width;
        s.height = height;
        return true;
    }

    void presentExportSurface() {
        auto& s = exportSurface;
        if (auto hr = s.swapChain->Present(0, 0); FAILED(hr)) return failExportSurface("present", hr);
        if (s.committed) return;
        // Showing the layer only after its first frame avoids flashing an empty surface.
        if (auto hr = s.composition->Commit(); FAILED(hr)) return failExportSurface("commit", hr);
        s.committed = true;
    }

    ImGuiSurfaceMetrics exportSurfaceMetrics() const {
        return {
            ImVec2(static_cast<float>(exportSurface.width), static_cast<float>(exportSurface.height)),
            ImVec2(1.0f, 1.0f),
        };
    }

    bool renderD3D11(
        IDXGISwapChain*              sc,
        bool                         renderUi,
        bool                         captureFrame,
        EditorState const&           state,
        bool                         exportFrame     = false,
        std::optional<std::uint32_t> backBufferIndex = std::nullopt,
        bool                         skipGameCopy    = false,
        bool                         allowEditor     = false
    ) {
        auto const geometry = querySwapChainGeometry(sc);
        if (!geometry || geometry->width == 0 || geometry->height == 0) return false;
        if (d3d11Initialized && (sc != d3d11SwapChain || *geometry != d3d11Geometry)) {
            bool const preserveIdentity =
                exporting::isOfflineRenderActivityActive() || exporting::isExportActivityActive();
            shutdownD3D11(visuals::FrameTapError::Resize, "Swap chain resized during frame capture");
            initFailed      = false;
            lastInitAttempt = {};
            if (!initD3D11(sc)) {
                if (preserveIdentity) d3d11SwapChain = sc;
                return false;
            }
        }
        if (!d3d11Initialized && !initD3D11(sc)) return false;

        D3D11_TEXTURE2D_DESC desc{};
        d3d11BackBuffer->GetDesc(&desc);
        d3d11FrameTap.poll(d3d11Context.Get());
        if (!backBufferIndex) {
            ComPtr<IDXGISwapChain3> indexedSwapChain;
            if (SUCCEEDED(sc->QueryInterface(IID_PPV_ARGS(&indexedSwapChain)))) {
                backBufferIndex = indexedSwapChain->GetCurrentBackBufferIndex();
            }
        }
        ComPtr<ID3D11Texture2D> source = d3d11BackBuffer;
        if (backBufferIndex && *backBufferIndex != 0) {
            ComPtr<IDXGISwapChain3> indexedSwapChain;
            if (FAILED(sc->QueryInterface(IID_PPV_ARGS(&indexedSwapChain)))
                || FAILED(indexedSwapChain->GetBuffer(*backBufferIndex, IID_PPV_ARGS(&source)))) {
                return false;
            }
            source->GetDesc(&desc);
        }
        if (captureFrame) {
            (void)d3d11FrameTap.capture(d3d11Device.Get(), d3d11Context.Get(), source.Get());
        }
        // The export preview reuses this copy: at Present the back buffer already holds the clean world frame.
        if (!skipGameCopy
            && ((!exporting::isExportActive(state.exportStatus.state) && !isSeekDisplayFrozen()) || captureFrame)) {
            d3d11Context->CopyResource(d3d11GameTexture.Get(), source.Get());
        }

        // Capture-only passes must not modify the swap-chain buffer.
        if (!renderUi) return true;
        // Export UI goes to its own window-sized layer, so the export resolution cannot blur it.
        if (exportFrame && !ensureExportSurface(sc, true, desc.Format)) return false;

        ImGuiContextRestore restore;
        ImGui::SetCurrentContext(d3d11ImguiCtx);
        auto const surfaceMetrics =
            exportFrame ? exportSurfaceMetrics() : getImGuiSurfaceMetrics(sc, desc.Width, desc.Height);
        auto& io                   = ImGui::GetIO();
        io.DisplaySize             = surfaceMetrics.displaySize;
        io.DisplayFramebufferScale = surfaceMetrics.framebufferScale;
        applyReplayUIScale(io.DisplaySize.y);
        auto frameNow = std::chrono::steady_clock::now();
        io.DeltaTime  = std::clamp(std::chrono::duration<float>(frameNow - lastFrameTime).count(), 1.f / 240.f, 0.25f);
        lastFrameTime = frameNow;

        ImGui_ImplDX11_NewFrame();
        syncReplayUiInput();
        bool const blockGameInput =
            state.browser.visible || recordDialogActive || exporting::isExportActive(state.exportStatus.state);
        beginReplayMouseFrame(io.DisplaySize.x, io.DisplaySize.y, blockGameInput);
        ImGui::NewFrame();
        {
            drawOverlayUiFrame(
                state,
                io.DeltaTime,
                allowEditor,
                static_cast<ImTextureID>(reinterpret_cast<intptr_t>(d3d11GameSrv.Get()))
            );
        }
        endReplayMouseFrame(getSwapChainWindow(sc));
        ImGui::Render();
        thumbnailLoader.endFrame();

        ComPtr<ID3D11Query> thumbnailQuery;
        if (std::ranges::any_of(d3d11ThumbnailTextures, [this](auto const& entry) {
                return entry.second.lastUsedFrame == thumbnailBudget.currentFrame;
            })) {
            D3D11_QUERY_DESC queryDesc{D3D11_QUERY_EVENT, 0};
            if (FAILED(d3d11Device->CreateQuery(&queryDesc, &thumbnailQuery))) return false;
        }

        ComPtr<ID3D11RenderTargetView> currentRtv;
        ID3D11RenderTargetView*        rtv = d3d11Rtv.Get();
        if (source.Get() != d3d11BackBuffer.Get()) {
            if (FAILED(d3d11Device->CreateRenderTargetView(source.Get(), nullptr, &currentRtv))) return false;
            rtv = currentRtv.Get();
        }
        if (exportFrame) {
            rtv = exportSurface.d3d11Rtv.Get();
            d3d11Context->OMSetRenderTargets(1, &rtv, nullptr);
            d3d11Context->ClearRenderTargetView(rtv, OpaqueBlack);
        } else {
            d3d11Context->OMSetRenderTargets(1, &rtv, nullptr);
            if (!state.browser.visible && !recordDialogActive && !exporting::isExportActive(state.exportStatus.state)) {
                float clearColor[]{0.055f, 0.055f, 0.065f, 1};
                d3d11Context->ClearRenderTargetView(rtv, clearColor);
            }
        }
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        if (thumbnailQuery) {
            d3d11Context->End(thumbnailQuery.Get());
            for (auto& [_, texture] : d3d11ThumbnailTextures) {
                if (texture.lastUsedFrame == thumbnailBudget.currentFrame) texture.lastUseQuery = thumbnailQuery;
            }
        }
        if (exportFrame) presentExportSurface();
        d3d11FirstFrameLogged = true;
        return true;
    }

    bool init(IDXGISwapChain* sc, ID3D12CommandQueue* cq) {
        ComPtr<IDXGISwapChain3> sc3;
        if (FAILED(sc->QueryInterface(IID_PPV_ARGS(&sc3)))) return false;
        ComPtr<ID3D12Device> dev;
        if (FAILED(sc->GetDevice(IID_PPV_ARGS(&dev)))) return false;
        ComPtr<ID3D12Device> qdev;
        if (FAILED(cq->GetDevice(IID_PPV_ARGS(&qdev)))) return false;
        ComPtr<IUnknown> di, qi;
        if (FAILED(dev.As(&di)) || FAILED(qdev.As(&qi))) return false;
        if (di.Get() != qi.Get()) return false;

        DXGI_SWAP_CHAIN_DESC1 scDesc{};
        if (FAILED(sc3->GetDesc1(&scDesc)) || scDesc.BufferCount == 0) return false;
        auto const geometry = querySwapChainGeometry(sc);
        if (!geometry || geometry->width == 0 || geometry->height == 0) return false;
        ComPtr<ID3D12Resource> firstBuf;
        if (FAILED(sc3->GetBuffer(0, IID_PPV_ARGS(&firstBuf)))) return false;
        auto bufDesc = firstBuf->GetDesc();
        if (bufDesc.Width < 320 || bufDesc.Height < 180) return false;
        if (bufDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || bufDesc.SampleDesc.Count != 1) return false;
        D3D12_FEATURE_DATA_FORMAT_SUPPORT fs{bufDesc.Format};
        if (FAILED(dev->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs)))
            || (fs.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE) == 0)
            return false;

        device        = std::move(dev);
        commandQueue  = cq;
        swapChain3    = std::move(sc3);
        swapChain     = sc;
        rtvFormat     = bufDesc.Format;
        d3d12Geometry = *geometry;

        D3D12_DESCRIPTOR_HEAP_DESC rh{};
        rh.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        rh.NumDescriptors = scDesc.BufferCount;
        if (FAILED(device->CreateDescriptorHeap(&rh, IID_PPV_ARGS(&rtvHeap)))) {
            initialized = true;
            this->shutdown();
            return false;
        }
        D3D12_DESCRIPTOR_HEAP_DESC sh{};
        sh.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        sh.NumDescriptors = SrvDescriptorCount;
        sh.Flags          = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(device->CreateDescriptorHeap(&sh, IID_PPV_ARGS(&srvHeap)))) {
            initialized = true;
            this->shutdown();
            return false;
        }

        rtvDescSize = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        srvDescSize = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        srvUsed.fill(false);
        frames.resize(scDesc.BufferCount);
        frameFences.assign(scDesc.BufferCount, 0);
        auto rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
        D3D12_HEAP_PROPERTIES
        defHeap{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
        auto gd  = bufDesc;
        gd.Flags = D3D12_RESOURCE_FLAG_NONE;

        for (UINT i = 0; i < scDesc.BufferCount; ++i) {
            auto& f = frames[i];
            if (i == 0) f.backBuffer = firstBuf;
            else if (FAILED(swapChain3->GetBuffer(i, IID_PPV_ARGS(&f.backBuffer)))) {
                initialized = true;
                this->shutdown();
                return false;
            }
            f.rtv = rtv;
            device->CreateRenderTargetView(f.backBuffer.Get(), nullptr, f.rtv);
            rtv.ptr += static_cast<SIZE_T>(rtvDescSize);
            if (FAILED(
                    device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&f.commandAllocator))
                )) {
                initialized = true;
                this->shutdown();
                return false;
            }
            if (FAILED(device->CreateCommandList(
                    0,
                    D3D12_COMMAND_LIST_TYPE_DIRECT,
                    f.commandAllocator.Get(),
                    nullptr,
                    IID_PPV_ARGS(&f.commandList)
                ))) {
                initialized = true;
                this->shutdown();
                return false;
            }
            if (FAILED(f.commandList->Close())) {
                initialized = true;
                this->shutdown();
                return false;
            }
            if (FAILED(device->CreateCommittedResource(
                    &defHeap,
                    D3D12_HEAP_FLAG_NONE,
                    &gd,
                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                    nullptr,
                    IID_PPV_ARGS(&f.gameTexture)
                ))) {
                initialized = true;
                this->shutdown();
                return false;
            }
            allocateSrv(srvUsed, srvHeap.Get(), srvDescSize, f.gameSrvCpu, f.gameSrvGpu);
            if (f.gameSrvCpu.ptr == 0 || f.gameSrvGpu.ptr == 0) {
                initialized = true;
                this->shutdown();
                return false;
            }
            D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
            sd.Shader4ComponentMapping   = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(0, 1, 2, 5);
            sd.Format                    = bufDesc.Format;
            sd.ViewDimension             = D3D12_SRV_DIMENSION_TEXTURE2D;
            sd.Texture2D.MostDetailedMip = 0;
            sd.Texture2D.MipLevels       = 1;
            device->CreateShaderResourceView(f.gameTexture.Get(), &sd, f.gameSrvCpu);
        }

        if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
            initialized = true;
            this->shutdown();
            return false;
        }
        fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!fenceEvent) {
            initialized = true;
            this->shutdown();
            return false;
        }

        IMGUI_CHECKVERSION();
        imguiCtx = ImGui::CreateContext();
        if (!imguiCtx) {
            initialized = true;
            this->shutdown();
            return false;
        }
        ImGui::SetCurrentContext(imguiCtx);
        auto& io               = ImGui::GetIO();
        io.IniFilename         = nullptr;
        io.LogFilename         = nullptr;
        io.BackendPlatformName = "playback_d3d12_overlay";
        // Fonts must be merged before the DX12 backend creates its font texture.
        loadReplayUIFonts();

        ImGui::StyleColorsDark();
        auto& style            = ImGui::GetStyle();
        style.AntiAliasedLines = true;
        style.AntiAliasedFill  = true;

        ImGui_ImplDX12_InitInfo ii{};
        ii.Device            = device.Get();
        ii.CommandQueue      = commandQueue.Get();
        ii.NumFramesInFlight = static_cast<int>(frames.size());
        ii.RTVFormat         = rtvFormat;
        ii.DSVFormat         = DXGI_FORMAT_UNKNOWN;
        ii.UserData          = this;
        ii.SrvDescriptorHeap = srvHeap.Get();
        ii.SrvDescriptorAllocFn =
            [](ImGui_ImplDX12_InitInfo* info, D3D12_CPU_DESCRIPTOR_HANDLE* cpu, D3D12_GPU_DESCRIPTOR_HANDLE* gpu) {
                auto& impl = *static_cast<Impl*>(info->UserData);
                allocateSrv(impl.srvUsed, impl.srvHeap.Get(), impl.srvDescSize, *cpu, *gpu);
                // A null descriptor crashes the driver inside UpdateTexture, so report exhaustion here.
                if (cpu->ptr == 0) {
                    playback::log::error(
                        game::activeContext(),
                        "ImGui SRV descriptor heap is exhausted ({} descriptors); UI textures cannot be created",
                        SrvDescriptorCount
                    );
                }
            };
        ii.SrvDescriptorFreeFn =
            [](ImGui_ImplDX12_InitInfo* info, D3D12_CPU_DESCRIPTOR_HANDLE cpu, D3D12_GPU_DESCRIPTOR_HANDLE) {
                auto& impl = *static_cast<Impl*>(info->UserData);
                freeSrv(impl.srvUsed, impl.srvHeap.Get(), impl.srvDescSize, cpu);
            };
        if (!ImGui_ImplDX12_Init(&ii)) {
            initialized = true;
            this->shutdown();
            return false;
        }
        backendInit = true;
        if (!ImGui_ImplDX12_CreateDeviceObjects()) {
            initialized = true;
            this->shutdown();
            return false;
        }

        lastFrameTime = std::chrono::steady_clock::now();
        lastPresent   = lastFrameTime;
        initialized   = true;
        initFailed    = false;
        missingQueue  = false;
        playback::log::debug(
            game::activeContext(),
            "Replay ImGui timeline initialized ({}x{}, {} buffers)",
            bufDesc.Width,
            bufDesc.Height,
            scDesc.BufferCount
        );
        reopenExportCaptureAfterRebuild();
        return true;
    }

    void reopenExportCaptureAfterRebuild() {
        std::scoped_lock lock(captureMutex);
        if (exportCaptureReopenCapacity == 0 || captureSession) return;
        visuals::FrameTapSession session;
        if (frameTap.open({exportCaptureReopenCapacity, exportCaptureDownsample, false, exportCaptureAlphaKey}, session)
            != visuals::FrameTapOpenResult::Opened) {
            return;
        }
        captureSession              = session;
        exportCaptureCapacity       = exportCaptureReopenCapacity;
        exportCaptureReopenCapacity = 0;
        syncCaptureArbitratorLocked();
        playback::log::debug(game::activeContext(), "Export frame capture reopened after the renderer rebuild");
    }

    bool shutdown(
        visuals::FrameTapError frameTapError   = visuals::FrameTapError::BackendUnavailable,
        std::string            frameTapMessage = "D3D12 frame capture backend was released"
    ) {
        setReplayUIActive(false);
        setReplayThirdPersonOrbitMode(false);
        if (device && SUCCEEDED(device->GetDeviceRemovedReason())) {
            if (unfenced) {
                UINT64 const fv = lastFenceValue + 1;
                if (!fence || !commandQueue || FAILED(commandQueue->Signal(fence.Get(), fv))) return false;
                lastFenceValue = fv;
            }
            if (!waitForFence(lastFenceValue, fence, fenceEvent)) return false;
            unfenced = false;
        }
        if (!destroyExportSurface()) return false;
        thumbnailLoader.reset();
        bool const            hadRenderer = initialized || d3d11Initialized;
        ThumbnailCancellation cancelled;
        {
            std::scoped_lock lock(captureMutex);
            // Export capture must survive the renderer rebuild that export setup triggers; thumbnails need not.
            if (captureSession && exportCaptureCapacity != 0) {
                exportCaptureReopenCapacity = exportCaptureCapacity;
            }
            cancelCaptureLocked(cancelled);
            syncCaptureArbitratorLocked();
        }
        shutdownD3D11(frameTapError, frameTapMessage);
        if (hadRenderer && exporting::isOfflineRenderActivityActive()) {
            playback::log::debug(game::activeContext(), "Rebuilding overlay renderer during offline export ({})", frameTapMessage);
        }
        if (initialized) d3d12FrameTap.reset(frameTapError, std::move(frameTapMessage));
        if (imguiCtx) {
            auto* prev = ImGui::GetCurrentContext();
            ImGui::SetCurrentContext(imguiCtx);
            if (backendInit) ImGui_ImplDX12_Shutdown();
            ImGui::DestroyContext(imguiCtx);
            ImGui::SetCurrentContext(prev == imguiCtx ? nullptr : prev);
        }
        backendInit = false;
        imguiCtx    = nullptr;
        frames.clear();
        frameFences.clear();
        rtvHeap.Reset();
        srvHeap.Reset();
        fence.Reset();
        if (fenceEvent) CloseHandle(fenceEvent);
        fenceEvent = nullptr;
        swapChain3.Reset();
        device.Reset();
        commandQueue.Reset();
        swapChain      = nullptr;
        rtvDescSize    = 0;
        srvDescSize    = 0;
        lastFenceValue = 0;
        frameCursor    = 0;
        d3d12Geometry  = {};
        lastGameTextureIndex.reset();
        unfenced          = false;
        initialized       = false;
        renderingDisabled = false;
        missingQueue      = false;
        srvUsed.fill(false);
        d3d12ThumbnailTextures.clear();
        return true;
    }

    void* acquireD3D12ThumbnailTexture(std::string const& key, visuals::ReplayThumbnailPixels const& pixels) {
        if (!device || !commandQueue || !srvHeap || srvDescSize == 0 || pixels.width == 0 || pixels.height == 0
            || renderingDisabled || unfenced || std::ranges::find(srvUsed, false) == srvUsed.end()) {
            return nullptr;
        }

        D3D12_RESOURCE_DESC texDesc{};
        texDesc.Dimension        = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        texDesc.Width            = pixels.width;
        texDesc.Height           = pixels.height;
        texDesc.DepthOrArraySize = 1;
        texDesc.MipLevels        = 1;
        texDesc.Format           = DXGI_FORMAT_R8G8B8A8_UNORM;
        texDesc.SampleDesc.Count = 1;
        texDesc.Layout           = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        texDesc.Flags            = D3D12_RESOURCE_FLAG_NONE;
        D3D12_HEAP_PROPERTIES const
            defaultHeap{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
        UINT64                             totalBytes{};
        device->GetCopyableFootprints(&texDesc, 0, 1, 0, &footprint, nullptr, nullptr, &totalBytes);
        D3D12_RESOURCE_DESC const uploadDesc{
            D3D12_RESOURCE_DIMENSION_BUFFER,
            0,
            totalBytes,
            1,
            1,
            1,
            DXGI_FORMAT_UNKNOWN,
            {1, 0},
            D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
            D3D12_RESOURCE_FLAG_NONE
        };
        D3D12_HEAP_PROPERTIES const
                   uploadHeap{D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
        auto const textureBytes = device->GetResourceAllocationInfo(0, 1, &texDesc).SizeInBytes;
        auto const uploadBytes  = device->GetResourceAllocationInfo(0, 1, &uploadDesc).SizeInBytes;
        if (textureBytes > visuals::kThumbnailMemoryBudget
            || uploadBytes > visuals::kThumbnailMemoryBudget - textureBytes
            || !makeD3D12ThumbnailRoom(textureBytes + uploadBytes))
            return nullptr;
        D3D12ThumbnailTexture tex;
        tex.bytes         = textureBytes + uploadBytes;
        tex.uploadBytes   = uploadBytes;
        tex.lastUsedFrame = thumbnailBudget.currentFrame;
        if (FAILED(device->CreateCommittedResource(
                &defaultHeap,
                D3D12_HEAP_FLAG_NONE,
                &texDesc,
                D3D12_RESOURCE_STATE_COPY_DEST,
                nullptr,
                IID_PPV_ARGS(&tex.resource)
            ))) {
            return nullptr;
        }
        ComPtr<ID3D12Resource> upload;
        if (FAILED(device->CreateCommittedResource(
                &uploadHeap,
                D3D12_HEAP_FLAG_NONE,
                &uploadDesc,
                D3D12_RESOURCE_STATE_GENERIC_READ,
                nullptr,
                IID_PPV_ARGS(&upload)
            ))) {
            return nullptr;
        }

        void* mapped{};
        if (FAILED(upload->Map(0, nullptr, &mapped))) return nullptr;
        auto const rowPitch = footprint.Footprint.RowPitch;
        auto*      dst      = static_cast<uint8_t*>(mapped);
        for (uint32_t y = 0; y < pixels.height; ++y) {
            std::memcpy(
                dst + static_cast<size_t>(y) * rowPitch,
                pixels.rgba.data() + static_cast<size_t>(y) * pixels.width * 4,
                static_cast<size_t>(pixels.width) * 4
            );
        }
        upload->Unmap(0, nullptr);

        ComPtr<ID3D12CommandAllocator>    alloc;
        ComPtr<ID3D12GraphicsCommandList> list;
        if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)))
            || FAILED(
                device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&list))
            )) {
            return nullptr;
        }
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource       = upload.Get();
        src.Type            = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint = footprint;
        D3D12_TEXTURE_COPY_LOCATION texDst{};
        texDst.pResource        = tex.resource.Get();
        texDst.Type             = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        texDst.SubresourceIndex = 0;
        list->CopyTextureRegion(&texDst, 0, 0, 0, &src, nullptr);
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource   = tex.resource.Get();
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        barrier.Transition.StateAfter  = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        list->ResourceBarrier(1, &barrier);
        if (FAILED(list->Close())) return nullptr;

        allocateSrv(srvUsed, srvHeap.Get(), srvDescSize, tex.srvCpu, tex.srvGpu);
        if (tex.srvCpu.ptr == 0 || tex.srvGpu.ptr == 0) return nullptr;
        D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        srvDesc.Shader4ComponentMapping   = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(0, 1, 2, 3);
        srvDesc.Format                    = DXGI_FORMAT_R8G8B8A8_UNORM;
        srvDesc.ViewDimension             = D3D12_SRV_DIMENSION_TEXTURE2D;
        srvDesc.Texture2D.MostDetailedMip = 0;
        srvDesc.Texture2D.MipLevels       = 1;
        device->CreateShaderResourceView(tex.resource.Get(), &srvDesc, tex.srvCpu);

        tex.upload          = std::move(upload);
        tex.uploadAllocator = std::move(alloc);
        tex.uploadList      = list;
        tex.uploadFence     = UINT64_MAX;
        tex.lastUseFence    = UINT64_MAX;
        auto [it, inserted] = d3d12ThumbnailTextures.emplace(key, std::move(tex));
        if (!inserted) return nullptr;
        ID3D12CommandList* const lists[]{list.Get()};
        commandQueue->ExecuteCommandLists(1, lists);
        unfenced  = true;
        UINT64 fv = lastFenceValue + 1;
        if (FAILED(commandQueue->Signal(fence.Get(), fv))) {
            renderingDisabled = true;
            playback::log::error(game::activeContext(), "Replay thumbnail upload disabled: fence signal failed");
            return nullptr;
        }
        lastFenceValue          = fv;
        unfenced                = false;
        it->second.uploadFence  = fv;
        it->second.lastUseFence = fv;
        return reinterpret_cast<void*>(it->second.srvGpu.ptr);
    }
};

ImGuiRenderer gImGuiRenderer;

ImGuiRenderer::ImGuiRenderer() : mImpl(std::make_unique<Impl>()) {}
ImGuiRenderer::~ImGuiRenderer() {
    // At process detach the OS may have killed a worker while it owned a mutex. Only explicit
    // shutdown, outside the loader lock, can safely join workers and drain GPU resources.
    if (!mShutdownComplete.load(std::memory_order_acquire)) (void)mImpl.release();
}

void ImGuiRenderer::setContext(EditorContext* context) {
    std::scoped_lock lock(mImpl->mutex);
    if (context) mShutdownComplete.store(false, std::memory_order_release);
    mImpl->editorContext = context;
    if (!context) {
        setReplayUIActive(false);
        setReplayThirdPersonOrbitMode(false);
    }
}

void ImGuiRenderer::setViewModels(
    state::browser::ReplayBrowserViewModel*,
    state::recording::RecordingViewModel*   recordingVm,
    state::editor::EditorViewModel*         editorVm
) {
    std::scoped_lock lock(mImpl->mutex);
    mImpl->recordingVm = recordingVm;
    mImpl->editorVm = editorVm;
    mImpl->editorRoot = editorVm ? game::activeContext().editorRoot : nullptr;
}

void ImGuiRenderer::requestReplayThumbnailCapture() { requestReplayThumbnailCapture(0); }

void ImGuiRenderer::requestReplayThumbnailCapture(uint64_t sessionId) { (void)requestThumbnailReceipt(sessionId, {}); }

bool ImGuiRenderer::requestThumbnailReceipt(uint64_t sessionId, ThumbnailCompletion completion) {
    if (sessionId == 0) return false;
    ThumbnailCancellation cancelled;
    std::scoped_lock      lock(mImpl->captureMutex);
    // Thumbnails and export share one frame tap session, so a thumbnail must never displace a running export.
    if (!mImpl->captureArbitrator.canStartThumbnail()) return false;
    mImpl->cancelCaptureLocked(cancelled);
    visuals::FrameTapSession session;
    auto const               opened = mImpl->frameTap.open({1, 1, true}, session);
    if (opened != visuals::FrameTapOpenResult::Opened) return false;
    visuals::FrameTicket const ticket{0, 0, 1};
    if (mImpl->frameTap.tryArm(session, ticket) != visuals::FrameTapArmResult::Armed) {
        mImpl->frameTap.close(session);
        return false;
    }
    mImpl->captureSession      = session;
    mImpl->thumbnailSessionId  = sessionId;
    mImpl->thumbnailCompletion = std::move(completion);
    return true;
}

void ImGuiRenderer::cancelReplayThumbnailCapture(uint64_t sessionId) {
    ThumbnailCancellation cancelled;
    std::scoped_lock      lock(mImpl->captureMutex);
    if (!mImpl->captureArbitrator.canSaveThumbnail()) return;
    if (mImpl->thumbnailSessionId != 0 && (sessionId == 0 || sessionId == mImpl->thumbnailSessionId)) {
        mImpl->cancelCaptureLocked(cancelled);
    }
}

bool ImGuiRenderer::saveReplayThumbnail(std::filesystem::path const& output) {
    uint64_t sessionId;
    {
        std::scoped_lock lock(mImpl->captureMutex);
        sessionId = mImpl->thumbnailSessionId;
    }
    return sessionId != 0 && saveReplayThumbnail(sessionId, output);
}

bool ImGuiRenderer::saveReplayThumbnail(uint64_t sessionId, std::filesystem::path const& output) {
    std::optional<visuals::FrameTapSession> session;
    {
        std::scoped_lock lock(mImpl->captureMutex);
        // The session would belong to a running export, whose frames must not be consumed or closed here.
        if (!mImpl->captureArbitrator.canSaveThumbnail() || sessionId == 0 || mImpl->thumbnailSessionId != sessionId
            || !mImpl->captureSession || mImpl->thumbnailCompletion)
            return false;
        session = mImpl->captureSession;
    }
    // Allow cancellation during GPU readback, then revalidate both the recording and the frame tap.
    auto             frame = mImpl->frameTap.waitPop(*session, std::chrono::milliseconds(GpuWaitTimeoutMs));
    std::scoped_lock lock(mImpl->captureMutex);
    if (!mImpl->captureArbitrator.canSaveThumbnail() || mImpl->thumbnailSessionId != sessionId || !mImpl->captureSession
        || mImpl->captureSession->id != session->id)
        return false;
    bool const saved = frame
                    && visuals::writeReplayThumbnailPng(
                           output,
                           *frame,
                           visuals::kReplayThumbnailWidth,
                           visuals::kReplayThumbnailHeight
                    );
    mImpl->frameTap.close(*session);
    mImpl->captureSession.reset();
    mImpl->thumbnailSessionId = 0;
    return saved;
}

bool ImGuiRenderer::openExportCapture(uint32_t capacity, uint32_t downsample, std::optional<uint32_t> alphaKey) {
    if (capacity == 0 || downsample == 0) return false;
    ThumbnailCancellation cancelled;
    std::scoped_lock      lock(mImpl->captureMutex);
    mImpl->exportCaptureReopenCapacity = 0;
    mImpl->exportCaptureCapacity       = 0;
    mImpl->exportCaptureDownsample     = 1;
    mImpl->exportCaptureAlphaKey.reset();
    mImpl->syncCaptureArbitratorLocked();
    mImpl->cancelCaptureLocked(cancelled);
    visuals::FrameTapSession session;
    if (mImpl->frameTap.open({capacity, downsample, false, alphaKey}, session) != visuals::FrameTapOpenResult::Opened)
        return false;
    mImpl->captureSession          = session;
    mImpl->exportCaptureCapacity   = capacity;
    mImpl->exportCaptureDownsample = downsample;
    mImpl->exportCaptureAlphaKey   = alphaKey;
    mImpl->syncCaptureArbitratorLocked();
    return true;
}

void ImGuiRenderer::closeExportCapture() {
    ThumbnailCancellation cancelled;
    std::scoped_lock      lock(mImpl->captureMutex);
    mImpl->exportCaptureReopenCapacity = 0;
    mImpl->exportCaptureCapacity       = 0;
    mImpl->exportCaptureDownsample     = 1;
    mImpl->exportCaptureAlphaKey.reset();
    mImpl->syncCaptureArbitratorLocked();
    mImpl->cancelCaptureLocked(cancelled);
}

bool ImGuiRenderer::armExportCapture(visuals::FrameTicket const& ticket) {
    std::optional<visuals::FrameTapSession> session;
    {
        std::scoped_lock lock(mImpl->captureMutex);
        session = mImpl->captureSession;
    }
    if (!session) return false;
    if (mImpl->frameTap.tryArm(*session, ticket) != visuals::FrameTapArmResult::Armed) return false;
    return true;
}

std::optional<visuals::CapturedFrame> ImGuiRenderer::collectExportFrame(std::chrono::milliseconds wait) {
    std::optional<visuals::FrameTapSession> session;
    {
        std::scoped_lock lock(mImpl->captureMutex);
        session = mImpl->captureSession;
    }
    if (!session) return std::nullopt;
    if (wait > std::chrono::milliseconds::zero()) return mImpl->frameTap.waitPop(*session, wait);
    return mImpl->frameTap.tryPop(*session);
}

visuals::FrameTapStatus ImGuiRenderer::exportCaptureStatus() const {
    std::optional<visuals::FrameTapSession> session;
    {
        std::scoped_lock lock(mImpl->captureMutex);
        session = mImpl->captureSession;
    }
    if (!session) return {};
    return mImpl->frameTap.status(*session);
}

void* ImGuiRenderer::acquireReplayThumbnailTexture(std::filesystem::path const& path) {
    auto& p      = *mImpl;
    auto  keyStr = path.generic_string();
    auto  found  = p.d3d11ThumbnailTextures.find(keyStr);
    if (found != p.d3d11ThumbnailTextures.end()) {
        if (found->second.stale) return nullptr;
        found->second.lastUsedFrame = p.thumbnailBudget.currentFrame;
        return found->second.srv.Get();
    }
    auto found12 = p.d3d12ThumbnailTextures.find(keyStr);
    if (found12 != p.d3d12ThumbnailTextures.end()) {
        if (found12->second.stale || p.renderingDisabled) return nullptr;
        found12->second.lastUsedFrame = p.thumbnailBudget.currentFrame;
        return reinterpret_cast<void*>(found12->second.srvGpu.ptr);
    }
    if (!p.thumbnailBudget.canUpload()) return nullptr;
    auto const decoded = p.thumbnailLoader.request(path);
    if (!decoded || decoded->rgba.empty()) return nullptr;
    auto const& pixels = *decoded;
    p.thumbnailBudget.recordUpload();
    if (p.d3d11Device) {
        auto const bytes = static_cast<UINT64>(pixels.rgba.size());
        if (!p.makeD3D11ThumbnailRoom(bytes)) return nullptr;
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width            = pixels.width;
        desc.Height           = pixels.height;
        desc.MipLevels        = 1;
        desc.ArraySize        = 1;
        desc.Format           = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage            = D3D11_USAGE_DEFAULT;
        desc.BindFlags        = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA data{};
        data.pSysMem     = pixels.rgba.data();
        data.SysMemPitch = pixels.width * 4;
        Impl::D3D11ThumbnailTexture texture;
        texture.bytes         = bytes;
        texture.lastUsedFrame = p.thumbnailBudget.currentFrame;
        if (FAILED(p.d3d11Device->CreateTexture2D(&desc, &data, &texture.texture))
            || FAILED(p.d3d11Device->CreateShaderResourceView(texture.texture.Get(), nullptr, &texture.srv)))
            return nullptr;
        auto [it, inserted] = p.d3d11ThumbnailTextures.emplace(keyStr, std::move(texture));
        return inserted ? it->second.srv.Get() : nullptr;
    }
    if (p.device && p.commandQueue) return p.acquireD3D12ThumbnailTexture(keyStr, pixels);
    return nullptr;
}

bool ImGuiRenderer::render(IDXGISwapChain* swapChain, bool allowFrameCapture) {
    bool const rendered = renderInternal(swapChain, true, allowFrameCapture, false);
    mImpl->collectThumbnail();
    return rendered;
}

bool ImGuiRenderer::renderExportOverlay(IDXGISwapChain* swapChain) {
    return renderInternal(swapChain, true, true, true);
}

bool ImGuiRenderer::captureSubmittedScene() {
    IDXGISwapChain* swapChain{};
    {
        std::scoped_lock lock(mImpl->mutex);
        swapChain =
            mImpl->initialized ? mImpl->swapChain : (mImpl->d3d11Initialized ? mImpl->d3d11SwapChain : nullptr);
    }
    bool const captured = swapChain && mImpl->frameTap.hasArmedCapture()
                       && renderInternal(swapChain, false, true, false);
    game::native::sceneComplete(game::activeContext(), true);
    return captured;
}

bool ImGuiRenderer::canCaptureSubmittedScene() const {
    std::scoped_lock lock(mImpl->mutex);
    return (mImpl->initialized && mImpl->swapChain) || (mImpl->d3d11Initialized && mImpl->d3d11SwapChain);
}

void ImGuiRenderer::pollFrameCapture() {
    std::scoped_lock lock(mImpl->mutex);
    if (mImpl->d3d11Initialized) mImpl->d3d11FrameTap.poll(mImpl->d3d11Context.Get());
}

bool ImGuiRenderer::isD3D12RendererActive() const { return playback::editor::graphics::isD3D12RendererActive(); }

bool ImGuiRenderer::renderInternal(
    IDXGISwapChain* swapChain,
    bool            allowUi,
    bool            allowFrameCapture,
    bool            forceExportOverlay
) {
    if (isExportSurfaceSwapChain(swapChain)) return false;
    auto&            p = *mImpl;
    std::scoped_lock lk(p.mutex);

    if (!isTimelineRenderingEnabled()) return false;
    if (!swapChain) return false;
    // A pass without UI is not at a Present, so it may only use the backend the last Present left running; building
    // one is left to the next Present, which is handed a swap chain that is known to exist.
    if (!allowUi
        && !((p.initialized && swapChain == p.swapChain) || (p.d3d11Initialized && swapChain == p.d3d11SwapChain))) {
        return false;
    }
    mShutdownComplete.store(false, std::memory_order_release);
    if (p.exportSurface.retiring && !p.destroyExportSurface()) return false;

    auto const state               = p.editorContext ? p.editorContext->snapshot() : EditorState{};
    bool const exportActive        = exporting::isExportActive(state.exportStatus.state);
    bool const recordDialogVisible = p.recordingVm && p.recordingVm->isDialogVisible();
    bool       nativeMenuOpen      = false;
    bool       nonSpectatorMode    = false;
    bool const needsSessionState = core::ui::shouldQueryFrameSessionState({
        .editorVisible       = state.editorVisible,
        .browserVisible      = state.browser.visible,
        .recordDialogVisible = recordDialogVisible,
        .exportActive        = exportActive,
        .forceExportOverlay  = forceExportOverlay,
        .frameCaptureArmed   = allowFrameCapture && p.frameTap.hasArmedCapture(),
    });
    if (allowUi && needsSessionState) {
        auto const session = game::client::sessionState(game::activeContext());
        bool const pauseScreenOpen =
            state.editorVisible && session.inWorld && session.screenName == "pause_screen";
        nativeMenuOpen = core::ui::evaluateNativeMenuOpen({
            .inWorld             = session.inWorld,
            .browserVisible      = state.browser.visible,
            .recordDialogVisible = recordDialogVisible,
            .screenOpen          = session.screenOpen,
            .screenName          = session.screenName,
            .scheduledPopCount   = session.scheduledPopCount,
            .prevNativeMenuOpen  = p.wasNativeMenuOpen,
        });
        nonSpectatorMode = state.editorVisible && playback::core::replay::isNonSpectatorSession(session);
        if (pauseScreenOpen && !p.wasPauseScreenOpen && !exportActive && !state.paused && p.editorContext) {
            EditorAction pauseAction{};
            pauseAction.type  = EditorActionType::SetPaused;
            pauseAction.value = true;
            p.editorContext->submit(std::move(pauseAction));
        }
        p.wasPauseScreenOpen = pauseScreenOpen;
        p.wasNativeMenuOpen  = nativeMenuOpen;
    } else if (allowUi) {
        p.wasPauseScreenOpen = false;
        p.wasNativeMenuOpen  = false;
    }
    core::ui::OverlayFrameInputs frameInputs{};
    frameInputs.allowUi             = allowUi && p.editorContext;
    frameInputs.transitioning       = false;
    frameInputs.browserVisible      = state.browser.visible;
    frameInputs.editorVisible       = state.editorVisible;
    frameInputs.exportActive        = exportActive;
    frameInputs.forceExportOverlay  = forceExportOverlay;
    frameInputs.recordDialogVisible = recordDialogVisible;
    frameInputs.nativeMenuOpen      = nativeMenuOpen;
    frameInputs.editorUiHidden      = state.editorVisible && state.editorUiHidden;
    frameInputs.nonSpectatorMode    = nonSpectatorMode;
    auto const frameDecision        = core::ui::evaluateOverlayFramePolicy(frameInputs);
    bool const browserOpen          = frameDecision.browserOpen;
    bool const exportOverlay        = frameDecision.exportOverlay;
    bool const recordDialog         = frameDecision.recordDialog;
    bool const uiActive             = frameDecision.uiActive;
    bool const nativeMenuYield      = frameDecision.nativeMenuYield;
    bool const editorUiHiddenYield  = frameDecision.editorUiHiddenYield;
    bool const nonSpectatorYield    = frameDecision.nonSpectatorYield;
    // A pass without UI only captures, between two Presents, so it leaves what the UI owns as the last Present set it.
    if (allowUi) {
        p.recordDialogActive = recordDialog;
        input::setBlockNativePause(exportActive);
        input::setNativeMenuOpen(nativeMenuYield);
        input::setEditorUiHidden(editorUiHiddenYield);
        setReplayNativeMenuOpen(nativeMenuYield);
        if (nativeMenuYield || editorUiHiddenYield || nonSpectatorYield) {
            input::setEditorConsumesEscape(false);
            setReplayGameViewport(0.0f, 0.0f, 0.0f, 0.0f);
            setReplayGameViewportExclusion(0.0f, 0.0f, 0.0f, 0.0f);
        }
        if (!uiActive) {
            setReplayUIActive(false);
            setReplayThirdPersonOrbitMode(false);
            if (!nativeMenuYield) input::setEditorConsumesEscape(false);
        }
        if ((!forceExportOverlay || !exportOverlay) && !p.resetExportSurface()) return false;
    }

    auto const browserRevision = allowUi && state.browser.snapshot ? state.browser.snapshot->revision : 0;
    if (allowUi && (p.browserVisible != browserOpen || p.browserSnapshotRevision != browserRevision)) {
        auto stamps = Impl::thumbnailStamps(browserOpen ? state.browser.snapshot.get() : nullptr);
        if (p.browserVisible != browserOpen) p.clearBrowserThumbnailTextures();
        else p.retainBrowserThumbnailTextures(stamps);
        p.browserThumbnailStamps  = std::move(stamps);
        p.browserVisible          = browserOpen;
        p.browserSnapshotRevision = browserRevision;
    }
    if (p.d3d11Initialized) p.d3d11FrameTap.poll(p.d3d11Context.Get());
    // Capturing before the native render returns yields a sky-only frame.
    bool const sceneReady = !exporting::isOfflineRenderActivityActive() || exporting::isOfflineRenderSceneSubmitted();
    bool const captureActive = allowFrameCapture && sceneReady && p.frameTap.hasArmedCapture();
    if (!uiActive && !captureActive && !forceExportOverlay) {
        // Keep the backend warm while yielding to a native menu, hidden editor UI, or non-spectator mode so resuming has no flicker.
        if (allowUi && !nativeMenuYield && !editorUiHiddenYield && !nonSpectatorYield) {
            // A submitted one-shot capture needs no render pass, but the backend must outlive its collection.
            auto const tap = p.frameTap.status({});
            bool const tapBusy =
                tap.state == visuals::FrameTapState::Active || tap.bufferedFrames != 0 || tap.inFlightFrames != 0;
            if (!exporting::isOfflineRenderActivityActive() && !p.frameTap.requiresRenderPass() && !tapBusy
                && (p.initialized || p.d3d11Initialized)) {
                p.shutdown();
            }
        }
        return false;
    }
    auto now = std::chrono::steady_clock::now();
    if (allowUi && p.initialized && swapChain == p.swapChain) p.lastPresent = now;

    if (p.nativeRendererResetting) return false;

    ComPtr<ID3D11Device> d3d11Device;
    if (SUCCEEDED(swapChain->GetDevice(IID_PPV_ARGS(&d3d11Device)))) {
        if (p.initialized && !p.shutdown()) return false;
        if (uiActive) {
            MouseInputAttempt inputAttempt;
            if (!p.renderD3D11(
                    swapChain,
                    true,
                    captureActive,
                    state,
                    forceExportOverlay && exportOverlay,
                    std::nullopt,
                    false,
                    frameDecision.editorOpen || exportOverlay
                )) {
                return false;
            }
            inputAttempt.commit();
        } else if (!p.renderD3D11(
                       swapChain,
                       false,
                       captureActive,
                       state,
                       false,
                       std::nullopt,
                       editorUiHiddenYield || nonSpectatorYield
                   )) {
            return false;
        }
        return true;
    }

    ComPtr<ID3D12Device> d3d12Device;
    if (FAILED(swapChain->GetDevice(IID_PPV_ARGS(&d3d12Device)))) return false;
    if (p.d3d11Initialized) p.shutdownD3D11();

    ComPtr<ID3D12CommandQueue> q;
    auto const                 geometry = querySwapChainGeometry(swapChain);
    if (!geometry || geometry->width == 0 || geometry->height == 0) return false;
    if (p.initialized && swapChain == p.swapChain && *geometry != p.d3d12Geometry) {
        bool const preserveIdentity = exporting::isOfflineRenderActivityActive() || exporting::isExportActivityActive();
        if (!p.shutdown(visuals::FrameTapError::Resize, "Swap chain resized during frame capture")) return false;
        if (preserveIdentity) p.swapChain = swapChain;
        p.initFailed      = false;
        p.lastInitAttempt = {};
        if (!allowUi) return false;
    }
    if (p.initialized && swapChain != p.swapChain) {
        q                                  = getSwapChainQueue(swapChain);
        auto const area                    = geometry->area();
        bool const replacementDelayElapsed = now - p.lastPresent >= SwapChainReplacementDelay;
        if (!q || area == 0
            || (!exporting::isOfflineRenderActivityActive() && !exporting::isExportActivityActive()
                && !replacementDelayElapsed && area <= p.d3d12Geometry.area())) {
            return false;
        }
        if (!p.shutdown()) return false;
    }

    std::optional<MouseInputAttempt> ia;
    if (allowUi) ia.emplace();
    if (!p.initialized) {
        if (!q) q = getSwapChainQueue(swapChain);
        if (!q) {
            if (!p.missingQueue) {
                playback::log::warn(game::activeContext(), "Replay ImGui timeline cannot render: no command queue available");
                p.missingQueue = true;
            }
            return false;
        }
        if (now - p.lastInitAttempt < std::chrono::milliseconds(500)) return false;
        p.lastInitAttempt = now;
        if (!p.init(swapChain, q.Get())) {
            if (!p.initFailed) {
                playback::log::warn(game::activeContext(), "Unable to initialize replay ImGui timeline");
                p.initFailed = true;
            }
            return false;
        }
    }

    if (p.renderingDisabled || !p.swapChain3 || p.frames.empty()) return false;
    UINT const fi = p.swapChain3->GetCurrentBackBufferIndex();
    if (fi >= static_cast<UINT>(p.frames.size())) return false;
    auto&       f             = p.frames[fi];
    auto* const captureSource = f.backBuffer.Get();
    if (!waitForFence(f.fenceValue, p.fence, p.fenceEvent)) return false;
    if (p.frameFences.empty()) return false;
    size_t slot = p.frameCursor % p.frameFences.size();
    if (!waitForFence(p.frameFences[slot], p.fence, p.fenceEvent)) return false;

    auto const bd = f.backBuffer->GetDesc();
    if (bd.Width == 0 || bd.Height == 0) return false;
    // The export preview reuses the editor viewport copy, since the back buffer already holds the clean world frame.
    // A seek freeze leaves no world in the back buffer, so the viewport keeps the last copied frame.
    bool const seekFrozen      = !exportOverlay && isSeekDisplayFrozen() && p.lastGameTextureIndex.has_value();
    bool const copyGameTexture =
        !editorUiHiddenYield && !nonSpectatorYield && ((!exportOverlay && !seekFrozen) || captureActive);

    // Export UI goes to its own window-sized layer, so the export resolution cannot blur it.
    bool const exportUi  = uiActive && forceExportOverlay && exportOverlay;
    bool const surfaceUi = exportUi && p.ensureExportSurface(swapChain, false, p.rtvFormat);
    if (p.exportSurface.retiring) return false;
    bool const drawUi           = exportUi ? surfaceUi : uiActive;
    bool const drawOnBackBuffer = drawUi && !surfaceUi;

    ImGuiContextRestore cr;
    if (drawUi) {
        auto const surfaceMetrics = surfaceUi
                                      ? p.exportSurfaceMetrics()
                                      : getImGuiSurfaceMetrics(swapChain, static_cast<uint32_t>(bd.Width), bd.Height);
        ImGui::SetCurrentContext(p.imguiCtx);
        auto& io                   = ImGui::GetIO();
        io.DisplaySize             = surfaceMetrics.displaySize;
        io.DisplayFramebufferScale = surfaceMetrics.framebufferScale;
        applyReplayUIScale(io.DisplaySize.y);
        auto fn         = std::chrono::steady_clock::now();
        io.DeltaTime    = std::clamp(std::chrono::duration<float>(fn - p.lastFrameTime).count(), 1.f / 240.f, 0.25f);
        p.lastFrameTime = fn;

        ImGui_ImplDX12_NewFrame();
        // Forward MCBE key events to ImGui keyboard state
        syncReplayUiInput();
        bool const blockGameInput =
            state.browser.visible || p.recordDialogActive || exporting::isExportActive(state.exportStatus.state);
        beginReplayMouseFrame(io.DisplaySize.x, io.DisplaySize.y, blockGameInput);
        ImGui::NewFrame();
        {
            // During export only captured frames refresh the copy, so show the latest one instead of this slot.
            auto const textureIndex = exportOverlay || seekFrozen ? p.lastGameTextureIndex : std::optional<UINT>{fi};
            p.drawOverlayUiFrame(
                state,
                io.DeltaTime,
                frameDecision.editorOpen || exportOverlay,
                textureIndex ? static_cast<ImTextureID>(p.frames[*textureIndex].gameSrvGpu.ptr) : ImTextureID{}
            );
        }
        endReplayMouseFrame(getSwapChainWindow(swapChain));
        ImGui::Render();
        p.thumbnailLoader.endFrame();
        if (p.renderingDisabled) return false;
    }

    if (FAILED(f.commandAllocator->Reset())) return false;
    if (FAILED(f.commandList->Reset(f.commandAllocator.Get(), nullptr))) return false;

    std::array<D3D12_RESOURCE_BARRIER, 3> toCopy{};
    UINT                                  copyBarrierCount{};
    auto addCopyBarrier = [&](ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
        auto& barrier                  = toCopy[copyBarrierCount++];
        barrier.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource   = resource;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = before;
        barrier.Transition.StateAfter  = after;
    };
    if (captureActive) addCopyBarrier(captureSource, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE);
    if (copyGameTexture) {
        if (!captureActive) {
            addCopyBarrier(f.backBuffer.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE);
        }
        addCopyBarrier(f.gameTexture.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    }
    if (copyBarrierCount != 0) f.commandList->ResourceBarrier(copyBarrierCount, toCopy.data());
    bool const frameTapSubmitted = captureActive
                                && p.d3d12FrameTap.capture(
                                    p.device.Get(),
                                    p.commandQueue.Get(),
                                    f.commandList.Get(),
                                    captureSource,
                                    static_cast<uint32_t>(D3D12_RESOURCE_STATE_COPY_SOURCE)
                                );
    // Consume the marker so the next armed frame waits for its own scene submission.
    if (frameTapSubmitted) exporting::clearOfflineRenderSceneSubmitted();
    if (copyGameTexture) {
        f.commandList->CopyResource(f.gameTexture.Get(), f.backBuffer.Get());
        p.lastGameTextureIndex = fi;
    }

    std::array<D3D12_RESOURCE_BARRIER, 3> toRender{};
    UINT                                  renderBarrierCount{};
    auto addRenderBarrier = [&](ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
        auto& barrier                  = toRender[renderBarrierCount++];
        barrier.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource   = resource;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = before;
        barrier.Transition.StateAfter  = after;
    };
    if (captureActive) {
        addRenderBarrier(
            captureSource,
            D3D12_RESOURCE_STATE_COPY_SOURCE,
            drawOnBackBuffer ? D3D12_RESOURCE_STATE_RENDER_TARGET : D3D12_RESOURCE_STATE_PRESENT
        );
    }
    if (copyGameTexture) {
        if (!captureActive) {
            addRenderBarrier(
                f.backBuffer.Get(),
                D3D12_RESOURCE_STATE_COPY_SOURCE,
                drawOnBackBuffer ? D3D12_RESOURCE_STATE_RENDER_TARGET : D3D12_RESOURCE_STATE_PRESENT
            );
        }
        addRenderBarrier(
            f.gameTexture.Get(),
            D3D12_RESOURCE_STATE_COPY_DEST,
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE
        );
    } else if (drawOnBackBuffer && !captureActive) {
        addRenderBarrier(f.backBuffer.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
    }
    if (renderBarrierCount != 0) f.commandList->ResourceBarrier(renderBarrierCount, toRender.data());
    if (drawUi) {
        ID3D12DescriptorHeap* dh[]{p.srvHeap.Get()};
        if (surfaceUi) {
            auto const si = p.exportSurface.swapChain->GetCurrentBackBufferIndex() % ExportSurfaceBufferCount;
            D3D12_RESOURCE_BARRIER surfaceBarrier{};
            surfaceBarrier.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            surfaceBarrier.Transition.pResource   = p.exportSurface.buffers[si].Get();
            surfaceBarrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            surfaceBarrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
            surfaceBarrier.Transition.StateAfter  = D3D12_RESOURCE_STATE_RENDER_TARGET;
            f.commandList->ResourceBarrier(1, &surfaceBarrier);
            auto const surfaceRtv = p.exportSurface.rtvs[si];
            f.commandList->OMSetRenderTargets(1, &surfaceRtv, FALSE, nullptr);
            f.commandList->ClearRenderTargetView(surfaceRtv, OpaqueBlack, 0, nullptr);
            f.commandList->SetDescriptorHeaps(1, dh);
            ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), f.commandList.Get());
            std::swap(surfaceBarrier.Transition.StateBefore, surfaceBarrier.Transition.StateAfter);
            f.commandList->ResourceBarrier(1, &surfaceBarrier);
        } else {
            f.commandList->OMSetRenderTargets(1, &f.rtv, FALSE, nullptr);
            if (!browserOpen && !p.recordDialogActive && !exportOverlay) {
                float cc[]{0.055f, 0.055f, 0.065f, 1};
                f.commandList->ClearRenderTargetView(f.rtv, cc, 0, nullptr);
            }
            f.commandList->SetDescriptorHeaps(1, dh);
            ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), f.commandList.Get());
        }
    }
    ++p.frameCursor;

    if (drawOnBackBuffer) {
        D3D12_RESOURCE_BARRIER toPresent{};
        toPresent.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toPresent.Transition.pResource   = f.backBuffer.Get();
        toPresent.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        toPresent.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        toPresent.Transition.StateAfter  = D3D12_RESOURCE_STATE_PRESENT;
        f.commandList->ResourceBarrier(1, &toPresent);
    }
    if (FAILED(f.commandList->Close())) {
        if (frameTapSubmitted) {
            p.d3d12FrameTap.submissionFailed(
                visuals::FrameTapError::BackendUnavailable,
                "Unable to close the D3D12 frame capture command list"
            );
        }
        return false;
    }
    ID3D12CommandList* cl[]{f.commandList.Get()};
    p.commandQueue->ExecuteCommandLists(1, cl);
    p.unfenced = true;
    UINT64 fv  = p.lastFenceValue + 1;
    if (FAILED(p.commandQueue->Signal(p.fence.Get(), fv))) {
        if (frameTapSubmitted) {
            p.d3d12FrameTap.submissionFailed(
                visuals::FrameTapError::FenceFailed,
                "Unable to signal the D3D12 frame capture fence"
            );
        }
        p.renderingDisabled = true;
        playback::log::error(game::activeContext(), "Replay ImGui timeline disabled: fence signal failed");
        return false;
    }
    p.lastFenceValue    = fv;
    p.unfenced          = false;
    f.fenceValue        = fv;
    p.frameFences[slot] = fv;
    for (auto& [_, texture] : p.d3d12ThumbnailTextures) {
        if (texture.lastUsedFrame == p.thumbnailBudget.currentFrame) texture.lastUseFence = fv;
    }
    if (frameTapSubmitted) p.d3d12FrameTap.submitted(p.fence.Get(), fv);
    if (surfaceUi) p.presentExportSurface();
    if (drawUi) ia->commit();
    return true;
}

bool ImGuiRenderer::beforeRendererReset(bool shuttingDown) {
    std::scoped_lock lock(mImpl->mutex);
    auto* const      swapChain      = mImpl->swapChain;
    auto* const      d3d11SwapChain = mImpl->d3d11SwapChain;
    if (!shuttingDown && exporting::isOfflineRenderActivityActive()) {
        if (auto* const trackedSwapChain = swapChain ? swapChain : d3d11SwapChain) {
            DXGI_SWAP_CHAIN_DESC description{};
            if (SUCCEEDED(trackedSwapChain->GetDesc(&description))) {
                playback::log::warn(
                    game::activeContext(),
                    "Swap-chain reset during offline export (bufferCount={}, size={}x{}, format={}, flags=0x{:X}, "
                    "captureArmed={})",
                    description.BufferCount,
                    description.BufferDesc.Width,
                    description.BufferDesc.Height,
                    static_cast<uint32_t>(description.BufferDesc.Format),
                    description.Flags,
                    mImpl->frameTap.hasArmedCapture()
                );
            } else {
                playback::log::warn(
                    game::activeContext(),
                    "Swap-chain reset during offline export (descriptor unavailable, captureArmed={})",
                    mImpl->frameTap.hasArmedCapture()
                );
            }
        }
    }
    mImpl->nativeRendererResetting = true;
    // Release our back-buffer references before BGFX tears down its render targets, not just at ResizeBuffers.
    mImpl->nativeRendererResetReady =
        mImpl->shutdown(visuals::FrameTapError::Resize, "Native renderer reset during frame capture");
    if (mImpl->nativeRendererResetReady) {
        // Offline export uses this identity to admit the first Present that rebuilds its capture backend.
        if (!shuttingDown) {
            mImpl->swapChain      = swapChain;
            mImpl->d3d11SwapChain = d3d11SwapChain;
        }
        mImpl->initFailed      = false;
        mImpl->lastInitAttempt = {};
    }
    return mImpl->nativeRendererResetReady;
}

void ImGuiRenderer::afterRendererReset() {
    std::scoped_lock lock(mImpl->mutex);
    // A failed fence wait must not revive resources from the previous renderer generation.
    mImpl->nativeRendererResetting = !mImpl->nativeRendererResetReady;
}

void ImGuiRenderer::onDeviceLost(IDXGISwapChain* sc, long result) {
    if (!sc || isExportSurfaceSwapChain(sc)) return;
    std::scoped_lock lk(mImpl->mutex);
    if (sc == mImpl->swapChain || sc == mImpl->d3d11SwapChain) {
        HRESULT deviceReason = E_POINTER;
        HRESULT deviceResult = E_FAIL;
        if (ComPtr<ID3D12Device> device12; SUCCEEDED(deviceResult = sc->GetDevice(IID_PPV_ARGS(&device12)))) {
            deviceReason = device12->GetDeviceRemovedReason();
        } else if (ComPtr<ID3D11Device> device11; SUCCEEDED(deviceResult = sc->GetDevice(IID_PPV_ARGS(&device11)))) {
            deviceReason = device11->GetDeviceRemovedReason();
        }
        playback::log::error(
            game::activeContext(),
            "Graphics device lost during frame capture (flip=0x{:08X}, device=0x{:08X}, query=0x{:08X})",
            static_cast<uint32_t>(result),
            static_cast<uint32_t>(deviceReason),
            static_cast<uint32_t>(deviceResult)
        );
        mImpl->shutdown(visuals::FrameTapError::DeviceLost, "Graphics device was lost during frame capture");
    }
    unbindSwapChainQueue(sc);
}

bool ImGuiRenderer::shutdown() {
    std::scoped_lock lk(mImpl->mutex);
    mShutdownComplete.store(false, std::memory_order_release);
    bool const drained = mImpl->shutdown();
    mImpl->d3d12FrameTap.shutdown();
    if (!drained) return false;
    mImpl->thumbnailLoader.stop();
    mImpl->nativeRendererResetting  = false;
    mImpl->nativeRendererResetReady = true;
    mImpl->initFailed               = false;
    mImpl->lastInitAttempt          = {};
    mShutdownComplete.store(true, std::memory_order_release);
    return true;
}

IOverlayRenderer& overlayRenderer() { return gImGuiRenderer; }

} // namespace playback::editor::graphics

namespace playback::platform::windows::mc {
void bindEditor(game::Context& c, core::recording::Recorder& recorder, state::EditorContext& editorContext,
                state::recording::RecordingViewModel& dialog, state::editor::EditorViewModel& vm,
                playback::editor::ui::EditorRootView& root) {
    namespace graphics = playback::editor::graphics;
    c.recorder = &recorder;
    c.editorContext = &editorContext;
    c.recordingDialog = &dialog;
    c.editorRoot = &root;
    root.setCameraProviders({graphics::currentRenderCameraProjection, graphics::currentRendererCameraState});
    root.setRequestNativePauseHandler(playback::editor::input::requestNativePauseMenu);
    if (c.renderer) {
        c.renderer->setViewModels(nullptr, &dialog, &vm);
        c.renderer->setContext(&editorContext);
    }
}

void unbindEditor(game::Context& c) {
    if (c.renderer) {
        c.renderer->setContext(nullptr);
        c.renderer->setViewModels(nullptr, nullptr, nullptr);
    }
    if (c.editorRoot) {
        c.editorRoot->setRequestNativePauseHandler({});
    }
    c.editorRoot = nullptr;
    c.recordingDialog = nullptr;
    c.editorContext = nullptr;
    c.recorder = nullptr;
}
} // namespace playback::platform::windows::mc
