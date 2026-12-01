#include "FfmpegTool.h"

#include "playback/Playback.h"

#include <windows.h>

#include <system_error>
#include <vector>

namespace playback::exporting {

namespace {

[[nodiscard]] std::filesystem::path locateFfmpeg() {
    std::error_code ec;
    auto const      bundled = Playback::getInstance().getSelf().getModDir() / "tools" / "ffmpeg.exe";
    if (std::filesystem::is_regular_file(bundled, ec)) return bundled;

    DWORD const required = SearchPathW(nullptr, L"ffmpeg.exe", nullptr, 0, nullptr, nullptr);
    if (required == 0) return {};
    std::vector<wchar_t> buffer(static_cast<size_t>(required) + 1);
    DWORD const          copied =
        SearchPathW(nullptr, L"ffmpeg.exe", nullptr, static_cast<DWORD>(buffer.size()), buffer.data(), nullptr);
    if (copied == 0 || copied >= buffer.size()) return {};
    return std::filesystem::path(std::wstring(buffer.data(), copied));
}

} // namespace

std::filesystem::path const& ffmpegExecutable() {
    static std::filesystem::path const path = locateFfmpeg();
    return path;
}

std::wstring quoteWindowsArgument(std::wstring const& argument) {
    if (!argument.empty() && argument.find_first_of(L" \t\"") == std::wstring::npos) return argument;
    std::wstring result;
    result.reserve(argument.size() + 2);
    result.push_back(L'"');
    size_t backslashes = 0;
    for (wchar_t const character : argument) {
        if (character == L'\\') {
            ++backslashes;
            continue;
        }
        if (character == L'"') {
            result.append(backslashes * 2 + 1, L'\\');
            result.push_back(L'"');
            backslashes = 0;
            continue;
        }
        result.append(backslashes, L'\\');
        backslashes = 0;
        result.push_back(character);
    }
    result.append(backslashes * 2, L'\\');
    result.push_back(L'"');
    return result;
}

std::optional<uint32_t>
runFfmpeg(std::wstring const& arguments, std::filesystem::path const& logPath, uint32_t timeoutMs) {
    auto const& executable = ffmpegExecutable();
    if (executable.empty()) return std::nullopt;

    SECURITY_ATTRIBUTES attributes{};
    attributes.nLength        = sizeof(attributes);
    attributes.bInheritHandle = TRUE;

    HANDLE logRaw = CreateFileW(
        logPath.c_str(),
        GENERIC_WRITE,
        FILE_SHARE_READ,
        &attributes,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_TEMPORARY,
        nullptr
    );

    STARTUPINFOW startup{};
    startup.cb         = sizeof(startup);
    startup.dwFlags    = STARTF_USESTDHANDLES;
    startup.hStdInput  = GetStdHandle(STD_INPUT_HANDLE);
    startup.hStdOutput = logRaw != INVALID_HANDLE_VALUE ? logRaw : GetStdHandle(STD_OUTPUT_HANDLE);
    startup.hStdError  = startup.hStdOutput;

    std::wstring const   commandLine = quoteWindowsArgument(executable.wstring()) + L" " + arguments;
    std::vector<wchar_t> cmd(commandLine.begin(), commandLine.end());
    cmd.push_back(L'\0');

    PROCESS_INFORMATION processInfo{};
    BOOL const          created = CreateProcessW(
        executable.c_str(),
        cmd.data(),
        nullptr,
        nullptr,
        TRUE,
        CREATE_NO_WINDOW,
        nullptr,
        nullptr,
        &startup,
        &processInfo
    );
    if (logRaw != INVALID_HANDLE_VALUE) CloseHandle(logRaw);
    if (!created) return std::nullopt;

    std::optional<uint32_t> result;
    if (WaitForSingleObject(processInfo.hProcess, timeoutMs) == WAIT_OBJECT_0) {
        DWORD exitCode = 1;
        if (GetExitCodeProcess(processInfo.hProcess, &exitCode)) result = exitCode;
    } else {
        TerminateProcess(processInfo.hProcess, 1);
        WaitForSingleObject(processInfo.hProcess, 5'000);
    }
    CloseHandle(processInfo.hProcess);
    CloseHandle(processInfo.hThread);
    return result;
}

} // namespace playback::exporting
