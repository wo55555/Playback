#include "playback/core/recording/RecordingNaming.h"

#include "playback/core/util/PathUtf8.h"
#include "playback/utils/TimeUtils.h"

#include <uuid.h>

#include <chrono>
#include <ctime>
#include <iomanip>
#include <mutex>
#include <random>
#include <sstream>
#include <system_error>

namespace playback::core::recording {

namespace {

[[nodiscard]] std::string uuidReplayName() {
    static std::random_device randomDevice;
    static std::mt19937       generator(randomDevice());
    static std::mutex         rngMutex;

    std::lock_guard lock(rngMutex);
    auto const      id = uuids::uuid_random_generator(generator)();
    return uuids::to_string(id);
}

} // namespace

std::string formatTimestampName() {
    auto const now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    auto const         tm  = playback::utils::localTime(now);
    std::ostringstream oss;
    oss << std::put_time(&tm, "%Y-%m-%dT%H-%M-%S");
    return oss.str();
}

std::string sanitizeReplayFileName(std::string_view input) {
    std::string name(input);
    for (auto& ch : name) {
        auto const byte = static_cast<unsigned char>(ch);
        if (byte < 32 || ch == '<' || ch == '>' || ch == ':' || ch == '"' || ch == '/' || ch == '\\' || ch == '|'
            || ch == '?' || ch == '*') {
            ch = '_';
        }
    }

    while (!name.empty() && (name.back() == ' ' || name.back() == '.')) {
        name.pop_back();
    }

    return name.empty() ? "replay" : name;
}

std::filesystem::path resolveUniqueReplayPath(std::filesystem::path const& replayDir, std::string_view baseName) {
    constexpr std::string_view kExtension = ".playback";

    std::string const sanitized = sanitizeReplayFileName(baseName);

    for (int index = 0; index < 10000; ++index) {
        std::string filename = sanitized;
        if (index > 0) {
            filename += " (" + std::to_string(index) + ")";
        }
        filename += kExtension;

        std::filesystem::path candidate = replayDir / util::utf8ToPath(filename);
        std::error_code       ec;
        bool const            exists = std::filesystem::exists(candidate, ec);
        if (ec) {
            break;
        }
        if (!exists) {
            return candidate;
        }
    }

    return replayDir / util::utf8ToPath(uuidReplayName() + std::string(kExtension));
}

} // namespace playback::core::recording
