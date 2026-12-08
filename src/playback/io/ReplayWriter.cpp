#include "AsyncReplaySaver.h"

#include "playback/action/Action.h"

#include <cstdint>
#include <format>
#include <stdexcept>
#include <utility>

namespace playback::io {

void ReplayWriter::writeHeader() {
    mStream.clear();
    mActionTable.clear();

    mSnapshotSizePos = -1;
    mActionSizePos   = -1;
    mWritingAction.reset();
    mState = STATE_EMPTY;
}

void ReplayWriter::startSnapshot() {
    if (mState != STATE_EMPTY) {
        throw std::runtime_error("Can only start snapshot in STATE_SNAPSHOT");
    }
    mState = STATE_WRITING_SNAPSHOT;

    mSnapshotSizePos = static_cast<int32_t>(mStream.getWritePointer());
    mStream.writeUnsignedInt(0, nullptr, nullptr);
}

void ReplayWriter::endSnapshot() {
    if (mState != STATE_WRITING_SNAPSHOT) {
        throw std::runtime_error("Can only end snapshot in STATE_SNAPSHOT");
    }
    mState = STATE_WRITING_DATA;

    if (mSnapshotSizePos < 0) {
        throw std::runtime_error(std::format("Snapshot size pos wasn't set ({})", this->mSnapshotSizePos));
    }

    uint32_t snapshotSize = static_cast<uint32_t>(mStream.getWritePointer() - mSnapshotSizePos) - 4;
    mStream.writeAt(mSnapshotSizePos, snapshotSize);
}

void ReplayWriter::startAndFinishAction(std::string_view actionName) {
    if (actionName.empty()) {
        throw std::invalid_argument("startAndFinishAction() called with empty action name");
    }
    if (mWritingAction.has_value()) {
        throw std::runtime_error(std::format("startAndFinishAction() called while still writing {}", *mWritingAction));
    }

    uint32_t const localId = mActionTable.intern(actionName);
    mStream.writeUnsignedVarInt(localId, nullptr, nullptr);
    mStream.writeUnsignedInt(0, nullptr, nullptr);

    mActionSizePos = -1;
}

void ReplayWriter::startAction(std::string_view actionName) {
    if (actionName.empty()) {
        throw std::invalid_argument("startAction() called with empty action name");
    }
    if (mWritingAction.has_value()) {
        throw std::runtime_error(std::format("startAction() called while still writing {}", *mWritingAction));
    }

    uint32_t const localId = mActionTable.intern(actionName);
    mWritingAction         = std::string(actionName);

    mStream.writeUnsignedVarInt(localId, nullptr, nullptr);
    mActionSizePos = static_cast<int32_t>(mStream.getWritePointer());
    mStream.writeUnsignedInt(0, nullptr, nullptr);
}

void ReplayWriter::finishAction(std::string_view actionName) {
    if (!mWritingAction.has_value()) {
        throw std::runtime_error("finishAction() called before startAction()");
    }
    if (*mWritingAction != actionName) {
        throw std::runtime_error(
            std::format("finishAction() called with wrong action, expected {} got {}", *mWritingAction, actionName)
        );
    }
    mWritingAction.reset();

    if (mActionSizePos < 0) {
        throw std::runtime_error(std::format("Action size pos wasn't set ({})", mActionSizePos));
    }

    uint32_t actionSize = static_cast<uint32_t>(mStream.getWritePointer() - mActionSizePos) - 4;
    mStream.writeAt(mActionSizePos, actionSize);

    mActionSizePos = -1;
}

std::string ReplayWriter::popBuffer() {
    if (mWritingAction.has_value()) {
        throw std::runtime_error(std::format("popBuffer() called while still writing action {}", *mWritingAction));
    }
    if (mState != STATE_WRITING_DATA) {
        throw std::runtime_error("Cannot save a replay chunk without a completed snapshot");
    }

    PlaybackBuffer header;
    header.writeVarInt(MAGIC_NUMBER, nullptr, nullptr);
    auto const& actionNames = mActionTable.names();
    header.writeUnsignedVarInt(static_cast<uint32_t>(actionNames.size()), nullptr, nullptr);
    for (std::string const& actionName : actionNames) {
        header.writeString(actionName, nullptr, nullptr);
    }

    std::string data;
    data.reserve(header.mBuffer.size() + mStream.mBuffer.size());
    data.append(header.mBuffer);
    data.append(mStream.mBuffer);

    writeHeader();

    return data;
}

} // namespace playback::io
