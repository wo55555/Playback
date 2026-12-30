#pragma once

#include "playback/core/format/ActionRegistry.h"
#include "playback/core/format/ByteBuffer.h"
#include "playback/core/format/ModDataCodec.h"
#include "playback/core/format/PersistentChunkCodec.h"
#include "playback/core/format/ReplayCompatibility.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace playback::core::format {

inline constexpr int32_t     kPlaybackMagic       = 0x4C4C5042; // "LLPB"
inline constexpr int32_t     kChunkFormatVersion  = 1;
inline constexpr std::size_t kChunkCacheSize      = 2000;
inline constexpr uint64_t    kMaxStringLength     = 65536;
inline constexpr uint32_t    kMaxChunkActionNames = 4096;
inline constexpr uint64_t    kMaxActionNameLength = 256;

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
    bool        degradedDimensionRange{false};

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

struct LocalViewSample {
    float fraction{};
    float pitch{};
    float yaw{};

    bool operator==(LocalViewSample const&) const = default;
};

struct MemorySoundRecord {
    std::string soundName;
    uint64_t    contentHash{};
    bool        is3D{false};
    float       minDistance{};
    float       maxDistance{};
    float       volume{1.0f};
    float       pitch{1.0f};
    bool        useLegacyMaxDistance{false};
    bool        isTTS{false};

    bool operator==(MemorySoundRecord const&) const = default;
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

    void startAndFinishAction(std::string_view actionName);
    void startAction(std::string_view actionName);
    void finishAction(std::string_view actionName);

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

    [[nodiscard]] core::action::ChunkActionTable const& actionTable() const noexcept { return mActionTable; }
    [[nodiscard]] PlaybackBuffer&                       stream() noexcept { return mStream; }
    [[nodiscard]] PlaybackBuffer const&                 stream() const noexcept { return mStream; }

private:
    enum class State { Empty, WritingSnapshot, WritingData };

    State                          mState{State::Empty};
    bool                           mHeaderWritten{false};
    int64_t                        mSnapshotSizePos{-1};
    int64_t                        mActionSizePos{-1};
    std::optional<std::string>     mWritingAction;
    core::action::ChunkActionTable mActionTable;
    PlaybackBuffer                 mStream;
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
    virtual void onLocalViewSamples(std::span<LocalViewSample const> /*samples*/) {}
    virtual void onMemorySound(MemorySoundRecord const& /*record*/) {}
    virtual void onModChannelDict(std::span<ModChannelDictEntry const> /*entries*/) {}
    virtual void onModStateBaseline(std::span<ModDataEntry const> /*entries*/) {}
    virtual void onModData(ModDataEntry const& /*entry*/) {}
    virtual void onPersistentChunkCached(int32_t /*cacheIndex*/) {}
    virtual void onPersistentChunk(std::string_view /*payload*/) {}
    virtual void onPersistentBlockUpdate(PersistentBlockUpdateEntry const& /*entry*/) {}
    virtual void onPersistentBlockUpdates(PersistentBlockUpdates const& batch) {
        for (auto const& entry : batch.entries) {
            onPersistentBlockUpdate(entry);
        }
    }
    virtual void onPersistentItemUpdate(PersistentItemUpdateEntry const& /*entry*/) {}
    virtual void onNextTick() {}
    virtual void onUnknownAction(std::string_view /*actionName*/, std::string_view /*payload*/) {}
};

class ChunkDecodeContext final : public core::action::IActionContext {
public:
    ChunkDecodeContext(IPlaybackActionSink& sink, std::string* error = nullptr) noexcept : mSink(sink), mError(error) {}

    [[nodiscard]] IPlaybackActionSink& sink() const noexcept { return mSink; }
    [[nodiscard]] std::string*         error() const noexcept { return mError; }
    [[nodiscard]] bool                 failed() const noexcept override { return !mOk; }

    void fail(std::string message) override {
        if (mError != nullptr) {
            *mError = std::move(message);
        }
        mOk = false;
    }

private:
    IPlaybackActionSink& mSink;
    std::string*         mError{nullptr};
    bool                 mOk{true};
};

class PlaybackChunkReader {
public:
    using ActionRegistry = core::action::ActionHandlerRegistry;
    using BoundActions   = core::action::BoundActionTable;

    PlaybackChunkReader();
    ~PlaybackChunkReader()                                         = default;
    PlaybackChunkReader(PlaybackChunkReader const&)                = delete;
    PlaybackChunkReader& operator=(PlaybackChunkReader const&)     = delete;
    PlaybackChunkReader(PlaybackChunkReader&&) noexcept            = default;
    PlaybackChunkReader& operator=(PlaybackChunkReader&&) noexcept = default;

    [[nodiscard]] ActionRegistry&                       actionRegistry() noexcept { return mActionRegistry; }
    [[nodiscard]] ActionRegistry const&                 actionRegistry() const noexcept { return mActionRegistry; }
    [[nodiscard]] core::action::ChunkActionTable const& actionTable() const noexcept { return mActionTable; }

    void                             setUnknownFramePolicy(UnknownFramePolicy policy) noexcept;
    [[nodiscard]] UnknownFramePolicy unknownFramePolicy() const noexcept;
    [[nodiscard]] uint32_t           droppedUnknownFrames() const noexcept;
    [[nodiscard]] uint32_t           takeDroppedUnknownFrames() noexcept;

    [[nodiscard]] bool open(std::string_view chunkBytes, std::string* error = nullptr);
    [[nodiscard]] bool readSnapshot(IPlaybackActionSink& sink, std::string* error = nullptr);
    [[nodiscard]] bool hasRemainingActions() const noexcept;
    [[nodiscard]] bool readNextAction(IPlaybackActionSink& sink, bool& reachedEnd, std::string* error = nullptr);
    [[nodiscard]] bool readUntilNextTick(IPlaybackActionSink& sink, bool& reachedEnd, std::string* error = nullptr);
    void               rewindTimeline();

    [[nodiscard]] bool readSnapshotContextOnly(PlaybackSnapshotContext& outCtx) const;
    [[nodiscard]] std::vector<SerializedPacket>
    readConfigurationPackets(std::optional<uint16_t> filterPacketId = std::nullopt) const;
    [[nodiscard]] std::vector<ModChannelDictEntry>
    readSnapshotModChannelDict(std::vector<ModDataEntry>* outBaselines = nullptr) const;
    [[nodiscard]] std::vector<int>                 readDimensionTransitionTickOffsets() const;
    [[nodiscard]] bool                             isOpen() const noexcept { return mIsOpen; }
    [[nodiscard]] uint32_t                         snapshotSize() const noexcept { return mSnapshotSize; }

private:
    bool dispatchFrame(
        uint64_t             limitOffset,
        char const*          regionName,
        IPlaybackActionSink& sink,
        uint32_t*            outLocalActionId,
        std::string*         error
    );

    ActionRegistry                 mActionRegistry;
    core::action::ChunkActionTable mActionTable;
    BoundActions                   mBoundActions;
    PlaybackBuffer                 mStream;
    std::optional<uint32_t>        mNextTickLocalId;
    UnknownFramePolicy             mUnknownFramePolicy{UnknownFramePolicy::DropAndCount};
    uint32_t                       mDroppedUnknownFrames{0};
    bool                           mIsOpen{false};
    uint32_t                       mSnapshotSize{0};
    uint64_t                       mSnapshotOffset{0};
    uint64_t                       mActionsOffset{0};
};

} // namespace playback::core::format
