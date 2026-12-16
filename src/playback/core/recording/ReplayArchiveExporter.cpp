#include "playback/core/recording/ReplayArchiveExporter.h"

#include "playback/core/util/PathUtf8.h"
#include "playback/ports/PlatformHost.h"

// Streaming libzip is designated shared cross-platform archive infrastructure for multi-megabyte streaming I/O;
// ports::IZipArchive covers testable metadata and small single-entry operations.
#include <zip.h>

#include <exception>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace playback::core::recording {

namespace {

class ScopedZipArchive {
public:
    explicit ScopedZipArchive(zip_t* zip = nullptr) noexcept : mZip(zip) {}

    ~ScopedZipArchive() {
        if (mZip != nullptr) {
            zip_discard(mZip);
        }
    }

    ScopedZipArchive(ScopedZipArchive const&)            = delete;
    ScopedZipArchive& operator=(ScopedZipArchive const&) = delete;
    ScopedZipArchive(ScopedZipArchive&&)                 = delete;
    ScopedZipArchive& operator=(ScopedZipArchive&&)      = delete;

    [[nodiscard]] zip_t*   get() const noexcept { return mZip; }
    [[nodiscard]] explicit operator bool() const noexcept { return mZip != nullptr; }

    [[nodiscard]] bool close() noexcept {
        if (mZip == nullptr) {
            return true;
        }
        zip_t* const zip = mZip;
        if (zip_close(zip) < 0) {
            ports::logError("Exception exporting replay: {}", zip_strerror(zip));
            zip_discard(zip);
            mZip = nullptr;
            return false;
        }
        mZip = nullptr;
        return true;
    }

    [[nodiscard]] zip_t* release() noexcept { return std::exchange(mZip, nullptr); }

private:
    zip_t* mZip{nullptr};
};

std::string toZipPath(std::filesystem::path const& path) { return path.generic_string(); }

bool setBestSpeed(zip_t* zip, zip_int64_t index) {
    return zip_set_file_compression(zip, static_cast<zip_uint64_t>(index), ZIP_CM_DEFLATE, 1) == 0;
}

bool writeBufferEntry(zip_t* zip, std::string const& entryName, std::string const& data) {
    auto* source = zip_source_buffer(zip, data.data(), data.size(), 0);
    if (source == nullptr) {
        ports::logError("Unable to create zip source for {}: {}", entryName, zip_strerror(zip));
        return false;
    }

    auto index = zip_file_add(zip, entryName.c_str(), source, ZIP_FL_OVERWRITE);
    if (index < 0) {
        zip_source_free(source);
        ports::logError("Unable to add {} to zip: {}", entryName, zip_strerror(zip));
        return false;
    }

    if (!setBestSpeed(zip, index)) {
        ports::logWarn("Unable to set compression level for {}: {}", entryName, zip_strerror(zip));
    }
    return true;
}

bool writeFileEntry(zip_t* zip, std::filesystem::path const& file, std::string const& entryName) {
    auto const filePath = core::util::pathToUtf8(file);

    std::error_code ec;
    auto const      fileSize = std::filesystem::file_size(file, ec);
    if (ec) {
        ports::logError("Unable to stat {} for zip export: {}", filePath, ec.message());
        return false;
    }

    auto* source = zip_source_file(zip, filePath.c_str(), 0, static_cast<zip_int64_t>(fileSize));
    if (source == nullptr) {
        ports::logError("Unable to create zip source for {}: {}", filePath, zip_strerror(zip));
        return false;
    }

    auto index = zip_file_add(zip, entryName.c_str(), source, ZIP_FL_OVERWRITE);
    if (index < 0) {
        zip_source_free(source);
        ports::logError("Unable to add {} to zip: {}", filePath, zip_strerror(zip));
        return false;
    }

    if (!setBestSpeed(zip, index)) {
        ports::logWarn("Unable to set compression level for {}: {}", entryName, zip_strerror(zip));
    }
    return true;
}

bool writeDirectoryEntries(zip_t* zip, std::filesystem::path const& directory, std::string_view archivePrefix) {
    std::error_code ec;
    if (!std::filesystem::exists(directory, ec) || ec || !std::filesystem::is_directory(directory, ec) || ec) {
        return true;
    }
    for (auto const& entry : std::filesystem::directory_iterator(directory, ec)) {
        if (ec) {
            ports::logError("Unable to iterate directory {}: {}", core::util::pathToUtf8(directory), ec.message());
            return false;
        }
        if (!entry.is_regular_file(ec) || ec) continue;
        auto const entryName = toZipPath(std::filesystem::path(archivePrefix) / entry.path().filename());
        if (!writeFileEntry(zip, entry.path(), entryName)) {
            return false;
        }
    }
    return true;
}

} // namespace

bool ReplayArchiveExporter::exportReplay(
    std::filesystem::path const&      recordDir,
    std::filesystem::path const&      outputFile,
    std::string_view                  name,
    ReplayResourcePackWriterFn const& writeResourcePacks
) {
    ports::logDebug("Exporting {} to {}", core::util::pathToUtf8(recordDir), core::util::pathToUtf8(outputFile));

    auto meta = tryReadMeta(recordDir / "metadata.json");
    if (!meta.has_value()) meta = tryReadMeta(recordDir / "metadata.json.old");
    if (!meta.has_value()) {
        ports::logError("Cannot export, both metadata files are invalid");
        return false;
    }

    if (!name.empty()) meta->name = name;

    std::error_code ec;
    for (auto it = meta->chunks.begin(); it != meta->chunks.end();) {
        auto const& chunkName = it->first;
        auto const  chunkPath = recordDir / chunkName;

        ec.clear();
        if (!std::filesystem::exists(chunkPath, ec) || ec) {
            ports::logWarn("Cannot find chunk path: {}, skipping", core::util::pathToUtf8(chunkPath));
            it = meta->chunks.erase(it);
        } else {
            ++it;
        }
    }

    if (meta->chunks.empty()) {
        ports::logError("Cannot export, no chunk files exist");
        return false;
    }

    if (!outputFile.parent_path().empty()) {
        ec.clear();
        std::filesystem::create_directories(outputFile.parent_path(), ec);
        if (ec) {
            ports::logError("Unable to create parent directories: {}", ec.message());
        }
    }

    auto const       outputPath = core::util::pathToUtf8(outputFile);
    int              zipError   = 0;
    ScopedZipArchive archive(zip_open(outputPath.c_str(), ZIP_CREATE | ZIP_TRUNCATE, &zipError));
    if (!archive) {
        zip_error_t error;
        zip_error_init_with_code(&error, zipError);
        ports::logError("Exception exporting replay: {}", zip_error_strerror(&error));
        zip_error_fini(&error);
        return false;
    }

    bool closeZip = true;

    std::string const metadataJson = meta->toJson();
    if (!writeBufferEntry(archive.get(), "metadata.json", metadataJson)) {
        closeZip = false;
    }

    if (closeZip) {
        closeZip = writeDirectoryEntries(archive.get(), recordDir / "level_chunk_caches", "level_chunk_caches");
    }
    if (closeZip) {
        closeZip = writeDirectoryEntries(archive.get(), recordDir / "sounds", "sounds");
    }

    auto const levelChunkCachePath = recordDir / "level_chunk_cache";
    ec.clear();
    if (closeZip && std::filesystem::exists(levelChunkCachePath, ec) && !ec) {
        closeZip = writeFileEntry(archive.get(), levelChunkCachePath, "level_chunk_cache");
    }

    auto const iconPath = recordDir / "icon.png";
    ec.clear();
    if (closeZip && std::filesystem::exists(iconPath, ec) && !ec) {
        closeZip = writeFileEntry(archive.get(), iconPath, "icon.png");
    }

    if (closeZip && writeResourcePacks) {
        auto const stats = writeResourcePacks(archive.get(), recordDir);
        if (stats.packs > 0) {
            ports::logDebug(
                "Added {} resource packs ({} files, {} bytes) to the replay",
                stats.packs,
                stats.entries,
                stats.bytes
            );
        }
    }

    if (closeZip) {
        for (auto const& [chunkName, _] : meta->chunks) {
            auto const chunkPath = recordDir / chunkName;
            if (!writeFileEntry(archive.get(), chunkPath, chunkName)) {
                closeZip = false;
                break;
            }
        }
    }

    if (!closeZip || !archive.close()) {
        return false;
    }

    ec.clear();
    std::filesystem::remove_all(recordDir, ec);
    if (ec) {
        ports::logError("Exception deleting record folder: {}", ec.message());
    }
    return true;
}

std::optional<format::PlaybackMeta> ReplayArchiveExporter::tryReadMeta(std::filesystem::path const& file) {
    std::ifstream metadata(file, std::ios::binary);
    if (!metadata.is_open()) {
        ports::logError("Metadata JSON doesn't exist!");
        return std::nullopt;
    }

    std::stringstream buffer;
    buffer << metadata.rdbuf();

    try {
        std::string const json = buffer.str();
        if (json.empty()) {
            ports::logError("Metadata JSON is empty");
            return std::nullopt;
        }
        return format::PlaybackMeta::fromJson(json);
    } catch (std::exception const& e) {
        ports::logError("Failed to read playback metadata: {}", e.what());
        return std::nullopt;
    }
}

} // namespace playback::core::recording
