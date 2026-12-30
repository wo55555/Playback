#include "playback/state/ControlPlatformPort.h"

#if defined(__ANDROID__) || defined(__linux__)

#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <unistd.h>

#if defined(__ANDROID_API__) && __ANDROID_API__ >= 28
#include <sys/random.h>
#endif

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
constexpr int         kPollTimeoutMs        = 50;
constexpr int         kAcceptErrorBackoffMs = 10;
constexpr long        kSocketTimeoutSec     = 2;
constexpr auto        kRequestDeadline      = std::chrono::seconds(3);
constexpr std::size_t kErrorDrainMaxBytes   = 64u * 1024u;
constexpr auto        kErrorDrainTimeout    = std::chrono::milliseconds(50);
constexpr std::size_t kSendChunkBytes       = 64u * 1024u;
constexpr int         kMinPreferredPort     = 1024;
constexpr int         kMaxPreferredPort     = 65535;
constexpr std::size_t kRecvChunkBytes       = 8192;

class UniqueFd {
public:
    UniqueFd() noexcept = default;
    explicit UniqueFd(int fd) noexcept : mFd(fd) {}
    UniqueFd(UniqueFd const&)            = delete;
    UniqueFd& operator=(UniqueFd const&) = delete;

    UniqueFd(UniqueFd&& other) noexcept : mFd(other.mFd) { other.mFd = -1; }

    UniqueFd& operator=(UniqueFd&& other) noexcept {
        if (this != &other) {
            reset();
            mFd       = other.mFd;
            other.mFd = -1;
        }
        return *this;
    }

    ~UniqueFd() { reset(); }

    int  get() const noexcept { return mFd; }
    bool valid() const noexcept { return mFd >= 0; }

    void reset(int newFd = -1) noexcept {
        if (mFd >= 0) ::close(mFd);
        mFd = newFd;
    }

private:
    int mFd = -1;
};

struct ActiveClientGuard {
    std::mutex& mutex;
    int&        slot;
    int         value;

    ~ActiveClientGuard() {
        std::lock_guard<std::mutex> lock(mutex);
        if (slot == value) slot = -1;
    }
};

std::string formatErrno(std::string_view prefix, int err) {
    return std::string(prefix) + " (errno " + std::to_string(err) + ": " + std::strerror(err) + ")";
}

void wipeBytes(unsigned char* data, std::size_t size) noexcept {
    volatile unsigned char* p = data;
    for (std::size_t i = 0; i < size; ++i) p[i] = 0;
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
        std::size_t const      comma = lower.find(',', pos);
        std::string_view const token =
            trimOws(std::string_view(lower).substr(pos, comma == std::string::npos ? std::string::npos : comma - pos));
        if (!token.empty() && token != "identity") return true;
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
    return false;
}

ssize_t readRandomChunk(unsigned char* dst, std::size_t remaining) noexcept {
#if defined(__ANDROID_API__) && __ANDROID_API__ >= 28
    return ::getrandom(dst, remaining, 0);
#elif defined(SYS_getrandom)
    return ::syscall(SYS_getrandom, dst, remaining, 0u);
#else
    (void)dst;
    (void)remaining;
    errno = ENOSYS;
    return -1;
#endif
}

bool fillRandomFromUrandom(unsigned char* dst, std::size_t size) noexcept {
    int const fd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;

    std::size_t offset = 0;
    bool        ok     = true;
    while (offset < size) {
        ssize_t const n = ::read(fd, dst + offset, size - offset);
        if (n < 0) {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
        if (n == 0) {
            ok = false;
            break;
        }
        offset += static_cast<std::size_t>(n);
    }

    ::close(fd);
    return ok;
}

bool sendAll(int fd, char const* data, std::size_t size, std::atomic<bool> const& stopRequested) noexcept {
    std::size_t sentTotal = 0;
    while (sentTotal < size) {
        if (stopRequested.load(std::memory_order_acquire)) return false;
        std::size_t const chunk = std::min<std::size_t>(size - sentTotal, kSendChunkBytes);
        ssize_t const     sent  = ::send(fd, data + sentTotal, chunk, MSG_NOSIGNAL);
        if (sent < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (sent == 0) return false;
        sentTotal += static_cast<std::size_t>(sent);
    }
    return true;
}

ssize_t recvInterruptSafe(int fd, char* dst, std::size_t size) noexcept {
    for (;;) {
        ssize_t const n = ::recv(fd, dst, size, 0);
        if (n < 0 && errno == EINTR) continue;
        return n;
    }
}

// Returns >0 bytes, 0 EOF, -1 socket error, -2 stop requested, -3 deadline exceeded.
ssize_t recvWithDeadline(
    int                                   fd,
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
            static_cast<int>(std::min<std::int64_t>(std::max<std::int64_t>(remMs, 1), kPollTimeoutMs));

        pollfd pfd{};
        pfd.fd     = fd;
        pfd.events = POLLIN;

        int const ready = ::poll(&pfd, 1, waitMs);
        if (stopRequested.load(std::memory_order_acquire)) return -2;
        if (ready < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (ready == 0) continue;
        if ((pfd.revents & POLLNVAL) != 0) return -1;
        if ((pfd.revents & (POLLIN | POLLHUP | POLLERR)) == 0) continue;

        ssize_t const n = recvInterruptSafe(fd, dst, size);
        if (stopRequested.load(std::memory_order_acquire)) return -2;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        return n;
    }
}

void drainClientBriefly(int fd, std::atomic<bool> const& stopRequested) noexcept {
    (void)::shutdown(fd, SHUT_WR);
    auto const  deadline = std::chrono::steady_clock::now() + kErrorDrainTimeout;
    std::size_t drained  = 0;
    char        buf[4096];

    while (!stopRequested.load(std::memory_order_acquire) && drained < kErrorDrainMaxBytes) {
        auto const now = std::chrono::steady_clock::now();
        if (now >= deadline) break;

        auto const remMs = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        int const  waitMs =
            static_cast<int>(std::min<std::int64_t>(std::max<std::int64_t>(remMs, 1), kPollTimeoutMs));

        pollfd pfd{};
        pfd.fd     = fd;
        pfd.events = POLLIN;

        int const ready = ::poll(&pfd, 1, waitMs);
        if (stopRequested.load(std::memory_order_acquire)) break;
        if (ready <= 0) break;
        if ((pfd.revents & POLLNVAL) != 0) break;
        if ((pfd.revents & (POLLIN | POLLHUP | POLLERR)) == 0) continue;

        std::size_t const toRead = std::min(sizeof(buf), kErrorDrainMaxBytes - drained);
        ssize_t const     n      = recvInterruptSafe(fd, buf, toRead);
        if (n <= 0) break;
        drained += static_cast<std::size_t>(n);
    }
}

void sendResponse(int fd, HttpResponse const& resp, std::atomic<bool> const& stopRequested) {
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

    if (!sendAll(fd, head.data(), head.size(), stopRequested)) return;
    if (!resp.body.empty()) {
        (void)sendAll(fd, resp.body.data(), resp.body.size(), stopRequested);
    }
}

void sendSimpleError(
    int                      fd,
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
    sendResponse(fd, resp, stopRequested);
}

void sendErrorAndDrain(
    int                      fd,
    int                      status,
    std::string_view         reason,
    std::string_view         body,
    std::atomic<bool> const& stopRequested
) {
    sendSimpleError(fd, status, reason, body, stopRequested);
    drainClientBriefly(fd, stopRequested);
}

void setClientTimeouts(int fd) noexcept {
    timeval tv{};
    tv.tv_sec  = kSocketTimeoutSec;
    tv.tv_usec = 0;
    (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

int tryBindLoopback(int port, int& outBoundPort, int& outErrno) noexcept {
    outBoundPort = 0;
    outErrno     = 0;

    int const fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, IPPROTO_TCP);
    if (fd < 0) {
        outErrno = errno;
        return -1;
    }

    int reuse = 1;
    (void)::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    sockaddr_in addr{};
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port        = htons(static_cast<uint16_t>(port));

    if (::bind(fd, reinterpret_cast<sockaddr const*>(&addr), sizeof(addr)) != 0) {
        outErrno = errno;
        ::close(fd);
        return -1;
    }

    if (::listen(fd, 16) != 0) {
        outErrno = errno;
        ::close(fd);
        return -1;
    }

    sockaddr_in bound{};
    socklen_t   boundLen = sizeof(bound);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&bound), &boundLen) != 0) {
        outErrno = errno;
        ::close(fd);
        return -1;
    }

    outBoundPort = static_cast<int>(ntohs(bound.sin_port));
    return fd;
}

void handleClientConnection(
    int                      client,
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
        ssize_t const n = recvWithDeadline(client, buf, sizeof(buf), deadline, stopRequested);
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
        std::size_t const bodyStart    = headerEnd + 4;
        std::size_t const alreadyBytes = raw.size() > bodyStart ? (raw.size() - bodyStart) : 0;
        std::size_t const initialCopy  = std::min(alreadyBytes, contentLength);
        req.body.reserve(contentLength);
        if (initialCopy > 0) req.body.append(raw.data() + bodyStart, initialCopy);

        while (req.body.size() < contentLength) {
            std::size_t const remaining = contentLength - req.body.size();
            std::size_t const toRead    = std::min(sizeof(buf), remaining);
            ssize_t const     n         = recvWithDeadline(client, buf, toRead, deadline, stopRequested);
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

class AndroidControlHttpServer final : public IControlHttpServer {
public:
    AndroidControlHttpServer(
        UniqueFd    listenFd,
        UniqueFd    wakeReadFd,
        UniqueFd    wakeWriteFd,
        int         boundPort,
        std::size_t maxBodyBytes,
        HttpHandler handler
    )
        : mListenFd(std::move(listenFd)),
          mWakeReadFd(std::move(wakeReadFd)),
          mWakeWriteFd(std::move(wakeWriteFd)),
          mBoundPort(boundPort),
          mMaxBodyBytes(maxBodyBytes),
          mHandler(std::move(handler)) {
        mWorker = std::thread([this]() { run(); });
    }

    ~AndroidControlHttpServer() override { stop(); }

    int boundPort() const noexcept override { return mBoundPort; }

    void stop() override {
        {
            std::lock_guard<std::mutex> lock(mClientMutex);
            mStopRequested.store(true, std::memory_order_release);
            if (mActiveClient >= 0) {
                (void)::shutdown(mActiveClient, SHUT_RDWR);
            }
        }
        std::lock_guard<std::mutex> lock(mStopMutex);
        if (mWakeWriteFd.valid()) {
            char const byte = 1;
            ssize_t    rc   = 0;
            do {
                rc = ::write(mWakeWriteFd.get(), &byte, 1);
            } while (rc < 0 && errno == EINTR);
        }
        if (mWorker.joinable()) mWorker.join();
        mListenFd.reset();
        mWakeReadFd.reset();
        mWakeWriteFd.reset();
    }

private:
    void run() {
        ::pthread_setname_np(::pthread_self(), "pb-control-http");

        while (!mStopRequested.load(std::memory_order_acquire)) {
            pollfd pfds[2]{};
            pfds[0].fd     = mListenFd.get();
            pfds[0].events = POLLIN;
            pfds[1].fd     = mWakeReadFd.get();
            pfds[1].events = POLLIN;

            int const ready = ::poll(pfds, 2, kPollTimeoutMs);
            if (mStopRequested.load(std::memory_order_acquire)) break;
            if (ready < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (ready == 0) continue;
            if ((pfds[1].revents & POLLIN) != 0) break;
            if ((pfds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) break;
            if ((pfds[0].revents & POLLIN) == 0) continue;

            sockaddr_in peer{};
            socklen_t   peerLen = sizeof(peer);
            int const   rawClient =
                ::accept4(mListenFd.get(), reinterpret_cast<sockaddr*>(&peer), &peerLen, SOCK_CLOEXEC);
            if (rawClient < 0) {
                if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
                if (errno == EMFILE || errno == ENFILE) {
                    pollfd wakePfd{};
                    wakePfd.fd     = mWakeReadFd.get();
                    wakePfd.events = POLLIN;
                    (void)::poll(&wakePfd, 1, kAcceptErrorBackoffMs);
                }
                continue;
            }

            UniqueFd client(rawClient);
            bool     handle = false;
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
                (void)::shutdown(client.get(), SHUT_WR);
            }
        }
    }

    UniqueFd          mListenFd;
    UniqueFd          mWakeReadFd;
    UniqueFd          mWakeWriteFd;
    int               mBoundPort    = 0;
    std::size_t       mMaxBodyBytes = 0;
    HttpHandler       mHandler;
    std::atomic<bool> mStopRequested{false};
    std::mutex        mClientMutex;
    int               mActiveClient = -1;
    std::mutex        mStopMutex;
    std::thread       mWorker;
};

} // namespace

std::string generateControlTokenHex(std::size_t randomBytes) {
    if (randomBytes == 0) return {};

    std::vector<unsigned char> buf(randomBytes);
    std::size_t                offset      = 0;
    bool                       useFallback = false;

    while (offset < buf.size()) {
        ssize_t const n = readRandomChunk(buf.data() + offset, buf.size() - offset);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == ENOSYS) {
                useFallback = true;
                break;
            }
            wipeBytes(buf.data(), buf.size());
            return {};
        }
        if (n == 0) {
            wipeBytes(buf.data(), buf.size());
            return {};
        }
        offset += static_cast<std::size_t>(n);
    }

    if (useFallback && !fillRandomFromUrandom(buf.data() + offset, buf.size() - offset)) {
        wipeBytes(buf.data(), buf.size());
        return {};
    }

    static constexpr char kHexDigits[] = "0123456789abcdef";
    std::string           hex;
    hex.resize(buf.size() * 2);
    for (std::size_t i = 0; i < buf.size(); ++i) {
        hex[i * 2]     = kHexDigits[(buf[i] >> 4) & 0x0Fu];
        hex[i * 2 + 1] = kHexDigits[buf[i] & 0x0Fu];
    }
    wipeBytes(buf.data(), buf.size());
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

    std::string const nonce = generateControlTokenHex(8);
    if (nonce.size() != 16) {
        outError = "Failed to generate random suffix for temp control endpoint file";
        return false;
    }
    std::string const           tmpName = path.filename().string() + ".tmp." + nonce;
    std::filesystem::path const tmpPath = parent / tmpName;

    int const fd = ::open(tmpPath.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
        outError = formatErrno("open failed for temp control endpoint file", errno);
        return false;
    }

    if (::fchmod(fd, 0600) != 0) {
        outError = formatErrno("fchmod(0600) failed for temp control endpoint file", errno);
        ::close(fd);
        ::unlink(tmpPath.c_str());
        return false;
    }

    bool        ok     = true;
    std::size_t offset = 0;
    while (offset < content.size()) {
        ssize_t const n = ::write(fd, content.data() + offset, content.size() - offset);
        if (n < 0) {
            if (errno == EINTR) continue;
            outError = formatErrno("write failed for temp control endpoint file", errno);
            ok       = false;
            break;
        }
        if (n == 0) {
            outError = "write returned 0 for temp control endpoint file";
            ok       = false;
            break;
        }
        offset += static_cast<std::size_t>(n);
    }

    if (ok && ::fsync(fd) != 0 && errno != EINVAL) {
        outError = formatErrno("fsync failed for temp control endpoint file", errno);
        ok       = false;
    }

    if (::close(fd) != 0 && ok) {
        outError = formatErrno("close failed for temp control endpoint file", errno);
        ok       = false;
    }

    if (!ok) {
        ::unlink(tmpPath.c_str());
        return false;
    }

    if (::rename(tmpPath.c_str(), path.c_str()) != 0) {
        outError = formatErrno("rename failed for control endpoint file", errno);
        ::unlink(tmpPath.c_str());
        return false;
    }
    return true;
}

void removeControlEndpointFile(std::filesystem::path const& path) noexcept {
    if (path.empty()) return;
    ::unlink(path.c_str());
}

int currentProcessId() noexcept { return static_cast<int>(::getpid()); }

std::string currentPlatformName() noexcept { return "android"; }

std::optional<std::string> getEnvVar(char const* name) {
    if (char const* raw = std::getenv(name); raw != nullptr) {
        return std::string(raw);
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

    int boundPort = 0;
    int bindErrno = 0;
    int listenFd  = -1;

    bool const usePreferred = preferredPort >= kMinPreferredPort && preferredPort <= kMaxPreferredPort;
    if (usePreferred) {
        listenFd = tryBindLoopback(preferredPort, boundPort, bindErrno);
        if (listenFd < 0 && bindErrno == EADDRINUSE) {
            listenFd = tryBindLoopback(0, boundPort, bindErrno);
        }
    } else {
        listenFd = tryBindLoopback(0, boundPort, bindErrno);
    }

    if (listenFd < 0 || boundPort <= 0) {
        if (listenFd >= 0) ::close(listenFd);
        outError = formatErrno("Failed to bind loopback HTTP server on 127.0.0.1", bindErrno);
        return nullptr;
    }

    UniqueFd listenSockGuard(listenFd);

    int wakePipe[2]{-1, -1};
    if (::pipe2(wakePipe, O_NONBLOCK | O_CLOEXEC) != 0) {
        int const pipeErrno = errno;
        outError            = formatErrno("pipe2 failed for loopback HTTP server wake channel", pipeErrno);
        return nullptr;
    }

    UniqueFd wakeReadGuard(wakePipe[0]);
    UniqueFd wakeWriteGuard(wakePipe[1]);

    try {
        return std::make_unique<AndroidControlHttpServer>(
            std::move(listenSockGuard),
            std::move(wakeReadGuard),
            std::move(wakeWriteGuard),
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

#endif // defined(__ANDROID__) || defined(__linux__)
