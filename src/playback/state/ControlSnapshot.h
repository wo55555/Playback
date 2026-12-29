#pragma once

#include "playback/core/replay/WorldDriver.h"
#include "playback/state/EditorState.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace playback::state {

inline constexpr std::string_view kControlSchemaVersion = "1.0.0";
inline constexpr int              kDefaultControlPort   = 25695;
inline constexpr std::size_t      kMaxControlBodyBytes  = 256u * 1024u;
inline constexpr std::size_t      kMaxAuditEntries      = 128u;

struct ControlConfig {
    bool enabled      = false;
    bool debugEnabled = false;
    int  port         = kDefaultControlPort;
};

struct ControlEndpointInfo {
    int                      pid  = 0;
    int                      port = 0;
    std::string              token;
    std::string              schemaVersion{kControlSchemaVersion};
    std::vector<std::string> scopes;
    std::string              transport = "http-jsonrpc";
    std::string              updatedAt;
};

struct ControlAuditEntry {
    std::uint64_t seq = 0;
    std::string   timestamp;
    std::string   method;
    std::string   scope;
    std::string   requestId;
    std::string   status;
    std::string   errorCode;
};

struct ControlSnapshot {
    std::uint64_t                      revision         = 0;
    std::uint64_t                      frameSeq         = 0;
    std::uint64_t                      seekGeneration   = 0;
    int                                pid              = 0;
    std::string                        platform;
    std::string                        loadPhase        = "idle";
    std::string                        cameraMode       = "free";
    bool                               replayActive     = false;
    bool                               replayPaused     = false;
    bool                               exportActive     = false;
    bool                               editorVisible    = false;
    bool                               browserVisible   = false;
    bool                               recordingVisible = false;
    EditorState                        editor;
    core::replay::WorldDriverTelemetry telemetry{};
    std::vector<std::string>           scopes;
    std::string                        capturedAt;
};

} // namespace playback::state
