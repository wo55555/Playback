#pragma once

#include <ctime>

namespace playback::utils {

[[nodiscard]] std::tm localTime(std::time_t value) noexcept;

} // namespace playback::utils
