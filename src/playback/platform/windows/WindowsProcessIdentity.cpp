#include "playback/platform/windows/WindowsProcessIdentity.h"

#if defined(_WIN32)

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

namespace playback::platform::windows {

namespace {

uint64_t creationTimeOf(HANDLE process) {
    FILETIME created{};
    FILETIME ignored{};
    if (!GetProcessTimes(process, &created, &ignored, &ignored, &ignored)) return 0;
    return (static_cast<uint64_t>(created.dwHighDateTime) << 32) | created.dwLowDateTime;
}

std::filesystem::path hostExecutable() {
    std::wstring buffer(MAX_PATH, L'\0');
    for (;;) {
        auto const length = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (length == 0) return {};
        if (length < buffer.size()) {
            buffer.resize(length);
            return buffer;
        }
        buffer.resize(buffer.size() * 2);
    }
}

} // namespace

std::optional<ports::ProcessStamp> WindowsProcessIdentity::currentProcess() const {
    auto const host = hostExecutable();
    if (host.empty()) return std::nullopt;
    return ports::ProcessStamp{
        .pid            = static_cast<uint64_t>(GetCurrentProcessId()),
        .createdAt      = creationTimeOf(GetCurrentProcess()),
        .executablePath = host,
    };
}

bool WindowsProcessIdentity::isProcessRunning(uint64_t pid, uint64_t createdAt) const {
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
    if (!process) return GetLastError() == ERROR_ACCESS_DENIED;

    bool const running = creationTimeOf(process) == createdAt && WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
    CloseHandle(process);
    return running;
}

} // namespace playback::platform::windows

#endif
