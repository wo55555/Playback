#include "playback/editor/graphics/SeekFreezeHooks.h"

#include "playback/core/replay/SeekFreezeController.h"
#include "playback/editor/input/EditorInput.h"
#include "playback/exporting/ExportActivity.h"
#include "playback/state/EditorContext.h"
#include "playback/utils/Log.h"

#include "ll/api/memory/Hook.h"

// Earlier SDK I18nObserver templates need this complete before MinecraftGame's headers.
#if __has_include("mc/platform/threading/Mutex.h")
#include "mc/platform/threading/Mutex.h"
#endif

#include "mc/client/game/IClientInstance.h"
#include "mc/client/game/MinecraftGame.h"
#include "mc/util/Timer.h"
#include "playback/platform/windows/mc/Context.h"

#include <atomic>
#include <chrono>

namespace playback::editor::graphics {

namespace {

core::replay::SeekFreezeController gController;
std::atomic_bool                   gInstalled{};

LL_TYPE_INSTANCE_HOOK(
    SeekFreezeUpdateGraphicsHook,
    ll::memory::HookPriority::Normal,
    MinecraftGame,
    &MinecraftGame::updateGraphics,
    void,
    Bedrock::NotNullNonOwnerPtr<IClientInstance> const& client,
    Timer const&                                        timer
) {
    auto& c = game::activeContext();
    auto const mode = platform::windows::mc::simulationMode();
    auto const* ctx = mode.joined && c.onOwner() ? c.editorContext : nullptr;
    bool const seeking = ctx && ctx->snapshot().seekPending;
    auto const session = game::client::sessionState(c);
    auto const step    = gController.evaluateGraphicsUpdate(
        core::replay::SeekFreezeInputs{
            .replayActive               = mode.isolated,
            .joinedReplayWorld          = mode.joined,
            .exportActive               = mode.exportTimeline || exporting::isExportActivityActive()
                                        || exporting::isOfflineRenderActivityActive(),
            .seekPending                = seeking,
            .dimensionTransitionPending = (mode.joined && mode.dimensionTransitionPending) || session.waitingForDimensionAck,
            .waitingForScreenClose      = session.screenOpen || session.loadingScreenVisible
                                        || (ctx && ctx->isWaitingForScreenClose()),
        },
        std::chrono::steady_clock::now()
    );

    if (step.beganFreeze) {
        // Without the editor the swap chain shows whatever bgfx presents, so the freeze is only held in the
        // viewport.
        playback::log::info(
            playback::game::activeContext(),
            "Seek freeze began (editorUi={})",
            input::isUiVisible()
        );
    }

    if (step.endedFreeze) {
        auto const& summary = *step.endedFreeze;
        if (summary.reason == core::replay::SeekFreezeEndReason::Timeout) {
            playback::log::warn(
                playback::game::activeContext(),
                "Seek freeze ended (reason=timeout, skippedFrames={}, durationMs={})",
                summary.skippedFrames,
                summary.durationMs
            );
        } else {
            playback::log::info(
                playback::game::activeContext(),
                "Seek freeze ended (reason={}, skippedFrames={}, durationMs={})",
                core::replay::seekFreezeEndReasonName(summary.reason),
                summary.skippedFrames,
                summary.durationMs
            );
        }
    }

    if (step.skipGraphicsUpdate) return;

    origin(client, timer);
    gController.noteGraphicsUpdatePresented();
}

} // namespace

bool hookSeekFreeze(bool enable) {
    if (enable) {
        if (!gInstalled) gInstalled = SeekFreezeUpdateGraphicsHook::hook() == 0;
        playback::log::info(playback::game::activeContext(), "Seek freeze hooks: updateGraphics={}", gInstalled.load());
        return gInstalled;
    }
    if (gInstalled && SeekFreezeUpdateGraphicsHook::unhook()) gInstalled = false;
    gController.reset();
    return !gInstalled;
}

bool isSeekFreezeHooked() noexcept { return gInstalled.load(std::memory_order_acquire); }

bool isSeekDisplayFrozen() noexcept { return gController.isDisplayFrozen(); }

} // namespace playback::editor::graphics
