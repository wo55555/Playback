#include "playback/configuration/ConfigStore.h"
#include "playback/ports/PlatformHost.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <utility>

#include "testing/fakes/fake_platform_host.h"
#include "testing/scoped_temp_dir.h"
#include "testing/test_framework.h"

namespace playback::ports {
namespace {

using playback::testing::ScopedTempDir;
using playback::testing::fakes::FakePlatformHost;
using playback::testing::fakes::ScopedFakePlatformHost;

class ScopedPlatformHostRestore {
public:
    ScopedPlatformHostRestore() noexcept : mPrevious(tryPlatformHost()) {}
    ~ScopedPlatformHostRestore() { setPlatformHost(mPrevious); }

    ScopedPlatformHostRestore(ScopedPlatformHostRestore const&)            = delete;
    ScopedPlatformHostRestore& operator=(ScopedPlatformHostRestore const&) = delete;

private:
    IPlatformHost* mPrevious{nullptr};
};

int sampleSlotTargetA(int v) { return v + 1; }
int sampleSlotTargetB(int v) { return v + 2; }

std::string readContents(std::filesystem::path const& path) {
    std::ifstream input(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(input), {});
}

using FileHandle = std::unique_ptr<std::FILE, decltype(&std::fclose)>;

class ScopedFilesystemHooks {
public:
    ScopedFilesystemHooks(RenameNoReplaceFn renameHook, OpenExclusiveFileFn openHook) noexcept {
        setRenameNoReplaceHook(renameHook);
        setOpenExclusiveFileHook(openHook);
    }
    ~ScopedFilesystemHooks() {
        setOpenExclusiveFileHook(nullptr);
        setRenameNoReplaceHook(nullptr);
    }

    ScopedFilesystemHooks(ScopedFilesystemHooks const&)            = delete;
    ScopedFilesystemHooks& operator=(ScopedFilesystemHooks const&) = delete;
};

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

TEST(PlatformHostContractTest, MoveTriesNoReplaceRenameFirstAndPreservesCollidingTarget) {
    ScopedTempDir temp("move_collision");
    auto const    source = temp.child("pending");
    auto const    target = temp.child("published");
    std::ofstream(source, std::ios::binary) << "incoming";
    std::ofstream(target, std::ios::binary) << "original";

    static int renameCalls;
    renameCalls = 0;
    ScopedFilesystemHooks hooks(
        [](std::filesystem::path const&, std::filesystem::path const&, std::error_code& error) noexcept {
            ++renameCalls;
            error = std::make_error_code(std::errc::file_exists);
            return false;
        },
        nullptr
    );
    std::error_code ec;
    EXPECT_FALSE(moveFileNoReplace(source, target, ec));
    EXPECT_EQ(renameCalls, 1);
    EXPECT_EQ(ec, std::errc::file_exists);
    EXPECT_EQ(readContents(source), "incoming");
    EXPECT_EQ(readContents(target), "original");
}

TEST(PlatformHostContractTest, MoveWithoutNoReplaceRenamePreservesExistingDestination) {
    ScopedTempDir         temp("move_unsupported_rename");
    auto const            source = temp.child("pending");
    auto const            target = temp.child("published");
    ScopedFilesystemHooks hooks(
        [](std::filesystem::path const&, std::filesystem::path const&, std::error_code& error) noexcept {
            error = std::make_error_code(std::errc::function_not_supported);
            return false;
        },
        nullptr
    );
    std::error_code ec;
    std::ofstream(source, std::ios::binary) << "original";
    ASSERT_TRUE(moveFileNoReplace(source, target, ec)) << ec.message();
    EXPECT_FALSE(ec);
    ASSERT_FALSE(std::filesystem::exists(source));
    EXPECT_EQ(readContents(target), "original");

    std::ofstream(source, std::ios::binary) << "incoming";
    EXPECT_FALSE(moveFileNoReplace(source, target, ec));
    EXPECT_EQ(ec, std::errc::file_exists);
    EXPECT_EQ(readContents(source), "incoming");
    EXPECT_EQ(readContents(target), "original");
}

// Only the published name is on the simulated second device. Local staging and restoration must still work.
bool crossDeviceRename(
    std::filesystem::path const& from,
    std::filesystem::path const& to,
    std::error_code&             ec
) noexcept {
    if (to.filename() == "published") {
        ec = std::make_error_code(std::errc::cross_device_link);
        return false;
    }
    if (std::filesystem::exists(to, ec)) {
        ec = std::make_error_code(std::errc::file_exists);
        return false;
    }
    std::filesystem::rename(from, to, ec);
    return !ec;
}

TEST(PlatformHostContractTest, CrossDeviceMovePreservesSourceReusedDuringCopy) {
    ScopedTempDir temp("move_reused_source");
    auto const    source = temp.child("pending");
    auto const    target = temp.child("published");
    std::ofstream(source, std::ios::binary) << "incoming";
    ScopedFilesystemHooks hooks(
        crossDeviceRename,
        [](std::filesystem::path const& path, std::error_code& ec) noexcept -> std::FILE* {
            // The copier has opened its input. Claim the vacated source name before it opens the destination.
            setOpenExclusiveFileHook(nullptr);
            FileHandle replacement(openExclusiveBinaryFile(path.parent_path() / "pending", ec), &std::fclose);
            if (!replacement || std::fputs("replacement", replacement.get()) < 0) return nullptr;
            return openExclusiveBinaryFile(path, ec);
        }
    );
    std::error_code ec;
    ASSERT_TRUE(moveFileNoReplace(source, target, ec)) << ec.message();
    EXPECT_FALSE(ec);
    EXPECT_EQ(readContents(source), "replacement");
    EXPECT_EQ(readContents(target), "incoming");
    EXPECT_EQ(
        std::distance(std::filesystem::directory_iterator(temp.path()), std::filesystem::directory_iterator{}),
        2
    );
}

TEST(PlatformHostContractTest, FailedCrossDeviceCopyRestoresOnlyAnUnclaimedSource) {
    for (bool const replace : {false, true}) {
        ScopedTempDir temp("move_failed_copy");
        auto const    source = temp.child("pending");
        auto const    target = temp.child("published");
        std::ofstream(source, std::ios::binary) << "incoming";
        static bool reuseSource;
        reuseSource = replace;
        ScopedFilesystemHooks hooks(
            crossDeviceRename,
            [](std::filesystem::path const& path, std::error_code& ec) noexcept -> std::FILE* {
                auto const source = path.parent_path() / "pending";
                if (std::filesystem::exists(source, ec)) {
                    ec = std::make_error_code(std::errc::file_exists);
                    return nullptr;
                }
                if (reuseSource) std::ofstream(source, std::ios::binary) << "replacement";
                ec = std::make_error_code(std::errc::permission_denied);
                return nullptr;
            }
        );
        std::error_code ec;
        EXPECT_FALSE(moveFileNoReplace(source, target, ec));
        EXPECT_EQ(ec, std::errc::permission_denied);
        EXPECT_FALSE(std::filesystem::exists(target));
        EXPECT_EQ(readContents(source), replace ? "replacement" : "incoming");
        // A blocked restore must leave the original bytes recoverable under the private name.
        int staged = 0;
        for (auto const& entry : std::filesystem::directory_iterator(temp.path())) {
            if (entry.path() == source) continue;
            ++staged;
            EXPECT_EQ(readContents(entry.path()), "incoming");
        }
        EXPECT_EQ(staged, replace ? 1 : 0);
    }
}

TEST(PlatformHostContractTest, CrossDeviceMoveReportsFailureWhenSourceCannotBeRemoved) {
    ScopedTempDir temp("move_remove_failure");
    auto const    directory = temp.child("locked");
    auto const    source    = directory / "pending";
    auto const    target    = temp.child("published");
    ASSERT_TRUE(std::filesystem::create_directory(directory));
    std::ofstream(source, std::ios::binary) << "incoming";
    ScopedFilesystemHooks hooks(crossDeviceRename, nullptr);
    std::error_code       ec;
#if defined(_WIN32)
    // The open handle denies renaming the source into private staging.
    std::ifstream lock(source, std::ios::binary);
    ASSERT_TRUE(lock);
#else
    using Perms = std::filesystem::perms;
    std::filesystem::permissions(directory, Perms::owner_read | Perms::owner_exec);
    if (std::ofstream(directory / "probe")) {
        std::filesystem::permissions(directory, Perms::owner_all);
        SKIP_TEST() << "Process can bypass directory write permissions";
    }
#endif
    bool const moved = moveFileNoReplace(source, target, ec);
#if defined(_WIN32)
    lock.close();
#else
    std::filesystem::permissions(directory, Perms::owner_all);
    EXPECT_FALSE(std::filesystem::exists(target));
#endif
    EXPECT_FALSE(moved);
    EXPECT_TRUE(ec);
    EXPECT_NE(ec, std::errc::cross_device_link);
    EXPECT_EQ(readContents(source), "incoming");
}

TEST(PlatformHostContractTest, DirectoryPublicationDoesNotFallBackAfterDeniedRename) {
    ScopedTempDir temp("publish_directory_denied");
    auto const    source = temp.child("pending");
    auto const    target = temp.child("published");
    ASSERT_TRUE(std::filesystem::create_directory(source));
    std::ofstream(source / "frame", std::ios::binary) << "incoming";
    ScopedFilesystemHooks hooks(
        [](std::filesystem::path const&, std::filesystem::path const&, std::error_code& ec) noexcept {
            ec = std::make_error_code(std::errc::permission_denied);
            return false;
        },
        nullptr
    );
    std::error_code ec;
    EXPECT_FALSE(publishDirectoryNoReplace(source, target, ec));
    EXPECT_EQ(ec, std::errc::permission_denied);
    EXPECT_FALSE(std::filesystem::exists(target));
    EXPECT_EQ(readContents(source / "frame"), "incoming");
}

TEST(PlatformHostContractTest, CrossDeviceDirectoryPublicationValidatesSourceBeforeCreatingDestination) {
    ScopedTempDir         temp("publish_directory_invalid");
    auto const            source = temp.child("pending");
    auto const            target = temp.child("published");
    ScopedFilesystemHooks hooks(crossDeviceRename, nullptr);
    std::error_code       ec;
    EXPECT_FALSE(publishDirectoryNoReplace(source, target, ec));
    EXPECT_TRUE(ec);
    EXPECT_FALSE(std::filesystem::exists(target));

    std::ofstream(source, std::ios::binary) << "regular file";
    EXPECT_FALSE(publishDirectoryNoReplace(source, target, ec));
    EXPECT_EQ(ec, std::errc::not_a_directory);
    EXPECT_FALSE(std::filesystem::exists(target));
    EXPECT_EQ(readContents(source), "regular file");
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

TEST(PlatformHostContractTest, FilesystemHooksOverrideFreshPathsOnlyWithinScope) {
    ScopedTempDir   temp("filesystem_hooks");
    auto const      source = temp.child("pending");
    auto const      target = temp.child("published");
    auto const      path   = temp.child("output.bin");
    std::error_code ec;
    ASSERT_TRUE(std::filesystem::create_directory(source));
    {
        ScopedFilesystemHooks hooks(
            [](std::filesystem::path const&, std::filesystem::path const&, std::error_code& error) noexcept {
                error = std::make_error_code(std::errc::file_exists);
                return false;
            },
            [](std::filesystem::path const&, std::error_code& error) noexcept -> std::FILE* {
                error = std::make_error_code(std::errc::permission_denied);
                return nullptr;
            }
        );
        EXPECT_FALSE(publishDirectoryNoReplace(source, target, ec));
        EXPECT_EQ(ec, std::errc::file_exists);
        EXPECT_FALSE(std::filesystem::exists(target));
        FileHandle denied(openExclusiveBinaryFile(path, ec), &std::fclose);
        EXPECT_FALSE(denied);
        EXPECT_EQ(ec, std::errc::permission_denied);
        EXPECT_FALSE(std::filesystem::exists(path));
    }
    EXPECT_TRUE(publishDirectoryNoReplace(source, target, ec));
    EXPECT_TRUE(std::filesystem::is_directory(target));
    FileHandle created(openExclusiveBinaryFile(path, ec), &std::fclose);
    EXPECT_TRUE(created);
    EXPECT_FALSE(ec);
}

TEST(PlatformHostContractTest, DefaultAndFallbackTraitsReportNoCapabilities) {
    ScopedPlatformHostRestore restoreGuard;
    setPlatformHost(nullptr);

    for (auto const& traits : {PlatformTraits{}, platformHost().traits()}) {
        EXPECT_FALSE(traits.hasDesktopWindow);
        EXPECT_FALSE(traits.supportsExternalProcess);
        EXPECT_FALSE(traits.caseSensitiveFs);
        EXPECT_FALSE(traits.supportsFilePicker);
        EXPECT_FALSE(traits.supportsRevealPath);
        EXPECT_FALSE(traits.supportsVideoEncoding);
        EXPECT_FALSE(traits.supportsGameAudioCapture);
        EXPECT_FALSE(traits.supportsExternalAudio);
        EXPECT_FALSE(traits.usesOverlayViewport);
        EXPECT_FALSE(traits.exportsAtNativeSurfaceSize);
        EXPECT_FALSE(traits.supportsCameraRoll);
        EXPECT_FALSE(traits.supportsHideParticles);
    }
}

TEST(PlatformHostContractTest, GlobalPortRegistrationScopedRestoreAndFallbackStub) {
    ScopedPlatformHostRestore restoreGuard;
    ScopedTempDir             temp("platform_host_port");

    // Fallback stub when no host is registered.
    setPlatformHost(nullptr);
    EXPECT_EQ(tryPlatformHost(), nullptr);

    auto& fallback = platformHost();
    EXPECT_FALSE(fallback.patchVtableSlot(nullptr, nullptr, nullptr));
    EXPECT_FALSE(fallback.revealPath(temp.path()));
    EXPECT_FALSE(fallback.requestDeferredWindowClose(nullptr));
    EXPECT_EQ(fallback.currentProtocolVersion(), 0);
    EXPECT_TRUE(fallback.currentGameVersion().empty());
    EXPECT_TRUE(fallback.exportRootDir().empty());

    bool                                 callbackInvoked = false;
    std::optional<std::filesystem::path> pickedPath      = temp.child("sentinel");
    fallback.requestFilePick({}, [&](std::optional<std::filesystem::path> path) {
        callbackInvoked = true;
        pickedPath      = path;
    });
    EXPECT_TRUE(callbackInvoked);
    EXPECT_FALSE(pickedPath.has_value());

    // ScopedFakePlatformHost nests and restores previous host cleanly.
    FakePlatformHost outerHost(temp.child("outer"));
    FakePlatformHost innerHost(temp.child("inner"));

    {
        ScopedFakePlatformHost scopedOuter(outerHost);
        EXPECT_EQ(tryPlatformHost(), &outerHost);
        EXPECT_EQ(&platformHost(), &outerHost);

        {
            ScopedFakePlatformHost scopedInner(innerHost);
            EXPECT_EQ(tryPlatformHost(), &innerHost);
            EXPECT_EQ(&platformHost(), &innerHost);
        }

        EXPECT_EQ(tryPlatformHost(), &outerHost);
        EXPECT_EQ(&platformHost(), &outerHost);
    }

    EXPECT_EQ(tryPlatformHost(), nullptr);
}

TEST(PlatformHostContractTest, FakeHostDirectoriesConfigLoggingAndTraits) {
    ScopedPlatformHostRestore restoreGuard;
    ScopedTempDir             temp("platform_host_dirs");
    FakePlatformHost          host(temp.path());
    host.gameVersion                    = "1.26.60";
    host.protocolVersion                = 944;
    host.hostTraits.defaultInputMode    = InputMode::Touch;
    host.hostTraits.hasDesktopWindow    = false;
    host.hostTraits.usesOverlayViewport = true;
    host.fontPaths.iconFont             = temp.child("fonts/icons.ttf");
    host.fontPaths.cjkFonts.push_back(temp.child("fonts/cjk.ttf"));

    ScopedFakePlatformHost scopedHost(host);

    EXPECT_EQ(platformHost().modDir(), temp.path());
    EXPECT_EQ(platformHost().dataDir(), temp.child("data"));
    EXPECT_EQ(platformHost().configDir(), temp.child("config"));
    EXPECT_EQ(platformHost().currentGameVersion(), "1.26.60");
    EXPECT_EQ(platformHost().currentProtocolVersion(), 944);

    auto const traits = platformHost().traits();
    EXPECT_EQ(traits.defaultInputMode, InputMode::Touch);
    EXPECT_FALSE(traits.hasDesktopWindow);
    EXPECT_TRUE(traits.usesOverlayViewport);

    auto const fonts = platformHost().uiFontPaths();
    EXPECT_EQ(fonts.iconFont, temp.child("fonts/icons.ttf"));
    ASSERT_EQ(fonts.cjkFonts.size(), 1u);
    EXPECT_EQ(fonts.cjkFonts[0], temp.child("fonts/cjk.ttf"));

    platformHost().config().record.localPlayerUpdatesPerSecond = 120;
    EXPECT_EQ(host.hostConfig.record.localPlayerUpdatesPerSecond, 120);

    logMessage(LogLevel::Info, "plain message");
    logDebug("debug {}", 1);
    logWarn("warn {}", "alpha");
    logError("err {}", 99);

    ASSERT_EQ(host.logs.size(), 4u);
    EXPECT_EQ(host.logs[0].first, LogLevel::Info);
    EXPECT_EQ(host.logs[0].second, "plain message");
    EXPECT_EQ(host.logs[1].first, LogLevel::Debug);
    EXPECT_EQ(host.logs[1].second, "debug 1");
    EXPECT_EQ(host.logs[2].first, LogLevel::Warn);
    EXPECT_EQ(host.logs[2].second, "warn alpha");
    EXPECT_EQ(host.logs[3].first, LogLevel::Error);
    EXPECT_EQ(host.logs[3].second, "err 99");
}

TEST(PlatformHostContractTest, FilePickerRevealDeferredCloseAndVtablePatch) {
    ScopedPlatformHostRestore restoreGuard;
    ScopedTempDir             temp("platform_host_ops");
    FakePlatformHost          host(temp.path());
    ScopedFakePlatformHost    scopedHost(host);

    // File picker records request and delivers configured selection.
    host.nextFilePickResult = temp.child("picked/sample.playback");
    std::optional<std::filesystem::path> received;
    platformHost().requestFilePick(
        FilePickRequest{
            .mode       = FilePickMode::OpenFile,
            .title      = "Choose Replay",
            .initialDir = temp.path(),
            .filters    = {FileFilter{"Replay", {".playback"}}},
        },
        [&](std::optional<std::filesystem::path> chosen) { received = std::move(chosen); }
    );
    ASSERT_EQ(host.filePickRequests.size(), 1u);
    EXPECT_EQ(host.filePickRequests[0].title, "Choose Replay");
    ASSERT_TRUE(received.has_value());
    EXPECT_EQ(*received, temp.child("picked/sample.playback"));

    // Reveal path and deferred window close capture arguments and return configured flags.
    host.revealResult        = true;
    host.deferredCloseResult = false;
    int   dummyWindow        = 0;
    void* nativeWindow       = &dummyWindow;
    EXPECT_TRUE(platformHost().revealPath(temp.child("data/replays")));
    EXPECT_FALSE(platformHost().requestDeferredWindowClose(nativeWindow));
    ASSERT_EQ(host.revealedPaths.size(), 1u);
    EXPECT_EQ(host.revealedPaths[0], temp.child("data/replays"));
    ASSERT_EQ(host.deferredCloseWindows.size(), 1u);
    EXPECT_EQ(host.deferredCloseWindows[0], nativeWindow);

    // Vtable slot patching rejects nullptr and swaps non-null slots.
    EXPECT_FALSE(platformHost().patchVtableSlot(nullptr, nullptr, nullptr));

    void* slot   = reinterpret_cast<void*>(&sampleSlotTargetA);
    void* oldOut = nullptr;
    ASSERT_TRUE(platformHost().patchVtableSlot(&slot, reinterpret_cast<void*>(&sampleSlotTargetB), &oldOut));
    EXPECT_EQ(oldOut, reinterpret_cast<void*>(&sampleSlotTargetA));
    EXPECT_EQ(slot, reinterpret_cast<void*>(&sampleSlotTargetB));
    ASSERT_EQ(host.vtablePatches.size(), 1u);
    EXPECT_EQ(host.vtablePatches[0].slot, &slot);
    EXPECT_EQ(host.vtablePatches[0].oldFn, reinterpret_cast<void*>(&sampleSlotTargetA));
    EXPECT_EQ(host.vtablePatches[0].newFn, reinterpret_cast<void*>(&sampleSlotTargetB));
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
} // namespace playback::ports
