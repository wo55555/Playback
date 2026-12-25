#include "playback/io/ProcessIdentity.h"

#if defined(__ANDROID__) || defined(__linux__)

#include <cerrno>
#include <fstream>
#include <limits>
#include <signal.h>
#include <sstream>
#include <string>
#include <unistd.h>

namespace playback::io {
namespace {

struct ProcessStat {
    char     state{};
    uint64_t startTime{};
};

ProcessStat readStat(std::string const& path) {
    std::ifstream file(path);
    std::string   record;
    // comm may contain spaces, newlines and closing parentheses.
    if (!std::getline(file, record, '\0')) return {};
    auto const end = record.rfind(')');
    if (end == std::string::npos) return {};

    std::istringstream fields(record.substr(end + 1));
    ProcessStat        result;
    fields >> result.state; // Field 3.
    std::string ignored;
    for (int field = 4; field < 22; ++field) {
        if (!(fields >> ignored)) return result;
    }
    if (!(fields >> result.startTime)) result.startTime = 0;
    return result;
}

} // namespace

std::optional<ProcessStamp> currentProcess() {
    std::string path(256, '\0');
    for (;;) {
        auto const length = readlink("/proc/self/exe", path.data(), path.size());
        if (length < 0) return std::nullopt;
        if (static_cast<size_t>(length) < path.size()) {
            path.resize(static_cast<size_t>(length));
            break;
        }
        path.resize(path.size() * 2);
    }
    return ProcessStamp{static_cast<uint64_t>(getpid()), readStat("/proc/self/stat").startTime, path};
}

bool isProcessRunning(uint64_t pid, uint64_t createdAt) {
    if (!pid || pid > static_cast<uint64_t>(std::numeric_limits<pid_t>::max())) return false;
    if (kill(static_cast<pid_t>(pid), 0) == -1 && errno == ESRCH) return false;

    auto const actual = readStat("/proc/" + std::to_string(pid) + "/stat");
    if (actual.state == 'Z') return false;
    return !createdAt || !actual.startTime || actual.startTime == createdAt;
}

} // namespace playback::io

#endif
