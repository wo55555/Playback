#pragma once

#include <ctime>

namespace playback::utils {

[[nodiscard]] inline std::tm localTime(std::time_t value) noexcept {
    std::tm result{};
#if defined(_WIN32)
    localtime_s(&result, &value);
#else
    localtime_r(&value, &result);
#endif
    return result;
}

} // namespace playback::utils
