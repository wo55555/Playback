#pragma once

#include "playback/action/Action.h"
#include "playback/core/format/ByteBuffer.h"
#include "playback/core/format/ModDataCodec.h"
#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/format/ReplayCompatibility.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace playback::replay {
class ReplaySession;
}

namespace playback::io {
using playback::replay::ReplaySession;

struct PlaybackSerializedGamePacket {
    int32_t     mPacketId;
    std::string mPayload;
};

using PlaybackSnapshotContext = core::format::PlaybackSnapshotContext;
using PlaybackBuffer          = core::format::PlaybackBuffer;
using core::format::writeSnapshotContext;

[[nodiscard]] PlaybackSnapshotContext readSnapshotContext(core::format::ByteBuffer& buffer);

class ReplayReader {
private:
    std::string    mBuffer;
    PlaybackBuffer mStream{mBuffer};
    uint32_t       mSnapshotSize   = 0;
    uint64_t       mSnapshotOffset = 0;
    uint64_t       mActionsOffset  = 0;

    action::ChunkActionTable                mActionTable;
    std::optional<action::BoundActionTable> mBoundActions;
    ReplaySession const*                    mBoundSession{nullptr};

    core::format::UnknownFramePolicy mUnknownFramePolicy{core::format::UnknownFramePolicy::StrictError};
    uint32_t                         mDroppedUnknownFrames{0};

    std::optional<uint32_t> mLastActionId;

    [[nodiscard]] std::string_view lastActionName() const noexcept {
        return mLastActionId.has_value() ? mActionTable.nameAt(*mLastActionId) : std::string_view{};
    }

    void dispatchActionFrame(uint64_t limitOffset, char const* regionName, ReplaySession& session);

public:
    explicit ReplayReader(std::string_view data);
    ~ReplayReader() = default;

    ReplayReader(ReplayReader const&)            = delete;
    ReplayReader& operator=(ReplayReader const&) = delete;

    void setUnknownFramePolicy(core::format::UnknownFramePolicy policy) noexcept { mUnknownFramePolicy = policy; }

    [[nodiscard]] core::format::UnknownFramePolicy unknownFramePolicy() const noexcept { return mUnknownFramePolicy; }

    [[nodiscard]] uint32_t droppedUnknownFrames() const noexcept { return mDroppedUnknownFrames; }

    [[nodiscard]] uint32_t takeDroppedUnknownFrames() noexcept { return std::exchange(mDroppedUnknownFrames, 0); }

    void resetToStart() { mStream.mReadPointer = mActionsOffset; }

    [[nodiscard]] bool hasRemainingActions() const noexcept { return mStream.mReadPointer < mStream.getWritePointer(); }

    [[nodiscard]] PlaybackSnapshotContext readSnapshotContext();

    [[nodiscard]] std::vector<PlaybackSerializedGamePacket>
    readConfigurationPackets(std::optional<int32_t> filterPacketId = std::nullopt);

    [[nodiscard]] std::vector<core::format::ModChannelDictEntry> readSnapshotModChannelDict();

    [[nodiscard]] std::vector<int> readDimensionTransitionTickOffsets();

    void handleSnapshot(ReplaySession& replaySession);

    bool handleNextAction(ReplaySession& replaySession);
};

} // namespace playback::io
