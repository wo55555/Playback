#include "playback/io/ReplayLibrary.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "playback/core/format/PlaybackArchiveLimits.h"
#include "playback/core/format/PlaybackMeta.h"
#include "playback/core/util/PathUtf8.h"
#include "playback/platform/io/LibzipArchive.h"
#include "playback/ports/PlatformHost.h"
#include "playback/ports/ZipArchive.h"
#include "playback/utils/PathUtils.h"

#include "testing/builders/test_data_builders.h"
#include "testing/fakes/fake_platform_host.h"
#include "testing/scoped_temp_dir.h"
#include "testing/test_framework.h"

namespace playback {
namespace {

using core::format::PlaybackMeta;
using core::format::ReplayCompatibilityMode;
using core::util::utf8ToPath;
using io::ReplayLibrary;
using io::ReplaySort;
using io::ReplaySummary;
using platform::io::LibzipArchive;
using ports::IZipArchive;
using ports::ZipWriteEntry;
using testing::ScopedTempDir;
using testing::builders::makeSampleMeta;
using testing::fakes::FakePlatformHost;
using testing::fakes::ScopedFakePlatformHost;
using utils::PathUtils;

class ScopedLibzipPort {
public:
    ScopedLibzipPort() noexcept
    : mHadPrevious(ports::hasZipArchive()),
      mPrevious(mHadPrevious ? &ports::zipArchive() : nullptr) {
        ports::setZipArchive(&mArchive);
    }

    ~ScopedLibzipPort() { ports::setZipArchive(mHadPrevious ? mPrevious : nullptr); }

    ScopedLibzipPort(ScopedLibzipPort const&)            = delete;
    ScopedLibzipPort& operator=(ScopedLibzipPort const&) = delete;

    [[nodiscard]] LibzipArchive& get() noexcept { return mArchive; }

private:
    LibzipArchive mArchive;
    bool          mHadPrevious{false};
    IZipArchive*  mPrevious{nullptr};
};

[[nodiscard]] std::vector<uint8_t> toBytes(std::string_view text) {
    return {reinterpret_cast<uint8_t const*>(text.data()), reinterpret_cast<uint8_t const*>(text.data()) + text.size()};
}

void writePlaybackArchive(
    LibzipArchive const&         zip,
    std::filesystem::path const& path,
    PlaybackMeta const&          meta,
    std::vector<uint8_t> const&  iconPng = {}
) {
    std::vector<ZipWriteEntry> entries;
    entries.push_back(ZipWriteEntry{"metadata.json", toBytes(meta.toJson())});
    entries.push_back(ZipWriteEntry{"chunk_0.bin", toBytes("stub_chunk")});
    if (!iconPng.empty()) {
        entries.push_back(ZipWriteEntry{"icon.png", iconPng});
    }
    std::string err;
    ASSERT_TRUE(zip.writeArchive(path, entries, err)) << err;
}

void writeRawBytes(std::filesystem::path const& path, std::string_view content) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.flush();
}

std::string readRawBytes(std::filesystem::path const& path) {
    std::ifstream input(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(input), {});
}

struct ScopedRenameHook {
    // Standalone integration tests have no native host to supply the local no-replace rename.
    static bool
    renameLocal(std::filesystem::path const& from, std::filesystem::path const& to, std::error_code& ec) noexcept {
        if (std::filesystem::exists(to, ec)) {
            ec = std::make_error_code(std::errc::file_exists);
            return false;
        }
        std::filesystem::rename(from, to, ec);
        return !ec;
    }

    explicit ScopedRenameHook(ports::RenameNoReplaceFn hook = renameLocal) { ports::setRenameNoReplaceHook(hook); }
    ~ScopedRenameHook() { ports::setRenameNoReplaceHook(nullptr); }
};

TEST(ReplayLibraryTest, DeleteRejectsStaleSizeOrModificationTimeAndPreservesReplacement) {
    ScopedTempDir          temp("delete_stale_archive");
    FakePlatformHost       host(temp.path());
    ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort       zipPort;
    auto const             archive = PathUtils::getReplaysDir() / "take.playback";
    writePlaybackArchive(zipPort.get(), archive, makeSampleMeta("Original"));
    auto const stale = ReplayLibrary::findReplay("take.playback");
    ASSERT_TRUE(stale.has_value());

    // Hold the timestamp constant so size alone must invalidate the selection.
    ASSERT_TRUE(std::filesystem::remove(archive));
    writePlaybackArchive(zipPort.get(), archive, makeSampleMeta("Replacement"), toBytes("new thumbnail"));
    std::filesystem::last_write_time(archive, stale->lastModified);
    ASSERT_EQ(std::filesystem::last_write_time(archive), stale->lastModified);
    ASSERT_NE(std::filesystem::file_size(archive), stale->fileSize);
    auto const  replacement = readRawBytes(archive);
    std::string err;
    EXPECT_FALSE(ReplayLibrary::deleteReplay(*stale, err));
    EXPECT_FALSE(err.empty());
    ASSERT_EQ(readRawBytes(archive), replacement);

    auto const refreshed = ReplayLibrary::findReplay("take.playback");
    ASSERT_TRUE(refreshed.has_value());
    ASSERT_EQ(refreshed->replayName, "Replacement");
    std::filesystem::last_write_time(archive, refreshed->lastModified - std::chrono::hours(1));
    ASSERT_NE(std::filesystem::last_write_time(archive), refreshed->lastModified);
    ASSERT_EQ(std::filesystem::file_size(archive), refreshed->fileSize);
    err.clear();
    EXPECT_FALSE(ReplayLibrary::deleteReplay(*refreshed, err));
    EXPECT_FALSE(err.empty());
    EXPECT_EQ(readRawBytes(archive), replacement);
}

TEST(ReplayLibraryTest, MissingExactPathOrFilenameDoesNotMatchDoubleExtensionSibling) {
    ScopedTempDir          temp("replay_exact_path");
    FakePlatformHost       host(temp.path());
    ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort       zipPort;
    auto const             dir = PathUtils::getReplaysDir();
    writePlaybackArchive(zipPort.get(), dir / "A.playback.playback", makeSampleMeta("Sibling", "1.26.60", 944));

    ASSERT_TRUE(ReplayLibrary::findReplay("A.playback.playback").has_value());
    EXPECT_FALSE(ReplayLibrary::findReplay(core::util::pathToUtf8(dir / "A.playback")).has_value());
    EXPECT_FALSE(ReplayLibrary::findReplay("A.playback").has_value());
}

TEST(ReplayLibraryTest, ListsAndRenamesReplayWithMetadataLargerThanOneMiB) {
    ScopedTempDir    temp("replay_large_metadata");
    FakePlatformHost host(temp.path());
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort       zipPort;
    auto                   meta = makeSampleMeta("Large", "1.26.60", 944);
    meta.worldName.assign(1536 * 1024, 'x');
    writePlaybackArchive(zipPort.get(), PathUtils::getReplaysDir() / "large.playback", meta);

    auto const replays = ReplayLibrary::loadReplays();
    ASSERT_EQ(replays.size(), 1u);
    ASSERT_TRUE(replays.front().canOpen) << replays.front().problem;
    EXPECT_EQ(replays.front().worldName.size(), meta.worldName.size());
    ScopedRenameHook hook;
    std::string      err;
    ASSERT_TRUE(ReplayLibrary::renameReplay(replays.front(), "Renamed", err)) << err;
    auto const renamed = ReplayLibrary::findReplay("Renamed.playback");
    ASSERT_TRUE(renamed.has_value());
    EXPECT_EQ(renamed->replayName, "Renamed");
    EXPECT_EQ(renamed->worldName.size(), meta.worldName.size());
}

TEST(ReplayLibraryTest, RenameRejectsMetadataGrowthPastLimitBeforeAnyMove) {
    ScopedTempDir          temp("rename_metadata_limit");
    FakePlatformHost       host(temp.path());
    ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort       zipPort;
    auto const             archive  = PathUtils::getReplaysDir() / "A.playback";
    auto const             projects = PathUtils::getProjectsDir();
    auto                   meta     = makeSampleMeta("A");
    auto const             limit    = core::format::kMaxArchiveMetaBytes;
    auto const             size     = meta.toJson().size();
    ASSERT_LT(size, limit);
    meta.worldName.append(limit - size, 'x');
    ASSERT_EQ(meta.toJson().size(), limit);
    writePlaybackArchive(zipPort.get(), archive, meta);
    writeRawBytes(projects / "A.pbproj", "original project");
    auto const original = readRawBytes(archive);
    auto const replay   = ReplayLibrary::findReplay("A.playback");
    ASSERT_TRUE(replay.has_value());
    ASSERT_EQ(replay->worldName.size(), meta.worldName.size());
    meta.name = "Edited";
    ASSERT_GT(meta.toJson().size(), limit);

    static int moveAttempts;
    moveAttempts = 0;
    ScopedRenameHook hook([](std::filesystem::path const&, std::filesystem::path const&, std::error_code& ec) noexcept {
        ++moveAttempts;
        ec = std::make_error_code(std::errc::io_error);
        return false;
    });
    std::string      err;
    EXPECT_FALSE(ReplayLibrary::renameReplay(*replay, meta.name, err));
    EXPECT_FALSE(err.empty());
    EXPECT_EQ(moveAttempts, 0);
    EXPECT_EQ(readRawBytes(archive), original);
    EXPECT_EQ(readRawBytes(projects / "A.pbproj"), "original project");
    EXPECT_FALSE(std::filesystem::exists(archive.parent_path() / "Edited.playback"));
    EXPECT_FALSE(std::filesystem::exists(projects / "Edited.pbproj"));
}

TEST(ReplayLibraryTest, RenameLegacyZipMovesProjectAndBothBackups) {
    ScopedTempDir          temp("rename_legacy_zip");
    FakePlatformHost       host(temp.path());
    ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort       zipPort;
    auto const             archive  = PathUtils::getReplaysDir() / "take.zip";
    auto const             projects = PathUtils::getProjectsDir();
    writePlaybackArchive(zipPort.get(), archive, makeSampleMeta("Take", "1.26.60", 944));
    for (std::string const suffix : {".pbproj", ".pbproj.old", ".pbproj.bak"}) {
        writeRawBytes(projects / ("take" + suffix), suffix);
    }

    auto const replay = ReplayLibrary::findReplay("take.zip");
    ASSERT_TRUE(replay.has_value());
    ScopedRenameHook hook;
    std::string      err;
    ASSERT_TRUE(ReplayLibrary::renameReplay(*replay, "Edited", err)) << err;
    EXPECT_FALSE(std::filesystem::exists(archive));
    auto const renamed = ReplayLibrary::findReplay("Edited.playback");
    ASSERT_TRUE(renamed.has_value());
    EXPECT_EQ(renamed->replayName, "Edited");
    for (std::string const suffix : {".pbproj", ".pbproj.old", ".pbproj.bak"}) {
        EXPECT_FALSE(std::filesystem::exists(projects / ("take" + suffix)));
        EXPECT_EQ(readRawBytes(projects / ("Edited" + suffix)), suffix);
    }
}

TEST(ReplayLibraryTest, LateBackupCollisionRollsBackLegacyZipAndProjectMoves) {
    ScopedTempDir          temp("rename_zip_rollback");
    FakePlatformHost       host(temp.path());
    ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort       zipPort;
    auto const             archive  = PathUtils::getReplaysDir() / "take.zip";
    auto const             projects = PathUtils::getProjectsDir();
    writePlaybackArchive(zipPort.get(), archive, makeSampleMeta("Take", "1.26.60", 944));
    auto const original = readRawBytes(archive);
    for (std::string const suffix : {".pbproj", ".pbproj.old", ".pbproj.bak"}) {
        writeRawBytes(projects / ("take" + suffix), suffix);
    }
    auto const replay = ReplayLibrary::findReplay("take.zip");
    ASSERT_TRUE(replay.has_value());

    // Claim the final destination after preflight, forcing rollback of already completed moves.
    ScopedRenameHook collision(
        [](std::filesystem::path const& from, std::filesystem::path const& to, std::error_code& ec) noexcept {
            if (to.filename() == "Edited.pbproj.bak") writeRawBytes(to, "other project");
            return ScopedRenameHook::renameLocal(from, to, ec);
        }
    );
    std::string err;
    EXPECT_FALSE(ReplayLibrary::renameReplay(*replay, "Edited", err));
    EXPECT_FALSE(err.empty());
    EXPECT_EQ(readRawBytes(archive), original);
    EXPECT_FALSE(std::filesystem::exists(PathUtils::getReplaysDir() / "Edited.playback"));
    for (std::string const suffix : {".pbproj", ".pbproj.old", ".pbproj.bak"}) {
        EXPECT_EQ(readRawBytes(projects / ("take" + suffix)), suffix);
    }
    EXPECT_FALSE(std::filesystem::exists(projects / "Edited.pbproj"));
    EXPECT_FALSE(std::filesystem::exists(projects / "Edited.pbproj.old"));
    EXPECT_EQ(readRawBytes(projects / "Edited.pbproj.bak"), "other project");
}

TEST(ReplayLibraryTest, LoadReplaysListsMultipleValidArchivesWithMetadataAndThumbnail) {
    ScopedTempDir    temp("replay_library_list");
    FakePlatformHost host(temp.path());
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort       zipPort;

    std::filesystem::path const replaysDir = PathUtils::getReplaysDir();
    std::vector<uint8_t> const  fakePng{0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A, 0x42};

    auto metaA       = makeSampleMeta("Alpha Run", "1.26.60", 944);
    metaA.worldName  = "Survival Base";
    metaA.totalTicks = 400;
    writePlaybackArchive(zipPort.get(), replaysDir / "alpha_run.playback", metaA, fakePng);

    auto metaB       = makeSampleMeta("Beta Castle", "1.26.60", 944);
    metaB.worldName  = "Creative Citadel";
    metaB.totalTicks = 1200;
    writePlaybackArchive(zipPort.get(), replaysDir / "beta_castle.playback", metaB);

    auto replays = ReplayLibrary::loadReplays();
    ASSERT_EQ(replays.size(), 2u);

    ReplayLibrary::sortReplays(replays, ReplaySort::ReplayName, false);
    EXPECT_EQ(replays[0].replayName, "Alpha Run");
    EXPECT_EQ(replays[0].worldName, "Survival Base");
    EXPECT_EQ(replays[0].totalTicks, 400);
    EXPECT_EQ(replays[0].compatibilityMode, ReplayCompatibilityMode::SameProtocol);
    EXPECT_TRUE(replays[0].canOpen);
    EXPECT_TRUE(replays[0].problem.empty());

    std::string const loadedThumb = ReplayLibrary::readThumbnailPng(replays[0].path);
    EXPECT_EQ(std::vector<uint8_t>(loadedThumb.begin(), loadedThumb.end()), fakePng);

    EXPECT_EQ(replays[1].replayName, "Beta Castle");
    EXPECT_TRUE(replays[1].canOpen);

    ReplayLibrary::sortReplays(replays, ReplaySort::Duration, true);
    EXPECT_EQ(replays[0].replayName, "Beta Castle");

    auto const filtered = ReplayLibrary::filterReplays(replays, "citadel");
    ASSERT_EQ(filtered.size(), 1u);
    EXPECT_EQ(filtered[0].replayName, "Beta Castle");
}

TEST(ReplayLibraryTest, HandlesUtf8CjkFilenamesAndFlagsCorruptArchives) {
    ScopedTempDir    temp("replay_library_cjk_corrupt");
    FakePlatformHost host(temp.path());
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort       zipPort;

    std::filesystem::path const replaysDir = temp.child("replays");

    // Valid CJK filename & metadata.
    auto cjkMeta      = makeSampleMeta("\xE7\xB2\xBE\xE5\xBD\xA9\xE5\x9B\x9E\xE6\x94\xBE", "1.26.60", 944);
    cjkMeta.worldName = "\xE4\xB8\xBB\xE4\xB8\x96\xE7\x95\x8C_\xE6\xB5\x8B\xE8\xAF\x95";
    writePlaybackArchive(
        zipPort.get(),
        replaysDir / utf8ToPath("\xE7\xB2\xBE\xE5\xBD\xA9\xE5\x9B\x9E\xE6\x94\xBE.playback"),
        cjkMeta
    );

    // Corrupt non-ZIP file with .playback extension.
    writeRawBytes(replaysDir / "corrupt_non_zip.playback", "not a valid zip stream");

    // Valid ZIP missing metadata.json.
    std::string err;
    ASSERT_TRUE(zipPort.get().writeArchive(
        replaysDir / "missing_meta.playback",
        {
            ZipWriteEntry{"chunk_0.bin", toBytes("data")}
    },
        err
    )) << err;

    // Incompatible protocolVersion (0).
    auto badVerMeta = makeSampleMeta("Incompatible Replay", "1.20.0", 0);
    writePlaybackArchive(zipPort.get(), replaysDir / "incompatible.playback", badVerMeta);

    // Non-.playback file must be ignored.
    writeRawBytes(replaysDir / "notes.txt", "ignore me");

    auto replays = ReplayLibrary::loadReplays(replaysDir);
    ASSERT_EQ(replays.size(), 4u);

    auto const findById = [&](std::string_view id) -> ReplaySummary const* {
        for (auto const& r : replays) {
            if (r.replayId == id) return &r;
        }
        return nullptr;
    };

    auto const* validCjk = findById("\xE7\xB2\xBE\xE5\xBD\xA9\xE5\x9B\x9E\xE6\x94\xBE.playback");
    ASSERT_TRUE(validCjk != nullptr);
    EXPECT_TRUE(validCjk->canOpen);
    EXPECT_EQ(validCjk->worldName, "\xE4\xB8\xBB\xE4\xB8\x96\xE7\x95\x8C_\xE6\xB5\x8B\xE8\xAF\x95");
    EXPECT_TRUE(validCjk->problem.empty());

    auto const* corrupt = findById("corrupt_non_zip.playback");
    ASSERT_TRUE(corrupt != nullptr);
    EXPECT_FALSE(corrupt->canOpen);
    EXPECT_FALSE(corrupt->problem.empty());

    auto const* missingMeta = findById("missing_meta.playback");
    ASSERT_TRUE(missingMeta != nullptr);
    EXPECT_FALSE(missingMeta->canOpen);
    EXPECT_FALSE(missingMeta->problem.empty());

    auto const* incompatible = findById("incompatible.playback");
    ASSERT_TRUE(incompatible != nullptr);
    EXPECT_FALSE(incompatible->canOpen);
    EXPECT_FALSE(incompatible->problem.empty());
}

TEST(ReplayLibraryTest, RenameImportAndDeleteThroughPublicApi) {
    ScopedTempDir    temp("replay_library_mutations");
    FakePlatformHost host(temp.path());
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort       zipPort;

    std::filesystem::path const replaysDir   = PathUtils::getReplaysDir();
    std::filesystem::path const originalPath = replaysDir / "original_clip.playback";
    auto const                  meta         = makeSampleMeta("Original Clip", "1.26.60", 944);
    writePlaybackArchive(zipPort.get(), originalPath, meta);

    auto const found = ReplayLibrary::findReplay("original_clip");
    ASSERT_TRUE(found.has_value());
    EXPECT_EQ(found->replayName, "Original Clip");

    // Rename updates metadata.json and renames file on disk.
    ScopedRenameHook hook;
    std::string      err;
    ASSERT_TRUE(ReplayLibrary::renameReplay(*found, "Renamed_\xE5\x9B\x9E\xE6\x94\xBE", err)) << err;
    EXPECT_FALSE(std::filesystem::exists(originalPath));
    std::filesystem::path const renamedPath = replaysDir / utf8ToPath("Renamed_\xE5\x9B\x9E\xE6\x94\xBE.playback");
    EXPECT_TRUE(std::filesystem::is_regular_file(renamedPath));

    auto const reloaded = ReplayLibrary::findReplay("Renamed_\xE5\x9B\x9E\xE6\x94\xBE.playback");
    ASSERT_TRUE(reloaded.has_value());
    EXPECT_EQ(reloaded->replayName, "Renamed_\xE5\x9B\x9E\xE6\x94\xBE");

    // Import an external .playback into replaysDir.
    std::filesystem::path const externalSource = temp.child("external/imported_clip.playback");
    writePlaybackArchive(zipPort.get(), externalSource, makeSampleMeta("Imported Clip", "1.26.60", 944));
    ASSERT_TRUE(ReplayLibrary::importReplay(externalSource, err)) << err;
    EXPECT_TRUE(std::filesystem::is_regular_file(replaysDir / "imported_clip.playback"));

    // Delete removes the replay file; repeating delete returns false with error.
    ASSERT_TRUE(ReplayLibrary::deleteReplay(*reloaded, err)) << err;
    EXPECT_FALSE(std::filesystem::exists(renamedPath));
    EXPECT_FALSE(ReplayLibrary::deleteReplay(*reloaded, err));
    EXPECT_FALSE(err.empty());
}

} // namespace
} // namespace playback
