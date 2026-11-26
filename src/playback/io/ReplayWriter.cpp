#include "AsyncReplaySaver.h"

#include "playback/action/Action.h"

#include <cstdint>
#include <format>
#include <stdexcept>
#include <utility>

namespace playback::io {

void ReplayWriter::writeHeader() {
    mStream.writeVarInt(MAGIC_NUMBER, nullptr, nullptr);
    mStream.writeVarInt(CHUNK_FORMAT_VERSION, nullptr, nullptr);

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

void ReplayWriter::startAndFinishAction(action::ActionId action) {
    if (mWritingAction.has_value()) {
        throw std::runtime_error(
            std::format("startAndFinishAction() called while still writing {}", action::actionIdName(*mWritingAction))
        );
    }

    mStream.writeByte(static_cast<uint8_t>(action));
    mStream.writeUnsignedInt(0, nullptr, nullptr);

    mActionSizePos = -1;
}

void ReplayWriter::startAction(action::ActionId action) {
    if (mWritingAction.has_value()) {
        throw std::runtime_error(
            std::format("startAction() called while still writing {}", action::actionIdName(*mWritingAction))
        );
    }
    mWritingAction = action;

    mStream.writeByte(static_cast<uint8_t>(action));
    mActionSizePos = static_cast<int32_t>(mStream.getWritePointer());
    mStream.writeUnsignedInt(0, nullptr, nullptr);
}

void ReplayWriter::finishAction(action::ActionId action) {
    if (!mWritingAction.has_value()) {
        throw std::runtime_error("finishAction() called before startAction()");
    }
    if (*mWritingAction != action) {
        throw std::runtime_error(
            std::format(
                "finishAction() called with wrong action, expected {} got {}",
                action::actionIdName(*mWritingAction),
                action::actionIdName(action)
            )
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
        throw std::runtime_error(
            std::format("popBuffer() called while still writing action {}", action::actionIdName(*mWritingAction))
        );
    }
    if (mState != STATE_WRITING_DATA) {
        throw std::runtime_error("Cannot save a replay chunk without a completed snapshot");
    }

    std::string data = std::move(mStream.mBuffer);
    mStream.clear();

    writeHeader();

    return data;
}

} // namespace playback::io
