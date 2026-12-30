#include "playback/core/ui/KeyInputRouter.h"
#include "playback/core/ui/PointerOwnership.h"
#include "playback/editor/input/MouseButtonRouter.h"

#include <array>
#include <cstddef>
#include <cstdint>

#include "testing/test_framework.h"

namespace playback::core::ui {
namespace {

TEST(InputRoutingTest, GameOwnedKeyReleaseRoutesToGameEvenAfterUiOpens) {
    KeyInputRouter     router;
    constexpr uint32_t kKeyW = 0x57u;
    KeyRouteContext    gameCtx{};
    gameCtx.uiVisible = false;

    KeyRouteOutcome const downOutcome = router.routeKey(kKeyW, true, 'w', gameCtx);
    EXPECT_TRUE(downOutcome.deliverToGame);
    EXPECT_FALSE(downOutcome.queuedForUi);
    EXPECT_TRUE(router.isPhysicalKeyDown(kKeyW));
    EXPECT_TRUE(router.hasGamePressedKey(kKeyW));
    EXPECT_EQ(router.queuedCount(), 0u);

    KeyRouteContext uiCtx{};
    uiCtx.uiVisible         = true;
    uiCtx.gameInputCaptured = false;

    KeyRouteOutcome const upOutcome = router.routeKey(kKeyW, false, 0u, uiCtx);
    EXPECT_TRUE(upOutcome.deliverToGame);
    EXPECT_FALSE(upOutcome.queuedForUi);
    EXPECT_FALSE(router.isPhysicalKeyDown(kKeyW));
    EXPECT_FALSE(router.hasGamePressedKey(kKeyW));
    EXPECT_EQ(router.queuedCount(), 0u);
}

TEST(InputRoutingTest, UiCaptureSuppressesGameOwnedRepeatsButPreservesRelease) {
    constexpr uint32_t kKeyW = 0x57u;
    for (bool forceUi : {false, true}) {
        KeyInputRouter  router;
        KeyRouteContext ctx{};
        ctx.gameInputCaptured = true;
        EXPECT_TRUE(router.routeKey(kKeyW, true, 'w', ctx).deliverToGame);
        EXPECT_TRUE(router.routeKey(kKeyW, true, 'w', ctx).deliverToGame);

        ctx.uiVisible          = true;
        ctx.forceUi            = forceUi;
        ctx.uiKeyboardCaptured = !forceUi;
        auto const repeat = router.routeKey(kKeyW, true, 'w', ctx);
        EXPECT_FALSE(repeat.deliverToGame);
        EXPECT_FALSE(repeat.queuedForUi);
        EXPECT_TRUE(router.hasGamePressedKey(kKeyW));

        auto const up = router.routeKey(kKeyW, false, 0u, ctx);
        EXPECT_TRUE(up.deliverToGame);
        EXPECT_FALSE(up.queuedForUi);
        EXPECT_FALSE(router.hasGamePressedKey(kKeyW));
        EXPECT_EQ(router.queuedCount(), 0u);
    }
}

TEST(InputRoutingTest, ForcedUiOverridesGameCaptureForNewKeyDown) {
    KeyInputRouter  router;
    KeyRouteContext ctx{};
    ctx.uiVisible            = true;
    ctx.forceUi              = true;
    ctx.gameInputCaptured    = true;
    ctx.allowPassthroughKeys = false;

    auto const down = router.routeKey('W', true, 'w', ctx);
    EXPECT_FALSE(down.deliverToGame);
    EXPECT_TRUE(down.queuedForUi);
    EXPECT_FALSE(router.hasGamePressedKey('W'));
    EXPECT_EQ(router.queuedCount(), 1u);
}

TEST(InputRoutingTest, UiOwnedKeyAndReleaseEditorKeysEmitSyntheticReleases) {
    KeyInputRouter     router;
    constexpr uint32_t kKeyA = 0x41u;
    KeyRouteContext    uiCtx{};
    uiCtx.uiVisible         = true;
    uiCtx.gameInputCaptured = false;

    KeyRouteOutcome const downOutcome = router.routeKey(kKeyA, true, 'a', uiCtx);
    EXPECT_FALSE(downOutcome.deliverToGame);
    EXPECT_TRUE(downOutcome.queuedForUi);
    EXPECT_EQ(router.queuedCount(), 1u);

    DrainedKeyFrame const frame = router.takeFrame([](uint32_t) { return true; });
    EXPECT_TRUE(frame.pendingReleases.empty());
    ASSERT_EQ(frame.events.size(), 1u);
    EXPECT_EQ(frame.events[0].keyCode, kKeyA);
    EXPECT_TRUE(frame.events[0].down);
    EXPECT_EQ(frame.events[0].unicodeChar, static_cast<uint32_t>('a'));
    EXPECT_TRUE(router.hasUiPressedKey(kKeyA));
    EXPECT_EQ(router.queuedCount(), 0u);

    router.releaseEditorKeys();
    EXPECT_FALSE(router.hasUiPressedKey(kKeyA));

    DrainedKeyFrame const nextFrame = router.takeFrame([](uint32_t) { return true; });
    EXPECT_TRUE(nextFrame.events.empty());
    ASSERT_EQ(nextFrame.pendingReleases.size(), 1u);
    EXPECT_EQ(nextFrame.pendingReleases[0], kKeyA);
}

TEST(InputRoutingTest, GameOwnedEscapeSuppressesRepeatAndReleasesToGameAfterUiOpens) {
    KeyInputRouter     router;
    constexpr uint32_t kKeyEscape = 0x1Bu;
    KeyRouteContext    ctx{.uiVisible = false};

    KeyRouteOutcome const press = router.routeKey(kKeyEscape, true, 0u, ctx);
    EXPECT_TRUE(press.deliverToGame);
    EXPECT_FALSE(press.queuedForUi);
    EXPECT_TRUE(router.hasGamePressedKey(kKeyEscape));

    ctx.uiVisible            = true;
    ctx.isEditorOwnedEscape  = true;
    ctx.editorConsumesEscape = true;
    KeyRouteOutcome const repeat = router.routeKey(kKeyEscape, true, 0u, ctx);
    EXPECT_FALSE(repeat.deliverToGame);
    EXPECT_FALSE(repeat.queuedForUi);
    EXPECT_TRUE(router.hasGamePressedKey(kKeyEscape));

    KeyRouteOutcome const release = router.routeKey(kKeyEscape, false, 0u, ctx);
    EXPECT_TRUE(release.deliverToGame);
    EXPECT_FALSE(release.queuedForUi);
    EXPECT_FALSE(router.hasGamePressedKey(kKeyEscape));
    EXPECT_EQ(router.queuedCount(), 0u);

    KeyRouteOutcome const freshPress = router.routeKey(kKeyEscape, true, 0u, ctx);
    EXPECT_FALSE(freshPress.deliverToGame);
    EXPECT_TRUE(freshPress.queuedForUi);
    EXPECT_EQ(router.queuedCount(), 1u);
}

TEST(InputRoutingTest, EditorOwnedEscapeRoutesToUiEvenWhenGameCaptured) {
    KeyInputRouter     router;
    constexpr uint32_t kKeyEscape = 0x1Bu;
    KeyRouteContext    ctx{};
    ctx.uiVisible            = true;
    ctx.gameInputCaptured    = true;
    ctx.isEditorOwnedEscape  = true;
    ctx.editorConsumesEscape = true;

    KeyRouteOutcome const downOutcome = router.routeKey(kKeyEscape, true, 0u, ctx);
    EXPECT_FALSE(downOutcome.deliverToGame);
    EXPECT_TRUE(downOutcome.queuedForUi);
    EXPECT_FALSE(router.hasGamePressedKey(kKeyEscape));
    EXPECT_EQ(router.queuedCount(), 1u);

    KeyRouteOutcome const upOutcome = router.routeKey(kKeyEscape, false, 0u, ctx);
    EXPECT_FALSE(upOutcome.deliverToGame);
    EXPECT_TRUE(upOutcome.queuedForUi);
    EXPECT_EQ(router.queuedCount(), 2u);

    DrainedKeyFrame const frame = router.takeFrame([](uint32_t) { return true; });
    ASSERT_EQ(frame.events.size(), 2u);
    EXPECT_EQ(frame.events[0].keyCode, kKeyEscape);
    EXPECT_TRUE(frame.events[0].down);
    EXPECT_EQ(frame.events[1].keyCode, kKeyEscape);
    EXPECT_FALSE(frame.events[1].down);
}

TEST(InputRoutingTest, EscapePriorityStackHandlesTextPopupExportNativeMenuAndTopLevel) {
    constexpr uint32_t kKeyEscape = 0x1Bu;
    constexpr uint32_t kKeyW      = 0x57u;

    // 1. Text capture consumes ESC even if blockNativePause is set.
    {
        KeyInputRouter  router;
        KeyRouteContext ctx{};
        ctx.uiVisible           = true;
        ctx.isEditorOwnedEscape = true;
        ctx.uiKeyboardCaptured  = true;
        ctx.blockNativePause    = true;
        auto const down         = router.routeKey(kKeyEscape, true, 0u, ctx);
        EXPECT_FALSE(down.deliverToGame);
        EXPECT_TRUE(down.queuedForUi);
        auto const up = router.routeKey(kKeyEscape, false, 0u, ctx);
        EXPECT_FALSE(up.deliverToGame);
        EXPECT_TRUE(up.queuedForUi);
    }

    // 2. Modal/popup closes on down; repeat after closing does not leak to game, up stays UI-owned.
    {
        KeyInputRouter  router;
        KeyRouteContext ctx{};
        ctx.uiVisible            = true;
        ctx.isEditorOwnedEscape  = true;
        ctx.editorConsumesEscape = true;
        auto const down          = router.routeKey(kKeyEscape, true, 0u, ctx);
        EXPECT_FALSE(down.deliverToGame);
        EXPECT_TRUE(down.queuedForUi);
        ctx.editorConsumesEscape = false;
        auto const repeat        = router.routeKey(kKeyEscape, true, 0u, ctx);
        EXPECT_FALSE(repeat.deliverToGame);
        EXPECT_FALSE(repeat.queuedForUi);
        auto const up = router.routeKey(kKeyEscape, false, 0u, ctx);
        EXPECT_FALSE(up.deliverToGame);
        EXPECT_TRUE(up.queuedForUi);
        EXPECT_FALSE(router.hasGamePressedKey(kKeyEscape));
    }

    // 3. Export blocks native pause menu by swallowing ESC.
    {
        KeyInputRouter  router;
        KeyRouteContext ctx{};
        ctx.uiVisible           = true;
        ctx.isEditorOwnedEscape = true;
        ctx.blockNativePause    = true;
        auto const down         = router.routeKey(kKeyEscape, true, 0u, ctx);
        EXPECT_FALSE(down.deliverToGame);
        EXPECT_FALSE(down.queuedForUi);
        auto const up = router.routeKey(kKeyEscape, false, 0u, ctx);
        EXPECT_FALSE(up.deliverToGame);
        EXPECT_FALSE(up.queuedForUi);
    }

    // 4. Native menu open passes ESC through to game to close it.
    {
        KeyInputRouter  router;
        KeyRouteContext ctx{};
        ctx.uiVisible           = false;
        ctx.isEditorOwnedEscape = true;
        ctx.nativeMenuOpen      = true;
        auto const down         = router.routeKey(kKeyEscape, true, 0u, ctx);
        EXPECT_TRUE(down.deliverToGame);
        EXPECT_FALSE(down.queuedForUi);
        EXPECT_TRUE(router.hasGamePressedKey(kKeyEscape));
        auto const up = router.routeKey(kKeyEscape, false, 0u, ctx);
        EXPECT_TRUE(up.deliverToGame);
        EXPECT_FALSE(up.queuedForUi);
        EXPECT_FALSE(router.hasGamePressedKey(kKeyEscape));
    }

    // 5. Clean top-level replay UI routes ESC/Back to UI for hold-to-exit / double-tap-back; nativeMenuOpen still
    // bypasses straight to game.
    {
        KeyInputRouter  router;
        KeyRouteContext uiCtx{.uiVisible = true};
        EXPECT_TRUE(router.routeKey(kKeyW, true, 'w', uiCtx).queuedForUi);
        auto const drained = router.takeFrame([](uint32_t) { return true; });
        EXPECT_EQ(drained.events.size(), 1u);
        EXPECT_TRUE(router.hasUiPressedKey(kKeyW));

        KeyRouteContext escCtx{.uiVisible = true, .isEditorOwnedEscape = true};
        auto const      down = router.routeKey(kKeyEscape, true, 0u, escCtx);
        EXPECT_FALSE(down.deliverToGame);
        EXPECT_TRUE(down.queuedForUi);
        EXPECT_TRUE(router.hasUiPressedKey(kKeyW));
        auto const up = router.routeKey(kKeyEscape, false, 0u, escCtx);
        EXPECT_FALSE(up.deliverToGame);
        EXPECT_TRUE(up.queuedForUi);

        KeyRouteContext nativeMenuCtx{.uiVisible = true, .isEditorOwnedEscape = true, .nativeMenuOpen = true};
        auto const      menuDown = router.routeKey(kKeyEscape, true, 0u, nativeMenuCtx);
        EXPECT_TRUE(menuDown.deliverToGame);
        EXPECT_FALSE(menuDown.queuedForUi);
        auto const menuUp = router.routeKey(kKeyEscape, false, 0u, nativeMenuCtx);
        EXPECT_TRUE(menuUp.deliverToGame);
        EXPECT_FALSE(menuUp.queuedForUi);
    }
}

TEST(InputRoutingTest, VisibleEditorCanPassMovementKeysThroughUntilModalOpens) {
    KeyInputRouter router;
    KeyRouteContext ctx{.uiVisible = true, .allowPassthroughKeys = true};
    for (uint32_t key : std::array<uint32_t, 6>{'W', 'A', 'S', 'D', ' ', 0x10u}) {
        auto const down = router.routeKey(key, true, 0u, ctx);
        EXPECT_TRUE(down.deliverToGame);
        EXPECT_FALSE(down.queuedForUi);
        ctx.allowPassthroughKeys = false;
        EXPECT_TRUE(router.routeKey(key, false, 0u, ctx).deliverToGame);
        auto const modalDown = router.routeKey(key, true, 0u, ctx);
        EXPECT_FALSE(modalDown.deliverToGame);
        EXPECT_TRUE(modalDown.queuedForUi);
        ctx.allowPassthroughKeys = true;
        EXPECT_TRUE(router.routeKey(key, false, 0u, ctx).queuedForUi);
    }
}

TEST(InputRoutingTest, PassthroughPreservesEscapeBackTextAndForcedUiOwnership) {
    KeyInputRouter router;
    KeyRouteContext ctx{.uiVisible = true, .allowPassthroughKeys = true};
    auto const checkUi = [&](uint32_t key) {
        auto const down = router.routeKey(key, true, 0u, ctx);
        EXPECT_FALSE(down.deliverToGame);
        EXPECT_TRUE(down.queuedForUi);
        EXPECT_TRUE(router.routeKey(key, false, 0u, ctx).queuedForUi);
    };
    ctx.isEditorOwnedEscape = true;
    ctx.editorConsumesEscape = true;
    checkUi(0x1Bu);
    checkUi(4u);
    ctx.isEditorOwnedEscape = false;
    ctx.editorConsumesEscape = false;
    ctx.uiKeyboardCaptured = true;
    checkUi('W');
    ctx.uiKeyboardCaptured = false;
    ctx.forceUi = true;
    checkUi('W');
}

TEST(InputRoutingTest, ChatOrCommandKeysPassThroughFromCleanTopLevelAndReleaseEditorKeys) {
    constexpr std::array<uint32_t, 2> kChatKeys = {'T', 0xBFu};
    for (uint32_t key : kChatKeys) {
        KeyInputRouter  router;
        KeyRouteContext uiCtx{.uiVisible = true};
        EXPECT_TRUE(router.routeKey('W', true, 'w', uiCtx).queuedForUi);
        DrainedKeyFrame const beforeChat = router.takeFrame([](uint32_t) { return true; });
        ASSERT_EQ(beforeChat.events.size(), 1u);
        EXPECT_TRUE(router.hasUiPressedKey('W'));

        KeyRouteContext chatCtx{.uiVisible = true, .isChatOrCommandKey = true};
        auto const      down = router.routeKey(key, true, 0u, chatCtx);
        EXPECT_TRUE(down.deliverToGame);
        EXPECT_FALSE(down.queuedForUi);
        EXPECT_TRUE(router.hasGamePressedKey(key));
        EXPECT_FALSE(router.hasUiPressedKey('W'));

        DrainedKeyFrame const afterChat = router.takeFrame([](uint32_t) { return true; });
        ASSERT_EQ(afterChat.pendingReleases.size(), 1u);
        EXPECT_EQ(afterChat.pendingReleases[0], static_cast<uint32_t>('W'));

        auto const up = router.routeKey(key, false, 0u, chatCtx);
        EXPECT_TRUE(up.deliverToGame);
        EXPECT_FALSE(up.queuedForUi);
        EXPECT_FALSE(router.hasGamePressedKey(key));
        EXPECT_FALSE(router.isPhysicalKeyDown(key));
        EXPECT_EQ(router.queuedCount(), 0u);
    }
}

TEST(InputRoutingTest, ChatOrCommandKeysRespectTextCaptureForceUiExportAndModal) {
    constexpr std::array<uint32_t, 2> kChatKeys = {'T', 0xBFu};
    for (uint32_t key : kChatKeys) {
        // Text input capture routes strictly to UI even when blockNativePause is set.
        {
            KeyInputRouter  router;
            KeyRouteContext ctx{
                .uiVisible          = true,
                .uiKeyboardCaptured = true,
                .blockNativePause   = true,
                .isChatOrCommandKey = true,
            };
            auto const down = router.routeKey(key, true, key == 'T' ? 't' : '/', ctx);
            EXPECT_FALSE(down.deliverToGame);
            EXPECT_TRUE(down.queuedForUi);
            EXPECT_FALSE(router.hasGamePressedKey(key));
            auto const up = router.routeKey(key, false, 0u, ctx);
            EXPECT_FALSE(up.deliverToGame);
            EXPECT_TRUE(up.queuedForUi);
        }

        // Forced UI routes strictly to UI.
        {
            KeyInputRouter  router;
            KeyRouteContext ctx{
                .uiVisible            = true,
                .forceUi              = true,
                .allowPassthroughKeys = true,
                .isChatOrCommandKey   = true,
            };
            auto const down = router.routeKey(key, true, 0u, ctx);
            EXPECT_FALSE(down.deliverToGame);
            EXPECT_TRUE(down.queuedForUi);
            auto const up = router.routeKey(key, false, 0u, ctx);
            EXPECT_FALSE(up.deliverToGame);
            EXPECT_TRUE(up.queuedForUi);
        }

        // Export active (blockNativePause) swallows chat keys even when passthrough or game capture is set.
        {
            KeyInputRouter  router;
            KeyRouteContext ctx{
                .uiVisible            = true,
                .gameInputCaptured    = true,
                .allowPassthroughKeys = true,
                .blockNativePause     = true,
                .isChatOrCommandKey   = true,
            };
            auto const down = router.routeKey(key, true, 0u, ctx);
            EXPECT_FALSE(down.deliverToGame);
            EXPECT_FALSE(down.queuedForUi);
            EXPECT_FALSE(router.hasGamePressedKey(key));
            auto const up = router.routeKey(key, false, 0u, ctx);
            EXPECT_FALSE(up.deliverToGame);
            EXPECT_FALSE(up.queuedForUi);
        }

        // Modal open (editorConsumesEscape) blocks chat keys from reaching the game.
        {
            KeyInputRouter  router;
            KeyRouteContext ctx{
                .uiVisible            = true,
                .allowPassthroughKeys = true,
                .editorConsumesEscape = true,
                .isChatOrCommandKey   = true,
            };
            auto const down = router.routeKey(key, true, 0u, ctx);
            EXPECT_FALSE(down.deliverToGame);
            EXPECT_TRUE(down.queuedForUi);
            EXPECT_FALSE(router.hasGamePressedKey(key));
            auto const up = router.routeKey(key, false, 0u, ctx);
            EXPECT_FALSE(up.deliverToGame);
            EXPECT_TRUE(up.queuedForUi);
        }

        // Native menu open does not trigger clean top-level editor-key release passthrough.
        {
            KeyInputRouter  router;
            KeyRouteContext ctx{
                .uiVisible          = true,
                .nativeMenuOpen     = true,
                .isChatOrCommandKey = true,
            };
            auto const down = router.routeKey(key, true, 0u, ctx);
            EXPECT_FALSE(down.deliverToGame);
            EXPECT_TRUE(down.queuedForUi);
            auto const up = router.routeKey(key, false, 0u, ctx);
            EXPECT_FALSE(up.deliverToGame);
            EXPECT_TRUE(up.queuedForUi);
        }
    }
}

TEST(InputRoutingTest, QueueOverflowAndFocusLossMaintainCleanState) {
    KeyInputRouter     router;
    constexpr uint32_t kActiveUiKey = 0x31u;
    constexpr uint32_t kOverflowKey = 0x32u;
    constexpr uint32_t kGameKey     = 0x57u;
    KeyRouteContext    uiCtx{};
    uiCtx.uiVisible         = true;
    uiCtx.gameInputCaptured = false;

    (void)router.routeKey(kActiveUiKey, true, '1', uiCtx);
    DrainedKeyFrame const initialFrame = router.takeFrame([](uint32_t) { return true; });
    ASSERT_EQ(initialFrame.events.size(), 1u);
    EXPECT_TRUE(router.hasUiPressedKey(kActiveUiKey));

    for (size_t i = 0; i < kMaxQueuedKeyEvents; ++i) {
        uint32_t const        code    = 0x100u + static_cast<uint32_t>(i);
        KeyRouteOutcome const outcome = router.routeKey(code, true, 0u, uiCtx);
        EXPECT_TRUE(outcome.queuedForUi);
    }
    EXPECT_EQ(router.queuedCount(), kMaxQueuedKeyEvents);

    KeyRouteOutcome const overflowOutcome = router.routeKey(kOverflowKey, true, '2', uiCtx);
    EXPECT_FALSE(overflowOutcome.deliverToGame);
    EXPECT_TRUE(overflowOutcome.queuedForUi);
    EXPECT_EQ(router.queuedCount(), 1u);
    EXPECT_FALSE(router.hasUiPressedKey(kActiveUiKey));

    DrainedKeyFrame const overflowFrame = router.takeFrame([](uint32_t) { return true; });
    ASSERT_EQ(overflowFrame.pendingReleases.size(), 1u);
    EXPECT_EQ(overflowFrame.pendingReleases[0], kActiveUiKey);
    ASSERT_EQ(overflowFrame.events.size(), 1u);
    EXPECT_EQ(overflowFrame.events[0].keyCode, kOverflowKey);
    EXPECT_TRUE(router.hasUiPressedKey(kOverflowKey));

    KeyRouteContext gameCtx{};
    gameCtx.uiVisible = false;
    (void)router.routeKey(kGameKey, true, 'w', gameCtx);
    EXPECT_TRUE(router.isPhysicalKeyDown(kGameKey));
    EXPECT_TRUE(router.hasGamePressedKey(kGameKey));

    router.onFocusLost();
    EXPECT_FALSE(router.isPhysicalKeyDown(kGameKey));
    EXPECT_FALSE(router.isPhysicalKeyDown(kOverflowKey));
    EXPECT_FALSE(router.hasGamePressedKey(kGameKey));
    EXPECT_FALSE(router.hasUiPressedKey(kOverflowKey));
    EXPECT_EQ(router.queuedCount(), 0u);

    DrainedKeyFrame const focusLostFrame = router.takeFrame([](uint32_t) { return true; });
    EXPECT_TRUE(focusLostFrame.events.empty());
    ASSERT_EQ(focusLostFrame.pendingReleases.size(), 1u);
    EXPECT_EQ(focusLostFrame.pendingReleases[0], kOverflowKey);
}

TEST(InputRoutingTest, ViewportRegionHonorsHalfOpenBoundsAndExclusion) {
    ViewportRegion region{};
    region.setViewport(10.0f, 20.0f, 110.0f, 120.0f);

    EXPECT_FALSE(region.viewport.empty());
    EXPECT_TRUE(region.contains(10.0f, 20.0f));
    EXPECT_TRUE(region.contains(109.5f, 119.5f));
    EXPECT_FALSE(region.contains(110.0f, 20.0f));
    EXPECT_FALSE(region.contains(10.0f, 120.0f));
    EXPECT_FALSE(region.contains(9.5f, 20.0f));
    EXPECT_FALSE(region.contains(10.0f, 19.5f));

    region.setExclusion(40.0f, 50.0f, 60.0f, 70.0f);
    EXPECT_FALSE(region.exclusion.empty());
    EXPECT_FALSE(region.contains(40.0f, 50.0f));
    EXPECT_FALSE(region.contains(50.0f, 60.0f));
    EXPECT_TRUE(region.contains(60.0f, 50.0f));
    EXPECT_TRUE(region.contains(40.0f, 70.0f));

    region.setExclusion(60.0f, 50.0f, 40.0f, 70.0f);
    EXPECT_TRUE(region.exclusion.empty());
    EXPECT_TRUE(region.contains(50.0f, 60.0f));

    region.setViewport(120.0f, 20.0f, 100.0f, 120.0f);
    EXPECT_TRUE(region.viewport.empty());
    EXPECT_FALSE(region.contains(110.0f, 60.0f));

    region.setViewport(10.0f, 50.0f, 110.0f, 50.0f);
    EXPECT_TRUE(region.viewport.empty());
}

TEST(InputRoutingTest, MouseReleasesFollowEachPressAcrossOverlayTransitions) {
    using Route = editor::input::MouseButtonRoute;
    editor::input::MouseButtonRouter<5> router;

    EXPECT_EQ(router.route(0, true, Route::Game), Route::Game);
    EXPECT_EQ(router.route(1, true, Route::Overlay), Route::Overlay);
    EXPECT_EQ(router.route(0, false, Route::Overlay), Route::Game);
    EXPECT_EQ(router.route(1, false, Route::Game), Route::Overlay);

    // Unmatched releases use the current route, including after focus loss.
    EXPECT_EQ(router.route(0, false, Route::Overlay), Route::Overlay);
    EXPECT_EQ(router.route(1, false, Route::Game), Route::Game);
    EXPECT_EQ(router.route(0, true, Route::Consume), Route::Consume);
    EXPECT_EQ(router.route(0, false, Route::Game), Route::Consume);
    EXPECT_EQ(router.route(4, true, Route::Overlay), Route::Overlay);
    router.reset();
    EXPECT_EQ(router.route(4, false, Route::Game), Route::Game);
}

TEST(InputRoutingTest, MouseOwnershipTransitionsAcrossCaptureReleaseExportAndTouch) {
    MouseOwnershipInputs activateIn{};
    activateIn.inputActive                        = true;
    activateIn.focused                            = true;
    activateIn.mouseGrabbed                       = true;
    MouseOwnershipDecision const activateDecision = evaluateMouseOwnership(MouseOwner::Inactive, activateIn);
    EXPECT_EQ(activateDecision.nextOwner, MouseOwner::UiReleased);
    EXPECT_TRUE(activateDecision.releaseMouse);
    EXPECT_TRUE(activateDecision.clearReleaseRequest);

    MouseOwnershipInputs captureIn{};
    captureIn.inputActive                        = true;
    captureIn.focused                            = true;
    captureIn.leftMouseDown                      = true;
    captureIn.captureRequested                   = true;
    captureIn.capturePointInViewport             = true;
    MouseOwnershipDecision const captureDecision = evaluateMouseOwnership(MouseOwner::UiReleased, captureIn);
    EXPECT_EQ(captureDecision.nextOwner, MouseOwner::GameCaptured);
    EXPECT_TRUE(captureDecision.grabMouse);
    EXPECT_TRUE(captureDecision.requestCaptureAttempt);
    EXPECT_TRUE(captureDecision.clearCaptureRequest);
    EXPECT_TRUE(captureDecision.clearReleaseRequest);

    MouseOwnershipInputs popupBlocked          = captureIn;
    popupBlocked.popupOpen                     = true;
    MouseOwnershipDecision const popupDecision = evaluateMouseOwnership(MouseOwner::UiReleased, popupBlocked);
    EXPECT_EQ(popupDecision.nextOwner, MouseOwner::UiReleased);
    EXPECT_FALSE(popupDecision.grabMouse);
    EXPECT_FALSE(popupDecision.requestCaptureAttempt);

    MouseOwnershipInputs orbitBlocked          = captureIn;
    orbitBlocked.thirdPersonOrbitMode          = true;
    MouseOwnershipDecision const orbitDecision = evaluateMouseOwnership(MouseOwner::UiReleased, orbitBlocked);
    EXPECT_EQ(orbitDecision.nextOwner, MouseOwner::UiReleased);
    EXPECT_FALSE(orbitDecision.grabMouse);
    EXPECT_FALSE(orbitDecision.requestCaptureAttempt);

    MouseOwnershipInputs touchBlocked          = captureIn;
    touchBlocked.touchMode                     = true;
    MouseOwnershipDecision const touchDecision = evaluateMouseOwnership(MouseOwner::UiReleased, touchBlocked);
    EXPECT_EQ(touchDecision.nextOwner, MouseOwner::UiReleased);
    EXPECT_FALSE(touchDecision.grabMouse);
    EXPECT_FALSE(touchDecision.requestCaptureAttempt);

    MouseOwnershipInputs capturedBase{};
    capturedBase.inputActive   = true;
    capturedBase.focused       = true;
    capturedBase.mouseGrabbed  = true;
    capturedBase.leftMouseDown = true;

    MouseOwnershipInputs releaseReqIn               = capturedBase;
    releaseReqIn.releaseRequested                   = true;
    MouseOwnershipDecision const releaseReqDecision = evaluateMouseOwnership(MouseOwner::GameCaptured, releaseReqIn);
    EXPECT_EQ(releaseReqDecision.nextOwner, MouseOwner::UiReleased);
    EXPECT_TRUE(releaseReqDecision.releaseMouse);
    EXPECT_TRUE(releaseReqDecision.requestReleaseTransition);
    EXPECT_TRUE(releaseReqDecision.clearReleaseRequest);

    MouseOwnershipInputs focusLossIn               = capturedBase;
    focusLossIn.focused                            = false;
    MouseOwnershipDecision const focusLossDecision = evaluateMouseOwnership(MouseOwner::GameCaptured, focusLossIn);
    EXPECT_EQ(focusLossDecision.nextOwner, MouseOwner::UiReleased);
    EXPECT_TRUE(focusLossDecision.releaseMouse);
    EXPECT_TRUE(focusLossDecision.requestReleaseTransition);
    EXPECT_TRUE(focusLossDecision.clearCaptureRequest);
    EXPECT_TRUE(focusLossDecision.clearLeftMouseDown);

    MouseOwnershipInputs exportIn               = capturedBase;
    exportIn.exportActive                       = true;
    MouseOwnershipDecision const exportDecision = evaluateMouseOwnership(MouseOwner::GameCaptured, exportIn);
    EXPECT_EQ(exportDecision.nextOwner, MouseOwner::UiReleased);
    EXPECT_TRUE(exportDecision.releaseMouse);
    EXPECT_TRUE(exportDecision.clearCaptureRequest);
    EXPECT_TRUE(exportDecision.clearReleaseRequest);
    EXPECT_TRUE(exportDecision.clearLeftMouseDown);

    MouseOwnershipInputs nativeMenuBlocked          = captureIn;
    nativeMenuBlocked.nativeMenuOpen                = true;
    MouseOwnershipDecision const nativeMenuBlockDec = evaluateMouseOwnership(MouseOwner::UiReleased, nativeMenuBlocked);
    EXPECT_EQ(nativeMenuBlockDec.nextOwner, MouseOwner::UiReleased);
    EXPECT_FALSE(nativeMenuBlockDec.grabMouse);
    EXPECT_FALSE(nativeMenuBlockDec.requestCaptureAttempt);
    EXPECT_TRUE(nativeMenuBlockDec.clearCaptureRequest);
    EXPECT_TRUE(nativeMenuBlockDec.clearLeftMouseDown);

    MouseOwnershipInputs nativeMenuCaptured       = capturedBase;
    nativeMenuCaptured.nativeMenuOpen             = true;
    MouseOwnershipDecision const nativeMenuRelDec = evaluateMouseOwnership(MouseOwner::GameCaptured, nativeMenuCaptured);
    EXPECT_EQ(nativeMenuRelDec.nextOwner, MouseOwner::UiReleased);
    EXPECT_TRUE(nativeMenuRelDec.releaseMouse);
    EXPECT_TRUE(nativeMenuRelDec.requestReleaseTransition);
    EXPECT_TRUE(nativeMenuRelDec.clearCaptureRequest);
    EXPECT_TRUE(nativeMenuRelDec.clearReleaseRequest);
    EXPECT_TRUE(nativeMenuRelDec.clearLeftMouseDown);
}

TEST(InputRoutingTest, TouchPointerTrackerTracksPerPointerCaptureAndCancel) {
    TouchPointerTracker        tracker;
    std::array<RectF, 1> const hitRects = {
        RectF{10.0f, 10.0f, 50.0f, 40.0f}
    };
    tracker.setOverlayHitRects(hitRects, false);

    EXPECT_FALSE(tracker.overlayConsumeAll());
    EXPECT_TRUE(tracker.routeTouch(TouchPointerAction::Down, 1, 20.0f, 20.0f));
    EXPECT_TRUE(tracker.isCaptured(1));
    EXPECT_EQ(tracker.capturedCount(), 1u);

    EXPECT_FALSE(tracker.routeTouch(TouchPointerAction::PointerDown, 2, 100.0f, 100.0f));
    EXPECT_FALSE(tracker.isCaptured(2));
    EXPECT_EQ(tracker.capturedCount(), 1u);

    EXPECT_TRUE(tracker.routeTouch(TouchPointerAction::Move, 1, 200.0f, 200.0f));
    EXPECT_FALSE(tracker.routeTouch(TouchPointerAction::Move, 2, 20.0f, 20.0f));

    EXPECT_TRUE(tracker.routeTouch(TouchPointerAction::Up, 1, 200.0f, 200.0f));
    EXPECT_FALSE(tracker.isCaptured(1));
    EXPECT_EQ(tracker.capturedCount(), 0u);
    EXPECT_FALSE(tracker.routeTouch(TouchPointerAction::PointerUp, 2, 100.0f, 100.0f));

    EXPECT_FALSE(tracker.routeTouch(TouchPointerAction::Cancel, 1, 0.0f, 0.0f));

    EXPECT_TRUE(tracker.routeTouch(TouchPointerAction::Down, 3, 15.0f, 15.0f));
    EXPECT_TRUE(tracker.routeTouch(TouchPointerAction::PointerDown, 4, 55.0f, 45.0f));
    EXPECT_EQ(tracker.capturedCount(), 2u);
    EXPECT_TRUE(tracker.routeTouch(TouchPointerAction::Cancel, 3, 0.0f, 0.0f));
    EXPECT_EQ(tracker.capturedCount(), 0u);
    EXPECT_FALSE(tracker.isCaptured(3));
    EXPECT_FALSE(tracker.isCaptured(4));

    tracker.setOverlayHitRects({}, true);
    EXPECT_TRUE(tracker.overlayConsumeAll());
    EXPECT_TRUE(tracker.routeTouch(TouchPointerAction::Down, 5, 500.0f, 500.0f));
    EXPECT_TRUE(tracker.isCaptured(5));
    EXPECT_FALSE(tracker.routeTouch(TouchPointerAction::Move, 6, 500.0f, 500.0f));
    EXPECT_TRUE(tracker.routeTouch(TouchPointerAction::Up, 5, 500.0f, 500.0f));
    EXPECT_EQ(tracker.capturedCount(), 0u);
    EXPECT_FALSE(tracker.routeTouch(TouchPointerAction::Cancel, 5, 0.0f, 0.0f));

    tracker.setOverlayHitRects({}, false);
    EXPECT_FALSE(tracker.routeTouch(TouchPointerAction::Down, 7, 500.0f, 500.0f));
    EXPECT_FALSE(tracker.isCaptured(7));
    tracker.setOverlayHitRects({}, true);
    EXPECT_FALSE(tracker.routeTouch(TouchPointerAction::Move, 7, 500.0f, 500.0f));
    EXPECT_FALSE(tracker.routeTouch(TouchPointerAction::Up, 7, 500.0f, 500.0f));
    EXPECT_TRUE(tracker.routeTouch(TouchPointerAction::Down, 8, 500.0f, 500.0f));
    EXPECT_TRUE(tracker.isCaptured(8));
}

TEST(InputRoutingTest, MovementSurvivesInspectorTapAndMultiTrackDragAcrossPanelBounds) {
    using Action = TouchPointerAction;
    TouchPointerTracker        tracker;
    std::array<RectF, 2> const panels = {
        RectF{800.0f, 0.0f,   200.0f,  400.0f},
        RectF{0.0f,   400.0f, 1000.0f, 100.0f}
    };
    tracker.setOverlayHitRects(panels, false);

    EXPECT_FALSE(tracker.routeTouch(Action::Down, 0, 80.0f, 320.0f));
    EXPECT_TRUE(tracker.routeTouch(Action::PointerDown, 1, 900.0f, 120.0f));
    EXPECT_FALSE(tracker.routeTouch(Action::Move, 0, 90.0f, 300.0f));
    EXPECT_TRUE(tracker.routeTouch(Action::PointerUp, 1, 900.0f, 120.0f));
    EXPECT_EQ(tracker.capturedCount(), 0u);

    EXPECT_TRUE(tracker.routeTouch(Action::PointerDown, 1, 500.0f, 450.0f));
    EXPECT_FALSE(tracker.routeTouch(Action::Move, 0, 100.0f, 450.0f));
    EXPECT_TRUE(tracker.routeTouch(Action::Move, 1, 500.0f, 200.0f));
    EXPECT_FALSE(tracker.routeTouch(Action::PointerUp, 0, 900.0f, 120.0f));
    EXPECT_TRUE(tracker.isCaptured(1));
    EXPECT_TRUE(tracker.routeTouch(Action::Up, 1, 500.0f, 200.0f));
    EXPECT_EQ(tracker.capturedCount(), 0u);
}

TEST(InputRoutingTest, MovingInspectorMidDragOnlyChangesOwnershipForNewDowns) {
    using Action = TouchPointerAction;
    TouchPointerTracker  tracker;
    std::array<RectF, 1> panel{
        RectF{800.0f, 0.0f, 200.0f, 500.0f}
    };
    tracker.setOverlayHitRects(panel, false);
    EXPECT_FALSE(tracker.routeTouch(Action::Down, 0, 100.0f, 300.0f));
    EXPECT_TRUE(tracker.routeTouch(Action::PointerDown, 1, 900.0f, 200.0f));

    panel[0].x = 0.0f;
    tracker.setOverlayHitRects(panel, false);
    EXPECT_FALSE(tracker.routeTouch(Action::Move, 0, 100.0f, 300.0f));
    EXPECT_TRUE(tracker.routeTouch(Action::Move, 1, 900.0f, 200.0f));
    EXPECT_TRUE(tracker.routeTouch(Action::PointerDown, 2, 100.0f, 300.0f));
    EXPECT_EQ(tracker.capturedCount(), 2u);

    // Android CANCEL terminates the entire stream, even when reported on a game pointer.
    EXPECT_TRUE(tracker.routeTouch(Action::Cancel, 0, 100.0f, 300.0f));
    EXPECT_EQ(tracker.capturedCount(), 0u);
    EXPECT_FALSE(tracker.routeTouch(Action::Move, 1, 100.0f, 300.0f));
    EXPECT_FALSE(tracker.routeTouch(Action::Move, 2, 100.0f, 300.0f));
    EXPECT_FALSE(tracker.routeTouch(Action::Down, 1, 900.0f, 200.0f));
    EXPECT_TRUE(tracker.routeTouch(Action::PointerDown, 0, 100.0f, 300.0f));
    EXPECT_TRUE(tracker.routeTouch(Action::PointerUp, 0, 100.0f, 300.0f));
    EXPECT_FALSE(tracker.routeTouch(Action::Up, 1, 900.0f, 200.0f));
}

} // namespace
} // namespace playback::core::ui
