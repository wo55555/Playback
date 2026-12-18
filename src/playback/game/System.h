#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace playback::game {
struct Context;
[[nodiscard]] Context& activeContext();
[[nodiscard]] Context* createContext();
void destroyContext(Context*);

enum class ErrorCode : std::uint8_t {
    None, Unavailable, InvalidArgument, WrongThread, Busy, Rejected,
    Cancelled, Evicted, StaleSession, Failed
};
struct Error {
    ErrorCode code{ErrorCode::None};
    std::string version, primitive, reason;
};
template<class T> using Result = std::variant<T, Error>;
using Status = Result<std::monostate>;
template<class T> [[nodiscard]] inline bool isOk(Result<T> const& r) noexcept { return r.index() == 0; }
template<class T> [[nodiscard]] inline Error const* errorOf(Result<T> const& r) noexcept {
    return std::get_if<1>(&r);
}
[[nodiscard]] inline Status okStatus() { return std::monostate{}; }
[[nodiscard]] inline Error makeError(ErrorCode code, std::string version, std::string primitive, std::string reason) {
    return {code, std::move(version), std::move(primitive), std::move(reason)};
}
struct WorldGuard {
    std::uint64_t generation{}, sessionId{};
    std::int32_t dimensionId{};
    bool operator==(WorldGuard const&) const = default;
};
struct Ticket {
    std::uint64_t generation{}, sequence{};
    bool operator==(Ticket const&) const = default;
};
using UuidBytes = std::array<std::uint8_t, 16>;
enum class TaskOutcome : std::uint8_t { Executed, Rejected, Cancelled, Evicted, Shutdown };
enum class LogLevel : std::uint8_t { Trace, Debug, Info, Warn, Error, Fatal };
struct CapabilityState {
    bool available{};
    std::string version, primitive, reason;
};
struct CapabilitySnapshot {
    std::uint64_t revision{};
    std::string gameVersion;
    CapabilityState clientTick, packetCapture, packetCodec, packetReplay;
    CapabilityState worldLaunch, dimensionChange, worldSnapshot, chunkInjection;
    CapabilityState readColumnState, serializeItemRegistry, installDimensionDefinition, registerDimension;
    CapabilityState readDimensionDefinitions, columnRetention, inventoryAndHud, serverObserverFeet;
    CapabilityState persistentChunks, persistentBlocks, persistentItems;
    CapabilityState observerPose, cameraRoll, hideParticles, solidSky, seekFreeze;
    CapabilityState subjectHidden, entityInterpolation, observerSkinHud, firstPersonHands;
    CapabilityState resourcePacks, packEmbedding, fmodCapture, exportClock, frameCapture, offlineRender;
    CapabilityState screenPreview, blockRaycast, asyncExport, memoryAudio, nativeSpatialAudio, particleAging;
};
struct StoragePaths {
    std::string root, replays, cache, config, worldsRoot, exports;
};
enum class PreferenceFile : std::uint8_t { EditorLayout, RecordingIndicator, Replay, Config };
struct ResourcePackEntry {
    std::string uuid, version, path;
    std::uint32_t priority{};
};
struct ResourcePackMountReport {
    bool allMounted{};
    std::vector<std::string> mountedIds;
    std::vector<Error> failures;
};
namespace system {
[[nodiscard]] Result<StoragePaths> storagePaths(Context&);
[[nodiscard]] std::int64_t steadyNowNs(Context&);
[[nodiscard]] std::int64_t wallNowMs(Context&);
void log(Context&, LogLevel, std::string_view message);
[[nodiscard]] std::string gameVersion(Context&);
[[nodiscard]] std::int32_t protocolVersion(Context&);
[[nodiscard]] std::string platformName(Context&);
[[nodiscard]] std::string activeLocale(Context&);
[[nodiscard]] bool isTouchPrimary(Context&);
[[nodiscard]] Result<std::optional<std::string>> readPreference(Context&, PreferenceFile);
[[nodiscard]] Status writePreference(Context&, PreferenceFile, std::string_view utf8);
[[nodiscard]] Result<std::vector<ResourcePackEntry>> activeResourcePacks(Context&);
[[nodiscard]] Result<ResourcePackMountReport> mountResourcePacks(Context&, std::span<ResourcePackEntry const>);
[[nodiscard]] Status unmountResourcePacks(Context&);
}
}
