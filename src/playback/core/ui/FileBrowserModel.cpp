#include "FileBrowserModel.h"

#include "playback/core/util/PathUtf8.h"

#include <algorithm>
#include <system_error>
#include <utility>

namespace playback::core::ui {
namespace fs = std::filesystem;
namespace {

unsigned char fold(unsigned char c) { return c >= 'A' && c <= 'Z' ? static_cast<unsigned char>(c + ('a' - 'A')) : c; }

bool equalFolded(char a, char b) { return fold(a) == fold(b); }

bool entryLess(FileBrowserEntry const& a, FileBrowserEntry const& b) {
    if (a.isDirectory != b.isDirectory) return a.isDirectory;
    auto const [x, y] = std::mismatch(a.name.begin(), a.name.end(), b.name.begin(), b.name.end(), equalFolded);
    if (x != a.name.end() && y != b.name.end()) return fold(*x) < fold(*y);
    return a.name.size() == b.name.size() ? a.name < b.name : a.name.size() < b.name.size();
}

} // namespace

void FileBrowserModel::reset() { *this = FileBrowserModel{}; }

void FileBrowserModel::open(ports::FilePickRequest request, std::vector<FileBrowserRoot> roots) {
    reset();
    mOpen    = true;
    mRequest = std::move(request);
    std::error_code ec;
    for (auto& root : roots) {
        if (!fs::is_directory(root.path, ec)) continue;
        if (std::none_of(mRoots.begin(), mRoots.end(), [&](auto const& r) {
                return fs::equivalent(r.path, root.path, ec);
            })) {
            mRoots.push_back(std::move(root));
        }
    }

    auto       dir       = mRequest.initialDir;
    bool const preselect = fs::is_regular_file(dir, ec);
    if (preselect) dir = fs::absolute(dir, ec).parent_path();
    while (!dir.empty() && !fs::is_directory(dir, ec)) {
        auto parent = dir.parent_path();
        if (parent == dir) parent.clear();
        dir = std::move(parent);
    }
    if (dir.empty()) dir = mRoots.empty() ? fs::current_path(ec) : mRoots.front().path;
    if (!openDirectory(dir) || !preselect) return;
    for (std::size_t i = 0; i < mEntries.size(); ++i) {
        if (mEntries[i].path.filename() == mRequest.initialDir.filename()) {
            mSelected = i;
            break;
        }
    }
}

bool FileBrowserModel::matchesFilter(fs::path const& filePath, ports::FileFilter const& filter) {
    auto const       extension = util::pathToUtf8(filePath.extension());
    std::string_view ext(extension);
    if (ext.starts_with('.')) ext.remove_prefix(1);
    for (std::string_view pattern : filter.extensions) {
        if (pattern == "*") return true;
        if (pattern.starts_with('.')) pattern.remove_prefix(1);
        if (std::equal(ext.begin(), ext.end(), pattern.begin(), pattern.end(), equalFolded)) return true;
    }
    return filter.extensions.empty();
}

void FileBrowserModel::setActiveFilterIndex(std::size_t index) {
    if (index >= filters().size() || index == mFilter) return;
    mFilter = index;
    refresh();
}

void FileBrowserModel::setSearchQuery(std::string query) {
    if (query == mQuery) return;
    mQuery = std::move(query);
    refresh();
}

void FileBrowserModel::setShowHidden(bool show) {
    if (show == mHidden) return;
    mHidden = show;
    refresh();
}

void FileBrowserModel::refresh() {
    if (!mOpen) return;
    mError.clear();
    try {
        auto const previous = mSelected ? mEntries[*mSelected].path : fs::path{};
        mSelected.reset();
        mEntries.clear();
        std::error_code        ec;
        fs::directory_iterator it(mDirectory, fs::directory_options::skip_permission_denied, ec), end;
        for (; !ec && it != end; it.increment(ec)) {
            auto name = util::pathToUtf8(it->path().filename());
            if (!mHidden && name.starts_with('.')) continue;
            if (!mQuery.empty()
                && std::search(name.begin(), name.end(), mQuery.begin(), mQuery.end(), equalFolded) == name.end()) {
                continue;
            }
            std::error_code metadataError;
            auto const      status    = it->status(metadataError);
            bool const      directory = fs::is_directory(status);
            if (!directory && !fs::is_regular_file(status)) continue;
            if (!directory && !filters().empty() && !matchesFilter(it->path(), filters()[mFilter])) continue;
            auto const size = directory ? 0 : it->file_size(metadataError);
            mEntries.push_back({std::move(name), it->path(), directory, metadataError ? 0 : size});
        }
        if (ec) mError = ec.message();
        std::sort(mEntries.begin(), mEntries.end(), entryLess);
        for (std::size_t i = 0; i < mEntries.size(); ++i) {
            if (mEntries[i].path == previous) mSelected = i;
        }
    } catch (...) {
        mSelected.reset();
        mEntries.clear();
        mError = "Cannot read directory";
    }
}

bool FileBrowserModel::openDirectory(fs::path const& dir) {
    std::error_code ec;
    if (!mOpen || !fs::is_directory(dir, ec)) {
        mError = ec ? ec.message() : "Not a directory";
        return false;
    }
    auto absolute = fs::absolute(dir, ec);
    if (ec) {
        mError = ec.message();
        return false;
    }
    if (!absolute.has_filename() && absolute.has_relative_path()) absolute = absolute.parent_path();
    mDirectory = std::move(absolute);
    mSelected.reset();
    mQuery.clear();
    refresh();
    return mError.empty();
}

bool FileBrowserModel::canNavigateUp() const noexcept { return mOpen && mDirectory.has_relative_path(); }
bool FileBrowserModel::navigateUp() { return canNavigateUp() && openDirectory(mDirectory.parent_path()); }
bool FileBrowserModel::selectRoot(std::size_t index) {
    return index < mRoots.size() && openDirectory(mRoots[index].path);
}

void FileBrowserModel::selectEntry(std::size_t index) {
    if (index < mEntries.size()) mSelected = index;
    else mSelected.reset();
}

std::optional<fs::path> FileBrowserModel::activateEntry(std::size_t index) {
    selectEntry(index);
    if (!mSelected) return std::nullopt;
    if (mEntries[index].isDirectory) openDirectory(mEntries[index].path);
    else if (mode() == ports::FilePickMode::OpenFile) return confirm();
    return std::nullopt;
}

bool FileBrowserModel::createSubdirectory(std::string_view folderName, std::string* outError) {
    auto fail = [&](std::string message) {
        mError = std::move(message);
        if (outError) *outError = mError;
        return false;
    };
    if (!mOpen || mDirectory.empty() || folderName.empty() || folderName == "." || folderName == ".."
        || folderName.find_first_of("/\\") != std::string_view::npos
        || folderName.find('\0') != std::string_view::npos) {
        return fail("Invalid folder name");
    }
    try {
        auto const name = util::utf8ToPath(folderName);
        if (name.has_root_name()) return fail("Invalid folder name");
        auto const      path = mDirectory / name;
        std::error_code ec;
        if (!fs::create_directory(path, ec)) return fail(ec ? ec.message() : "Folder already exists");
        if (!openDirectory(path)) return fail(mError);
        if (outError) outError->clear();
        return true;
    } catch (std::system_error const& e) {
        return fail(e.what());
    }
}

bool FileBrowserModel::canConfirm() const noexcept {
    if (!mOpen) return false;
    std::error_code ec;
    if (mode() == ports::FilePickMode::OpenFolder) return fs::is_directory(mDirectory, ec);
    return mSelected && !mEntries[*mSelected].isDirectory && fs::is_regular_file(mEntries[*mSelected].path, ec);
}

std::optional<fs::path> FileBrowserModel::confirm() const {
    if (!canConfirm()) return std::nullopt;
    return mode() == ports::FilePickMode::OpenFolder ? mDirectory : mEntries[*mSelected].path;
}

} // namespace playback::core::ui
