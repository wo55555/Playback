#pragma once

#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/ports/IGameRuntime.h"
#include "playback/ports/PacketCodec.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace playback::core::replay {

// Tracks recorded players and actors across replay packets and chunk entity-move frames
// without depending on Minecraft SDK actor classes.
class ReplayEntityRoster {
public:
    void clear() noexcept;

    void observePacket(uint16_t packetId, std::string_view payload, bool isLocalPlayer = false);
    void observeEntityMoves(std::span<format::EntityMoveSample const> samples);

    [[nodiscard]] std::optional<uint64_t>                 resolveRuntimeId(int64_t uniqueId) const noexcept;
    [[nodiscard]] bool                                    isKnownPlayer(int64_t uniqueId) const noexcept;
    [[nodiscard]] std::vector<ports::WorldEntitySnapshot> toWorldEntities() const;
    [[nodiscard]] std::vector<int64_t>                    spawnedEntityUniqueIds() const;
    [[nodiscard]] std::size_t                             size() const noexcept;

private:
    struct TrackedEntity {
        int64_t                 uniqueId{0};
        uint64_t                runtimeId{0};
        std::array<uint8_t, 16> uuid{};
        std::string             name;
        std::string             actorType;
        float                   x{0.0f};
        float                   y{0.0f};
        float                   z{0.0f};
        float                   pitch{0.0f};
        float                   yaw{0.0f};
        float                   headYaw{0.0f};
        float                   height{1.8f};
        bool                    isPlayer{false};
        bool                    isRecordedLocalPlayer{false};
        bool                    hasResolvedUniqueId{false};
        bool                    hasPosition{false};
        bool                    spawned{false};
    };

    struct UuidHash {
        [[nodiscard]] std::size_t operator()(std::array<uint8_t, 16> const& uuid) const noexcept;
    };

    void handleStartGame(std::string_view payload, bool isLocalPlayer);
    void handlePlayerList(std::string_view payload);
    void handleAddPlayer(std::string_view payload, bool isLocalPlayer);
    void handleAddActor(std::string_view payload);
    void handleRemoveActor(std::string_view payload);

    std::unordered_map<int64_t, TrackedEntity>                                           mEntities;
    std::unordered_map<std::array<uint8_t, 16>, int64_t, UuidHash>                       mUuidToUniqueId;
    std::unordered_map<std::array<uint8_t, 16>, ports::PlayerListEntrySummary, UuidHash> mPlayerListByUuid;
};

} // namespace playback::core::replay
