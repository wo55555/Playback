#include "SeekFreezeHooks.h"

#include "playback/core/replay/SeekFreezeController.h"
#include "playback/editor/input/EditorInput.h"
#include "playback/exporting/ExportActivity.h"
#include "playback/ports/PlatformHost.h"
#include "playback/replay/ReplaySession.h"

#include "ll/api/memory/Hook.h"

// Earlier SDK I18nObserver templates need this complete before MinecraftGame's headers.
#if __has_include("mc/platform/threading/Mutex.h")
#include "mc/platform/threading/Mutex.h"
#endif

#include "mc/client/game/IClientInstance.h"
#include "mc/client/game/MinecraftGame.h"
#include "mc/util/Timer.h"

#include <chrono>

namespace playback::editor::graphics {

namespace {

core::replay::SeekFreezeController gController;

LL_TYPE_INSTANCE_HOOK(
    SeekFreezeUpdateGraphicsHook,
    ll::memory::HookPriority::Normal,
    MinecraftGame,
    &MinecraftGame::updateGraphics,
    void,
    Bedrock::NotNullNonOwnerPtr<IClientInstance> const& client,
    Timer const&                                        timer
) {
    auto&      replay = replay::ReplaySession::getInstance();
    auto const step   = gController.evaluateGraphicsUpdate(
        core::replay::SeekFreezeInputs{
              .replayActive      = replay.isActive(),
              .joinedReplayWorld = replay.hasJoinedReplayWorld(),
              .exportActive      = exporting::isExportActivityActive() || exporting::isOfflineRenderActivityActive(),
              .seekPending       = replay.isSeekPending(),
              .dimensionTransitionPending = replay.isDimensionTransitionPending(),
              .waitingForScreenClose      = replay.isWaitingForScreenClose(),
        },
        std::chrono::steady_clock::now()
    );

    if (step.beganFreeze) {
        // Without the editor the swap chain shows whatever bgfx presents, so the freeze is only held in the
        // viewport.
        ports::logInfo(
            "Seek freeze began (replayTick={}, target={}, editorUi={})",
            replay.getAppliedReplayTick(),
            replay.getCurrentTick(),
            input::isUiVisible()
        );
    }

    if (step.endedFreeze) {
        auto const& summary = *step.endedFreeze;
        if (summary.reason == core::replay::SeekFreezeEndReason::Timeout) {
            ports::logWarn(
                "Seek freeze ended (reason=timeout, skippedFrames={}, durationMs={}, replayTick={}, target={})",
                summary.skippedFrames,
                summary.durationMs,
                replay.getAppliedReplayTick(),
                replay.getCurrentTick()
            );
        } else {
            ports::logInfo(
                "Seek freeze ended (reason={}, skippedFrames={}, durationMs={}, replayTick={})",
                core::replay::seekFreezeEndReasonName(summary.reason),
                summary.skippedFrames,
                summary.durationMs,
                replay.getAppliedReplayTick()
            );
        }
    }

    if (step.skipGraphicsUpdate) return;

    origin(client, timer);
    gController.noteGraphicsUpdatePresented();
}

} // namespace

bool hookSeekFreeze(bool enable) {
    static bool installed{};
    if (enable) {
        if (!installed) installed = SeekFreezeUpdateGraphicsHook::hook() == 0;
        ports::logInfo("Seek freeze hooks: updateGraphics={}", installed);
        return installed;
    }
    if (installed && SeekFreezeUpdateGraphicsHook::unhook()) installed = false;
    gController.reset();
    return !installed;
}

bool isSeekDisplayFrozen() noexcept { return gController.isDisplayFrozen(); }

} // namespace playback::editor::graphics
