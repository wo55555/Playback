#include "playback/utils/FfmpegProcess.h"

#include "playback/utils/FfmpegLocator.h"

#include <windows.h>

#include <cstddef>
#include <vector>

namespace playback::utils {

namespace {

class UniqueHandle {
public:
    UniqueHandle() = default;
    explicit UniqueHandle(HANDLE handle) : mHandle(handle) {}
    ~UniqueHandle() { reset(); }

    UniqueHandle(UniqueHandle const&)            = delete;
    UniqueHandle& operator=(UniqueHandle const&) = delete;

    [[nodiscard]] bool   valid() const { return mHandle != nullptr && mHandle != INVALID_HANDLE_VALUE; }
    [[nodiscard]] HANDLE get() const { return mHandle; }

    void reset(HANDLE handle = INVALID_HANDLE_VALUE) {
        if (valid()) CloseHandle(mHandle);
        mHandle = handle;
    }

private:
    HANDLE mHandle{INVALID_HANDLE_VALUE};
};

class ProcThreadAttributeListGuard {
public:
    ProcThreadAttributeListGuard() = default;
    ~ProcThreadAttributeListGuard() { reset(); }

    ProcThreadAttributeListGuard(ProcThreadAttributeListGuard const&)            = delete;
    ProcThreadAttributeListGuard& operator=(ProcThreadAttributeListGuard const&) = delete;

    bool init(DWORD attributeCount) {
        reset();
        SIZE_T size = 0;
        InitializeProcThreadAttributeList(nullptr, attributeCount, 0, &size);
        if (size == 0) return false;
        mBuffer.resize(size);
        mList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(mBuffer.data());
        if (!InitializeProcThreadAttributeList(mList, attributeCount, 0, &size)) {
            mList = nullptr;
            mBuffer.clear();
            return false;
        }
        return true;
    }

    void reset() {
        if (mList) {
            DeleteProcThreadAttributeList(mList);
            mList = nullptr;
        }
        mBuffer.clear();
    }

    [[nodiscard]] LPPROC_THREAD_ATTRIBUTE_LIST get() const { return mList; }

private:
    std::vector<std::byte>       mBuffer;
    LPPROC_THREAD_ATTRIBUTE_LIST mList{nullptr};
};

} // namespace

std::optional<uint32_t>
runFfmpeg(std::wstring const& arguments, std::filesystem::path const& logPath, uint32_t timeoutMs) {
    auto const& executable = cachedFfmpegExecutable();
    if (executable.empty()) return std::nullopt;

    SECURITY_ATTRIBUTES attributes{};
    attributes.nLength        = sizeof(attributes);
    attributes.bInheritHandle = TRUE;

    UniqueHandle nulIn(CreateFileW(
        L"NUL",
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        &attributes,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr
    ));
    if (!nulIn.valid()) return std::nullopt;

    UniqueHandle logHandle(
        logPath.empty() ? CreateFileW(
                              L"NUL",
                              GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE,
                              &attributes,
                              OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL,
                              nullptr
                          )
                        : CreateFileW(
                              logPath.c_str(),
                              GENERIC_WRITE,
                              FILE_SHARE_READ,
                              &attributes,
                              CREATE_ALWAYS,
                              FILE_ATTRIBUTE_TEMPORARY,
                              nullptr
                          )
    );
    if (!logHandle.valid()) return std::nullopt;

    // Restrict handle inheritance to only NUL stdin and the log file so concurrent pipe handles never leak.
    ProcThreadAttributeListGuard attrList;
    if (!attrList.init(1)) return std::nullopt;
    HANDLE inheritedHandles[2] = {nulIn.get(), logHandle.get()};
    if (!UpdateProcThreadAttribute(
            attrList.get(),
            0,
            PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
            inheritedHandles,
            sizeof(inheritedHandles),
            nullptr,
            nullptr
        )) {
        return std::nullopt;
    }

    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb         = sizeof(startup);
    startup.StartupInfo.dwFlags    = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput  = nulIn.get();
    startup.StartupInfo.hStdOutput = logHandle.get();
    startup.StartupInfo.hStdError  = logHandle.get();
    startup.lpAttributeList        = attrList.get();

    std::wstring const   commandLine = quoteWindowsArg(executable.wstring()) + L" " + arguments;
    std::vector<wchar_t> cmd(commandLine.begin(), commandLine.end());
    cmd.push_back(L'\0');

    PROCESS_INFORMATION processInfo{};
    BOOL const          created = CreateProcessW(
        executable.c_str(),
        cmd.data(),
        nullptr,
        nullptr,
        TRUE,
        CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT,
        nullptr,
        nullptr,
        &startup.StartupInfo,
        &processInfo
    );
    attrList.reset();
    logHandle.reset();
    nulIn.reset();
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

} // namespace playback::utils
