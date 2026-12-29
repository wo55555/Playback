#include "playback/state/ControlPlatformPort.h"

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

// Winsock headers must be included before windows.h.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>
#include <sddl.h>

#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "ws2_32.lib")

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace playback::control {

namespace {

constexpr std::size_t kMaxHeaderBytes       = 16u * 1024u;
constexpr DWORD       kPollTimeoutMs        = 50;
constexpr int         kPollWaitMs           = 50;
constexpr DWORD       kAcceptErrorBackoffMs = 10;
constexpr DWORD       kSocketTimeoutMs      = 2000;
constexpr auto        kRequestDeadline      = std::chrono::seconds(3);
constexpr std::size_t kErrorDrainMaxBytes   = 64u * 1024u;
constexpr auto        kErrorDrainTimeout    = std::chrono::milliseconds(50);
constexpr std::size_t kSendChunkBytes       = 64u * 1024u;
constexpr std::size_t kMinPreferredPort     = 1024;
constexpr std::size_t kMaxPreferredPort     = 65535;
constexpr std::size_t kRecvChunkBytes       = 8192;
constexpr std::size_t kFileWriteChunkSize   = 1u << 20;

std::mutex  gWinsockMutex;
std::size_t gWinsockRefCount = 0;

class WinsockLease {
public:
    WinsockLease() = default;
    WinsockLease(WinsockLease const&)            = delete;
    WinsockLease& operator=(WinsockLease const&) = delete;

    WinsockLease(WinsockLease&& other) noexcept : mActive(other.mActive) { other.mActive = false; }

    WinsockLease& operator=(WinsockLease&& other) noexcept {
        if (this != &other) {
            release();
            mActive       = other.mActive;
            other.mActive = false;
        }
        return *this;
    }

    ~WinsockLease() { release(); }

    bool acquire(std::string& outError) {
        std::lock_guard<std::mutex> lock(gWinsockMutex);
        if (gWinsockRefCount == 0) {
            WSADATA wsa{};
            int const rc = WSAStartup(MAKEWORD(2, 2), &wsa);
            if (rc != 0) {
                outError = "WSAStartup failed with error " + std::to_string(rc);
                return false;
            }
        }
        ++gWinsockRefCount;
        mActive = true;
        return true;
    }

    void release() noexcept {
        if (!mActive) return;
        std::lock_guard<std::mutex> lock(gWinsockMutex);
        mActive = false;
        if (gWinsockRefCount > 0 && --gWinsockRefCount == 0) {
            WSACleanup();
        }
    }

private:
    bool mActive = false;
};

struct UniqueHandle {
    HANDLE value = nullptr;

    ~UniqueHandle() {
        if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value);
    }
};

struct UniqueLocalAlloc {
    HLOCAL value = nullptr;

    ~UniqueLocalAlloc() {
        if (value) LocalFree(value);
    }
};

class UniqueSocket {
public:
    UniqueSocket() noexcept = default;
    explicit UniqueSocket(SOCKET sock) noexcept : mSock(sock) {}
    UniqueSocket(UniqueSocket const&)            = delete;
    UniqueSocket& operator=(UniqueSocket const&) = delete;

    UniqueSocket(UniqueSocket&& other) noexcept : mSock(other.mSock) { other.mSock = INVALID_SOCKET; }

    UniqueSocket& operator=(UniqueSocket&& other) noexcept {
        if (this != &other) {
            reset();
            mSock       = other.mSock;
            other.mSock = INVALID_SOCKET;
        }
        return *this;
    }

    ~UniqueSocket() { reset(); }

    SOCKET get() const noexcept { return mSock; }
    bool   valid() const noexcept { return mSock != INVALID_SOCKET; }

    void reset(SOCKET newSock = INVALID_SOCKET) noexcept {
        if (mSock != INVALID_SOCKET) closesocket(mSock);
        mSock = newSock;
    }

private:
    SOCKET mSock = INVALID_SOCKET;
};

class UniqueWsaEvent {
public:
    UniqueWsaEvent() noexcept = default;
    explicit UniqueWsaEvent(WSAEVENT event) noexcept : mEvent(event) {}
    UniqueWsaEvent(UniqueWsaEvent const&)            = delete;
    UniqueWsaEvent& operator=(UniqueWsaEvent const&) = delete;

    UniqueWsaEvent(UniqueWsaEvent&& other) noexcept : mEvent(other.mEvent) { other.mEvent = WSA_INVALID_EVENT; }

    UniqueWsaEvent& operator=(UniqueWsaEvent&& other) noexcept {
        if (this != &other) {
            reset();
            mEvent       = other.mEvent;
            other.mEvent = WSA_INVALID_EVENT;
        }
        return *this;
    }

    ~UniqueWsaEvent() { reset(); }

    WSAEVENT get() const noexcept { return mEvent; }
    bool     valid() const noexcept { return mEvent != WSA_INVALID_EVENT; }

    void reset(WSAEVENT newEvent = WSA_INVALID_EVENT) noexcept {
        if (mEvent != WSA_INVALID_EVENT) WSACloseEvent(mEvent);
        mEvent = newEvent;
    }

private:
    WSAEVENT mEvent = WSA_INVALID_EVENT;
};

struct ActiveClientGuard {
    std::mutex& mutex;
    SOCKET&     slot;
    SOCKET      value;

    ~ActiveClientGuard() {
        std::lock_guard<std::mutex> lock(mutex);
        if (slot == value) slot = INVALID_SOCKET;
    }
};

std::string formatWinError(std::string_view prefix, DWORD code) {
    return std::string(prefix) + " (win32 error " + std::to_string(code) + ")";
}

std::string toLowerAscii(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    for (unsigned char ch : input) {
        out.push_back(static_cast<char>(std::tolower(ch)));
    }
    return out;
}

std::string_view trimOws(std::string_view input) noexcept {
    while (!input.empty() && (input.front() == ' ' || input.front() == '\t')) input.remove_prefix(1);
    while (!input.empty() && (input.back() == ' ' || input.back() == '\t')) input.remove_suffix(1);
    return input;
}

bool hasCtlOrCrLf(std::string_view input) noexcept {
    for (unsigned char ch : input) {
        if (ch < 0x20 || ch == 0x7F) return true;
    }
    return false;
}

bool isTokenChar(unsigned char ch) noexcept {
    if (std::isalnum(ch)) return true;
    switch (ch) {
    case '!':
    case '#':
    case '$':
    case '%':
    case '&':
    case '\'':
    case '*':
    case '+':
    case '-':
    case '.':
    case '^':
    case '_':
    case '`':
    case '|':
    case '~':
        return true;
    default:
        return false;
    }
}

bool isValidHeaderName(std::string_view name) noexcept {
    if (name.empty()) return false;
    for (unsigned char ch : name) {
        if (!isTokenChar(ch)) return false;
    }
    return true;
}

std::string sanitizeHeaderText(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    for (unsigned char ch : input) {
        if (ch == '\r' || ch == '\n' || ch == '\0') continue;
        out.push_back(static_cast<char>(ch));
    }
    return out;
}

bool parseContentLength(std::string_view value, std::size_t& outLength) noexcept {
    if (value.empty()) return false;
    std::size_t acc = 0;
    for (unsigned char ch : value) {
        if (ch < '0' || ch > '9') return false;
        std::size_t const digit = static_cast<std::size_t>(ch - '0');
        if (acc > (std::numeric_limits<std::size_t>::max() - digit) / 10u) return false;
        acc = acc * 10u + digit;
    }
    outLength = acc;
    return true;
}

bool hasUnsupportedTransferEncoding(std::string_view value) {
    std::string const lower = toLowerAscii(value);
    std::size_t       pos   = 0;
    while (pos <= lower.size()) {
        std::size_t const comma = lower.find(',', pos);
        std::string_view const token =
            trimOws(std::string_view(lower).substr(pos, comma == std::string::npos ? std::string::npos : comma - pos));
        if (!token.empty() && token != "identity") return true;
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
    return false;
}

bool sendAll(SOCKET sock, char const* data, std::size_t size, std::atomic<bool> const& stopRequested) noexcept {
    std::size_t sentTotal = 0;
    while (sentTotal < size) {
        if (stopRequested.load(std::memory_order_acquire)) return false;
        std::size_t const remaining = size - sentTotal;
        int const         chunk     = static_cast<int>(std::min<std::size_t>(remaining, kSendChunkBytes));
        int const         sent      = send(sock, data + sentTotal, chunk, 0);
        if (sent <= 0) return false;
        sentTotal += static_cast<std::size_t>(sent);
    }
    return true;
}

// Returns >0 bytes, 0 EOF, -1 socket error, -2 stop requested, -3 deadline exceeded.
int recvWithDeadline(
    SOCKET                                sock,
    char*                                 dst,
    std::size_t                           size,
    std::chrono::steady_clock::time_point deadline,
    std::atomic<bool> const&              stopRequested
) noexcept {
    for (;;) {
        if (stopRequested.load(std::memory_order_acquire)) return -2;
        auto const now = std::chrono::steady_clock::now();
        if (now >= deadline) return -3;

        auto const remMs = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        int const  waitMs =
            static_cast<int>(std::min<std::int64_t>(std::max<std::int64_t>(remMs, 1), kPollWaitMs));

        WSAPOLLFD pfd{};
        pfd.fd     = sock;
        pfd.events = POLLRDNORM;

        int const ready = WSAPoll(&pfd, 1, waitMs);
        if (stopRequested.load(std::memory_order_acquire)) return -2;
        if (ready < 0) return -1;
        if (ready == 0) continue;
        if ((pfd.revents & POLLNVAL) != 0) return -1;
        if ((pfd.revents & (POLLRDNORM | POLLHUP | POLLERR)) == 0) continue;

        int const n = recv(sock, dst, static_cast<int>(size), 0);
        if (stopRequested.load(std::memory_order_acquire)) return -2;
        if (n == SOCKET_ERROR) {
            int const err = WSAGetLastError();
            if (err == WSAEWOULDBLOCK || err == WSAETIMEDOUT) continue;
            return -1;
        }
        return n;
    }
}

void drainClientBriefly(SOCKET sock, std::atomic<bool> const& stopRequested) noexcept {
    (void)shutdown(sock, SD_SEND);
    auto const  deadline = std::chrono::steady_clock::now() + kErrorDrainTimeout;
    std::size_t drained  = 0;
    char        buf[4096];

    while (!stopRequested.load(std::memory_order_acquire) && drained < kErrorDrainMaxBytes) {
        auto const now = std::chrono::steady_clock::now();
        if (now >= deadline) break;

        auto const remMs = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        int const  waitMs =
            static_cast<int>(std::min<std::int64_t>(std::max<std::int64_t>(remMs, 1), kPollWaitMs));

        WSAPOLLFD pfd{};
        pfd.fd     = sock;
        pfd.events = POLLRDNORM;

        int const ready = WSAPoll(&pfd, 1, waitMs);
        if (stopRequested.load(std::memory_order_acquire)) break;
        if (ready <= 0) break;
        if ((pfd.revents & (POLLNVAL | POLLERR)) != 0) break;
        if ((pfd.revents & (POLLRDNORM | POLLHUP)) == 0) continue;

        std::size_t const toRead = std::min(sizeof(buf), kErrorDrainMaxBytes - drained);
        int const         n      = recv(sock, buf, static_cast<int>(toRead), 0);
        if (n <= 0) break;
        drained += static_cast<std::size_t>(n);
    }
}

void sendResponse(SOCKET sock, HttpResponse const& resp, std::atomic<bool> const& stopRequested) {
    if (stopRequested.load(std::memory_order_acquire)) return;
    int const         status = (resp.status >= 100 && resp.status <= 599) ? resp.status : 500;
    std::string const reason = resp.reason.empty() ? std::string("OK") : sanitizeHeaderText(resp.reason);
    std::string const ctype  = sanitizeHeaderText(resp.contentType);

    std::string head;
    head.reserve(256 + resp.extraHeaders.size() * 48);
    head += "HTTP/1.1 ";
    head += std::to_string(status);
    head += ' ';
    head += reason;
    head += "\r\n";

    if (!ctype.empty()) {
        head += "Content-Type: ";
        head += ctype;
        head += "\r\n";
    }

    head += "Content-Length: ";
    head += std::to_string(resp.body.size());
    head += "\r\nConnection: close\r\n";

    for (auto const& [rawName, rawValue] : resp.extraHeaders) {
        if (!isValidHeaderName(rawName)) continue;
        std::string const lower = toLowerAscii(rawName);
        if (lower == "content-length" || lower == "connection" || (lower == "content-type" && !ctype.empty())) {
            continue;
        }
        std::string const value = sanitizeHeaderText(rawValue);
        head += rawName;
        head += ": ";
        head += value;
        head += "\r\n";
    }
    head += "\r\n";

    if (!sendAll(sock, head.data(), head.size(), stopRequested)) return;
    if (!resp.body.empty()) {
        (void)sendAll(sock, resp.body.data(), resp.body.size(), stopRequested);
    }
}

void sendSimpleError(
    SOCKET                   sock,
    int                      status,
    std::string_view         reason,
    std::string_view         body,
    std::atomic<bool> const& stopRequested
) {
    HttpResponse resp;
    resp.status      = status;
    resp.reason      = std::string(reason);
    resp.contentType = "text/plain; charset=utf-8";
    resp.body        = std::string(body);
    sendResponse(sock, resp, stopRequested);
}

void sendErrorAndDrain(
    SOCKET                   sock,
    int                      status,
    std::string_view         reason,
    std::string_view         body,
    std::atomic<bool> const& stopRequested
) {
    sendSimpleError(sock, status, reason, body, stopRequested);
    drainClientBriefly(sock, stopRequested);
}

void setClientTimeouts(SOCKET sock) noexcept {
    DWORD timeoutMs = kSocketTimeoutMs;
    (void)setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<char const*>(&timeoutMs), sizeof(timeoutMs));
    (void)setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<char const*>(&timeoutMs), sizeof(timeoutMs));
}

bool createOwnerOnlySecurityDescriptor(UniqueLocalAlloc& outSd, std::string& outError) {
    HANDLE rawToken = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &rawToken)) {
        outError = formatWinError("OpenProcessToken failed", GetLastError());
        return false;
    }
    UniqueHandle token{rawToken};

    DWORD tokenInfoLen = 0;
    (void)GetTokenInformation(token.value, TokenUser, nullptr, 0, &tokenInfoLen);
    if (tokenInfoLen == 0) {
        outError = formatWinError("GetTokenInformation size query failed", GetLastError());
        return false;
    }

    std::vector<std::uint8_t> tokenBuf(tokenInfoLen);
    if (!GetTokenInformation(token.value, TokenUser, tokenBuf.data(), tokenInfoLen, &tokenInfoLen)) {
        outError = formatWinError("GetTokenInformation failed", GetLastError());
        return false;
    }

    auto const* tokenUser = reinterpret_cast<TOKEN_USER const*>(tokenBuf.data());
    LPWSTR      rawSid    = nullptr;
    if (!ConvertSidToStringSidW(tokenUser->User.Sid, &rawSid)) {
        outError = formatWinError("ConvertSidToStringSidW failed", GetLastError());
        return false;
    }
    UniqueLocalAlloc sidGuard{rawSid};

    std::wstring sddl = L"D:P(A;;FA;;;";
    sddl += rawSid;
    sddl += L")";

    PSECURITY_DESCRIPTOR rawSd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &rawSd, nullptr)) {
        outError = formatWinError("ConvertStringSecurityDescriptorToSecurityDescriptorW failed", GetLastError());
        return false;
    }
    outSd.value = rawSd;
    return true;
}

SOCKET tryBindLoopback(int port, int& outBoundPort, int& outWsaError) noexcept {
    outBoundPort = 0;
    outWsaError  = 0;

    SOCKET sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock == INVALID_SOCKET) {
        outWsaError = WSAGetLastError();
        return INVALID_SOCKET;
    }

    BOOL exclusive = TRUE;
    (void)setsockopt(sock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<char const*>(&exclusive), sizeof(exclusive));

    sockaddr_in addr{};
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port        = htons(static_cast<u_short>(port));

    if (bind(sock, reinterpret_cast<sockaddr const*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        outWsaError = WSAGetLastError();
        closesocket(sock);
        return INVALID_SOCKET;
    }

    if (listen(sock, 16) == SOCKET_ERROR) {
        outWsaError = WSAGetLastError();
        closesocket(sock);
        return INVALID_SOCKET;
    }

    u_long nonBlocking = 1;
    if (ioctlsocket(sock, FIONBIO, &nonBlocking) == SOCKET_ERROR) {
        outWsaError = WSAGetLastError();
        closesocket(sock);
        return INVALID_SOCKET;
    }

    sockaddr_in bound{};
    int         boundLen = sizeof(bound);
    if (getsockname(sock, reinterpret_cast<sockaddr*>(&bound), &boundLen) == SOCKET_ERROR) {
        outWsaError = WSAGetLastError();
        closesocket(sock);
        return INVALID_SOCKET;
    }

    outBoundPort = static_cast<int>(ntohs(bound.sin_port));
    return sock;
}

void handleClientConnection(
    SOCKET                   client,
    std::size_t              maxBodyBytes,
    HttpHandler const&       handler,
    std::atomic<bool> const& stopRequested
) {
    setClientTimeouts(client);
    auto const deadline = std::chrono::steady_clock::now() + kRequestDeadline;

    std::string raw;
    raw.reserve(1024);
    std::size_t headerEnd = std::string::npos;

    char buf[kRecvChunkBytes];
    for (;;) {
        int const n = recvWithDeadline(client, buf, sizeof(buf), deadline, stopRequested);
        if (n == -2) return;
        if (n == -3) {
            sendSimpleError(client, 408, "Request Timeout", "Request timed out", stopRequested);
            return;
        }
        if (n <= 0) {
            if (!raw.empty()) sendSimpleError(client, 400, "Bad Request", "Incomplete HTTP request", stopRequested);
            return;
        }
        raw.append(buf, static_cast<std::size_t>(n));
        headerEnd = raw.find("\r\n\r\n");
        if (headerEnd != std::string::npos) {
            if (headerEnd > kMaxHeaderBytes) {
                sendErrorAndDrain(
                    client,
                    431,
                    "Request Header Fields Too Large",
                    "Request headers exceed limit",
                    stopRequested
                );
                return;
            }
            break;
        }
        if (raw.size() > kMaxHeaderBytes + 4u) {
            sendErrorAndDrain(
                client,
                431,
                "Request Header Fields Too Large",
                "Request headers exceed limit",
                stopRequested
            );
            return;
        }
    }

    std::string_view const headerBlock(raw.data(), headerEnd);
    std::size_t const      firstLineEnd = headerBlock.find("\r\n");
    std::string_view const requestLine =
        headerBlock.substr(0, firstLineEnd == std::string_view::npos ? headerBlock.size() : firstLineEnd);

    std::size_t const sp1 = requestLine.find(' ');
    std::size_t const sp2 = (sp1 == std::string_view::npos) ? std::string_view::npos : requestLine.find(' ', sp1 + 1);
    if (sp1 == std::string_view::npos || sp2 == std::string_view::npos) {
        sendSimpleError(client, 400, "Bad Request", "Malformed request line", stopRequested);
        return;
    }

    std::string_view const method  = requestLine.substr(0, sp1);
    std::string_view const target  = requestLine.substr(sp1 + 1, sp2 - sp1 - 1);
    std::string_view const version = requestLine.substr(sp2 + 1);
    if (method.empty() || target.empty() || !isValidHeaderName(method) || hasCtlOrCrLf(target)
        || (version != "HTTP/1.1" && version != "HTTP/1.0")) {
        sendSimpleError(client, 400, "Bad Request", "Invalid request line", stopRequested);
        return;
    }

    HttpRequest req;
    req.method = std::string(method);
    req.target = std::string(target);

    bool        hasContentLength    = false;
    bool        hasTransferEncoding = false;
    std::size_t contentLength       = 0;

    if (firstLineEnd != std::string_view::npos) {
        std::size_t pos = firstLineEnd + 2;
        while (pos < headerBlock.size()) {
            std::size_t const      lineEnd = headerBlock.find("\r\n", pos);
            std::string_view const line =
                headerBlock.substr(pos, lineEnd == std::string_view::npos ? std::string_view::npos : lineEnd - pos);
            std::size_t const colon = line.find(':');
            if (colon == std::string_view::npos || colon == 0) {
                sendSimpleError(client, 400, "Bad Request", "Malformed header line", stopRequested);
                return;
            }
            std::string_view const rawName  = line.substr(0, colon);
            std::string_view const rawValue = trimOws(line.substr(colon + 1));
            if (!isValidHeaderName(rawName) || hasCtlOrCrLf(rawValue)) {
                sendSimpleError(client, 400, "Bad Request", "Invalid header field", stopRequested);
                return;
            }

            std::string lowerName = toLowerAscii(rawName);
            if (lowerName == "transfer-encoding") {
                hasTransferEncoding = true;
                if (hasUnsupportedTransferEncoding(rawValue)) {
                    sendSimpleError(client, 400, "Bad Request", "Unsupported Transfer-Encoding", stopRequested);
                    return;
                }
            } else if (lowerName == "content-length") {
                std::size_t parsedLength = 0;
                if (!parseContentLength(rawValue, parsedLength)) {
                    sendSimpleError(client, 400, "Bad Request", "Invalid Content-Length", stopRequested);
                    return;
                }
                if (hasContentLength && parsedLength != contentLength) {
                    sendSimpleError(client, 400, "Bad Request", "Conflicting Content-Length headers", stopRequested);
                    return;
                }
                hasContentLength = true;
                contentLength    = parsedLength;
            }

            req.headers.emplace_back(std::move(lowerName), std::string(rawValue));
            if (lineEnd == std::string_view::npos) break;
            pos = lineEnd + 2;
        }
    }

    if (hasTransferEncoding && hasContentLength) {
        sendSimpleError(client, 400, "Bad Request", "Conflicting Transfer-Encoding and Content-Length", stopRequested);
        return;
    }

    if (contentLength > maxBodyBytes) {
        sendErrorAndDrain(client, 413, "Payload Too Large", "Request body exceeds limit", stopRequested);
        return;
    }

    if (contentLength > 0) {
        std::size_t const bodyStart     = headerEnd + 4;
        std::size_t const alreadyBytes  = raw.size() > bodyStart ? (raw.size() - bodyStart) : 0;
        std::size_t const initialCopy   = std::min(alreadyBytes, contentLength);
        req.body.reserve(contentLength);
        if (initialCopy > 0) req.body.append(raw.data() + bodyStart, initialCopy);

        while (req.body.size() < contentLength) {
            std::size_t const remaining = contentLength - req.body.size();
            std::size_t const toRead    = std::min(sizeof(buf), remaining);
            int const         n         = recvWithDeadline(client, buf, toRead, deadline, stopRequested);
            if (n == -2) return;
            if (n == -3) {
                sendSimpleError(client, 408, "Request Timeout", "Request body timed out", stopRequested);
                return;
            }
            if (n <= 0) {
                sendSimpleError(client, 400, "Bad Request", "Incomplete request body", stopRequested);
                return;
            }
            req.body.append(buf, static_cast<std::size_t>(n));
        }
    }

    if (stopRequested.load(std::memory_order_acquire)) return;

    HttpResponse resp;
    try {
        resp = handler(req);
    } catch (...) {
        resp.status      = 500;
        resp.reason      = "Internal Server Error";
        resp.contentType = "text/plain; charset=utf-8";
        resp.body        = "Internal Server Error";
        resp.extraHeaders.clear();
    }
    if (stopRequested.load(std::memory_order_acquire)) return;
    sendResponse(client, resp, stopRequested);
}

class WinControlHttpServer final : public IControlHttpServer {
public:
    WinControlHttpServer(
        WinsockLease   lease,
        UniqueWsaEvent listenEvent,
        UniqueWsaEvent wakeEvent,
        UniqueSocket   listenSocket,
        int            boundPort,
        std::size_t    maxBodyBytes,
        HttpHandler    handler
    )
        : mLease(std::move(lease)),
          mListenEvent(std::move(listenEvent)),
          mWakeEvent(std::move(wakeEvent)),
          mListenSocket(std::move(listenSocket)),
          mBoundPort(boundPort),
          mMaxBodyBytes(maxBodyBytes),
          mHandler(std::move(handler)) {
        mWorker = std::thread([this]() { run(); });
    }

    ~WinControlHttpServer() override { stop(); }

    int boundPort() const noexcept override { return mBoundPort; }

    void stop() override {
        {
            std::lock_guard<std::mutex> lock(mClientMutex);
            mStopRequested.store(true, std::memory_order_release);
            if (mActiveClient != INVALID_SOCKET) {
                (void)shutdown(mActiveClient, SD_BOTH);
            }
        }
        std::lock_guard<std::mutex> lock(mStopMutex);
        if (mWakeEvent.valid()) {
            (void)WSASetEvent(mWakeEvent.get());
        }
        if (mWorker.joinable()) mWorker.join();
        if (mListenSocket.valid()) {
            (void)WSAEventSelect(mListenSocket.get(), nullptr, 0);
            mListenSocket.reset();
        }
        mWakeEvent.reset();
        mListenEvent.reset();
        mLease.release();
    }

private:
    void run() {
        bool retryAccept = false;
        while (!mStopRequested.load(std::memory_order_acquire)) {
            if (!retryAccept) {
                WSAEVENT    events[2]{mWakeEvent.get(), mListenEvent.get()};
                DWORD const waitResult = WSAWaitForMultipleEvents(2, events, FALSE, kPollTimeoutMs, FALSE);
                if (mStopRequested.load(std::memory_order_acquire)) break;
                if (waitResult == WSA_WAIT_FAILED) break;
                if (waitResult == WSA_WAIT_TIMEOUT) continue;
                if (waitResult == WAIT_OBJECT_0) break;
                if (waitResult != WAIT_OBJECT_0 + 1) continue;

                WSANETWORKEVENTS netEvents{};
                if (WSAEnumNetworkEvents(mListenSocket.get(), mListenEvent.get(), &netEvents) == SOCKET_ERROR) break;
                if ((netEvents.lNetworkEvents & FD_CLOSE) != 0) break;
                if ((netEvents.lNetworkEvents & FD_ACCEPT) == 0) continue;

                if (netEvents.iErrorCode[FD_ACCEPT_BIT] != 0) {
                    int const acceptErr = netEvents.iErrorCode[FD_ACCEPT_BIT];
                    retryAccept         = true;
                    if (acceptErr == WSAEMFILE || acceptErr == WSAENOBUFS) {
                        WSAEVENT    wakeEv = mWakeEvent.get();
                        DWORD const backoffWait =
                            WSAWaitForMultipleEvents(1, &wakeEv, FALSE, kAcceptErrorBackoffMs, FALSE);
                        if (mStopRequested.load(std::memory_order_acquire) || backoffWait == WAIT_OBJECT_0) break;
                    }
                    continue;
                }
            }

            while (!mStopRequested.load(std::memory_order_acquire)) {
                sockaddr_in peer{};
                int         peerLen   = sizeof(peer);
                SOCKET      rawClient = accept(mListenSocket.get(), reinterpret_cast<sockaddr*>(&peer), &peerLen);
                if (rawClient == INVALID_SOCKET) {
                    int const err = WSAGetLastError();
                    if (err == WSAEWOULDBLOCK) {
                        retryAccept = false;
                        break;
                    }
                    if (err == WSAEMFILE || err == WSAENOBUFS) {
                        retryAccept        = true;
                        WSAEVENT    wakeEv = mWakeEvent.get();
                        DWORD const backoffWait =
                            WSAWaitForMultipleEvents(1, &wakeEv, FALSE, kAcceptErrorBackoffMs, FALSE);
                        if (mStopRequested.load(std::memory_order_acquire) || backoffWait == WAIT_OBJECT_0) return;
                        break;
                    }
                    retryAccept = false;
                    break;
                }

                retryAccept = false;

                UniqueSocket client(rawClient);
                (void)WSAEventSelect(client.get(), nullptr, 0);
                u_long blocking = 0;
                (void)ioctlsocket(client.get(), FIONBIO, &blocking);

                bool handle = false;
                {
                    std::lock_guard<std::mutex> lock(mClientMutex);
                    if (!mStopRequested.load(std::memory_order_acquire)) {
                        mActiveClient = client.get();
                        handle        = true;
                    }
                }
                if (handle) {
                    ActiveClientGuard activeGuard{mClientMutex, mActiveClient, client.get()};
                    handleClientConnection(client.get(), mMaxBodyBytes, mHandler, mStopRequested);
                    (void)shutdown(client.get(), SD_SEND);
                }
            }
        }
    }

    WinsockLease      mLease;
    UniqueWsaEvent    mListenEvent;
    UniqueWsaEvent    mWakeEvent;
    UniqueSocket      mListenSocket;
    int               mBoundPort    = 0;
    std::size_t       mMaxBodyBytes = 0;
    HttpHandler       mHandler;
    std::atomic<bool> mStopRequested{false};
    std::mutex        mClientMutex;
    SOCKET            mActiveClient = INVALID_SOCKET;
    std::mutex        mStopMutex;
    std::thread       mWorker;
};

} // namespace

std::string generateControlTokenHex(std::size_t randomBytes) {
    if (randomBytes == 0 || randomBytes > static_cast<std::size_t>(std::numeric_limits<ULONG>::max())) {
        return {};
    }

    std::vector<unsigned char> buf(randomBytes);
    NTSTATUS const             status =
        BCryptGenRandom(nullptr, buf.data(), static_cast<ULONG>(buf.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    if (!BCRYPT_SUCCESS(status)) {
        SecureZeroMemory(buf.data(), buf.size());
        return {};
    }

    static constexpr char kHexDigits[] = "0123456789abcdef";
    std::string           hex;
    hex.resize(buf.size() * 2);
    for (std::size_t i = 0; i < buf.size(); ++i) {
        hex[i * 2]     = kHexDigits[(buf[i] >> 4) & 0x0Fu];
        hex[i * 2 + 1] = kHexDigits[buf[i] & 0x0Fu];
    }
    SecureZeroMemory(buf.data(), buf.size());
    return hex;
}

bool writeControlEndpointFile(std::filesystem::path const& path, std::string_view content, std::string& outError) {
    outError.clear();
    if (path.empty()) {
        outError = "Control endpoint path is empty";
        return false;
    }

    std::filesystem::path const parent = path.parent_path();
    if (!parent.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(parent, ec);
        if (ec) {
            outError = "Failed to create control endpoint directory: " + ec.message();
            return false;
        }
    }

    UniqueLocalAlloc sdGuard;
    if (!createOwnerOnlySecurityDescriptor(sdGuard, outError)) {
        return false;
    }

    std::string const nonce = generateControlTokenHex(8);
    if (nonce.size() != 16) {
        outError = "Failed to generate random suffix for temp control endpoint file";
        return false;
    }
    std::wstring const          tmpName = path.filename().wstring() + L".tmp." + std::wstring(nonce.begin(), nonce.end());
    std::filesystem::path const tmpPath = parent / tmpName;

    SECURITY_ATTRIBUTES sa{};
    sa.nLength              = sizeof(sa);
    sa.lpSecurityDescriptor = sdGuard.value;
    sa.bInheritHandle       = FALSE;

    HANDLE rawFile = CreateFileW(
        tmpPath.c_str(),
        GENERIC_WRITE,
        0,
        &sa,
        CREATE_NEW,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
        nullptr
    );
    if (rawFile == INVALID_HANDLE_VALUE) {
        outError = formatWinError("CreateFileW failed for temp control endpoint file", GetLastError());
        return false;
    }

    bool        ok          = true;
    std::size_t bytesOffset = 0;
    while (bytesOffset < content.size()) {
        DWORD const chunk   = static_cast<DWORD>(std::min<std::size_t>(content.size() - bytesOffset, kFileWriteChunkSize));
        DWORD       written = 0;
        if (!WriteFile(rawFile, content.data() + bytesOffset, chunk, &written, nullptr) || written == 0) {
            outError = formatWinError("WriteFile failed for temp control endpoint file", GetLastError());
            ok       = false;
            break;
        }
        bytesOffset += written;
    }

    if (ok && !FlushFileBuffers(rawFile)) {
        outError = formatWinError("FlushFileBuffers failed for temp control endpoint file", GetLastError());
        ok       = false;
    }

    if (!CloseHandle(rawFile) && ok) {
        outError = formatWinError("CloseHandle failed for temp control endpoint file", GetLastError());
        ok       = false;
    }

    if (!ok) {
        DeleteFileW(tmpPath.c_str());
        return false;
    }

    if (!MoveFileExW(tmpPath.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        outError = formatWinError("MoveFileExW failed for control endpoint file", GetLastError());
        DeleteFileW(tmpPath.c_str());
        return false;
    }
    return true;
}

void removeControlEndpointFile(std::filesystem::path const& path) noexcept {
    if (path.empty()) return;
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

int currentProcessId() noexcept { return static_cast<int>(GetCurrentProcessId()); }

std::string currentPlatformName() noexcept { return "windows"; }

std::optional<std::string> getEnvVar(char const* name) {
    char*       raw = nullptr;
    std::size_t len = 0;
    if (_dupenv_s(&raw, &len, name) == 0 && raw != nullptr) {
        std::string value(raw);
        std::free(raw);
        return value;
    }
    if (raw != nullptr) {
        std::free(raw);
    }
    return std::nullopt;
}

std::unique_ptr<IControlHttpServer> startLoopbackHttpServer(
    int          preferredPort,
    std::size_t  maxBodyBytes,
    HttpHandler  handler,
    std::string& outError
) {
    outError.clear();
    if (!handler) {
        outError = "HTTP handler must not be empty";
        return nullptr;
    }

    WinsockLease lease;
    if (!lease.acquire(outError)) {
        return nullptr;
    }

    int    boundPort = 0;
    int    wsaError  = 0;
    SOCKET listenSock = INVALID_SOCKET;

    bool const usePreferred =
        preferredPort >= static_cast<int>(kMinPreferredPort) && preferredPort <= static_cast<int>(kMaxPreferredPort);
    if (usePreferred) {
        listenSock = tryBindLoopback(preferredPort, boundPort, wsaError);
        if (listenSock == INVALID_SOCKET && (wsaError == WSAEADDRINUSE || wsaError == WSAEACCES)) {
            listenSock = tryBindLoopback(0, boundPort, wsaError);
        }
    } else {
        listenSock = tryBindLoopback(0, boundPort, wsaError);
    }

    if (listenSock == INVALID_SOCKET || boundPort <= 0) {
        if (listenSock != INVALID_SOCKET) closesocket(listenSock);
        outError = formatWinError("Failed to bind loopback HTTP server on 127.0.0.1", static_cast<DWORD>(wsaError));
        return nullptr;
    }

    UniqueSocket   listenSockGuard(listenSock);
    UniqueWsaEvent listenEvent(WSACreateEvent());
    if (!listenEvent.valid()) {
        outError = formatWinError("WSACreateEvent failed for listen event", static_cast<DWORD>(WSAGetLastError()));
        return nullptr;
    }

    UniqueWsaEvent wakeEvent(WSACreateEvent());
    if (!wakeEvent.valid()) {
        outError = formatWinError("WSACreateEvent failed for wake event", static_cast<DWORD>(WSAGetLastError()));
        return nullptr;
    }

    if (WSAEventSelect(listenSockGuard.get(), listenEvent.get(), FD_ACCEPT | FD_CLOSE) == SOCKET_ERROR) {
        outError = formatWinError("WSAEventSelect failed for listen socket", static_cast<DWORD>(WSAGetLastError()));
        return nullptr;
    }

    try {
        return std::make_unique<WinControlHttpServer>(
            std::move(lease),
            std::move(listenEvent),
            std::move(wakeEvent),
            std::move(listenSockGuard),
            boundPort,
            maxBodyBytes,
            std::move(handler)
        );
    } catch (std::exception const& e) {
        outError = std::string("Failed to start loopback HTTP server thread: ") + e.what();
        return nullptr;
    }
}

} // namespace playback::control

#endif // defined(_WIN32)
