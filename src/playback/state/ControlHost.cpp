#include "playback/state/ControlHost.h"

#include "playback/state/ControlHttpCore.h"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <ratio>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace playback::control {
struct ControlHost::RouterSlot {
    std::mutex                         mutex;
    std::shared_ptr<ControlHttpRouter> router;
    bool                               shuttingDown = false;
};

namespace {

using json = nlohmann::json;
namespace st = playback::state;

constexpr std::size_t               kTokenRandomBytes  = 24;
constexpr std::chrono::milliseconds kCommandPollBudget{1500};
constexpr std::chrono::milliseconds kCommandPollStep{10};

std::string escapeDoubleQuotedArg(std::string_view value) {
    std::string out;
    out.reserve(value.size() + 2);
    out.push_back('"');
    for (char ch : value) {
        auto const byte = static_cast<unsigned char>(ch);
        if (byte < 0x20u || byte == 0x7Fu) {
            continue;
        }
        if (ch == '"' || ch == '\\' || ch == '$' || ch == '`') {
            out.push_back('\\');
        }
        out.push_back(ch);
    }
    out.push_back('"');
    return out;
}

std::string maskToken(std::string_view token) {
    if (token.empty()) return {};
    if (token.size() < 12) return "****";
    std::string masked;
    masked.reserve(12);
    masked.append(token.substr(0, 4));
    masked.append("****");
    masked.append(token.substr(token.size() - 4));
    return masked;
}

std::vector<std::string> buildScopes(bool debugEnabled) {
    std::vector<std::string> scopes{"read", "edit", "export"};
    if (debugEnabled) {
        scopes.emplace_back("debug");
    }
    return scopes;
}

std::string formatUtcIso8601(std::chrono::system_clock::time_point tp) {
    using namespace std::chrono;
    using Days          = duration<std::int64_t, std::ratio<86400>>;
    auto const secs     = floor<seconds>(tp);
    auto const dayPoint = floor<Days>(secs);
    auto const tod      = secs - dayPoint;

    // Howard Hinnant civil-from-days algorithm (portable across MSVC and Android NDK).
    auto const z   = static_cast<std::int64_t>(dayPoint.time_since_epoch().count()) + 719468;
    auto const era = (z >= 0 ? z : z - 146096) / 146097;
    auto const doe = static_cast<std::uint64_t>(z - era * 146097);
    auto const yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    auto       y   = static_cast<std::int64_t>(yoe) + era * 400;
    auto const doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    auto const mp  = (5 * doy + 2) / 153;
    auto const d   = doy - (153 * mp + 2) / 5 + 1;
    auto const m   = mp < 10 ? mp + 3 : mp - 9;
    y += (m <= 2) ? 1 : 0;

    auto const hh = duration_cast<hours>(tod).count();
    auto const mm = duration_cast<minutes>(tod - hours(hh)).count();
    auto const ss = duration_cast<seconds>(tod - hours(hh) - minutes(mm)).count();

    char buf[32]{};
    std::snprintf(
        buf,
        sizeof(buf),
        "%04lld-%02llu-%02lluT%02lld:%02lld:%02lldZ",
        static_cast<long long>(y),
        static_cast<unsigned long long>(m),
        static_cast<unsigned long long>(d),
        static_cast<long long>(hh),
        static_cast<long long>(mm),
        static_cast<long long>(ss)
    );
    return std::string(buf);
}

std::string serializeEndpointInfo(st::ControlEndpointInfo const& info) {
    json payload = {
        {"pid", info.pid},
        {"port", info.port},
        {"token", info.token},
        {"schema_version", info.schemaVersion},
        {"scopes", info.scopes},
        {"transport", info.transport},
        {"updated_at", info.updatedAt},
    };
    struct TokenWiper {
        std::string* token = nullptr;
        ~TokenWiper() noexcept {
            if (token) {
                wipeString(*token);
            }
        }
    } tokenWiper{};
    if (auto it = payload.find("token"); it != payload.end() && it->is_string()) {
        tokenWiper.token = &it->get_ref<std::string&>();
    }
    std::string dumped = payload.dump(2);
    dumped.push_back('\n');
    return dumped;
}

std::string pathToUtf8(std::filesystem::path const& path) {
    auto const u8 = path.u8string();
    return std::string(reinterpret_cast<char const*>(u8.data()), u8.size());
}

std::string buildLoopbackAddress(int port) {
    if (port <= 0) return {};
    return std::string("http://127.0.0.1:") + std::to_string(port) + "/rpc";
}

st::CommandReceipt makeErrorReceipt(
    std::string      requestId,
    std::string      idempotencyKey,
    std::string_view code,
    std::string      reason,
    std::string      nextAction
) {
    st::CommandReceipt receipt;
    receipt.request_id      = std::move(requestId);
    receipt.idempotency_key = std::move(idempotencyKey);
    receipt.status          = st::CommandStatus::Rejected;
    receipt.error           = st::ControlError{
                  std::string(code),
                  std::move(reason),
                  {},
                  std::move(nextAction),
    };
    return receipt;
}

HttpResponse makeNotReadyResponse(char const* message) {
    json const payload = {
        {"jsonrpc", "2.0"},
        {"id", nullptr},
        {"error",
         {
             {"code", -32007},
             {"message", message},
             {"data",
              {
                  {"type", "urn:playback:error:NOT_READY"},
                  {"title", "Not Ready"},
                  {"status", 409},
                  {"detail", message},
                  {"instance", ""},
                  {"code", "NOT_READY"},
                  {"reason", message},
                  {"valid_options", json::array({"control.snapshot"})},
                  {"next_action", "control.snapshot"},
                  {"hint", "control.snapshot"},
                  {"retryable", true},
              }},
         }},
    };
    HttpResponse resp;
    resp.status      = 409;
    resp.reason      = "Conflict";
    resp.contentType = "application/json; charset=utf-8";
    resp.body        = payload.dump(-1, ' ', false, json::error_handler_t::replace);
    return resp;
}

} // namespace

ControlHost::ControlHost(
    std::filesystem::path endpointFilePath,
    SubmitCommandFn       submitCommand,
    FindReceiptFn         findReceipt,
    ReadUiTreeFn          readUiTreeJson
)
    : mEndpointFilePath(std::move(endpointFilePath)),
      mSubmitCommand(std::move(submitCommand)),
      mFindReceipt(std::move(findReceipt)),
      mUiTreeReader(std::move(readUiTreeJson)) {}

ControlHost::~ControlHost() { stop(); }

bool ControlHost::applyConfig(st::ControlConfig const& cfg, std::string& outError) {
    outError.clear();

    if (!cfg.enabled) {
        stop();
        setLastError({});
        return true;
    }

    if (cfg.port < 0 || cfg.port > 65535) {
        outError = "Control port must be 0 (ephemeral) or in range 1..65535.";
        setLastError(outError);
        return false;
    }

    std::lock_guard lifecycleLock(mLifecycleMutex);

    if (mRunning.load(std::memory_order_acquire)) {
        bool const sameDebug = (mDebugEnabled.load(std::memory_order_acquire) == cfg.debugEnabled);
        int        prevCfg   = 0;
        {
            std::lock_guard statusLock(mStatusMutex);
            prevCfg = mConfiguredPort;
        }
        int const  curBound = mBoundPort.load(std::memory_order_acquire);
        bool const samePort = (cfg.port == prevCfg) || (cfg.port > 0 && cfg.port == curBound);
        if (samePort && sameDebug) {
            std::lock_guard statusLock(mStatusMutex);
            mScopes = buildScopes(cfg.debugEnabled);
            mLastError.clear();
            return true;
        }
    }

    stopLocked();

    std::string token = generateControlTokenHex(kTokenRandomBytes);
    if (token.empty()) {
        outError = "Failed to generate CSPRNG control token.";
        setLastError(outError);
        return false;
    }

    auto const scopes   = buildScopes(cfg.debugEnabled);
    auto       stopFlag = std::make_shared<std::atomic<bool>>(false);
    auto       slot     = std::make_shared<RouterSlot>();

    HttpHandler handler = [slot](HttpRequest const& req) -> HttpResponse {
        std::shared_ptr<ControlHttpRouter> router;
        bool                               shuttingDown = false;
        {
            std::lock_guard lock(slot->mutex);
            router       = slot->router;
            shuttingDown = slot->shuttingDown;
        }
        if (!router) {
            return makeNotReadyResponse(
                shuttingDown ? "Control host is shutting down." : "Control host is starting."
            );
        }
        return router->handle(req);
    };

    std::string                         startError;
    std::unique_ptr<IControlHttpServer> server =
        startLoopbackHttpServer(cfg.port, st::kMaxControlBodyBytes, std::move(handler), startError);
    if (!server) {
        wipeString(token);
        outError = startError.empty() ? "Failed to start loopback control HTTP server." : std::move(startError);
        setLastError(outError);
        return false;
    }

    int const boundPort = server->boundPort();
    if (boundPort <= 0 || boundPort > 65535) {
        server->stop();
        server.reset();
        wipeString(token);
        outError = "Control HTTP server reported an invalid bound port.";
        setLastError(outError);
        return false;
    }

    ControlRpcCallbacks callbacks;
    callbacks.readSnapshot = [this]() -> std::shared_ptr<st::ControlSnapshot const> {
        std::lock_guard lock(mSnapshotMutex);
        return mSnapshot;
    };
    callbacks.dispatchCommand = [this, stopFlag](st::CommandEnvelope env) -> st::CommandReceipt {
        if (stopFlag->load(std::memory_order_acquire)) {
            return makeErrorReceipt(
                env.request_id,
                env.idempotency_key,
                st::kNotReady,
                "Control host is shutting down.",
                "Restart the control host and retry."
            );
        }
        if (!mSubmitCommand) {
            return makeErrorReceipt(
                env.request_id,
                env.idempotency_key,
                st::kUnsupportedCapability,
                "Command submission callback is not configured.",
                "Ensure control command dispatch is initialized."
            );
        }

        std::string const reqId   = env.request_id;
        std::string const idemKey = env.idempotency_key;
        mSubmitCommand(std::move(env));

        if (!reqId.empty() && mFindReceipt) {
            if (auto found = mFindReceipt(reqId)) {
                return *found;
            }
            auto const deadline = std::chrono::steady_clock::now() + kCommandPollBudget;
            while (std::chrono::steady_clock::now() < deadline) {
                if (stopFlag->load(std::memory_order_acquire)) {
                    return makeErrorReceipt(
                        reqId,
                        idemKey,
                        st::kNotReady,
                        "Control host is shutting down.",
                        "Restart the control host and retry."
                    );
                }
                std::this_thread::sleep_for(kCommandPollStep);
                if (auto found = mFindReceipt(reqId)) {
                    return *found;
                }
            }
        }

        st::CommandReceipt accepted;
        accepted.request_id      = reqId;
        accepted.idempotency_key = idemKey;
        accepted.status          = st::CommandStatus::Accepted;
        return accepted;
    };
    callbacks.findReceipt = [this](std::string_view reqId) -> std::optional<st::CommandReceipt> {
        if (!mFindReceipt) return std::nullopt;
        return mFindReceipt(reqId);
    };
    callbacks.readAudit = [this]() -> std::vector<st::ControlAuditEntry> {
        std::lock_guard lock(mAuditMutex);
        return std::vector<st::ControlAuditEntry>(mAuditEntries.begin(), mAuditEntries.end());
    };
    callbacks.appendAudit = [this](st::ControlAuditEntry entry) {
        std::lock_guard lock(mAuditMutex);
        while (mAuditEntries.size() >= st::kMaxAuditEntries) {
            mAuditEntries.pop_front();
        }
        mAuditEntries.push_back(std::move(entry));
    };
    callbacks.readUiTreeJson = [this]() -> std::string {
        if (!mDebugEnabled.load(std::memory_order_acquire)) {
            return {};
        }
        ReadUiTreeFn reader;
        {
            std::lock_guard lock(mUiTreeMutex);
            reader = mUiTreeReader;
        }
        return reader ? reader() : std::string{};
    };
    callbacks.isDebugEnabled = [this]() -> bool { return mDebugEnabled.load(std::memory_order_acquire); };
    callbacks.isStopping     = [stopFlag]() noexcept -> bool { return stopFlag->load(std::memory_order_acquire); };

    // Install router with the actual OS-assigned bound port before exposing the endpoint file.
    mDebugEnabled.store(cfg.debugEnabled, std::memory_order_release);
    auto router = std::make_shared<ControlHttpRouter>(token, boundPort, std::move(callbacks));
    {
        std::lock_guard lock(slot->mutex);
        slot->router = std::move(router);
    }

    st::ControlEndpointInfo endpointInfo;
    endpointInfo.pid           = currentProcessId();
    endpointInfo.port          = boundPort;
    endpointInfo.token         = token;
    endpointInfo.schemaVersion = std::string(st::kControlSchemaVersion);
    endpointInfo.scopes        = scopes;
    endpointInfo.transport     = "http-jsonrpc";
    endpointInfo.updatedAt     = formatUtcIso8601(std::chrono::system_clock::now());

    std::string endpointJson = serializeEndpointInfo(endpointInfo);
    wipeString(endpointInfo.token);

    std::string writeError;
    bool const  wrote = writeControlEndpointFile(mEndpointFilePath, endpointJson, writeError);
    wipeString(endpointJson);
    if (!wrote) {
        stopFlag->store(true, std::memory_order_release);
        mDebugEnabled.store(false, std::memory_order_release);
        {
            std::lock_guard lock(slot->mutex);
            slot->router.reset();
        }
        server->stop();
        server.reset();
        removeControlEndpointFile(mEndpointFilePath);
        wipeString(token);
        outError = writeError.empty() ? "Failed to write control endpoint file." : std::move(writeError);
        setLastError(outError);
        return false;
    }

    mServer           = std::move(server);
    mActiveRouterSlot = std::move(slot);
    mActiveStopFlag   = std::move(stopFlag);
    {
        std::lock_guard statusLock(mStatusMutex);
        mConfiguredPort = cfg.port;
        mToken          = std::move(token);
        mScopes         = scopes;
        mLastError.clear();
    }
    mBoundPort.store(boundPort, std::memory_order_release);
    mRunning.store(true, std::memory_order_release);
    return true;
}

void ControlHost::stop() noexcept {
    try {
        std::lock_guard lifecycleLock(mLifecycleMutex);
        stopLocked();
    } catch (...) {
        mRunning.store(false, std::memory_order_release);
        mBoundPort.store(0, std::memory_order_release);
        mDebugEnabled.store(false, std::memory_order_release);
    }
}

void ControlHost::stopLocked() noexcept {
    try {
        mRunning.store(false, std::memory_order_release);
        if (mActiveStopFlag) {
            mActiveStopFlag->store(true, std::memory_order_release);
        }

        // Clear active router FIRST so no new request enters router->handle and bearer token is wiped.
        std::shared_ptr<RouterSlot> slot = std::move(mActiveRouterSlot);
        if (slot) {
            std::lock_guard lock(slot->mutex);
            slot->shuttingDown = true;
            slot->router.reset();
        }

        // Stop HTTP server so no listener or worker remains active.
        std::unique_ptr<IControlHttpServer> server = std::move(mServer);
        if (server) {
            server->stop();
            server.reset();
        }
        slot.reset();
        mActiveStopFlag.reset();

        // Remove endpoint discovery file after socket shutdown.
        removeControlEndpointFile(mEndpointFilePath);

        // Clear in-memory token and runtime state.
        mBoundPort.store(0, std::memory_order_release);
        mDebugEnabled.store(false, std::memory_order_release);
        {
            std::lock_guard statusLock(mStatusMutex);
            mConfiguredPort = 0;
            wipeString(mToken);
            mScopes.clear();
        }
    } catch (...) {
        mRunning.store(false, std::memory_order_release);
        mBoundPort.store(0, std::memory_order_release);
        mDebugEnabled.store(false, std::memory_order_release);
    }
}

void ControlHost::setLastError(std::string error) {
    std::lock_guard statusLock(mStatusMutex);
    mLastError = std::move(error);
}

bool ControlHost::isRunning() const noexcept { return mRunning.load(std::memory_order_acquire); }

int ControlHost::boundPort() const noexcept { return mBoundPort.load(std::memory_order_acquire); }

bool ControlHost::isDebugEnabled() const noexcept { return mDebugEnabled.load(std::memory_order_acquire); }

void ControlHost::publishSnapshot(std::shared_ptr<st::ControlSnapshot const> snapshot) {
    std::lock_guard lock(mSnapshotMutex);
    mSnapshot = std::move(snapshot);
}

void ControlHost::setUiTreeReader(ReadUiTreeFn reader) {
    std::lock_guard lock(mUiTreeMutex);
    mUiTreeReader = std::move(reader);
}

void ControlHost::setMcpScriptPath(std::filesystem::path path) {
    std::lock_guard statusLock(mStatusMutex);
    mMcpScriptPath = std::move(path);
}

ControlHost::Status ControlHost::status() const {
    Status result;
    result.running      = mRunning.load(std::memory_order_acquire);
    result.debugEnabled = mDebugEnabled.load(std::memory_order_acquire);
    result.port         = mBoundPort.load(std::memory_order_acquire);
    if (result.running) {
        result.address = buildLoopbackAddress(result.port);
    }
    std::lock_guard statusLock(mStatusMutex);
    if (result.running) {
        result.maskedToken = maskToken(mToken);
    }
    result.lastError = mLastError;
    return result;
}

std::string ControlHost::buildAiInstructions() const {
    auto const st       = status();
    auto const epPath   = pathToUtf8(mEndpointFilePath);
    std::string scopesText;
    {
        std::lock_guard statusLock(mStatusMutex);
        for (std::size_t i = 0; i < mScopes.size(); ++i) {
            if (i > 0) scopesText.append(", ");
            scopesText.append(mScopes[i]);
        }
    }
    if (scopesText.empty()) {
        scopesText = st.debugEnabled ? "read, edit, export, debug" : "read, edit, export";
    }

    std::ostringstream oss;
    oss << "Playback Local Control API (HTTP JSON-RPC 2.0, loopback only)\n";
    oss << "- Schema version: " << st::kControlSchemaVersion << "\n";
    oss << "- Status: " << (st.running ? "running" : "stopped") << "\n";
    if (st.running) {
        oss << "- Endpoint URL: " << st.address << "\n";
    }
    oss << "- Endpoint file: " << epPath << "\n";
    oss << "- Scopes: " << scopesText << "\n";
    oss << "- Auth: read `token` from the endpoint file and send header `Authorization: Bearer <token>`.\n";
    oss << "- Start with `rpc.discover` or `control.snapshot` (POST /rpc, Content-Type: application/json).\n";
    oss << "- MCP Python note: prefer `py -3` (or `python3`) instead of the Windows Store `python` stub.\n";
    if (st.debugEnabled) {
        oss << "- Debug scope is enabled (`control.ui_tree`, `control.audit`).\n";
    }
    return oss.str();
}

std::string ControlHost::buildMcpRegistrationCommand() const {
    auto const epPath  = pathToUtf8(mEndpointFilePath);
    auto const escaped = escapeDoubleQuotedArg(epPath);

    std::filesystem::path configuredScript;
    {
        std::lock_guard statusLock(mStatusMutex);
        configuredScript = mMcpScriptPath;
    }

    std::string scriptArg;
    if (!configuredScript.empty()) {
        scriptArg = escapeDoubleQuotedArg(pathToUtf8(configuredScript));
    } else {
        std::filesystem::path const relativeScript{"tools/playback_mcp/server.py"};
        std::error_code             ec;
        if (std::filesystem::exists(relativeScript, ec) && !ec) {
            auto const resolved = std::filesystem::absolute(relativeScript, ec);
            if (!ec && !resolved.empty()) {
                scriptArg = escapeDoubleQuotedArg(pathToUtf8(resolved));
            }
        }
        if (scriptArg.empty()) {
            scriptArg = "<path-to-playback>/tools/playback_mcp/server.py";
        }
    }

    std::ostringstream oss;
    oss << "claude mcp add playback-control -- py -3 " << scriptArg << " --endpoint-file " << escaped;
    return oss.str();
}

} // namespace playback::control
