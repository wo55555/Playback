#pragma once

#include <memory>
#include <string>
#include <unordered_map>

namespace playback::replay {
class ReplaySession;
}
namespace playback::io {
class PlaybackBuffer;
}

namespace playback::action {
using playback::io::PlaybackBuffer;
using playback::replay::ReplaySession;

struct Action {
    std::string name;

    explicit Action(std::string name) : name(std::move(name)) {}
    virtual ~Action() = default;

    virtual void handle(replay::ReplaySession& replaySession, PlaybackBuffer& data) = 0;
};

class ActionRegistry {
private:
    std::vector<std::unique_ptr<Action>>     mActions;
    std::unordered_map<std::string, Action*> mNameToAction;

public:
    void                                                      registerAction(std::unique_ptr<Action> action);
    [[nodiscard]] Action*                                     getAction(std::string& name) const;
    [[nodiscard]] std::vector<std::unique_ptr<Action>> const& getActions() const { return mActions; };

private:
    ~ActionRegistry() = default;

public:
    [[nodiscard]] static ActionRegistry& getInstance() {
        static ActionRegistry instance;
        return instance;
    }
};

struct ActionNextTick : Action {
    ActionNextTick() : Action("next_tick") {}
    void handle(replay::ReplaySession& replaySession, PlaybackBuffer& data) override;

public:
    [[nodiscard]] static ActionNextTick& getInstance() {
        static ActionNextTick instance;
        return instance;
    }
};

struct ActionSnapshotContext : Action {
    ActionSnapshotContext() : Action("snapshot_context") {}
    void handle(replay::ReplaySession& replaySession, PlaybackBuffer& data) override;

public:
    [[nodiscard]] static ActionSnapshotContext& getInstance() {
        static ActionSnapshotContext instance;
        return instance;
    }
};

struct ActionCreateLocalPlayer : Action {
    ActionCreateLocalPlayer() : Action("create_local_player") {}
    void handle(replay::ReplaySession& replaySession, PlaybackBuffer& data) override;

public:
    [[nodiscard]] static ActionCreateLocalPlayer& getInstance() {
        static ActionCreateLocalPlayer instance;
        return instance;
    }
};

struct ActionLevelChunkCached : Action {
    ActionLevelChunkCached() : Action("level_chunk_cached") {}
    void handle(replay::ReplaySession& replaySession, PlaybackBuffer& data) override;

public:
    [[nodiscard]] static ActionLevelChunkCached& getInstance() {
        static ActionLevelChunkCached instance;
        return instance;
    }
};

struct ActionSubChunkCached : Action {
    ActionSubChunkCached() : Action("sub_chunk_cached") {}
    void handle(replay::ReplaySession& replaySession, PlaybackBuffer& data) override;

public:
    [[nodiscard]] static ActionSubChunkCached& getInstance() {
        static ActionSubChunkCached instance;
        return instance;
    }
};

struct ActionConfigurationPacket : Action {
    ActionConfigurationPacket() : Action("configuration_packet") {}
    void handle(replay::ReplaySession& replaySession, PlaybackBuffer& data) override;

public:
    [[nodiscard]] static ActionConfigurationPacket& getInstance() {
        static ActionConfigurationPacket instance;
        return instance;
    }
};

struct ActionGamePacket : Action {
    ActionGamePacket() : Action("game_packet") {}
    void handle(replay::ReplaySession& replaySession, PlaybackBuffer& data) override;

public:
    [[nodiscard]] static ActionGamePacket& getInstance() {
        static ActionGamePacket instance;
        return instance;
    }
};

struct ActionMoveEntities : Action {
    ActionMoveEntities() : Action("move_entities") {}
    void handle(replay::ReplaySession& replaySession, PlaybackBuffer& data) override;

public:
    [[nodiscard]] static ActionMoveEntities& getInstance() {
        static ActionMoveEntities instance;
        return instance;
    }
};

// Camera offset from the recorded local player's position (sneak/swim eye drop) plus the rendered FOV in degrees, four
// floats per tick; the snapshot context carries the same values for the snapshot tick.
struct ActionLocalCameraOffset : Action {
    ActionLocalCameraOffset() : Action("local_camera_offset") {}
    void handle(replay::ReplaySession& replaySession, PlaybackBuffer& data) override;

public:
    [[nodiscard]] static ActionLocalCameraOffset& getInstance() {
        static ActionLocalCameraOffset instance;
        return instance;
    }
};

// Recorded local player view between the previous and this tick, one sample per rendered frame: a count, then the
// partial tick (0 to 1, exclusive), pitch and yaw. Written only for ticks whose view did not turn in a straight line.
struct ActionLocalViewSamples : Action {
    ActionLocalViewSamples() : Action("local_view_samples") {}
    void handle(replay::ReplaySession& replaySession, PlaybackBuffer& data) override;

public:
    [[nodiscard]] static ActionLocalViewSamples& getInstance() {
        static ActionLocalViewSamples instance;
        return instance;
    }
};

// In-memory audio clip played through SoundEngine::playFromMemory (content hash, sound name, and playback flags).
struct ActionMemorySound : Action {
    ActionMemorySound() : Action("memory_sound") {}
    void handle(replay::ReplaySession& replaySession, PlaybackBuffer& data) override;

public:
    [[nodiscard]] static ActionMemorySound& getInstance() {
        static ActionMemorySound instance;
        return instance;
    }
};

// Dictionary mapping numeric mod channel IDs to their string names, kinds, and versions.
struct ActionModChannelDict : Action {
    ActionModChannelDict() : Action("mod_channel_dict") {}
    void handle(replay::ReplaySession& replaySession, PlaybackBuffer& data) override;

public:
    [[nodiscard]] static ActionModChannelDict& getInstance() {
        static ActionModChannelDict instance;
        return instance;
    }
};

// Snapshot baseline of mod state recorded at the start of a replay chunk.
struct ActionModStateBaseline : Action {
    ActionModStateBaseline() : Action("mod_state_baseline") {}
    void handle(replay::ReplaySession& replaySession, PlaybackBuffer& data) override;

public:
    [[nodiscard]] static ActionModStateBaseline& getInstance() {
        static ActionModStateBaseline instance;
        return instance;
    }
};

// Mod data record emitted during replay capture.
struct ActionModData : Action {
    ActionModData() : Action("mod_data") {}
    void handle(replay::ReplaySession& replaySession, PlaybackBuffer& data) override;

public:
    [[nodiscard]] static ActionModData& getInstance() {
        static ActionModData instance;
        return instance;
    }
};

} // namespace playback::action
