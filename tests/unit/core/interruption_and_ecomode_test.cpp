#include "playback/core/ui/InterruptionPolicy.h"
#include "playback/exporting/ExportEcoModeController.h"

#include <filesystem>
#include <string>
#include <vector>

#include "testing/test_framework.h"

namespace playback {
namespace {

class FakeEcoModePort final : public exporting::IEcoModeOptionPort {
public:
    bool                     available{true};
    bool                     enabled{true};
    bool                     setDisableResult{true};
    bool                     setEnableResult{true};
    int                      queryCalls{};
    std::vector<bool>        setCalls{};
    std::vector<std::string>* events{nullptr};

    [[nodiscard]] exporting::EcoModeOptionState query() noexcept override {
        ++queryCalls;
        return {available, enabled};
    }

    [[nodiscard]] bool set(bool targetEnabled) noexcept override {
        setCalls.push_back(targetEnabled);
        if (events) events->push_back(targetEnabled ? "set:true" : "set:false");
        bool const ok = targetEnabled ? setEnableResult : setDisableResult;
        if (ok) enabled = targetEnabled;
        return ok;
    }
};

struct FakeEcoModeJournal {
    bool                               writeResult{true};
    int                                writeCalls{};
    int                                clearCalls{};
    int                                findCalls{};
    int                                discardCalls{};
    std::vector<std::filesystem::path> interrupted{};
    std::vector<std::filesystem::path> discarded{};
    std::vector<std::string>*          events{nullptr};

    [[nodiscard]] exporting::EcoModeJournalCallbacks callbacks() {
        return {
            .write = [this]() {
                ++writeCalls;
                if (events) events->push_back("write");
                return writeResult;
            },
            .clear = [this]() {
                ++clearCalls;
                if (events) events->push_back("clear");
            },
            .findInterrupted = [this]() {
                ++findCalls;
                return interrupted;
            },
            .discard = [this](std::vector<std::filesystem::path> const& paths) {
                ++discardCalls;
                discarded = paths;
                if (events) events->push_back("discard");
            },
        };
    }
};

struct LogEntry {
    exporting::EcoModeLogLevel level{};
    std::string                message;
};

TEST(InterruptionPolicyTest, ShouldSuppressIdleRouteTruthTable) {
    core::ui::InterruptionPolicy const policy;
    for (bool const exportActive : {false, true}) {
        for (bool const uiVisible : {false, true}) {
            for (bool const gameInputCaptured : {false, true}) {
                bool const expected = exportActive || (uiVisible && !gameInputCaptured);
                EXPECT_EQ(policy.shouldSuppressIdleRoute({exportActive, uiVisible, gameInputCaptured}), expected);
            }
        }
    }
}

TEST(InterruptionPolicyTest, ShouldSuppressPauseMenuHandlesExportOneShotAndUiCapture) {
    core::ui::InterruptionPolicy policy;

    EXPECT_FALSE(policy.shouldSuppressPauseMenu({false, false, false}));
    EXPECT_FALSE(policy.shouldSuppressPauseMenu({false, false, true}));
    EXPECT_TRUE(policy.shouldSuppressPauseMenu({false, true, false}));
    EXPECT_FALSE(policy.shouldSuppressPauseMenu({false, true, true}));

    // One-shot allow permits exactly one pause menu check, then resumes suppressing.
    policy.allowNextPauseMenu(false);
    EXPECT_FALSE(policy.shouldSuppressPauseMenu({false, true, false}));
    EXPECT_TRUE(policy.shouldSuppressPauseMenu({false, true, false}));

    // Exporting forces suppression and clears both one-shot flags.
    policy.allowNextPauseMenu(false);
    policy.requestNativePauseMenuOpen(false);
    EXPECT_TRUE(policy.shouldSuppressPauseMenu({true, false, true}));
    EXPECT_TRUE(policy.shouldSuppressPauseMenu({false, true, false}));
    EXPECT_FALSE(policy.takePendingNativePauseMenu(false));

    // allowNextPauseMenu(true) is ignored and clears pending requests.
    policy.requestNativePauseMenuOpen(false);
    policy.allowNextPauseMenu(true);
    EXPECT_TRUE(policy.shouldSuppressPauseMenu({false, true, false}));
    EXPECT_FALSE(policy.takePendingNativePauseMenu(false));
}

TEST(InterruptionPolicyTest, ShouldForceFocusedMatchesExportActive) {
    EXPECT_FALSE(core::ui::InterruptionPolicy::shouldForceFocused(false));
    EXPECT_TRUE(core::ui::InterruptionPolicy::shouldForceFocused(true));
}

TEST(InterruptionPolicyTest, PendingNativePauseMenuIsOneShotAndClearedOnExport) {
    core::ui::InterruptionPolicy policy;
    EXPECT_FALSE(policy.takePendingNativePauseMenu(false));

    policy.requestNativePauseMenuOpen(false);
    EXPECT_TRUE(policy.takePendingNativePauseMenu(false));
    EXPECT_FALSE(policy.takePendingNativePauseMenu(false));

    policy.requestNativePauseMenuOpen(false);
    EXPECT_FALSE(policy.takePendingNativePauseMenu(true));
    EXPECT_FALSE(policy.takePendingNativePauseMenu(false));

    policy.requestNativePauseMenuOpen(true);
    EXPECT_FALSE(policy.takePendingNativePauseMenu(false));
}

TEST(InterruptionPolicyTest, ShouldOpenPendingPauseTruthTable) {
    for (bool const exportActive : {false, true}) {
        for (bool const loadingScreen : {false, true}) {
            for (bool const hasLevel : {false, true}) {
                for (bool const worldActive : {false, true}) {
                    for (std::string_view const screen : {"", "hud_screen", "pause_screen"}) {
                        bool const expected = !exportActive && !loadingScreen && hasLevel && worldActive
                                           && screen != "pause_screen";
                        EXPECT_EQ(
                            core::ui::InterruptionPolicy::shouldOpenPendingPause(
                                exportActive, loadingScreen, hasLevel, worldActive, screen
                            ),
                            expected
                        );
                    }
                }
            }
        }
    }
}

TEST(ExportEcoModeControllerTest, NormalCycleWritesJournalBeforeDisablingAndClearsAfterRestore) {
    std::vector<std::string>           events;
    FakeEcoModeJournal                 journal{.events = &events};
    FakeEcoModePort                    port;
    port.events = &events;
    exporting::ExportEcoModeController controller{journal.callbacks()};

    controller.apply(true, port, true);
    EXPECT_TRUE(controller.isSuspended());
    EXPECT_FALSE(port.enabled);
    EXPECT_EQ(journal.writeCalls, 1);
    EXPECT_EQ(journal.clearCalls, 0);
    ASSERT_EQ(events.size(), 2u);
    EXPECT_EQ(events[0], "write");
    EXPECT_EQ(events[1], "set:false");

    controller.apply(false, port, true);
    EXPECT_FALSE(controller.isSuspended());
    EXPECT_TRUE(port.enabled);
    EXPECT_EQ(journal.clearCalls, 1);
    ASSERT_EQ(events.size(), 4u);
    EXPECT_EQ(events[2], "set:true");
    EXPECT_EQ(events[3], "clear");
}

TEST(ExportEcoModeControllerTest, DisabledOrUnavailableEcoModeSkipsJournalAndSet) {
    {
        FakeEcoModeJournal                 journal;
        FakeEcoModePort                    port;
        port.available = false;
        std::vector<LogEntry>              logs;
        exporting::ExportEcoModeController controller{
            journal.callbacks(),
            [&logs](exporting::EcoModeLogLevel level, std::string_view msg) { logs.push_back({level, std::string(msg)}); },
        };

        controller.apply(true, port, true);
        EXPECT_FALSE(controller.isSuspended());
        EXPECT_EQ(journal.writeCalls, 0);
        EXPECT_TRUE(port.setCalls.empty());
        ASSERT_EQ(logs.size(), 1u);
        EXPECT_EQ(logs[0].level, exporting::EcoModeLogLevel::Warn);
    }
    {
        FakeEcoModeJournal                 journal;
        FakeEcoModePort                    port;
        port.enabled = false;
        exporting::ExportEcoModeController controller{journal.callbacks()};

        controller.apply(true, port, true);
        EXPECT_FALSE(controller.isSuspended());
        EXPECT_EQ(journal.writeCalls, 0);
        EXPECT_TRUE(port.setCalls.empty());
    }
    {
        FakeEcoModeJournal                 journal;
        FakeEcoModePort                    port;
        exporting::ExportEcoModeController controller{journal.callbacks()};

        controller.apply(true, port, false);
        EXPECT_FALSE(controller.isSuspended());
        EXPECT_EQ(port.queryCalls, 0);
        EXPECT_EQ(journal.writeCalls, 0);
        EXPECT_TRUE(port.setCalls.empty());
    }
}

TEST(ExportEcoModeControllerTest, SetDisableFailureRollsBackJournalAndStaysUnsuspended) {
    {
        FakeEcoModeJournal                 journal;
        FakeEcoModePort                    port;
        port.setDisableResult = false;
        exporting::ExportEcoModeController controller{journal.callbacks()};

        controller.apply(true, port, true);
        EXPECT_FALSE(controller.isSuspended());
        EXPECT_TRUE(port.enabled);
        EXPECT_EQ(journal.writeCalls, 1);
        EXPECT_EQ(journal.clearCalls, 1);
        ASSERT_EQ(port.setCalls.size(), 1u);
        EXPECT_FALSE(port.setCalls[0]);
    }
    {
        FakeEcoModeJournal                 journal;
        journal.writeResult = false;
        FakeEcoModePort                    port;
        exporting::ExportEcoModeController controller{journal.callbacks()};

        controller.apply(true, port, true);
        EXPECT_FALSE(controller.isSuspended());
        EXPECT_EQ(journal.writeCalls, 1);
        EXPECT_EQ(journal.clearCalls, 0);
        EXPECT_TRUE(port.setCalls.empty());
    }
}

TEST(ExportEcoModeControllerTest, SetRestoreFailureOnExitRetainsJournalForNextLaunchRetry) {
    FakeEcoModeJournal                 journal;
    FakeEcoModePort                    port;
    port.setEnableResult = false;
    std::vector<LogEntry>              logs;
    exporting::ExportEcoModeController controller{
        journal.callbacks(),
        [&logs](exporting::EcoModeLogLevel level, std::string_view msg) { logs.push_back({level, std::string(msg)}); },
    };

    controller.apply(true, port, true);
    ASSERT_TRUE(controller.isSuspended());

    controller.apply(false, port, true);
    EXPECT_FALSE(controller.isSuspended());
    EXPECT_FALSE(port.enabled);
    // Matches ExportEcoModeController.h and Windows ExportEcoMode.cpp: keep journal so next launch retries restore.
    EXPECT_EQ(journal.clearCalls, 0);
    ASSERT_FALSE(logs.empty());
    EXPECT_EQ(logs.back().level, exporting::EcoModeLogLevel::Warn);
}

TEST(ExportEcoModeControllerTest, RecoverInterruptedWaitsForClientReadyThenRestoresAndLatches) {
    FakeEcoModeJournal journal;
    journal.interrupted = {std::filesystem::path("eco-1.marker")};
    FakeEcoModePort port;
    port.enabled = false;
    exporting::ExportEcoModeController controller{journal.callbacks()};

    controller.recoverInterrupted(port, false);
    EXPECT_FALSE(controller.isRecoveryChecked());
    EXPECT_EQ(port.queryCalls, 0);
    EXPECT_EQ(journal.findCalls, 0);
    EXPECT_TRUE(port.setCalls.empty());

    controller.recoverInterrupted(port, true);
    EXPECT_TRUE(controller.isRecoveryChecked());
    EXPECT_TRUE(port.enabled);
    EXPECT_EQ(journal.findCalls, 1);
    EXPECT_EQ(journal.discardCalls, 1);
    EXPECT_EQ(journal.discarded.size(), 1u);
    ASSERT_EQ(port.setCalls.size(), 1u);
    EXPECT_TRUE(port.setCalls[0]);

    // Latched: subsequent recovery checks are no-ops.
    controller.recoverInterrupted(port, true);
    EXPECT_EQ(port.queryCalls, 1);
    EXPECT_EQ(journal.findCalls, 1);
    EXPECT_EQ(port.setCalls.size(), 1u);

    // Recovery failure leaves interrupted journals intact.
    {
        FakeEcoModeJournal failJournal;
        failJournal.interrupted = {std::filesystem::path("eco-2.marker")};
        FakeEcoModePort failPort;
        failPort.enabled         = false;
        failPort.setEnableResult = false;
        exporting::ExportEcoModeController failController{failJournal.callbacks()};

        failController.recoverInterrupted(failPort, true);
        EXPECT_TRUE(failController.isRecoveryChecked());
        EXPECT_EQ(failJournal.discardCalls, 0);
    }
    // Unavailable Eco Mode leaves interrupted journals intact.
    {
        FakeEcoModeJournal unavailJournal;
        unavailJournal.interrupted = {std::filesystem::path("eco-3.marker")};
        FakeEcoModePort unavailPort;
        unavailPort.available = false;
        exporting::ExportEcoModeController unavailController{unavailJournal.callbacks()};

        unavailController.recoverInterrupted(unavailPort, true);
        EXPECT_TRUE(unavailController.isRecoveryChecked());
        EXPECT_EQ(unavailJournal.discardCalls, 0);
    }
}

TEST(ExportEcoModeControllerTest, ApplyFalseWhenNotSuspendedIsNoOp) {
    FakeEcoModeJournal                 journal;
    FakeEcoModePort                    port;
    exporting::ExportEcoModeController controller{journal.callbacks()};

    controller.apply(false, port, true);
    EXPECT_FALSE(controller.isSuspended());
    EXPECT_EQ(port.queryCalls, 0);
    EXPECT_TRUE(port.setCalls.empty());
    EXPECT_EQ(journal.writeCalls, 0);
    EXPECT_EQ(journal.clearCalls, 0);
}

} // namespace
} // namespace playback
