#include "AsyncReplaySaver.h"

#include "playback/action/Action.h"
#include "playback/replay/ReplaySession.h"

#include "mc/network/MinecraftPacketIds.h"

#include <cstddef>
#include <cstdint>
#include <format>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

namespace playback::io {
using namespace playback::action;

static constexpr uint64 MAX_STRING_LENGTH = 65536;

namespace {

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
    int32_t magic = mStream.getVarInt().value();
    if (magic != MAGIC_NUMBER) {
        throw std::runtime_error("ReplayReader: invalid magic number");
    }

    int32_t actionCount    = mStream.getVarInt().value();
    auto&   actionRegistry = action::ActionRegistry::getInstance();
    for (int32_t i = 0; i < actionCount; ++i) {
        std::string actionName = mStream.getString(MAX_STRING_LENGTH).value();
        Action*     action     = actionRegistry.getAction(actionName);

        if (action == nullptr) {
            throw std::runtime_error(std::format("Missing action: {}", actionName));
        }
        mActionMap[i] = action;
    }

    mSnapshotSize = mStream.getUnsignedInt().value();
    if (mSnapshotSize > mStream.getWritePointer() - mStream.mReadPointer) {
        throw std::runtime_error("ReplayReader: snapshot extends beyond the replay chunk");
    }
    mSnapshotOffset = mStream.mReadPointer;
    mActionsOffset  = mSnapshotOffset + static_cast<uint64>(mSnapshotSize);

    mStream.mReadPointer = mActionsOffset;
}

PlaybackSnapshotContext ReplayReader::readSnapshotContext() {
    auto const savedReadPointer = mStream.mReadPointer;
    mStream.mReadPointer        = mSnapshotOffset;
    try {
        if (mStream.mReadPointer >= mActionsOffset) {
            throw std::runtime_error("Replay snapshot does not contain a snapshot context");
        }

        auto const actionId = mStream.getVarInt().value();
        auto const actionIt = mActionMap.find(actionId);
        if (actionIt == mActionMap.end() || actionIt->second->name != ActionSnapshotContext::getInstance().name) {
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
            auto const actionId = mStream.getVarInt().value();
            auto const actionIt = mActionMap.find(actionId);
            if (actionIt == mActionMap.end()) {
                throw std::runtime_error(std::format("Unknown replay snapshot action id: {}", actionId));
            }

            auto const dataSize = mStream.getUnsignedInt().value();
            if (mStream.mReadPointer > mActionsOffset || dataSize > mActionsOffset - mStream.mReadPointer) {
                throw std::runtime_error(
                    std::format("Action {} extends beyond the replay snapshot", actionIt->second->name)
                );
            }

            if (actionIt->second->name == ActionConfigurationPacket::getInstance().name) {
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

std::vector<integration::ModChannelDictEntry> ReplayReader::readSnapshotModChannelDict() {
    auto const savedReadPointer = mStream.mReadPointer;
    mStream.mReadPointer        = mSnapshotOffset;

    std::vector<integration::ModChannelDictEntry> entries;
    try {
        while (mStream.mReadPointer < mActionsOffset) {
            auto const actionId = mStream.getVarInt().value();
            auto const actionIt = mActionMap.find(actionId);
            if (actionIt == mActionMap.end()) {
                throw std::runtime_error(std::format("Unknown replay snapshot action id: {}", actionId));
            }

            auto const dataSize = mStream.getUnsignedInt().value();
            if (mStream.mReadPointer > mActionsOffset || dataSize > mActionsOffset - mStream.mReadPointer) {
                throw std::runtime_error(
                    std::format("Action {} extends beyond the replay snapshot", actionIt->second->name)
                );
            }

            if (actionIt->second->name == ActionModChannelDict::getInstance().name) {
                std::span<uint8_t const> const slice(
                    reinterpret_cast<uint8_t const*>(mStream.mView.data()) + mStream.mReadPointer,
                    dataSize
                );
                size_t offset  = 0;
                auto   decoded = integration::readModChannelDict(slice, offset);
                if (decoded && offset == slice.size()) {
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
            auto const actionId = mStream.getVarInt().value();
            auto const actionIt = mActionMap.find(actionId);
            if (actionIt == mActionMap.end()) {
                throw std::runtime_error(std::format("Unknown replay action id: {}", actionId));
            }

            auto const dataSize = mStream.getUnsignedInt().value();
            if (dataSize > mStream.getWritePointer() - mStream.mReadPointer) {
                throw std::runtime_error(
                    std::format("Action {} extends beyond the replay chunk", actionIt->second->name)
                );
            }

            if (actionIt->second->name == ActionNextTick::getInstance().name) {
                ++currentTick;
            } else if (actionIt->second->name == ActionGamePacket::getInstance().name) {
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

void ReplayReader::dispatchAction(Action& action, ReplaySession& session, uint32_t dataSize) {
    ScopedSliceBuffer slice(mActionBuffer, mActionBufferInUse, mStream.mView.data() + mStream.mReadPointer, dataSize);
    auto&             stream = slice.get();
    action.handle(session, stream);

    if (stream.mReadPointer != stream.getWritePointer()) {
        throw std::runtime_error(
            std::format(
                "Action {} failed to fully read. Had {} bytes available, only read {}",
                mLastActionName,
                stream.getWritePointer(),
                stream.mReadPointer
            )
        );
    }
}

void ReplayReader::handleSnapshot(ReplaySession& session) {
    mStream.mReadPointer = mSnapshotOffset;

    session.mIsProcessingSnapshot = true;

    while (mStream.mReadPointer < mActionsOffset) {
        int32_t id = mStream.getVarInt().value();
        auto    it = mActionMap.find(id);
        if (it == mActionMap.end()) {
            throw std::runtime_error(std::format("Unknow action id: {}. Last action was {}", id, mLastActionName));
        }
        Action* action  = it->second;
        mLastActionName = action->name;

        uint32_t dataSize = mStream.getUnsignedInt().value();
        if (mStream.mReadPointer > mActionsOffset || dataSize > mActionsOffset - mStream.mReadPointer) {
            throw std::runtime_error(std::format("Action {} extends beyond the replay snapshot", mLastActionName));
        }
        dispatchAction(*action, session, dataSize);
        mStream.mReadPointer += dataSize;
    }

    session.mIsProcessingSnapshot = false;
}

bool ReplayReader::handleNextAction(ReplaySession& session) {
    if (mStream.mReadPointer >= mStream.getWritePointer()) return false;
    if (mStream.mReadPointer < mActionsOffset) {
        mStream.mReadPointer = mActionsOffset;
    }

    int32_t id = mStream.getVarInt().value();
    auto    it = mActionMap.find(id);
    if (it == mActionMap.end()) {
        throw std::runtime_error(std::format("Unknow action id: {}. Last action was {}", id, mLastActionName));
    }
    Action* action  = it->second;
    mLastActionName = action->name;

    uint32_t dataSize = mStream.getUnsignedInt().value();
    if (dataSize > mStream.getWritePointer() - mStream.mReadPointer) {
        throw std::runtime_error(std::format("Action {} extends beyond the replay chunk", mLastActionName));
    }

    dispatchAction(*action, session, dataSize);

    mStream.mReadPointer += dataSize;

    return true;
}

} // namespace playback::io
