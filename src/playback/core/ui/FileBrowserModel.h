#pragma once

#include "playback/core/ui/HostTypes.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace playback::core::ui {

struct FileBrowserRoot {
    std::string           label;
    std::filesystem::path path;
};

struct FileBrowserEntry {
    std::string           name;
    std::filesystem::path path;
    bool                  isDirectory{false};
    std::uint64_t         sizeBytes{0};
};

class FileBrowserModel {
public:
    void                                              open(FilePickRequest request, std::vector<FileBrowserRoot> roots);
    void                                              reset();
    [[nodiscard]] bool                                isOpen() const noexcept { return mOpen; }
    [[nodiscard]] FilePickMode                        mode() const noexcept { return mRequest.mode; }
    [[nodiscard]] std::string const&                  title() const noexcept { return mRequest.title; }
    [[nodiscard]] std::filesystem::path const&        currentDir() const noexcept { return mDirectory; }
    [[nodiscard]] std::vector<FileBrowserRoot> const& roots() const noexcept { return mRoots; }
    [[nodiscard]] std::vector<FileFilter> const&      filters() const noexcept { return mRequest.filters; }
    [[nodiscard]] std::size_t                         activeFilterIndex() const noexcept { return mFilter; }
    void                                              setActiveFilterIndex(std::size_t index);
    [[nodiscard]] std::string const&                  searchQuery() const noexcept { return mQuery; }
    void                                              setSearchQuery(std::string query);
    [[nodiscard]] bool                                showHidden() const noexcept { return mHidden; }
    void                                              setShowHidden(bool show);
    [[nodiscard]] std::vector<FileBrowserEntry> const& entries() const noexcept { return mEntries; }
    [[nodiscard]] std::optional<std::size_t>           selectedIndex() const noexcept { return mSelected; }
    [[nodiscard]] std::string const&                   errorMessage() const noexcept { return mError; }
    [[nodiscard]] bool                                 canNavigateUp() const noexcept;
    bool                                               openDirectory(std::filesystem::path const& dir);
    bool                                               navigateUp();
    bool                                               selectRoot(std::size_t rootIndex);
    void                                               refresh();
    void                                               selectEntry(std::size_t index);
    [[nodiscard]] std::optional<std::filesystem::path> activateEntry(std::size_t index);
    bool               createSubdirectory(std::string_view folderName, std::string* outError = nullptr);
    [[nodiscard]] bool canConfirm() const noexcept;
    [[nodiscard]] std::optional<std::filesystem::path> confirm() const;
    [[nodiscard]] static bool matchesFilter(std::filesystem::path const& filePath, FileFilter const& filter);

private:
    FilePickRequest               mRequest;
    std::vector<FileBrowserRoot>  mRoots;
    std::filesystem::path         mDirectory;
    std::vector<FileBrowserEntry> mEntries;
    std::optional<std::size_t>    mSelected;
    std::string                   mQuery;
    std::string                   mError;
    std::size_t                   mFilter{0};
    bool                          mHidden{false};
    bool                          mOpen{false};
};

} // namespace playback::core::ui
