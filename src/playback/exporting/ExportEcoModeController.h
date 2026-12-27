#pragma once

#include <atomic>
#include <filesystem>
#include <functional>
#include <string_view>
#include <utility>
#include <vector>

namespace playback::exporting {

struct EcoModeOptionState {
    bool available{};
    bool enabled{};
};

struct IEcoModeOptionPort {
    virtual ~IEcoModeOptionPort() = default;

    [[nodiscard]] virtual EcoModeOptionState query() noexcept             = 0;
    [[nodiscard]] virtual bool               set(bool enabled) noexcept   = 0;
};

enum class EcoModeLogLevel {
    Debug,
    Info,
    Warn,
};

using EcoModeLogFn = std::function<void(EcoModeLogLevel level, std::string_view message)>;

struct EcoModeJournalCallbacks {
    std::function<bool()>                                          write{};
    std::function<void()>                                          clear{};
    std::function<std::vector<std::filesystem::path>()>            findInterrupted{};
    std::function<void(std::vector<std::filesystem::path> const&)> discard{};
};

// After 15 minutes without input, Eco Mode drops the main loop to ~10 FPS and starves the export's GPU work.
class ExportEcoModeController {
public:
    explicit ExportEcoModeController(EcoModeJournalCallbacks journal = {}, EcoModeLogFn log = {}) noexcept
    : mJournal(std::move(journal)),
      mLog(std::move(log)) {}

    void apply(bool active, IEcoModeOptionPort& port, bool clientReady) noexcept {
        if (!active && !mSuspended.load(std::memory_order_acquire)) return;
        if (!clientReady) return;

        auto const state = port.query();
        if (!state.available) {
            if (active) {
                emitLog(
                    EcoModeLogLevel::Warn,
                    "Eco Mode is not available; a long export may slow down after 15 minutes idle"
                );
            }
            return;
        }

        if (active) {
            if (!state.enabled) return;
            if (!writeJournal()) {
                emitLog(
                    EcoModeLogLevel::Warn,
                    "Eco Mode was left on because its restore marker could not be written"
                );
                return;
            }
            if (!port.set(false)) {
                clearJournal();
                emitLog(EcoModeLogLevel::Warn, "Eco Mode could not be switched off for the export");
                return;
            }
            mSuspended.store(true, std::memory_order_release);
            emitLog(EcoModeLogLevel::Debug, "Eco Mode suspended for the export");
            return;
        }

        if (!mSuspended.exchange(false, std::memory_order_acq_rel)) return;
        if (!port.set(true)) {
            emitLog(
                EcoModeLogLevel::Warn,
                "Eco Mode could not be restored after the export; it will be retried on the next launch"
            );
            return;
        }
        clearJournal();
        emitLog(EcoModeLogLevel::Debug, "Eco Mode restored after the export");
    }

    void recoverInterrupted(IEcoModeOptionPort& port, bool clientReady) noexcept {
        if (mRecoveryChecked.load(std::memory_order_acquire)) return;
        if (!clientReady) return;
        mRecoveryChecked.store(true, std::memory_order_release);

        auto const interrupted = findInterruptedJournals();
        if (interrupted.empty()) return;

        auto const state = port.query();
        if (!state.available) {
            emitLog(
                EcoModeLogLevel::Warn,
                "An interrupted export may have left Eco Mode off, and it cannot be restored on this version"
            );
            return;
        }

        bool const wasOff = !state.enabled;
        if (wasOff && !port.set(true)) {
            emitLog(
                EcoModeLogLevel::Warn,
                "Eco Mode could not be restored after an interrupted export; retrying on the next launch"
            );
            return;
        }
        discardJournals(interrupted);
        if (wasOff) emitLog(EcoModeLogLevel::Info, "Eco Mode restored after an interrupted export");
    }

    [[nodiscard]] bool isSuspended() const noexcept { return mSuspended.load(std::memory_order_acquire); }
    [[nodiscard]] bool isRecoveryChecked() const noexcept { return mRecoveryChecked.load(std::memory_order_acquire); }

private:
    [[nodiscard]] bool writeJournal() const noexcept {
        if (!mJournal.write) return false;
        try {
            return mJournal.write();
        } catch (...) {
            return false;
        }
    }

    void clearJournal() const noexcept {
        if (!mJournal.clear) return;
        try {
            mJournal.clear();
        } catch (...) {}
    }

    [[nodiscard]] std::vector<std::filesystem::path> findInterruptedJournals() const noexcept {
        if (!mJournal.findInterrupted) return {};
        try {
            return mJournal.findInterrupted();
        } catch (...) {
            return {};
        }
    }

    void discardJournals(std::vector<std::filesystem::path> const& journals) const noexcept {
        if (!mJournal.discard) return;
        try {
            mJournal.discard(journals);
        } catch (...) {}
    }

    void emitLog(EcoModeLogLevel level, std::string_view message) const noexcept {
        if (!mLog) return;
        try {
            mLog(level, message);
        } catch (...) {}
    }

    EcoModeJournalCallbacks mJournal{};
    EcoModeLogFn            mLog{};
    std::atomic_bool        mSuspended{false};
    std::atomic_bool        mRecoveryChecked{false};
};

} // namespace playback::exporting
