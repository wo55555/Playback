#include "playback/platform/android/runtime/AndroidReplayStore.h"

#include "nlohmann/json.hpp"
#include "playback/core/i18n/I18n.h"
#include "playback/core/util/PathUtf8.h"
#include "playback/ports/PlatformHost.h"

#include <zlib.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <limits>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace playback::platform::android {

namespace {

using json = nlohmann::ordered_json;
using namespace playback::i18n::literals;

constexpr uint32_t kZipLocalFileSig    = 0x04034b50u;
constexpr uint32_t kZipCentralDirSig   = 0x02014b50u;
constexpr uint32_t kZipEocdSig         = 0x06054b50u;
constexpr uint16_t kZipMethodStore     = 0;
constexpr uint16_t kZipMethodDeflate   = 8;
constexpr uint16_t kZipFlagUtf8        = 0x0800u;
constexpr uint16_t kZipDefaultTime     = 0x0000u;
constexpr uint16_t kZipDefaultDate     = 0x5421u;
constexpr size_t   kMaxMetadataBytes   = 2u * 1024u * 1024u;
constexpr size_t   kMaxTrackJsonBytes  = 32u * 1024u * 1024u;
constexpr size_t   kMaxBlobBytes       = 128u * 1024u * 1024u;
constexpr size_t   kMaxThumbnailBytes  = 16u * 1024u * 1024u;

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

struct ZipWriteEntry {
    std::string          name;
    std::vector<uint8_t> data;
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
    uLong crc = ::crc32(0L, Z_NULL, 0);
    size_t off = 0;
    while (off < size) {
        size_t const chunk = std::min<size_t>(size - off, 1u << 20);
        crc                = ::crc32(crc, reinterpret_cast<Bytef const*>(data + off), static_cast<uInt>(chunk));
        off += chunk;
    }
    return static_cast<uint32_t>(crc);
}

[[nodiscard]] std::string lowerAscii(std::string_view value) {
    std::string out(value);
    for (char& ch : out) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return out;
}

[[nodiscard]] bool isReplayArchiveExtension(std::filesystem::path const& path) {
    auto const ext = lowerAscii(path.extension().string());
    return ext == ".playback" || ext == ".zip";
}

[[nodiscard]] std::string sanitizeReplayName(std::string_view input) {
    std::string const raw(input);
    auto const        first = raw.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    auto const  last    = raw.find_last_not_of(" \t\r\n");
    std::string trimmed = raw.substr(first, last - first + 1);

    std::string result;
    result.reserve(trimmed.size());
    for (char ch : trimmed) {
        switch (ch) {
        case '/':
        case '\\':
        case ':':
        case '*':
        case '?':
        case '"':
        case '<':
        case '>':
        case '|':
            continue;
        default:
            if (static_cast<unsigned char>(ch) < 0x20u) continue;
            result.push_back(ch);
            break;
        }
    }
    while (!result.empty() && (result.back() == ' ' || result.back() == '.')) {
        result.pop_back();
    }
    return result;
}

[[nodiscard]] std::string makeTimestampName() {
    auto const now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm    tm{};
#if defined(_WIN32)
    localtime_s(&tm, &now);
#else
    localtime_r(&now, &tm);
#endif
    std::ostringstream oss;
    oss << "Recording_" << std::put_time(&tm, "%Y%m%d_%H%M%S");
    return oss.str();
}

[[nodiscard]] std::string makePseudoUuid() {
    auto const ticks = static_cast<uint64_t>(
        std::chrono::high_resolution_clock::now().time_since_epoch().count()
    );
    std::ostringstream oss;
    oss << std::hex << std::setfill('0') << std::setw(8) << (ticks & 0xFFFFFFFFu) << '-'
        << std::setw(4) << ((ticks >> 32) & 0xFFFFu) << "-4"
        << std::setw(3) << ((ticks >> 48) & 0x0FFFu) << "-8000-"
        << std::setw(12) << (ticks ^ 0x5a17c0de1234ull);
    return oss.str();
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

    size_t const scanSize = static_cast<size_t>(std::min<uint64_t>(fileSize, 22u + 65535u));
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
    std::ifstream&    stream,
    uint64_t          fileSize,
    ZipCdEntry const& entry,
    std::vector<uint8_t>& outCompressed,
    std::string&      outError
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
            if (rc == Z_OK) {
                // Handle single-step partial progress if zlib needed another pass.
                while (rc == Z_OK && zs.avail_out > 0) {
                    rc = ::inflate(&zs, Z_FINISH);
                }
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

[[nodiscard]] std::optional<std::vector<uint8_t>> readZipEntryBytes(
    std::filesystem::path const& archivePath,
    std::string_view             entryName,
    size_t                       maxBytes,
    std::string*                 outError = nullptr
) {
    std::string localError;
    std::string& err = outError ? *outError : localError;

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
        return decoded;
    }

    err = "Missing entry: " + std::string(entryName);
    return std::nullopt;
}

[[nodiscard]] std::optional<std::string> readZipEntryText(
    std::filesystem::path const& archivePath,
    std::string_view             entryName,
    size_t                       maxBytes,
    std::string*                 outError = nullptr
) {
    auto bytes = readZipEntryBytes(archivePath, entryName, maxBytes, outError);
    if (!bytes) return std::nullopt;
    return std::string(reinterpret_cast<char const*>(bytes->data()), bytes->size());
}

[[nodiscard]] bool writeZipArchive(
    std::filesystem::path const&       archivePath,
    std::vector<ZipWriteEntry> const&  entries,
    std::string&                       outError
) {
    std::error_code ec;
    auto const      parent = archivePath.parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
        if (ec && !std::filesystem::is_directory(parent)) {
            outError = ec.message();
            return false;
        }
    }

    auto const tempPath = std::filesystem::path(archivePath).concat(".tmp");
    {
        std::ofstream out(tempPath, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) {
            outError = "Unable to open output archive " + core::util::pathToUtf8(tempPath);
            return false;
        }

        struct WrittenCd {
            std::string name;
            uint32_t    crc32{};
            uint32_t    size{};
            uint32_t    localOffset{};
        };
        std::vector<WrittenCd> cdEntries;
        cdEntries.reserve(entries.size());

        uint64_t offset = 0;
        for (auto const& entry : entries) {
            if (entry.name.size() > std::numeric_limits<uint16_t>::max()
                || entry.data.size() > std::numeric_limits<uint32_t>::max()) {
                outError = "ZIP entry exceeds 32-bit PKZIP limits";
                return false;
            }
            if (offset > std::numeric_limits<uint32_t>::max()) {
                outError = "ZIP archive offset exceeds 32-bit PKZIP limits";
                return false;
            }

            uint32_t const crc  = computeCrc32(entry.data.data(), entry.data.size());
            uint32_t const size = static_cast<uint32_t>(entry.data.size());
            uint16_t const nlen = static_cast<uint16_t>(entry.name.size());

            std::vector<uint8_t> lfh;
            lfh.reserve(30 + nlen);
            writeLe32(lfh, kZipLocalFileSig);
            writeLe16(lfh, 20);
            writeLe16(lfh, kZipFlagUtf8);
            writeLe16(lfh, kZipMethodStore);
            writeLe16(lfh, kZipDefaultTime);
            writeLe16(lfh, kZipDefaultDate);
            writeLe32(lfh, crc);
            writeLe32(lfh, size);
            writeLe32(lfh, size);
            writeLe16(lfh, nlen);
            writeLe16(lfh, 0);
            lfh.insert(lfh.end(), entry.name.begin(), entry.name.end());

            out.write(reinterpret_cast<char const*>(lfh.data()), static_cast<std::streamsize>(lfh.size()));
            if (!entry.data.empty()) {
                out.write(
                    reinterpret_cast<char const*>(entry.data.data()),
                    static_cast<std::streamsize>(entry.data.size())
                );
            }
            if (!out) {
                outError = "Failed writing ZIP entry " + entry.name;
                return false;
            }

            cdEntries.push_back({entry.name, crc, size, static_cast<uint32_t>(offset)});
            offset += lfh.size() + entry.data.size();
        }

        if (offset > std::numeric_limits<uint32_t>::max()) {
            outError = "ZIP Central Directory offset exceeds 32-bit PKZIP limits";
            return false;
        }
        uint32_t const cdOffset = static_cast<uint32_t>(offset);

        std::vector<uint8_t> cdBytes;
        for (auto const& cd : cdEntries) {
            uint16_t const nlen = static_cast<uint16_t>(cd.name.size());
            writeLe32(cdBytes, kZipCentralDirSig);
            writeLe16(cdBytes, (3u << 8) | 20u);
            writeLe16(cdBytes, 20);
            writeLe16(cdBytes, kZipFlagUtf8);
            writeLe16(cdBytes, kZipMethodStore);
            writeLe16(cdBytes, kZipDefaultTime);
            writeLe16(cdBytes, kZipDefaultDate);
            writeLe32(cdBytes, cd.crc32);
            writeLe32(cdBytes, cd.size);
            writeLe32(cdBytes, cd.size);
            writeLe16(cdBytes, nlen);
            writeLe16(cdBytes, 0);
            writeLe16(cdBytes, 0);
            writeLe16(cdBytes, 0);
            writeLe16(cdBytes, 0);
            writeLe32(cdBytes, 0);
            writeLe32(cdBytes, cd.localOffset);
            cdBytes.insert(cdBytes.end(), cd.name.begin(), cd.name.end());
        }

        if (!cdBytes.empty()) {
            out.write(reinterpret_cast<char const*>(cdBytes.data()), static_cast<std::streamsize>(cdBytes.size()));
        }

        std::vector<uint8_t> eocd;
        eocd.reserve(22);
        writeLe32(eocd, kZipEocdSig);
        writeLe16(eocd, 0);
        writeLe16(eocd, 0);
        writeLe16(eocd, static_cast<uint16_t>(cdEntries.size()));
        writeLe16(eocd, static_cast<uint16_t>(cdEntries.size()));
        writeLe32(eocd, static_cast<uint32_t>(cdBytes.size()));
        writeLe32(eocd, cdOffset);
        writeLe16(eocd, 0);
        out.write(reinterpret_cast<char const*>(eocd.data()), static_cast<std::streamsize>(eocd.size()));

        out.flush();
        if (!out) {
            outError = "Failed flushing ZIP archive";
            return false;
        }
    }

    ec.clear();
    std::filesystem::rename(tempPath, archivePath, ec);
    if (ec) {
        std::error_code rmEc;
        std::filesystem::remove(tempPath, rmEc);
        outError = ec.message();
        return false;
    }
    return true;
}

[[nodiscard]] bool replaceZipEntryInPlace(
    std::filesystem::path const& archivePath,
    std::string_view             targetEntryName,
    std::string_view             replacementContent,
    std::string&                 outError
) {
    std::error_code ec;
    auto const      fileSize = std::filesystem::file_size(archivePath, ec);
    if (ec) {
        outError = ec.message();
        return false;
    }

    std::vector<ZipCdEntry> oldEntries;
    struct PreservedEntry {
        ZipCdEntry           cd;
        std::vector<uint8_t> rawPayload;
    };
    std::vector<PreservedEntry> preserved;

    {
        std::ifstream in(archivePath, std::ios::binary);
        if (!in.is_open()) {
            outError = "Unable to open archive for update";
            return false;
        }
        if (!readCentralDirectory(in, fileSize, oldEntries, outError)) {
            return false;
        }
        preserved.reserve(oldEntries.size() + 1);
        for (auto const& cd : oldEntries) {
            PreservedEntry item;
            item.cd = cd;
            if (cd.name == targetEntryName) {
                item.rawPayload.assign(replacementContent.begin(), replacementContent.end());
                item.cd.method           = kZipMethodStore;
                item.cd.flags            = kZipFlagUtf8;
                item.cd.crc32            = computeCrc32(item.rawPayload.data(), item.rawPayload.size());
                item.cd.compressedSize   = static_cast<uint32_t>(item.rawPayload.size());
                item.cd.uncompressedSize = static_cast<uint32_t>(item.rawPayload.size());
            } else {
                if (!readEntryRawPayload(in, fileSize, cd, item.rawPayload, outError)) {
                    return false;
                }
                item.cd.flags = static_cast<uint16_t>(item.cd.flags & ~0x0008u);
            }
            preserved.push_back(std::move(item));
        }
    }

    bool replaced = false;
    for (auto const& item : preserved) {
        if (item.cd.name == targetEntryName) {
            replaced = true;
            break;
        }
    }
    if (!replaced) {
        outError = "Archive missing entry " + std::string(targetEntryName);
        return false;
    }

    auto const tempPath = std::filesystem::path(archivePath).concat(".tmp");
    {
        std::ofstream out(tempPath, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) {
            outError = "Unable to open temp archive for update";
            return false;
        }

        uint64_t offset = 0;
        for (auto& item : preserved) {
            if (offset > std::numeric_limits<uint32_t>::max()) {
                outError = "Updated archive exceeds 32-bit ZIP offset limits";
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
                outError = "Failed writing updated ZIP entry";
                return false;
            }
            offset += lfh.size() + item.rawPayload.size();
        }

        uint32_t const       cdOffset = static_cast<uint32_t>(offset);
        std::vector<uint8_t> cdBytes;
        for (auto const& item : preserved) {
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
        writeLe16(eocd, static_cast<uint16_t>(preserved.size()));
        writeLe16(eocd, static_cast<uint16_t>(preserved.size()));
        writeLe32(eocd, static_cast<uint32_t>(cdBytes.size()));
        writeLe32(eocd, cdOffset);
        writeLe16(eocd, 0);
        out.write(reinterpret_cast<char const*>(eocd.data()), static_cast<std::streamsize>(eocd.size()));

        out.flush();
        if (!out) {
            outError = "Failed flushing updated ZIP archive";
            return false;
        }
    }

    ec.clear();
    std::filesystem::rename(tempPath, archivePath, ec);
    if (ec) {
        std::error_code rmEc;
        std::filesystem::remove(tempPath, rmEc);
        outError = ec.message();
        return false;
    }
    return true;
}

[[nodiscard]] core::format::ReplayCompatibilityMode classifyArchiveCompatibility(
    int              schemaVersion,
    int              replayProtocol,
    std::string_view replayGameVersion,
    int              runtimeProtocol,
    std::string_view runtimeGameVersion
) noexcept {
    if (schemaVersion <= 0) schemaVersion = 1;
    if (runtimeProtocol > 0 && replayProtocol > 0) {
        auto const mode =
            core::format::classifyReplayCompatibility(schemaVersion, 1, replayProtocol, runtimeProtocol);
        if (mode != core::format::ReplayCompatibilityMode::Incompatible) {
            return mode;
        }
    }
    if (!runtimeGameVersion.empty() && !replayGameVersion.empty()) {
        if (replayGameVersion == runtimeGameVersion) {
            return core::format::ReplayCompatibilityMode::SameProtocol;
        }
        return replayGameVersion < runtimeGameVersion ? core::format::ReplayCompatibilityMode::Upgrade
                                                    : core::format::ReplayCompatibilityMode::Downgrade;
    }
    return core::format::ReplayCompatibilityMode::SameProtocol;
}

[[nodiscard]] state::ReplayBrowserEntry parseBrowserEntry(
    std::filesystem::path const& archivePath,
    std::string_view             runtimeGameVersion,
    int                          runtimeProtocolVersion,
    std::string*                 outMetaEntryName = nullptr
) {
    state::ReplayBrowserEntry entry;
    entry.path     = archivePath;
    entry.replayId = core::util::pathToUtf8(archivePath.filename());
    std::string const fileStem = core::util::pathToUtf8(archivePath.stem());

    std::error_code ec;
    entry.fileSize = std::filesystem::file_size(archivePath, ec);
    if (ec) {
        entry.fileSize = 0;
        ec.clear();
    }
    entry.lastModified = std::filesystem::last_write_time(archivePath, ec);
    if (ec) {
        entry.lastModified = {};
        ec.clear();
    }

    std::string metaErr;
    std::string usedMetaName = "metadata.json";
    auto        metaText     = readZipEntryText(archivePath, "metadata.json", kMaxMetadataBytes, &metaErr);
    if (!metaText) {
        auto altMeta = readZipEntryText(archivePath, "meta.json", kMaxMetadataBytes, &metaErr);
        if (altMeta) {
            metaText     = std::move(altMeta);
            usedMetaName = "meta.json";
        }
    }
    if (outMetaEntryName) {
        *outMetaEntryName = usedMetaName;
    }

    if (!metaText) {
        // Check if the file is at least a valid ZIP archive before deciding if it can open.
        std::ifstream testStream(archivePath, std::ios::binary);
        std::vector<ZipCdEntry> cdEntries;
        std::string             cdErr;
        bool const              validZip =
            testStream.is_open() && readCentralDirectory(testStream, entry.fileSize, cdEntries, cdErr);
        entry.replayName = fileStem;
        entry.totalTicks = 200;
        entry.durationTicks = 200;
        entry.compatibilityMode = core::format::ReplayCompatibilityMode::SameProtocol;
        entry.canOpen = validZip;
        if (!validZip) {
            entry.problem = cdErr.empty() ? metaErr : cdErr;
        }
        return entry;
    }

    try {
        auto const j             = json::parse(*metaText);
        int const  schemaVersion = j.value("schemaVersion", 1);

        std::string name = j.value("name", std::string{});
        if (name.empty() || name == "Unnamed") {
            name = fileStem;
        }
        entry.replayName      = std::move(name);
        entry.worldName       = j.value("worldName", std::string{});
        entry.gameVersion     = j.contains("gameVersion") && j["gameVersion"].is_string()
                                  ? j["gameVersion"].get<std::string>()
                                  : j.value("mcVersion", std::string{});
        entry.protocolVersion = j.value("protocolVersion", 0);

        int const totalTicks    = j.value("totalTicks", 0);
        int const durationTicks = j.value("durationTicks", 0);
        entry.totalTicks        = totalTicks > 0 ? totalTicks : durationTicks;
        entry.durationTicks     = durationTicks > 0 ? durationTicks : entry.totalTicks;
        entry.compatibilityMode = classifyArchiveCompatibility(
            schemaVersion,
            entry.protocolVersion,
            entry.gameVersion,
            runtimeProtocolVersion,
            runtimeGameVersion
        );
        entry.canOpen = true;
    } catch (std::exception const& e) {
        entry.replayName        = fileStem;
        entry.totalTicks        = 200;
        entry.durationTicks     = 200;
        entry.compatibilityMode = core::format::ReplayCompatibilityMode::Upgrade;
        entry.canOpen           = true;
        entry.problem           = e.what();
    }

    return entry;
}

void synthesizeFallbackBaseline(AndroidReplayData& data) {
    int const totalTicks = std::max(200, data.entry.totalTicks > 0 ? data.entry.totalTicks : data.entry.durationTicks);
    data.entry.totalTicks    = totalTicks;
    data.entry.durationTicks = totalTicks;

    if (data.samples.empty()) {
        int const stepTicks = 20;
        for (int tick = 0; tick <= totalTicks; tick += stepTicks) {
            float const t     = static_cast<float>(tick) / static_cast<float>(std::max(1, totalTicks));
            float const angle = t * 6.2831853f * 0.25f;
            AndroidRecordedSample sample;
            sample.tick        = tick;
            sample.x           = std::cos(angle) * 8.0f;
            sample.y           = 72.0f;
            sample.z           = std::sin(angle) * 8.0f;
            sample.yaw         = angle * 57.29578f;
            sample.pitch       = 10.0f;
            sample.fov         = 70.0f;
            sample.timeOfDay   = 6000;
            sample.packetCount = 0;
            data.samples.push_back(sample);
        }
        if (data.samples.back().tick != totalTicks) {
            auto last = data.samples.back();
            last.tick = totalTicks;
            data.samples.push_back(last);
        }
    }

    if (data.entities.empty()) {
        auto const&           first = data.samples.front();
        AndroidRecordedEntity recorder;
        recorder.id         = "";
        recorder.name       = "Recorder";
        recorder.x          = first.x;
        recorder.y          = first.y - 1.62f;
        recorder.z          = first.z;
        recorder.isPlayer   = true;
        recorder.isRecorder = true;
        data.entities.push_back(std::move(recorder));
    }
}

[[nodiscard]] std::string buildMetadataJson(AndroidReplayData const& data, std::string_view replayUuid) {
    int const totalTicks =
        std::max(1, data.entry.totalTicks > 0 ? data.entry.totalTicks : data.entry.durationTicks);

    json chunks = json::object();
    chunks["0"] = json{
        {"duration",          totalTicks},
        {"forcePlaySnapshot", false     },
    };

    json meta{
        {"schemaVersion",   1                                                             },
        {"replayUuid",      std::string(replayUuid)                                       },
        {"name",            data.entry.replayName.empty() ? "Unnamed" : data.entry.replayName},
        {"worldName",       data.entry.worldName                                          },
        {"totalTicks",      totalTicks                                                    },
        {"gameVersion",     data.entry.gameVersion                                        },
        {"protocolVersion", data.entry.protocolVersion                                    },
        {"chunks",          std::move(chunks)                                             },
    };
    return meta.dump();
}

[[nodiscard]] std::string buildTrackJson(std::vector<AndroidRecordedSample> const& samples) {
    json arr = json::array();
    for (auto const& s : samples) {
        arr.push_back(json{
            {"tick",        s.tick       },
            {"x",           s.x          },
            {"y",           s.y          },
            {"z",           s.z          },
            {"yaw",         s.yaw        },
            {"pitch",       s.pitch      },
            {"fov",         s.fov        },
            {"timeOfDay",   s.timeOfDay  },
            {"packetCount", s.packetCount},
        });
    }
    return json{{"version", 1}, {"samples", std::move(arr)}}.dump();
}

[[nodiscard]] std::string buildEntitiesJson(std::vector<AndroidRecordedEntity> const& entities) {
    json arr = json::array();
    for (auto const& e : entities) {
        arr.push_back(json{
            {"id",         e.id        },
            {"name",       e.name      },
            {"x",          e.x         },
            {"y",          e.y         },
            {"z",          e.z         },
            {"isPlayer",   e.isPlayer  },
            {"isRecorder", e.isRecorder},
        });
    }
    return arr.dump();
}

} // namespace

state::ReplayBrowserSnapshot AndroidReplayStore::scanReplays(
    std::filesystem::path const& replaysDir,
    std::string_view             runtimeGameVersion,
    int                          runtimeProtocolVersion,
    std::uint64_t                revision
) {
    state::ReplayBrowserSnapshot snapshot;
    snapshot.revision = revision;

    std::error_code ec;
    if (!std::filesystem::exists(replaysDir, ec) || !std::filesystem::is_directory(replaysDir, ec)) {
        return snapshot;
    }

    std::filesystem::directory_iterator iter(replaysDir, ec);
    std::filesystem::directory_iterator end;
    while (!ec && iter != end) {
        auto const& dirEntry = *iter;
        if (dirEntry.is_regular_file(ec) && !ec && isReplayArchiveExtension(dirEntry.path())) {
            snapshot.replays.push_back(
                parseBrowserEntry(dirEntry.path(), runtimeGameVersion, runtimeProtocolVersion)
            );
        }
        iter.increment(ec);
    }

    if (ec) {
        ports::logWarn("Unable to enumerate Android replay folder {}: {}", core::util::pathToUtf8(replaysDir), ec.message());
    }

    std::stable_sort(
        snapshot.replays.begin(),
        snapshot.replays.end(),
        [](state::ReplayBrowserEntry const& a, state::ReplayBrowserEntry const& b) {
            if (a.lastModified != b.lastModified) {
                return a.lastModified > b.lastModified;
            }
            return lowerAscii(a.replayId) < lowerAscii(b.replayId);
        }
    );

    return snapshot;
}

bool AndroidReplayStore::loadReplay(
    std::filesystem::path const& archivePath,
    AndroidReplayData&           outData,
    std::string&                 outError,
    std::string_view             runtimeGameVersion,
    int                          runtimeProtocolVersion
) {
    outData = {};
    outError.clear();

    std::error_code ec;
    if (!std::filesystem::is_regular_file(archivePath, ec)) {
        outError = ec ? ec.message() : "Replay archive not found";
        return false;
    }

    outData.entry = parseBrowserEntry(archivePath, runtimeGameVersion, runtimeProtocolVersion);
    if (!outData.entry.canOpen) {
        outError = outData.entry.problem.empty() ? "Invalid replay archive" : outData.entry.problem;
        return false;
    }

    if (auto trackText = readZipEntryText(archivePath, "android_track.json", kMaxTrackJsonBytes)) {
        try {
            auto const root    = json::parse(*trackText);
            auto const samples = root.is_object() && root.contains("samples") ? root["samples"] : root;
            if (samples.is_array()) {
                outData.samples.reserve(samples.size());
                for (auto const& item : samples) {
                    if (!item.is_object()) continue;
                    AndroidRecordedSample s;
                    s.tick        = item.value("tick", 0);
                    s.x           = item.value("x", 0.0f);
                    s.y           = item.value("y", 70.0f);
                    s.z           = item.value("z", 0.0f);
                    s.yaw         = item.value("yaw", 0.0f);
                    s.pitch       = item.value("pitch", 0.0f);
                    s.fov         = item.value("fov", 70.0f);
                    s.timeOfDay   = item.value("timeOfDay", 6000);
                    s.packetCount = item.value("packetCount", 0u);
                    outData.samples.push_back(s);
                }
            }
        } catch (std::exception const& e) {
            ports::logWarn("Failed parsing android_track.json in {}: {}", core::util::pathToUtf8(archivePath), e.what());
        }
    }

    if (auto entText = readZipEntryText(archivePath, "entities.json", kMaxTrackJsonBytes)) {
        try {
            auto const arr = json::parse(*entText);
            if (arr.is_array()) {
                outData.entities.reserve(arr.size());
                for (auto const& item : arr) {
                    if (!item.is_object()) continue;
                    AndroidRecordedEntity e;
                    e.id         = item.value("id", std::string{});
                    e.name       = item.value("name", std::string{});
                    e.x          = item.value("x", 0.0f);
                    e.y          = item.value("y", 0.0f);
                    e.z          = item.value("z", 0.0f);
                    e.isPlayer   = item.value("isPlayer", false);
                    e.isRecorder = item.value("isRecorder", false);
                    outData.entities.push_back(std::move(e));
                }
            }
        } catch (std::exception const& e) {
            ports::logWarn("Failed parsing entities.json in {}: {}", core::util::pathToUtf8(archivePath), e.what());
        }
    }

    if (auto packetBlob = readZipEntryBytes(archivePath, "packets.bin", kMaxBlobBytes)) {
        outData.rawPacketBlob = std::move(*packetBlob);
    }

    synthesizeFallbackBaseline(outData);
    return true;
}

bool AndroidReplayStore::saveRecordedReplay(
    std::filesystem::path const& replaysDir,
    AndroidReplayData const&     data,
    std::vector<uint8_t> const&  thumbnailPngBytes,
    std::filesystem::path&       outArchivePath,
    std::string&                 outError
) {
    outArchivePath.clear();
    outError.clear();

    std::error_code ec;
    std::filesystem::create_directories(replaysDir, ec);
    if (ec && !std::filesystem::is_directory(replaysDir)) {
        outError = ec.message();
        return false;
    }

    std::string baseName = sanitizeReplayName(data.entry.replayName);
    if (baseName.empty()) {
        baseName = makeTimestampName();
    }

    auto candidate = replaysDir / core::util::utf8ToPath(baseName + ".playback");
    int  suffix    = 1;
    while (std::filesystem::exists(candidate, ec)) {
        candidate = replaysDir / core::util::utf8ToPath(baseName + " (" + std::to_string(suffix++) + ").playback");
    }

    AndroidReplayData normalized = data;
    normalized.entry.replayName  = baseName;
    if (normalized.entry.totalTicks <= 0 && !normalized.samples.empty()) {
        normalized.entry.totalTicks = std::max(1, normalized.samples.back().tick);
    }
    if (normalized.entry.totalTicks <= 0) {
        normalized.entry.totalTicks = 1;
    }
    normalized.entry.durationTicks = normalized.entry.totalTicks;

    std::string const metaJson     = buildMetadataJson(normalized, makePseudoUuid());
    std::string const trackJson    = buildTrackJson(normalized.samples);
    std::string const entitiesJson = buildEntitiesJson(normalized.entities);

    std::vector<ZipWriteEntry> entries;
    entries.push_back({"metadata.json", std::vector<uint8_t>(metaJson.begin(), metaJson.end())});
    entries.push_back({"android_track.json", std::vector<uint8_t>(trackJson.begin(), trackJson.end())});
    entries.push_back({"entities.json", std::vector<uint8_t>(entitiesJson.begin(), entitiesJson.end())});
    if (!thumbnailPngBytes.empty()) {
        entries.push_back({"icon.png", thumbnailPngBytes});
    }
    if (!normalized.rawPacketBlob.empty()) {
        entries.push_back({"packets.bin", normalized.rawPacketBlob});
    }

    if (!writeZipArchive(candidate, entries, outError)) {
        return false;
    }

    outArchivePath = std::move(candidate);
    return true;
}

bool AndroidReplayStore::renameReplay(
    std::filesystem::path const& archivePath,
    std::string const&           newName,
    std::string&                 outError
) {
    outError.clear();

    std::string const cleanName = sanitizeReplayName(newName);
    if (cleanName.empty()) {
        outError = "playback.replayBrowser.error.emptyName"_tr();
        return false;
    }

    std::string metaEntryName = "metadata.json";
    auto        metaText      = readZipEntryText(archivePath, "metadata.json", kMaxMetadataBytes);
    if (!metaText) {
        metaText = readZipEntryText(archivePath, "meta.json", kMaxMetadataBytes);
        if (metaText) metaEntryName = "meta.json";
    }
    if (!metaText) {
        outError = "playback.replayBrowser.error.renameMissingMetadata"_tr();
        return false;
    }

    std::string updatedJson;
    try {
        auto j    = json::parse(*metaText);
        j["name"] = cleanName;
        updatedJson = j.dump();
    } catch (std::exception const& e) {
        outError = "playback.replayBrowser.error.parseMetadata"_tr(e.what());
        return false;
    }

    if (updatedJson != *metaText && !replaceZipEntryInPlace(archivePath, metaEntryName, updatedJson, outError)) {
        return false;
    }

    auto const ext     = archivePath.extension().string();
    auto const newPath = archivePath.parent_path() / core::util::utf8ToPath(cleanName + (ext.empty() ? ".playback" : ext));
    if (newPath != archivePath) {
        std::error_code ec;
        std::filesystem::rename(archivePath, newPath, ec);
        if (ec) {
            if (updatedJson != *metaText) {
                std::string rollbackError;
                (void)replaceZipEntryInPlace(archivePath, metaEntryName, *metaText, rollbackError);
            }
            outError = "playback.replayBrowser.error.renameFile"_tr(ec.message());
            return false;
        }
    }

    return true;
}

bool AndroidReplayStore::deleteReplays(std::vector<std::filesystem::path> const& paths, std::string& outError) {
    outError.clear();
    bool allRemoved = true;
    for (auto const& path : paths) {
        std::error_code ec;
        if (!std::filesystem::remove(path, ec)) {
            allRemoved = false;
            if (outError.empty()) {
                outError = ec ? ec.message() : "playback.replayBrowser.error.fileNotFound"_tr();
            }
        }
    }
    return allRemoved;
}

std::string AndroidReplayStore::readThumbnailPng(std::filesystem::path const& archivePath) {
    for (std::string_view entryName : {"icon.png", "thumbnail.png", "preview.png"}) {
        if (auto text = readZipEntryText(archivePath, entryName, kMaxThumbnailBytes)) {
            return std::move(*text);
        }
    }
    return {};
}

} // namespace playback::platform::android
