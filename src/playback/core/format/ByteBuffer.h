#pragma once

#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace playback::core::format {

template <typename T>
class ReadResult {
public:
    static ReadResult ok(T value) {
        ReadResult res;
        res.mValue.emplace(std::move(value));
        return res;
    }

    static ReadResult err(std::string error) {
        ReadResult res;
        res.mError = std::move(error);
        return res;
    }

    [[nodiscard]] bool     has_value() const noexcept { return mValue.has_value(); }
    [[nodiscard]] explicit operator bool() const noexcept { return mValue.has_value(); }

    [[nodiscard]] T& value() & {
        if (!mValue.has_value()) {
            throw std::runtime_error(mError.empty() ? "ByteBuffer read failed" : mError);
        }
        return *mValue;
    }

    [[nodiscard]] T const& value() const& {
        if (!mValue.has_value()) {
            throw std::runtime_error(mError.empty() ? "ByteBuffer read failed" : mError);
        }
        return *mValue;
    }

    [[nodiscard]] T&& value() && {
        if (!mValue.has_value()) {
            throw std::runtime_error(mError.empty() ? "ByteBuffer read failed" : mError);
        }
        return std::move(*mValue);
    }

    [[nodiscard]] std::string const& error() const noexcept { return mError; }

private:
    ReadResult() = default;

    std::optional<T> mValue;
    std::string      mError;
};

// Self-contained binary buffer implementing little-endian primitives and ZigZag VarInt wire encoding
// without depending on Minecraft's BinaryStream headers.
class ByteBuffer {
public:
    std::string      mBuffer;
    std::string_view mView;
    uint64_t         mReadPointer{0};

    ByteBuffer()  = default;
    ~ByteBuffer() = default;

    ByteBuffer(ByteBuffer const& other)
    : mBuffer(other.mBuffer),
      mView(other.mReadOnlyView ? other.mView : std::string_view(mBuffer)),
      mReadPointer(other.mReadPointer),
      mReadOnlyView(other.mReadOnlyView) {}

    ByteBuffer& operator=(ByteBuffer const& other) {
        if (this == &other) return *this;
        mBuffer       = other.mBuffer;
        mReadOnlyView = other.mReadOnlyView;
        mView         = mReadOnlyView ? other.mView : std::string_view(mBuffer);
        mReadPointer  = other.mReadPointer;
        return *this;
    }

    ByteBuffer(ByteBuffer&& other) noexcept
    : mBuffer(std::move(other.mBuffer)),
      mView(other.mReadOnlyView ? other.mView : std::string_view(mBuffer)),
      mReadPointer(other.mReadPointer),
      mReadOnlyView(other.mReadOnlyView) {
        other.mBuffer.clear();
        other.mView         = {};
        other.mReadPointer  = 0;
        other.mReadOnlyView = false;
    }

    ByteBuffer& operator=(ByteBuffer&& other) noexcept {
        if (this == &other) return *this;
        mBuffer       = std::move(other.mBuffer);
        mReadOnlyView = other.mReadOnlyView;
        mView         = mReadOnlyView ? other.mView : std::string_view(mBuffer);
        mReadPointer  = other.mReadPointer;
        other.mBuffer.clear();
        other.mView         = {};
        other.mReadPointer  = 0;
        other.mReadOnlyView = false;
        return *this;
    }

    explicit ByteBuffer(std::string_view data) noexcept : mView(data), mReadPointer(0), mReadOnlyView(true) {}

    explicit ByteBuffer(std::string const& data) noexcept : mView(data), mReadPointer(0), mReadOnlyView(true) {}

    [[nodiscard]] std::string_view view() const noexcept { return mReadOnlyView ? mView : std::string_view(mBuffer); }

    [[nodiscard]] uint64_t getWritePointer() const noexcept { return static_cast<uint64_t>(view().size()); }

    [[nodiscard]] bool empty() const noexcept { return view().empty(); }

    void write(void const* data, std::size_t size) {
        if (size == 0) return;
        ensureWritable();
        mBuffer.append(static_cast<char const*>(data), size);
        mView = mBuffer;
    }

    void writeAt(uint64_t pos, void const* data, std::size_t size) {
        if (size == 0) return;
        ensureWritable();
        auto const end = static_cast<std::size_t>(pos) + size;
        if (end > mBuffer.size()) {
            mBuffer.resize(end);
        }
        std::memcpy(mBuffer.data() + pos, data, size);
        mView = mBuffer;
    }

    template <std::integral T>
    void writeAt(uint64_t pos, T value) {
        writeAt(pos, &value, sizeof(T));
    }

    void writeBool(bool value, char const* = nullptr, char const* = nullptr) {
        uint8_t const byte = value ? 1u : 0u;
        write(&byte, 1);
    }

    void writeByte(uint8_t value, char const* = nullptr, char const* = nullptr) { write(&value, 1); }

    void writeUnsignedInt(uint32_t value, char const* = nullptr, char const* = nullptr) {
        uint8_t const bytes[4] = {
            static_cast<uint8_t>(value & 0xFFu),
            static_cast<uint8_t>((value >> 8) & 0xFFu),
            static_cast<uint8_t>((value >> 16) & 0xFFu),
            static_cast<uint8_t>((value >> 24) & 0xFFu),
        };
        write(bytes, sizeof(bytes));
    }

    void writeUnsignedInt64(uint64_t value, char const* = nullptr, char const* = nullptr) {
        uint8_t const bytes[8] = {
            static_cast<uint8_t>(value & 0xFFu),
            static_cast<uint8_t>((value >> 8) & 0xFFu),
            static_cast<uint8_t>((value >> 16) & 0xFFu),
            static_cast<uint8_t>((value >> 24) & 0xFFu),
            static_cast<uint8_t>((value >> 32) & 0xFFu),
            static_cast<uint8_t>((value >> 40) & 0xFFu),
            static_cast<uint8_t>((value >> 48) & 0xFFu),
            static_cast<uint8_t>((value >> 56) & 0xFFu),
        };
        write(bytes, sizeof(bytes));
    }

    void writeFloat(float value, char const* = nullptr, char const* = nullptr) {
        writeUnsignedInt(std::bit_cast<uint32_t>(value));
    }

    void writeUnsignedVarInt(uint32_t value, char const* = nullptr, char const* = nullptr) {
        uint8_t     bytes[5];
        std::size_t count = 0;
        while ((value & ~0x7Fu) != 0) {
            bytes[count++]   = static_cast<uint8_t>((value & 0x7Fu) | 0x80u);
            value          >>= 7;
        }
        bytes[count++] = static_cast<uint8_t>(value);
        write(bytes, count);
    }

    void writeUnsignedVarInt64(uint64_t value, char const* = nullptr, char const* = nullptr) {
        uint8_t     bytes[10];
        std::size_t count = 0;
        while ((value & ~0x7Full) != 0) {
            bytes[count++]   = static_cast<uint8_t>((value & 0x7Full) | 0x80ull);
            value          >>= 7;
        }
        bytes[count++] = static_cast<uint8_t>(value);
        write(bytes, count);
    }

    void writeVarInt(int32_t value, char const* = nullptr, char const* = nullptr) {
        uint32_t const zigzag = (static_cast<uint32_t>(value) << 1) ^ static_cast<uint32_t>(value >> 31);
        writeUnsignedVarInt(zigzag);
    }

    void writeVarInt64(int64_t value, char const* = nullptr, char const* = nullptr) {
        uint64_t const zigzag = (static_cast<uint64_t>(value) << 1) ^ static_cast<uint64_t>(value >> 63);
        writeUnsignedVarInt64(zigzag);
    }

    void writeString(std::string_view value, char const* = nullptr, char const* = nullptr) {
        writeUnsignedVarInt(static_cast<uint32_t>(value.size()));
        write(value.data(), value.size());
    }

    [[nodiscard]] ReadResult<bool> getBool() {
        uint8_t byte = 0;
        if (!readRaw(&byte, 1)) {
            return ReadResult<bool>::err("ByteBuffer: unexpected end of stream reading bool");
        }
        return ReadResult<bool>::ok(byte != 0);
    }

    [[nodiscard]] ReadResult<uint8_t> getByte() {
        uint8_t byte = 0;
        if (!readRaw(&byte, 1)) {
            return ReadResult<uint8_t>::err("ByteBuffer: unexpected end of stream reading byte");
        }
        return ReadResult<uint8_t>::ok(byte);
    }

    [[nodiscard]] ReadResult<uint32_t> getUnsignedInt() {
        uint8_t bytes[4]{};
        if (!readRaw(bytes, sizeof(bytes))) {
            return ReadResult<uint32_t>::err("ByteBuffer: unexpected end of stream reading uint32");
        }
        uint32_t const value = static_cast<uint32_t>(bytes[0]) | (static_cast<uint32_t>(bytes[1]) << 8)
                             | (static_cast<uint32_t>(bytes[2]) << 16) | (static_cast<uint32_t>(bytes[3]) << 24);
        return ReadResult<uint32_t>::ok(value);
    }

    [[nodiscard]] ReadResult<uint64_t> getUnsignedInt64() {
        uint8_t bytes[8]{};
        if (!readRaw(bytes, sizeof(bytes))) {
            return ReadResult<uint64_t>::err("ByteBuffer: unexpected end of stream reading uint64");
        }
        uint64_t const value = static_cast<uint64_t>(bytes[0]) | (static_cast<uint64_t>(bytes[1]) << 8)
                             | (static_cast<uint64_t>(bytes[2]) << 16) | (static_cast<uint64_t>(bytes[3]) << 24)
                             | (static_cast<uint64_t>(bytes[4]) << 32) | (static_cast<uint64_t>(bytes[5]) << 40)
                             | (static_cast<uint64_t>(bytes[6]) << 48) | (static_cast<uint64_t>(bytes[7]) << 56);
        return ReadResult<uint64_t>::ok(value);
    }

    [[nodiscard]] ReadResult<float> getFloat() {
        auto raw = getUnsignedInt();
        if (!raw) {
            return ReadResult<float>::err(raw.error());
        }
        return ReadResult<float>::ok(std::bit_cast<float>(raw.value()));
    }

    [[nodiscard]] ReadResult<uint32_t> getUnsignedVarInt() {
        uint32_t value = 0;
        for (unsigned shift = 0; shift < 35; shift += 7) {
            uint8_t byte = 0;
            if (!readRaw(&byte, 1)) {
                return ReadResult<uint32_t>::err("ByteBuffer: unexpected end of stream reading varint32");
            }
            value |= static_cast<uint32_t>(byte & 0x7Fu) << shift;
            if ((byte & 0x80u) == 0) {
                return ReadResult<uint32_t>::ok(value);
            }
        }
        return ReadResult<uint32_t>::err("ByteBuffer: varint32 exceeds 5 bytes");
    }

    [[nodiscard]] ReadResult<uint64_t> getUnsignedVarInt64() {
        uint64_t value = 0;
        for (unsigned shift = 0; shift < 70; shift += 7) {
            uint8_t byte = 0;
            if (!readRaw(&byte, 1)) {
                return ReadResult<uint64_t>::err("ByteBuffer: unexpected end of stream reading varint64");
            }
            value |= static_cast<uint64_t>(byte & 0x7Fu) << shift;
            if ((byte & 0x80u) == 0) {
                return ReadResult<uint64_t>::ok(value);
            }
        }
        return ReadResult<uint64_t>::err("ByteBuffer: varint64 exceeds 10 bytes");
    }

    [[nodiscard]] ReadResult<int32_t> getVarInt() {
        auto raw = getUnsignedVarInt();
        if (!raw) {
            return ReadResult<int32_t>::err(raw.error());
        }
        uint32_t const u       = raw.value();
        int32_t const  signedV = static_cast<int32_t>((u >> 1) ^ (~(u & 1u) + 1u));
        return ReadResult<int32_t>::ok(signedV);
    }

    [[nodiscard]] ReadResult<int64_t> getVarInt64() {
        auto raw = getUnsignedVarInt64();
        if (!raw) {
            return ReadResult<int64_t>::err(raw.error());
        }
        uint64_t const u       = raw.value();
        int64_t const  signedV = static_cast<int64_t>((u >> 1) ^ (~(u & 1ull) + 1ull));
        return ReadResult<int64_t>::ok(signedV);
    }

    [[nodiscard]] ReadResult<std::string> getString(uint64_t maxLength) {
        auto lenRes = getUnsignedVarInt();
        if (!lenRes) {
            return ReadResult<std::string>::err(lenRes.error());
        }
        uint64_t const length = lenRes.value();
        if (length > maxLength) {
            return ReadResult<std::string>::err("ByteBuffer: string exceeds maximum allowed length");
        }
        auto const data = view();
        if (mReadPointer > data.size() || length > data.size() - mReadPointer) {
            return ReadResult<std::string>::err("ByteBuffer: unexpected end of stream reading string");
        }
        std::string out(data.data() + mReadPointer, static_cast<std::size_t>(length));
        mReadPointer += length;
        return ReadResult<std::string>::ok(std::move(out));
    }

    void clear() noexcept {
        mBuffer.clear();
        mView         = {};
        mReadPointer  = 0;
        mReadOnlyView = false;
    }

private:
    void ensureWritable() {
        if (mReadOnlyView) {
            mBuffer.assign(mView);
            mView         = mBuffer;
            mReadOnlyView = false;
        }
    }

    bool readRaw(void* dst, std::size_t size) noexcept {
        auto const data = view();
        if (mReadPointer > data.size() || size > data.size() - mReadPointer) {
            return false;
        }
        if (size > 0) {
            std::memcpy(dst, data.data() + mReadPointer, size);
            mReadPointer += size;
        }
        return true;
    }

    bool mReadOnlyView{false};
};

} // namespace playback::core::format
