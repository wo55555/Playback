#include "playback/core/ui/FileBrowserModel.h"

#include <fstream>
#include <random>
#include <system_error>

#include "testing/test_framework.h"

namespace playback::core::ui {
namespace {
namespace fs = std::filesystem;
using ports::FilePickMode;

class FileBrowserModelTest : public ::testing::Test {
protected:
    fs::path               root;
    FileBrowserModel       model;
    ports::FilePickRequest request;

    void SetUp() override {
        auto const candidate = fs::temp_directory_path() / ("pb-browser-" + std::to_string(std::random_device{}()));
        ASSERT_TRUE(fs::create_directory(candidate));
        root               = candidate;
        request.initialDir = root;
        request.title      = "Choose";
    }

    ~FileBrowserModelTest() override {
        std::error_code ec;
        if (!root.empty()) fs::remove_all(root, ec);
    }

    void writeFile(fs::path const& name) {
        std::ofstream file(root / name, std::ios::binary);
        file << "abc";
        file.close();
        ASSERT_TRUE(file.good());
    }

    std::vector<std::string> names() const {
        std::vector<std::string> result;
        for (auto const& entry : model.entries()) result.push_back(entry.name);
        return result;
    }
};

TEST_F(FileBrowserModelTest, ResolvesNearestDirectoryAndKeepsFirstRootLabel) {
    auto const sub = root / "sub";
    fs::create_directory(sub);
    writeFile("file");
    std::vector<FileBrowserRoot> roots{
        {"missing", root / "missing"},
        {"file",    root / "file"   },
        {"home",    root            },
        {"alias",   root / "."      },
        {"sub",     sub             }
    };
    request.initialDir = sub / "missing" / "leaf";
    model.open(request, roots);
    EXPECT_TRUE(model.isOpen());
    EXPECT_EQ(model.title(), "Choose");
    EXPECT_EQ(model.currentDir(), sub);
    ASSERT_EQ(model.roots().size(), 2u);
    EXPECT_EQ(model.roots()[0].label, "home");
    ASSERT_TRUE(model.canNavigateUp());
    EXPECT_TRUE(model.navigateUp());
    EXPECT_EQ(model.currentDir(), root);
    EXPECT_TRUE(model.selectRoot(1));
    EXPECT_FALSE(model.selectRoot(2));
    EXPECT_EQ(model.currentDir(), sub);
    request.initialDir.clear();
    model.open(request, roots);
    EXPECT_EQ(model.currentDir(), root);
    model.open(request, {});
    EXPECT_EQ(model.currentDir(), fs::current_path());
}

TEST_F(FileBrowserModelTest, PreselectsOnlyVisibleFilesAndTracksSelectionByPath) {
    writeFile("B.ZIP");
    request.initialDir = root / "B.ZIP";
    model.open(request, {});
    EXPECT_EQ(model.currentDir(), root);
    EXPECT_TRUE(model.selectedIndex() == 0u);
    writeFile("a.txt");
    model.refresh();
    EXPECT_TRUE(model.selectedIndex() == 1u);
    EXPECT_TRUE(model.confirm() == request.initialDir);
    request.filters = {
        {"Text", {"txt"}}
    };
    model.open(request, {});
    EXPECT_FALSE(model.selectedIndex().has_value());
    EXPECT_FALSE(model.canConfirm());
}

TEST_F(FileBrowserModelTest, FiltersAndSortsDirectoriesBeforeFiles) {
    fs::create_directory(root / "Zoo");
    fs::create_directory(root / "beta");
    writeFile("Z.zip");
    writeFile("a.TXT");
    writeFile("readme");
    request.filters = {
        {"Known", {".ZIP", "txt"}},
        {"All",   {"*"}          }
    };
    model.open(request, {});
    EXPECT_EQ(names(), (std::vector<std::string>{"beta", "Zoo", "a.TXT", "Z.zip"}));
    ASSERT_EQ(model.entries().size(), 4u);
    EXPECT_TRUE(model.entries()[0].isDirectory);
    EXPECT_EQ(model.entries()[2].sizeBytes, 3u);
    model.setActiveFilterIndex(1);
    model.setActiveFilterIndex(99);
    EXPECT_EQ(model.activeFilterIndex(), 1u);
    EXPECT_EQ(names(), (std::vector<std::string>{"beta", "Zoo", "a.TXT", "readme", "Z.zip"}));
    model.selectEntry(3);
    model.setActiveFilterIndex(0);
    EXPECT_FALSE(model.canConfirm());
    EXPECT_FALSE(FileBrowserModel::matchesFilter("file.zip.bak", model.filters().front()));
}

TEST_F(FileBrowserModelTest, SearchesBothKindsAndTogglesDotEntries) {
    fs::create_directory(root / ".data");
    fs::create_directory(root / "Data");
    writeFile(".data.txt");
    writeFile("metadata");
    writeFile("other");
    model.open(request, {});
    model.setSearchQuery("aTa");
    EXPECT_EQ(names(), (std::vector<std::string>{"Data", "metadata"}));
    model.setShowHidden(true);
    EXPECT_EQ(names(), (std::vector<std::string>{".data", "Data", ".data.txt", "metadata"}));
    model.setShowHidden(false);
    model.setSearchQuery("");
    EXPECT_EQ(model.entries().size(), 3u);
}

TEST_F(FileBrowserModelTest, FileModeRequiresLiveFileAndActivatesDirectories) {
    fs::create_directory(root / "sub");
    writeFile("file");
    model.open(request, {});
    EXPECT_FALSE(model.canConfirm());
    model.selectEntry(0);
    EXPECT_FALSE(model.confirm().has_value());
    EXPECT_TRUE(model.activateEntry(1) == root / "file");
    EXPECT_TRUE(model.canConfirm());
    fs::remove(root / "file");
    EXPECT_FALSE(model.confirm().has_value());
    EXPECT_FALSE(model.activateEntry(99).has_value());
    EXPECT_FALSE(model.activateEntry(0).has_value());
    EXPECT_EQ(model.currentDir(), root / "sub");
    EXPECT_FALSE(model.selectedIndex().has_value());
}

TEST_F(FileBrowserModelTest, FolderModeConfirmsCurrentDirectoryAndRecoversFromRemoval) {
    fs::create_directory(root / "sub");
    writeFile("file");
    request.mode = FilePickMode::OpenFolder;
    model.open(request, {});
    EXPECT_FALSE(model.activateEntry(1).has_value());
    EXPECT_TRUE(model.confirm() == root);
    EXPECT_FALSE(model.openDirectory(root / "file"));
    EXPECT_FALSE(model.errorMessage().empty());
    EXPECT_FALSE(model.activateEntry(0).has_value());
    EXPECT_TRUE(model.confirm() == root / "sub");
    fs::remove(root / "sub");
    EXPECT_NO_THROW(model.refresh());
    EXPECT_FALSE(model.errorMessage().empty());
    EXPECT_FALSE(model.canConfirm());
    EXPECT_FALSE(model.confirm().has_value());
    EXPECT_TRUE(model.navigateUp());
    EXPECT_TRUE(model.errorMessage().empty());
    model.reset();
    EXPECT_FALSE(model.isOpen());
    EXPECT_FALSE(model.canConfirm());
    EXPECT_TRUE(model.entries().empty());
}

TEST_F(FileBrowserModelTest, CreatesOneChildAndRejectsTraversalAndCollisions) {
    model.open(request, {});
    std::string error;
    for (auto const* invalid : {"", ".", "..", "../escape", "..\\escape", "a/b", "a\\b"}) {
        EXPECT_FALSE(model.createSubdirectory(invalid, &error));
        EXPECT_FALSE(error.empty());
        EXPECT_EQ(model.currentDir(), root);
    }
    EXPECT_FALSE(model.createSubdirectory(std::string_view("a\0b", 3)));
    EXPECT_TRUE(fs::is_empty(root));
    ASSERT_TRUE(model.createSubdirectory("New folder", &error));
    EXPECT_TRUE(error.empty());
    EXPECT_EQ(model.currentDir(), root / "New folder");
    EXPECT_TRUE(fs::is_directory(model.currentDir()));
    ASSERT_TRUE(model.navigateUp());
    EXPECT_FALSE(model.createSubdirectory("New folder"));
    EXPECT_EQ(model.currentDir(), root);
}

} // namespace
} // namespace playback::core::ui
