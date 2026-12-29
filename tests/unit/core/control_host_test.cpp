#include "playback/state/ControlContract.h"
#include "playback/state/ControlHost.h"
#include "playback/state/ControlHttpCore.h"
#include "playback/state/ControlPlatformPort.h"
#include "playback/state/ControlSnapshot.h"

#include "testing/scoped_temp_dir.h"
#include "testing/test_framework.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace playback::control {
namespace {

namespace st   = playback::state;
using json     = nlohmann::json;
using TempDir  = playback::testing::ScopedTempDir;

constexpr int         kTestPort  = 25695;
constexpr char const* kTestToken = "0123456789abcdef0123456789abcdef0123456789abcdef";

std::string readTextFile(std::filesystem::path const& path) {
    std::ifstream ifs(path, std::ios::binary);
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

std::string findHeaderValue(
    std::vector<std::pair<std::string, std::string>> const& headers,
    std::string_view                                        name
) {
    for (auto const& [key, val] : headers) {
        if (key.size() != name.size()) continue;
        bool match = true;
        for (std::size_t i = 0; i < key.size(); ++i) {
            auto const lhs = static_cast<unsigned char>(key[i]);
            auto const rhs = static_cast<unsigned char>(name[i]);
            if (std::tolower(lhs) != std::tolower(rhs)) {
                match = false;
                break;
            }
        }
        if (match) return val;
    }
    return {};
}

bool hasHeader(
    std::vector<std::pair<std::string, std::string>> const& headers,
    std::string_view                                        name
) {
    return !findHeaderValue(headers, name).empty();
}

bool isLowerHexString(std::string_view value) {
    if (value.empty() || (value.size() % 2) != 0) return false;
    return std::all_of(value.begin(), value.end(), [](unsigned char ch) {
        return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
    });
}

bool jsonArrayContainsString(json const& arr, std::string_view target) {
    if (!arr.is_array()) return false;
    return std::any_of(arr.begin(), arr.end(), [target](json const& item) {
        return item.is_string() && item.get_ref<std::string const&>() == target;
    });
}

HttpRequest makeRpcRequest(
    std::string      body,
    std::string_view token  = kTestToken,
    std::string_view host   = "127.0.0.1:25695",
    std::string_view origin = {},
    std::string_view method = "POST",
    std::string_view target = "/rpc"
) {
    HttpRequest req;
    req.method = std::string(method);
    req.target = std::string(target);
    if (!host.empty()) {
        req.headers.emplace_back("host", std::string(host));
    }
    if (!origin.empty()) {
        req.headers.emplace_back("origin", std::string(origin));
    }
    if (!token.empty()) {
        req.headers.emplace_back("authorization", std::string("Bearer ") + std::string(token));
    }
    req.headers.emplace_back("content-type", "application/json");
    req.body = std::move(body);
    return req;
}

std::string makeJsonRpcBody(std::string_view method, json const& params = json::object(), int id = 1) {
    json payload = {
        {"jsonrpc", "2.0"},
        {"id", id},
        {"method", method},
        {"params", params},
    };
    return payload.dump();
}

std::shared_ptr<st::ControlSnapshot> makeSampleSnapshot() {
    auto snap               = std::make_shared<st::ControlSnapshot>();
    snap->revision          = 7;
    snap->pid               = 4242;
    snap->platform          = "test\nplat\x01";
    snap->capturedAt        = "2026-12-29T00:00:00Z";
    snap->replayActive      = true;
    snap->replayPaused      = false;
    snap->exportActive      = false;
    snap->recordingVisible  = false;
    snap->editor.replayVisible         = true;
    snap->editor.editorVisible         = true;
    snap->editor.currentTick           = 120;
    snap->editor.totalTicks            = 600;
    snap->editor.playbackSpeed         = 1.0f;
    snap->editor.activeReplayWorldName = "Bad\r\nWorld\tName\x07\x7F";
    snap->editor.undoLabel             = "Move\nCam\x02";
    snap->editor.redoLabel             = "Redo\tStep\x03";
    snap->telemetry.replaySettled      = true;
    snap->editor.replayPlayers.push_back(st::ReplayPlayerView{
        "uuid-\x04" "123",
        "Alice\r\n\tBob\x1F\x7F",
        true,
        true,
    });
    return snap;
}

struct RouterHarness {
    std::shared_ptr<st::ControlSnapshot> snap = makeSampleSnapshot();
    bool                                 debugEnabled = false;
    std::string                          uiTreeJson   = R"({"root":{"type":"window","name":"Editor"}})";
    std::vector<st::ControlAuditEntry>   audit;
    st::CommandReceipt                   nextReceipt{};
    std::optional<st::CommandReceipt>    storedReceipt;

    ControlRpcCallbacks makeCallbacks() {
        ControlRpcCallbacks cb;
        cb.readSnapshot = [this]() { return snap; };
        cb.dispatchCommand = [this](st::CommandEnvelope env) {
            st::CommandReceipt r = nextReceipt;
            if (r.request_id.empty()) r.request_id = env.request_id;
            if (r.idempotency_key.empty()) r.idempotency_key = env.idempotency_key;
            return r;
        };
        cb.findReceipt = [this](std::string_view reqId) -> std::optional<st::CommandReceipt> {
            if (storedReceipt && storedReceipt->request_id == reqId) {
                return storedReceipt;
            }
            return std::nullopt;
        };
        cb.readAudit   = [this]() { return audit; };
        cb.appendAudit = [this](st::ControlAuditEntry entry) { audit.push_back(std::move(entry)); };
        cb.readUiTreeJson = [this]() { return uiTreeJson; };
        cb.isDebugEnabled = [this]() { return debugEnabled; };
        return cb;
    }

    ControlHttpRouter makeRouter(std::string token = kTestToken, int port = kTestPort) {
        return ControlHttpRouter(std::move(token), port, makeCallbacks());
    }
};

// ---------------------------------------------------------------------------
// 1. SecurityHelpers
// ---------------------------------------------------------------------------

TEST(SecurityHelpers, ConstantTimeEquals) {
    EXPECT_TRUE(constantTimeEquals("abc", "abc"));
    EXPECT_FALSE(constantTimeEquals("abc", "abd"));
    EXPECT_FALSE(constantTimeEquals("abc", "ab"));
    EXPECT_FALSE(constantTimeEquals("ab", "abc"));
    EXPECT_TRUE(constantTimeEquals("", ""));
    EXPECT_FALSE(constantTimeEquals("", "a"));
}

TEST(SecurityHelpers, AllowedHostHeader) {
    EXPECT_TRUE(isAllowedHostHeader("127.0.0.1:25695", kTestPort));
    EXPECT_TRUE(isAllowedHostHeader("127.0.0.1", kTestPort));
    EXPECT_TRUE(isAllowedHostHeader("localhost:25695", kTestPort));
    EXPECT_TRUE(isAllowedHostHeader("LOCALHOST:25695", kTestPort));
    EXPECT_TRUE(isAllowedHostHeader("[::1]:25695", kTestPort));

    EXPECT_FALSE(isAllowedHostHeader("127.0.0.1:25696", kTestPort));
    EXPECT_FALSE(isAllowedHostHeader("localhost:1234", kTestPort));
    EXPECT_FALSE(isAllowedHostHeader("[::1]:1234", kTestPort));
    EXPECT_FALSE(isAllowedHostHeader("evil.com", kTestPort));
    EXPECT_FALSE(isAllowedHostHeader("evil.com:25695", kTestPort));
    EXPECT_FALSE(isAllowedHostHeader("", kTestPort));
    EXPECT_FALSE(isAllowedHostHeader("127.0.0.1:0", kTestPort));
    EXPECT_FALSE(isAllowedHostHeader("127.0.0.1:99999", kTestPort));
    EXPECT_FALSE(isAllowedHostHeader("user@127.0.0.1:25695", kTestPort));
}

TEST(SecurityHelpers, AllowedOriginHeader) {
    EXPECT_TRUE(isAllowedOriginHeader("http://127.0.0.1:3000"));
    EXPECT_TRUE(isAllowedOriginHeader("http://localhost"));
    EXPECT_TRUE(isAllowedOriginHeader("https://[::1]:8080"));

    EXPECT_FALSE(isAllowedOriginHeader("null"));
    EXPECT_FALSE(isAllowedOriginHeader("NULL"));
    EXPECT_FALSE(isAllowedOriginHeader("Null"));
    EXPECT_FALSE(isAllowedOriginHeader("http://evil.com"));
    EXPECT_FALSE(isAllowedOriginHeader("file:///"));
    EXPECT_FALSE(isAllowedOriginHeader(""));
    EXPECT_FALSE(isAllowedOriginHeader("javascript:alert(1)"));
}

TEST(SecurityHelpers, SanitizeUntrustedText) {
    std::string const raw = std::string("a\rb\nc\td") + '\x01' + '\x1F' + '\x7F' + "e";
    EXPECT_EQ(sanitizeUntrustedText(raw, 64), "a b c de");

    // Valid multi-byte UTF-8 sequences are preserved intact.
    std::string const utf8 = "caf\xC3\xA9 \xE4\xB8\xAD \xF0\x9F\x98\x80";
    EXPECT_EQ(sanitizeUntrustedText(utf8, 64), utf8);

    // Truncation must never split a 3-byte UTF-8 sequence ("中" = E4 B8 AD).
    std::string const cjk = "ab\xE4\xB8\xAD";
    EXPECT_EQ(sanitizeUntrustedText(cjk, 4), "ab");
    EXPECT_EQ(sanitizeUntrustedText(cjk, 5), cjk);

    // Invalid UTF-8 lead/continuation bytes are dropped.
    std::string const invalid = "ok\xFF\x80!";
    EXPECT_EQ(sanitizeUntrustedText(invalid, 64), "ok!");
}

// ---------------------------------------------------------------------------
// 2. ControlHostFailClosedAndLifecycle
// ---------------------------------------------------------------------------

TEST(ControlHostFailClosedAndLifecycle, DisabledConfigDoesNotBindOrWriteEndpoint) {
    TempDir               dir("ctrl_disabled");
    auto const            epPath = dir.child("control-endpoint.json");
    ControlHost           host(epPath, {}, {});
    st::ControlConfig     cfg{.enabled = false, .debugEnabled = false, .port = 0};
    std::string           err;

    EXPECT_TRUE(host.applyConfig(cfg, err));
    EXPECT_TRUE(err.empty());
    EXPECT_FALSE(host.isRunning());
    EXPECT_EQ(host.boundPort(), 0);
    EXPECT_FALSE(std::filesystem::exists(epPath));
    EXPECT_TRUE(host.status().maskedToken.empty());
}

TEST(ControlHostFailClosedAndLifecycle, EphemeralBindWritesEndpointMasksTokenAndCleansUp) {
    TempDir           dir("ctrl_lifecycle");
    auto const        epPath = dir.child("control-endpoint.json");
    ControlHost       host(epPath, {}, {});
    st::ControlConfig cfg{.enabled = true, .debugEnabled = false, .port = 0};
    std::string       err;

    ASSERT_TRUE(host.applyConfig(cfg, err)) << err;
    EXPECT_TRUE(host.isRunning());
    int const boundPort = host.boundPort();
    EXPECT_GT(boundPort, 0);
    EXPECT_LE(boundPort, 65535);
    ASSERT_TRUE(std::filesystem::exists(epPath));

    json const ep = json::parse(readTextFile(epPath), nullptr, false);
    ASSERT_FALSE(ep.is_discarded());
    EXPECT_EQ(ep.value("pid", -1), currentProcessId());
    EXPECT_EQ(ep.value("port", -1), boundPort);
    EXPECT_EQ(ep.value("schema_version", ""), std::string(st::kControlSchemaVersion));

    std::string const token = ep.value("token", "");
    EXPECT_GE(token.size(), 32u);
    EXPECT_TRUE(isLowerHexString(token));
    ASSERT_TRUE(ep.contains("scopes"));
    EXPECT_TRUE(jsonArrayContainsString(ep["scopes"], "read"));
    EXPECT_TRUE(jsonArrayContainsString(ep["scopes"], "edit"));
    EXPECT_TRUE(jsonArrayContainsString(ep["scopes"], "export"));
    EXPECT_FALSE(jsonArrayContainsString(ep["scopes"], "debug"));

    auto const stRunning = host.status();
    EXPECT_TRUE(stRunning.running);
    EXPECT_EQ(stRunning.port, boundPort);
    EXPECT_FALSE(stRunning.maskedToken.empty());
    EXPECT_NE(stRunning.maskedToken, token);
    EXPECT_NE(stRunning.maskedToken.find("****"), std::string::npos);

    auto const instructions = host.buildAiInstructions();
    EXPECT_EQ(instructions.find(token), std::string::npos);
    EXPECT_EQ(instructions.find("Python312"), std::string::npos);
    EXPECT_EQ(instructions.find("D:\\PythonVersions"), std::string::npos);

    host.stop();
    EXPECT_FALSE(host.isRunning());
    EXPECT_EQ(host.boundPort(), 0);
    EXPECT_FALSE(std::filesystem::exists(epPath));
    EXPECT_TRUE(host.status().maskedToken.empty());
}

TEST(ControlHostFailClosedAndLifecycle, AiInstructionsAndMcpCommandAvoidHardcodedPaths) {
    TempDir     dir("ctrl_mcp_cmd");
    auto const  epPath = std::filesystem::path("control-endpoint.json");
    ControlHost host(epPath, {}, {});

    auto const instructions = host.buildAiInstructions();
    EXPECT_EQ(instructions.find("D:\\"), std::string::npos);
    EXPECT_EQ(instructions.find("Python312"), std::string::npos);
    EXPECT_NE(instructions.find("py -3"), std::string::npos);
    EXPECT_NE(instructions.find("python3"), std::string::npos);

    auto const explicitScript = dir.child("custom mcp/server.py");
    host.setMcpScriptPath(explicitScript);
    auto const explicitCmd = host.buildMcpRegistrationCommand();
    auto const explicitU8  = explicitScript.u8string();
    std::string expectedEscaped = "\"";
    for (char ch : std::string_view(reinterpret_cast<char const*>(explicitU8.data()), explicitU8.size())) {
        if (ch == '"' || ch == '\\' || ch == '$' || ch == '`') expectedEscaped.push_back('\\');
        expectedEscaped.push_back(ch);
    }
    expectedEscaped.push_back('"');
    EXPECT_NE(explicitCmd.find(expectedEscaped), std::string::npos);
    EXPECT_NE(explicitCmd.find("--endpoint-file \"control-endpoint.json\""), std::string::npos);

    // Clear explicit script path and test fallback behavior from an isolated CWD.
    host.setMcpScriptPath({});
    struct ScopedCwd {
        std::filesystem::path previous;
        explicit ScopedCwd(std::filesystem::path const& target) {
            std::error_code ec;
            previous = std::filesystem::current_path(ec);
            if (!ec) std::filesystem::current_path(target, ec);
        }
        ~ScopedCwd() noexcept {
            if (!previous.empty()) {
                std::error_code ec;
                std::filesystem::current_path(previous, ec);
            }
        }
    };
    {
        ScopedCwd  guard(dir.path());
        auto const fallbackCmd    = host.buildMcpRegistrationCommand();
        auto const markerPos      = fallbackCmd.find(" --endpoint-file ");
        ASSERT_NE(markerPos, std::string::npos);
        auto const scriptSegment = fallbackCmd.substr(0, markerPos);
        EXPECT_NE(scriptSegment.find("<path-to-playback>/tools/playback_mcp/server.py"), std::string::npos);
        EXPECT_EQ(scriptSegment.find("D:\\"), std::string::npos);
        EXPECT_EQ(scriptSegment.find("Python312"), std::string::npos);
    }
}

TEST(ControlHostFailClosedAndLifecycle, UnwritableEndpointPathFailsCleanly) {
    TempDir    dir("ctrl_unwritable");
    auto const blockerFile = dir.child("not_a_dir");
    {
        std::ofstream ofs(blockerFile, std::ios::binary);
        ofs << "block";
    }
    auto const        badEpPath = blockerFile / "control-endpoint.json";
    ControlHost       host(badEpPath, {}, {});
    st::ControlConfig cfg{.enabled = true, .debugEnabled = false, .port = 0};
    std::string       err;

    EXPECT_FALSE(host.applyConfig(cfg, err));
    EXPECT_FALSE(err.empty());
    EXPECT_FALSE(host.isRunning());
    EXPECT_EQ(host.boundPort(), 0);
    EXPECT_TRUE(host.status().maskedToken.empty());
    EXPECT_FALSE(host.status().lastError.empty());
}

// ---------------------------------------------------------------------------
// 3. ControlHttpRouterDirect
// ---------------------------------------------------------------------------

TEST(ControlHttpRouterDirect, EmptyBearerTokenFailsClosed) {
    RouterHarness harness;
    auto          router = harness.makeRouter("");
    auto const    resp   = router.handle(makeRpcRequest(makeJsonRpcBody("rpc.discover")));
    EXPECT_EQ(resp.status, 401);
    json const body = json::parse(resp.body, nullptr, false);
    ASSERT_FALSE(body.is_discarded());
    EXPECT_EQ(body["error"]["data"]["code"], "AUTH_REQUIRED");
    EXPECT_EQ(findHeaderValue(resp.extraHeaders, "WWW-Authenticate"), "Bearer");
}

TEST(ControlHttpRouterDirect, HttpMethodAndPathGuards) {
    RouterHarness harness;
    auto          router = harness.makeRouter();

    auto const optionsResp = router.handle(makeRpcRequest("", kTestToken, "127.0.0.1:25695", "", "OPTIONS", "/rpc"));
    EXPECT_EQ(optionsResp.status, 405);
    EXPECT_EQ(findHeaderValue(optionsResp.extraHeaders, "Allow"), "POST");
    EXPECT_FALSE(hasHeader(optionsResp.extraHeaders, "Access-Control-Allow-Origin"));

    auto const getResp = router.handle(makeRpcRequest("", kTestToken, "127.0.0.1:25695", "", "GET", "/rpc"));
    EXPECT_EQ(getResp.status, 405);
    EXPECT_EQ(findHeaderValue(getResp.extraHeaders, "Allow"), "POST");

    auto const otherResp = router.handle(makeRpcRequest(makeJsonRpcBody("rpc.discover"), kTestToken, "127.0.0.1:25695", "", "POST", "/other"));
    EXPECT_EQ(otherResp.status, 404);
}

TEST(ControlHttpRouterDirect, HostOriginAuthAndBodySizeGuards) {
    RouterHarness harness;
    auto          router = harness.makeRouter();

    auto const badHost = router.handle(makeRpcRequest(makeJsonRpcBody("rpc.discover"), kTestToken, "evil.com:25695"));
    EXPECT_EQ(badHost.status, 403);
    EXPECT_EQ(json::parse(badHost.body)["error"]["data"]["code"], "HOST_FORBIDDEN");

    auto const nullOrigin = router.handle(makeRpcRequest(makeJsonRpcBody("rpc.discover"), kTestToken, "127.0.0.1:25695", "null"));
    EXPECT_EQ(nullOrigin.status, 403);
    EXPECT_EQ(json::parse(nullOrigin.body)["error"]["data"]["code"], "ORIGIN_FORBIDDEN");

    auto const noAuth = router.handle(makeRpcRequest(makeJsonRpcBody("rpc.discover"), ""));
    EXPECT_EQ(noAuth.status, 401);
    EXPECT_EQ(json::parse(noAuth.body)["error"]["data"]["code"], "AUTH_REQUIRED");

    auto const wrongAuth = router.handle(makeRpcRequest(makeJsonRpcBody("rpc.discover"), "wrong-token"));
    EXPECT_EQ(wrongAuth.status, 401);
    EXPECT_EQ(json::parse(wrongAuth.body)["error"]["data"]["code"], "AUTH_REQUIRED");

    std::string const huge(st::kMaxControlBodyBytes + 1, 'a');
    auto const        oversized = router.handle(makeRpcRequest(huge));
    EXPECT_EQ(oversized.status, 413);
    EXPECT_EQ(json::parse(oversized.body)["error"]["data"]["code"], "PAYLOAD_TOO_LARGE");
}

TEST(ControlHttpRouterDirect, JsonRpcProtocolErrors) {
    RouterHarness harness;
    auto          router = harness.makeRouter();

    auto const parseErr = router.handle(makeRpcRequest("{not-json"));
    EXPECT_EQ(parseErr.status, 400);
    EXPECT_EQ(json::parse(parseErr.body)["error"]["code"], -32700);

    auto const invalidReq = router.handle(makeRpcRequest(R"({"jsonrpc":"1.0","id":1,"method":"rpc.discover"})"));
    EXPECT_EQ(invalidReq.status, 400);
    EXPECT_EQ(json::parse(invalidReq.body)["error"]["code"], -32600);

    auto const unknownMethod = router.handle(makeRpcRequest(makeJsonRpcBody("does.not.exist")));
    EXPECT_EQ(unknownMethod.status, 404);
    EXPECT_EQ(json::parse(unknownMethod.body)["error"]["code"], -32601);
}

TEST(ControlHttpRouterDirect, DebugScopeGatesUiTreeAndAuditWithoutLeakingToken) {
    RouterHarness harness;
    harness.debugEnabled = false;
    auto router          = harness.makeRouter();

    auto const uiDenied = router.handle(makeRpcRequest(makeJsonRpcBody("control.ui_tree")));
    EXPECT_EQ(uiDenied.status, 403);
    EXPECT_EQ(json::parse(uiDenied.body)["error"]["data"]["code"], "SCOPE_DENIED");

    auto const auditDenied = router.handle(makeRpcRequest(makeJsonRpcBody("control.audit")));
    EXPECT_EQ(auditDenied.status, 403);
    EXPECT_EQ(json::parse(auditDenied.body)["error"]["data"]["code"], "SCOPE_DENIED");

    harness.debugEnabled = true;
    auto const uiAllowed = router.handle(makeRpcRequest(makeJsonRpcBody("control.ui_tree")));
    EXPECT_EQ(uiAllowed.status, 200);
    EXPECT_EQ(json::parse(uiAllowed.body)["result"]["root"]["name"], "Editor");

    auto const auditAllowed = router.handle(makeRpcRequest(makeJsonRpcBody("control.audit")));
    EXPECT_EQ(auditAllowed.status, 200);
    EXPECT_EQ(auditAllowed.body.find(kTestToken), std::string::npos);
    EXPECT_TRUE(json::parse(auditAllowed.body)["result"]["entries"].is_array());
}

TEST(ControlHttpRouterDirect, SnapshotAndSummaryAliasSanitizeUntrustedFields) {
    RouterHarness harness;
    auto          router = harness.makeRouter();

    auto const resp = router.handle(makeRpcRequest(makeJsonRpcBody("control.snapshot", {{"section", "summary"}})));
    ASSERT_EQ(resp.status, 200);
    json const res = json::parse(resp.body)["result"];
    EXPECT_EQ(res["replay"]["world_name"], "Bad  World Name");
    EXPECT_EQ(res["undo_label"], "Move Cam");
    EXPECT_EQ(res["redo_label"], "Redo Step");
    EXPECT_EQ(res["platform"], "test plat");

    for (std::string_view removedAlias : {"state.summary", "control.audit_recent"}) {
        auto const aliasResp = router.handle(makeRpcRequest(makeJsonRpcBody(removedAlias)));
        EXPECT_EQ(aliasResp.status, 404);
        json const err = json::parse(aliasResp.body)["error"];
        EXPECT_EQ(err["code"], -32601);
    }

    auto const playersResp = router.handle(makeRpcRequest(makeJsonRpcBody("control.snapshot", {{"section", "players"}})));
    ASSERT_EQ(playersResp.status, 200);
    json const players = json::parse(playersResp.body)["result"]["players"];
    ASSERT_EQ(players.size(), 1u);
    EXPECT_EQ(players[0]["name"], "Alice   Bob");
    EXPECT_EQ(players[0]["uuid"], "uuid-123");
}

TEST(ControlHttpRouterDirect, DiscoverAndKeyframeSchemasReflectCurrentContract) {
    RouterHarness harness;
    auto          router = harness.makeRouter();

    auto const discoverResp = router.handle(makeRpcRequest(makeJsonRpcBody("rpc.discover")));
    ASSERT_EQ(discoverResp.status, 200);
    json const methods = json::parse(discoverResp.body)["result"]["methods"];
    ASSERT_TRUE(methods.is_array());
    auto const hasMethod = [&methods](std::string_view name) {
        return std::any_of(methods.begin(), methods.end(), [name](json const& m) {
            return m.value("name", "") == name;
        });
    };
    for (std::string_view required : {
             "control.audit",
             "replay.list",
             "state.project",
             "state.entities",
             "edit.keyframe.upsert",
             "edit.track.set_keyframe",
         }) {
        EXPECT_TRUE(hasMethod(required)) << required;
    }
    EXPECT_FALSE(hasMethod("state.summary"));
    EXPECT_FALSE(hasMethod("control.audit_recent"));

    auto const describeProps = [&router](std::string_view typeId) -> json {
        auto const resp =
            router.handle(makeRpcRequest(makeJsonRpcBody("schema.describe_keyframe_type", {{"type_id", typeId}})));
        EXPECT_EQ(resp.status, 200) << typeId;
        return json::parse(resp.body)["result"]["json_schema"]["properties"];
    };

    json const timelapseProps = describeProps("timelapse");
    EXPECT_TRUE(timelapseProps.contains("output_ticks"));

    json const todProps = describeProps("time_of_day");
    EXPECT_EQ(todProps["ticks"]["maximum"], 240000);
    EXPECT_TRUE(todProps.contains("interpolation"));

    json const weatherEnum = describeProps("weather")["weather"]["enum"];
    EXPECT_TRUE(jsonArrayContainsString(weatherEnum, "overcast"));
    EXPECT_TRUE(jsonArrayContainsString(weatherEnum, "snow"));

    json const freezeProps = describeProps("freeze");
    EXPECT_EQ(freezeProps["duration_ticks"]["maximum"], 10);
}

TEST(ControlHttpRouterDirect, DispatchMapsConflictAndIdempotencyErrors) {
    struct Case {
        std::string_view code;
        int              expectedStatus;
        bool             expectedRetryable;
    };
    Case const cases[] = {
        {st::kRevisionConflict, 409, true},
        {st::kExportActive, 409, true},
        {st::kIdempotencyPayloadMismatch, 422, false},
        {st::kIdempotencyConflict, 409, true},
    };

    RouterHarness harness;
    auto          router = harness.makeRouter();

    for (auto const& c : cases) {
        harness.nextReceipt.status = st::CommandStatus::Rejected;
        harness.nextReceipt.error  = st::ControlError{
            std::string(c.code),
            "rejected by test",
            {},
            "retry",
        };
        auto const resp = router.handle(makeRpcRequest(makeJsonRpcBody("control.dispatch", {{"action", "toggle_pause"}})));
        EXPECT_EQ(resp.status, c.expectedStatus);
        json const data = json::parse(resp.body)["error"]["data"];
        EXPECT_EQ(data["code"], std::string(c.code));
        EXPECT_EQ(data["status"], c.expectedStatus);
        EXPECT_EQ(data["retryable"], c.expectedRetryable);
        EXPECT_FALSE(data["receipt"]["ok"].get<bool>());
    }
}

TEST(ControlHttpRouterDirect, WaitMatchesPromptlyAndTimesOutWithSnapshot) {
    RouterHarness harness;
    auto          router = harness.makeRouter();

    auto const matched = router.handle(
        makeRpcRequest(makeJsonRpcBody("control.wait", {{"min_revision", 7}, {"settled", true}, {"timeout_ms", 100}}))
    );
    ASSERT_EQ(matched.status, 200);
    json const matchRes = json::parse(matched.body)["result"];
    EXPECT_TRUE(matchRes["matched"].get<bool>());
    EXPECT_EQ(matchRes["snapshot"]["revision"], 7);

    auto const timedOut = router.handle(
        makeRpcRequest(makeJsonRpcBody("control.wait", {{"min_revision", 999}, {"timeout_ms", 15}, {"poll_ms", 5}}))
    );
    ASSERT_EQ(timedOut.status, 504);
    json const errData = json::parse(timedOut.body)["error"]["data"];
    EXPECT_EQ(errData["code"], "WAIT_TIMEOUT");
    EXPECT_TRUE(errData["retryable"].get<bool>());
    EXPECT_EQ(errData["snapshot"]["revision"], 7);
}

// ---------------------------------------------------------------------------
// 4. RealLoopbackServerLifecycle (pure cross-platform; no raw socket headers
//    allowed in tests/unit/ by scripts/check_arch.py)
// ---------------------------------------------------------------------------

TEST(RealLoopbackHttpRoundTrip, ControlHostBindsRealLoopbackEphemeralPortsAndReconfigures) {
    TempDir           dirA("ctrl_real_a");
    TempDir           dirB("ctrl_real_b");
    auto const        epA = dirA.child("control-endpoint.json");
    auto const        epB = dirB.child("control-endpoint.json");

    ControlHost       hostA(epA, {}, {});
    ControlHost       hostB(epB, {}, {});
    std::string       err;

    ASSERT_TRUE(hostA.applyConfig({.enabled = true, .debugEnabled = false, .port = 0}, err)) << err;
    ASSERT_TRUE(hostB.applyConfig({.enabled = true, .debugEnabled = true, .port = 0}, err)) << err;

    int const portA = hostA.boundPort();
    int const portB = hostB.boundPort();
    EXPECT_GT(portA, 0);
    EXPECT_GT(portB, 0);
    EXPECT_NE(portA, portB);

    json const epJsonA = json::parse(readTextFile(epA), nullptr, false);
    json const epJsonB = json::parse(readTextFile(epB), nullptr, false);
    ASSERT_FALSE(epJsonA.is_discarded());
    ASSERT_FALSE(epJsonB.is_discarded());
    EXPECT_NE(epJsonA.value("token", ""), epJsonB.value("token", ""));
    EXPECT_FALSE(jsonArrayContainsString(epJsonA["scopes"], "debug"));
    EXPECT_TRUE(jsonArrayContainsString(epJsonB["scopes"], "debug"));

    // Idempotent applyConfig preserves bound port and token.
    std::string const tokenABefore = epJsonA.value("token", "");
    ASSERT_TRUE(hostA.applyConfig({.enabled = true, .debugEnabled = false, .port = 0}, err)) << err;
    EXPECT_EQ(hostA.boundPort(), portA);
    EXPECT_EQ(json::parse(readTextFile(epA)).value("token", ""), tokenABefore);

    // Flipping debugEnabled restarts server and updates endpoint scopes.
    ASSERT_TRUE(hostA.applyConfig({.enabled = true, .debugEnabled = true, .port = 0}, err)) << err;
    EXPECT_TRUE(hostA.isRunning());
    EXPECT_TRUE(hostA.isDebugEnabled());
    EXPECT_TRUE(jsonArrayContainsString(json::parse(readTextFile(epA))["scopes"], "debug"));

    hostA.stop();
    hostA.stop();
    EXPECT_FALSE(std::filesystem::exists(epA));
    EXPECT_TRUE(hostB.isRunning());
    EXPECT_TRUE(std::filesystem::exists(epB));
}

TEST(RealLoopbackHttpRoundTrip, DirectRouterAcceptsDiscoverAndRejectsOriginNullAndBadAuth) {
    RouterHarness harness;
    auto          router = harness.makeRouter();

    auto const originNull = router.handle(makeRpcRequest(makeJsonRpcBody("rpc.discover"), kTestToken, "127.0.0.1:25695", "null"));
    EXPECT_EQ(originNull.status, 403);

    auto const badToken = router.handle(makeRpcRequest(makeJsonRpcBody("rpc.discover"), "invalid-token"));
    EXPECT_EQ(badToken.status, 401);

    auto const discover = router.handle(makeRpcRequest(makeJsonRpcBody("rpc.discover")));
    ASSERT_EQ(discover.status, 200);
    json const res = json::parse(discover.body)["result"];
    EXPECT_EQ(res["openrpc"], "1.3.2");
    EXPECT_EQ(res["schema_version"], std::string(st::kControlSchemaVersion));
    ASSERT_TRUE(res["methods"].is_array());
    bool hasDiscover = false;
    for (auto const& m : res["methods"]) {
        if (m.value("name", "") == "rpc.discover") hasDiscover = true;
    }
    EXPECT_TRUE(hasDiscover);
}

} // namespace
} // namespace playback::control
