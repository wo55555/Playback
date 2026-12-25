#include "playback/io/ProcessIdentity.h"

#if defined(_WIN32)

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

namespace playback::io {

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

std::optional<ProcessStamp> currentProcess() {
    auto const host = hostExecutable();
    if (host.empty()) return std::nullopt;
    return ProcessStamp{
        .pid            = static_cast<uint64_t>(GetCurrentProcessId()),
        .createdAt      = creationTimeOf(GetCurrentProcess()),
        .executablePath = host,
    };
}

bool isProcessRunning(uint64_t pid, uint64_t createdAt) {
    if (pid > MAXDWORD) return false;
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
    if (!process) return GetLastError() != ERROR_INVALID_PARAMETER;

    auto const actual = creationTimeOf(process);
    bool const running =
        (!actual || !createdAt || actual == createdAt) && WaitForSingleObject(process, 0) != WAIT_OBJECT_0;
    CloseHandle(process);
    return running;
}

} // namespace playback::io

#endif
