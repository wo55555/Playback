#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace playback::game {
struct SessionState;
}

namespace playback::core::replay {

[[nodiscard]] bool        isConfirmedIdleHud(game::SessionState const& top) noexcept;
[[nodiscard]] bool        isReplayPoppableScreen(std::string_view name) noexcept;
[[nodiscard]] bool        isContainerScreenOpener(uint16_t packetId) noexcept;
[[nodiscard]] bool        isScreenPreviewOpener(uint16_t packetId) noexcept;
[[nodiscard]] bool        isScreenPreviewCloser(uint16_t packetId) noexcept;
[[nodiscard]] bool        isScreenPreviewPacket(uint16_t packetId) noexcept;
[[nodiscard]] char const* screenPreviewKindName(uint16_t packetId) noexcept;

struct RecordedScreen {
    uint16_t    packetId{};
    int         id{};
    int         openTick{};
    int         closeTick{-1};
    std::string payload;
};

struct ActiveScreenPreview {
    uint16_t                              packetId{};
    int                                   id{};
    int                                   type{};
    int                                   openTick{};
    int64_t                               entityRaw{-1};
    bool                                  nativeOpenObserved{};
    std::chrono::steady_clock::time_point openedAt{}, openDeadline{};
    std::vector<std::string_view>         expectedScreenNames{};

    [[nodiscard]] bool shows(RecordedScreen const& screen) const noexcept {
        return packetId == screen.packetId && id == screen.id && openTick == screen.openTick;
    }
};

struct ClosingScreenPreview {
    uint16_t                      packetId{};
    int                           id{};
    int                           type{};
    int                           openTick{};
    std::vector<std::string_view> expectedScreenNames;
    bool                          closePacketSent{};
    bool                          closeAckSent = false;
    int                           popAttempts{};
    bool                          popAttemptedThisTick{};
    bool                          latePushWatch{};
};

enum class PreviewTransition { Unchanged, Observed, TimedOut, Dismissed };

struct ContainerContentPacket {
    int         tick{};
    uint16_t    packetId{};
    std::string payload;
};

struct OpenScreenTrackResult {
    RecordedScreen const* screen{};
    bool                  updatedTradeInPlace{false};
    bool                  shouldDispatchTradeRefresh{false};
    bool                  shouldReplaceActive{false};
    bool                  shouldOpenNow{false};
};

// Pure state machine for tracking recorded container/form screen intervals and the active replay preview.
class ReplayScreenPreviewState {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr auto     kNativeOpenGraceDuration = std::chrono::seconds(8);
    static constexpr auto     kChunkLoadWaitMax        = std::chrono::seconds(5);
    static constexpr int      kMaxCloseWaitTicks       = 20;
    static constexpr int      kMaxPopAttempts          = 3;
    static constexpr uint16_t kInventoryContentId      = 49;
    static constexpr uint16_t kInventorySlotId         = 50;

    [[nodiscard]] bool
    recordClose(uint16_t packetId, std::optional<int> closeContainerId, int currentTick, bool seeking) noexcept;

    [[nodiscard]] OpenScreenTrackResult
    recordOpen(uint16_t packetId, int id, int currentTick, std::string_view payload, bool seeking);

    [[nodiscard]] RecordedScreen const* recordedScreenOpenAt(int tick) const noexcept;
    [[nodiscard]] bool                  activeMatchesLanding(int tick) const noexcept;
    [[nodiscard]] bool                  shouldCloseForRemovedActor(int64_t entityRaw) const noexcept;

    void recordContainerContents(uint16_t packetId, std::string_view payload, int tick);
    // Borrowed until the next cache mutation. Empty when no baseline is known at the landing.
    [[nodiscard]] std::span<ContainerContentPacket const>
    containerContentsForInterval(int openTick, int landingTick) const noexcept;

    [[nodiscard]] std::optional<ActiveScreenPreview> const&  active() const noexcept { return mActive; }
    [[nodiscard]] std::optional<ClosingScreenPreview> const& closing() const noexcept { return mClosing; }
    void setActive(ActiveScreenPreview preview, Clock::time_point now = Clock::now());
    void clearActive() noexcept;
    [[nodiscard]] PreviewTransition
    advanceActive(game::SessionState const& top, bool seeking, Clock::time_point now) noexcept;
    void               beginClose() noexcept;
    [[nodiscard]] bool takeClosePacket() noexcept;
    [[nodiscard]] bool takeCloseAck(game::SessionState const& top) noexcept;
    [[nodiscard]] bool shouldPopClosingScreen(game::SessionState const& top) noexcept;
    [[nodiscard]] bool waitingForClose() const noexcept { return mClosing && mCloseWaitTicks < kMaxCloseWaitTicks; }
    [[nodiscard]] bool blocksMutation(game::SessionState const& top) const noexcept;
    bool               endCloseTick(bool waitForNativeScreen = false) noexcept;

    [[nodiscard]] int  previewTicks() const noexcept { return mPreviewTicks; }
    [[nodiscard]] bool shouldWaitForChunkLoads(int openTick, Clock::time_point now);
    [[nodiscard]] bool shouldLogSkip(int openTick, std::string_view action) const noexcept;
    void               noteSkipped(int openTick, std::string_view action, bool markTried);
    void               resetTriedOpenTick() noexcept {
        mTriedOpenTick = -1;
        resetChunkLoadWait();
    }
    [[nodiscard]] int  triedOpenTick() const noexcept { return mTriedOpenTick; }

    [[nodiscard]] int  closeWaitTicks() const noexcept { return mCloseWaitTicks; }
    [[nodiscard]] bool tryBeginCloseWaitTick() noexcept;
    // A timed-out container retains its ack without rearming the mutation gate or native pops.
    void resetCloseWaitTicks() noexcept {
        if (!mClosing) mCloseWaitTicks = 0;
    }

    [[nodiscard]] std::vector<RecordedScreen> const& recordedScreens() const noexcept { return mRecordedScreens; }

    void reset() noexcept;

private:
    void resetChunkLoadWait() noexcept;

    struct ContainerInterval {
        uint16_t                           packetId{};
        int                                id{};
        int                                openTick{};
        std::size_t                        bytes{};
        std::vector<ContainerContentPacket> packets;

        [[nodiscard]] bool matches(RecordedScreen const& screen) const noexcept {
            return packetId == screen.packetId && id == screen.id && openTick == screen.openTick;
        }
    };

    std::vector<ContainerInterval>      mContainerContents;
    std::vector<RecordedScreen>         mRecordedScreens;
    std::optional<ActiveScreenPreview>  mActive;
    std::optional<ClosingScreenPreview> mClosing;
    std::optional<int>                  mChunkWaitOpenTick;
    std::optional<Clock::time_point>    mChunkWaitStartedAt;
    int                                 mTriedOpenTick{-1};
    int                                 mCloseWaitTicks{0};
    int                                 mPreviewTicks{0};
    int                                 mLastSkipTick{-1};
    std::string                         mLastSkipAction;
};

} // namespace playback::core::replay
