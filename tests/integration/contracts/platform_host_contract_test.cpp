#include "playback/configuration/ConfigStore.h"
#include "playback/game/PlatformHost.h"
#include "playback/game/System.h"
#include "playback/io/FilePublication.h"
#include "playback/ui/HostUi.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "fakes/FakeGame.h"
#include "testing/scoped_temp_dir.h"
#include "testing/test_framework.h"

namespace playback::io {
namespace {

using playback::testing::ScopedTempDir;

std::string readContents(std::filesystem::path const& path) {
    std::ifstream input(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(input), {});
}

using FileHandle = std::unique_ptr<std::FILE, decltype(&std::fclose)>;

TEST(PlatformHostContractTest, PublishFileNoReplacePreservesBothFilesOnCollision) {
    ScopedTempDir   temp("publish_file");
    auto const      source = temp.child("pending");
    auto const      target = temp.child("published");
    std::error_code ec;
    std::ofstream(source, std::ios::binary) << "incoming";
    std::ofstream(target, std::ios::binary) << "original";

    EXPECT_FALSE(publishFileNoReplace(source, target, ec));
    EXPECT_EQ(ec, std::errc::file_exists);
    EXPECT_EQ(readContents(target), "original");
    EXPECT_EQ(readContents(source), "incoming");
}

TEST(PlatformHostContractTest, MissingSourceNeverLeavesAnEmptyPublishedOrMovedFile) {
    ScopedTempDir   temp("missing_source");
    auto const      source = temp.child("missing");
    auto const      target = temp.child("destination");
    std::error_code ec;
    EXPECT_FALSE(publishFileNoReplace(source, target, ec));
    EXPECT_TRUE(ec);
    EXPECT_FALSE(std::filesystem::exists(target));

    ec.clear();
    EXPECT_FALSE(moveFileNoReplace(source, target, ec));
    EXPECT_TRUE(ec);
    EXPECT_FALSE(std::filesystem::exists(target));
}

TEST(PlatformHostContractTest, PublishDirectoryNoReplaceDoesNotMergeIntoExistingDirectory) {
    ScopedTempDir   temp("publish_directory");
    auto const      source = temp.child("pending");
    auto const      target = temp.child("published");
    std::error_code ec;
    ASSERT_TRUE(std::filesystem::create_directory(source));
    ASSERT_TRUE(std::filesystem::create_directory(target));
    std::ofstream(source / "new", std::ios::binary) << "incoming";
    std::ofstream(target / "keep", std::ios::binary) << "original";

    EXPECT_FALSE(publishDirectoryNoReplace(source, target, ec));
    EXPECT_EQ(ec, std::errc::file_exists);
    EXPECT_EQ(readContents(target / "keep"), "original");
    EXPECT_FALSE(std::filesystem::exists(target / "new"));
    EXPECT_EQ(readContents(source / "new"), "incoming");
}

TEST(PlatformHostContractTest, ExclusiveBinaryCreateDoesNotTruncateExistingFile) {
    ScopedTempDir     temp("exclusive_create");
    auto const        path = temp.child("output.bin");
    std::error_code   ec   = std::make_error_code(std::errc::io_error);
    std::string const bytes("a\0\nb", 4);
    {
        FileHandle file(openExclusiveBinaryFile(path, ec), &std::fclose);
        ASSERT_TRUE(file);
        EXPECT_FALSE(ec);
        ASSERT_EQ(std::fwrite(bytes.data(), 1, bytes.size(), file.get()), bytes.size());
    }
    FileHandle duplicate(openExclusiveBinaryFile(path, ec), &std::fclose);
    EXPECT_FALSE(duplicate);
    EXPECT_EQ(ec, std::errc::file_exists);
    EXPECT_EQ(readContents(path), bytes);
}

TEST(PlatformHostContractTest, MovePreservesCollisionAndRemovesSourceOnSuccess) {
    ScopedTempDir temp("move_collision");
    auto const    source = temp.child("pending");
    auto const    target = temp.child("published");
    std::ofstream(source) << "incoming";
    std::ofstream(target) << "original";
    std::error_code ec;
    EXPECT_FALSE(moveFileNoReplace(source, target, ec));
    EXPECT_EQ(ec, std::errc::file_exists);
    EXPECT_EQ(readContents(source), "incoming");
    EXPECT_EQ(readContents(target), "original");
    ASSERT_TRUE(std::filesystem::remove(target));
    ASSERT_TRUE(moveFileNoReplace(source, target, ec));
    EXPECT_FALSE(ec);
    EXPECT_FALSE(std::filesystem::exists(source));
    EXPECT_EQ(readContents(target), "incoming");
}

TEST(PlatformHostContractTest, StorageVersionAndLoggingUseTheSuppliedContext) {
    ScopedTempDir                 temp("platform_host_dirs");
    game::fake::ScopedFakeContext ctx;
    game::StoragePaths            paths;
    paths.root    = temp.path().string();
    paths.replays = temp.child("replays").string();
    paths.config  = temp.child("config").string();
    paths.cache = temp.child("cache").string();
    paths.worldsRoot = temp.child("worlds").string();
    paths.exports = temp.child("exports").string();
    game::fake::setStoragePaths(ctx, paths);
    game::fake::setGameVersion(ctx, "1.26.60");
    game::fake::setRecordingInputs(ctx, {.protocolVersion = 944});
    auto const result = game::system::storagePaths(ctx);
    ASSERT_TRUE(game::isOk(result));
    EXPECT_EQ(std::get<0>(result).root, paths.root);
    EXPECT_EQ(std::get<0>(result).config, paths.config);
    EXPECT_EQ(std::get<0>(result).replays, paths.replays);
    EXPECT_EQ(game::system::gameVersion(ctx), "1.26.60");
    EXPECT_EQ(game::system::protocolVersion(ctx), 944);
    game::system::log(ctx, game::LogLevel::Info, "plain message");
    game::system::log(ctx, game::LogLevel::Debug, "debug 1");
    game::system::log(ctx, game::LogLevel::Warn, "warn alpha");
    game::system::log(ctx, game::LogLevel::Error, "err 99");
    EXPECT_EQ(
        game::fake::logMessages(ctx),
        (std::vector<std::string>{"plain message", "debug 1", "warn alpha", "err 99"})
    );

    game::ISystemCap& system = game::host(ctx).system();
    game::PlatformHost const platform(game::host(ctx));
    EXPECT_EQ(&platform.system(), &system);
    auto const messages = game::fake::logMessages(ctx);
    auto expected = messages;
    for (auto* cap : {&system, &platform.system()}) {
        auto const actual = cap->storagePaths();
        ASSERT_TRUE(game::isOk(actual));
        auto const& observed = std::get<0>(actual);
        auto const& forwarded = std::get<0>(result);
        EXPECT_EQ(observed.root, forwarded.root);
        EXPECT_EQ(observed.replays, forwarded.replays);
        EXPECT_EQ(observed.config, forwarded.config);
        EXPECT_EQ(observed.cache, forwarded.cache);
        EXPECT_EQ(observed.worldsRoot, forwarded.worldsRoot);
        EXPECT_EQ(observed.exports, forwarded.exports);
        EXPECT_EQ(cap->gameVersion(), game::system::gameVersion(ctx));
        EXPECT_EQ(cap->protocolVersion(), game::system::protocolVersion(ctx));
        cap->log(game::LogLevel::Info, "plain message");
        cap->log(game::LogLevel::Debug, "debug 1");
        cap->log(game::LogLevel::Warn, "warn alpha");
        cap->log(game::LogLevel::Error, "err 99");
        expected.insert(expected.end(), messages.begin(), messages.end());
        EXPECT_EQ(game::fake::logMessages(ctx), expected);
    }
}

TEST(PlatformHostContractTest, TraitsFilePickerRevealAndDeferredClose) {
    struct RestoreHost {
        game::fake::HostState saved = game::fake::hostState();
        ~RestoreHost() { game::fake::setHostState(std::move(saved)); }
    } restore;
    ScopedTempDir         temp("platform_host_ops");
    game::fake::HostState host;
    host.traits.defaultInputMode    = core::ui::InputMode::Touch;
    host.traits.supportsRevealPath  = true;
    host.traits.usesOverlayViewport = true;
    host.fonts.iconFont             = temp.child("fonts/icons.ttf");
    host.pickResult                 = temp.child("picked/sample.playback");
    game::fake::setHostState(host);
    EXPECT_EQ(ui::traits().defaultInputMode, core::ui::InputMode::Touch);
    EXPECT_TRUE(ui::traits().usesOverlayViewport);
    EXPECT_EQ(ui::uiFontPaths().iconFont, host.fonts.iconFont);
    std::optional<std::filesystem::path> received;
    ui::requestFilePick(
        {.title = "Choose Replay", .initialDir = temp.path(), .filters = {{"Replay", {".playback"}}}},
        [&](auto chosen) { received = std::move(chosen); }
    );
    EXPECT_EQ(received, host.pickResult);
    EXPECT_TRUE(ui::revealPath(temp.child("data/replays")));
    EXPECT_FALSE(ui::requestDeferredWindowClose());
    auto const observed = game::fake::hostState();
    ASSERT_TRUE(observed.lastPick);
    EXPECT_EQ(observed.lastPick->title, "Choose Replay");
    EXPECT_EQ(observed.revealed, temp.child("data/replays"));
    EXPECT_TRUE(observed.closeRequested);
}
TEST(ConfigStoreIntegrationTest, SavesLoadsConfigFileAndScaffoldsWorkspaceDirectories) {
    ScopedTempDir temp("config_store_integration");

    auto const dataDir   = temp.child("data");
    auto const configDir = temp.child("config");
    playback::configuration::ensureWorkspaceDirectories(dataDir, configDir);

    EXPECT_TRUE(std::filesystem::is_directory(dataDir));
    EXPECT_TRUE(std::filesystem::is_directory(dataDir / "replays"));
    EXPECT_TRUE(std::filesystem::is_directory(dataDir / "projects"));
    EXPECT_TRUE(std::filesystem::is_directory(dataDir / "exports"));
    EXPECT_TRUE(std::filesystem::is_directory(configDir));

    playback::configuration::Config cfg;
    cfg.locale                             = "en_US";
    cfg.command.record.enabled             = false;
    cfg.command.record.command             = "rec";
    cfg.record.embedServerPacks            = false;
    cfg.record.localPlayerUpdatesPerSecond = 60;
    cfg.record.indicatorPosition           = playback::configuration::RecordingIndicatorPosition::TopLeft;
    cfg.replay.disableServerResourcePacks  = true;
    cfg.replay.ignoredCustomPackets        = {"mod:a", "mod:b"};

    auto const nestedConfigPath = temp.child("nested/config.json");
    EXPECT_TRUE(playback::configuration::saveConfigFile(nestedConfigPath, cfg));

    playback::configuration::Config loaded;
    EXPECT_TRUE(playback::configuration::loadConfigFile(nestedConfigPath, loaded));
    EXPECT_EQ(loaded.version, cfg.version);
    EXPECT_EQ(loaded.locale, cfg.locale);
    EXPECT_EQ(loaded.command.record.enabled, cfg.command.record.enabled);
    EXPECT_EQ(loaded.command.record.command, cfg.command.record.command);
    EXPECT_EQ(loaded.record.embedServerPacks, cfg.record.embedServerPacks);
    EXPECT_EQ(loaded.record.localPlayerUpdatesPerSecond, cfg.record.localPlayerUpdatesPerSecond);
    EXPECT_EQ(loaded.record.indicatorPosition, cfg.record.indicatorPosition);
    EXPECT_EQ(loaded.replay.disableServerResourcePacks, cfg.replay.disableServerResourcePacks);
    EXPECT_EQ(loaded.replay.ignoredCustomPackets, cfg.replay.ignoredCustomPackets);

    EXPECT_FALSE(playback::configuration::loadConfigFile(temp.child("missing.json"), loaded));
}

} // namespace
} // namespace playback::io
