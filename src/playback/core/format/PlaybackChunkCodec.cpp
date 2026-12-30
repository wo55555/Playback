#include "playback/core/format/PlaybackChunkCodec.h"

#include "playback/core/model/PacketIds.h"

#include <algorithm>
#include <format>
#include <iterator>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace playback::core::format {

namespace detail {
uint32_t checkedChunkPayloadLength(uint64_t begin, uint64_t end) {
    if (end < begin || end - begin > std::numeric_limits<uint32_t>::max()) {
        throw std::overflow_error("Chunk payload length is outside uint32_t range");
    }
    return static_cast<uint32_t>(end - begin);
}
} // namespace detail

namespace {

void setError(std::string* error, std::string message) {
    if (error != nullptr) {
        *error = std::move(message);
    }
}

template <typename Fn>
bool scanRegionFrames(std::string_view regionBytes, core::action::ChunkActionTable const& actionTable, Fn&& onFrame) {
    ByteBuffer buf(regionBytes);
    while (buf.mReadPointer < buf.view().size()) {
        auto const localIdRes = buf.getUnsignedVarInt();
        if (!localIdRes || !actionTable.contains(localIdRes.value())) {
            return false;
        }
        auto const sizeRes = buf.getUnsignedInt();
        if (!sizeRes) {
            return false;
        }
        uint32_t const dataSize  = sizeRes.value();
        uint64_t const remaining = buf.view().size() - buf.mReadPointer;
        if (dataSize > remaining) {
            return false;
        }
        std::string_view const payload  = buf.view().substr(static_cast<std::size_t>(buf.mReadPointer), dataSize);
        buf.mReadPointer               += dataSize;
        onFrame(actionTable.nameAt(localIdRes.value()), payload);
    }
    return true;
}

void backfillPayloadLength(ByteBuffer& buffer, uint64_t pos) {
    uint32_t const value    = detail::checkedChunkPayloadLength(pos + sizeof(uint32_t), buffer.getWritePointer());
    uint8_t const  bytes[4] = {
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
        setError(error, std::format("PlaybackChunkReader: {}: {}", name, indexRes.error()));
        return false;
    }
    if (buf.mReadPointer != buf.view().size()) {
        setError(error, std::format("PlaybackChunkReader: {} action was not fully read", name));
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
        setError(error, std::format("PlaybackChunkReader: {}: {}", name, idRes.error()));
        return false;
    }
    int32_t const rawId = idRes.value();
    if (rawId < 0 || rawId > 0xFFFF) {
        setError(error, std::format("PlaybackChunkReader: {} packetId out of range: {}", name, rawId));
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
        setError(error, std::format("PlaybackChunkReader: MoveEntities: {}", markerRes.error()));
        return false;
    }

    int32_t const markerOrCount = markerRes.value();
    if (markerOrCount == 0) {
        auto const countRes = buf.getVarInt();
        if (!countRes) {
            setError(error, std::format("PlaybackChunkReader: MoveEntities count: {}", countRes.error()));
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

bool decodeLocalViewSamplesPayload(
    std::string_view              payload,
    std::vector<LocalViewSample>& outSamples,
    std::string*                  error
) {
    outSamples.clear();
    constexpr int32_t kMaxLocalViewSamples = 1024;
    ByteBuffer        buf(payload);
    auto const        countRes = buf.getVarInt();
    if (!countRes) {
        setError(error, std::format("PlaybackChunkReader: LocalViewSamples: {}", countRes.error()));
        return false;
    }
    int32_t const count = countRes.value();
    if (count < 0 || count > kMaxLocalViewSamples) {
        setError(error, std::format("PlaybackChunkReader: LocalViewSamples count out of range: {}", count));
        return false;
    }
    uint64_t const remaining = buf.view().size() - buf.mReadPointer;
    if (static_cast<uint64_t>(count) * 12ull > remaining) {
        setError(error, "PlaybackChunkReader: truncated LocalViewSamples action");
        return false;
    }
    outSamples.reserve(static_cast<std::size_t>(count));
    for (int32_t index = 0; index < count; ++index) {
        auto const fractionRes = buf.getFloat();
        auto const pitchRes    = buf.getFloat();
        auto const yawRes      = buf.getFloat();
        if (!fractionRes || !pitchRes || !yawRes) {
            setError(error, "PlaybackChunkReader: truncated LocalViewSamples entry");
            return false;
        }
        outSamples.push_back(
            LocalViewSample{
                .fraction = fractionRes.value(),
                .pitch    = pitchRes.value(),
                .yaw      = yawRes.value(),
            }
        );
    }
    if (buf.mReadPointer != buf.view().size()) {
        setError(error, "PlaybackChunkReader: LocalViewSamples action was not fully read");
        return false;
    }
    return true;
}

bool decodeMemorySoundPayload(std::string_view payload, MemorySoundRecord& outRecord, std::string* error) {
    ByteBuffer buf(payload);
    auto const hashRes   = buf.getUnsignedInt64();
    auto       nameRes   = buf.getString(kMaxStringLength);
    auto const is3DRes   = buf.getBool();
    auto const minDRes   = buf.getFloat();
    auto const maxDRes   = buf.getFloat();
    auto const volRes    = buf.getFloat();
    auto const pitchRes  = buf.getFloat();
    auto const legacyRes = buf.getBool();
    auto const ttsRes    = buf.getBool();
    if (!hashRes || !nameRes || !is3DRes || !minDRes || !maxDRes || !volRes || !pitchRes || !legacyRes || !ttsRes) {
        setError(error, "PlaybackChunkReader: truncated MemorySound action");
        return false;
    }
    if (buf.mReadPointer != buf.view().size()) {
        setError(error, "PlaybackChunkReader: MemorySound action was not fully read");
        return false;
    }
    outRecord = MemorySoundRecord{
        .soundName            = std::move(nameRes.value()),
        .contentHash          = hashRes.value(),
        .is3D                 = is3DRes.value(),
        .minDistance          = minDRes.value(),
        .maxDistance          = maxDRes.value(),
        .volume               = volRes.value(),
        .pitch                = pitchRes.value(),
        .useLegacyMaxDistance = legacyRes.value(),
        .isTTS                = ttsRes.value(),
    };
    return true;
}

ChunkDecodeContext* requireDecodeContext(core::action::IActionContext& ctx) {
    auto* decodeCtx = dynamic_cast<ChunkDecodeContext*>(&ctx);
    if (decodeCtx == nullptr) {
        ctx.fail("Chunk decoder requires a ChunkDecodeContext");
    }
    return decodeCtx;
}

std::string_view consumePayload(ByteBuffer& data) noexcept {
    auto const             offset = static_cast<std::size_t>(data.mReadPointer);
    std::string_view const view   = data.view();
    data.mReadPointer             = view.size();
    if (offset >= view.size()) {
        return {};
    }
    return view.substr(offset);
}

class NextTickDecoderHandler final : public core::action::IActionHandler {
public:
    [[nodiscard]] std::string_view name() const noexcept override { return core::action::ActionNames::NextTick; }

    void handle(core::action::IActionContext& ctx, ByteBuffer& data) override {
        auto* decodeCtx = requireDecodeContext(ctx);
        if (decodeCtx == nullptr) {
            return;
        }
        if (!consumePayload(data).empty()) {
            decodeCtx->fail("PlaybackChunkReader: NextTick action must have empty payload");
            return;
        }
        decodeCtx->sink().onNextTick();
    }
};

class SnapshotContextDecoderHandler final : public core::action::IActionHandler {
public:
    [[nodiscard]] std::string_view name() const noexcept override { return core::action::ActionNames::SnapshotContext; }

    void handle(core::action::IActionContext& ctx, ByteBuffer& data) override {
        auto* decodeCtx = requireDecodeContext(ctx);
        if (decodeCtx == nullptr) {
            return;
        }
        PlaybackSnapshotContext snapshotCtx;
        std::string             error;
        if (!decodeSnapshotContextPayload(consumePayload(data), snapshotCtx, &error)) {
            decodeCtx->fail(std::move(error));
            return;
        }
        decodeCtx->sink().onSnapshotContext(snapshotCtx);
    }
};

class CreateLocalPlayerDecoderHandler final : public core::action::IActionHandler {
public:
    [[nodiscard]] std::string_view name() const noexcept override {
        return core::action::ActionNames::CreateLocalPlayer;
    }

    void handle(core::action::IActionContext& ctx, ByteBuffer& data) override {
        auto* decodeCtx = requireDecodeContext(ctx);
        if (decodeCtx == nullptr) {
            return;
        }
        decodeCtx->sink().onCreateLocalPlayer(consumePayload(data));
    }
};

class CachedIndexDecoderHandler final : public core::action::IActionHandler {
public:
    using Callback = void (IPlaybackActionSink::*)(int32_t);

    CachedIndexDecoderHandler(std::string_view actionName, char const* label, Callback callback)
    : mActionName(actionName),
      mLabel(label),
      mCallback(callback) {}

    [[nodiscard]] std::string_view name() const noexcept override { return mActionName; }

    void handle(core::action::IActionContext& ctx, ByteBuffer& data) override {
        auto* decodeCtx = requireDecodeContext(ctx);
        if (decodeCtx == nullptr) {
            return;
        }
        int32_t     cacheIndex = 0;
        std::string error;
        if (!decodeCachedIndexPayload(consumePayload(data), cacheIndex, mLabel, &error)) {
            decodeCtx->fail(std::move(error));
            return;
        }
        (decodeCtx->sink().*mCallback)(cacheIndex);
    }

private:
    std::string_view mActionName;
    char const*      mLabel;
    Callback         mCallback;
};

class PacketDecoderHandler final : public core::action::IActionHandler {
public:
    using Callback = void (IPlaybackActionSink::*)(uint16_t, std::string_view);

    PacketDecoderHandler(std::string_view actionName, char const* label, Callback callback)
    : mActionName(actionName),
      mLabel(label),
      mCallback(callback) {}

    [[nodiscard]] std::string_view name() const noexcept override { return mActionName; }

    void handle(core::action::IActionContext& ctx, ByteBuffer& data) override {
        auto* decodeCtx = requireDecodeContext(ctx);
        if (decodeCtx == nullptr) {
            return;
        }
        uint16_t         packetId = 0;
        std::string_view packetPayload;
        std::string      error;
        if (!decodePacketPayload(consumePayload(data), packetId, packetPayload, mLabel, &error)) {
            decodeCtx->fail(std::move(error));
            return;
        }
        (decodeCtx->sink().*mCallback)(packetId, packetPayload);
    }

private:
    std::string_view mActionName;
    char const*      mLabel;
    Callback         mCallback;
};

class MoveEntitiesDecoderHandler final : public core::action::IActionHandler {
public:
    [[nodiscard]] std::string_view name() const noexcept override { return core::action::ActionNames::MoveEntities; }

    void handle(core::action::IActionContext& ctx, ByteBuffer& data) override {
        auto* decodeCtx = requireDecodeContext(ctx);
        if (decodeCtx == nullptr) {
            return;
        }
        std::vector<EntityMoveSample> samples;
        std::string                   error;
        if (!decodeMoveEntitiesPayload(consumePayload(data), samples, &error)) {
            decodeCtx->fail(std::move(error));
            return;
        }
        decodeCtx->sink().onMoveEntities(samples);
    }
};

class LocalCameraOffsetDecoderHandler final : public core::action::IActionHandler {
public:
    [[nodiscard]] std::string_view name() const noexcept override {
        return core::action::ActionNames::LocalCameraOffset;
    }

    void handle(core::action::IActionContext& ctx, ByteBuffer& data) override {
        auto* decodeCtx = requireDecodeContext(ctx);
        if (decodeCtx == nullptr) {
            return;
        }
        float       x         = 0.0f;
        float       y         = 0.0f;
        float       z         = 0.0f;
        float       fov       = 0.0f;
        bool        hasView   = false;
        float       viewX     = 0.0f;
        float       viewY     = 0.0f;
        float       viewZ     = 0.0f;
        float       viewYaw   = 0.0f;
        float       viewPitch = 0.0f;
        std::string error;
        if (!decodeLocalCameraOffsetPayload(
                consumePayload(data),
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
                &error
            )) {
            decodeCtx->fail(std::move(error));
            return;
        }
        decodeCtx->sink().onLocalCameraPose(x, y, z, fov, hasView, viewX, viewY, viewZ, viewYaw, viewPitch);
    }
};

class LocalViewSamplesDecoderHandler final : public core::action::IActionHandler {
public:
    [[nodiscard]] std::string_view name() const noexcept override {
        return core::action::ActionNames::LocalViewSamples;
    }

    void handle(core::action::IActionContext& ctx, ByteBuffer& data) override {
        auto* decodeCtx = requireDecodeContext(ctx);
        if (decodeCtx == nullptr) {
            return;
        }
        std::vector<LocalViewSample> samples;
        std::string                  error;
        if (!decodeLocalViewSamplesPayload(consumePayload(data), samples, &error)) {
            decodeCtx->fail(std::move(error));
            return;
        }
        decodeCtx->sink().onLocalViewSamples(samples);
    }
};

class MemorySoundDecoderHandler final : public core::action::IActionHandler {
public:
    [[nodiscard]] std::string_view name() const noexcept override { return core::action::ActionNames::MemorySound; }

    void handle(core::action::IActionContext& ctx, ByteBuffer& data) override {
        auto* decodeCtx = requireDecodeContext(ctx);
        if (decodeCtx == nullptr) {
            return;
        }
        MemorySoundRecord record;
        std::string       error;
        if (!decodeMemorySoundPayload(consumePayload(data), record, &error)) {
            decodeCtx->fail(std::move(error));
            return;
        }
        decodeCtx->sink().onMemorySound(record);
    }
};

class ModChannelDictDecoderHandler final : public core::action::IActionHandler {
public:
    [[nodiscard]] std::string_view name() const noexcept override { return core::action::ActionNames::ModChannelDict; }

    void handle(core::action::IActionContext& ctx, ByteBuffer& data) override {
        auto* decodeCtx = requireDecodeContext(ctx);
        if (decodeCtx == nullptr) {
            return;
        }
        ByteBuffer buf(consumePayload(data));
        auto const entries = readModChannelDict(buf);
        if (!entries || buf.mReadPointer != buf.view().size()) {
            decodeCtx->fail("PlaybackChunkReader: invalid ModChannelDict action");
            return;
        }
        decodeCtx->sink().onModChannelDict(*entries);
    }
};

class ModStateBaselineDecoderHandler final : public core::action::IActionHandler {
public:
    [[nodiscard]] std::string_view name() const noexcept override {
        return core::action::ActionNames::ModStateBaseline;
    }

    void handle(core::action::IActionContext& ctx, ByteBuffer& data) override {
        auto* decodeCtx = requireDecodeContext(ctx);
        if (decodeCtx == nullptr) {
            return;
        }
        ByteBuffer buf(consumePayload(data));
        auto const entries = readModStateBaseline(buf);
        if (!entries || buf.mReadPointer != buf.view().size()) {
            decodeCtx->fail("PlaybackChunkReader: invalid ModStateBaseline action");
            return;
        }
        decodeCtx->sink().onModStateBaseline(*entries);
    }
};

class ModDataDecoderHandler final : public core::action::IActionHandler {
public:
    [[nodiscard]] std::string_view name() const noexcept override { return core::action::ActionNames::ModData; }

    void handle(core::action::IActionContext& ctx, ByteBuffer& data) override {
        auto* decodeCtx = requireDecodeContext(ctx);
        if (decodeCtx == nullptr) {
            return;
        }
        ByteBuffer buf(consumePayload(data));
        auto const entry = readModData(buf);
        if (!entry || buf.mReadPointer != buf.view().size()) {
            decodeCtx->fail("PlaybackChunkReader: invalid ModData action");
            return;
        }
        decodeCtx->sink().onModData(*entry);
    }
};

class PersistentBlockUpdateDecoderHandler final : public core::action::IActionHandler {
public:
    [[nodiscard]] std::string_view name() const noexcept override {
        return core::action::ActionNames::PersistentBlockUpdate;
    }

    void handle(core::action::IActionContext& ctx, ByteBuffer& data) override {
        auto* decodeCtx = requireDecodeContext(ctx);
        if (decodeCtx == nullptr) {
            return;
        }
        ByteBuffer buf(consumePayload(data));
        auto const updates = readPersistentBlockUpdates(buf);
        if (!updates || buf.mReadPointer != buf.view().size()) {
            decodeCtx->fail("PlaybackChunkReader: invalid PersistentBlockUpdate action");
            return;
        }
        decodeCtx->sink().onPersistentBlockUpdates(*updates);
    }
};

class PersistentItemUpdateDecoderHandler final : public core::action::IActionHandler {
public:
    [[nodiscard]] std::string_view name() const noexcept override {
        return core::action::ActionNames::PersistentItemUpdate;
    }

    void handle(core::action::IActionContext& ctx, ByteBuffer& data) override {
        auto* decodeCtx = requireDecodeContext(ctx);
        if (decodeCtx == nullptr) {
            return;
        }
        ByteBuffer buf(consumePayload(data));
        auto const updates = readPersistentItemUpdates(buf);
        if (!updates || buf.mReadPointer != buf.view().size()) {
            decodeCtx->fail("PlaybackChunkReader: invalid PersistentItemUpdate action");
            return;
        }
        for (PersistentItemUpdateEntry const& entry : updates->entries) {
            decodeCtx->sink().onPersistentItemUpdate(entry);
        }
    }
};

void registerChunkActionDecoders(PlaybackChunkReader::ActionRegistry& registry) {
    (void)registry.registerHandler(std::make_unique<NextTickDecoderHandler>());
    (void)registry.registerHandler(std::make_unique<SnapshotContextDecoderHandler>());
    (void)registry.registerHandler(std::make_unique<CreateLocalPlayerDecoderHandler>());
    (void)registry.registerHandler(
        std::make_unique<CachedIndexDecoderHandler>(
            core::action::ActionNames::LevelChunkCached,
            "LevelChunkCached",
            &IPlaybackActionSink::onLevelChunkCached
        )
    );
    (void)registry.registerHandler(
        std::make_unique<CachedIndexDecoderHandler>(
            core::action::ActionNames::SubChunkCached,
            "SubChunkCached",
            &IPlaybackActionSink::onSubChunkCached
        )
    );
    (void)registry.registerHandler(
        std::make_unique<PacketDecoderHandler>(
            core::action::ActionNames::ConfigurationPacket,
            "ConfigurationPacket",
            &IPlaybackActionSink::onConfigurationPacket
        )
    );
    (void)registry.registerHandler(
        std::make_unique<PacketDecoderHandler>(
            core::action::ActionNames::GamePacket,
            "GamePacket",
            &IPlaybackActionSink::onGamePacket
        )
    );
    (void)registry.registerHandler(std::make_unique<MoveEntitiesDecoderHandler>());
    (void)registry.registerHandler(std::make_unique<LocalCameraOffsetDecoderHandler>());
    (void)registry.registerHandler(std::make_unique<LocalViewSamplesDecoderHandler>());
    (void)registry.registerHandler(std::make_unique<MemorySoundDecoderHandler>());
    (void)registry.registerHandler(std::make_unique<ModChannelDictDecoderHandler>());
    (void)registry.registerHandler(std::make_unique<ModStateBaselineDecoderHandler>());
    (void)registry.registerHandler(std::make_unique<ModDataDecoderHandler>());
    (void)registry.registerHandler(
        std::make_unique<CachedIndexDecoderHandler>(
            core::action::ActionNames::PersistentChunkCached,
            "PersistentChunkCached",
            &IPlaybackActionSink::onPersistentChunkCached
        )
    );
    (void)registry.registerHandler(std::make_unique<PersistentBlockUpdateDecoderHandler>());
    (void)registry.registerHandler(std::make_unique<PersistentItemUpdateDecoderHandler>());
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
    if (context.degradedDimensionRange) {
        out.writeBool(true);
    }
}

bool readSnapshotContext(ByteBuffer& in, PlaybackSnapshotContext& out, std::string* error) {
    out.degradedDimensionRange = false;
    auto const versionRes      = in.getVarInt();
    if (!versionRes) {
        setError(error, versionRes.error());
        return false;
    }
    if (versionRes.value() != PlaybackSnapshotContext::FormatVersion) {
        setError(error, std::format("Unsupported replay snapshot context version: {}", versionRes.value()));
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
    if (in.mReadPointer != in.view().size()) {
        auto const degradedRes = in.getBool();
        if (!degradedRes) {
            setError(error, degradedRes.error());
            return false;
        }
        out.degradedDimensionRange = degradedRes.value();
    }
    return true;
}

void PlaybackChunkWriter::writeHeader() {
    mStream.clear();
    mActionTable.clear();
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
    backfillPayloadLength(mStream, static_cast<uint64_t>(mSnapshotSizePos));
    mState = State::WritingData;
}

void PlaybackChunkWriter::startAndFinishAction(std::string_view actionName) {
    if (actionName.empty()) {
        throw std::invalid_argument("startAndFinishAction() called with empty action name");
    }
    if (mWritingAction.has_value()) {
        throw std::runtime_error("startAndFinishAction() called while still writing an action");
    }
    if (!mHeaderWritten) {
        writeHeader();
    }

    uint32_t const localId = mActionTable.intern(actionName);
    mStream.writeUnsignedVarInt(localId);
    mStream.writeUnsignedInt(0);
    mActionSizePos = -1;
}

void PlaybackChunkWriter::startAction(std::string_view actionName) {
    if (actionName.empty()) {
        throw std::invalid_argument("startAction() called with empty action name");
    }
    if (mWritingAction.has_value()) {
        throw std::runtime_error("startAction() called while still writing an action");
    }
    if (!mHeaderWritten) {
        writeHeader();
    }

    uint32_t const localId = mActionTable.intern(actionName);
    mWritingAction         = std::string(actionName);

    mStream.writeUnsignedVarInt(localId);
    mActionSizePos = static_cast<int64_t>(mStream.getWritePointer());
    mStream.writeUnsignedInt(0);
}

void PlaybackChunkWriter::finishAction(std::string_view actionName) {
    if (!mWritingAction.has_value()) {
        throw std::runtime_error("finishAction() called before startAction()");
    }
    if (*mWritingAction != actionName) {
        throw std::runtime_error("finishAction() called with mismatched action");
    }
    if (mActionSizePos < 0) {
        throw std::runtime_error("Action size position was not set");
    }

    backfillPayloadLength(mStream, static_cast<uint64_t>(mActionSizePos));
    mWritingAction.reset();
    mActionSizePos = -1;
}

void PlaybackChunkWriter::writeSnapshotContext(PlaybackSnapshotContext const& context) {
    startAction(core::action::ActionNames::SnapshotContext);
    format::writeSnapshotContext(mStream, context);
    finishAction(core::action::ActionNames::SnapshotContext);
}

void PlaybackChunkWriter::writeCreateLocalPlayer(std::string_view rawAddPlayerPayload) {
    startAction(core::action::ActionNames::CreateLocalPlayer);
    mStream.write(rawAddPlayerPayload.data(), rawAddPlayerPayload.size());
    finishAction(core::action::ActionNames::CreateLocalPlayer);
}

void PlaybackChunkWriter::writeConfigurationPacket(uint16_t packetId, std::string_view payload) {
    startAction(core::action::ActionNames::ConfigurationPacket);
    mStream.writeVarInt(static_cast<int32_t>(packetId));
    mStream.write(payload.data(), payload.size());
    finishAction(core::action::ActionNames::ConfigurationPacket);
}

void PlaybackChunkWriter::writeConfigurationPacket(SerializedPacket const& packet) {
    writeConfigurationPacket(packet.packetId, packet.payload);
}

void PlaybackChunkWriter::writeLevelChunkCached(int32_t cacheIndex) {
    startAction(core::action::ActionNames::LevelChunkCached);
    mStream.writeVarInt(cacheIndex);
    finishAction(core::action::ActionNames::LevelChunkCached);
}

void PlaybackChunkWriter::writeSubChunkCached(int32_t cacheIndex) {
    startAction(core::action::ActionNames::SubChunkCached);
    mStream.writeVarInt(cacheIndex);
    finishAction(core::action::ActionNames::SubChunkCached);
}

void PlaybackChunkWriter::writeGamePacket(uint16_t packetId, std::string_view payload) {
    startAction(core::action::ActionNames::GamePacket);
    mStream.writeVarInt(static_cast<int32_t>(packetId));
    mStream.write(payload.data(), payload.size());
    finishAction(core::action::ActionNames::GamePacket);
}

void PlaybackChunkWriter::writeGamePacket(SerializedPacket const& packet) {
    writeGamePacket(packet.packetId, packet.payload);
}

void PlaybackChunkWriter::writeMoveEntities(std::span<EntityMoveSample const> samples) {
    if (samples.empty()) {
        return;
    }
    startAction(core::action::ActionNames::MoveEntities);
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
    finishAction(core::action::ActionNames::MoveEntities);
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
    startAction(core::action::ActionNames::LocalCameraOffset);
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
    finishAction(core::action::ActionNames::LocalCameraOffset);
}

void PlaybackChunkWriter::writeNextTick() { startAndFinishAction(core::action::ActionNames::NextTick); }

std::string PlaybackChunkWriter::popBuffer() {
    if (mWritingAction.has_value()) {
        throw std::runtime_error("popBuffer() called while still writing an action");
    }
    if (mState != State::WritingData) {
        throw std::runtime_error("Cannot save a replay chunk without a completed snapshot");
    }

    ByteBuffer header;
    header.writeVarInt(kPlaybackMagic);
    auto const& actionNames = mActionTable.names();
    header.writeUnsignedVarInt(static_cast<uint32_t>(actionNames.size()));
    for (std::string const& actionName : actionNames) {
        header.writeString(actionName);
    }

    std::string chunkData;
    chunkData.reserve(header.mBuffer.size() + mStream.mBuffer.size());
    chunkData.append(header.mBuffer);
    chunkData.append(mStream.mBuffer);

    writeHeader();
    return chunkData;
}

PlaybackChunkReader::PlaybackChunkReader() { registerChunkActionDecoders(mActionRegistry); }

void PlaybackChunkReader::setUnknownFramePolicy(UnknownFramePolicy policy) noexcept { mUnknownFramePolicy = policy; }

UnknownFramePolicy PlaybackChunkReader::unknownFramePolicy() const noexcept { return mUnknownFramePolicy; }

uint32_t PlaybackChunkReader::droppedUnknownFrames() const noexcept { return mDroppedUnknownFrames; }

uint32_t PlaybackChunkReader::takeDroppedUnknownFrames() noexcept {
    uint32_t const count  = mDroppedUnknownFrames;
    mDroppedUnknownFrames = 0;
    return count;
}

bool PlaybackChunkReader::open(std::string_view chunkBytes, std::string* error) {
    mIsOpen               = false;
    mSnapshotSize         = 0;
    mSnapshotOffset       = 0;
    mActionsOffset        = 0;
    mDroppedUnknownFrames = 0;
    mNextTickLocalId.reset();
    mActionTable.clear();
    mBoundActions.clear();
    mStream.resetFromSlice(chunkBytes.data(), chunkBytes.size());

    auto const magicRes = mStream.getVarInt();
    if (!magicRes) {
        setError(error, std::format("PlaybackChunkReader: failed to read magic number: {}", magicRes.error()));
        return false;
    }
    if (magicRes.value() != kPlaybackMagic) {
        setError(error, "PlaybackChunkReader: invalid magic number");
        return false;
    }

    auto const actionCountRes = mStream.getUnsignedVarInt();
    if (!actionCountRes) {
        setError(
            error,
            std::format("PlaybackChunkReader: failed to read action table count: {}", actionCountRes.error())
        );
        return false;
    }
    uint32_t const actionCount = actionCountRes.value();
    if (actionCount > kMaxChunkActionNames) {
        setError(error, "PlaybackChunkReader: action table count exceeds limit");
        return false;
    }

    std::vector<std::string> actionNames;
    actionNames.reserve(actionCount);
    for (uint32_t index = 0; index < actionCount; ++index) {
        auto nameRes = mStream.getString(kMaxActionNameLength);
        if (!nameRes) {
            setError(error, std::format("PlaybackChunkReader: failed to read action name: {}", nameRes.error()));
            return false;
        }
        actionNames.push_back(std::move(nameRes.value()));
    }
    if (!mActionTable.reset(std::move(actionNames), error)) {
        return false;
    }
    mBoundActions = mActionRegistry.bindTable(mActionTable.names());

    auto const& tableNames = mActionTable.names();
    for (uint32_t index = 0; index < tableNames.size(); ++index) {
        if (tableNames[index] == core::action::ActionNames::NextTick) {
            mNextTickLocalId = index;
            break;
        }
    }

    auto const snapSizeRes = mStream.getUnsignedInt();
    if (!snapSizeRes) {
        setError(error, std::format("PlaybackChunkReader: failed to read snapshot size: {}", snapSizeRes.error()));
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
    auto const localIdRes = snapBuf.getUnsignedVarInt();
    if (!localIdRes || mActionTable.nameAt(localIdRes.value()) != core::action::ActionNames::SnapshotContext) {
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

std::vector<SerializedPacket>
PlaybackChunkReader::readConfigurationPackets(std::optional<uint16_t> filterPacketId) const {
    std::vector<SerializedPacket> packets;
    if (!mIsOpen || mSnapshotOffset >= mActionsOffset) {
        return packets;
    }

    std::string_view const snapshotBytes =
        mStream.view().substr(static_cast<std::size_t>(mSnapshotOffset), mSnapshotSize);
    bool const ok =
        scanRegionFrames(snapshotBytes, mActionTable, [&](std::string_view actionName, std::string_view payload) {
            if (actionName != core::action::ActionNames::ConfigurationPacket) {
                return;
            }
            uint16_t         packetId = 0;
            std::string_view packetPayload;
            if (decodePacketPayload(payload, packetId, packetPayload, "ConfigurationPacket", nullptr)
                && (!filterPacketId.has_value() || packetId == *filterPacketId)) {
                packets.push_back(SerializedPacket{packetId, std::string(packetPayload)});
            }
        });
    if (!ok) {
        packets.clear();
    }
    return packets;
}

std::vector<ModChannelDictEntry>
PlaybackChunkReader::readSnapshotModChannelDict(std::vector<ModDataEntry>* outBaselines) const {
    std::vector<ModChannelDictEntry> entries;
    if (outBaselines) outBaselines->clear();
    if (!mIsOpen || mSnapshotOffset >= mActionsOffset) {
        return entries;
    }

    std::string_view const snapshotBytes =
        mStream.view().substr(static_cast<std::size_t>(mSnapshotOffset), mSnapshotSize);
    bool const ok =
        scanRegionFrames(snapshotBytes, mActionTable, [&](std::string_view actionName, std::string_view payload) {
            auto append = [&](auto decode, auto& dest) {
                ByteBuffer buf(payload);
                if (auto decoded = decode(buf); decoded && buf.mReadPointer == buf.view().size()) {
                    dest.insert(
                        dest.end(),
                        std::make_move_iterator(decoded->begin()),
                        std::make_move_iterator(decoded->end())
                    );
                }
            };
            if (actionName == core::action::ActionNames::ModChannelDict) {
                append(readModChannelDict, entries);
            } else if (outBaselines && actionName == core::action::ActionNames::ModStateBaseline) {
                append(readModStateBaseline, *outBaselines);
            }
        });
    if (!ok) {
        entries.clear();
        if (outBaselines) outBaselines->clear();
    }
    return entries;
}

std::vector<int> PlaybackChunkReader::readDimensionTransitionTickOffsets() const {
    std::vector<int> transitionTicks;
    uint64_t const   totalSize = mStream.view().size();
    if (!mIsOpen || mActionsOffset >= totalSize) {
        return transitionTicks;
    }

    int                    currentTick   = 0;
    std::string_view const timelineBytes = mStream.view().substr(static_cast<std::size_t>(mActionsOffset));
    bool const             ok =
        scanRegionFrames(timelineBytes, mActionTable, [&](std::string_view actionName, std::string_view payload) {
            if (actionName == core::action::ActionNames::NextTick) {
                ++currentTick;
                return;
            }
            if (actionName == core::action::ActionNames::GamePacket) {
                uint16_t         packetId = 0;
                std::string_view packetPayload;
                if (decodePacketPayload(payload, packetId, packetPayload, "GamePacket", nullptr)
                    && packetId == core::protocol::PacketIds::ChangeDimension) {
                    transitionTicks.emplace_back(currentTick);
                }
            }
        });
    if (!ok) {
        transitionTicks.clear();
    }
    return transitionTicks;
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

bool PlaybackChunkReader::hasRemainingActions() const noexcept {
    return mIsOpen && std::max(mStream.mReadPointer, mActionsOffset) < mStream.view().size();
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
    if (!hasRemainingActions()) {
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
        uint32_t localActionId = 0;
        if (!dispatchFrame(totalSize, "chunk", sink, &localActionId, error)) {
            return false;
        }
        if (mNextTickLocalId.has_value() && localActionId == *mNextTickLocalId) {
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
    uint32_t*            outLocalActionId,
    std::string*         error
) {
    auto const localIdRes = mStream.getUnsignedVarInt();
    if (!localIdRes) {
        setError(error, std::format("PlaybackChunkReader: failed to read action id in {}", regionName));
        return false;
    }
    uint32_t const localId = localIdRes.value();
    if (!mActionTable.contains(localId)) {
        setError(error, std::format("PlaybackChunkReader: action local id {} out of range in {}", localId, regionName));
        return false;
    }
    if (outLocalActionId != nullptr) {
        *outLocalActionId = localId;
    }

    auto const sizeRes = mStream.getUnsignedInt();
    if (!sizeRes) {
        setError(error, std::format("PlaybackChunkReader: failed to read action size in {}", regionName));
        return false;
    }
    uint32_t const dataSize = sizeRes.value();
    if (mStream.mReadPointer > limitOffset || dataSize > limitOffset - mStream.mReadPointer) {
        setError(
            error,
            std::format(
                "PlaybackChunkReader: action '{}' extends beyond replay {}",
                mActionTable.nameAt(localId),
                regionName
            )
        );
        return false;
    }

    std::string_view payload  = mStream.view().substr(static_cast<std::size_t>(mStream.mReadPointer), dataSize);
    mStream.mReadPointer     += dataSize;

    ByteBuffer         payloadBuffer(payload);
    ChunkDecodeContext decodeCtx(sink, error);
    if (!mBoundActions.tryDispatch(localId, decodeCtx, payloadBuffer)) {
        if (mUnknownFramePolicy == UnknownFramePolicy::StrictError) {
            setError(
                error,
                std::format("PlaybackChunkReader: unknown action '{}' in {}", mActionTable.nameAt(localId), regionName)
            );
            return false;
        }
        ++mDroppedUnknownFrames;
        sink.onUnknownAction(mActionTable.nameAt(localId), payload);
        return true;
    }
    return !decodeCtx.failed();
}

} // namespace playback::core::format
