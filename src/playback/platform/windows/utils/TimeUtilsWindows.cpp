#include "playback/utils/TimeUtils.h"

namespace playback::utils {

std::tm localTime(std::time_t value) noexcept {
    std::tm result{};
    localtime_s(&result, &value);
    return result;
}

} // namespace playback::utils
