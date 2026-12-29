#pragma once

#include "playback/state/ControlContract.h"
#include "playback/state/ControlPlatformPort.h"
#include "playback/state/ControlSnapshot.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace playback::control {

// Security and untrusted-data helpers (pure C++20, exposed for unit tests).
void wipeString(std::string& value) noexcept;
[[nodiscard]] bool constantTimeEquals(std::string_view a, std::string_view b) noexcept;
[[nodiscard]] bool isAllowedHostHeader(std::string_view host, int boundPort) noexcept;
[[nodiscard]] bool isAllowedOriginHeader(std::string_view origin) noexcept;
[[nodiscard]] std::string sanitizeUntrustedText(std::string_view input, std::size_t maxBytes = 256);

// Thread-safe sliding-window rate limiter with its own leaf mutex.
class RateLimiter {
public:
    static constexpr std::size_t               kDefaultMaxRequests = 120;
    static constexpr std::chrono::milliseconds kDefaultWindow{1000};

    explicit RateLimiter(
        std::size_t               maxRequests = kDefaultMaxRequests,
        std::chrono::milliseconds window      = kDefaultWindow
    ) noexcept;

    [[nodiscard]] bool allow(std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now());
    void               reset();

private:
    std::size_t                                          mMaxRequests;
    std::chrono::milliseconds                            mWindow;
    std::mutex                                           mMutex;
    std::deque<std::chrono::steady_clock::time_point>    mTimestamps;
};

// Hexagonal port injected by ControlHost; zero coupling to EditorController/Replayer.
struct ControlRpcCallbacks {
    std::function<std::shared_ptr<playback::state::ControlSnapshot const>()>          readSnapshot;
    std::function<playback::state::CommandReceipt(playback::state::CommandEnvelope)>  dispatchCommand;
    std::function<std::optional<playback::state::CommandReceipt>(std::string_view)>   findReceipt;
    std::function<std::vector<playback::state::ControlAuditEntry>()>                  readAudit;
    std::function<void(playback::state::ControlAuditEntry)>                           appendAudit;
    std::function<std::string()>                                                      readUiTreeJson;
    std::function<bool()>                                                             isDebugEnabled;
    std::function<bool()>                                                             isStopping;
};

// Zero-socket, platform-agnostic HTTP/JSON-RPC 2.0 security validator and RPC router.
// Fail-closed: an empty bearerToken rejects every request with 401 AUTH_REQUIRED.
class ControlHttpRouter {
public:
    ControlHttpRouter(std::string bearerToken, int boundPort, ControlRpcCallbacks callbacks);
    ~ControlHttpRouter();

    [[nodiscard]] HttpResponse handle(HttpRequest const& req);

    [[nodiscard]] int  boundPort() const noexcept { return mBoundPort; }
    [[nodiscard]] bool hasToken() const noexcept { return !mBearerToken.empty(); }

private:
    std::string                mBearerToken;
    int                        mBoundPort = 0;
    ControlRpcCallbacks        mCallbacks;
    RateLimiter                mRateLimiter;
    std::atomic<std::uint64_t> mNextAuditSeq{1};
    std::atomic<std::int64_t>  mLastPreAuthAuditMs{std::numeric_limits<std::int64_t>::min()};
};

} // namespace playback::control
