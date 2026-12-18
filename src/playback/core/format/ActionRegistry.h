#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace playback::core::format {
class ByteBuffer;
}

namespace playback::core::action {

namespace detail {

struct TransparentStringHash {
    using is_transparent = void;

    [[nodiscard]] std::size_t operator()(std::string_view sv) const noexcept {
        return std::hash<std::string_view>{}(sv);
    }
};

} // namespace detail

namespace ActionNames {

inline constexpr std::string_view NextTick            = "next_tick";
inline constexpr std::string_view SnapshotContext     = "snapshot_context";
inline constexpr std::string_view CreateLocalPlayer   = "create_local_player";
inline constexpr std::string_view LevelChunkCached    = "level_chunk_cached";
inline constexpr std::string_view SubChunkCached      = "sub_chunk_cached";
inline constexpr std::string_view ConfigurationPacket = "configuration_packet";
inline constexpr std::string_view GamePacket          = "game_packet";
inline constexpr std::string_view MoveEntities        = "move_entities";
// Camera offset from the recorded local player's position (sneak/swim eye drop) plus the rendered FOV in degrees,
// four floats per tick; the snapshot context carries the same values for the snapshot tick.
inline constexpr std::string_view LocalCameraOffset = "local_camera_offset";
// Recorded local player view between the previous and this tick, one sample per rendered frame: a count, then the
// partial tick (0 to 1, exclusive), pitch and yaw. Written only for ticks whose view did not turn in a straight line.
inline constexpr std::string_view LocalViewSamples      = "local_view_samples";
inline constexpr std::string_view PersistentChunkCached = "persistent_chunk_cached";
inline constexpr std::string_view PersistentBlockUpdate = "persistent_block_update";
inline constexpr std::string_view PersistentItemUpdate  = "persistent_item_update";
// In-memory audio clip played through a memory sound stream (content hash, sound name, and playback flags).
inline constexpr std::string_view MemorySound      = "memory_sound";
inline constexpr std::string_view ModChannelDict   = "mod_channel_dict";
inline constexpr std::string_view ModStateBaseline = "mod_state_baseline";
inline constexpr std::string_view ModData          = "mod_data";

} // namespace ActionNames

class ChunkActionTable {
public:
    uint32_t           intern(std::string_view actionName);
    [[nodiscard]] bool reset(std::vector<std::string> names, std::string* error = nullptr);

    [[nodiscard]] std::vector<std::string> const& names() const noexcept { return mNames; }
    [[nodiscard]] std::string_view                nameAt(uint32_t localId) const noexcept;
    [[nodiscard]] bool                            contains(uint32_t localId) const noexcept;
    [[nodiscard]] std::size_t                     size() const noexcept { return mNames.size(); }
    void                                          clear() noexcept;

private:
    std::vector<std::string>                                                                  mNames;
    std::unordered_map<std::string, uint32_t, detail::TransparentStringHash, std::equal_to<>> mNameToId;
};

class IActionContext {
public:
    virtual ~IActionContext() = default;

    virtual void               fail(std::string error);
    [[nodiscard]] virtual bool failed() const noexcept { return false; }
};

class IActionHandler {
public:
    virtual ~IActionHandler() = default;

    [[nodiscard]] virtual std::string_view name() const noexcept                                     = 0;
    virtual void                           handle(IActionContext& context, format::ByteBuffer& data) = 0;
    virtual void                           onReset() {}
};

class BoundActionTable {
public:
    BoundActionTable() = default;
    explicit BoundActionTable(std::vector<IActionHandler*> handlers);

    [[nodiscard]] bool        hasHandler(uint32_t localId) const noexcept;
    [[nodiscard]] bool        tryDispatch(uint32_t localId, IActionContext& context, format::ByteBuffer& data) const;
    void                      dispatch(uint32_t localId, IActionContext& context, format::ByteBuffer& data) const;
    [[nodiscard]] std::size_t size() const noexcept { return mHandlers.size(); }
    void                      clear() noexcept;

private:
    std::vector<IActionHandler*> mHandlers;
};

class ActionHandlerRegistry {
public:
    ActionHandlerRegistry()                                            = default;
    ~ActionHandlerRegistry()                                           = default;
    ActionHandlerRegistry(ActionHandlerRegistry const&)                = delete;
    ActionHandlerRegistry& operator=(ActionHandlerRegistry const&)     = delete;
    ActionHandlerRegistry(ActionHandlerRegistry&&) noexcept            = default;
    ActionHandlerRegistry& operator=(ActionHandlerRegistry&&) noexcept = default;

    [[nodiscard]] bool             registerHandler(std::unique_ptr<IActionHandler> handler);
    [[nodiscard]] IActionHandler*  find(std::string_view actionName) const noexcept;
    [[nodiscard]] BoundActionTable bindTable(std::span<std::string const> actionNames) const;
    void dispatch(std::string_view actionName, IActionContext& context, format::ByteBuffer& data) const;
    void resetAll();

private:
    using HandlerMap = std::
        unordered_map<std::string, std::unique_ptr<IActionHandler>, detail::TransparentStringHash, std::equal_to<>>;

    HandlerMap mHandlers;
};

} // namespace playback::core::action
