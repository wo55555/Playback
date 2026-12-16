#pragma once

#include "playback/ports/ZipArchive.h"

#include <cstddef>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace playback::testing::fakes {

class FakeZipArchive final : public ports::IZipArchive {
public:
    [[nodiscard]] bool hasEntry(std::filesystem::path const& archivePath, std::string_view entryName) const override {
        auto const key = normalizePath(archivePath);
        auto const it  = archives.find(key);
        return !corruptedArchives.contains(key) && it != archives.end() && it->second.contains(std::string(entryName));
    }

    [[nodiscard]] std::optional<std::string> readEntry(
        std::filesystem::path const& archivePath,
        std::string_view             entryName,
        std::size_t                  maxBytes,
        std::string*                 error = nullptr
    ) const override {
        auto const key = normalizePath(archivePath);
        if (corruptedArchives.contains(key)) {
            if (error != nullptr) {
                *error = "Corrupt archive";
            }
            return std::nullopt;
        }
        auto const archiveIt = archives.find(key);
        if (archiveIt == archives.end()) {
            if (error != nullptr) {
                *error = "Archive not found";
            }
            return std::nullopt;
        }
        auto const entryIt = archiveIt->second.find(std::string(entryName));
        if (entryIt == archiveIt->second.end()) {
            if (error != nullptr) {
                *error = "Entry not found";
            }
            return std::nullopt;
        }
        if (entryIt->second.size() > maxBytes) {
            if (error != nullptr) {
                *error = "Entry exceeds maxBytes";
            }
            return std::nullopt;
        }
        return entryIt->second;
    }

    [[nodiscard]] bool replaceEntry(
        std::filesystem::path const& archivePath,
        std::string_view             entryName,
        std::string_view             content,
        std::string&                 error
    ) const override {
        if (archivePath.empty()) {
            error = "Archive path is empty";
            return false;
        }
        auto const key = normalizePath(archivePath);
        if (corruptedArchives.contains(key)) {
            error = "Corrupt archive";
            return false;
        }
        auto const archiveIt = archives.find(key);
        if (archiveIt == archives.end()) {
            error = "Archive not found";
            return false;
        }
        archiveIt->second[std::string(entryName)] = std::string(content);
        return true;
    }

    [[nodiscard]] bool writeArchive(
        std::filesystem::path const&             archivePath,
        std::vector<ports::ZipWriteEntry> const& entries,
        std::string&                             error
    ) const override {
        if (archivePath.empty()) {
            error = "Archive path is empty";
            return false;
        }
        auto const key = normalizePath(archivePath);
        corruptedArchives.erase(key);
        std::map<std::string, std::string> stored;
        for (auto const& entry : entries) {
            stored.insert_or_assign(
                entry.name,
                entry.data.empty() ? std::string{}
                                   : std::string(reinterpret_cast<char const*>(entry.data.data()), entry.data.size())
            );
        }
        archives.insert_or_assign(key, std::move(stored));
        return true;
    }

    [[nodiscard]] bool hasArchive(std::filesystem::path const& archivePath) const {
        return archives.contains(normalizePath(archivePath));
    }

    void clear() {
        archives.clear();
        corruptedArchives.clear();
    }

    void corruptArchive(std::filesystem::path const& archivePath) {
        corruptedArchives.insert(normalizePath(archivePath));
    }

    mutable std::map<std::filesystem::path, std::map<std::string, std::string>> archives;
    mutable std::set<std::filesystem::path>                                     corruptedArchives;

private:
    [[nodiscard]] static std::filesystem::path normalizePath(std::filesystem::path const& path) {
        return path.lexically_normal();
    }
};

class ScopedFakeZipArchive {
public:
    explicit ScopedFakeZipArchive(FakeZipArchive& archive) noexcept { ports::setZipArchive(&archive); }

    ~ScopedFakeZipArchive() { ports::setZipArchive(nullptr); }

    ScopedFakeZipArchive(ScopedFakeZipArchive const&)            = delete;
    ScopedFakeZipArchive& operator=(ScopedFakeZipArchive const&) = delete;
};

} // namespace playback::testing::fakes
