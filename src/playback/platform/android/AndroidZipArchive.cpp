#include "playback/platform/android/AndroidZipArchive.h"

#include "playback/core/util/PathUtf8.h"

#include <zlib.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace playback::platform::android {

namespace {

constexpr uint32_t kZipLocalFileSig  = 0x04034b50u;
constexpr uint32_t kZipCentralDirSig = 0x02014b50u;
constexpr uint32_t kZipEocdSig       = 0x06054b50u;
constexpr uint16_t kZipMethodStore   = 0;
constexpr uint16_t kZipMethodDeflate = 8;
constexpr uint16_t kZipFlagUtf8      = 0x0800u;
constexpr uint16_t kZipDefaultTime   = 0x0000u;
constexpr uint16_t kZipDefaultDate   = 0x5421u;

struct ZipCdEntry {
    std::string name;
    uint16_t    flags{};
    uint16_t    method{};
    uint16_t    modTime{};
    uint16_t    modDate{};
    uint32_t    crc32{};
    uint32_t    compressedSize{};
    uint32_t    uncompressedSize{};
    uint32_t    localHeaderOffset{};
};

struct PreservedZipEntry {
    ZipCdEntry           cd;
    std::vector<uint8_t> rawPayload;
};

[[nodiscard]] uint16_t readLe16(uint8_t const* p) noexcept {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

[[nodiscard]] uint32_t readLe32(uint8_t const* p) noexcept {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16)
         | (static_cast<uint32_t>(p[3]) << 24);
}

void writeLe16(std::vector<uint8_t>& dst, uint16_t value) {
    dst.push_back(static_cast<uint8_t>(value & 0xFFu));
    dst.push_back(static_cast<uint8_t>((value >> 8) & 0xFFu));
}

void writeLe32(std::vector<uint8_t>& dst, uint32_t value) {
    dst.push_back(static_cast<uint8_t>(value & 0xFFu));
    dst.push_back(static_cast<uint8_t>((value >> 8) & 0xFFu));
    dst.push_back(static_cast<uint8_t>((value >> 16) & 0xFFu));
    dst.push_back(static_cast<uint8_t>((value >> 24) & 0xFFu));
}

[[nodiscard]] uint32_t computeCrc32(uint8_t const* data, size_t size) noexcept {
    uLong  crc = ::crc32(0L, Z_NULL, 0);
    size_t off = 0;
    while (off < size) {
        size_t const chunk = std::min<size_t>(size - off, 1u << 20);
        crc                = ::crc32(crc, reinterpret_cast<Bytef const*>(data + off), static_cast<uInt>(chunk));
        off += chunk;
    }
    return static_cast<uint32_t>(crc);
}

[[nodiscard]] bool readCentralDirectory(
    std::ifstream&           stream,
    uint64_t                 fileSize,
    std::vector<ZipCdEntry>& outEntries,
    std::string&             outError
) {
    outEntries.clear();
    if (fileSize < 22) {
        outError = "Archive is smaller than minimum ZIP size";
        return false;
    }

    size_t const   scanSize  = static_cast<size_t>(std::min<uint64_t>(fileSize, 22u + 65535u));
    uint64_t const scanStart = fileSize - scanSize;
    stream.seekg(static_cast<std::streamoff>(scanStart), std::ios::beg);
    if (!stream) {
        outError = "Unable to seek archive tail";
        return false;
    }

    std::vector<uint8_t> tail(scanSize);
    stream.read(reinterpret_cast<char*>(tail.data()), static_cast<std::streamsize>(scanSize));
    if (!stream) {
        outError = "Unable to read archive EOCD";
        return false;
    }

    size_t eocdOffset = std::string::npos;
    for (size_t i = scanSize - 22;; --i) {
        if (readLe32(tail.data() + i) == kZipEocdSig) {
            uint16_t const commentLen = readLe16(tail.data() + i + 20);
            if (i + 22u + commentLen == scanSize) {
                eocdOffset = i;
                break;
            }
        }
        if (i == 0) break;
    }

    if (eocdOffset == std::string::npos) {
        outError = "Missing ZIP End-of-Central-Directory record";
        return false;
    }

    uint16_t const cdCount  = readLe16(tail.data() + eocdOffset + 10);
    uint32_t const cdSize   = readLe32(tail.data() + eocdOffset + 12);
    uint32_t const cdOffset = readLe32(tail.data() + eocdOffset + 16);

    if (static_cast<uint64_t>(cdOffset) + cdSize > fileSize) {
        outError = "ZIP Central Directory exceeds file bounds";
        return false;
    }

    std::vector<uint8_t> cd(cdSize);
    stream.seekg(static_cast<std::streamoff>(cdOffset), std::ios::beg);
    if (cdSize > 0) {
        stream.read(reinterpret_cast<char*>(cd.data()), static_cast<std::streamsize>(cdSize));
        if (!stream) {
            outError = "Unable to read ZIP Central Directory";
            return false;
        }
    }

    outEntries.reserve(cdCount);
    size_t pos = 0;
    for (uint16_t idx = 0; idx < cdCount; ++idx) {
        if (pos + 46 > cdSize || readLe32(cd.data() + pos) != kZipCentralDirSig) {
            outError = "Corrupt ZIP Central Directory header";
            return false;
        }
        ZipCdEntry entry;
        entry.flags             = readLe16(cd.data() + pos + 8);
        entry.method            = readLe16(cd.data() + pos + 10);
        entry.modTime           = readLe16(cd.data() + pos + 12);
        entry.modDate           = readLe16(cd.data() + pos + 14);
        entry.crc32             = readLe32(cd.data() + pos + 16);
        entry.compressedSize    = readLe32(cd.data() + pos + 20);
        entry.uncompressedSize  = readLe32(cd.data() + pos + 24);
        uint16_t const nameLen  = readLe16(cd.data() + pos + 28);
        uint16_t const extraLen = readLe16(cd.data() + pos + 30);
        uint16_t const cmtLen   = readLe16(cd.data() + pos + 32);
        entry.localHeaderOffset = readLe32(cd.data() + pos + 42);

        if (pos + 46u + nameLen + extraLen + cmtLen > cdSize) {
            outError = "Truncated ZIP Central Directory entry";
            return false;
        }
        entry.name.assign(reinterpret_cast<char const*>(cd.data() + pos + 46), nameLen);
        outEntries.push_back(std::move(entry));
        pos += 46u + nameLen + extraLen + cmtLen;
    }

    return true;
}

[[nodiscard]] bool readEntryRawPayload(
    std::ifstream&        stream,
    uint64_t              fileSize,
    ZipCdEntry const&     entry,
    std::vector<uint8_t>& outCompressed,
    std::string&          outError
) {
    if (static_cast<uint64_t>(entry.localHeaderOffset) + 30u > fileSize) {
        outError = "ZIP local header out of bounds";
        return false;
    }
    uint8_t lfh[30]{};
    stream.seekg(static_cast<std::streamoff>(entry.localHeaderOffset), std::ios::beg);
    stream.read(reinterpret_cast<char*>(lfh), 30);
    if (!stream || readLe32(lfh) != kZipLocalFileSig) {
        outError = "Invalid ZIP local file header";
        return false;
    }

    uint16_t const lfhNameLen  = readLe16(lfh + 26);
    uint16_t const lfhExtraLen = readLe16(lfh + 28);
    uint64_t const dataOffset  = static_cast<uint64_t>(entry.localHeaderOffset) + 30u + lfhNameLen + lfhExtraLen;
    if (dataOffset + entry.compressedSize > fileSize) {
        outError = "ZIP entry payload exceeds file size";
        return false;
    }

    outCompressed.resize(entry.compressedSize);
    if (entry.compressedSize > 0) {
        stream.seekg(static_cast<std::streamoff>(dataOffset), std::ios::beg);
        stream.read(reinterpret_cast<char*>(outCompressed.data()), static_cast<std::streamsize>(entry.compressedSize));
        if (!stream) {
            outError = "Unable to read ZIP entry payload";
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool decompressZipEntry(
    ZipCdEntry const&           entry,
    std::vector<uint8_t> const& compressed,
    std::vector<uint8_t>&       outBytes,
    size_t                      maxBytes,
    std::string&                outError
) {
    if (entry.uncompressedSize > maxBytes) {
        outError = "ZIP entry exceeds maximum allowed size";
        return false;
    }

    if (entry.method == kZipMethodStore) {
        if (compressed.size() != entry.uncompressedSize) {
            outError = "Stored ZIP entry size mismatch";
            return false;
        }
        outBytes = compressed;
    } else if (entry.method == kZipMethodDeflate) {
        outBytes.resize(entry.uncompressedSize);
        if (entry.uncompressedSize > 0) {
            z_stream zs{};
            if (::inflateInit2(&zs, -MAX_WBITS) != Z_OK) {
                outError = "zlib inflateInit2 failed";
                return false;
            }
            zs.next_in   = const_cast<Bytef*>(reinterpret_cast<Bytef const*>(compressed.data()));
            zs.avail_in  = static_cast<uInt>(compressed.size());
            zs.next_out  = reinterpret_cast<Bytef*>(outBytes.data());
            zs.avail_out = static_cast<uInt>(outBytes.size());

            int rc = ::inflate(&zs, Z_FINISH);
            while (rc == Z_OK && zs.avail_out > 0) {
                rc = ::inflate(&zs, Z_FINISH);
            }
            size_t const produced = zs.total_out;
            ::inflateEnd(&zs);
            if (rc != Z_STREAM_END || produced != entry.uncompressedSize) {
                outError = "zlib inflate failed for entry " + entry.name;
                return false;
            }
        }
    } else {
        outError = "Unsupported ZIP compression method";
        return false;
    }

    if (entry.crc32 != 0 && !outBytes.empty()) {
        uint32_t const actualCrc = computeCrc32(outBytes.data(), outBytes.size());
        if (actualCrc != entry.crc32) {
            outError = "ZIP CRC32 mismatch for entry " + entry.name;
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool writePreservedEntriesAtomically(
    std::filesystem::path const&    archivePath,
    std::vector<PreservedZipEntry>& items,
    std::string&                    outError
) {
    if (items.size() > std::numeric_limits<uint16_t>::max()) {
        outError = "ZIP entry count exceeds 16-bit PKZIP limit";
        return false;
    }

    auto const tempPath = std::filesystem::path(archivePath).concat(".tmp");
    auto const cleanupTemp = [&tempPath]() {
        std::error_code rmEc;
        std::filesystem::remove(tempPath, rmEc);
    };

    {
        std::ofstream out(tempPath, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) {
            outError = "Unable to open output archive " + core::util::pathToUtf8(tempPath);
            return false;
        }

        uint64_t offset = 0;
        for (auto& item : items) {
            if (item.cd.name.size() > std::numeric_limits<uint16_t>::max()) {
                outError = "ZIP entry name exceeds 16-bit PKZIP limit";
                out.close();
                cleanupTemp();
                return false;
            }
            if (offset > std::numeric_limits<uint32_t>::max()) {
                outError = "ZIP archive exceeds 32-bit offset limits";
                out.close();
                cleanupTemp();
                return false;
            }

            item.cd.localHeaderOffset = static_cast<uint32_t>(offset);
            uint16_t const nlen       = static_cast<uint16_t>(item.cd.name.size());

            std::vector<uint8_t> lfh;
            lfh.reserve(30 + nlen);
            writeLe32(lfh, kZipLocalFileSig);
            writeLe16(lfh, 20);
            writeLe16(lfh, item.cd.flags);
            writeLe16(lfh, item.cd.method);
            writeLe16(lfh, item.cd.modTime);
            writeLe16(lfh, item.cd.modDate);
            writeLe32(lfh, item.cd.crc32);
            writeLe32(lfh, item.cd.compressedSize);
            writeLe32(lfh, item.cd.uncompressedSize);
            writeLe16(lfh, nlen);
            writeLe16(lfh, 0);
            lfh.insert(lfh.end(), item.cd.name.begin(), item.cd.name.end());

            out.write(reinterpret_cast<char const*>(lfh.data()), static_cast<std::streamsize>(lfh.size()));
            if (!item.rawPayload.empty()) {
                out.write(
                    reinterpret_cast<char const*>(item.rawPayload.data()),
                    static_cast<std::streamsize>(item.rawPayload.size())
                );
            }
            if (!out) {
                outError = "Failed writing ZIP entry " + item.cd.name;
                out.close();
                cleanupTemp();
                return false;
            }
            offset += lfh.size() + item.rawPayload.size();
        }

        if (offset > std::numeric_limits<uint32_t>::max()) {
            outError = "ZIP Central Directory offset exceeds 32-bit PKZIP limits";
            out.close();
            cleanupTemp();
            return false;
        }
        uint32_t const cdOffset = static_cast<uint32_t>(offset);

        std::vector<uint8_t> cdBytes;
        for (auto const& item : items) {
            uint16_t const nlen = static_cast<uint16_t>(item.cd.name.size());
            writeLe32(cdBytes, kZipCentralDirSig);
            writeLe16(cdBytes, (3u << 8) | 20u);
            writeLe16(cdBytes, 20);
            writeLe16(cdBytes, item.cd.flags);
            writeLe16(cdBytes, item.cd.method);
            writeLe16(cdBytes, item.cd.modTime);
            writeLe16(cdBytes, item.cd.modDate);
            writeLe32(cdBytes, item.cd.crc32);
            writeLe32(cdBytes, item.cd.compressedSize);
            writeLe32(cdBytes, item.cd.uncompressedSize);
            writeLe16(cdBytes, nlen);
            writeLe16(cdBytes, 0);
            writeLe16(cdBytes, 0);
            writeLe16(cdBytes, 0);
            writeLe16(cdBytes, 0);
            writeLe32(cdBytes, 0);
            writeLe32(cdBytes, item.cd.localHeaderOffset);
            cdBytes.insert(cdBytes.end(), item.cd.name.begin(), item.cd.name.end());
        }
        if (!cdBytes.empty()) {
            out.write(reinterpret_cast<char const*>(cdBytes.data()), static_cast<std::streamsize>(cdBytes.size()));
        }

        std::vector<uint8_t> eocd;
        eocd.reserve(22);
        writeLe32(eocd, kZipEocdSig);
        writeLe16(eocd, 0);
        writeLe16(eocd, 0);
        writeLe16(eocd, static_cast<uint16_t>(items.size()));
        writeLe16(eocd, static_cast<uint16_t>(items.size()));
        writeLe32(eocd, static_cast<uint32_t>(cdBytes.size()));
        writeLe32(eocd, cdOffset);
        writeLe16(eocd, 0);
        out.write(reinterpret_cast<char const*>(eocd.data()), static_cast<std::streamsize>(eocd.size()));

        out.flush();
        if (!out) {
            outError = "Failed flushing ZIP archive";
            out.close();
            cleanupTemp();
            return false;
        }
    }

    std::error_code ec;
    std::filesystem::rename(tempPath, archivePath, ec);
    if (ec) {
        cleanupTemp();
        outError = ec.message();
        return false;
    }
    return true;
}

} // namespace

std::optional<std::string> AndroidZipArchive::readEntry(
    std::filesystem::path const& archivePath,
    std::string_view             entryName,
    std::size_t                  maxBytes,
    std::string*                 error
) const {
    if (error) {
        error->clear();
    }
    std::string  localError;
    std::string& err = error ? *error : localError;

    std::error_code ec;
    auto const      fileSize = std::filesystem::file_size(archivePath, ec);
    if (ec) {
        err = ec.message();
        return std::nullopt;
    }

    std::ifstream stream(archivePath, std::ios::binary);
    if (!stream.is_open()) {
        err = "Unable to open archive";
        return std::nullopt;
    }

    std::vector<ZipCdEntry> entries;
    if (!readCentralDirectory(stream, fileSize, entries, err)) {
        return std::nullopt;
    }

    for (auto const& entry : entries) {
        if (entry.name != entryName) continue;
        std::vector<uint8_t> compressed;
        if (!readEntryRawPayload(stream, fileSize, entry, compressed, err)) {
            return std::nullopt;
        }
        std::vector<uint8_t> decoded;
        if (!decompressZipEntry(entry, compressed, decoded, maxBytes, err)) {
            return std::nullopt;
        }
        return std::string(reinterpret_cast<char const*>(decoded.data()), decoded.size());
    }

    err = "Missing entry: " + std::string(entryName);
    return std::nullopt;
}

bool AndroidZipArchive::replaceEntry(
    std::filesystem::path const& archivePath,
    std::string_view             entryName,
    std::string_view             content,
    std::string&                 error
) const {
    error.clear();
    if (entryName.size() > std::numeric_limits<uint16_t>::max()
        || content.size() > std::numeric_limits<uint32_t>::max()) {
        error = "ZIP entry exceeds 32-bit PKZIP limits";
        return false;
    }

    std::error_code ec;
    auto const      fileSize = std::filesystem::file_size(archivePath, ec);
    if (ec) {
        error = ec.message();
        return false;
    }

    std::vector<ZipCdEntry>        oldEntries;
    std::vector<PreservedZipEntry> preserved;

    {
        std::ifstream in(archivePath, std::ios::binary);
        if (!in.is_open()) {
            error = "Unable to open archive for update";
            return false;
        }
        if (!readCentralDirectory(in, fileSize, oldEntries, error)) {
            return false;
        }
        preserved.reserve(oldEntries.size() + 1);
        for (auto const& cd : oldEntries) {
            PreservedZipEntry item;
            item.cd = cd;
            if (cd.name == entryName) {
                item.rawPayload.assign(content.begin(), content.end());
                item.cd.method           = kZipMethodStore;
                item.cd.flags            = kZipFlagUtf8;
                item.cd.crc32            = computeCrc32(item.rawPayload.data(), item.rawPayload.size());
                item.cd.compressedSize   = static_cast<uint32_t>(item.rawPayload.size());
                item.cd.uncompressedSize = static_cast<uint32_t>(item.rawPayload.size());
            } else {
                if (!readEntryRawPayload(in, fileSize, cd, item.rawPayload, error)) {
                    return false;
                }
                item.cd.flags = static_cast<uint16_t>(item.cd.flags & ~0x0008u);
            }
            preserved.push_back(std::move(item));
        }
    }

    bool replaced = false;
    for (auto const& item : preserved) {
        if (item.cd.name == entryName) {
            replaced = true;
            break;
        }
    }
    if (!replaced) {
        PreservedZipEntry appended;
        appended.cd.name             = std::string(entryName);
        appended.cd.flags            = kZipFlagUtf8;
        appended.cd.method           = kZipMethodStore;
        appended.cd.modTime          = kZipDefaultTime;
        appended.cd.modDate          = kZipDefaultDate;
        appended.rawPayload.assign(content.begin(), content.end());
        appended.cd.crc32            = computeCrc32(appended.rawPayload.data(), appended.rawPayload.size());
        appended.cd.compressedSize   = static_cast<uint32_t>(appended.rawPayload.size());
        appended.cd.uncompressedSize = static_cast<uint32_t>(appended.rawPayload.size());
        preserved.push_back(std::move(appended));
    }

    return writePreservedEntriesAtomically(archivePath, preserved, error);
}

bool AndroidZipArchive::writeArchive(
    std::filesystem::path const&             archivePath,
    std::vector<ports::ZipWriteEntry> const& entries,
    std::string&                             error
) const {
    error.clear();

    std::error_code ec;
    auto const      parent = archivePath.parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
        if (ec && !std::filesystem::is_directory(parent)) {
            error = ec.message();
            return false;
        }
    }

    std::vector<PreservedZipEntry> items;
    items.reserve(entries.size());
    for (auto const& entry : entries) {
        if (entry.name.size() > std::numeric_limits<uint16_t>::max()
            || entry.data.size() > std::numeric_limits<uint32_t>::max()) {
            error = "ZIP entry exceeds 32-bit PKZIP limits";
            return false;
        }
        PreservedZipEntry item;
        item.cd.name             = entry.name;
        item.cd.flags            = kZipFlagUtf8;
        item.cd.method           = kZipMethodStore;
        item.cd.modTime          = kZipDefaultTime;
        item.cd.modDate          = kZipDefaultDate;
        item.cd.crc32            = computeCrc32(entry.data.data(), entry.data.size());
        item.cd.compressedSize   = static_cast<uint32_t>(entry.data.size());
        item.cd.uncompressedSize = static_cast<uint32_t>(entry.data.size());
        item.rawPayload          = entry.data;
        items.push_back(std::move(item));
    }

    return writePreservedEntriesAtomically(archivePath, items, error);
}

} // namespace playback::platform::android
