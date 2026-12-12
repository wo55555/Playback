#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace playback::media {

[[nodiscard]] std::string avErrorString(int errnum);

void ensureAvLoggingConfigured() noexcept;

[[nodiscard]] bool hasAvEncoder(std::string_view name) noexcept;

[[nodiscard]] bool hasAvDecoder(std::string_view name) noexcept;

[[nodiscard]] std::string avLibrarySummary();

class ScopedAvLogCapture {
public:
    static constexpr std::size_t kMaxCapturedBytes = 4096;

    ScopedAvLogCapture() noexcept;
    ~ScopedAvLogCapture();

    ScopedAvLogCapture(ScopedAvLogCapture const&)            = delete;
    ScopedAvLogCapture& operator=(ScopedAvLogCapture const&) = delete;
    ScopedAvLogCapture(ScopedAvLogCapture&&)                 = delete;
    ScopedAvLogCapture& operator=(ScopedAvLogCapture&&)      = delete;

    void appendLine(std::string_view line) noexcept;

    [[nodiscard]] std::string message() const;

private:
    ScopedAvLogCapture* mPrevious{nullptr};
    std::string         mBuffer;
};

} // namespace playback::media
