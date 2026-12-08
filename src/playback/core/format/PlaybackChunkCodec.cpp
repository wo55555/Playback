#include "playback/core/format/PlaybackChunkCodec.h"

#include <stdexcept>
#include <utility>
#include <vector>

namespace playback::core::format {

namespace {

constexpr uint64_t kMaxStringLength = 65536;

void setError(std::string* error, std::string message) {
    if (error != nullptr) {
        *error = std::move(message);
    }
}

void writeUnsignedIntAt(ByteBuffer& buffer, uint64_t pos, uint32_t value) {
    uint8_t const bytes[4] = {
        static_cast<uint8_t>(value & 0xFFu),
        static_cast<uint8_t>((value >> 8) & 0xFFu),
        static_cast<uint8_t>((value >> 16) & 0xFFu),
        static_cast<uint8_t>((value >> 24) & 0xFFu),
    };
    buffer.writeAt(pos, bytes, sizeof(bytes));
}

bool decodeSnapshotContextPayload(std::string_view payload, PlaybackSnapshotContext& out, std::string* error) {
    ByteBuffer buf(payload);
    if (!readSnapshotContext(buf, out, error)) {
        return false;
    }
    if (buf.mReadPointer != buf.view().size()) {
        setError(error, "PlaybackChunkReader: SnapshotContext action was not fully read");
        return false;
    }
    return true;
}

bool decodeCachedIndexPayload(std::string_view payload, int32_t& outIndex, char const* name, std::string* error) {
    ByteBuffer buf(payload);
    auto const indexRes = buf.getVarInt();
    if (!indexRes) {
        setError(error, std::string("PlaybackChunkReader: ") + name + ": " + indexRes.error());
        return false;
    }
    if (buf.mReadPointer != buf.view().size()) {
        setError(error, std::string("PlaybackChunkReader: ") + name + " action was not fully read");
        return false;
    }
    outIndex = indexRes.value();
    return true;
}

bool decodePacketPayload(
    std::string_view  payload,
    uint16_t&         outPacketId,
    std::string_view& outPacketPayload,
    char const*       name,
    std::string*      error
) {
    ByteBuffer buf(payload);
    auto const idRes = buf.getVarInt();
    if (!idRes) {
        setError(error, std::string("PlaybackChunkReader: ") + name + ": " + idRes.error());
        return false;
    }
    int32_t const rawId = idRes.value();
    if (rawId < 0 || rawId > 0xFFFF) {
        setError(
            error,
            std::string("PlaybackChunkReader: ") + name + " packetId out of range: " + std::to_string(rawId)
        );
        return false;
    }
    outPacketId      = static_cast<uint16_t>(rawId);
    outPacketPayload = payload.substr(static_cast<std::size_t>(buf.mReadPointer));
    return true;
}

bool decodeLocalCameraOffsetPayload(
    std::string_view payload,
    float&           outX,
    float&           outY,
    float&           outZ,
    float&           outFov,
    bool&            outHasView,
    float&           outViewX,
    float&           outViewY,
    float&           outViewZ,
    float&           outViewYaw,
    float&           outViewPitch,
    std::string*     error
) {
    ByteBuffer buf(payload);
    auto const xRes   = buf.getFloat();
    auto const yRes   = buf.getFloat();
    auto const zRes   = buf.getFloat();
    auto const fovRes = buf.getFloat();
    if (!xRes || !yRes || !zRes || !fovRes) {
        setError(error, "PlaybackChunkReader: truncated LocalCameraOffset action");
        return false;
    }

    bool  hasView   = false;
    float viewX     = 0.0f;
    float viewY     = 0.0f;
    float viewZ     = 0.0f;
    float viewYaw   = 0.0f;
    float viewPitch = 0.0f;

    // Support both the 4-float payload (16 bytes) and the extended payload with optional detached view pose (37 bytes).
    if (buf.mReadPointer != buf.view().size()) {
        auto const hasViewRes = buf.getBool();
        auto const vxRes      = buf.getFloat();
        auto const vyRes      = buf.getFloat();
        auto const vzRes      = buf.getFloat();
        auto const vyawRes    = buf.getFloat();
        auto const vpitchRes  = buf.getFloat();
        if (!hasViewRes || !vxRes || !vyRes || !vzRes || !vyawRes || !vpitchRes) {
            setError(error, "PlaybackChunkReader: truncated LocalCameraOffset view payload");
            return false;
        }
        if (buf.mReadPointer != buf.view().size()) {
            setError(error, "PlaybackChunkReader: LocalCameraOffset action was not fully read");
            return false;
        }
        hasView   = hasViewRes.value();
        viewX     = vxRes.value();
        viewY     = vyRes.value();
        viewZ     = vzRes.value();
        viewYaw   = vyawRes.value();
        viewPitch = vpitchRes.value();
    }

    outX         = xRes.value();
    outY         = yRes.value();
    outZ         = zRes.value();
    outFov       = fovRes.value();
    outHasView   = hasView;
    outViewX     = viewX;
    outViewY     = viewY;
    outViewZ     = viewZ;
    outViewYaw   = viewYaw;
    outViewPitch = viewPitch;
    return true;
}

float decodeRotationByte(uint8_t value) noexcept {
    return static_cast<float>(static_cast<int8_t>(value)) * (360.0f / 256.0f);
}

bool decodeMoveEntitiesPayload(
    std::string_view               payload,
    std::vector<EntityMoveSample>& outSamples,
    std::string*                   error
) {
    outSamples.clear();
    ByteBuffer buf(payload);
    auto const markerRes = buf.getVarInt();
    if (!markerRes) {
        setError(error, "PlaybackChunkReader: MoveEntities: " + markerRes.error());
        return false;
    }

    int32_t const markerOrCount = markerRes.value();
    if (markerOrCount == 0) {
        auto const countRes = buf.getVarInt();
        if (!countRes) {
            setError(error, "PlaybackChunkReader: MoveEntities count: " + countRes.error());
            return false;
        }
        int32_t const count = countRes.value();
        if (count < 0) {
            setError(error, "PlaybackChunkReader: MoveEntities count cannot be negative");
            return false;
        }
        outSamples.reserve(static_cast<std::size_t>(count));
        for (int32_t index = 0; index < count; ++index) {
            auto const idRes       = buf.getVarInt64();
            auto const xRes        = buf.getFloat();
            auto const yRes        = buf.getFloat();
            auto const zRes        = buf.getFloat();
            auto const pitchRes    = buf.getFloat();
            auto const yawRes      = buf.getFloat();
            auto const headYawRes  = buf.getFloat();
            auto const bodyYawRes  = buf.getFloat();
            auto const onGroundRes = buf.getBool();
            if (!idRes || !xRes || !yRes || !zRes || !pitchRes || !yawRes || !headYawRes || !bodyYawRes
                || !onGroundRes) {
                setError(error, "PlaybackChunkReader: truncated v2 MoveEntities entry");
                return false;
            }
            outSamples.push_back(
                EntityMoveSample{
                    .actorUniqueId = idRes.value(),
                    .x             = xRes.value(),
                    .y             = yRes.value(),
                    .z             = zRes.value(),
                    .pitch         = pitchRes.value(),
                    .yaw           = yawRes.value(),
                    .headYaw       = headYawRes.value(),
                    .bodyYaw       = bodyYawRes.value(),
                    .onGround      = onGroundRes.value(),
                    .isPlayer      = false,
                }
            );
        }
    } else {
        int32_t const count = markerOrCount;
        if (count < 0) {
            setError(error, "PlaybackChunkReader: MoveEntities count cannot be negative");
            return false;
        }
        outSamples.reserve(static_cast<std::size_t>(count));
        for (int32_t index = 0; index < count; ++index) {
            auto const idRes       = buf.getVarInt64();
            auto const isPlayerRes = buf.getBool();
            auto const xRes        = buf.getFloat();
            auto const yRes        = buf.getFloat();
            auto const zRes        = buf.getFloat();
            if (!idRes || !isPlayerRes || !xRes || !yRes || !zRes) {
                setError(error, "PlaybackChunkReader: truncated v1 MoveEntities header");
                return false;
            }

            EntityMoveSample sample{};
            sample.actorUniqueId = idRes.value();
            sample.isPlayer      = isPlayerRes.value();
            sample.x             = xRes.value();
            sample.y             = yRes.value();
            sample.z             = zRes.value();

            if (sample.isPlayer) {
                auto const pitchRes    = buf.getFloat();
                auto const yawRes      = buf.getFloat();
                auto const headYawRes  = buf.getFloat();
                auto const onGroundRes = buf.getBool();
                if (!pitchRes || !yawRes || !headYawRes || !onGroundRes) {
                    setError(error, "PlaybackChunkReader: truncated v1 MoveEntities player entry");
                    return false;
                }
                sample.pitch    = pitchRes.value();
                sample.yaw      = yawRes.value();
                sample.headYaw  = headYawRes.value();
                sample.bodyYaw  = yawRes.value();
                sample.onGround = onGroundRes.value();
            } else {
                auto const headerRes   = buf.getByte();
                auto const rotXRes     = buf.getByte();
                auto const rotYRes     = buf.getByte();
                auto const headRotYRes = buf.getByte();
                auto const bodyRotYRes = buf.getByte();
                if (!headerRes || !rotXRes || !rotYRes || !headRotYRes || !bodyRotYRes) {
                    setError(error, "PlaybackChunkReader: truncated v1 MoveEntities actor entry");
                    return false;
                }
                sample.pitch    = decodeRotationByte(rotXRes.value());
                sample.yaw      = decodeRotationByte(rotYRes.value());
                sample.headYaw  = decodeRotationByte(headRotYRes.value());
                sample.bodyYaw  = decodeRotationByte(bodyRotYRes.value());
                sample.onGround = (headerRes.value() & 1u) != 0;
            }
            outSamples.push_back(sample);
        }
    }

    if (buf.mReadPointer != buf.view().size()) {
        setError(error, "PlaybackChunkReader: MoveEntities action was not fully read");
        return false;
    }
    return true;
}

} // namespace

void writeSnapshotContext(ByteBuffer& out, PlaybackSnapshotContext const& context) {
    out.writeVarInt(PlaybackSnapshotContext::FormatVersion);
    out.writeVarInt(context.dimensionId);
    out.writeVarInt(context.dimensionMinHeight);
    out.writeVarInt(context.dimensionMaxHeight);
    out.writeFloat(context.x);
    out.writeFloat(context.y);
    out.writeFloat(context.z);
    out.writeFloat(context.yaw);
    out.writeFloat(context.pitch);
    out.writeFloat(context.cameraOffsetX);
    out.writeFloat(context.cameraOffsetY);
    out.writeFloat(context.cameraOffsetZ);
    out.writeFloat(context.fov);
    out.writeBool(context.hasView);
    out.writeFloat(context.viewX);
    out.writeFloat(context.viewY);
    out.writeFloat(context.viewZ);
    out.writeFloat(context.viewYaw);
    out.writeFloat(context.viewPitch);
    out.writeString(context.dimensionName);
}

bool readSnapshotContext(ByteBuffer& in, PlaybackSnapshotContext& out, std::string* error) {
    auto const versionRes = in.getVarInt();
    if (!versionRes) {
        setError(error, versionRes.error());
        return false;
    }
    if (versionRes.value() != PlaybackSnapshotContext::FormatVersion) {
        setError(error, "Unsupported replay snapshot context version: " + std::to_string(versionRes.value()));
        return false;
    }

    auto const dimIdRes   = in.getVarInt();
    auto const minHRes    = in.getVarInt();
    auto const maxHRes    = in.getVarInt();
    auto const xRes       = in.getFloat();
    auto const yRes       = in.getFloat();
    auto const zRes       = in.getFloat();
    auto const yawRes     = in.getFloat();
    auto const pitchRes   = in.getFloat();
    auto const camXRes    = in.getFloat();
    auto const camYRes    = in.getFloat();
    auto const camZRes    = in.getFloat();
    auto const fovRes     = in.getFloat();
    auto const hasViewRes = in.getBool();
    auto const viewXRes   = in.getFloat();
    auto const viewYRes   = in.getFloat();
    auto const viewZRes   = in.getFloat();
    auto const viewYawRes = in.getFloat();
    auto const viewPitRes = in.getFloat();
    auto       dimNameRes = in.getString(kMaxStringLength);

    if (!dimIdRes || !minHRes || !maxHRes || !xRes || !yRes || !zRes || !yawRes || !pitchRes || !camXRes || !camYRes
        || !camZRes || !fovRes || !hasViewRes || !viewXRes || !viewYRes || !viewZRes || !viewYawRes || !viewPitRes
        || !dimNameRes) {
        setError(error, "Unexpected end of stream reading SnapshotContext");
        return false;
    }

    out.dimensionId        = dimIdRes.value();
    out.dimensionMinHeight = minHRes.value();
    out.dimensionMaxHeight = maxHRes.value();
    out.x                  = xRes.value();
    out.y                  = yRes.value();
    out.z                  = zRes.value();
    out.yaw                = yawRes.value();
    out.pitch              = pitchRes.value();
    out.cameraOffsetX      = camXRes.value();
    out.cameraOffsetY      = camYRes.value();
    out.cameraOffsetZ      = camZRes.value();
    out.fov                = fovRes.value();
    out.hasView            = hasViewRes.value();
    out.viewX              = viewXRes.value();
    out.viewY              = viewYRes.value();
    out.viewZ              = viewZRes.value();
    out.viewYaw            = viewYawRes.value();
    out.viewPitch          = viewPitRes.value();
    out.dimensionName      = std::move(dimNameRes.value());
    return true;
}

void PlaybackChunkWriter::writeHeader() {
    mStream.clear();
    mStream.writeVarInt(kPlaybackMagic);

    mSnapshotSizePos = -1;
    mActionSizePos   = -1;
    mWritingAction.reset();
    mState         = State::Empty;
    mHeaderWritten = true;
}

void PlaybackChunkWriter::startSnapshot() {
    if (mState != State::Empty) {
        throw std::runtime_error("Can only start snapshot in Empty state");
    }
    if (!mHeaderWritten) {
        writeHeader();
    }
    mState = State::WritingSnapshot;

    mSnapshotSizePos = static_cast<int64_t>(mStream.getWritePointer());
    mStream.writeUnsignedInt(0);
}

void PlaybackChunkWriter::endSnapshot() {
    if (mState != State::WritingSnapshot) {
        throw std::runtime_error("Can only end snapshot in WritingSnapshot state");
    }
    if (mWritingAction.has_value()) {
        throw std::runtime_error("Cannot end snapshot while still writing an action");
    }
    if (mSnapshotSizePos < 0) {
        throw std::runtime_error("Snapshot size position was not set");
    }
    mState = State::WritingData;

    uint32_t const snapshotSize =
        static_cast<uint32_t>(mStream.getWritePointer() - static_cast<uint64_t>(mSnapshotSizePos) - 4);
    writeUnsignedIntAt(mStream, static_cast<uint64_t>(mSnapshotSizePos), snapshotSize);
}

void PlaybackChunkWriter::startAndFinishAction(action::ActionId action) {
    if (mWritingAction.has_value()) {
        throw std::runtime_error("startAndFinishAction() called while still writing an action");
    }
    if (!mHeaderWritten) {
        writeHeader();
    }

    mStream.writeByte(static_cast<uint8_t>(action));
    mStream.writeUnsignedInt(0);
    mActionSizePos = -1;
}

void PlaybackChunkWriter::startAction(action::ActionId action) {
    if (mWritingAction.has_value()) {
        throw std::runtime_error("startAction() called while still writing an action");
    }
    if (!mHeaderWritten) {
        writeHeader();
    }
    mWritingAction = action;

    mStream.writeByte(static_cast<uint8_t>(action));
    mActionSizePos = static_cast<int64_t>(mStream.getWritePointer());
    mStream.writeUnsignedInt(0);
}

void PlaybackChunkWriter::finishAction(action::ActionId action) {
    if (!mWritingAction.has_value()) {
        throw std::runtime_error("finishAction() called before startAction()");
    }
    if (*mWritingAction != action) {
        throw std::runtime_error("finishAction() called with mismatched action");
    }
    mWritingAction.reset();

    if (mActionSizePos < 0) {
        throw std::runtime_error("Action size position was not set");
    }

    uint32_t const actionSize =
        static_cast<uint32_t>(mStream.getWritePointer() - static_cast<uint64_t>(mActionSizePos) - 4);
    writeUnsignedIntAt(mStream, static_cast<uint64_t>(mActionSizePos), actionSize);
    mActionSizePos = -1;
}

void PlaybackChunkWriter::writeSnapshotContext(PlaybackSnapshotContext const& context) {
    startAction(action::ActionId::SnapshotContext);
    format::writeSnapshotContext(mStream, context);
    finishAction(action::ActionId::SnapshotContext);
}

void PlaybackChunkWriter::writeCreateLocalPlayer(std::string_view rawAddPlayerPayload) {
    startAction(action::ActionId::CreateLocalPlayer);
    mStream.write(rawAddPlayerPayload.data(), rawAddPlayerPayload.size());
    finishAction(action::ActionId::CreateLocalPlayer);
}

void PlaybackChunkWriter::writeConfigurationPacket(uint16_t packetId, std::string_view payload) {
    startAction(action::ActionId::ConfigurationPacket);
    mStream.writeVarInt(static_cast<int32_t>(packetId));
    mStream.write(payload.data(), payload.size());
    finishAction(action::ActionId::ConfigurationPacket);
}

void PlaybackChunkWriter::writeConfigurationPacket(SerializedPacket const& packet) {
    writeConfigurationPacket(packet.packetId, packet.payload);
}

void PlaybackChunkWriter::writeLevelChunkCached(int32_t cacheIndex) {
    startAction(action::ActionId::LevelChunkCached);
    mStream.writeVarInt(cacheIndex);
    finishAction(action::ActionId::LevelChunkCached);
}

void PlaybackChunkWriter::writeSubChunkCached(int32_t cacheIndex) {
    startAction(action::ActionId::SubChunkCached);
    mStream.writeVarInt(cacheIndex);
    finishAction(action::ActionId::SubChunkCached);
}

void PlaybackChunkWriter::writeGamePacket(uint16_t packetId, std::string_view payload) {
    startAction(action::ActionId::GamePacket);
    mStream.writeVarInt(static_cast<int32_t>(packetId));
    mStream.write(payload.data(), payload.size());
    finishAction(action::ActionId::GamePacket);
}

void PlaybackChunkWriter::writeGamePacket(SerializedPacket const& packet) {
    writeGamePacket(packet.packetId, packet.payload);
}

void PlaybackChunkWriter::writeMoveEntities(std::span<EntityMoveSample const> samples) {
    if (samples.empty()) {
        return;
    }
    startAction(action::ActionId::MoveEntities);
    mStream.writeVarInt(0);
    mStream.writeVarInt(static_cast<int32_t>(samples.size()));
    for (EntityMoveSample const& s : samples) {
        mStream.writeVarInt64(s.actorUniqueId);
        mStream.writeFloat(s.x);
        mStream.writeFloat(s.y);
        mStream.writeFloat(s.z);
        mStream.writeFloat(s.pitch);
        mStream.writeFloat(s.yaw);
        mStream.writeFloat(s.headYaw);
        mStream.writeFloat(s.bodyYaw);
        mStream.writeBool(s.onGround);
    }
    finishAction(action::ActionId::MoveEntities);
}

void PlaybackChunkWriter::writeLocalCameraOffset(
    float offsetX,
    float offsetY,
    float offsetZ,
    float fov,
    bool  hasView,
    float viewX,
    float viewY,
    float viewZ,
    float viewYaw,
    float viewPitch
) {
    startAction(action::ActionId::LocalCameraOffset);
    mStream.writeFloat(offsetX);
    mStream.writeFloat(offsetY);
    mStream.writeFloat(offsetZ);
    mStream.writeFloat(fov);
    mStream.writeBool(hasView);
    mStream.writeFloat(viewX);
    mStream.writeFloat(viewY);
    mStream.writeFloat(viewZ);
    mStream.writeFloat(viewYaw);
    mStream.writeFloat(viewPitch);
    finishAction(action::ActionId::LocalCameraOffset);
}

void PlaybackChunkWriter::writeNextTick() { startAndFinishAction(action::ActionId::NextTick); }

std::string PlaybackChunkWriter::popBuffer() {
    if (mWritingAction.has_value()) {
        throw std::runtime_error("popBuffer() called while still writing an action");
    }
    if (mState != State::WritingData) {
        throw std::runtime_error("Cannot save a replay chunk without a completed snapshot");
    }

    std::string data = std::move(mStream.mBuffer);
    mStream.clear();
    writeHeader();
    return data;
}

bool PlaybackChunkReader::open(std::string_view chunkBytes, std::string* error) {
    mIsOpen         = false;
    mSnapshotSize   = 0;
    mSnapshotOffset = 0;
    mActionsOffset  = 0;
    mStream.resetFromSlice(chunkBytes.data(), chunkBytes.size());

    auto const magicRes = mStream.getVarInt();
    if (!magicRes) {
        setError(error, "PlaybackChunkReader: failed to read magic number: " + magicRes.error());
        return false;
    }
    if (magicRes.value() != kPlaybackMagic) {
        setError(error, "PlaybackChunkReader: invalid magic number");
        return false;
    }

    auto const snapSizeRes = mStream.getUnsignedInt();
    if (!snapSizeRes) {
        setError(error, "PlaybackChunkReader: failed to read snapshot size: " + snapSizeRes.error());
        return false;
    }

    uint32_t const snapSize  = snapSizeRes.value();
    uint64_t const remaining = mStream.view().size() - mStream.mReadPointer;
    if (snapSize > remaining) {
        setError(error, "PlaybackChunkReader: snapshot extends beyond the replay chunk");
        return false;
    }

    mSnapshotSize        = snapSize;
    mSnapshotOffset      = mStream.mReadPointer;
    mActionsOffset       = mSnapshotOffset + static_cast<uint64_t>(mSnapshotSize);
    mStream.mReadPointer = mActionsOffset;
    mIsOpen              = true;
    return true;
}

bool PlaybackChunkReader::readSnapshotContextOnly(PlaybackSnapshotContext& outCtx) const {
    if (!mIsOpen || mSnapshotOffset >= mActionsOffset) {
        return false;
    }

    ByteBuffer snapBuf(mStream.view().substr(static_cast<std::size_t>(mSnapshotOffset), mSnapshotSize));
    auto const actionIdRes = snapBuf.getByte();
    if (!actionIdRes || actionIdRes.value() != static_cast<uint8_t>(action::ActionId::SnapshotContext)) {
        return false;
    }

    auto const dataSizeRes = snapBuf.getUnsignedInt();
    if (!dataSizeRes) {
        return false;
    }
    uint32_t const dataSize  = dataSizeRes.value();
    uint64_t const remaining = snapBuf.view().size() - snapBuf.mReadPointer;
    if (dataSize > remaining) {
        return false;
    }

    std::string_view const payload = snapBuf.view().substr(static_cast<std::size_t>(snapBuf.mReadPointer), dataSize);
    return decodeSnapshotContextPayload(payload, outCtx, nullptr);
}

bool PlaybackChunkReader::readSnapshot(IPlaybackActionSink& sink, std::string* error) {
    if (!mIsOpen) {
        setError(error, "PlaybackChunkReader: chunk is not open");
        return false;
    }

    mStream.mReadPointer = mSnapshotOffset;
    sink.onSnapshotBegin();
    while (mStream.mReadPointer < mActionsOffset) {
        if (!dispatchFrame(mActionsOffset, "snapshot", sink, nullptr, error)) {
            return false;
        }
    }
    sink.onSnapshotEnd();
    return true;
}

bool PlaybackChunkReader::readNextAction(IPlaybackActionSink& sink, bool& reachedEnd, std::string* error) {
    reachedEnd = false;
    if (!mIsOpen) {
        setError(error, "PlaybackChunkReader: chunk is not open");
        return false;
    }

    if (mStream.mReadPointer < mActionsOffset) {
        mStream.mReadPointer = mActionsOffset;
    }

    uint64_t const totalSize = mStream.view().size();
    if (mStream.mReadPointer >= totalSize) {
        reachedEnd = true;
        return true;
    }

    return dispatchFrame(totalSize, "chunk", sink, nullptr, error);
}

bool PlaybackChunkReader::readUntilNextTick(IPlaybackActionSink& sink, bool& reachedEnd, std::string* error) {
    reachedEnd = false;
    if (!mIsOpen) {
        setError(error, "PlaybackChunkReader: chunk is not open");
        return false;
    }

    if (mStream.mReadPointer < mActionsOffset) {
        mStream.mReadPointer = mActionsOffset;
    }

    uint64_t const totalSize = mStream.view().size();
    if (mStream.mReadPointer >= totalSize) {
        reachedEnd = true;
        return true;
    }

    while (mStream.mReadPointer < totalSize) {
        uint8_t actionId = 0;
        if (!dispatchFrame(totalSize, "chunk", sink, &actionId, error)) {
            return false;
        }
        if (actionId == static_cast<uint8_t>(action::ActionId::NextTick)) {
            break;
        }
    }
    return true;
}

void PlaybackChunkReader::rewindTimeline() {
    if (mIsOpen) {
        mStream.mReadPointer = mActionsOffset;
    }
}

bool PlaybackChunkReader::dispatchFrame(
    uint64_t             limitOffset,
    char const*          regionName,
    IPlaybackActionSink& sink,
    uint8_t*             outActionId,
    std::string*         error
) {
    auto const rawIdRes = mStream.getByte();
    if (!rawIdRes) {
        setError(error, std::string("PlaybackChunkReader: failed to read action id in ") + regionName);
        return false;
    }
    uint8_t const rawId = rawIdRes.value();
    if (outActionId != nullptr) {
        *outActionId = rawId;
    }

    auto const sizeRes = mStream.getUnsignedInt();
    if (!sizeRes) {
        setError(error, std::string("PlaybackChunkReader: failed to read action size in ") + regionName);
        return false;
    }
    uint32_t const dataSize = sizeRes.value();
    if (mStream.mReadPointer > limitOffset || dataSize > limitOffset - mStream.mReadPointer) {
        setError(
            error,
            std::string("PlaybackChunkReader: action ") + std::to_string(rawId) + " extends beyond replay " + regionName
        );
        return false;
    }

    std::string_view const payload  = mStream.view().substr(static_cast<std::size_t>(mStream.mReadPointer), dataSize);
    mStream.mReadPointer           += dataSize;

    switch (static_cast<action::ActionId>(rawId)) {
    case action::ActionId::NextTick: {
        if (!payload.empty()) {
            setError(error, "PlaybackChunkReader: NextTick action must have empty payload");
            return false;
        }
        sink.onNextTick();
        return true;
    }
    case action::ActionId::SnapshotContext: {
        PlaybackSnapshotContext ctx;
        if (!decodeSnapshotContextPayload(payload, ctx, error)) {
            return false;
        }
        sink.onSnapshotContext(ctx);
        return true;
    }
    case action::ActionId::CreateLocalPlayer: {
        sink.onCreateLocalPlayer(payload);
        return true;
    }
    case action::ActionId::LevelChunkCached: {
        int32_t cacheIndex = 0;
        if (!decodeCachedIndexPayload(payload, cacheIndex, "LevelChunkCached", error)) {
            return false;
        }
        sink.onLevelChunkCached(cacheIndex);
        return true;
    }
    case action::ActionId::SubChunkCached: {
        int32_t cacheIndex = 0;
        if (!decodeCachedIndexPayload(payload, cacheIndex, "SubChunkCached", error)) {
            return false;
        }
        sink.onSubChunkCached(cacheIndex);
        return true;
    }
    case action::ActionId::ConfigurationPacket: {
        uint16_t         packetId = 0;
        std::string_view packetPayload;
        if (!decodePacketPayload(payload, packetId, packetPayload, "ConfigurationPacket", error)) {
            return false;
        }
        sink.onConfigurationPacket(packetId, packetPayload);
        return true;
    }
    case action::ActionId::GamePacket: {
        uint16_t         packetId = 0;
        std::string_view packetPayload;
        if (!decodePacketPayload(payload, packetId, packetPayload, "GamePacket", error)) {
            return false;
        }
        sink.onGamePacket(packetId, packetPayload);
        return true;
    }
    case action::ActionId::MoveEntities: {
        std::vector<EntityMoveSample> samples;
        if (!decodeMoveEntitiesPayload(payload, samples, error)) {
            return false;
        }
        sink.onMoveEntities(samples);
        return true;
    }
    case action::ActionId::LocalCameraOffset: {
        float x         = 0.0f;
        float y         = 0.0f;
        float z         = 0.0f;
        float fov       = 0.0f;
        bool  hasView   = false;
        float viewX     = 0.0f;
        float viewY     = 0.0f;
        float viewZ     = 0.0f;
        float viewYaw   = 0.0f;
        float viewPitch = 0.0f;
        if (!decodeLocalCameraOffsetPayload(
                payload,
                x,
                y,
                z,
                fov,
                hasView,
                viewX,
                viewY,
                viewZ,
                viewYaw,
                viewPitch,
                error
            )) {
            return false;
        }
        sink.onLocalCameraOffset(x, y, z, fov);
        sink.onLocalCameraPose(x, y, z, fov, hasView, viewX, viewY, viewZ, viewYaw, viewPitch);
        return true;
    }
    default:
        sink.onUnknownAction(rawId, payload);
        return true;
    }
}

} // namespace playback::core::format
