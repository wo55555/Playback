#include "playback/core/format/SnappyCodec.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>

namespace playback::core::format::snappy {

namespace {

constexpr size_t HashTableSize = 4096;

[[nodiscard]] uint32_t load32(uint8_t const* p) noexcept {
    uint32_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

[[nodiscard]] uint32_t hashBytes(uint32_t bytes) noexcept {
    return (bytes * 0x1e35a7bdu) >> 20;
}

void writeVarint32(uint32_t v, std::string& out) {
    while (v >= 0x80u) {
        out.push_back(static_cast<char>((v & 0x7Fu) | 0x80u));
        v >>= 7;
    }
    out.push_back(static_cast<char>(v));
}

bool readVarint32(std::span<uint8_t const> input, size_t& pos, uint32_t& outValue) noexcept {
    uint32_t result = 0;
    for (unsigned shift = 0; shift < 35; shift += 7) {
        if (pos >= input.size()) return false;
        uint8_t const byte = input[pos++];
        if (shift == 28 && (byte & 0xF0u) != 0) return false;
        result |= static_cast<uint32_t>(byte & 0x7Fu) << shift;
        if ((byte & 0x80u) == 0) {
            outValue = result;
            return true;
        }
    }
    return false;
}

void emitLiteral(uint8_t const* src, size_t len, std::string& out) {
    size_t const n = len - 1;
    if (n < 60) {
        out.push_back(static_cast<char>(n << 2));
    } else {
        uint32_t const n32      = static_cast<uint32_t>(n);
        size_t         numBytes = 1;
        if (n32 >= (1u << 24)) numBytes = 4;
        else if (n32 >= (1u << 16)) numBytes = 3;
        else if (n32 >= (1u << 8)) numBytes = 2;

        out.push_back(static_cast<char>((59 + numBytes) << 2));
        for (size_t i = 0; i < numBytes; ++i) {
            out.push_back(static_cast<char>((n32 >> (i * 8)) & 0xFFu));
        }
    }
    out.append(reinterpret_cast<char const*>(src), len);
}

void emitCopy(uint32_t offset, size_t len, std::string& out) {
    while (len > 0) {
        if (len >= 4 && len <= 11 && offset <= 2047u) {
            uint8_t const tag =
                static_cast<uint8_t>(1u | ((len - 4) << 2) | ((offset >> 3) & 0xE0u));
            out.push_back(static_cast<char>(tag));
            out.push_back(static_cast<char>(offset & 0xFFu));
            return;
        }

        size_t const chunk = std::min<size_t>(len, 64);
        if (offset <= 65535u) {
            out.push_back(static_cast<char>(2u | ((chunk - 1) << 2)));
            out.push_back(static_cast<char>(offset & 0xFFu));
            out.push_back(static_cast<char>((offset >> 8) & 0xFFu));
        } else {
            out.push_back(static_cast<char>(3u | ((chunk - 1) << 2)));
            out.push_back(static_cast<char>(offset & 0xFFu));
            out.push_back(static_cast<char>((offset >> 8) & 0xFFu));
            out.push_back(static_cast<char>((offset >> 16) & 0xFFu));
            out.push_back(static_cast<char>((offset >> 24) & 0xFFu));
        }
        len -= chunk;
    }
}

} // namespace

bool compress(std::span<uint8_t const> input, std::string& outCompressed) {
    outCompressed.clear();
    if (input.size() > std::numeric_limits<uint32_t>::max()) {
        return false;
    }

    uint32_t const inputSize = static_cast<uint32_t>(input.size());
    outCompressed.reserve(std::min<size_t>(input.size() + 32, input.size() + input.size() / 6 + 32));
    writeVarint32(inputSize, outCompressed);

    if (input.empty()) {
        return true;
    }

    if (input.size() < 4) {
        emitLiteral(input.data(), input.size(), outCompressed);
        return true;
    }

    std::array<uint32_t, HashTableSize> table{};
    uint8_t const* const                data  = input.data();
    size_t const                        limit = input.size() - 3; // ip < limit guarantees 4 readable bytes

    size_t nextEmit = 0;
    size_t ip       = 1;

    while (ip < limit) {
        uint32_t const cur       = load32(data + ip);
        uint32_t const h         = hashBytes(cur);
        uint32_t const candidate = table[h];
        table[h]                 = static_cast<uint32_t>(ip);

        if (candidate < ip && load32(data + candidate) == cur) {
            if (ip > nextEmit) {
                emitLiteral(data + nextEmit, ip - nextEmit, outCompressed);
            }

            size_t matchLen = 4;
            while (ip + matchLen < input.size() && data[candidate + matchLen] == data[ip + matchLen]) {
                ++matchLen;
            }

            uint32_t const offset = static_cast<uint32_t>(ip - candidate);
            emitCopy(offset, matchLen, outCompressed);

            ip += matchLen;
            nextEmit = ip;
            if (ip < limit) {
                table[hashBytes(load32(data + ip - 1))] = static_cast<uint32_t>(ip - 1);
            }
            continue;
        }

        size_t const step = 1 + ((ip - nextEmit) >> 5);
        ip += step;
    }

    if (nextEmit < input.size()) {
        emitLiteral(data + nextEmit, input.size() - nextEmit, outCompressed);
    }

    return true;
}

bool decompress(
    std::span<uint8_t const> input,
    std::string&             outUncompressed,
    size_t                   maxOutputBytes
) {
    outUncompressed.clear();

    size_t   pos                = 0;
    uint32_t uncompressedLength = 0;
    if (!readVarint32(input, pos, uncompressedLength)) {
        return false;
    }
    if (uncompressedLength > maxOutputBytes) {
        return false;
    }
    if (uncompressedLength == 0) {
        return pos == input.size();
    }

    outUncompressed.reserve(std::min<size_t>(uncompressedLength, std::max<size_t>(input.size() * 8, 256)));

    while (pos < input.size()) {
        uint8_t const tag  = input[pos++];
        uint8_t const type = tag & 0x03u;

        if (type == 0) {
            uint64_t       litLen = 0;
            uint8_t const  lenTag = static_cast<uint8_t>(tag >> 2);
            if (lenTag < 60) {
                litLen = static_cast<uint64_t>(lenTag) + 1;
            } else {
                size_t const numBytes = static_cast<size_t>(lenTag - 59);
                if (numBytes > input.size() - pos) return false;
                uint64_t lenMinus1 = 0;
                for (size_t i = 0; i < numBytes; ++i) {
                    lenMinus1 |= static_cast<uint64_t>(input[pos++]) << (i * 8);
                }
                litLen = lenMinus1 + 1;
            }

            if (litLen > input.size() - pos) return false;
            if (litLen > static_cast<uint64_t>(uncompressedLength) - outUncompressed.size()) return false;

            outUncompressed.append(reinterpret_cast<char const*>(input.data() + pos), static_cast<size_t>(litLen));
            pos += static_cast<size_t>(litLen);
            continue;
        }

        size_t   copyLen = 0;
        uint32_t offset  = 0;
        if (type == 1) {
            if (pos >= input.size()) return false;
            copyLen = 4u + ((tag >> 2) & 0x07u);
            offset  = (static_cast<uint32_t>(tag >> 5) << 8) | input[pos++];
        } else if (type == 2) {
            if (input.size() - pos < 2) return false;
            copyLen = 1u + (tag >> 2);
            offset  = static_cast<uint32_t>(input[pos]) | (static_cast<uint32_t>(input[pos + 1]) << 8);
            pos += 2;
        } else {
            if (input.size() - pos < 4) return false;
            copyLen = 1u + (tag >> 2);
            offset  = load32(input.data() + pos);
            pos += 4;
        }

        if (offset == 0 || offset > outUncompressed.size()) return false;
        if (copyLen > static_cast<size_t>(uncompressedLength) - outUncompressed.size()) return false;

        size_t const start = outUncompressed.size();
        outUncompressed.resize(start + copyLen);
        if (offset >= copyLen) {
            std::memcpy(outUncompressed.data() + start, outUncompressed.data() + start - offset, copyLen);
        } else {
            for (size_t i = 0; i < copyLen; ++i) {
                outUncompressed[start + i] = outUncompressed[start + i - offset];
            }
        }
    }

    return outUncompressed.size() == uncompressedLength;
}

} // namespace playback::core::format::snappy
