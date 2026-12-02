#include "Action.h"

#include "playback/io/AsyncReplaySaver.h"
#include "playback/replay/ReplaySession.h"

#include <format>
#include <stdexcept>

namespace playback::action {

std::string_view actionIdName(ActionId id) noexcept {
    switch (id) {
    case ActionId::NextTick:
        return "next_tick";
    case ActionId::SnapshotContext:
        return "snapshot_context";
    case ActionId::CreateLocalPlayer:
        return "create_local_player";
    case ActionId::LevelChunkCached:
        return "level_chunk_cached";
    case ActionId::SubChunkCached:
        return "sub_chunk_cached";
    case ActionId::ConfigurationPacket:
        return "configuration_packet";
    case ActionId::GamePacket:
        return "game_packet";
    case ActionId::MoveEntities:
        return "move_entities";
    case ActionId::LocalCameraOffset:
        return "local_camera_offset";
    case ActionId::LocalViewSamples:
        return "local_view_samples";
    case ActionId::PersistentChunkCached:
        return "persistent_chunk_cached";
    case ActionId::PersistentBlockUpdate:
        return "persistent_block_update";
    case ActionId::PersistentItemUpdate:
        return "persistent_item_update";
    case ActionId::MemorySound:
        return "memory_sound";
    case ActionId::ModChannelDict:
        return "mod_channel_dict";
    case ActionId::ModStateBaseline:
        return "mod_state_baseline";
    case ActionId::ModData:
        return "mod_data";
    }
    return "unknown";
}

bool isValidActionId(uint8_t raw) noexcept {
    return raw >= static_cast<uint8_t>(ActionId::NextTick)
        && raw <= static_cast<uint8_t>(ActionId::ModData);
}

void dispatchAction(ActionId id, replay::ReplaySession& session, io::PlaybackBuffer& data) {
    switch (id) {
    case ActionId::NextTick:
        session.handleNextTick();
        return;
    case ActionId::SnapshotContext:
        session.handleSnapshotContext(io::readSnapshotContext(data));
        return;
    case ActionId::CreateLocalPlayer:
        session.handleCreateLocalPlayer(data);
        return;
    case ActionId::LevelChunkCached:
        session.handleLevelChunkCached(data.getVarInt().value());
        return;
    case ActionId::SubChunkCached:
        session.handleSubChunkCached(data.getVarInt().value());
        return;
    case ActionId::ConfigurationPacket:
        session.handleConfigurationPacket(data);
        return;
    case ActionId::GamePacket:
        session.handleGamePacket(data);
        return;
    case ActionId::MoveEntities:
        session.handleMoveEntities(data);
        return;
    case ActionId::LocalCameraOffset:
        session.handleLocalCameraOffset(data);
        return;
    case ActionId::LocalViewSamples:
        session.handleLocalViewSamples(data);
        return;
    case ActionId::PersistentChunkCached:
        session.handlePersistentChunkCached(data);
        return;
    case ActionId::PersistentBlockUpdate:
        session.handlePersistentBlockUpdate(data);
        return;
    case ActionId::PersistentItemUpdate:
        session.handlePersistentItemUpdate(data);
        return;
    case ActionId::MemorySound:
        session.handleMemorySound(data);
        return;
    case ActionId::ModChannelDict:
        session.handleModChannelDict(data);
        return;
    case ActionId::ModStateBaseline:
        session.handleModStateBaseline(data);
        return;
    case ActionId::ModData:
        session.handleModData(data);
        return;
    }
    throw std::runtime_error(std::format("Unknown action id: {}", static_cast<uint8_t>(id)));
}

} // namespace playback::action
