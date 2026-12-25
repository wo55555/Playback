#pragma once

#include "playback/editor/graphics/OverlayRenderer.h"
#include "playback/game/caps/RenderAudioCap.h"
#include "playback/visuals/ExportFrameCapture.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string_view>

struct IDXGISwapChain;
struct ID3D12Device;
struct ID3D12CommandQueue;
struct ID3D12Resource;

namespace playback::state {
class EditorContext;
namespace browser {
class ReplayBrowserViewModel;
} // namespace browser
namespace editor {
class EditorViewModel;
} // namespace editor
namespace recording {
class RecordingViewModel;
} // namespace recording
} // namespace playback::state

namespace playback::editor::graphics {

class ImGuiRenderer final : public IOverlayRenderer, public visuals::IExportFrameCapture {
public:
    ImGuiRenderer();
    ~ImGuiRenderer() override;

    void setContext(state::EditorContext* context) override;
    void setViewModels(
        state::browser::ReplayBrowserViewModel* browserVm,
        state::recording::RecordingViewModel*   recordingVm,
        state::editor::EditorViewModel*         editorVm = nullptr
    ) override;
    void requestReplayThumbnailCapture() override;
    void requestReplayThumbnailCapture(uint64_t sessionId) override;
    [[nodiscard]] bool
         requestThumbnailReceipt(uint64_t sessionId, std::function<void(game::FrameCaptureReceipt)> completion);
    void cancelReplayThumbnailCapture(uint64_t sessionId) override;
    [[nodiscard]] bool saveReplayThumbnail(std::filesystem::path const& output) override;
    [[nodiscard]] bool saveReplayThumbnail(uint64_t sessionId, std::filesystem::path const& output) override;

    // Export capture of the back buffer, which holds the overlay-free world, so no MSAA or resize is needed.
    [[nodiscard]] bool
    openExportCapture(uint32_t capacity, uint32_t downsample, std::optional<uint32_t> alphaKey = std::nullopt) override;
    void               closeExportCapture() override;
    [[nodiscard]] bool armExportCapture(visuals::FrameTicket const& ticket) override;
    // Blocks for up to `wait` when no frame is ready yet.
    [[nodiscard]] std::optional<visuals::CapturedFrame>
                                          collectExportFrame(std::chrono::milliseconds wait = {}) override;
    [[nodiscard]] visuals::FrameTapStatus exportCaptureStatus() const override;
    [[nodiscard]] void*                   acquireReplayThumbnailTexture(std::filesystem::path const& path) override;

    bool render(IDXGISwapChain* swapChain, bool allowFrameCapture = true);
    bool renderExportOverlay(IDXGISwapChain* swapChain);
    // Render thread, once the renderer has submitted a scene: takes an armed export capture from the back buffer
    // without waiting for the Present that follows. False leaves the capture to that Present.
    bool captureSubmittedScene();
    // True while captureSubmittedScene has a backend to capture with.
    [[nodiscard]] bool canCaptureSubmittedScene() const override;
    void               pollFrameCapture() override;
    [[nodiscard]] bool isD3D12RendererActive() const;
    [[nodiscard]] bool beforeRendererReset(bool shuttingDown = false);
    void               afterRendererReset();
    void               onDeviceLost(IDXGISwapChain* swapChain, long result);
    bool               shutdown();

private:
    bool renderInternal(IDXGISwapChain* swapChain, bool allowUi, bool allowFrameCapture, bool forceExportOverlay);

    struct Impl;
    std::unique_ptr<Impl> mImpl;
    std::atomic_bool      mShutdownComplete{};
};

extern ImGuiRenderer gImGuiRenderer;

} // namespace playback::editor::graphics
