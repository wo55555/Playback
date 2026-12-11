#include "playback/platform/windows/WindowsProcessRunner.h"

#if defined(_WIN32)

#include "playback/utils/FfmpegLocator.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cstddef>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace playback::platform::windows {

namespace {

constexpr DWORD kCtrlCExitCode = 0xC000013AU;

class UniqueHandle {
public:
    UniqueHandle() = default;
    explicit UniqueHandle(HANDLE handle) : mHandle(handle) {}
    ~UniqueHandle() { reset(); }

    UniqueHandle(UniqueHandle const&)            = delete;
    UniqueHandle& operator=(UniqueHandle const&) = delete;

    UniqueHandle(UniqueHandle&& other) noexcept : mHandle(other.release()) {}
    UniqueHandle& operator=(UniqueHandle&& other) noexcept {
        if (this != &other) reset(other.release());
        return *this;
    }

    [[nodiscard]] bool   valid() const { return mHandle != nullptr && mHandle != INVALID_HANDLE_VALUE; }
    [[nodiscard]] HANDLE get() const { return mHandle; }

    [[nodiscard]] HANDLE release() {
        HANDLE const result = mHandle;
        mHandle             = INVALID_HANDLE_VALUE;
        return result;
    }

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

[[nodiscard]] std::string windowsErrorMessage(char const* prefix, DWORD error) {
    return std::string(prefix) + " (Windows error " + std::to_string(error) + ")";
}

[[nodiscard]] std::optional<std::wstring> utf8ToWide(std::string_view utf8) {
    if (utf8.empty()) return std::wstring{};
    if (utf8.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) return std::nullopt;
    int const wideLen =
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (wideLen <= 0) return std::nullopt;
    std::wstring wide(static_cast<std::size_t>(wideLen), L'\0');
    if (MultiByteToWideChar(
            CP_UTF8,
            MB_ERR_INVALID_CHARS,
            utf8.data(),
            static_cast<int>(utf8.size()),
            wide.data(),
            wideLen
        )
        <= 0) {
        return std::nullopt;
    }
    return wide;
}

[[nodiscard]] std::optional<std::vector<wchar_t>>
buildCommandLine(std::filesystem::path const& executable, std::vector<std::string> const& args) {
    std::wstring command = utils::quoteWindowsArg(executable.wstring());
    for (auto const& arg : args) {
        auto wideArg = utf8ToWide(arg);
        if (!wideArg) return std::nullopt;
        command.push_back(L' ');
        command += utils::quoteWindowsArg(*wideArg);
    }
    std::vector<wchar_t> cmd(command.begin(), command.end());
    cmd.push_back(L'\0');
    return cmd;
}

[[nodiscard]] HANDLE openLogOrNul(std::filesystem::path const& logPath, SECURITY_ATTRIBUTES& attributes) {
    if (logPath.empty()) {
        return CreateFileW(
            L"NUL",
            GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            &attributes,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            nullptr
        );
    }
    return CreateFileW(
        logPath.c_str(),
        GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        &attributes,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_TEMPORARY,
        nullptr
    );
}

class WindowsProcessStdinPipe final : public ports::IProcessStdinPipe {
public:
    WindowsProcessStdinPipe(HANDLE process, HANDLE stdinWrite, uint64_t processId) noexcept
    : mProcess(process),
      mStdinWrite(stdinWrite),
      mProcessId(processId) {}

    ~WindowsProcessStdinPipe() override {
        closeInput();
        bool hasProcess = false;
        {
            std::scoped_lock lock(mMutex);
            hasProcess = mProcess != nullptr;
        }
        if (hasProcess) {
            terminate();
            bool timedOut = false;
            (void)waitForExit(5'000, timedOut);
        }
    }

    WindowsProcessStdinPipe(WindowsProcessStdinPipe const&)            = delete;
    WindowsProcessStdinPipe& operator=(WindowsProcessStdinPipe const&) = delete;

    [[nodiscard]] bool write(std::byte const* data, std::size_t size, std::string& error) override {
        if (size == 0) return true;
        if (!data) {
            error = "Invalid null buffer for process stdin write";
            return false;
        }
        std::size_t offset = 0;
        while (offset < size) {
            HANDLE pipe = nullptr;
            {
                std::scoped_lock lock(mMutex);
                if (mTerminated) return false;
                pipe = mStdinWrite;
            }
            if (!pipe) {
                error = "The process input pipe is unavailable";
                return false;
            }
            DWORD const remaining    = static_cast<DWORD>(std::min<std::size_t>(size - offset, 1u << 20));
            DWORD       writtenBytes = 0;
            BOOL const  writeResult  = WriteFile(pipe, data + offset, remaining, &writtenBytes, nullptr);
            DWORD const writeError   = GetLastError();
            if (!writeResult || writtenBytes == 0) {
                std::scoped_lock lock(mMutex);
                if (mTerminated) return false;
                error = windowsErrorMessage("Unable to write to process stdin", writeError);
                return false;
            }
            offset += writtenBytes;
        }
        return true;
    }

    void closeInput() override {
        HANDLE handle = nullptr;
        {
            std::scoped_lock lock(mMutex);
            handle      = mStdinWrite;
            mStdinWrite = nullptr;
        }
        if (handle) CloseHandle(handle);
    }

    void terminate() override {
        std::scoped_lock lock(mMutex);
        mTerminated = true;
        if (mProcess) TerminateProcess(mProcess, kCtrlCExitCode);
    }

    [[nodiscard]] uint32_t waitForExit(uint32_t timeoutMs, bool& timedOut) override {
        timedOut      = false;
        HANDLE handle = nullptr;
        {
            std::scoped_lock lock(mMutex);
            handle = mProcess;
        }
        if (!handle) return 1;

        DWORD const result = WaitForSingleObject(handle, timeoutMs);
        if (result == WAIT_TIMEOUT) {
            timedOut = true;
            TerminateProcess(handle, kCtrlCExitCode);
            (void)WaitForSingleObject(handle, 5'000);
        }

        DWORD exitCode = 1;
        (void)GetExitCodeProcess(handle, &exitCode);

        {
            std::scoped_lock lock(mMutex);
            if (mProcess == handle) {
                CloseHandle(mProcess);
                mProcess = nullptr;
            }
        }
        return exitCode;
    }

    [[nodiscard]] uint64_t processId() const noexcept override { return mProcessId; }

private:
    std::mutex mMutex;
    HANDLE     mProcess{nullptr};
    HANDLE     mStdinWrite{nullptr};
    bool       mTerminated{false};
    uint64_t   mProcessId{0};
};

class WindowsProcessStdoutPipe final : public ports::IProcessStdoutPipe {
public:
    WindowsProcessStdoutPipe(HANDLE process, HANDLE stdoutRead) noexcept : mProcess(process), mStdoutRead(stdoutRead) {}

    ~WindowsProcessStdoutPipe() override {
        bool hasProcess = false;
        {
            std::scoped_lock lock(mMutex);
            hasProcess = mProcess != nullptr;
        }
        if (hasProcess) {
            terminate();
            (void)waitForExit(5'000);
        } else {
            HANDLE stdoutHandle = nullptr;
            {
                std::scoped_lock lock(mMutex);
                stdoutHandle = mStdoutRead;
                mStdoutRead  = nullptr;
            }
            if (stdoutHandle) CloseHandle(stdoutHandle);
        }
    }

    WindowsProcessStdoutPipe(WindowsProcessStdoutPipe const&)            = delete;
    WindowsProcessStdoutPipe& operator=(WindowsProcessStdoutPipe const&) = delete;

    [[nodiscard]] bool
    read(std::byte* buffer, std::size_t maxBytes, std::size_t& bytesRead, bool& readFailed) override {
        bytesRead  = 0;
        readFailed = false;
        if (maxBytes == 0) return true;
        if (!buffer) {
            readFailed = true;
            return false;
        }

        HANDLE pipe = nullptr;
        {
            std::scoped_lock lock(mMutex);
            pipe = mStdoutRead;
        }
        if (!pipe) return false;

        DWORD const toRead = static_cast<DWORD>(
            std::min<std::size_t>(maxBytes, static_cast<std::size_t>(std::numeric_limits<DWORD>::max()))
        );
        DWORD      got = 0;
        BOOL const ok  = ReadFile(pipe, buffer, toRead, &got, nullptr);
        if (!ok) {
            DWORD const err = GetLastError();
            if (err != ERROR_BROKEN_PIPE) {
                readFailed = true;
            }
            return false;
        }
        if (got == 0) return false;

        bytesRead = static_cast<std::size_t>(got);
        return true;
    }

    void terminate() override {
        std::scoped_lock lock(mMutex);
        if (mProcess) TerminateProcess(mProcess, 1);
    }

    [[nodiscard]] std::optional<uint32_t> waitForExit(uint32_t timeoutMs) override {
        HANDLE stdoutHandle  = nullptr;
        HANDLE processHandle = nullptr;
        {
            std::scoped_lock lock(mMutex);
            stdoutHandle  = mStdoutRead;
            mStdoutRead   = nullptr;
            processHandle = mProcess;
        }
        if (stdoutHandle) CloseHandle(stdoutHandle);
        if (!processHandle) return std::nullopt;

        std::optional<uint32_t> result;
        DWORD const             waitResult = WaitForSingleObject(processHandle, timeoutMs);
        if (waitResult == WAIT_OBJECT_0) {
            DWORD exitCode = 1;
            if (GetExitCodeProcess(processHandle, &exitCode)) {
                result = exitCode;
            }
        } else {
            TerminateProcess(processHandle, 1);
            (void)WaitForSingleObject(processHandle, 5'000);
        }

        {
            std::scoped_lock lock(mMutex);
            if (mProcess == processHandle) {
                CloseHandle(mProcess);
                mProcess = nullptr;
            }
        }
        return result;
    }

private:
    std::mutex mMutex;
    HANDLE     mProcess{nullptr};
    HANDLE     mStdoutRead{nullptr};
};

} // namespace

std::optional<std::filesystem::path>
WindowsProcessRunner::locateFfmpeg(std::filesystem::path const& extraSearchDir) const {
    if (extraSearchDir.empty()) {
        auto const& cached = utils::cachedFfmpegExecutable();
        if (cached.empty()) return std::nullopt;
        return cached;
    }
    return utils::locateFfmpeg(extraSearchDir);
}

std::optional<uint32_t> WindowsProcessRunner::runSync(
    std::filesystem::path const&    executable,
    std::vector<std::string> const& args,
    std::filesystem::path const&    logPath,
    uint32_t                        timeoutMs
) const {
    if (executable.empty()) return std::nullopt;
    auto cmd = buildCommandLine(executable, args);
    if (!cmd) return std::nullopt;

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

    UniqueHandle logHandle(openLogOrNul(logPath, attributes));
    if (!logHandle.valid()) return std::nullopt;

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

    PROCESS_INFORMATION processInfo{};
    BOOL const          created = CreateProcessW(
        executable.c_str(),
        cmd->data(),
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

    UniqueHandle processHandle(processInfo.hProcess);
    UniqueHandle threadHandle(processInfo.hThread);

    std::optional<uint32_t> result;
    if (WaitForSingleObject(processHandle.get(), timeoutMs) == WAIT_OBJECT_0) {
        DWORD exitCode = 1;
        if (GetExitCodeProcess(processHandle.get(), &exitCode)) result = exitCode;
    } else {
        TerminateProcess(processHandle.get(), 1);
        (void)WaitForSingleObject(processHandle.get(), 5'000);
    }
    return result;
}

std::unique_ptr<ports::IProcessStdinPipe> WindowsProcessRunner::spawnWithStdin(
    std::filesystem::path const&    executable,
    std::vector<std::string> const& args,
    std::filesystem::path const&    logPath,
    std::string&                    error
) const {
    error.clear();
    if (executable.empty()) {
        error = "Process executable path is empty";
        return nullptr;
    }
    auto cmd = buildCommandLine(executable, args);
    if (!cmd) {
        error = "Invalid UTF-8 process argument";
        return nullptr;
    }

    SECURITY_ATTRIBUTES attributes{};
    attributes.nLength        = sizeof(attributes);
    attributes.bInheritHandle = TRUE;

    HANDLE readHandleRaw  = nullptr;
    HANDLE writeHandleRaw = nullptr;
    if (!CreatePipe(&readHandleRaw, &writeHandleRaw, &attributes, 0)) {
        error = windowsErrorMessage("Unable to create process input pipe", GetLastError());
        return nullptr;
    }
    UniqueHandle stdinRead(readHandleRaw);
    UniqueHandle stdinWrite(writeHandleRaw);
    if (!SetHandleInformation(stdinWrite.get(), HANDLE_FLAG_INHERIT, 0)) {
        error = windowsErrorMessage("Unable to prepare process input pipe", GetLastError());
        return nullptr;
    }

    UniqueHandle logHandle(openLogOrNul(logPath, attributes));
    if (!logHandle.valid()) {
        error = windowsErrorMessage("Unable to create process log file", GetLastError());
        return nullptr;
    }

    ProcThreadAttributeListGuard attrList;
    if (!attrList.init(1)) {
        error = windowsErrorMessage("Unable to initialize process attribute list", GetLastError());
        return nullptr;
    }
    HANDLE inheritedHandles[2] = {stdinRead.get(), logHandle.get()};
    if (!UpdateProcThreadAttribute(
            attrList.get(),
            0,
            PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
            inheritedHandles,
            sizeof(inheritedHandles),
            nullptr,
            nullptr
        )) {
        error = windowsErrorMessage("Unable to configure process handle inheritance", GetLastError());
        return nullptr;
    }

    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb         = sizeof(startup);
    startup.StartupInfo.dwFlags    = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput  = stdinRead.get();
    startup.StartupInfo.hStdOutput = logHandle.get();
    startup.StartupInfo.hStdError  = logHandle.get();
    startup.lpAttributeList        = attrList.get();

    PROCESS_INFORMATION processInfo{};
    BOOL const          created = CreateProcessW(
        executable.c_str(),
        cmd->data(),
        nullptr,
        nullptr,
        TRUE,
        CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT,
        nullptr,
        nullptr,
        &startup.StartupInfo,
        &processInfo
    );
    DWORD const createError = created ? ERROR_SUCCESS : GetLastError();
    attrList.reset();
    stdinRead.reset();
    logHandle.reset();
    if (!created) {
        error = windowsErrorMessage("Unable to start process", createError);
        return nullptr;
    }

    UniqueHandle threadHandle(processInfo.hThread);
    return std::make_unique<WindowsProcessStdinPipe>(
        processInfo.hProcess,
        stdinWrite.release(),
        static_cast<uint64_t>(processInfo.dwProcessId)
    );
}

std::unique_ptr<ports::IProcessStdoutPipe> WindowsProcessRunner::spawnWithStdout(
    std::filesystem::path const&    executable,
    std::vector<std::string> const& args,
    std::string&                    error
) const {
    error.clear();
    if (executable.empty()) {
        error = "Process executable path is empty";
        return nullptr;
    }
    auto cmd = buildCommandLine(executable, args);
    if (!cmd) {
        error = "Invalid UTF-8 process argument";
        return nullptr;
    }

    SECURITY_ATTRIBUTES attributes{};
    attributes.nLength        = sizeof(attributes);
    attributes.bInheritHandle = TRUE;

    HANDLE stdoutReadRaw  = nullptr;
    HANDLE stdoutWriteRaw = nullptr;
    if (!CreatePipe(&stdoutReadRaw, &stdoutWriteRaw, &attributes, 0)) {
        error = windowsErrorMessage("Failed to create stdout pipe", GetLastError());
        return nullptr;
    }
    UniqueHandle stdoutRead(stdoutReadRaw);
    UniqueHandle stdoutWrite(stdoutWriteRaw);
    if (!SetHandleInformation(stdoutRead.get(), HANDLE_FLAG_INHERIT, 0)) {
        error = windowsErrorMessage("Failed to configure stdout pipe inheritance", GetLastError());
        return nullptr;
    }

    UniqueHandle nulHandle(CreateFileW(
        L"NUL",
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        &attributes,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr
    ));
    if (!nulHandle.valid()) {
        error = windowsErrorMessage("Failed to open NUL device", GetLastError());
        return nullptr;
    }

    ProcThreadAttributeListGuard attrList;
    if (!attrList.init(1)) {
        error = windowsErrorMessage("Unable to initialize process attribute list", GetLastError());
        return nullptr;
    }
    HANDLE inheritedHandles[2] = {nulHandle.get(), stdoutWrite.get()};
    if (!UpdateProcThreadAttribute(
            attrList.get(),
            0,
            PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
            inheritedHandles,
            sizeof(inheritedHandles),
            nullptr,
            nullptr
        )) {
        error = windowsErrorMessage("Unable to configure process handle inheritance", GetLastError());
        return nullptr;
    }

    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb         = sizeof(startup);
    startup.StartupInfo.dwFlags    = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput  = nulHandle.get();
    startup.StartupInfo.hStdOutput = stdoutWrite.get();
    startup.StartupInfo.hStdError  = nulHandle.get();
    startup.lpAttributeList        = attrList.get();

    PROCESS_INFORMATION processInfo{};
    BOOL const          created = CreateProcessW(
        executable.c_str(),
        cmd->data(),
        nullptr,
        nullptr,
        TRUE,
        CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT,
        nullptr,
        nullptr,
        &startup.StartupInfo,
        &processInfo
    );
    DWORD const createError = created ? ERROR_SUCCESS : GetLastError();
    attrList.reset();
    stdoutWrite.reset();
    nulHandle.reset();
    if (!created) {
        error = windowsErrorMessage("Failed to launch process", createError);
        return nullptr;
    }

    UniqueHandle threadHandle(processInfo.hThread);
    return std::make_unique<WindowsProcessStdoutPipe>(processInfo.hProcess, stdoutRead.release());
}

} // namespace playback::platform::windows

#endif
