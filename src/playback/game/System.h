#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace playback::game {

// Each target defines Context once. The active context is borrowed for the host lifetime.
// The creating thread owns an isolated context (null on failure) and destroys it only after
// ingress quiescence, producer shutdown, drains, worker joins and owner-thread resource release.
struct Context;
Context&               activeContext();
[[nodiscard]] Context* createContext();
void                   destroyContext(Context* context);

enum class ErrorCode : std::uint8_t {
    None,
    Unavailable,
    InvalidArgument,
    WrongThread,
    Busy,
    Rejected,
    Cancelled,
    Evicted,
    StaleSession,
    Failed
};

// Failures carry a non-None code, the running version, the failed primitive and its cause.
struct Error {
    ErrorCode   code{ErrorCode::None};
    std::string version;
    std::string primitive;
    std::string reason;
};

template <class T>
using Result = std::variant<T, Error>;
using Status = Result<std::monostate>;

template <class T>
[[nodiscard]] bool isOk(const Result<T>& result) noexcept {
    return result.index() == 0;
}

// The pointer borrows the result and expires on mutation or destruction.
template <class T>
[[nodiscard]] const Error* errorOf(const Result<T>& result) noexcept {
    return std::get_if<1>(&result);
}

[[nodiscard]] inline Status okStatus() { return std::monostate{}; }

[[nodiscard]] inline Error makeError(ErrorCode code, std::string version, std::string primitive, std::string reason) {
    return {code, std::move(version), std::move(primitive), std::move(reason)};
}

// Tickets are unique within a context generation. Zero is reserved for unissued tickets.
struct Ticket {
    std::uint64_t generation{0};
    std::uint64_t sequence{0};
};

// Compare all fields immediately before access. A mismatch fails with StaleSession.
struct WorldGuard {
    std::uint64_t generation{0};
    std::uint64_t sessionId{0};
    std::int32_t  dimensionId{0};
    bool          operator==(const WorldGuard&) const = default;
};

struct UuidBytes {
    std::uint8_t bytes[16]{};
    bool         operator==(const UuidBytes&) const = default;
};

enum class TaskOutcome : std::uint8_t { Executed, Rejected, Cancelled, Evicted, Shutdown };
enum class LogLevel : std::uint8_t { Trace, Debug, Info, Warn, Error };

// Availability requires a successful binding and all current prerequisites.
struct CapabilityState {
    bool        available{false};
    std::string version;
    std::string primitive;
    std::string reason;
};

struct CapabilitySnapshot {
    std::uint64_t   revision{0};
    std::string     gameVersion;
    CapabilityState clientTick;
    CapabilityState worldLaunch;
    CapabilityState dimensionChange;
    CapabilityState chunkInjection;
    CapabilityState persistentChunks;
    CapabilityState worldSnapshot;
    CapabilityState observerPose;
    CapabilityState cameraRoll;
    CapabilityState hideParticles;
    CapabilityState solidSky;
    CapabilityState seekFreeze;
    CapabilityState subjectHidden;
    CapabilityState entityInterpolation;
    CapabilityState observerSkinHud;
    CapabilityState firstPersonHands;
    CapabilityState resourcePacks;
    CapabilityState fmodCapture;
    CapabilityState exportClock;
    CapabilityState screenPreview;
    CapabilityState blockRaycast;
    CapabilityState packetCapture;
    CapabilityState packetCodec;
    CapabilityState packEmbedding;
    CapabilityState asyncExport;
    CapabilityState packetReplay;
    CapabilityState persistentBlocks;
    CapabilityState persistentItems;
    CapabilityState memoryAudio;
    CapabilityState nativeSpatialAudio;
    CapabilityState particleAging;
};

struct StoragePaths {
    std::string root;
    std::string replays;
    std::string cache;
    std::string config;
    std::string worldsRoot{};
};

struct ReplayResourcePackStatusData {
    bool          hasServerPacks{false};
    bool          disabledByUser{false};
    bool          loaded{false};
    std::uint32_t mountedCount{0};
    std::uint32_t failedCount{0};
    std::string   error;
};

struct ResourcePackEntry {
    std::string   uuid;
    std::string   version;
    std::string   path;
    std::uint32_t priority{0};
};

struct ResourcePackMountReport {
    bool                     allMounted{false};
    std::vector<std::string> mountedIds;
    std::vector<Error>       failures;
};

namespace system {

// Queries, logging, posting and pending counts are thread-safe. Views are borrowed for the call.
[[nodiscard]] Result<StoragePaths> storagePaths(Context&);
[[nodiscard]] std::int64_t         steadyNowNs(Context&);
[[nodiscard]] std::int64_t         wallNowMs(Context&);
void                               log(Context&, LogLevel level, std::string_view message);
[[nodiscard]] std::string          gameVersion(Context&);
[[nodiscard]] std::int32_t         protocolVersion(Context&);
[[nodiscard]] std::string          platformName(Context&);
[[nodiscard]] std::string          activeLocale(Context&);
[[nodiscard]] bool                 isTouchPrimary(Context&);

// Game thread only. Partial mounts report every failure and block launch. Unmount releases
// only this context's mounts. Refresh capabilities after each change, including partial mounts.
[[nodiscard]] Result<std::vector<ResourcePackEntry>> activeResourcePacks(Context&);
[[nodiscard]] Result<ResourcePackMountReport> mountResourcePacks(Context&, const std::vector<ResourcePackEntry>& packs);
[[nodiscard]] Status                          unmountResourcePacks(Context&);
[[nodiscard]] Status                          mountReplayArchivePacks(Context&, std::string_view replayFilePath);
[[nodiscard]] ReplayResourcePackStatusData    replayResourcePackStatus(Context&);

// Paths are UTF-8. The detached export owns its worker and can outlive the context.
struct PackExportOutput {
    using EntryWriter = std::function<bool(std::string_view, const std::uint8_t*, std::size_t)>;
    std::function<void(std::string_view)> finalizeStagedPacks;
    std::function<void(
        std::string_view   stagingDir,
        const EntryWriter& entryWriter,
        std::size_t&       outPacks,
        std::size_t&       outEntries,
        std::uint64_t&     outBytes
    )>
        writeResourcePacks;
};
[[nodiscard]] Status beginRecordingPackCapture(Context&, std::string_view stagingDir);
[[nodiscard]] Status observeRecordingPackConfigPackets(
    Context&,
    const std::vector<std::pair<std::uint16_t, std::vector<std::uint8_t>>>& packets
);
[[nodiscard]] Status                   cancelRecordingPackCapture(Context&, bool aborted);
[[nodiscard]] Result<PackExportOutput> takeRecordingPackExport(Context&);

// Across all ticketed callbacks: synchronous Error retains nothing and schedules no callback.
// A ticket transfers callbacks to the context through exactly one terminal notification, including
// eviction and shutdown. Callbacks must not throw or wait on themselves. Dispatch outside locks;
// decrement pending after notification returns. Drains finish or cancel work with dispatch alive.
// Game tasks and completions run on the game thread. A guard that expires in the queue cancels work.
[[nodiscard]] Result<Ticket>
postToGameThread(Context&, WorldGuard guard, std::function<void()> task, std::function<void(TaskOutcome)> completion);
[[nodiscard]] std::size_t pendingTaskCount(Context&);
[[nodiscard]] Status      drainTasks(Context&); // Game thread, after producers stop.
// Includes outstanding tasks, picks, captures, receipts and in-flight callbacks on all threads.
[[nodiscard]] bool isSettled(Context&);

} // namespace system
} // namespace playback::game
