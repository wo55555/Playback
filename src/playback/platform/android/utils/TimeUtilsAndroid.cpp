#include "playback/utils/TimeUtils.h"

namespace playback::utils {

std::tm localTime(std::time_t value) noexcept {
    std::tm result{};
    localtime_r(&value, &result);
    return result;
}

} // namespace playback::utils
