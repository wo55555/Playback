#include "AsyncReplaySaver.h"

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

namespace playback::io {
using namespace playback::action;

namespace {

constexpr uint64_t MAX_STRING_LENGTH = 65536;

// Borrows ReplayReader::mActionBuffer for non-reentrant calls and falls back to a local buffer if re-entered.
class ScopedSliceBuffer {
public:
    ScopedSliceBuffer(PlaybackBuffer& primary, bool& inUse, char const* ptr, size_t size)
    : mInUseFlag(inUse),
      mOwnsFlag(!inUse) {
        if (mOwnsFlag) {
            mInUseFlag = true;
            mBuffer    = &primary;
        } else {
            mFallback.emplace();
            mBuffer = &*mFallback;
        }
        mBuffer->resetFromSlice(ptr, size);
    }

    ~ScopedSliceBuffer() {
        if (mOwnsFlag) {
            mInUseFlag = false;
        }
    }

    ScopedSliceBuffer(ScopedSliceBuffer const&)            = delete;
    ScopedSliceBuffer& operator=(ScopedSliceBuffer const&) = delete;

    [[nodiscard]] PlaybackBuffer& get() noexcept { return *mBuffer; }

private:
    bool&                         mInUseFlag;
    bool                          mOwnsFlag;
    std::optional<PlaybackBuffer> mFallback;
    PlaybackBuffer*               mBuffer{};
};

[[noreturn]] void throwUnknownActionId(uint8_t raw, std::string_view lastActionName) {
    if (lastActionName.empty()) {
        throw std::runtime_error(std::format("Unknown replay action id: {}", raw));
    }
    throw std::runtime_error(std::format("Unknown replay action id: {}. Last action was {}", raw, lastActionName));
}

ActionId readValidatedActionId(PlaybackBuffer& stream, std::string_view lastActionName) {
    uint8_t const raw = stream.getByte().value();
    if (!isValidActionId(raw)) {
        throwUnknownActionId(raw, lastActionName);
    }
    return static_cast<ActionId>(raw);
}

void skipUnknownActionPayload(PlaybackBuffer& stream, uint64_t limitOffset, char const* regionName, uint8_t rawId) {
    uint32_t const dataSize = stream.getUnsignedInt().value();
    if (stream.mReadPointer > limitOffset || dataSize > limitOffset - stream.mReadPointer) {
        throw std::runtime_error(std::format("Unknown action {} extends beyond the replay {}", rawId, regionName));
    }
    stream.mReadPointer += dataSize;
}

} // namespace

void writeSnapshotContext(PlaybackBuffer& buffer, PlaybackSnapshotContext const& context) {
    buffer.writeVarInt(PlaybackSnapshotContext::FormatVersion, nullptr, nullptr);
    buffer.writeVarInt(context.dimensionId, nullptr, nullptr);
    buffer.writeVarInt(context.dimensionMinHeight, nullptr, nullptr);
    buffer.writeVarInt(context.dimensionMaxHeight, nullptr, nullptr);
    buffer.writeFloat(context.x, nullptr, nullptr);
    buffer.writeFloat(context.y, nullptr, nullptr);
    buffer.writeFloat(context.z, nullptr, nullptr);
    buffer.writeFloat(context.yaw, nullptr, nullptr);
    buffer.writeFloat(context.pitch, nullptr, nullptr);
    buffer.writeFloat(context.cameraOffsetX, nullptr, nullptr);
    buffer.writeFloat(context.cameraOffsetY, nullptr, nullptr);
    buffer.writeFloat(context.cameraOffsetZ, nullptr, nullptr);
    buffer.writeFloat(context.fov, nullptr, nullptr);
    buffer.writeBool(context.hasView, nullptr, nullptr);
    buffer.writeFloat(context.viewX, nullptr, nullptr);
    buffer.writeFloat(context.viewY, nullptr, nullptr);
    buffer.writeFloat(context.viewZ, nullptr, nullptr);
    buffer.writeFloat(context.viewYaw, nullptr, nullptr);
    buffer.writeFloat(context.viewPitch, nullptr, nullptr);
    buffer.writeString(context.dimensionName, nullptr, nullptr);
}

PlaybackSnapshotContext readSnapshotContext(PlaybackBuffer& buffer) {
    auto const version = buffer.getVarInt().value();
    if (version != PlaybackSnapshotContext::FormatVersion) {
        throw std::runtime_error(std::format("Unsupported replay snapshot context version: {}", version));
    }

    PlaybackSnapshotContext context;
    context.dimensionId        = buffer.getVarInt().value();
    context.dimensionMinHeight = buffer.getVarInt().value();
    context.dimensionMaxHeight = buffer.getVarInt().value();
    context.x                  = buffer.getFloat().value();
    context.y                  = buffer.getFloat().value();
    context.z                  = buffer.getFloat().value();
    context.yaw                = buffer.getFloat().value();
    context.pitch              = buffer.getFloat().value();
    context.cameraOffsetX      = buffer.getFloat().value();
    context.cameraOffsetY      = buffer.getFloat().value();
    context.cameraOffsetZ      = buffer.getFloat().value();
    context.fov                = buffer.getFloat().value();
    context.hasView            = buffer.getBool().value();
    context.viewX              = buffer.getFloat().value();
    context.viewY              = buffer.getFloat().value();
    context.viewZ              = buffer.getFloat().value();
    context.viewYaw            = buffer.getFloat().value();
    context.viewPitch          = buffer.getFloat().value();
    context.dimensionName      = buffer.getString(MAX_STRING_LENGTH).value();
    return context;
}

ReplayReader::ReplayReader(std::string_view data) : mBuffer(data) {
    int32_t const magic = mStream.getVarInt().value();
    if (magic != MAGIC_NUMBER) {
        throw std::runtime_error("ReplayReader: invalid magic number");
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

        ActionId const actionId = readValidatedActionId(mStream, {});
        if (actionId != ActionId::SnapshotContext) {
            throw std::runtime_error("Replay snapshot does not begin with a snapshot context");
        }

        auto const dataSize = mStream.getUnsignedInt().value();
        if (mStream.mReadPointer > mActionsOffset || dataSize > mActionsOffset - mStream.mReadPointer) {
            throw std::runtime_error("Replay snapshot context extends beyond the replay snapshot");
        }

        ScopedSliceBuffer
              slice(mActionBuffer, mActionBufferInUse, mStream.mView.data() + mStream.mReadPointer, dataSize);
        auto& contextBuffer = slice.get();
        auto  context       = io::readSnapshotContext(contextBuffer);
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
            uint8_t const rawId = mStream.getByte().value();
            if (!isValidActionId(rawId)) {
                if (mUnknownFramePolicy == core::format::UnknownFramePolicy::DropAndCount) {
                    skipUnknownActionPayload(mStream, mActionsOffset, "snapshot", rawId);
                    continue;
                }
                throwUnknownActionId(rawId, {});
            }
            ActionId const actionId = static_cast<ActionId>(rawId);

            auto const dataSize = mStream.getUnsignedInt().value();
            if (mStream.mReadPointer > mActionsOffset || dataSize > mActionsOffset - mStream.mReadPointer) {
                throw std::runtime_error(
                    std::format("Action {} extends beyond the replay snapshot", actionIdName(actionId))
                );
            }

            if (actionId == ActionId::ConfigurationPacket) {
                ScopedSliceBuffer
                      slice(mActionBuffer, mActionBufferInUse, mStream.mView.data() + mStream.mReadPointer, dataSize);
                auto&      configuration = slice.get();
                auto const packetId      = configuration.getVarInt().value();
                if (!filterPacketId || packetId == *filterPacketId) {
                    auto const remaining = configuration.getWritePointer() - configuration.mReadPointer;
                    packets.push_back(
                        {packetId, std::string(configuration.mView.data() + configuration.mReadPointer, remaining)}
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
            uint8_t const rawId = mStream.getByte().value();
            if (!isValidActionId(rawId)) {
                if (mUnknownFramePolicy == core::format::UnknownFramePolicy::DropAndCount) {
                    skipUnknownActionPayload(mStream, mActionsOffset, "snapshot", rawId);
                    continue;
                }
                throwUnknownActionId(rawId, {});
            }
            ActionId const actionId = static_cast<ActionId>(rawId);

            auto const dataSize = mStream.getUnsignedInt().value();
            if (mStream.mReadPointer > mActionsOffset || dataSize > mActionsOffset - mStream.mReadPointer) {
                throw std::runtime_error(
                    std::format("Action {} extends beyond the replay snapshot", actionIdName(actionId))
                );
            }

            if (actionId == ActionId::ModChannelDict) {
                ScopedSliceBuffer
                      slice(mActionBuffer, mActionBufferInUse, mStream.mView.data() + mStream.mReadPointer, dataSize);
                auto& dictBuf = slice.get();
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
            uint8_t const rawId = mStream.getByte().value();
            if (!isValidActionId(rawId)) {
                if (mUnknownFramePolicy == core::format::UnknownFramePolicy::DropAndCount) {
                    skipUnknownActionPayload(mStream, mStream.getWritePointer(), "chunk", rawId);
                    continue;
                }
                throwUnknownActionId(rawId, {});
            }
            ActionId const actionId = static_cast<ActionId>(rawId);

            auto const dataSize = mStream.getUnsignedInt().value();
            if (dataSize > mStream.getWritePointer() - mStream.mReadPointer) {
                throw std::runtime_error(
                    std::format("Action {} extends beyond the replay chunk", actionIdName(actionId))
                );
            }

            if (actionId == ActionId::NextTick) {
                ++currentTick;
            } else if (actionId == ActionId::GamePacket) {
                ScopedSliceBuffer
                    slice(mActionBuffer, mActionBufferInUse, mStream.mView.data() + mStream.mReadPointer, dataSize);
                auto const packetId = static_cast<MinecraftPacketIds>(slice.get().getVarInt().value());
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
    uint8_t const rawId = mStream.getByte().value();
    if (!isValidActionId(rawId)) {
        if (mUnknownFramePolicy == core::format::UnknownFramePolicy::DropAndCount) {
            skipUnknownActionPayload(mStream, limitOffset, regionName, rawId);
            ++mDroppedUnknownFrames;
            mLastActionName = std::format("Unknown({})", rawId);
            return;
        }
        throwUnknownActionId(rawId, mLastActionName);
    }

    ActionId const id         = static_cast<ActionId>(rawId);
    auto const     actionName = actionIdName(id);
    mLastActionName           = std::string(actionName);

    uint32_t const dataSize = mStream.getUnsignedInt().value();
    if (mStream.mReadPointer > limitOffset || dataSize > limitOffset - mStream.mReadPointer) {
        throw std::runtime_error(std::format("Action {} extends beyond the replay {}", actionName, regionName));
    }

    ScopedSliceBuffer slice(mActionBuffer, mActionBufferInUse, mStream.mView.data() + mStream.mReadPointer, dataSize);
    auto&             actionStream = slice.get();
    dispatchAction(id, session, actionStream);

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

    mStream.mReadPointer += dataSize;
}

void ReplayReader::handleSnapshot(ReplaySession& session) {
    mStream.mReadPointer = mSnapshotOffset;

    session.mIsProcessingSnapshot = true;

    while (mStream.mReadPointer < mActionsOffset) {
        dispatchActionFrame(mActionsOffset, "snapshot", session);
    }

    session.mIsProcessingSnapshot = false;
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
