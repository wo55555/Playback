#pragma once

#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/protocol/PacketModels.h"
#include "playback/core/replay/ReplayTypes.h"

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
    ReplayEntityRoster()                              = default;
    ReplayEntityRoster(ReplayEntityRoster const&)     = default;
    ReplayEntityRoster(ReplayEntityRoster&&) noexcept = default;
    ReplayEntityRoster& operator=(ReplayEntityRoster other) noexcept;

    [[nodiscard]] uint64_t bindingRevision() const noexcept { return mBindingRevision; }
    void                   bumpBindingRevision() noexcept { ++mBindingRevision; }
    void                   restoreRevisionAtLeast(uint64_t minRevision) noexcept;
    void                   clear() noexcept;

    using PlayerChoices = std::unordered_map<std::string, int64_t>;
    void observePacket(
        uint16_t         packetId,
        std::string_view payload,
        bool             isLocalPlayer = false,
        PlayerChoices*   choices       = nullptr
    );
    void observeSimpleActorSpawn(int64_t uniqueId, uint64_t runtimeId, uint16_t packetId);
    void observeActorRemoval(int64_t uniqueId);
    void observeEntityMoves(std::span<format::EntityMoveSample const> samples);

    [[nodiscard]] std::optional<uint64_t>                 resolveRuntimeId(int64_t uniqueId) const noexcept;
    [[nodiscard]] bool                                    isKnownPlayer(int64_t uniqueId) const noexcept;
    [[nodiscard]] std::vector<WorldEntitySnapshot> toWorldEntities() const;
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
        uint16_t                spawnPacketId{0};
    };

    struct UuidHash {
        [[nodiscard]] std::size_t operator()(std::array<uint8_t, 16> const& uuid) const noexcept;
    };

    void handleStartGame(std::string_view payload, bool isLocalPlayer);
    void handlePlayerList(std::string_view payload, PlayerChoices* choices);
    void handleAddPlayer(std::string_view payload, bool isLocalPlayer, PlayerChoices* choices);
    void handleAddActor(std::string_view payload);
    void handleRemoveActor(std::string_view payload, PlayerChoices* choices);

    uint64_t mBindingRevision{1};

    std::unordered_map<int64_t, TrackedEntity>                                           mEntities;
    std::unordered_map<std::array<uint8_t, 16>, int64_t, UuidHash>                       mUuidToUniqueId;
    std::unordered_map<std::array<uint8_t, 16>, protocol::PlayerListEntrySummary, UuidHash> mPlayerListByUuid;
};

} // namespace playback::core::replay
