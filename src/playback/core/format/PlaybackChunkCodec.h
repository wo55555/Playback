#pragma once

#include "playback/action/Action.h"
#include "playback/core/format/ByteBuffer.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace playback::core::format {

inline constexpr int32_t     kPlaybackMagic  = 0x4C4C5042; // "LLPB"
inline constexpr std::size_t kChunkCacheSize = 2000;

class PlaybackBuffer : public ByteBuffer {
public:
    using ByteBuffer::ByteBuffer;

    void resetFromSlice(char const* data, std::size_t size) {
        clear();
        if (data != nullptr && size > 0) {
            mBuffer.assign(data, size);
        }
        mView        = mBuffer;
        mReadPointer = 0;
    }
};

struct PlaybackSnapshotContext {
    static constexpr int32_t FormatVersion = 1;

    int32_t     dimensionId{};
    int32_t     dimensionMinHeight{};
    int32_t     dimensionMaxHeight{};
    float       x{};
    float       y{};
    float       z{};
    float       yaw{};
    float       pitch{};
    float       cameraOffsetX{};
    float       cameraOffsetY{};
    float       cameraOffsetZ{};
    float       fov{};
    bool        hasView{};
    float       viewX{};
    float       viewY{};
    float       viewZ{};
    float       viewYaw{};
    float       viewPitch{};
    std::string dimensionName;

    bool operator==(PlaybackSnapshotContext const&) const = default;
};

struct SerializedPacket {
    uint16_t    packetId{};
    std::string payload;

    bool operator==(SerializedPacket const&) const = default;
};

struct EntityMoveSample {
    int64_t actorUniqueId{};
    float   x{};
    float   y{};
    float   z{};
    float   pitch{};
    float   yaw{};
    float   headYaw{};
    float   bodyYaw{};
    bool    onGround{false};
    bool    isPlayer{false};

    bool operator==(EntityMoveSample const&) const = default;
};

void               writeSnapshotContext(ByteBuffer& out, PlaybackSnapshotContext const& context);
[[nodiscard]] bool readSnapshotContext(ByteBuffer& in, PlaybackSnapshotContext& out, std::string* error = nullptr);

class PlaybackChunkWriter {
public:
    PlaybackChunkWriter()  = default;
    ~PlaybackChunkWriter() = default;

    void writeHeader();
    void startSnapshot();
    void endSnapshot();

    void startAndFinishAction(action::ActionId action);
    void startAction(action::ActionId action);
    void finishAction(action::ActionId action);

    void writeSnapshotContext(PlaybackSnapshotContext const& context);
    void writeCreateLocalPlayer(std::string_view rawAddPlayerPayload);
    void writeConfigurationPacket(uint16_t packetId, std::string_view payload);
    void writeConfigurationPacket(SerializedPacket const& packet);
    void writeLevelChunkCached(int32_t cacheIndex);
    void writeSubChunkCached(int32_t cacheIndex);
    void writeGamePacket(uint16_t packetId, std::string_view payload);
    void writeGamePacket(SerializedPacket const& packet);
    void writeMoveEntities(std::span<EntityMoveSample const> samples);
    void writeLocalCameraOffset(
        float offsetX,
        float offsetY,
        float offsetZ,
        float fov,
        bool  hasView   = false,
        float viewX     = 0.0f,
        float viewY     = 0.0f,
        float viewZ     = 0.0f,
        float viewYaw   = 0.0f,
        float viewPitch = 0.0f
    );
    void writeNextTick();

    [[nodiscard]] std::string popBuffer();

    [[nodiscard]] PlaybackBuffer&       stream() noexcept { return mStream; }
    [[nodiscard]] PlaybackBuffer const& stream() const noexcept { return mStream; }

private:
    enum class State { Empty, WritingSnapshot, WritingData };

    State                           mState{State::Empty};
    bool                            mHeaderWritten{false};
    int64_t                         mSnapshotSizePos{-1};
    int64_t                         mActionSizePos{-1};
    std::optional<action::ActionId> mWritingAction;
    PlaybackBuffer                  mStream;
};

struct IPlaybackActionSink {
    virtual ~IPlaybackActionSink() = default;

    virtual void onSnapshotBegin() {}
    virtual void onSnapshotEnd() {}
    virtual void onSnapshotContext(PlaybackSnapshotContext const& /*context*/) {}
    virtual void onCreateLocalPlayer(std::string_view /*rawAddPlayerPayload*/) {}
    virtual void onLevelChunkCached(int32_t /*cacheIndex*/) {}
    virtual void onSubChunkCached(int32_t /*cacheIndex*/) {}
    virtual void onConfigurationPacket(uint16_t /*packetId*/, std::string_view /*payload*/) {}
    virtual void onGamePacket(uint16_t /*packetId*/, std::string_view /*payload*/) {}
    virtual void onMoveEntities(std::span<EntityMoveSample const> /*samples*/) {}
    virtual void onLocalCameraOffset(float /*x*/, float /*y*/, float /*z*/, float /*fov*/) {}
    virtual void onLocalCameraPose(
        float /*offsetX*/,
        float /*offsetY*/,
        float /*offsetZ*/,
        float /*fov*/,
        bool /*hasView*/,
        float /*viewX*/,
        float /*viewY*/,
        float /*viewZ*/,
        float /*viewYaw*/,
        float /*viewPitch*/
    ) {}
    virtual void onNextTick() {}
    virtual void onUnknownAction(uint8_t /*actionId*/, std::string_view /*payload*/) {}
};

class PlaybackChunkReader {
public:
    PlaybackChunkReader()  = default;
    ~PlaybackChunkReader() = default;

    bool open(std::string_view chunkBytes, std::string* error = nullptr);
    bool readSnapshot(IPlaybackActionSink& sink, std::string* error = nullptr);
    bool readNextAction(IPlaybackActionSink& sink, bool& reachedEnd, std::string* error = nullptr);
    bool readUntilNextTick(IPlaybackActionSink& sink, bool& reachedEnd, std::string* error = nullptr);
    void rewindTimeline();

    [[nodiscard]] bool     readSnapshotContextOnly(PlaybackSnapshotContext& outCtx) const;
    [[nodiscard]] bool     isOpen() const noexcept { return mIsOpen; }
    [[nodiscard]] uint32_t snapshotSize() const noexcept { return mSnapshotSize; }

private:
    bool dispatchFrame(
        uint64_t             limitOffset,
        char const*          regionName,
        IPlaybackActionSink& sink,
        uint8_t*             outActionId,
        std::string*         error
    );

    PlaybackBuffer mStream;
    bool           mIsOpen{false};
    uint32_t       mSnapshotSize{0};
    uint64_t       mSnapshotOffset{0};
    uint64_t       mActionsOffset{0};
};

} // namespace playback::core::format
