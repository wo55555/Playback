#include "playback/exporting/ExportNaming.h"

#include "playback/exporting/EncoderCatalog.h"

#include <array>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <system_error>
#include <type_traits>

namespace playback::exporting {

namespace {

constexpr std::string_view FallbackName = "replay-export";

// Use the native path width; narrowing a Unicode path can reserve an entirely different file.
template <typename Char>
std::FILE* openExclusive(Char const* path, int& code) {
    if constexpr (std::is_same_v<Char, wchar_t>) {
        std::FILE* file = nullptr;
        code            = _wfopen_s(&file, path, L"wbx");
        return file;
    } else {
        auto* file = std::fopen(path, "wbx");
        code       = errno;
        return file;
    }
}

[[nodiscard]] bool isForbidden(unsigned char c) {
    if (c < 0x20 || c == 0x7f) return true;
    switch (c) {
    case '<':
    case '>':
    case ':':
    case '"':
    case '/':
    case '\\':
    case '|':
    case '?':
    case '*':
        return true;
    default:
        return false;
    }
}

[[nodiscard]] char asciiUpper(char c) { return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c; }

// Windows treats "CON", "con.txt" and "COM1.tar.gz" alike: only the part before the first dot counts.
[[nodiscard]] bool isReservedName(std::string_view name) {
    auto const       dot  = name.find('.');
    std::string_view stem = name.substr(0, dot);
    while (!stem.empty() && stem.back() == ' ') stem.remove_suffix(1);
    std::string upper;
    for (char c : stem) upper.push_back(asciiUpper(c));
    constexpr std::array<std::string_view, 4> Plain{"CON", "PRN", "AUX", "NUL"};
    for (auto reserved : Plain) {
        if (upper == reserved) return true;
    }
    if (upper.size() == 4 && (upper.starts_with("COM") || upper.starts_with("LPT"))) {
        return upper[3] >= '1' && upper[3] <= '9';
    }
    return false;
}

void trimEnd(std::string& text) {
    while (!text.empty() && (text.back() == ' ' || text.back() == '.')) text.pop_back();
}

// Cuts at most maxBytes without leaving half of a multi-byte sequence behind.
void truncateUtf8(std::string& text, std::size_t maxBytes) {
    if (text.size() <= maxBytes) return;
    std::size_t end = maxBytes;
    while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80) --end;
    text.resize(end);
}

[[nodiscard]] std::string withSuffix(std::string_view name, int index) {
    return std::string(name) + " (" + std::to_string(index) + ")";
}

[[nodiscard]] std::string outputBaseName(std::string_view name) {
    std::string base = sanitizeFileName(name);
    if (base.size() >= 4) {
        std::string_view const tail(base.data() + base.size() - 4, 4);
        if (tail[0] == '.' && asciiUpper(tail[1]) == 'M' && asciiUpper(tail[2]) == 'P' && asciiUpper(tail[3]) == '4') {
            base.resize(base.size() - 4);
            return sanitizeFileName(base);
        }
    }
    return base;
}

} // namespace

std::filesystem::path utf8Path(std::string_view text) {
    return std::filesystem::path(std::u8string(reinterpret_cast<char8_t const*>(text.data()), text.size()));
}

std::string sanitizeFileName(std::string_view name) {
    std::string out;
    out.reserve(name.size());
    for (char c : name) {
        if (!isForbidden(static_cast<unsigned char>(c))) out.push_back(c);
    }
    std::size_t start = 0;
    while (start < out.size() && out[start] == ' ') ++start;
    out.erase(0, start);
    trimEnd(out);
    truncateUtf8(out, MaxExportFileNameBytes);
    trimEnd(out);
    if (out.empty()) return std::string(FallbackName);
    if (isReservedName(out)) {
        out.insert(out.begin(), '_');
        truncateUtf8(out, MaxExportFileNameBytes);
        trimEnd(out);
    }
    return out;
}

std::string
buildDefaultExportName(std::string_view worldName, std::chrono::year_month_day date, std::string_view sceneLabel) {
    std::string name(worldName);
    if (date.ok()) {
        char buffer[16]{};
        std::snprintf(
            buffer,
            sizeof(buffer),
            "%04d-%02u-%02u",
            static_cast<int>(date.year()),
            static_cast<unsigned>(date.month()),
            static_cast<unsigned>(date.day())
        );
        if (!name.empty()) name += ' ';
        name += buffer;
    }
    if (!sceneLabel.empty()) {
        if (!name.empty()) name += ' ';
        name += sceneLabel;
    }
    return sanitizeFileName(name);
}

std::string uniqueOutputName(std::filesystem::path const& dir, std::string_view name, ExportContainer container) {
    std::string const extension = containerExtension(container);
    auto              taken     = [&](std::string const& candidate, std::error_code& ec) {
        for (std::string const& file : {candidate + extension, candidate + ".audio.wav", candidate + ".wav"}) {
            auto const status = std::filesystem::symlink_status(dir / utf8Path(file), ec);
            if (status.type() == std::filesystem::file_type::not_found) {
                ec.clear();
                continue;
            }
            if (ec) return false;
            return true;
        }
        return false;
    };
    std::string     base(name);
    std::error_code ec;
    if (!taken(base, ec) || ec) return base;
    for (int index = 2; index < 10'000; ++index) {
        auto candidate = withSuffix(base, index);
        if (!taken(candidate, ec)) return ec ? base : candidate;
    }
    return withSuffix(base, 10'000);
}

std::optional<std::filesystem::path> reserveUniqueScratchPath(
    std::filesystem::path const& targetPath,
    std::string_view             suffixTag,
    std::string_view             extension,
    std::string*                 error
) {
    if (error) error->clear();
    auto fail = [&](int code) -> std::optional<std::filesystem::path> {
        if (error) *error = "Cannot reserve scratch file: " + std::error_code(code, std::generic_category()).message();
        return std::nullopt;
    };
    for (auto part : {suffixTag, extension}) {
        for (char c : part) {
            if (isForbidden(static_cast<unsigned char>(c))) return fail(EINVAL);
        }
    }
    if (targetPath.native().find(std::filesystem::path::value_type{}) != std::filesystem::path::string_type::npos) {
        return fail(EINVAL);
    }

    static std::atomic<std::uint64_t> sequence{0};
    auto const                        token  = std::chrono::steady_clock::now().time_since_epoch().count();
    auto const                        prefix = "." + std::string(suffixTag) + "." + std::to_string(token) + "-";
    for (int attempt = 0; attempt < 64; ++attempt) {
        auto const id         = sequence.fetch_add(1, std::memory_order_relaxed);
        auto       candidate  = targetPath.parent_path() / targetPath.stem();
        candidate            += utf8Path(prefix + std::to_string(id) + std::string(extension));
        int        code        = 0;
        std::FILE* file        = openExclusive(candidate.c_str(), code);
        if (!file) {
            if (code == EEXIST) continue;
            return fail(code);
        }
        if (std::fclose(file) != 0) {
            int const       closeError = errno;
            std::error_code ignored;
            std::filesystem::remove(candidate, ignored);
            return fail(closeError);
        }
        return candidate;
    }
    return fail(EEXIST);
}

std::string audioCaptureFileName(ExportSettings const& settings) {
    bool const muxed = settings.format == ExportFormat::Mp4Video && containerMuxesAudio(settings.container);
    return outputBaseName(settings.outputName) + (muxed ? ".audio.tmp.wav" : ".audio.wav");
}

} // namespace playback::exporting
