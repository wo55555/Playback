#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace playback::core::replay {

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
    uint16_t packetId{};
    int      id{};
    int      type{};
    int      openTick{};
    int64_t  entityRaw{-1};

    [[nodiscard]] bool shows(RecordedScreen const& screen) const noexcept {
        return packetId == screen.packetId && id == screen.id && openTick == screen.openTick;
    }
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
    static constexpr int kMaxCloseWaitTicks        = 20;
    static constexpr int kNativeCloseCheckMinTicks = 4;

    [[nodiscard]] bool
    recordClose(uint16_t packetId, std::optional<int> closeContainerId, int currentTick, bool seeking) noexcept;

    [[nodiscard]] OpenScreenTrackResult
    recordOpen(uint16_t packetId, int id, int currentTick, std::string_view payload, bool seeking);

    [[nodiscard]] RecordedScreen const* recordedScreenOpenAt(int tick) const noexcept;
    [[nodiscard]] bool                  activeMatchesLanding(int tick) const noexcept;
    [[nodiscard]] bool                  shouldCloseForRemovedActor(int64_t entityRaw) const noexcept;

    [[nodiscard]] std::optional<ActiveScreenPreview> const& active() const noexcept { return mActive; }
    void                                                    setActive(ActiveScreenPreview preview) noexcept;
    void                                                    clearActive() noexcept;

    int                incrementPreviewTicks() noexcept;
    [[nodiscard]] int  previewTicks() const noexcept { return mPreviewTicks; }
    [[nodiscard]] bool shouldLogSkip(int openTick, std::string_view action) const noexcept;
    void               noteSkipped(int openTick, std::string_view action, bool markTried);
    void               resetTriedOpenTick() noexcept { mTriedOpenTick = -1; }
    [[nodiscard]] int  triedOpenTick() const noexcept { return mTriedOpenTick; }

    [[nodiscard]] int  closeWaitTicks() const noexcept { return mCloseWaitTicks; }
    [[nodiscard]] bool tryBeginCloseWaitTick() noexcept;
    void               resetCloseWaitTicks() noexcept { mCloseWaitTicks = 0; }

    [[nodiscard]] std::vector<RecordedScreen> const& recordedScreens() const noexcept { return mRecordedScreens; }

    void reset() noexcept;

private:
    std::vector<RecordedScreen>        mRecordedScreens;
    std::optional<ActiveScreenPreview> mActive;
    int                                mTriedOpenTick{-1};
    int                                mCloseWaitTicks{0};
    int                                mPreviewTicks{0};
    int                                mLastSkipTick{-1};
    std::string                        mLastSkipAction;
};

} // namespace playback::core::replay
