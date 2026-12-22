#pragma once

#include "playback/platform/android/mc/RuntimeInternal.h"

#include "playback/io/ReplayPackArchive.h"
#include "playback/core/format/ByteBuffer.h"
#include "playback/core/camera/CameraBasisMath.h"
#include "playback/core/format/PersistentChunkCodec.h"
#include "playback/core/protocol/BedrockWireCodec.h"
#include "playback/core/protocol/PacketCodec.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/PlayerNametagCodec.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/game/System.h"
#include "playback/utils/PathUtf8.h"
#include "playback/platform/android/mc/ActorCapture.h"
#include "playback/platform/android/mc/AddressNorm.h"
#include "playback/platform/android/mc/AndroidCapabilityProbe.h"
#include "playback/platform/android/mc/Context.h"
#include "playback/platform/android/runtime/EntityComponentProbe.h"
#include "playback/platform/android/runtime/AndroidNativePacketCodec.h"
#include "playback/utils/Log.h"
#include <cmath>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace playback::platform::android::detail {

void clearCachedReplaySkins() noexcept;
std::optional<game::UuidBytes> playerUuid(void const* player, AndroidGameAnchors const& a) noexcept;
} // namespace playback::platform::android::detail

namespace playback::game::world::internal {
using namespace platform::android::detail;
namespace ids = core::protocol::PacketIds;

void* liveLevel(WorldGuard guard);
Error  invalid(char const* name);
Error  failed(char const* name);
Status applied(bool result, char const* name);

struct PersistentOutput {
    McBinaryStream     stream{};
    McVarIntDataOutput output;
    void*              freeFn;

    explicit PersistentOutput(Runtime& rt)
    : output{reinterpret_cast<void const*>(mc::stripTag(rt.anchors().vtableVarIntDataOutput)), &stream},
      freeFn(rt.mcDeleteFn()) {
        stream.vptr    = mc::stripTag(rt.anchors().vtableBinaryStream);
        stream.mBuffer = &stream.mOwnedBuffer;
    }
    ~PersistentOutput() {
        auto const& words = stream.mOwnedBuffer.words;
        if ((words[0] & 1u) && isSaneAddr(words[2]))
            reinterpret_cast<DeleteVoidFn>(freeFn)(reinterpret_cast<void*>(words[2]));
    }
    std::string take() {
        if (stream.mHasOverflowed) return {};
        return extractAndFreeMcPacketBuffer(stream.mOwnedBuffer, freeFn);
    }
};

struct BadUpdate {};
struct UpdateReader {
    std::string_view bytes;
    std::string_view take(size_t n) {
        if (n > bytes.size()) throw BadUpdate{};
        auto value = bytes.substr(0, n);
        bytes.remove_prefix(n);
        return value;
    }
    template <class T> T fixed() {
        T value;
        std::memcpy(&value, take(sizeof(T)).data(), sizeof(T));
        return value;
    }
    uint64_t wide() {
        auto value = core::protocol::readVarUInt(bytes);
        if (!value) throw BadUpdate{};
        return *value;
    }
    uint32_t word() {
        auto value = wide();
        if (value > UINT32_MAX) throw BadUpdate{};
        return static_cast<uint32_t>(value);
    }
    int32_t integer() {
        auto value = word();
        return static_cast<int32_t>((value >> 1) ^ (0u - (value & 1u)));
    }
};

template <class T> void appendFixed(std::string& out, T value) {
    out.append(reinterpret_cast<char const*>(&value), sizeof(value));
}

void appendNbtString(std::string& out, std::string_view text);
void transcodeTag(UpdateReader& in, std::string& out, uint8_t type, bool network, unsigned depth = 0);
void compoundHeader(UpdateReader& in, bool network);
std::string saveCompound(Runtime& rt, void const* tag);
std::string saveBlock(Runtime& rt, void* level, uint32_t runtimeId);

std::string_view itemName(Context& c, WorldGuard g, int32_t id);
bool validSnapshotPacket(Runtime& rt, uint16_t id, std::string_view payload);
bool duplicateDataItemType(Runtime& rt);
std::string playerMetadata(void* raw, std::string_view name, bool duplicateType, bool repairSpawn = false);
std::string actorDataPayload(uint64_t runtimeId, std::string_view metadata);
bool syncSpawn(Context&, WorldGuard, Runtime&, void*, ActorState&);
bool appendLiveHud(Context&, WorldGuard, Runtime&, void*, ActorState const&, std::vector<Packet>&, std::string* failStep);

} // namespace playback::game::world::internal
