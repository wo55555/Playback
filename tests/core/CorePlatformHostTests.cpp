#include "playback/ports/PlatformHost.h"
#include "playback/state/editing/ProjectStore.h"
#include "playback/utils/PathUtils.h"

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

namespace {

int gHostFailureCount = 0;

void hostCheck(bool condition, char const* expr, int line) {
    if (condition) return;
    std::cerr << "FAIL CorePlatformHostTests line " << line << ": " << expr << '\n';
    ++gHostFailureCount;
}

#define HOST_CHECK(expr) hostCheck((expr), #expr, __LINE__)

class ScopedTestPlatformHost final : public playback::ports::IPlatformHost {
public:
    explicit ScopedTestPlatformHost(std::filesystem::path root)
    : mRoot(std::move(root)),
      mPrevious(playback::ports::tryPlatformHost()) {
        playback::ports::setPlatformHost(this);
    }

    ~ScopedTestPlatformHost() override { playback::ports::setPlatformHost(mPrevious); }

    [[nodiscard]] std::filesystem::path modDir() const override { return mRoot; }
    [[nodiscard]] std::filesystem::path dataDir() const override { return mRoot / "data"; }
    [[nodiscard]] std::filesystem::path configDir() const override { return mRoot / "config"; }

    [[nodiscard]] playback::configuration::Config& config() override { return mConfig; }

    void log(playback::ports::LogLevel level, std::string_view message) const override {
        mLogs.emplace_back(level, std::string(message));
    }

    [[nodiscard]] playback::ports::PlatformTraits traits() const noexcept override { return {}; }

    bool patchVtableSlot(void**, void*, void**) override { return false; }

    void requestFilePick(playback::ports::FilePickRequest, playback::ports::FilePickCallback callback) override {
        if (callback) callback(std::nullopt);
    }

    bool revealPath(std::filesystem::path const&) override { return false; }

    [[nodiscard]] playback::ports::UiFontPaths uiFontPaths() const override { return {}; }

    bool requestDeferredWindowClose(void*) override { return false; }

    mutable std::vector<std::pair<playback::ports::LogLevel, std::string>> mLogs;

private:
    std::filesystem::path           mRoot;
    playback::configuration::Config mConfig;
    playback::ports::IPlatformHost* mPrevious{};
};

void testPlatformHostAndPathUtils() {
    auto const      tempRoot = std::filesystem::temp_directory_path() / "playback_core_host_test";
    std::error_code ec;
    std::filesystem::remove_all(tempRoot, ec);

    {
        ScopedTestPlatformHost host(tempRoot);
        HOST_CHECK(playback::ports::tryPlatformHost() == &host);
        HOST_CHECK(playback::utils::PathUtils::getReplaysDir() == tempRoot / "data" / "replays");
        HOST_CHECK(playback::utils::PathUtils::getProjectsDir() == tempRoot / "data" / "projects");
        HOST_CHECK(playback::utils::PathUtils::getSharedTempDir() == tempRoot / "data" / "temp");

        playback::ports::logWarn("test warning {}", 42);
        HOST_CHECK(host.mLogs.size() == 1);
        HOST_CHECK(host.mLogs[0].first == playback::ports::LogLevel::Warn);
        HOST_CHECK(host.mLogs[0].second == "test warning 42");

        // Verify ProjectStore saves and reloads through pure playback_core without MC/LL dependencies.
        playback::state::editing::model::EditorStateExt project;
        project.projectName    = "sample_replay";
        auto const projectPath = playback::state::editing::ProjectStore::defaultProjectPath("sample_replay.lpr");
        HOST_CHECK(projectPath == (tempRoot / "data" / "projects" / "sample_replay.pbproj").lexically_normal());

        std::string error;
        HOST_CHECK(playback::state::editing::ProjectStore::save(project, projectPath, error));
        HOST_CHECK(playback::state::editing::ProjectStore::exists(projectPath));

        playback::state::editing::model::EditorStateExt loaded;
        HOST_CHECK(playback::state::editing::ProjectStore::load(projectPath, loaded, error));
        HOST_CHECK(loaded.projectName == "sample_replay");
    }

    std::filesystem::remove_all(tempRoot, ec);
}

} // namespace

void runCorePlatformHostTests() {
    testPlatformHostAndPathUtils();
    if (gHostFailureCount != 0) {
        std::cerr << gHostFailureCount << " CorePlatformHostTests failure(s)\n";
        std::exit(EXIT_FAILURE);
    }
}
