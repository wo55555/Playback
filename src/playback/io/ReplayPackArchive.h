#pragma once

#include "playback/io/ArchiveEntryWriter.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <vector>

namespace playback::core::io::packs {

// A server resource pack; directory is empty while the client has not loaded it.
struct ServerPackSource {
    std::string           uuid;
    std::string           version;
    std::string           folder;
    std::filesystem::path directory;
    int                   origin{-1};
};

struct ServerPackSnapshot {
    std::vector<ServerPackSource>      announced;
    std::vector<std::filesystem::path> cacheDirectories;
};

struct EmbedJobResult {
    size_t present{};
    size_t zipped{};
    size_t failed{};
};

struct PackExportStats {
    size_t   packs{};
    size_t   entries{};
    uint64_t bytes{};
};

inline constexpr std::size_t kMaxEmbeddedPackIndexBytes = 4u * 1024u * 1024u;

struct EmbeddedPackEntry {
    std::string uuid;
    std::string version;
    std::string folder;
};

struct EmbeddedPackIndex {
    std::unordered_set<std::string> folders;
    std::unordered_set<std::string> keys;
    std::vector<EmbeddedPackEntry>  packs;
    size_t                          files{};
};

enum class EmbeddedPackIndexStatus : std::uint8_t { Ok, NotFound, Empty, TooLarge, ReadError, Malformed };

struct EmbeddedPackIndexReadResult {
    EmbeddedPackIndexStatus status{EmbeddedPackIndexStatus::ReadError};
    std::string             indexText;
    EmbeddedPackIndex       index;
    std::string             error;
};

struct InspectedEmbeddedPacks {
    std::string       indexText;
    EmbeddedPackIndex index;
};

struct PreparedPackMount {
    std::filesystem::path mountDir;
    std::filesystem::path embeddedDir;
    std::filesystem::path localCacheDir;
    EmbeddedPackIndex     index;
    size_t                files{};
    bool                  fromCache{false};
    size_t                mountedFolders{};
};

struct PackCopyResult {
    uint64_t files{};
    uint64_t bytes{};
};

// Pure path/key/manifest helpers.
[[nodiscard]] std::filesystem::path                        fromUtf8(std::string_view text);
[[nodiscard]] std::string                                  toUtf8(std::filesystem::path const& path);
[[nodiscard]] std::string                                  lowercase(std::string_view text);
[[nodiscard]] std::string                                  packKey(std::string_view uuid, std::string_view version);
[[nodiscard]] std::string                                  folderFor(std::string const& key);
[[nodiscard]] bool                                         isSafeComponent(std::string_view component);
[[nodiscard]] bool                                         isFolderName(std::string_view folder);
[[nodiscard]] std::optional<std::vector<std::string_view>> splitSafePath(std::string_view relative);
[[nodiscard]] std::optional<std::string>                   manifestKey(std::filesystem::path const& packDir);
[[nodiscard]] std::optional<EmbeddedPackIndex>             parseEmbeddedPackIndex(std::string_view indexJson);
[[nodiscard]] std::optional<PackCopyResult>
copyPackDirectory(std::filesystem::path const& source, std::filesystem::path const& destination);

enum class PackCacheLoadOutcome : std::uint8_t { ClearOnly, Loaded, RecoverableMiss, RollbackRequired };

template <typename T, typename Proj>
void stableOrderPacksByPriority(std::vector<T>& packs, Proj priority) {
    std::ranges::stable_sort(packs, {}, priority);
}

[[nodiscard]] inline bool matchesPackIdentity(
    std::string_view uuidA,
    std::string_view verA,
    std::string_view uuidB,
    std::string_view verB
) {
    return packKey(uuidA, verA) == packKey(uuidB, verB);
}

[[nodiscard]] constexpr PackCacheLoadOutcome classifyCachedPackLoad(
    bool requestedEmpty,
    bool refreshOk,
    bool hasMountedSources,
    bool foundRecordedPack
) noexcept {
    if (requestedEmpty) return PackCacheLoadOutcome::ClearOnly;
    if (!refreshOk) return PackCacheLoadOutcome::RollbackRequired;
    // A clean miss still needs cache cleanup before the caller can recover.
    if (!hasMountedSources && !foundRecordedPack) return PackCacheLoadOutcome::RecoverableMiss;
    return PackCacheLoadOutcome::Loaded;
}

enum class ReplayPackMountKind : std::uint8_t { Direct, CacheFallback, Invalid };

struct ReplayPackSourcePlan {
    ReplayPackMountKind   kind{ReplayPackMountKind::Invalid};
    std::filesystem::path root;
    std::filesystem::path embedded;
};

template <typename Sources, typename Mounted>
inline void prioritizeReplayPackSources(Sources& sources, Mounted const& mounted) {
    if (mounted.empty()) return;
    std::erase_if(sources, [&](auto const& source) { return std::ranges::find(mounted, source) != mounted.end(); });
    sources.insert(sources.begin(), mounted.begin(), mounted.end());
}

[[nodiscard]] inline ReplayPackSourcePlan
planReplayPackSource(std::filesystem::path const& cache, std::filesystem::path const& firstPath) {
    ReplayPackSourcePlan plan;
    if (cache.empty() || firstPath.empty() || firstPath != firstPath.lexically_normal()) return plan;
    if (std::ranges::any_of(firstPath, [](auto const& part) { return part == ".."; })) return plan;
    auto const embedded = firstPath.parent_path();
    auto const root     = embedded.parent_path();
    auto const parent   = root.parent_path();
    if (embedded.filename() != "embedded" || root.empty()) return plan;
    if (parent == cache / "replay_cache") {
        plan.kind     = ReplayPackMountKind::CacheFallback;
        plan.root     = root;
        plan.embedded = embedded;
    } else if (parent == cache / "replay_packs") {
        plan.kind     = ReplayPackMountKind::Direct;
        plan.root     = root;
        plan.embedded = embedded;
    }
    return plan;
}

[[nodiscard]] inline bool acceptReplayPackSource(
    ReplayPackSourcePlan const&  plan,
    std::filesystem::path const& cache,
    std::filesystem::path const& path,
    std::string_view             key,
    std::string_view             manifestKey
) {
    if (plan.kind == ReplayPackMountKind::Invalid || cache.empty() || path.empty() || key.empty()) return false;
    if (manifestKey != key || path != path.lexically_normal()) return false;
    if (std::ranges::any_of(path, [](auto const& part) { return part == ".."; })) return false;
    auto const parent     = path.parent_path();
    auto const sourceRoot = parent.parent_path();
    if (parent.filename() != "embedded" || sourceRoot.empty()) return false;
    if (plan.kind == ReplayPackMountKind::CacheFallback) {
        return sourceRoot.parent_path() == cache / "replay_cache" && path.filename() == folderFor(std::string(key));
    }
    return plan.kind == ReplayPackMountKind::Direct && parent == plan.embedded
        && sourceRoot.parent_path() == cache / "replay_packs";
}

[[nodiscard]] inline std::filesystem::path
replayPackStageRoot(std::filesystem::path const& cache, std::uint32_t nonce) {
    return cache / "replay_packs" / std::format("{:08x}", nonce);
}

[[nodiscard]] inline std::filesystem::path
replayPackStageDestination(std::filesystem::path const& root, std::filesystem::path const& source) {
    return root / "embedded" / source.filename();
}

[[nodiscard]] constexpr bool shouldRollbackReplayPackStage(ReplayPackMountKind kind, bool mounted) noexcept {
    return kind == ReplayPackMountKind::CacheFallback && !mounted;
}

// Pack worker thread: zips each loaded pack into <recordDir>/resource_packs/<folder>.zip.
EmbedJobResult embedServerPacks(
    std::filesystem::path const& recordDir,
    ServerPackSnapshot const&    snapshot,
    std::atomic<bool> const*     stopRequested = nullptr
);

// Before export: zips announced packs that were never embedded from the recorded cache directories.
// Returns how many announced packs are still missing afterwards.
size_t completeServerPacks(std::filesystem::path const& recordDir);

// Export thread: clones each pack zip (or leftover pack directory) into resource_packs/<folder>/... of dest.
// Throws on an invalid index or incomplete pack so the caller can discard the archive and retain staging.
[[nodiscard]] PackExportStats
writeReplayResourcePacks(playback::io::ArchiveEntryWriter& writer, std::filesystem::path const& recordDir);

// Independent of AsyncArchiveWriter so pack I/O cannot stall chunk writes.
class PackEmbedWorker {
public:
    explicit PackEmbedWorker(std::filesystem::path recordDir);
    ~PackEmbedWorker();

    PackEmbedWorker(PackEmbedWorker const&)            = delete;
    PackEmbedWorker& operator=(PackEmbedWorker const&) = delete;
    PackEmbedWorker(PackEmbedWorker&&)                 = delete;
    PackEmbedWorker& operator=(PackEmbedWorker&&)      = delete;

    void submit(ServerPackSnapshot snapshot);

    // Runs the queued jobs to completion, then stops the thread.
    void finish();

    // Drops queued jobs, stops the running one and removes its partial zip.
    void cancel();

private:
    void workerLoop();

    std::filesystem::path           mRecordDir;
    std::mutex                      mMutex;
    std::condition_variable         mCv;
    std::vector<ServerPackSnapshot> mQueue;
    std::string                     mLastSignature;
    bool                            mFinishing{false};
    bool                            mCancelled{false};
    std::atomic<bool>               mStopRequested{false};
    std::thread                     mThread;
};

// Reads and parses resource_packs/index.json inside replayFile with a maxBytes size guard.
[[nodiscard]] EmbeddedPackIndexReadResult readEmbeddedPackIndex(
    std::filesystem::path const& replayFile,
    std::size_t                  maxBytes = kMaxEmbeddedPackIndexBytes
);

// Inspects resource_packs/index.json inside replayFile. Returns nullopt if the archive
// lacks resource_packs/index.json or indexes zero folders; throws std::runtime_error if unreadable, too large, or malformed.
[[nodiscard]] std::optional<InspectedEmbeddedPacks> inspectReplayEmbeddedPacks(std::filesystem::path const& replayFile);

// Reuses <sharedTempDir>/replay_cache/<cacheKey> or extracts embedded packs in parallel into
// <sharedTempDir>/replay_packs/<8hex>/embedded and validates manifest.json per folder.
// Returns nullopt if zero valid pack manifests remain.
[[nodiscard]] std::optional<PreparedPackMount> materializeReplayPackMount(
    std::filesystem::path const&  replayFile,
    InspectedEmbeddedPacks const& inspected,
    std::filesystem::path const&  sharedTempDir
);

// Convenience helper calling inspectReplayEmbeddedPacks then materializeReplayPackMount.
[[nodiscard]] std::optional<PreparedPackMount>
prepareReplayPackMount(std::filesystem::path const& replayFile, std::filesystem::path const& sharedTempDir);

// Moves a valid mount into <sharedTempDir>/replay_cache/<key>, writes complete, and prunes LRU to 3 entries,
// or deletes mountDir on failure.
void releaseReplayPackMount(std::filesystem::path const& mountDir, std::filesystem::path const& sharedTempDir);

} // namespace playback::core::io::packs
