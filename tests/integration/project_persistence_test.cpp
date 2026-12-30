#include "fakes/FakeGame.h"
#include "playback/core/format/ByteBuffer.h"
#include "playback/core/replay/BlockOverridePolicy.h"
#include "playback/exporting/ExportPresets.h"
#include "playback/exporting/ExportSession.h"
#include "playback/state/EditorController.h"
#include "playback/state/editing/ClipOps.h"
#include "playback/state/editing/ProjectStore.h"
#include "playback/utils/PathUtils.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#ifdef _WIN32
#include <share.h>
#endif

#include "playback/state/editing/models/EditorStateExt.h"
#include "playback/utils/PathUtf8.h"

#include "testing/builders/test_data_builders.h"
#include "testing/playback_archive_writer.h"
#include "testing/replay_tick_driver.h"
#include "testing/scoped_temp_dir.h"
#include "testing/test_framework.h"

namespace playback {
namespace {

using core::util::utf8ToPath;
using exporting::capturePreset;
using exporting::ExportContainer;
using exporting::ExportPreset;
using exporting::ExportPresetStore;
using exporting::ExportSettings;
using exporting::ExportVideoCodec;
using exporting::PresetLoadStatus;
using state::editing::ProjectStore;
using state::editing::model::CameraEntity;
using state::editing::model::CameraInterpolationType;
using state::editing::model::Clip;
using state::editing::model::EditorStateExt;
using state::editing::model::SkyMode;
using state::editing::model::TimeOfDayKeyframe;
using state::editing::model::WeatherKeyframe;
using state::editing::model::WeatherOverride;
using testing::ScopedTempDir;

struct TestStorage {
    game::StoragePaths previous = std::get<0>(game::system::storagePaths(game::activeContext()));
    explicit TestStorage(std::filesystem::path const& root) {
        game::fake::setStoragePaths(
            game::activeContext(),
            {core::util::pathToUtf8(root / "data"), core::util::pathToUtf8(root / "data/replays")}
        );
    }
    ~TestStorage() { game::fake::setStoragePaths(game::activeContext(), previous); }
};
using testing::builders::makeSampleCameraKeyframe;
using utils::PathUtils;

void writeRawFile(std::filesystem::path const& path, std::string_view content) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.flush();
}

void withUnreadableProject(std::filesystem::path const& target, auto&& check) {
#if defined(_WIN32)
    std::unique_ptr<std::FILE, decltype(&std::fclose)> lock(_wfsopen(target.c_str(), L"rb", _SH_DENYRD), &std::fclose);
    ASSERT_TRUE(lock != nullptr);
    check();
#else
    auto const permissions = std::filesystem::status(target).permissions();
    std::filesystem::permissions(target, std::filesystem::perms::none);
    if (std::ifstream(target, std::ios::binary)) {
        std::filesystem::permissions(target, permissions);
        SKIP_TEST() << "Process can bypass file read permissions";
    }
    check();
    std::filesystem::permissions(target, permissions);
#endif
}

[[nodiscard]] EditorStateExt makeSampleProject() {
    EditorStateExt project;
    project.projectName            = "Cinematic_\xE6\xB5\x8B\xE8\xAF\x95";
    project.totalTicks             = 480;
    project.currentTick            = 120;
    project.fps                    = 60.0f;
    project.exportInTick           = 20;
    project.exportOutTick          = 360;
    project.daytimeOverrideEnabled = true;
    project.daytimeOverrideTicks   = 13000;
    project.weatherOverride        = WeatherOverride::Rain;
    project.skyMode                = SkyMode::Solid;
    project.skyColor               = 0x112233;

    project.visibility.setHidden("player-uuid-1", true);
    project.visibility.setHidden("entity:42", true);
    project.visibility.hideHostileMobs = true;
    project.visibility.hideParticles   = true;

    CameraEntity cam;
    cam.id      = "cam_main";
    cam.name    = "Main Camera";
    cam.enabled = true;

    auto kf0 = makeSampleCameraKeyframe(0, 10.0f, 70.0f, -5.0f, 30.0f, -5.0f, 70.0f);
    auto kf1 = makeSampleCameraKeyframe(120, 40.0f, 82.0f, 25.0f, 110.0f, 12.0f, 55.0f);
    cam.keysByTick.insert(kf0);
    cam.keysByTick.insert(kf1);

    Clip clip;
    clip.id            = "clip_1";
    clip.replayFile    = "sample.playback";
    clip.inTick        = 0;
    clip.outTick       = 240;
    clip.trackTick     = 0;
    clip.name          = "Opening Shot";
    clip.exportEnabled = true;
    cam.clips.push_back(clip);
    project.cameras.push_back(cam);

    project.timeOfDayTrack.present         = true;
    project.timeOfDayTrack.keysByTick[0]   = TimeOfDayKeyframe{6000, CameraInterpolationType::Linear};
    project.timeOfDayTrack.keysByTick[120] = TimeOfDayKeyframe{18000, CameraInterpolationType::Smooth};

    project.weatherTrack.present        = true;
    project.weatherTrack.keysByTick[60] = WeatherKeyframe{WeatherOverride::Thunder};
    return project;
}

TEST(ProjectPersistenceTest, ProjectStoreSaveAndLoadRoundtripsFullProjectState) {
    ScopedTempDir               temp("project_store_roundtrip");
    EditorStateExt const        project     = makeSampleProject();
    std::filesystem::path const projectPath = temp.child("project.pbproj");

    std::string err;
    ASSERT_TRUE(ProjectStore::save(project, projectPath, err)) << err;
    EXPECT_TRUE(ProjectStore::exists(projectPath));

    EditorStateExt loaded;
    ASSERT_TRUE(ProjectStore::load(projectPath, loaded, err)) << err;
    EXPECT_EQ(loaded.projectName, project.projectName);
    EXPECT_EQ(loaded.totalTicks, 480);
    EXPECT_EQ(loaded.currentTick, 120);
    EXPECT_EQ(loaded.exportInTick, 20);
    EXPECT_EQ(loaded.exportOutTick, 360);
    EXPECT_TRUE(loaded.daytimeOverrideEnabled);
    EXPECT_EQ(loaded.daytimeOverrideTicks, 13000);
    EXPECT_EQ(loaded.weatherOverride, WeatherOverride::Rain);
    EXPECT_EQ(loaded.skyMode, SkyMode::Solid);
    EXPECT_EQ(loaded.skyColor, 0x112233);

    EXPECT_TRUE(loaded.visibility.isHidden("player-uuid-1"));
    EXPECT_TRUE(loaded.visibility.isHidden("entity:42"));
    EXPECT_TRUE(loaded.visibility.hideHostileMobs);
    EXPECT_TRUE(loaded.visibility.hideParticles);

    ASSERT_EQ(loaded.cameras.size(), 1u);
    EXPECT_EQ(loaded.cameras[0].id, "cam_main");
    ASSERT_EQ(loaded.cameras[0].keysByTick.size(), 2u);
    EXPECT_NEAR(loaded.cameras[0].keysByTick.at(120).position.x, 40.0f, 1e-4f);
    EXPECT_NEAR(loaded.cameras[0].keysByTick.at(120).fov, 55.0f, 1e-4f);
    ASSERT_EQ(loaded.cameras[0].clips.size(), 1u);
    EXPECT_EQ(loaded.cameras[0].clips[0].name, "Opening Shot");

    ASSERT_EQ(loaded.timeOfDayTrack.keysByTick.size(), 2u);
    EXPECT_EQ(loaded.timeOfDayTrack.keysByTick.at(120).timeOfDay, 18000);
    ASSERT_EQ(loaded.weatherTrack.keysByTick.size(), 1u);
    EXPECT_EQ(loaded.weatherTrack.keysByTick.at(60).weather, WeatherOverride::Thunder);
}

TEST(ProjectPersistenceTest, LocalBlockOverridesSurviveEditorReloadAndStopFilteringAfterClear) {
    ScopedTempDir              temp("editor_block_overrides");
    TestStorage                host(temp.path());
    testing::ReplayTestContext fixture;
    auto&                      ctx = fixture.ctx;
    game::StoragePaths         paths;
    paths.worldsRoot = core::util::pathToUtf8(temp.child("worlds"));
    paths.cache      = core::util::pathToUtf8(temp.child("cache"));
    game::fake::setStoragePaths(ctx, paths);

    core::model::BlockOverrideEntry const edit{0, 3, 65, -7, 1u, "minecraft:water[liquid_depth=2]", 0x80000001u};
    auto const update = [&](uint32_t layer) {
        core::format::ByteBuffer bytes;
        bytes.writeVarInt(edit.x);
        bytes.writeVarInt(edit.y);
        bytes.writeVarInt(edit.z);
        bytes.writeUnsignedVarInt(55u);
        bytes.writeUnsignedVarInt(3u);
        bytes.writeUnsignedVarInt(layer);
        return std::string(bytes.view());
    };
    auto const matching   = update(edit.layer);
    auto const otherLayer = update(0u);
    auto const archive    = temp.child("blocks.playback");
    auto const project    = ProjectStore::defaultProjectPath(core::util::pathToUtf8(archive));
    core::format::PlaybackArchiveWriter   writer;
    core::format::PlaybackSnapshotContext initial{};
    initial.dimensionName = "overworld";
    writer.begin({"Blocks", "1.26.60", 944}, initial);
    for (int tick = 0; tick < 20; ++tick) {
        if (tick == 4 || tick == 12) {
            writer.recordPacket(core::protocol::PacketIds::UpdateBlock, matching);
            writer.recordPacket(core::protocol::PacketIds::UpdateBlock, otherLayer);
        }
        writer.recordTick();
    }
    std::string err;
    ASSERT_TRUE(writer.finishAndSave(archive, &err)) << err;

    core::replay::Replayer   replay(ctx);
    exporting::ExportSession exports(ctx, replay);
    state::EditorContext     context(replay);
    state::EditorController  editor(context, replay, exports);
    struct ScopedListenerReset {
        ~ScopedListenerReset() { core::replay::setLocalBlockOverrideListener({}); }
    } listenerReset;
    ASSERT_TRUE(replay.start(archive));
    testing::makeReadyReplayWorld(replay);
    auto const pump = [&] {
        while (game::fake::runNextTask(ctx)) {}
        testing::driveTick(replay);
        testing::driveUpdate(replay);
        while (game::fake::runNextTask(ctx)) {}
    };
    for (int i = 0; i < 16 && replay.isSeekDrainPending(); ++i) pump();
    ASSERT_TRUE(replay.isReplayWorldReady());
    editor.tick(true);
    core::replay::notifyLocalBlockOverride(edit);
    editor.tick(true);
    editor.flushProject();
    EditorStateExt saved;
    ASSERT_TRUE(ProjectStore::load(project, saved, err)) << err;
    ASSERT_EQ(saved.blockOverrides.entries.size(), 1u);
    EXPECT_EQ(saved.blockOverrides.entries.front(), edit);

    // Replay the same pair of updates before and after clearing the persisted scene.
    for (bool enabled : {true, false}) {
        editor.reset();
        if (!enabled) {
            saved.blockOverrides.clear();
            state::editing::ClipOps::syncActiveSceneFromWorking(saved);
            ASSERT_TRUE(ProjectStore::save(saved, project, err)) << err;
            std::ifstream input(project, std::ios::binary);
            ASSERT_TRUE(input.is_open());
            std::string const json(std::istreambuf_iterator<char>(input), {});
            EXPECT_EQ(json.find("\"blockOverrides\""), std::string::npos);
        }
        game::fake::clearTrace(ctx);
        editor.tick(true);
        auto const loaded = context.snapshot().project;
        ASSERT_NE(loaded, nullptr);
        EXPECT_EQ(loaded->blockOverrides, saved.blockOverrides);
        auto const blocks = game::fake::tracePersistentBlocks(ctx);
        if (enabled) {
            ASSERT_EQ(blocks.size(), 1u);
            EXPECT_EQ(blocks.front().x, edit.x);
            EXPECT_EQ(blocks.front().y, edit.y);
            EXPECT_EQ(blocks.front().z, edit.z);
            EXPECT_EQ(blocks.front().layer, edit.layer);
            EXPECT_EQ(blocks.front().blockNbt, core::replay::encodeCanonicalBlockNbt(edit.canonical));
        }

        int const target = enabled ? 8 : 16;
        ASSERT_TRUE(replay.setPaused(false));
        for (int i = 0; i < 40 && replay.appliedTick() < target; ++i) pump();
        ASSERT_EQ(replay.appliedTick(), target);
        ASSERT_TRUE(replay.setPaused(true));
        pump();
        std::vector<std::string> updates;
        for (auto const& packet : game::fake::traceSentPackets(ctx)) {
            if (packet.packetId == core::protocol::PacketIds::UpdateBlock) updates.push_back(packet.payload);
        }
        if (enabled) {
            EXPECT_EQ(updates, std::vector<std::string>{otherLayer});
        } else {
            EXPECT_TRUE(game::fake::tracePersistentBlocks(ctx).empty());
            EXPECT_EQ(updates, (std::vector<std::string>{matching, otherLayer}));
        }
    }
    editor.reset();
}

TEST(ProjectPersistenceTest, SameStemArchivesResolveToIndependentProjects) {
    ScopedTempDir temp("same_stem_projects");
    TestStorage   host(temp.path());
    auto const    playback = core::util::pathToUtf8(temp.child("take.playback"));
    auto const    zip      = core::util::pathToUtf8(temp.child("take.zip"));
    writeRawFile(utf8ToPath(playback), "playback");
    writeRawFile(utf8ToPath(zip), "zip");
    auto const playbackProject = ProjectStore::defaultProjectPath(playback);
    auto const zipProject      = ProjectStore::defaultProjectPath(zip);
    ASSERT_NE(playbackProject, zipProject);
    std::string err;
    ASSERT_TRUE(ProjectStore::save(makeSampleProject(), playbackProject, err)) << err;
    EXPECT_TRUE(ProjectStore::projectPathForLoad(zip).empty());
    ASSERT_TRUE(ProjectStore::save(makeSampleProject(), zipProject, err)) << err;
    EXPECT_EQ(ProjectStore::projectPathForLoad(zip), zipProject);
    EXPECT_EQ(ProjectStore::projectPathForLoad(playback), playbackProject);
}

TEST(ProjectPersistenceTest, ZipAndPlaybackWithZipInItsStemKeepDistinctEdits) {
    ScopedTempDir temp("zip_project_namespace");
    TestStorage   host(temp.path());
    auto const    zip      = core::util::pathToUtf8(temp.child("take.zip"));
    auto const    playback = core::util::pathToUtf8(temp.child("take.zip.playback"));
    writeRawFile(utf8ToPath(zip), "zip");
    writeRawFile(utf8ToPath(playback), "playback");
    auto const zipProject      = ProjectStore::defaultProjectPath(zip);
    auto const playbackProject = ProjectStore::defaultProjectPath(playback);
    ASSERT_EQ(zipProject, PathUtils::getProjectsDir() / "zip-projects" / "take.zip.pbproj");
    ASSERT_EQ(playbackProject, PathUtils::getProjectsDir() / "take.zip.pbproj");

    std::string err;
    auto        project = makeSampleProject();
    project.projectName = "Zip edit";
    ASSERT_TRUE(ProjectStore::save(project, zipProject, err)) << err;
    project.projectName = "Playback edit";
    ASSERT_TRUE(ProjectStore::save(project, playbackProject, err)) << err;

    EditorStateExt loaded;
    ASSERT_TRUE(ProjectStore::load(ProjectStore::projectPathForLoad(zip), loaded, err)) << err;
    EXPECT_EQ(loaded.projectName, "Zip edit");
    ASSERT_TRUE(ProjectStore::load(ProjectStore::projectPathForLoad(playback), loaded, err)) << err;
    EXPECT_EQ(loaded.projectName, "Playback edit");
}

TEST(ProjectPersistenceTest, ProjectKeysPreserveArchiveExtensionCase) {
    ScopedTempDir temp("project_extension_case");
    TestStorage   host(temp.path());
    auto const    projects = PathUtils::getProjectsDir();

    // Compare keys lexically: a case-folding filesystem cannot hold both ZIP spellings.
    EXPECT_EQ(ProjectStore::defaultProjectPath("take.zip"), projects / "zip-projects" / "take.zip.pbproj");
    EXPECT_EQ(ProjectStore::defaultProjectPath("take.ZIP"), projects / "zip-projects" / "take.ZIP.pbproj");
    EXPECT_EQ(ProjectStore::defaultProjectPath("take.playback"), projects / "take.pbproj");
    EXPECT_EQ(ProjectStore::defaultProjectPath("take.PLAYBACK"), projects / "case-projects" / "take.PLAYBACK.pbproj");
}

TEST(ProjectPersistenceTest, LegacyZipLookupLoadsAndPlansMigrationOfPrimaryOrBackupAlone) {
    ScopedTempDir temp("zip_migration");
    TestStorage   host(temp.path());
    auto const    archive  = temp.child("take.zip");
    auto const    zip      = core::util::pathToUtf8(archive);
    auto const    projects = PathUtils::getProjectsDir();
    auto const    project  = makeSampleProject();
    writeRawFile(archive, "zip");
    for (auto const* name : {"take.zip.pbproj", "zip-projects/take.pbproj", "take.pbproj"}) {
        auto const legacy = projects / name;
        for (auto const* suffix : {"", ".old", ".bak"}) {
            auto const  file = std::filesystem::path(legacy).concat(suffix);
            std::string err;
            ASSERT_TRUE(ProjectStore::save(project, file, err)) << err;
            auto const source = ProjectStore::projectPathForLoad(zip);
            ASSERT_EQ(source, legacy);
            EditorStateExt loaded;
            ASSERT_TRUE(ProjectStore::load(source, loaded, err)) << err;
            EXPECT_EQ(loaded.projectName, project.projectName);

            auto const moves = ProjectStore::plannedRenameProjectMoves(archive, temp.child("edited.playback"));
            ASSERT_EQ(moves.size(), 1u);
            EXPECT_EQ(moves.front().first, file);
            EXPECT_EQ(moves.front().second, projects / (std::string("edited.pbproj") + suffix));
            ASSERT_TRUE(std::filesystem::remove(file));
        }
    }
}

TEST(ProjectPersistenceTest, LegacyZipLookupSkipsOnlyKeysOwnedByPlaybackSiblings) {
    ScopedTempDir temp("zip_sibling_keys");
    TestStorage   host(temp.path());
    auto const    archive  = temp.child("take.zip");
    auto const    zip      = core::util::pathToUtf8(archive);
    auto const    projects = PathUtils::getProjectsDir();
    writeRawFile(archive, "zip");
    writeRawFile(projects / "take.zip.pbproj.old", "named backup");
    writeRawFile(projects / "take.pbproj.bak", "flat backup");
    writeRawFile(temp.child("take.zip.playback"), "named owner");
    EXPECT_EQ(ProjectStore::projectPathForLoad(zip), projects / "take.pbproj");
    writeRawFile(temp.child("take.playback"), "flat owner");
    EXPECT_TRUE(ProjectStore::projectPathForLoad(zip).empty());
    EXPECT_TRUE(ProjectStore::plannedRenameProjectMoves(archive, temp.child("edited.playback")).empty());

    auto const zipOnly = projects / "zip-projects" / "take.pbproj";
    writeRawFile(zipOnly, "zip edit");
    EXPECT_EQ(ProjectStore::projectPathForLoad(zip), zipOnly);
}

TEST(ProjectPersistenceTest, LegacyZipLookupRequiresNoPlaybackSibling) {
    ScopedTempDir temp("zip_legacy_lookup");
    TestStorage   host(temp.path());
    auto const    zip    = core::util::pathToUtf8(temp.child("take.zip"));
    auto const    legacy = PathUtils::getProjectsDir() / "take.pbproj";
    writeRawFile(utf8ToPath(zip), "zip");
    std::string    err;
    auto const     project = makeSampleProject();
    EditorStateExt loaded;
    ASSERT_TRUE(ProjectStore::save(project, legacy, err)) << err;
    EXPECT_NE(ProjectStore::defaultProjectPath(zip), legacy);
    ASSERT_EQ(ProjectStore::projectPathForLoad(zip), legacy);
    ASSERT_TRUE(ProjectStore::load(ProjectStore::projectPathForLoad(zip), loaded, err)) << err;
    EXPECT_EQ(loaded.projectName, project.projectName);

    for (auto const* name : {"take.playback", "take.PlAyBaCk"}) {
        auto const sibling = temp.child(name);
        writeRawFile(sibling, "playback");
        EXPECT_TRUE(ProjectStore::projectPathForLoad(zip).empty());
        EXPECT_EQ(ProjectStore::projectPathForLoad(core::util::pathToUtf8(sibling)), legacy);
        ASSERT_TRUE(std::filesystem::remove(sibling));
    }
    EXPECT_EQ(ProjectStore::projectPathForLoad(zip), legacy);
}

TEST(ProjectPersistenceTest, PrimaryReadErrorDoesNotPromoteValidOldProject) {
    ScopedTempDir temp("project_read_error");
    TestStorage   host(temp.path());
    auto const    target = ProjectStore::defaultProjectPath("take.playback");
    auto const    backup = ProjectStore::backupPathFor(target);
    std::string   err;
    auto          project = makeSampleProject();
    project.projectName   = "Older";
    ASSERT_TRUE(ProjectStore::save(project, target, err)) << err;
    project.projectName = "Current";
    ASSERT_TRUE(ProjectStore::save(project, target, err)) << err;
    EditorStateExt loaded;
    ASSERT_TRUE(ProjectStore::load(backup, loaded, err)) << err;
    ASSERT_EQ(loaded.projectName, "Older");
    loaded.projectName = "Unchanged";
    withUnreadableProject(target, [&] {
        EXPECT_FALSE(ProjectStore::load(target, loaded, err));
        EXPECT_FALSE(err.empty());
        EXPECT_EQ(loaded.projectName, "Unchanged");
    });
    ASSERT_TRUE(ProjectStore::load(target, loaded, err)) << err;
    EXPECT_EQ(loaded.projectName, "Current");
}

TEST(ProjectPersistenceTest, RecoveryOfUnsavedEditsLeavesFailedLoadTargetAndBackupIntact) {
    ScopedTempDir temp("project_close_recovery");
    TestStorage   host(temp.path());
    auto const    target = ProjectStore::defaultProjectPath("take.playback");
    auto const    backup = ProjectStore::backupPathFor(target);
    writeRawFile(target, "{unreadable primary");
    writeRawFile(backup, "{unreadable backup");
    EditorStateExt loaded;
    std::string    err;
    ASSERT_FALSE(ProjectStore::load(target, loaded, err));

    auto edits          = makeSampleProject();
    edits.projectPath   = "take.playback";
    auto const recovery = ProjectStore::saveRecovery(edits, err);
    ASSERT_FALSE(recovery.empty()) << err;
    EXPECT_TRUE(ProjectStore::load(recovery, loaded, err)) << err;
    EXPECT_EQ(loaded.projectName, edits.projectName);
    std::ifstream primaryBytes(target, std::ios::binary);
    std::ifstream backupBytes(backup, std::ios::binary);
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(primaryBytes), {}), "{unreadable primary");
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(backupBytes), {}), "{unreadable backup");
    EXPECT_TRUE(std::filesystem::remove(recovery));
    EXPECT_TRUE(std::filesystem::remove(recovery.parent_path()));
}

TEST(ProjectPersistenceTest, SaveRefusesToReplaceUnreadableAutosaveTarget) {
    ScopedTempDir temp("unreadable_project");
    TestStorage   host(temp.path());
    auto const    target = ProjectStore::defaultProjectPath("take.playback");
    writeRawFile(target, "original contents");
    withUnreadableProject(target, [&] {
        auto const source = ProjectStore::projectPathForLoad("take.playback");
        ASSERT_EQ(source, target);
        EditorStateExt project;
        std::string    err;
        ASSERT_FALSE(ProjectStore::load(source, project, err));
        EXPECT_FALSE(err.empty());
        EXPECT_FALSE(ProjectStore::save(makeSampleProject(), target, err));
        EXPECT_FALSE(err.empty());
    });
    std::ifstream original(target, std::ios::binary);
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(original), {}), "original contents");
}

TEST(ProjectPersistenceTest, ProjectStoreHandlesUtf8PathsAndCreatesOldBackup) {
    ScopedTempDir               temp("project_store_utf8_backup");
    EditorStateExt              project = makeSampleProject();
    std::filesystem::path const projectPath =
        temp.child(utf8ToPath("\xE5\xB7\xA5\xE7\xA8\x8B_\xE7\x9B\xAE\xE5\xBD\x95/\xE9\xA1\xB9\xE7\x9B\xAE.pbproj"));

    std::string err;
    ASSERT_TRUE(ProjectStore::save(project, projectPath, err)) << err;
    EXPECT_TRUE(ProjectStore::exists(projectPath));

    EditorStateExt loaded;
    ASSERT_TRUE(ProjectStore::load(projectPath, loaded, err)) << err;
    EXPECT_EQ(loaded.projectName, project.projectName);
    EXPECT_EQ(loaded.totalTicks, 480);

    // Second save creates .old backup alongside primary.
    project.totalTicks = 600;
    ASSERT_TRUE(ProjectStore::save(project, projectPath, err)) << err;
    EXPECT_TRUE(ProjectStore::exists(ProjectStore::backupPathFor(projectPath)));
}

TEST(ProjectPersistenceTest, ProjectStoreRecoversFromBackupAndFailsCleanlyWhenCorrupt) {
    ScopedTempDir               temp("project_store_errors");
    std::filesystem::path const missingPath = temp.child("does_not_exist.pbproj");

    EXPECT_FALSE(ProjectStore::exists(missingPath));
    EditorStateExt loaded;
    std::string    err;
    EXPECT_FALSE(ProjectStore::load(missingPath, loaded, err));
    EXPECT_FALSE(err.empty());

    // Corrupt primary without backup fails cleanly.
    std::filesystem::path const corruptOnly = temp.child("corrupt_only.pbproj");
    writeRawFile(corruptOnly, "{not valid json");
    err.clear();
    EXPECT_FALSE(ProjectStore::load(corruptOnly, loaded, err));
    EXPECT_FALSE(err.empty());

    // Corrupt primary WITH valid .old backup recovers automatically from backup.
    std::filesystem::path const recoverablePath = temp.child("recoverable.pbproj");
    EditorStateExt              v1;
    v1.projectName = "BackupVersion";
    v1.totalTicks  = 111;
    ASSERT_TRUE(ProjectStore::save(v1, recoverablePath, err)) << err;

    EditorStateExt v2;
    v2.projectName = "PrimaryVersion";
    v2.totalTicks  = 222;
    ASSERT_TRUE(ProjectStore::save(v2, recoverablePath, err)) << err;
    ASSERT_TRUE(ProjectStore::exists(ProjectStore::backupPathFor(recoverablePath)));

    writeRawFile(recoverablePath, "{corrupted primary");
    EditorStateExt recovered;
    ASSERT_TRUE(ProjectStore::load(recoverablePath, recovered, err)) << err;
    EXPECT_EQ(recovered.projectName, "BackupVersion");
    EXPECT_EQ(recovered.totalTicks, 111);
}

TEST(ProjectPersistenceTest, LoadsOnlyValidBackupWhenPrimaryIsAbsent) {
    ScopedTempDir  temp("project_backup_only");
    auto const     path    = temp.child("missing.pbproj");
    auto const     backup  = ProjectStore::backupPathFor(path);
    auto const     project = makeSampleProject();
    std::string    err;
    EditorStateExt loaded;
    ASSERT_TRUE(ProjectStore::save(project, path, err)) << err;
    std::filesystem::rename(path, backup);
    ASSERT_TRUE(ProjectStore::load(path, loaded, err)) << err;
    EXPECT_TRUE(err.empty());
    EXPECT_EQ(loaded.projectName, project.projectName);
    EXPECT_EQ(loaded.totalTicks, project.totalTicks);

    auto const corrupt = temp.child("corrupt.pbproj");
    writeRawFile(ProjectStore::backupPathFor(corrupt), "{broken");
    EXPECT_FALSE(ProjectStore::load(corrupt, loaded, err));
    EXPECT_FALSE(err.empty());
}

TEST(ProjectPersistenceTest, SavePreservesValidBackupWhenPrimaryIsCorrupt) {
    ScopedTempDir  temp("project_save_after_corruption");
    auto const     path   = temp.child("project.pbproj");
    auto const     backup = ProjectStore::backupPathFor(path);
    EditorStateExt state;
    std::string    err;
    state.projectName = "Original";
    ASSERT_TRUE(ProjectStore::save(state, path, err)) << err;
    state.projectName = "Intermediate";
    ASSERT_TRUE(ProjectStore::save(state, path, err)) << err;
    ASSERT_TRUE(ProjectStore::exists(backup));
    writeRawFile(path, "{broken");

    state.projectName = "Replacement";
    ASSERT_TRUE(ProjectStore::save(state, path, err)) << err;
    std::ifstream preserved(temp.child("project.pbproj.unreadable.bak"), std::ios::binary);
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(preserved), {}), "{broken");
    EditorStateExt loaded;
    ASSERT_TRUE(ProjectStore::load(path, loaded, err)) << err;
    EXPECT_EQ(loaded.projectName, "Replacement");
    ASSERT_TRUE(ProjectStore::load(backup, loaded, err)) << err;
    EXPECT_EQ(loaded.projectName, "Original");
}

TEST(ProjectPersistenceTest, ExportPresetStoreSaveLoadDeleteAndCorruptFile) {
    ScopedTempDir               temp("export_preset_store");
    std::filesystem::path const presetFile = temp.child("config/export-presets.json");
    std::vector<std::string>    warnings;

    ExportPresetStore store(presetFile, [&](std::string const& msg) { warnings.push_back(msg); });
    ASSERT_TRUE(store.load());
    EXPECT_TRUE(store.presets().empty());

    ExportPreset first;
    first.name                 = "Cinematic 4K";
    first.container            = ExportContainer::Mov;
    first.videoCodec           = ExportVideoCodec::H265;
    first.resolutionX          = 3840;
    first.resolutionY          = 2160;
    first.frameRate            = {60, 1};
    std::string const added1Id = store.add(first).id;

    ExportPreset second;
    second.name        = "Cinematic 4K";
    second.resolutionX = 1280;
    second.resolutionY = 720;
    auto const added2  = store.add(second);
    EXPECT_EQ(added2.name, "Cinematic 4K (2)");

    EXPECT_TRUE(store.rename(added2.id, "Draft 720p"));
    store.recordThroughput(120'000'000.0);
    ASSERT_TRUE(store.save());

    // Reload from disk into a fresh store instance.
    ExportPresetStore reloaded(presetFile);
    ASSERT_TRUE(reloaded.load());
    ASSERT_EQ(reloaded.presets().size(), 2u);
    auto const* foundFirst = reloaded.find(added1Id);
    ASSERT_TRUE(foundFirst != nullptr);
    EXPECT_EQ(foundFirst->name, "Cinematic 4K");
    EXPECT_EQ(foundFirst->container, ExportContainer::Mov);
    EXPECT_EQ(foundFirst->videoCodec, ExportVideoCodec::H265);
    EXPECT_EQ(foundFirst->resolutionX, 3840u);
    EXPECT_EQ(foundFirst->resolutionY, 2160u);
    ASSERT_TRUE(reloaded.stats().pixelsPerSecond.has_value());
    EXPECT_NEAR(*reloaded.stats().pixelsPerSecond, 120'000'000.0, 1.0);

    // Delete one preset and verify persistence.
    ASSERT_TRUE(reloaded.remove(added1Id));
    ASSERT_TRUE(reloaded.save());

    ExportPresetStore afterDelete(presetFile);
    ASSERT_TRUE(afterDelete.load());
    ASSERT_EQ(afterDelete.presets().size(), 1u);
    EXPECT_EQ(afterDelete.presets()[0].name, "Draft 720p");

    // Corrupt preset file creates .bad copy, emits warning, and returns false.
    writeRawFile(presetFile, "{corrupt presets");
    ExportPresetStore corruptStore(presetFile, [&](std::string const& msg) { warnings.push_back(msg); });
    EXPECT_FALSE(corruptStore.load());
    EXPECT_TRUE(corruptStore.presets().empty());
    EXPECT_TRUE(std::filesystem::is_regular_file(std::filesystem::path(presetFile).concat(".bad")));
    EXPECT_FALSE(warnings.empty());
}

TEST(ExportPresetsTest, FailedReadBlocksStatsSavesUntilSuccessfulReload) {
    testing::ScopedTempDir temp;
    auto const             path = temp.child("export-presets.json");
    ExportPresetStore      store(path);
    ASSERT_TRUE(std::filesystem::create_directory(path));
    ASSERT_FALSE(store.load());
    EXPECT_EQ(store.loadStatus(), PresetLoadStatus::LoadFailed);
    ASSERT_TRUE(std::filesystem::remove(path));
    EXPECT_FALSE(store.load()); // A missing file on retry must not clear the failure.

    // Restore a readable, writable file while this store still has an empty collection.
    ExportPresetStore original(path);
    auto const        id = original.add(capturePreset(ExportSettings{}, "Saved clip")).id;
    ASSERT_TRUE(original.save());
    store.recordThroughput(1000.0);
    store.recordSize("h264", 500, 1000);
    EXPECT_FALSE(store.save());

    ASSERT_TRUE(store.load());
    EXPECT_EQ(store.loadStatus(), PresetLoadStatus::Loaded);
    ASSERT_NE(store.find(id), nullptr);
    EXPECT_EQ(store.find(id)->name, "Saved clip");
    EXPECT_EQ(store.stats().samples, 0u);
    EXPECT_TRUE(store.stats().sizeCorrection.empty());
    store.recordThroughput(2000.0);
    ASSERT_TRUE(store.save());
    ASSERT_TRUE(original.load());
    EXPECT_NE(original.find(id), nullptr);
    EXPECT_EQ(original.stats().samples, 1u);
}

TEST(ProjectPersistenceTest, PathUtilsResolvesDirectoriesWithTestStorage) {
    ScopedTempDir temp("path_utils_host");
    TestStorage   host(temp.path());

    EXPECT_EQ(PathUtils::getReplaysDir(), temp.child("data/replays"));
    EXPECT_EQ(PathUtils::getProjectsDir(), temp.child("data/projects"));
    EXPECT_EQ(PathUtils::getSharedTempDir(), temp.child("data/temp"));

    auto const tempJobDir = PathUtils::createTemp("export-job-1");
    EXPECT_EQ(tempJobDir, temp.child("data/temp/export-job-1"));
    EXPECT_TRUE(std::filesystem::is_directory(tempJobDir));

    auto const defaultProj = ProjectStore::defaultProjectPath("my_replay.playback");
    EXPECT_EQ(defaultProj, temp.child("data/projects/my_replay.pbproj").lexically_normal());
}

} // namespace
} // namespace playback
