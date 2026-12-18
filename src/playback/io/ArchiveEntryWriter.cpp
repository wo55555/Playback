#include "playback/io/ArchiveEntryWriter.h"
#include "playback/utils/PathUtf8.h"
#include <cstdlib>
#include <cstring>
#include <format>
#include <zip.h>
namespace playback::io {
bool ArchiveEntryWriter::writeBuffer(
    std::string_view         entryName,
    std::span<uint8_t const> data,
    ArchiveCompression       compression
) {
    std::string const name(entryName);
    auto*             copy = std::malloc(data.empty() ? 1u : data.size());
    if (!copy) return fail(name);
    if (!data.empty()) std::memcpy(copy, data.data(), data.size());
    auto* source = zip_source_buffer(mZip, copy, data.size(), 1);
    if (!source) std::free(copy);
    return add(name, source, compression);
}

bool ArchiveEntryWriter::writeFile(
    std::string_view             entryName,
    std::filesystem::path const& file,
    ArchiveCompression           compression
) {
    std::string const name(entryName);
    auto const        path = core::util::pathToUtf8(file);
    auto const        size = std::filesystem::file_size(file);
    return add(name, zip_source_file(mZip, path.c_str(), 0, static_cast<zip_int64_t>(size)), compression);
}

bool ArchiveEntryWriter::fail(std::string const& name) {
    mGood  = false;
    mError = std::format("Unable to archive {}: {}", name, zip_strerror(mZip));
    return false;
}

bool ArchiveEntryWriter::add(std::string const& name, zip_source_t* source, ArchiveCompression compression) {
    if (!source) return fail(name);
    auto const index = zip_file_add(mZip, name.c_str(), source, ZIP_FL_OVERWRITE | ZIP_FL_ENC_UTF_8);
    if (index < 0) {
        zip_source_free(source);
        return fail(name);
    }
    bool const store = compression == ArchiveCompression::Store;
    if (zip_set_file_compression(
            mZip,
            static_cast<zip_uint64_t>(index),
            store ? ZIP_CM_STORE : ZIP_CM_DEFLATE,
            store ? 0 : 1
        )
        != 0) {
        return fail(name);
    }
    return true;
}


} // namespace playback::io
