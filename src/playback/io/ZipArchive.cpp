#include "playback/io/ZipArchive.h"

#include "playback/utils/PathUtf8.h"

#include <zip.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <system_error>
#include <utility>

namespace playback::io {

namespace {

using ZipPtr = std::unique_ptr<zip_t, decltype(&zip_discard)>;

[[nodiscard]] std::string formatZipErrorCode(int zipError) {
    zip_error_t error{};
    zip_error_init_with_code(&error, zipError);
    std::string message = zip_error_strerror(&error);
    zip_error_fini(&error);
    return message;
}

[[nodiscard]] ZipPtr openZip(std::filesystem::path const& path, int flags, std::string& error) {
    auto const pathUtf8 = core::util::pathToUtf8(path);
    int        zipError = 0;
    ZipPtr     archive(zip_open(pathUtf8.c_str(), flags, &zipError), &zip_discard);
    if (!archive) {
        error = formatZipErrorCode(zipError);
    }
    return archive;
}

void removeQuietly(std::filesystem::path const& path) noexcept {
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

} // namespace

ZipEntryReadResult
readEntryDetailed(std::filesystem::path const& archivePath, std::string_view entryName, std::size_t maxBytes) {

    std::string openError;
    auto        archive = openZip(archivePath, ZIP_RDONLY, openError);
    if (!archive) {
        return {ZipEntryReadStatus::Error, {}, std::move(openError)};
    }

    std::string const nameStr(entryName);
    zip_stat_t        stat{};
    zip_stat_init(&stat);
    if (zip_stat(archive.get(), nameStr.c_str(), 0, &stat) != 0) {
        auto const status = zip_error_code_zip(zip_get_error(archive.get())) == ZIP_ER_NOENT
                              ? ZipEntryReadStatus::NotFound
                              : ZipEntryReadStatus::Error;
        return {status, {}, zip_strerror(archive.get())};
    }

    if ((stat.valid & ZIP_STAT_SIZE) == 0) {
        return {ZipEntryReadStatus::Error, {}, "Archive entry size is unavailable"};
    }
    if (stat.size > maxBytes) {
        return {ZipEntryReadStatus::TooLarge, {}, "Archive entry size exceeds the allowed limit"};
    }
    if ((stat.valid & ZIP_STAT_INDEX) == 0) {
        return {ZipEntryReadStatus::Error, {}, "Archive entry index is unavailable"};
    }

    std::unique_ptr<zip_file_t, decltype(&zip_fclose)> file(zip_fopen_index(archive.get(), stat.index, 0), &zip_fclose);
    if (!file) {
        return {ZipEntryReadStatus::Error, {}, zip_strerror(archive.get())};
    }

    std::string data(static_cast<std::size_t>(stat.size), '\0');
    auto const  readBytes = zip_fread(file.get(), data.data(), data.size());
    if (readBytes < 0) {
        return {ZipEntryReadStatus::Error, {}, zip_file_strerror(file.get())};
    }
    if (static_cast<zip_uint64_t>(readBytes) != stat.size) {
        return {ZipEntryReadStatus::Error, {}, "Unexpected end of archive entry"};
    }

    if (zip_fclose(file.release()) != 0) {
        return {ZipEntryReadStatus::Error, {}, zip_strerror(archive.get())};
    }

    return {ZipEntryReadStatus::Ok, std::move(data), {}};
}

bool hasEntry(std::filesystem::path const& archivePath, std::string_view entryName) {
    std::string openError;
    auto        archive = openZip(archivePath, ZIP_RDONLY, openError);
    if (!archive) {
        return false;
    }

    std::string const nameStr(entryName);
    zip_stat_t        stat{};
    zip_stat_init(&stat);
    return zip_stat(archive.get(), nameStr.c_str(), 0, &stat) == 0;
}

bool replaceEntry(
    std::filesystem::path const& archivePath,
    std::string_view             entryName,
    std::string_view             content,
    std::string&                 error
) {
    error.clear();

    auto archive = openZip(archivePath, ZIP_CREATE, error);
    if (!archive) {
        return false;
    }

    std::string const nameStr(entryName);
    void const* const buffer = content.empty() ? static_cast<void const*>("") : content.data();
    zip_source_t*     source = zip_source_buffer(archive.get(), buffer, content.size(), 0);
    if (!source) {
        error = zip_strerror(archive.get());
        return false;
    }

    zip_int64_t const index = zip_name_locate(archive.get(), nameStr.c_str(), 0);
    bool const        added =
        index >= 0 ? (zip_file_replace(archive.get(), static_cast<zip_uint64_t>(index), source, ZIP_FL_ENC_UTF_8) == 0)
                          : (zip_file_add(archive.get(), nameStr.c_str(), source, ZIP_FL_OVERWRITE | ZIP_FL_ENC_UTF_8) >= 0);
    if (!added) {
        zip_source_free(source);
        error = zip_strerror(archive.get());
        return false;
    }

    if (zip_close(archive.get()) != 0) {
        error = zip_strerror(archive.get());
        return false;
    }
    (void)archive.release();
    return true;
}

bool writeArchive(
    std::filesystem::path const&      archivePath,
    std::vector<ZipWriteEntry> const& entries,
    std::string&                      error
) {
    error.clear();

    std::error_code ec;
    auto const      parent = archivePath.parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
        if (ec) {
            error = ec.message();
            return false;
        }
    }

    static std::atomic<std::uint64_t> sequence{0};
    auto tempPath = archivePath;
    tempPath += ".tmp." + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "."
              + std::to_string(sequence.fetch_add(1, std::memory_order_relaxed));
    {
        auto archive = openZip(tempPath, ZIP_CREATE | ZIP_TRUNCATE, error);
        if (!archive) {
            removeQuietly(tempPath);
            return false;
        }

        for (auto const& entry : entries) {
            void const* const buffer = entry.data.empty() ? static_cast<void const*>("") : entry.data.data();
            zip_source_t*     source = zip_source_buffer(archive.get(), buffer, entry.data.size(), 0);
            if (!source) {
                error = zip_strerror(archive.get());
                archive.reset();
                removeQuietly(tempPath);
                return false;
            }

            if (zip_file_add(archive.get(), entry.name.c_str(), source, ZIP_FL_OVERWRITE | ZIP_FL_ENC_UTF_8) < 0) {
                zip_source_free(source);
                error = zip_strerror(archive.get());
                archive.reset();
                removeQuietly(tempPath);
                return false;
            }
        }

        if (zip_close(archive.get()) != 0) {
            error = zip_strerror(archive.get());
            archive.reset();
            removeQuietly(tempPath);
            return false;
        }
        (void)archive.release();
    }

    std::filesystem::rename(tempPath, archivePath, ec);
    if (ec) {
        error = ec.message();
        removeQuietly(tempPath);
        return false;
    }

    return true;
}

} // namespace playback::io
