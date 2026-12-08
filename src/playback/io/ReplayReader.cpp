#include "ReplayReader.h"

#include "playback/action/Action.h"
#include "playback/replay/ReplaySession.h"

#include "mc/network/MinecraftPacketIds.h"

#include <cstddef>
#include <cstdint>
#include <format>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace playback::io {
using namespace playback::action;

namespace {

class ScopedBoolReset {
public:
    explicit ScopedBoolReset(bool& flag) noexcept : mFlag(flag) { mFlag = true; }
    ~ScopedBoolReset() { mFlag = false; }

    ScopedBoolReset(ScopedBoolReset const&)            = delete;
    ScopedBoolReset& operator=(ScopedBoolReset const&) = delete;

private:
    bool& mFlag;
};

[[nodiscard]] std::string_view readValidatedActionName(
    PlaybackBuffer&         stream,
    ChunkActionTable const& actionTable,
    std::string_view        lastActionName = {}
) {
    uint32_t const localId = stream.getUnsignedVarInt().value();
    if (!actionTable.contains(localId)) {
        if (lastActionName.empty()) {
            throw std::runtime_error(std::format("ReplayReader: action local id {} out of range", localId));
        }
        throw std::runtime_error(
            std::format("ReplayReader: action local id {} out of range (last action: {})", localId, lastActionName)
        );
    }
    return actionTable.nameAt(localId);
}

} // namespace

PlaybackSnapshotContext readSnapshotContext(core::format::ByteBuffer& buffer) {
    PlaybackSnapshotContext context;
    std::string             error;
    if (!core::format::readSnapshotContext(buffer, context, &error)) {
        throw std::runtime_error(error.empty() ? "Failed to read replay snapshot context" : error);
    }
    return context;
}

ReplayReader::ReplayReader(std::string_view data) : mBuffer(data) {
    int32_t const magic = mStream.getVarInt().value();
    if (magic != core::format::kPlaybackMagic) {
        throw std::runtime_error("ReplayReader: invalid magic number");
    }

    uint32_t const actionCount = mStream.getUnsignedVarInt().value();
    if (actionCount > core::format::kMaxChunkActionNames) {
        throw std::runtime_error("ReplayReader: action table count exceeds limit");
    }

    std::vector<std::string> actionNames;
    actionNames.reserve(actionCount);
    for (uint32_t index = 0; index < actionCount; ++index) {
        actionNames.push_back(mStream.getString(core::format::kMaxActionNameLength).value());
    }

    std::string tableError;
    if (!mActionTable.reset(std::move(actionNames), &tableError)) {
        throw std::runtime_error(tableError.empty() ? "ReplayReader: invalid action table" : tableError);
    }

    mSnapshotSize = mStream.getUnsignedInt().value();
    if (mSnapshotSize > mStream.getWritePointer() - mStream.mReadPointer) {
        throw std::runtime_error("ReplayReader: snapshot extends beyond the replay chunk");
    }
    mSnapshotOffset = mStream.mReadPointer;
    mActionsOffset  = mSnapshotOffset + static_cast<uint64_t>(mSnapshotSize);

    mStream.mReadPointer = mActionsOffset;
}

PlaybackSnapshotContext ReplayReader::readSnapshotContext() {
    auto const savedReadPointer = mStream.mReadPointer;
    mStream.mReadPointer        = mSnapshotOffset;
    try {
        if (mStream.mReadPointer >= mActionsOffset) {
            throw std::runtime_error("Replay snapshot does not contain a snapshot context");
        }

        std::string_view const actionName = readValidatedActionName(mStream, mActionTable);
        if (actionName != ActionNames::SnapshotContext) {
            throw std::runtime_error("Replay snapshot does not begin with a snapshot context");
        }

        auto const dataSize = mStream.getUnsignedInt().value();
        if (mStream.mReadPointer > mActionsOffset || dataSize > mActionsOffset - mStream.mReadPointer) {
            throw std::runtime_error("Replay snapshot context extends beyond the replay snapshot");
        }

        core::format::ByteBuffer contextBuffer(
            std::string_view{mStream.view().data() + mStream.mReadPointer, dataSize}
        );
        auto context = io::readSnapshotContext(contextBuffer);
        if (contextBuffer.mReadPointer != contextBuffer.getWritePointer()) {
            throw std::runtime_error("Replay snapshot context was not fully read");
        }
        mStream.mReadPointer = savedReadPointer;
        return context;
    } catch (...) {
        mStream.mReadPointer = savedReadPointer;
        throw;
    }
}

std::vector<PlaybackSerializedGamePacket>
ReplayReader::readConfigurationPackets(std::optional<int32_t> filterPacketId) {
    auto const savedReadPointer = mStream.mReadPointer;
    mStream.mReadPointer        = mSnapshotOffset;

    std::vector<PlaybackSerializedGamePacket> packets;
    try {
        while (mStream.mReadPointer < mActionsOffset) {
            std::string_view const actionName = readValidatedActionName(mStream, mActionTable);

            auto const dataSize = mStream.getUnsignedInt().value();
            if (mStream.mReadPointer > mActionsOffset || dataSize > mActionsOffset - mStream.mReadPointer) {
                throw std::runtime_error(std::format("Action {} extends beyond the replay snapshot", actionName));
            }

            if (actionName == ActionNames::ConfigurationPacket) {
                core::format::ByteBuffer configuration(
                    std::string_view{mStream.view().data() + mStream.mReadPointer, dataSize}
                );
                auto const packetId = configuration.getVarInt().value();
                if (!filterPacketId || packetId == *filterPacketId) {
                    auto const remaining = configuration.getWritePointer() - configuration.mReadPointer;
                    packets.push_back(
                        {packetId, std::string(configuration.view().data() + configuration.mReadPointer, remaining)}
                    );
                }
            }
            mStream.mReadPointer += dataSize;
        }
        mStream.mReadPointer = savedReadPointer;
        return packets;
    } catch (...) {
        mStream.mReadPointer = savedReadPointer;
        throw;
    }
}

std::vector<core::format::ModChannelDictEntry> ReplayReader::readSnapshotModChannelDict() {
    auto const savedReadPointer = mStream.mReadPointer;
    mStream.mReadPointer        = mSnapshotOffset;

    std::vector<core::format::ModChannelDictEntry> entries;
    try {
        while (mStream.mReadPointer < mActionsOffset) {
            std::string_view const actionName = readValidatedActionName(mStream, mActionTable);

            auto const dataSize = mStream.getUnsignedInt().value();
            if (mStream.mReadPointer > mActionsOffset || dataSize > mActionsOffset - mStream.mReadPointer) {
                throw std::runtime_error(std::format("Action {} extends beyond the replay snapshot", actionName));
            }

            if (actionName == ActionNames::ModChannelDict) {
                core::format::ByteBuffer dictBuf(
                    std::string_view{mStream.view().data() + mStream.mReadPointer, dataSize}
                );
                if (auto decoded = core::format::readModChannelDict(dictBuf);
                    decoded && dictBuf.mReadPointer == dictBuf.getWritePointer()) {
                    for (auto& entry : *decoded) {
                        entries.push_back(std::move(entry));
                    }
                }
            }
            mStream.mReadPointer += dataSize;
        }
        mStream.mReadPointer = savedReadPointer;
        return entries;
    } catch (...) {
        mStream.mReadPointer = savedReadPointer;
        throw;
    }
}

std::vector<int> ReplayReader::readDimensionTransitionTickOffsets() {
    auto const savedReadPointer = mStream.mReadPointer;
    mStream.mReadPointer        = mActionsOffset;

    std::vector<int> transitionTicks;
    int              currentTick = 0;
    try {
        while (mStream.mReadPointer < mStream.getWritePointer()) {
            std::string_view const actionName = readValidatedActionName(mStream, mActionTable);

            auto const dataSize = mStream.getUnsignedInt().value();
            if (dataSize > mStream.getWritePointer() - mStream.mReadPointer) {
                throw std::runtime_error(std::format("Action {} extends beyond the replay chunk", actionName));
            }

            if (actionName == ActionNames::NextTick) {
                ++currentTick;
            } else if (actionName == ActionNames::GamePacket) {
                core::format::ByteBuffer packetBuf(
                    std::string_view{mStream.view().data() + mStream.mReadPointer, dataSize}
                );
                auto const packetId = static_cast<MinecraftPacketIds>(packetBuf.getVarInt().value());
                if (packetId == MinecraftPacketIds::ChangeDimension) transitionTicks.emplace_back(currentTick);
            }
            mStream.mReadPointer += dataSize;
        }
        mStream.mReadPointer = savedReadPointer;
        return transitionTicks;
    } catch (...) {
        mStream.mReadPointer = savedReadPointer;
        throw;
    }
}

void ReplayReader::dispatchActionFrame(uint64_t limitOffset, char const* regionName, ReplaySession& session) {
    uint32_t const localId = mStream.getUnsignedVarInt().value();
    if (!mActionTable.contains(localId)) {
        throw std::runtime_error(
            std::format(
                "ReplayReader: action local id {} out of range in {} (last action: {})",
                localId,
                regionName,
                lastActionName()
            )
        );
    }
    std::string_view const actionName = mActionTable.nameAt(localId);

    uint32_t const dataSize = mStream.getUnsignedInt().value();
    if (mStream.mReadPointer > limitOffset || dataSize > limitOffset - mStream.mReadPointer) {
        throw std::runtime_error(std::format("Action {} extends beyond the replay {}", actionName, regionName));
    }

    uint64_t const payloadOffset  = mStream.mReadPointer;
    mStream.mReadPointer         += dataSize;

    if (!mBoundActions.has_value() || mBoundSession != &session) {
        mBoundActions = session.actionRegistry().bindTable(mActionTable.names());
        mBoundSession = &session;
    }

    if (!mBoundActions->hasHandler(localId)) {
        if (session.isCrossVersionMode()) {
            session.recordDroppedFrames();
            mLastActionId = localId;
            return;
        }
        if (mUnknownFramePolicy == core::format::UnknownFramePolicy::DropAndCount) {
            ++mDroppedUnknownFrames;
            mLastActionId = localId;
            return;
        }
        throw std::runtime_error(
            std::format("Unknown replay action '{}' (last action: {})", actionName, lastActionName())
        );
    }

    mLastActionId = localId;

    core::format::ByteBuffer actionStream(std::string_view{mStream.view().data() + payloadOffset, dataSize});
    mBoundActions->dispatch(localId, session, actionStream);

    if (actionStream.mReadPointer != actionStream.getWritePointer()) {
        throw std::runtime_error(
            std::format(
                "Action {} failed to fully read. Had {} bytes available, only read {}",
                actionName,
                actionStream.getWritePointer(),
                actionStream.mReadPointer
            )
        );
    }
}

void ReplayReader::handleSnapshot(ReplaySession& session) {
    mStream.mReadPointer = mSnapshotOffset;

    ScopedBoolReset snapshotGuard(session.mIsProcessingSnapshot);

    while (mStream.mReadPointer < mActionsOffset) {
        dispatchActionFrame(mActionsOffset, "snapshot", session);
    }
}

bool ReplayReader::handleNextAction(ReplaySession& session) {
    if (mStream.mReadPointer >= mStream.getWritePointer()) return false;
    if (mStream.mReadPointer < mActionsOffset) {
        mStream.mReadPointer = mActionsOffset;
    }

    dispatchActionFrame(mStream.getWritePointer(), "chunk", session);

    return true;
}

} // namespace playback::io
