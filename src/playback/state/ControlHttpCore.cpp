#include "playback/state/ControlHttpCore.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <limits>
#include <ratio>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace playback::control {
namespace {

using json = nlohmann::json;

namespace st = playback::state;

constexpr std::size_t kMaxRequestIdBytes      = 64;
constexpr std::size_t kMaxMethodBytes         = 64;
constexpr std::size_t kMaxIdempotencyKeyBytes = 128;
constexpr int         kDefaultWaitTimeoutMs   = 5000;
constexpr int         kMaxWaitTimeoutMs       = 15000;
constexpr int         kDefaultWaitPollMs      = 25;
constexpr int         kMinWaitPollMs          = 5;
constexpr int         kMaxWaitPollMs          = 500;

constexpr char toLowerAscii(char ch) noexcept {
    return (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch + ('a' - 'A')) : ch;
}

constexpr bool isAsciiDigit(char ch) noexcept { return ch >= '0' && ch <= '9'; }

constexpr bool isOws(char ch) noexcept { return ch == ' ' || ch == '\t'; }

std::string_view trimOws(std::string_view value) noexcept {
    while (!value.empty() && isOws(value.front())) value.remove_prefix(1);
    while (!value.empty() && isOws(value.back())) value.remove_suffix(1);
    return value;
}

bool equalsIgnoreCaseAscii(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (toLowerAscii(a[i]) != toLowerAscii(b[i])) return false;
    }
    return true;
}

bool startsWithIgnoreCaseAscii(std::string_view value, std::string_view prefix) noexcept {
    if (value.size() < prefix.size()) return false;
    return equalsIgnoreCaseAscii(value.substr(0, prefix.size()), prefix);
}

bool parsePort(std::string_view text, int& outPort) noexcept {
    if (text.empty() || text.size() > 5) return false;
    int value = 0;
    for (char ch : text) {
        if (!isAsciiDigit(ch)) return false;
        value = value * 10 + (ch - '0');
    }
    if (value < 1 || value > 65535) return false;
    outPort = value;
    return true;
}

bool isAllowedLoopbackAuthority(std::string_view authority, int expectedPort, bool enforcePortMatch) noexcept {
    if (authority.empty()) return false;
    for (unsigned char ch : authority) {
        if (ch <= 0x20 || ch == 0x7F || ch == '/' || ch == '?' || ch == '#' || ch == '@' || ch == '\\') {
            return false;
        }
    }

    std::string_view portPart;
    if (authority.front() == '[') {
        constexpr std::string_view kIpv6Loopback = "[::1]";
        if (!authority.starts_with(kIpv6Loopback)) return false;
        auto const rest = authority.substr(kIpv6Loopback.size());
        if (!rest.empty()) {
            if (rest.front() != ':') return false;
            portPart = rest.substr(1);
            if (portPart.empty()) return false;
        }
    } else {
        auto const colonPos = authority.find(':');
        auto const hostPart = colonPos == std::string_view::npos ? authority : authority.substr(0, colonPos);
        if (hostPart != "127.0.0.1" && !equalsIgnoreCaseAscii(hostPart, "localhost")) {
            return false;
        }
        if (colonPos != std::string_view::npos) {
            portPart = authority.substr(colonPos + 1);
            if (portPart.empty() || portPart.find(':') != std::string_view::npos) return false;
        }
    }

    if (!portPart.empty()) {
        int parsedPort = 0;
        if (!parsePort(portPart, parsedPort)) return false;
        if (enforcePortMatch && expectedPort > 0 && parsedPort != expectedPort) return false;
    }
    return true;
}

// Decodes the length of a valid UTF-8 sequence starting at input[pos], or 0 if invalid.
std::size_t validUtf8SequenceLength(std::string_view input, std::size_t pos) noexcept {
    auto const remaining = input.size() - pos;
    if (remaining == 0) return 0;

    auto const b0 = static_cast<unsigned char>(input[pos]);
    if (b0 < 0x80) return 1;

    if ((b0 & 0xE0) == 0xC0) {
        if (remaining < 2) return 0;
        auto const b1 = static_cast<unsigned char>(input[pos + 1]);
        if ((b1 & 0xC0) != 0x80) return 0;
        std::uint32_t const cp = ((b0 & 0x1Fu) << 6) | (b1 & 0x3Fu);
        return cp >= 0x80u ? 2 : 0;
    }

    if ((b0 & 0xF0) == 0xE0) {
        if (remaining < 3) return 0;
        auto const b1 = static_cast<unsigned char>(input[pos + 1]);
        auto const b2 = static_cast<unsigned char>(input[pos + 2]);
        if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80) return 0;
        std::uint32_t const cp = ((b0 & 0x0Fu) << 12) | ((b1 & 0x3Fu) << 6) | (b2 & 0x3Fu);
        if (cp < 0x800u || (cp >= 0xD800u && cp <= 0xDFFFu)) return 0;
        return 3;
    }

    if ((b0 & 0xF8) == 0xF0) {
        if (remaining < 4) return 0;
        auto const b1 = static_cast<unsigned char>(input[pos + 1]);
        auto const b2 = static_cast<unsigned char>(input[pos + 2]);
        auto const b3 = static_cast<unsigned char>(input[pos + 3]);
        if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80 || (b3 & 0xC0) != 0x80) return 0;
        std::uint32_t const cp = ((b0 & 0x07u) << 18) | ((b1 & 0x3Fu) << 12) | ((b2 & 0x3Fu) << 6) | (b3 & 0x3Fu);
        if (cp < 0x10000u || cp > 0x10FFFFu) return 0;
        return 4;
    }

    return 0;
}

std::string formatUtcIso8601(std::chrono::system_clock::time_point tp) {
    using namespace std::chrono;
    using Days          = duration<std::int64_t, std::ratio<86400>>;
    auto const secs     = floor<seconds>(tp);
    auto const dayPoint = floor<Days>(secs);
    auto const tod      = secs - dayPoint;

    // Howard Hinnant civil-from-days algorithm (portable, zero CRT/POSIX calls).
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

std::vector<std::string_view> findHeaders(
    std::vector<std::pair<std::string, std::string>> const& headers,
    std::string_view                                        lowerName
) {
    std::vector<std::string_view> values;
    for (auto const& [name, val] : headers) {
        if (equalsIgnoreCaseAscii(name, lowerName)) {
            values.push_back(val);
        }
    }
    return values;
}

std::string_view stripQueryAndFragment(std::string_view target) noexcept {
    auto const q = target.find('?');
    if (q != std::string_view::npos) target = target.substr(0, q);
    auto const h = target.find('#');
    if (h != std::string_view::npos) target = target.substr(0, h);
    return target;
}

std::string_view httpReasonPhrase(int status) noexcept {
    switch (status) {
    case 200: return "OK";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 409: return "Conflict";
    case 413: return "Payload Too Large";
    case 422: return "Unprocessable Entity";
    case 429: return "Too Many Requests";
    case 500: return "Internal Server Error";
    case 501: return "Not Implemented";
    case 504: return "Gateway Timeout";
    default:  return "Error";
    }
}

int jsonRpcCodeForError(std::string_view code) noexcept {
    if (code == st::kAuthRequired) return -32001;
    if (code == st::kOriginForbidden) return -32002;
    if (code == st::kHostForbidden) return -32003;
    if (code == st::kScopeDenied) return -32004;
    if (code == st::kInvalidParams) return -32602;
    if (code == st::kRevisionConflict) return -32005;
    if (code == st::kExportActive) return -32006;
    if (code == st::kNotReady) return -32007;
    if (code == st::kUnsupportedCapability) return -32008;
    if (code == st::kRateLimited) return -32009;
    if (code == st::kPayloadTooLarge) return -32010;
    if (code == st::kWaitTimeout) return -32011;
    if (code == st::kIdempotencyPayloadMismatch) return -32012;
    if (code == st::kIdempotencyConflict) return -32013;
    return -32603;
}

std::string dumpJsonSafe(json const& value) {
    return value.dump(-1, ' ', false, json::error_handler_t::replace);
}

HttpResponse makeJsonResponse(
    int                                              status,
    json const&                                      payload,
    std::vector<std::pair<std::string, std::string>> extraHeaders = {}
) {
    HttpResponse resp;
    resp.status       = status;
    resp.reason       = std::string(httpReasonPhrase(status));
    resp.contentType  = "application/json; charset=utf-8";
    resp.body         = dumpJsonSafe(payload);
    resp.extraHeaders = std::move(extraHeaders);
    return resp;
}

HttpResponse makeResultResponse(json const& id, json const& result) {
    json payload = {
        {"jsonrpc", "2.0"},
        {"id", id},
        {"result", result},
    };
    return makeJsonResponse(200, payload);
}

std::string_view problemTitleForCode(std::string_view code) noexcept {
    if (code == st::kAuthRequired) return "Unauthorized";
    if (code == st::kOriginForbidden) return "Origin Forbidden";
    if (code == st::kHostForbidden) return "Host Forbidden";
    if (code == st::kScopeDenied) return "Scope Denied";
    if (code == st::kInvalidParams) return "Invalid Request";
    if (code == st::kRevisionConflict) return "Revision Conflict";
    if (code == st::kExportActive) return "Export Active";
    if (code == st::kNotReady) return "Not Ready";
    if (code == st::kUnsupportedCapability) return "Unsupported Capability";
    if (code == st::kRateLimited) return "Rate Limited";
    if (code == st::kPayloadTooLarge) return "Payload Too Large";
    if (code == st::kWaitTimeout) return "Wait Timeout";
    if (code == st::kIdempotencyPayloadMismatch) return "Idempotency Payload Mismatch";
    if (code == st::kIdempotencyConflict) return "Idempotency Conflict";
    return "Internal Error";
}

json makeProblemData(
    std::string_view                code,
    int                             httpStatus,
    std::string_view                requestId,
    std::string_view                reason,
    std::vector<std::string> const& validOptions,
    std::string_view                nextAction
) {
    auto const hint       = nextAction.empty() ? std::string("Inspect error code and adjust the request.")
                                               : sanitizeUntrustedText(nextAction, 256);
    auto const safeReason = sanitizeUntrustedText(reason, 512);
    json       opts       = json::array();
    for (auto const& opt : validOptions) {
        opts.push_back(sanitizeUntrustedText(opt, 128));
    }
    return json{
        {"type", std::string("urn:playback:error:") + std::string(code)},
        {"title", std::string(problemTitleForCode(code))},
        {"status", httpStatus},
        {"detail", safeReason},
        {"instance", sanitizeUntrustedText(requestId, kMaxRequestIdBytes)},
        {"retryable", st::controlErrorRetryable(code)},
        {"hint", hint},
        {"code", std::string(code)},
        {"reason", safeReason},
        {"valid_options", std::move(opts)},
        {"next_action", hint},
    };
}

HttpResponse makeErrorResponse(
    json const&                                      id,
    int                                              httpStatus,
    int                                              rpcCode,
    std::string_view                                 code,
    std::string_view                                 requestId,
    std::string_view                                 reason,
    std::vector<std::string> const&                  validOptions = {},
    std::string_view                                 nextAction   = {},
    json const*                                      extraData    = nullptr,
    std::vector<std::pair<std::string, std::string>> extraHeaders = {}
) {
    auto data = makeProblemData(code, httpStatus, requestId, reason, validOptions, nextAction);
    if (extraData && extraData->is_object()) {
        for (auto it = extraData->begin(); it != extraData->end(); ++it) {
            if (!data.contains(it.key())) {
                data[it.key()] = it.value();
            }
        }
    }
    json payload = {
        {"jsonrpc", "2.0"},
        {"id", id},
        {"error",
         {
             {"code", rpcCode},
             {"message", sanitizeUntrustedText(reason, 512)},
             {"data", std::move(data)},
         }},
    };
    return makeJsonResponse(httpStatus, payload, std::move(extraHeaders));
}

HttpResponse makeControlErrorResponse(
    json const&                                      id,
    std::string_view                                 code,
    std::string_view                                 requestId,
    std::string_view                                 reason,
    std::vector<std::string> const&                  validOptions = {},
    std::string_view                                 nextAction   = {},
    json const*                                      extraData    = nullptr,
    std::vector<std::pair<std::string, std::string>> extraHeaders = {}
) {
    return makeErrorResponse(
        id,
        st::controlErrorHttpStatus(code),
        jsonRpcCodeForError(code),
        code,
        requestId,
        reason,
        validOptions,
        nextAction,
        extraData,
        std::move(extraHeaders)
    );
}

std::string_view exportStateToString(exporting::ExportState state) noexcept {
    switch (state) {
    case exporting::ExportState::Idle:       return "idle";
    case exporting::ExportState::Preparing:  return "preparing";
    case exporting::ExportState::Running:    return "running";
    case exporting::ExportState::Paused:     return "paused";
    case exporting::ExportState::Finalizing: return "finalizing";
    case exporting::ExportState::Cancelling: return "cancelling";
    case exporting::ExportState::Completed:  return "completed";
    case exporting::ExportState::Cancelled:  return "cancelled";
    case exporting::ExportState::Faulted:    return "faulted";
    default:                                 return "unknown";
    }
}

std::string_view exportErrorToString(exporting::ExportError error) noexcept {
    switch (error) {
    case exporting::ExportError::None:                  return "none";
    case exporting::ExportError::InvalidSettings:       return "invalid_settings";
    case exporting::ExportError::InvalidTimeline:       return "invalid_timeline";
    case exporting::ExportError::InvalidOutputPath:     return "invalid_output_path";
    case exporting::ExportError::OutputExists:          return "output_exists";
    case exporting::ExportError::DirectoryCreateFailed: return "directory_create_failed";
    case exporting::ExportError::WriterUnavailable:     return "writer_unavailable";
    case exporting::ExportError::ReplayUnavailable:     return "replay_unavailable";
    case exporting::ExportError::CaptureUnavailable:    return "capture_unavailable";
    case exporting::ExportError::CaptureFailed:         return "capture_failed";
    case exporting::ExportError::InvalidFrame:          return "invalid_frame";
    case exporting::ExportError::FrameOutOfOrder:       return "frame_out_of_order";
    case exporting::ExportError::FrameCountMismatch:    return "frame_count_mismatch";
    case exporting::ExportError::WriteFailed:           return "write_failed";
    case exporting::ExportError::Cancelled:             return "cancelled";
    default:                                            return "unknown";
    }
}

std::string_view exportFormatToString(exporting::ExportFormat format) noexcept {
    switch (format) {
    case exporting::ExportFormat::Mp4Video:    return "mp4_video";
    case exporting::ExportFormat::PngSequence: return "png_sequence";
    default:                                   return "unknown";
    }
}

std::string_view commandStatusToString(st::CommandStatus status) noexcept {
    switch (status) {
    case st::CommandStatus::Accepted: return "accepted";
    case st::CommandStatus::Executed: return "executed";
    case st::CommandStatus::Rejected: return "rejected";
    default:                          return "unknown";
    }
}

json buildScopesJson(st::ControlSnapshot const* snap, bool debugEnabled) {
    json scopes = json::array();
    if (snap && !snap->scopes.empty()) {
        for (auto const& s : snap->scopes) {
            scopes.push_back(sanitizeUntrustedText(s, 32));
        }
    } else {
        scopes.push_back("read");
        scopes.push_back("edit");
        scopes.push_back("export");
        if (debugEnabled) scopes.push_back("debug");
    }
    return scopes;
}

json buildCapabilitiesJson(st::ControlSnapshot const& snap) {
    auto const& caps = snap.editor.capabilities;
    return json{
        {"camera_editing", caps.cameraEditing},
        {"video_editing", caps.videoEditing},
        {"video_export", caps.videoExport},
        {"ffmpeg_video_export", caps.ffmpegVideoExport},
    };
}

json buildCameraJson(st::ControlSnapshot const& snap) {
    json out = {
        {"active_camera_id", sanitizeUntrustedText(snap.editor.activeCameraId, 128)},
        {"following_recorded_player", snap.editor.followingRecordedPlayer},
        {"follow_third_person", snap.editor.followThirdPerson},
        {"preview_free_view", snap.editor.previewFreeView},
        {"timeline_preview_active", snap.editor.timelinePreviewActive},
    };
    if (snap.editor.sampledCameraState.has_value()) {
        auto const& c        = *snap.editor.sampledCameraState;
        out["sampled_state"] = {
            {"x", c.x},
            {"y", c.y},
            {"z", c.z},
            {"yaw", c.yaw},
            {"pitch", c.pitch},
            {"roll", c.roll},
            {"fov", c.fov},
        };
    }
    json cameras = json::array();
    if (snap.editor.project) {
        for (auto const& cam : snap.editor.project->cameras) {
            cameras.push_back({
                {"id", sanitizeUntrustedText(cam.id, 128)},
                {"name", sanitizeUntrustedText(cam.name, 128)},
                {"enabled", cam.enabled},
                {"locked", cam.locked},
                {"keyframe_count", cam.keysByTick.size()},
                {"clip_count", cam.clips.size()},
                {"has_shake", cam.shake.has_value()},
            });
        }
    }
    out["tracks"] = std::move(cameras);
    return out;
}

json buildExportJson(st::ControlSnapshot const& snap) {
    auto const& ex = snap.editor.exportStatus;
    return json{
        {"active", snap.exportActive},
        {"state", exportStateToString(ex.state)},
        {"error", exportErrorToString(ex.error)},
        {"format", exportFormatToString(ex.format)},
        {"message", sanitizeUntrustedText(ex.message, 256)},
        {"submitted_frames", ex.submittedFrames},
        {"written_frames", ex.writtenFrames},
        {"total_frames", ex.totalFrames},
        {"batch_index", ex.batchIndex},
        {"batch_total", ex.batchTotal},
        {"batch_label", sanitizeUntrustedText(ex.batchLabel, 128)},
        {"requested_start_tick", ex.requestedStartTick},
        {"requested_end_tick", ex.requestedEndTick},
        {"effective_start_tick", ex.effectiveStartTick},
        {"effective_end_tick", ex.effectiveEndTick},
        {"output_bytes", ex.outputBytes},
        {"elapsed_seconds", ex.elapsedSeconds},
        {"output_width", ex.outputWidth},
        {"output_height", ex.outputHeight},
        {"fps_num", ex.outputFrameRate.numerator},
        {"fps_den", ex.outputFrameRate.denominator},
    };
}

json buildTelemetryJson(st::ControlSnapshot const& snap) {
    auto const& t = snap.telemetry;
    return json{
        {"current_tick", t.currentTick},
        {"total_ticks", t.totalTicks},
        {"playback_speed", t.playbackSpeed},
        {"paused", t.paused},
        {"bulk_seek_mode", t.bulkSeekMode},
        {"in_snapshot", t.inSnapshot},
        {"seek_drain_active", t.seekDrainActive},
        {"seek_target_tick", t.seekTargetTick},
        {"session_failed", t.sessionFailed},
        {"waiting_for_screen_close", t.waitingForScreenClose},
        {"settled", t.replaySettled},
        {"chunk_injection_holds_replay", t.chunkInjectionHoldsReplay},
        {"dropped_packets", t.droppedPackets},
        {"dropped_frames", t.droppedFrames},
        {"dropped_blocks", t.droppedBlocks},
        {"dropped_items", t.droppedItems},
        {"pending_persistent_ops", t.pendingPersistentOps},
        {"deferred_overrides", t.deferredOverrides},
        {"block_override_retries", t.blockOverrideRetries},
        {"block_override_failed", t.blockOverrideFailed},
        {"block_override_exhausted", t.blockOverrideExhausted},
        {"pending_chunk_packets", t.pendingChunkPackets},
        {"pending_chunk_columns", t.pendingChunkColumns},
        {"dirty_chunk_columns", t.dirtyChunkColumns},
        {"has_active_screen_preview", t.hasActiveScreenPreview},
        {"screen_preview_ticks", t.screenPreviewTicks},
        {"screen_preview_tried_open_tick", t.screenPreviewTriedOpenTick},
        {"screen_preview_close_wait_ticks", t.screenPreviewCloseWaitTicks},
        {"recorded_screen_count", t.recordedScreenCount},
    };
}

json buildPlayersJson(st::ControlSnapshot const& snap) {
    json players = json::array();
    for (auto const& p : snap.editor.replayPlayers) {
        players.push_back({
            {"uuid", sanitizeUntrustedText(p.uuid, 64)},
            {"name", sanitizeUntrustedText(p.name, 128)},
            {"recorder", p.recorder},
            {"present", p.present},
        });
    }
    return json{
        {"players", std::move(players)},
        {"entity_count", snap.editor.replayEntities.size()},
    };
}

json buildEditorJson(st::ControlSnapshot const& snap) {
    auto const& ed = snap.editor;
    return json{
        {"replay_visible", ed.replayVisible},
        {"editor_visible", ed.editorVisible},
        {"hud_visible", ed.hudVisible},
        {"editor_ui_hidden", ed.editorUiHidden},
        {"paused", ed.paused},
        {"seek_pending", ed.seekPending},
        {"playback_speed", ed.playbackSpeed},
        {"current_tick", ed.currentTick},
        {"total_ticks", ed.totalTicks},
        {"following_recorded_player", ed.followingRecordedPlayer},
        {"follow_third_person", ed.followThirdPerson},
        {"subject_choice", sanitizeUntrustedText(ed.replaySubjectChoice, 128)},
        {"subject_label", sanitizeUntrustedText(ed.replaySubjectLabel, 128)},
        {"active_camera_id", sanitizeUntrustedText(ed.activeCameraId, 128)},
        {"world_name", sanitizeUntrustedText(ed.activeReplayWorldName, 128)},
        {"recorded_game_version", sanitizeUntrustedText(ed.recordedGameVersion, 64)},
        {"can_undo", ed.canUndo},
        {"can_redo", ed.canRedo},
        {"undo_count", ed.undoCount},
        {"redo_count", ed.redoCount},
        {"undo_label", sanitizeUntrustedText(ed.undoLabel, 128)},
        {"redo_label", sanitizeUntrustedText(ed.redoLabel, 128)},
        {"dirty", ed.persistence.dirty},
        {"project_file", sanitizeUntrustedText(ed.persistence.projectFile, 256)},
        {"project_error", sanitizeUntrustedText(ed.persistence.error, 256)},
        {"browser_visible", ed.browser.visible},
        {"browser_busy", ed.browser.busy()},
        {"browser_error", sanitizeUntrustedText(ed.browser.error, 256)},
        {"capabilities", buildCapabilitiesJson(snap)},
    };
}

json buildSnapshotSummaryJson(st::ControlSnapshot const& snap, bool debugEnabled) {
    auto const& ed = snap.editor;
    return json{
        {"schema_version", std::string(st::kControlSchemaVersion)},
        {"revision", snap.revision},
        {"pid", snap.pid},
        {"platform", sanitizeUntrustedText(snap.platform, 32)},
        {"captured_at", sanitizeUntrustedText(snap.capturedAt, 64)},
        {"scopes", buildScopesJson(&snap, debugEnabled)},
        {"replay",
         {
             {"active", snap.replayActive},
             {"visible", ed.replayVisible},
             {"paused", snap.replayPaused},
             {"seek_pending", ed.seekPending},
             {"settled", snap.telemetry.replaySettled},
             {"current_tick", ed.currentTick},
             {"total_ticks", ed.totalTicks},
             {"playback_speed", ed.playbackSpeed},
             {"world_name", sanitizeUntrustedText(ed.activeReplayWorldName, 128)},
         }},
        {"export",
         {
             {"active", snap.exportActive},
             {"state", exportStateToString(ed.exportStatus.state)},
             {"error", exportErrorToString(ed.exportStatus.error)},
             {"written_frames", ed.exportStatus.writtenFrames},
             {"total_frames", ed.exportStatus.totalFrames},
         }},
        {"recording",
         {
             {"visible", snap.recordingVisible},
         }},
        {"camera",
         {
             {"active_camera_id", sanitizeUntrustedText(ed.activeCameraId, 128)},
             {"following_recorded_player", ed.followingRecordedPlayer},
             {"follow_third_person", ed.followThirdPerson},
             {"preview_free_view", ed.previewFreeView},
         }},
        {"player_count", ed.replayPlayers.size()},
        {"editor_visible", ed.editorVisible},
        {"editor_ui_hidden", ed.editorUiHidden},
        {"can_undo", ed.canUndo},
        {"can_redo", ed.canRedo},
        {"undo_label", sanitizeUntrustedText(ed.undoLabel, 128)},
        {"redo_label", sanitizeUntrustedText(ed.redoLabel, 128)},
        {"dirty", ed.persistence.dirty},
    };
}

json buildReceiptJson(st::CommandReceipt const& receipt) {
    bool const ok = receipt.status != st::CommandStatus::Rejected && !receipt.error.has_value();
    return json{
        {"request_id", sanitizeUntrustedText(receipt.request_id, kMaxRequestIdBytes)},
        {"idempotency_key", sanitizeUntrustedText(receipt.idempotency_key, kMaxIdempotencyKeyBytes)},
        {"status", commandStatusToString(receipt.status)},
        {"ok", ok},
        {"applied", receipt.status == st::CommandStatus::Executed},
        {"revision", receipt.revision},
    };
}

bool getOptionalString(json const& params, char const* key, std::string& out, std::string& outErr) {
    auto const it = params.find(key);
    if (it == params.end() || it->is_null()) return true;
    if (!it->is_string()) {
        outErr = std::string("Field '") + key + "' must be a string.";
        return false;
    }
    out = it->get<std::string>();
    return true;
}

bool getOptionalBool(json const& params, char const* key, std::optional<bool>& out, std::string& outErr) {
    auto const it = params.find(key);
    if (it == params.end() || it->is_null()) return true;
    if (!it->is_boolean()) {
        outErr = std::string("Field '") + key + "' must be a boolean.";
        return false;
    }
    out = it->get<bool>();
    return true;
}

bool getOptionalU64(json const& params, char const* key, std::optional<std::uint64_t>& out, std::string& outErr) {
    auto const it = params.find(key);
    if (it == params.end() || it->is_null()) return true;
    if (it->is_number_unsigned()) {
        out = it->get<std::uint64_t>();
        return true;
    }
    if (it->is_number_integer()) {
        auto const v = it->get<std::int64_t>();
        if (v < 0) {
            outErr = std::string("Field '") + key + "' must be a non-negative integer.";
            return false;
        }
        out = static_cast<std::uint64_t>(v);
        return true;
    }
    outErr = std::string("Field '") + key + "' must be a non-negative integer.";
    return false;
}

bool getOptionalInt(json const& params, char const* key, std::optional<int>& out, std::string& outErr) {
    auto const it = params.find(key);
    if (it == params.end() || it->is_null()) return true;
    if (!it->is_number_integer()) {
        outErr = std::string("Field '") + key + "' must be an integer.";
        return false;
    }
    auto const v = it->get<std::int64_t>();
    if (v < std::numeric_limits<int>::min() || v > std::numeric_limits<int>::max()) {
        outErr = std::string("Field '") + key + "' is out of 32-bit integer range.";
        return false;
    }
    out = static_cast<int>(v);
    return true;
}

bool getOptionalDouble(json const& params, char const* key, std::optional<double>& out, std::string& outErr) {
    auto const it = params.find(key);
    if (it == params.end() || it->is_null()) return true;
    if (!it->is_number()) {
        outErr = std::string("Field '") + key + "' must be a number.";
        return false;
    }
    double const v = it->get<double>();
    if (!std::isfinite(v)) {
        outErr = std::string("Field '") + key + "' must be finite.";
        return false;
    }
    out = v;
    return true;
}

std::vector<std::string> supportedDispatchActions() {
    return {
        "toggle_pause",
        "set_paused",
        "seek",
        "set_speed",
        "stop_replay",
        "toggle_editor_ui",
        "set_editor_ui_hidden",
        "undo",
        "redo",
        "add_camera",
        "delete_camera",
        "select_camera",
        "set_follow_recorded_player",
        "set_follow_third_person",
        "set_free_camera",
        "cancel_export",
        "pause_export",
        "resume_export",
        "start_export",
        "save_project",
        "close_replay_browser",
        "open_replay_browser",
        "refresh_replay_browser",
        "open_replay",
        "teleport_to_recorded_player",
    };
}

bool parseDispatchAction(
    json const&        params,
    std::string_view   actionName,
    st::EditorAction&  outAction,
    std::string_view&  outScope,
    std::string&       outErr
) {
    using Type = st::EditorActionType;
    outScope   = "edit";
    outAction  = st::EditorAction{};

    if (actionName == "toggle_pause") {
        outAction.type = Type::TogglePause;
        return true;
    }
    if (actionName == "set_paused") {
        std::optional<bool> paused;
        if (!getOptionalBool(params, "paused", paused, outErr)) return false;
        if (!paused.has_value() && !getOptionalBool(params, "value", paused, outErr)) return false;
        if (!paused.has_value()) {
            outErr = "Action 'set_paused' requires boolean field 'paused' (or 'value').";
            return false;
        }
        outAction.type  = Type::SetPaused;
        outAction.value = *paused;
        return true;
    }
    if (actionName == "seek") {
        std::optional<int> tick;
        if (!getOptionalInt(params, "tick", tick, outErr)) return false;
        if (!tick.has_value() || *tick < 0) {
            outErr = "Action 'seek' requires non-negative integer field 'tick'.";
            return false;
        }
        outAction.type = Type::Seek;
        outAction.tick = *tick;
        return true;
    }
    if (actionName == "set_speed") {
        std::optional<double> speed;
        if (!getOptionalDouble(params, "speed", speed, outErr)) return false;
        if (!speed.has_value() || *speed < 0.01 || *speed > 32.0) {
            outErr = "Action 'set_speed' requires numeric field 'speed' in [0.01, 32.0].";
            return false;
        }
        outAction.type  = Type::SetPlaybackSpeed;
        outAction.speed = static_cast<float>(*speed);
        return true;
    }
    if (actionName == "stop_replay") {
        outAction.type = Type::StopReplay;
        return true;
    }
    if (actionName == "toggle_editor_ui") {
        outAction.type = Type::ToggleEditorUi;
        return true;
    }
    if (actionName == "set_editor_ui_hidden") {
        std::optional<bool> hidden;
        if (!getOptionalBool(params, "hidden", hidden, outErr)) return false;
        if (!hidden.has_value() && !getOptionalBool(params, "value", hidden, outErr)) return false;
        if (!hidden.has_value()) {
            outErr = "Action 'set_editor_ui_hidden' requires boolean field 'hidden' (or 'value').";
            return false;
        }
        outAction.type  = Type::SetEditorUiHidden;
        outAction.value = *hidden;
        return true;
    }
    if (actionName == "undo" || actionName == "redo") {
        std::optional<int> steps;
        if (!getOptionalInt(params, "steps", steps, outErr)) return false;
        if (steps.has_value() && *steps < 1) {
            outErr = "Field 'steps' must be >= 1.";
            return false;
        }
        outAction.type         = (actionName == "undo") ? Type::UndoEditorEdit : Type::RedoEditorEdit;
        outAction.historySteps = steps.has_value() ? static_cast<std::size_t>(*steps) : 1u;
        return true;
    }
    if (actionName == "add_camera") {
        std::string name;
        if (!getOptionalString(params, "name", name, outErr)) return false;
        outAction.type = Type::AddFreeCamera;
        outAction.name = sanitizeUntrustedText(name, 128);
        return true;
    }
    if (actionName == "delete_camera" || actionName == "select_camera") {
        std::string id;
        if (!getOptionalString(params, "camera_id", id, outErr)) return false;
        if (id.empty() && !getOptionalString(params, "id", id, outErr)) return false;
        if (id.empty()) {
            outErr = std::string("Action '") + std::string(actionName) + "' requires non-empty 'camera_id' (or 'id').";
            return false;
        }
        outAction.type = (actionName == "delete_camera") ? Type::DeleteCamera : Type::SetPreviewCamera;
        outAction.id   = std::move(id);
        return true;
    }
    if (actionName == "set_follow_recorded_player") {
        std::optional<bool> enabled;
        if (!getOptionalBool(params, "enabled", enabled, outErr)) return false;
        if (!enabled.has_value() && !getOptionalBool(params, "value", enabled, outErr)) return false;
        std::string subject;
        if (!getOptionalString(params, "subject_choice", subject, outErr)) return false;
        if (subject.empty() && !getOptionalString(params, "id", subject, outErr)) return false;
        outAction.type  = Type::SetFollowRecordedPlayer;
        outAction.value = enabled.value_or(true);
        outAction.id    = std::move(subject);
        return true;
    }
    if (actionName == "set_follow_third_person") {
        std::optional<bool> enabled;
        if (!getOptionalBool(params, "enabled", enabled, outErr)) return false;
        if (!enabled.has_value() && !getOptionalBool(params, "value", enabled, outErr)) return false;
        if (!enabled.has_value()) {
            outErr = "Action 'set_follow_third_person' requires boolean field 'enabled' (or 'value').";
            return false;
        }
        outAction.type  = Type::SetFollowThirdPerson;
        outAction.value = *enabled;
        return true;
    }
    if (actionName == "set_free_camera") {
        outAction.type = Type::ClearPreviewCamera;
        return true;
    }
    if (actionName == "cancel_export") {
        outScope       = "export";
        outAction.type = Type::CancelExport;
        return true;
    }
    if (actionName == "pause_export") {
        outScope       = "export";
        outAction.type = Type::PauseExport;
        return true;
    }
    if (actionName == "resume_export") {
        outScope       = "export";
        outAction.type = Type::ResumeExport;
        return true;
    }
    if (actionName == "start_export") {
        outScope       = "export";
        outAction.type = Type::StartExport;
        if (auto const it = params.find("settings"); it != params.end() && !it->is_null()) {
            if (!it->is_object()) {
                outErr = "Field 'settings' must be an object.";
                return false;
            }
            exporting::ExportSettings s;
            std::string               outputName;
            if (!getOptionalString(*it, "output_name", outputName, outErr)) return false;
            if (!outputName.empty()) s.outputName = sanitizeUntrustedText(outputName, 128);
            std::optional<int> startTick;
            std::optional<int> endTick;
            std::optional<int> resX;
            std::optional<int> resY;
            if (!getOptionalInt(*it, "start_tick", startTick, outErr)
                || !getOptionalInt(*it, "end_tick", endTick, outErr)
                || !getOptionalInt(*it, "resolution_x", resX, outErr)
                || !getOptionalInt(*it, "resolution_y", resY, outErr)) {
                return false;
            }
            if (startTick.has_value()) {
                if (*startTick < 0) {
                    outErr = "Field 'settings.start_tick' must be non-negative.";
                    return false;
                }
                s.startTick = *startTick;
            }
            if (endTick.has_value()) {
                if (*endTick < 0) {
                    outErr = "Field 'settings.end_tick' must be non-negative.";
                    return false;
                }
                s.endTick = *endTick;
            }
            if (resX.has_value()) {
                if (*resX < 0 || static_cast<std::uint32_t>(*resX) > exporting::MaxExportResolution) {
                    outErr = "Field 'settings.resolution_x' is out of range.";
                    return false;
                }
                s.resolutionX = static_cast<std::uint32_t>(*resX);
            }
            if (resY.has_value()) {
                if (*resY < 0 || static_cast<std::uint32_t>(*resY) > exporting::MaxExportResolution) {
                    outErr = "Field 'settings.resolution_y' is out of range.";
                    return false;
                }
                s.resolutionY = static_cast<std::uint32_t>(*resY);
            }
            outAction.exportSettings = std::move(s);
        }
        return true;
    }
    if (actionName == "save_project") {
        std::string path;
        if (!getOptionalString(params, "path", path, outErr)) return false;
        outAction.type = Type::SaveProject;
        if (!path.empty()) outAction.path = std::filesystem::path(path);
        return true;
    }
    if (actionName == "close_replay_browser") {
        outAction.type = Type::CloseReplayBrowser;
        return true;
    }
    if (actionName == "open_replay_browser") {
        outAction.type = Type::OpenReplayBrowser;
        return true;
    }
    if (actionName == "refresh_replay_browser") {
        outAction.type = Type::RefreshReplayBrowser;
        return true;
    }
    if (actionName == "open_replay") {
        std::string replayId;
        std::string path;
        if (!getOptionalString(params, "replay_id", replayId, outErr)) return false;
        if (!getOptionalString(params, "path", path, outErr)) return false;
        if (replayId.empty() && path.empty()) {
            outErr = "Action 'open_replay' requires non-empty 'replay_id' or 'path'.";
            return false;
        }
        outAction.type     = Type::OpenReplay;
        outAction.replayId = std::move(replayId);
        if (!path.empty()) outAction.path = std::filesystem::path(path);
        return true;
    }
    if (actionName == "teleport_to_recorded_player") {
        std::string subject;
        if (!getOptionalString(params, "subject_choice", subject, outErr)) return false;
        if (subject.empty() && !getOptionalString(params, "id", subject, outErr)) return false;
        outAction.type = Type::TeleportToRecordedPlayer;
        outAction.id   = std::move(subject);
        return true;
    }

    outErr = std::string("Unsupported action: ") + sanitizeUntrustedText(actionName, 64);
    return false;
}

json buildKeyframeTypeListJson() {
    return json::array({
        {
            {"type_id", "camera"},
            {"track_kind", "camera"},
            {"description", "Camera pose, lens FOV, mode, interpolation, look-at, and third-person settings."},
            {"merge_patch_supported", true},
        },
        {
            {"type_id", "speed"},
            {"track_kind", "speed"},
            {"description", "Playback speed multiplier keyframe with interpolation."},
            {"merge_patch_supported", true},
        },
        {
            {"type_id", "freeze"},
            {"track_kind", "freeze"},
            {"description", "Time-freeze duration keyframe."},
            {"merge_patch_supported", true},
        },
        {
            {"type_id", "timelapse"},
            {"track_kind", "timelapse"},
            {"description", "Timelapse capture interval keyframe."},
            {"merge_patch_supported", true},
        },
        {
            {"type_id", "time_of_day"},
            {"track_kind", "time_of_day"},
            {"description", "World time-of-day override keyframe."},
            {"merge_patch_supported", true},
        },
        {
            {"type_id", "weather"},
            {"track_kind", "weather"},
            {"description", "World weather override keyframe."},
            {"merge_patch_supported", true},
        },
    });
}

std::vector<std::string> knownKeyframeTypeIds() {
    return {"camera", "speed", "freeze", "timelapse", "time_of_day", "weather"};
}

bool buildKeyframeTypeSchemaJson(std::string_view typeId, json& out) {
    constexpr std::string_view kMergeRules =
        "RFC 7396 JSON Merge Patch: omitted keys stay unchanged; null clears optional fields. "
        "Arrays are replaced wholesale; keyframes, tracks, and clips must use ID- or tick-addressed upsert/remove.";

    if (typeId == "camera") {
        out = {
            {"type_id", "camera"},
            {"merge_patch_rules", kMergeRules},
            {"json_schema",
             {
                 {"type", "object"},
                 {"properties",
                  {
                      {"position",
                       {
                           {"type", "object"},
                           {"properties",
                            {{"x", json{{"type", "number"}}},
                             {"y", json{{"type", "number"}}},
                             {"z", json{{"type", "number"}}}}},
                       }},
                      {"yaw", json{{"type", "number"}}},
                      {"pitch", json{{"type", "number"}}},
                      {"roll", json{{"type", "number"}}},
                      {"fov", json{{"type", "number"}, {"minimum", 1}, {"maximum", 170}}},
                      {"mode", json{{"type", "string"}, {"enum", json::array({"interpolated", "first_person", "third_person"})}}},
                      {"interpolation",
                       json{{"type", "string"},
                            {"enum", json::array({"smooth", "linear", "ease_in", "ease_out", "ease_in_out", "hold", "hermite", "cubic_bezier"})}}},
                      {"bezier_ctrl1", json{{"type", "array"}, {"items", json{{"type", "number"}}}, {"minItems", 2}, {"maxItems", 2}}},
                      {"bezier_ctrl2", json{{"type", "array"}, {"items", json{{"type", "number"}}}, {"minItems", 2}, {"maxItems", 2}}},
                      {"subject", json{{"type", json::array({"string", "null"})}}},
                      {"ignore_clip_speed", json{{"type", "boolean"}}},
                      {"look_at_enabled", json{{"type", "boolean"}}},
                      {"look_at_target", json{{"type", json::array({"string", "null"})}}},
                      {"look_at_offset_y", json{{"type", "number"}}},
                  }},
             }},
        };
        return true;
    }
    if (typeId == "speed") {
        out = {
            {"type_id", "speed"},
            {"merge_patch_rules", kMergeRules},
            {"json_schema",
             {
                 {"type", "object"},
                 {"properties",
                  {
                      {"value", json{{"type", "number"}, {"minimum", 0.01}, {"maximum", 32.0}}},
                      {"interpolation",
                       json{{"type", "string"},
                            {"enum", json::array({"smooth", "linear", "ease_in", "ease_out", "ease_in_out", "hold", "hermite", "cubic_bezier"})}}},
                  }},
             }},
        };
        return true;
    }
    if (typeId == "freeze") {
        out = {
            {"type_id", "freeze"},
            {"merge_patch_rules", kMergeRules},
            {"json_schema",
             {
                 {"type", "object"},
                 {"properties",
                  {
                      {"enabled", json{{"type", "boolean"}}},
                      {"duration_ticks", json{{"type", "integer"}, {"minimum", 0}}},
                  }},
             }},
        };
        return true;
    }
    if (typeId == "timelapse") {
        out = {
            {"type_id", "timelapse"},
            {"merge_patch_rules", kMergeRules},
            {"json_schema",
             {
                 {"type", "object"},
                 {"properties",
                  {
                      {"interval_ms", json{{"type", "integer"}, {"minimum", 50}, {"maximum", 3600000}}},
                  }},
             }},
        };
        return true;
    }
    if (typeId == "time_of_day") {
        out = {
            {"type_id", "time_of_day"},
            {"merge_patch_rules", kMergeRules},
            {"json_schema",
             {
                 {"type", "object"},
                 {"properties",
                  {
                      {"ticks", json{{"type", "integer"}, {"minimum", 0}, {"maximum", 24000}}},
                  }},
             }},
        };
        return true;
    }
    if (typeId == "weather") {
        out = {
            {"type_id", "weather"},
            {"merge_patch_rules", kMergeRules},
            {"json_schema",
             {
                 {"type", "object"},
                 {"properties",
                  {
                      {"weather", json{{"type", "string"}, {"enum", json::array({"recorded", "clear", "rain", "thunder"})}}},
                  }},
             }},
        };
        return true;
    }
    return false;
}

json buildDiscoverJson(st::ControlSnapshot const* snap, bool debugEnabled) {
    json methods = json::array({
        {{"name", "rpc.discover"}, {"scope", "read"}, {"summary", "Discover supported RPC methods, scopes, and limits."}},
        {{"name", "control.snapshot"}, {"scope", "read"}, {"summary", "Read immutable ControlSnapshot summary or section."}},
        {{"name", "state.summary"}, {"scope", "read"}, {"summary", "Alias of control.snapshot summary view."}},
        {{"name", "control.dispatch"}, {"scope", "edit|export"}, {"summary", "Dispatch a typed editor/replay/export command."}},
        {{"name", "control.receipt"}, {"scope", "read"}, {"summary", "Query a command receipt by request_id."}},
        {{"name", "control.wait"}, {"scope", "read"}, {"summary", "Wait up to timeout_ms (max 15000) for state predicates."}},
        {{"name", "export.status"}, {"scope", "read"}, {"summary", "Read current export status snapshot."}},
        {{"name", "export.cancel"}, {"scope", "export"}, {"summary", "Request cancellation of the active export job."}},
        {{"name", "recording.status"}, {"scope", "read"}, {"summary", "Read current recording UI visibility and activity flags."}},
        {{"name", "schema.list_keyframe_types"}, {"scope", "read"}, {"summary", "List supported keyframe track types."}},
        {{"name", "schema.describe_keyframe_type"}, {"scope", "read"}, {"summary", "Describe JSON Schema and Merge Patch rules for a keyframe type."}},
        {{"name", "control.ui_tree"}, {"scope", "debug"}, {"summary", "Read on-demand semantic UI tree snapshot (debug scope)."}},
        {{"name", "control.audit"}, {"scope", "debug"}, {"summary", "Read recent redacted control audit entries (debug scope)."}},
        {{"name", "control.audit_recent"}, {"scope", "debug"}, {"summary", "Alias of control.audit."}},
    });
    json out = {
        {"openrpc", "1.3.2"},
        {"schema_version", std::string(st::kControlSchemaVersion)},
        {"info",
         {
             {"title", "Playback Agent Control API"},
             {"version", std::string(st::kControlSchemaVersion)},
         }},
        {"scopes", buildScopesJson(snap, debugEnabled)},
        {"methods", std::move(methods)},
        {"limits",
         {
             {"max_body_bytes", st::kMaxControlBodyBytes},
             {"max_audit_entries", st::kMaxAuditEntries},
             {"rate_limit_requests", RateLimiter::kDefaultMaxRequests},
             {"rate_limit_window_ms", RateLimiter::kDefaultWindow.count()},
             {"max_wait_timeout_ms", kMaxWaitTimeoutMs},
         }},
    };
    if (snap) {
        out["capabilities"] = buildCapabilitiesJson(*snap);
    } else {
        out["capabilities"] = nullptr;
    }
    return out;
}

bool evaluateWaitPredicates(
    st::ControlSnapshot const& snap,
    std::optional<std::uint64_t> minRevision,
    std::optional<int>           minTick,
    std::optional<bool>          paused,
    std::optional<bool>          settled,
    std::optional<bool>          exportActive,
    std::optional<bool>          replayActive,
    std::optional<bool>          screenPreviewClosed
) noexcept {
    if (minRevision.has_value() && snap.revision < *minRevision) return false;
    if (minTick.has_value() && snap.editor.currentTick < *minTick) return false;
    if (paused.has_value() && snap.replayPaused != *paused) return false;
    if (settled.has_value() && snap.telemetry.replaySettled != *settled) return false;
    if (exportActive.has_value() && snap.exportActive != *exportActive) return false;
    if (replayActive.has_value() && snap.replayActive != *replayActive) return false;
    if (screenPreviewClosed.has_value()) {
        bool const isClosed = !snap.telemetry.hasActiveScreenPreview && !snap.telemetry.waitingForScreenClose;
        if (isClosed != *screenPreviewClosed) return false;
    }
    return true;
}

std::string resolveRequestId(json const& idJson, json const* params, std::uint64_t fallbackSeq) {
    if (params && params->is_object()) {
        if (auto const it = params->find("request_id"); it != params->end() && it->is_string()) {
            auto sanitized = sanitizeUntrustedText(it->get_ref<std::string const&>(), kMaxRequestIdBytes);
            if (!sanitized.empty()) return sanitized;
        }
    }
    if (idJson.is_string()) {
        auto sanitized = sanitizeUntrustedText(idJson.get_ref<std::string const&>(), kMaxRequestIdBytes);
        if (!sanitized.empty()) return sanitized;
    } else if (idJson.is_number_integer() || idJson.is_number_unsigned()) {
        return dumpJsonSafe(idJson);
    }
    return std::string("req_") + std::to_string(fallbackSeq);
}

} // namespace

void wipeString(std::string& value) noexcept {
    if (!value.empty()) {
        volatile char* data = value.data();
        for (std::size_t i = 0; i < value.size(); ++i) {
            data[i] = '\0';
        }
    }
    value.clear();
    value.shrink_to_fit();
}

bool constantTimeEquals(std::string_view a, std::string_view b) noexcept {
    volatile std::size_t diff = a.size() ^ b.size();
    for (std::size_t i = 0; i < b.size(); ++i) {
        auto const lhs = static_cast<unsigned char>(i < a.size() ? a[i] : '\0');
        auto const rhs = static_cast<unsigned char>(b[i]);
        diff           = diff | static_cast<std::size_t>(lhs ^ rhs);
    }
    return diff == 0;
}

bool isAllowedHostHeader(std::string_view host, int boundPort) noexcept {
    host = trimOws(host);
    return isAllowedLoopbackAuthority(host, boundPort, /*enforcePortMatch=*/true);
}

bool isAllowedOriginHeader(std::string_view origin) noexcept {
    origin = trimOws(origin);
    if (origin.empty()) return false;
    // Hard-reject literal "null" (case-insensitive) to prevent sandboxed-iframe / file:// CSRF bypass.
    if (equalsIgnoreCaseAscii(origin, "null")) return false;

    std::string_view authority;
    if (startsWithIgnoreCaseAscii(origin, "http://")) {
        authority = origin.substr(7);
    } else if (startsWithIgnoreCaseAscii(origin, "https://")) {
        authority = origin.substr(8);
    } else {
        return false;
    }
    return isAllowedLoopbackAuthority(authority, /*expectedPort=*/0, /*enforcePortMatch=*/false);
}

std::string sanitizeUntrustedText(std::string_view input, std::size_t maxBytes) {
    if (maxBytes == 0 || input.empty()) return {};
    std::string out;
    out.reserve(std::min(input.size(), maxBytes));

    std::size_t pos = 0;
    while (pos < input.size() && out.size() < maxBytes) {
        auto const ch = static_cast<unsigned char>(input[pos]);
        if (ch == '\r' || ch == '\n' || ch == '\t') {
            out.push_back(' ');
            ++pos;
            continue;
        }
        if (ch < 0x20 || ch == 0x7F) {
            ++pos;
            continue;
        }
        if (ch < 0x80) {
            out.push_back(static_cast<char>(ch));
            ++pos;
            continue;
        }
        auto const seqLen = validUtf8SequenceLength(input, pos);
        if (seqLen == 0) {
            ++pos;
            continue;
        }
        if (out.size() + seqLen > maxBytes) {
            break;
        }
        out.append(input.data() + pos, seqLen);
        pos += seqLen;
    }
    return out;
}

RateLimiter::RateLimiter(std::size_t maxRequests, std::chrono::milliseconds window) noexcept
    : mMaxRequests(maxRequests), mWindow(window) {}

bool RateLimiter::allow(std::chrono::steady_clock::time_point now) {
    std::lock_guard<std::mutex> lock(mMutex);
    while (!mTimestamps.empty() && (now - mTimestamps.front()) >= mWindow) {
        mTimestamps.pop_front();
    }
    if (mMaxRequests == 0 || mTimestamps.size() >= mMaxRequests) {
        return false;
    }
    mTimestamps.push_back(now);
    return true;
}

void RateLimiter::reset() {
    std::lock_guard<std::mutex> lock(mMutex);
    mTimestamps.clear();
}

ControlHttpRouter::ControlHttpRouter(std::string bearerToken, int boundPort, ControlRpcCallbacks callbacks)
    : mBearerToken(std::move(bearerToken)),
      mBoundPort(boundPort),
      mCallbacks(std::move(callbacks)),
      mRateLimiter(RateLimiter::kDefaultMaxRequests, RateLimiter::kDefaultWindow) {}

ControlHttpRouter::~ControlHttpRouter() { wipeString(mBearerToken); }

HttpResponse ControlHttpRouter::handle(HttpRequest const& req) {
    auto const seq       = mNextAuditSeq.fetch_add(1, std::memory_order_relaxed);
    auto const recordAud = [&](std::string_view method,
                               std::string_view scope,
                               std::string_view requestId,
                               bool             ok,
                               std::string_view errorCode) {
        if (!mCallbacks.appendAudit) return;
        st::ControlAuditEntry entry;
        entry.seq       = seq;
        entry.timestamp = formatUtcIso8601(std::chrono::system_clock::now());
        entry.method    = sanitizeUntrustedText(method, kMaxMethodBytes);
        entry.scope     = sanitizeUntrustedText(scope, 16);
        entry.requestId = sanitizeUntrustedText(requestId, kMaxRequestIdBytes);
        entry.status    = ok ? "ok" : "error";
        entry.errorCode = sanitizeUntrustedText(errorCode, 48);
        mCallbacks.appendAudit(std::move(entry));
    };
    auto const recordPreAuthAud = [&](std::string_view method,
                                      std::string_view requestId,
                                      std::string_view errorCode) {
        if (!mCallbacks.appendAudit) return;
        auto const nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now().time_since_epoch()
        )
                               .count();
        auto lastMs = mLastPreAuthAuditMs.load(std::memory_order_relaxed);
        if (lastMs != std::numeric_limits<std::int64_t>::min() && (nowMs - lastMs) < 1000) {
            return;
        }
        if (!mLastPreAuthAuditMs.compare_exchange_strong(
                lastMs, nowMs, std::memory_order_relaxed, std::memory_order_relaxed
            )) {
            return;
        }
        recordAud(method, "http", requestId, false, errorCode);
    };

    std::string const fallbackReqId = std::string("req_") + std::to_string(seq);
    auto const        path          = stripQueryAndFragment(req.target);

    // Pre-auth sliding-window rate limit so unauthenticated spam hits 429 promptly.
    if (!mRateLimiter.allow()) {
        recordPreAuthAud("http.rate_limit", fallbackReqId, st::kRateLimited);
        return makeControlErrorResponse(
            nullptr,
            st::kRateLimited,
            fallbackReqId,
            "Rate limit exceeded.",
            {},
            "Back off and retry after a short delay.",
            nullptr,
            {{"Retry-After", "1"}}
        );
    }

    // Reject OPTIONS (no permissive CORS '*').
    if (equalsIgnoreCaseAscii(req.method, "OPTIONS")) {
        recordPreAuthAud("http.options", fallbackReqId, st::kInvalidParams);
        return makeErrorResponse(
            nullptr,
            405,
            -32600,
            st::kInvalidParams,
            fallbackReqId,
            "OPTIONS is not supported; use POST /rpc without permissive CORS.",
            {"POST /rpc"},
            "Send a POST request to /rpc with Content-Type: application/json.",
            nullptr,
            {{"Allow", "POST"}}
        );
    }

    if (!equalsIgnoreCaseAscii(req.method, "POST")) {
        int const status = (path == "/rpc") ? 405 : 404;
        recordPreAuthAud("http.method", fallbackReqId, st::kInvalidParams);
        std::vector<std::pair<std::string, std::string>> headers;
        if (status == 405) headers.emplace_back("Allow", "POST");
        return makeErrorResponse(
            nullptr,
            status,
            -32600,
            st::kInvalidParams,
            fallbackReqId,
            status == 405 ? "Only POST is allowed on /rpc." : "Endpoint not found.",
            {"POST /rpc"},
            "Send a POST request to /rpc with Content-Type: application/json.",
            nullptr,
            std::move(headers)
        );
    }

    if (path != "/rpc") {
        recordPreAuthAud("http.not_found", fallbackReqId, st::kInvalidParams);
        return makeErrorResponse(
            nullptr,
            404,
            -32600,
            st::kInvalidParams,
            fallbackReqId,
            "Endpoint not found.",
            {"POST /rpc"},
            "Use POST /rpc."
        );
    }

    // Strict Host header validation (DNS rebinding guard).
    auto const hostHeaders = findHeaders(req.headers, "host");
    if (hostHeaders.size() != 1 || !isAllowedHostHeader(hostHeaders.front(), mBoundPort)) {
        recordPreAuthAud("http.host", fallbackReqId, st::kHostForbidden);
        return makeControlErrorResponse(
            nullptr,
            st::kHostForbidden,
            fallbackReqId,
            "Host header is missing, duplicated, or not an allowed loopback address.",
            {"127.0.0.1", "localhost", "[::1]"},
            "Set Host to 127.0.0.1, localhost, or [::1] (with the bound port)."
        );
    }

    // Strict Origin validation when present (hard-reject literal "null"!).
    auto const originHeaders = findHeaders(req.headers, "origin");
    if (!originHeaders.empty()) {
        if (originHeaders.size() != 1 || !isAllowedOriginHeader(originHeaders.front())) {
            recordPreAuthAud("http.origin", fallbackReqId, st::kOriginForbidden);
            return makeControlErrorResponse(
                nullptr,
                st::kOriginForbidden,
                fallbackReqId,
                "Origin header is forbidden (including literal 'null').",
                {"http://127.0.0.1", "http://localhost", "http://[::1]"},
                "Remove the Origin header for non-browser clients or use a loopback origin."
            );
        }
    }

    // Fail-closed Bearer token check (constant-time, never logged).
    auto const authHeaders = findHeaders(req.headers, "authorization");
    bool       authOk      = false;
    if (!mBearerToken.empty() && authHeaders.size() == 1) {
        auto const value = authHeaders.front();
        if (startsWithIgnoreCaseAscii(value, "Bearer ") && value.size() > 7) {
            authOk = constantTimeEquals(value.substr(7), mBearerToken);
        }
    }
    if (!authOk) {
        recordPreAuthAud("http.auth", fallbackReqId, st::kAuthRequired);
        return makeControlErrorResponse(
            nullptr,
            st::kAuthRequired,
            fallbackReqId,
            mBearerToken.empty() ? "Control server has no configured bearer token."
                                 : "Missing or invalid Bearer token.",
            {"Authorization: Bearer <token>"},
            "Read the bearer token from control-endpoint.json and send Authorization: Bearer <token>.",
            nullptr,
            {{"WWW-Authenticate", "Bearer"}}
        );
    }

    // Payload size cap.
    if (req.body.size() > st::kMaxControlBodyBytes) {
        recordAud("http.payload", "http", fallbackReqId, false, st::kPayloadTooLarge);
        return makeControlErrorResponse(
            nullptr,
            st::kPayloadTooLarge,
            fallbackReqId,
            "Request body exceeds maximum allowed size.",
            {},
            "Split large requests so the body fits within max_body_bytes."
        );
    }

    // Parse JSON-RPC 2.0 request.
    json doc = json::parse(req.body, nullptr, false);
    if (doc.is_discarded()) {
        recordAud("rpc.parse_error", "rpc", fallbackReqId, false, st::kInvalidParams);
        return makeErrorResponse(
            nullptr,
            400,
            -32700,
            st::kInvalidParams,
            fallbackReqId,
            "Parse error: request body is not valid JSON.",
            {},
            "Send a valid JSON-RPC 2.0 object."
        );
    }

    json rpcId = nullptr;
    if (doc.is_object()) {
        if (auto const idIt = doc.find("id"); idIt != doc.end()) {
            if (idIt->is_string() || idIt->is_number() || idIt->is_null()) {
                rpcId = *idIt;
            } else {
                recordAud("rpc.invalid_request", "rpc", fallbackReqId, false, st::kInvalidParams);
                return makeErrorResponse(
                    nullptr,
                    400,
                    -32600,
                    st::kInvalidParams,
                    fallbackReqId,
                    "Invalid Request: 'id' must be a string, number, or null.",
                    {},
                    "Set 'id' to a string, number, or null."
                );
            }
        }
    }

    if (!doc.is_object()) {
        recordAud("rpc.invalid_request", "rpc", fallbackReqId, false, st::kInvalidParams);
        return makeErrorResponse(
            nullptr,
            400,
            -32600,
            st::kInvalidParams,
            fallbackReqId,
            "Invalid Request: root JSON value must be an object.",
            {},
            "Send a JSON-RPC 2.0 request object."
        );
    }

    auto const verIt    = doc.find("jsonrpc");
    auto const methodIt = doc.find("method");
    if (verIt == doc.end() || !verIt->is_string() || verIt->get_ref<std::string const&>() != "2.0"
        || methodIt == doc.end() || !methodIt->is_string() || methodIt->get_ref<std::string const&>().empty()) {
        recordAud("rpc.invalid_request", "rpc", fallbackReqId, false, st::kInvalidParams);
        return makeErrorResponse(
            rpcId,
            400,
            -32600,
            st::kInvalidParams,
            fallbackReqId,
            "Invalid Request: require jsonrpc='2.0' and non-empty string 'method'.",
            {},
            "Include \"jsonrpc\": \"2.0\" and a non-empty \"method\" string."
        );
    }

    json emptyParams = json::object();
    json const* params = &emptyParams;
    if (auto const pIt = doc.find("params"); pIt != doc.end()) {
        if (!pIt->is_object()) {
            recordAud(methodIt->get_ref<std::string const&>(), "rpc", fallbackReqId, false, st::kInvalidParams);
            return makeErrorResponse(
                rpcId,
                400,
                -32600,
                st::kInvalidParams,
                fallbackReqId,
                "Invalid Request: 'params' must be a JSON object when provided.",
                {},
                "Pass parameters as a JSON object or omit 'params'."
            );
        }
        params = &(*pIt);
    }

    std::string const method    = sanitizeUntrustedText(methodIt->get_ref<std::string const&>(), kMaxMethodBytes);
    std::string const requestId = resolveRequestId(rpcId, params, seq);
    bool const        debugOn   = mCallbacks.isDebugEnabled ? mCallbacks.isDebugEnabled() : false;

    auto const dispatchEnvelope = [&](st::EditorAction action,
                                      std::string_view scope,
                                      std::string_view auditMethod) -> HttpResponse {
        if (!mCallbacks.dispatchCommand) {
            recordAud(auditMethod, scope, requestId, false, st::kUnsupportedCapability);
            return makeControlErrorResponse(
                rpcId,
                st::kUnsupportedCapability,
                requestId,
                "Command dispatch callback is not configured.",
                {"rpc.discover"},
                "Ensure control command dispatch is initialized."
            );
        }

        std::string                  err;
        std::optional<std::uint64_t> expectedRevision;
        std::string                  idempotencyKey;
        if (!getOptionalU64(*params, "expected_revision", expectedRevision, err)
            || !getOptionalString(*params, "idempotency_key", idempotencyKey, err)) {
            recordAud(auditMethod, scope, requestId, false, st::kInvalidParams);
            return makeControlErrorResponse(
                rpcId,
                st::kInvalidParams,
                requestId,
                err,
                {},
                "Fix the invalid parameter type and retry."
            );
        }

        st::CommandEnvelope env;
        env.action            = std::move(action);
        env.request_id        = requestId;
        env.expected_revision = expectedRevision;
        env.idempotency_key   = sanitizeUntrustedText(idempotencyKey, kMaxIdempotencyKeyBytes);

        auto const receipt = mCallbacks.dispatchCommand(std::move(env));
        if (receipt.status == st::CommandStatus::Rejected || receipt.error.has_value()) {
            std::string const code = (receipt.error && !receipt.error->code.empty())
                                         ? receipt.error->code
                                         : std::string(st::kInternalError);
            std::string const reason = (receipt.error && !receipt.error->reason.empty())
                                           ? receipt.error->reason
                                           : std::string("Command was rejected.");
            std::vector<std::string> validOpts =
                receipt.error ? receipt.error->valid_options : std::vector<std::string>{};
            std::string nextAction = (receipt.error && !receipt.error->next_action.empty())
                                         ? receipt.error->next_action
                                         : std::string("control.snapshot");
            json extra = {
                {"receipt", buildReceiptJson(receipt)},
            };
            recordAud(auditMethod, scope, requestId, false, code);
            return makeControlErrorResponse(
                rpcId, code, requestId, reason, validOpts, nextAction, &extra
            );
        }

        recordAud(auditMethod, scope, requestId, true, "");
        return makeResultResponse(rpcId, buildReceiptJson(receipt));
    };

    // --- Method routing ---

    if (method == "rpc.discover") {
        auto const snap = mCallbacks.readSnapshot ? mCallbacks.readSnapshot() : nullptr;
        recordAud(method, "read", requestId, true, "");
        return makeResultResponse(rpcId, buildDiscoverJson(snap.get(), debugOn));
    }

    if (method == "control.snapshot" || method == "state.summary") {
        if (!mCallbacks.readSnapshot) {
            recordAud(method, "read", requestId, false, st::kNotReady);
            return makeControlErrorResponse(
                rpcId, st::kNotReady, requestId, "Snapshot source is not ready.", {"control.wait"}, "Retry shortly."
            );
        }
        auto const snap = mCallbacks.readSnapshot();
        if (!snap) {
            recordAud(method, "read", requestId, false, st::kNotReady);
            return makeControlErrorResponse(
                rpcId, st::kNotReady, requestId, "No control snapshot has been published yet.", {"control.wait"}, "Retry shortly."
            );
        }

        std::string section = "summary";
        std::string err;
        if (!getOptionalString(*params, "section", section, err)) {
            recordAud(method, "read", requestId, false, st::kInvalidParams);
            return makeControlErrorResponse(rpcId, st::kInvalidParams, requestId, err, {}, "Pass section as a string.");
        }
        if (section.empty()) section = "summary";

        json result;
        if (section == "summary") {
            result = buildSnapshotSummaryJson(*snap, debugOn);
        } else if (section == "editor") {
            result = buildEditorJson(*snap);
            result["revision"] = snap->revision;
        } else if (section == "telemetry") {
            result = buildTelemetryJson(*snap);
            result["revision"] = snap->revision;
        } else if (section == "players") {
            result = buildPlayersJson(*snap);
            result["revision"] = snap->revision;
        } else if (section == "cameras") {
            result = buildCameraJson(*snap);
            result["revision"] = snap->revision;
        } else if (section == "export") {
            result = buildExportJson(*snap);
            result["revision"] = snap->revision;
        } else if (section == "all") {
            result = {
                {"schema_version", std::string(st::kControlSchemaVersion)},
                {"revision", snap->revision},
                {"pid", snap->pid},
                {"platform", sanitizeUntrustedText(snap->platform, 32)},
                {"captured_at", sanitizeUntrustedText(snap->capturedAt, 64)},
                {"scopes", buildScopesJson(snap.get(), debugOn)},
                {"summary", buildSnapshotSummaryJson(*snap, debugOn)},
                {"editor", buildEditorJson(*snap)},
                {"telemetry", buildTelemetryJson(*snap)},
                {"players", buildPlayersJson(*snap)},
                {"cameras", buildCameraJson(*snap)},
                {"export", buildExportJson(*snap)},
            };
        } else {
            recordAud(method, "read", requestId, false, st::kInvalidParams);
            return makeControlErrorResponse(
                rpcId,
                st::kInvalidParams,
                requestId,
                std::string("Unknown snapshot section: ") + sanitizeUntrustedText(section, 64),
                {"summary", "all", "editor", "telemetry", "players", "cameras", "export"},
                "Choose one of the valid section values."
            );
        }
        recordAud(method, "read", requestId, true, "");
        return makeResultResponse(rpcId, result);
    }

    if (method == "control.dispatch") {
        std::string actionName;
        std::string err;
        if (!getOptionalString(*params, "action", actionName, err) || actionName.empty()) {
            recordAud(method, "edit", requestId, false, st::kInvalidParams);
            return makeControlErrorResponse(
                rpcId,
                st::kInvalidParams,
                requestId,
                err.empty() ? "Field 'action' is required and must be a non-empty string." : err,
                supportedDispatchActions(),
                "Provide one of the supported action names."
            );
        }
        st::EditorAction action;
        std::string_view scope = "edit";
        if (!parseDispatchAction(*params, actionName, action, scope, err)) {
            recordAud(method, scope, requestId, false, st::kInvalidParams);
            return makeControlErrorResponse(
                rpcId,
                st::kInvalidParams,
                requestId,
                err,
                supportedDispatchActions(),
                "Check the action name and required fields."
            );
        }
        return dispatchEnvelope(std::move(action), scope, method);
    }

    if (method == "control.receipt") {
        std::string queryReqId;
        std::string err;
        if (!getOptionalString(*params, "request_id", queryReqId, err) || queryReqId.empty()) {
            recordAud(method, "read", requestId, false, st::kInvalidParams);
            return makeControlErrorResponse(
                rpcId,
                st::kInvalidParams,
                requestId,
                err.empty() ? "Field 'request_id' is required and must be a non-empty string." : err,
                {},
                "Pass the request_id returned by control.dispatch."
            );
        }
        if (!mCallbacks.findReceipt) {
            recordAud(method, "read", requestId, false, st::kNotReady);
            return makeControlErrorResponse(
                rpcId, st::kNotReady, requestId, "Receipt lookup is not configured.", {}, "Retry once initialized."
            );
        }
        auto const found = mCallbacks.findReceipt(queryReqId);
        recordAud(method, "read", requestId, true, "");
        if (!found.has_value()) {
            return makeResultResponse(
                rpcId,
                json{
                    {"found", false},
                    {"request_id", sanitizeUntrustedText(queryReqId, kMaxRequestIdBytes)},
                }
            );
        }
        return makeResultResponse(
            rpcId,
            json{
                {"found", true},
                {"receipt", buildReceiptJson(*found)},
            }
        );
    }

    if (method == "control.wait") {
        if (!mCallbacks.readSnapshot) {
            recordAud(method, "read", requestId, false, st::kNotReady);
            return makeControlErrorResponse(
                rpcId, st::kNotReady, requestId, "Snapshot source is not ready.", {}, "Retry shortly."
            );
        }

        std::string                  err;
        std::optional<int>           timeoutOpt;
        std::optional<int>           pollOpt;
        std::optional<std::uint64_t> minRevision;
        std::optional<int>           minTick;
        std::optional<bool>          paused;
        std::optional<bool>          settled;
        std::optional<bool>          exportActive;
        std::optional<bool>          replayActive;
        std::optional<bool>          screenPreviewClosed;

        if (!getOptionalInt(*params, "timeout_ms", timeoutOpt, err)
            || !getOptionalInt(*params, "poll_ms", pollOpt, err)
            || !getOptionalU64(*params, "min_revision", minRevision, err)
            || !getOptionalInt(*params, "min_tick", minTick, err)
            || !getOptionalBool(*params, "paused", paused, err)
            || !getOptionalBool(*params, "settled", settled, err)
            || !getOptionalBool(*params, "export_active", exportActive, err)
            || !getOptionalBool(*params, "replay_active", replayActive, err)
            || !getOptionalBool(*params, "screen_preview_closed", screenPreviewClosed, err)) {
            recordAud(method, "read", requestId, false, st::kInvalidParams);
            return makeControlErrorResponse(
                rpcId, st::kInvalidParams, requestId, err, {}, "Verify control.wait predicate types."
            );
        }

        if (timeoutOpt.has_value() && *timeoutOpt < 0) {
            recordAud(method, "read", requestId, false, st::kInvalidParams);
            return makeControlErrorResponse(
                rpcId, st::kInvalidParams, requestId, "Field 'timeout_ms' must be non-negative.", {}, "Use 0..15000."
            );
        }

        int const timeoutMs = std::clamp(timeoutOpt.value_or(kDefaultWaitTimeoutMs), 0, kMaxWaitTimeoutMs);
        int const pollMs    = std::clamp(pollOpt.value_or(kDefaultWaitPollMs), kMinWaitPollMs, kMaxWaitPollMs);

        auto const startTime  = std::chrono::steady_clock::now();
        auto const deadline   = startTime + std::chrono::milliseconds(timeoutMs);
        auto const isStopping = [&]() noexcept -> bool { return mCallbacks.isStopping && mCallbacks.isStopping(); };

        std::shared_ptr<st::ControlSnapshot const> lastSnap;
        auto const makeStoppingResponse = [&]() {
            auto const waitedMs =
                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - startTime)
                    .count();
            json extra = {{"waited_ms", waitedMs}};
            if (lastSnap) extra["snapshot"] = buildSnapshotSummaryJson(*lastSnap, debugOn);
            recordAud(method, "read", requestId, false, st::kNotReady);
            return makeControlErrorResponse(
                rpcId,
                st::kNotReady,
                requestId,
                "Control host is shutting down.",
                {"control.snapshot"},
                "control.snapshot",
                &extra
            );
        };

        if (isStopping()) {
            return makeStoppingResponse();
        }

        constexpr std::chrono::milliseconds kMaxStopCheckSlice{25};
        while (true) {
            if (isStopping()) {
                return makeStoppingResponse();
            }
            lastSnap = mCallbacks.readSnapshot();
            if (lastSnap
                && evaluateWaitPredicates(
                    *lastSnap, minRevision, minTick, paused, settled, exportActive, replayActive, screenPreviewClosed
                )) {
                auto const waitedMs =
                    std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - startTime)
                        .count();
                recordAud(method, "read", requestId, true, "");
                return makeResultResponse(
                    rpcId,
                    json{
                        {"matched", true},
                        {"waited_ms", waitedMs},
                        {"snapshot", buildSnapshotSummaryJson(*lastSnap, debugOn)},
                    }
                );
            }
            auto const now = std::chrono::steady_clock::now();
            if (now >= deadline) break;
            auto const pollUntil = std::min(now + std::chrono::milliseconds(pollMs), deadline);
            while (true) {
                if (isStopping()) {
                    return makeStoppingResponse();
                }
                auto const sliceNow  = std::chrono::steady_clock::now();
                auto const remaining = pollUntil - sliceNow;
                if (remaining <= std::chrono::steady_clock::duration::zero()) break;
                auto const slice = std::min<std::chrono::steady_clock::duration>(kMaxStopCheckSlice, remaining);
                std::this_thread::sleep_for(slice);
            }
        }

        auto const waitedMs =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - startTime)
                .count();
        json extra = {{"waited_ms", waitedMs}};
        if (lastSnap) extra["snapshot"] = buildSnapshotSummaryJson(*lastSnap, debugOn);
        recordAud(method, "read", requestId, false, st::kWaitTimeout);
        return makeControlErrorResponse(
            rpcId,
            st::kWaitTimeout,
            requestId,
            "Wait condition did not match before timeout expired.",
            {"control.snapshot", "control.wait"},
            "Inspect the returned snapshot summary and retry or widen timeout_ms.",
            &extra
        );
    }

    if (method == "export.status") {
        if (!mCallbacks.readSnapshot) {
            recordAud(method, "read", requestId, false, st::kNotReady);
            return makeControlErrorResponse(rpcId, st::kNotReady, requestId, "Snapshot source is not ready.");
        }
        auto const snap = mCallbacks.readSnapshot();
        if (!snap) {
            recordAud(method, "read", requestId, false, st::kNotReady);
            return makeControlErrorResponse(
                rpcId, st::kNotReady, requestId, "No control snapshot has been published yet."
            );
        }
        json out        = buildExportJson(*snap);
        out["revision"] = snap->revision;
        recordAud(method, "read", requestId, true, "");
        return makeResultResponse(rpcId, out);
    }

    if (method == "export.cancel") {
        st::EditorAction action;
        action.type = st::EditorActionType::CancelExport;
        return dispatchEnvelope(std::move(action), "export", method);
    }

    if (method == "recording.status") {
        if (!mCallbacks.readSnapshot) {
            recordAud(method, "read", requestId, false, st::kNotReady);
            return makeControlErrorResponse(rpcId, st::kNotReady, requestId, "Snapshot source is not ready.");
        }
        auto const snap = mCallbacks.readSnapshot();
        if (!snap) {
            recordAud(method, "read", requestId, false, st::kNotReady);
            return makeControlErrorResponse(
                rpcId, st::kNotReady, requestId, "No control snapshot has been published yet."
            );
        }
        recordAud(method, "read", requestId, true, "");
        return makeResultResponse(
            rpcId,
            json{
                {"revision", snap->revision},
                {"recording_visible", snap->recordingVisible},
                {"replay_active", snap->replayActive},
                {"export_active", snap->exportActive},
                {"captured_at", sanitizeUntrustedText(snap->capturedAt, 64)},
            }
        );
    }

    if (method == "schema.list_keyframe_types") {
        recordAud(method, "read", requestId, true, "");
        return makeResultResponse(rpcId, json{{"types", buildKeyframeTypeListJson()}});
    }

    if (method == "schema.describe_keyframe_type") {
        std::string typeId;
        std::string err;
        if (!getOptionalString(*params, "type_id", typeId, err) || typeId.empty()) {
            recordAud(method, "read", requestId, false, st::kInvalidParams);
            return makeControlErrorResponse(
                rpcId,
                st::kInvalidParams,
                requestId,
                err.empty() ? "Field 'type_id' is required and must be a non-empty string." : err,
                knownKeyframeTypeIds(),
                "Call schema.list_keyframe_types to inspect valid type_id values."
            );
        }
        json schemaJson;
        if (!buildKeyframeTypeSchemaJson(typeId, schemaJson)) {
            recordAud(method, "read", requestId, false, st::kInvalidParams);
            return makeControlErrorResponse(
                rpcId,
                st::kInvalidParams,
                requestId,
                std::string("Unknown keyframe type_id: ") + sanitizeUntrustedText(typeId, 64),
                knownKeyframeTypeIds(),
                "Call schema.list_keyframe_types to inspect valid type_id values."
            );
        }
        recordAud(method, "read", requestId, true, "");
        return makeResultResponse(rpcId, schemaJson);
    }

    if (method == "control.ui_tree") {
        if (!debugOn) {
            recordAud(method, "debug", requestId, false, st::kScopeDenied);
            return makeControlErrorResponse(
                rpcId,
                st::kScopeDenied,
                requestId,
                "Method 'control.ui_tree' requires the debug scope.",
                {},
                "Enable debug scope explicitly in config/environment to access control.ui_tree."
            );
        }
        if (!mCallbacks.readUiTreeJson) {
            recordAud(method, "debug", requestId, false, st::kNotReady);
            return makeControlErrorResponse(
                rpcId,
                st::kNotReady,
                requestId,
                "UI tree provider is not available yet.",
                {"control.snapshot"},
                "Use control.snapshot until UI tree inspection is wired."
            );
        }
        std::string raw = mCallbacks.readUiTreeJson();
        if (raw.empty()) {
            recordAud(method, "debug", requestId, false, st::kNotReady);
            return makeControlErrorResponse(
                rpcId,
                st::kNotReady,
                requestId,
                "UI tree snapshot is not ready yet.",
                {"control.wait"},
                "Retry after a frame renders."
            );
        }
        json tree = json::parse(raw, nullptr, false);
        if (tree.is_discarded()) {
            recordAud(method, "debug", requestId, false, st::kInternalError);
            return makeControlErrorResponse(
                rpcId,
                st::kInternalError,
                requestId,
                "UI tree provider returned invalid JSON.",
                {},
                "Inspect server diagnostics."
            );
        }
        recordAud(method, "debug", requestId, true, "");
        return makeResultResponse(rpcId, tree);
    }

    if (method == "control.audit" || method == "control.audit_recent") {
        if (!debugOn) {
            recordAud(method, "debug", requestId, false, st::kScopeDenied);
            return makeControlErrorResponse(
                rpcId,
                st::kScopeDenied,
                requestId,
                std::string("Method '") + method + "' requires the debug scope.",
                {},
                "Enable debug scope explicitly in config/environment to access control.audit."
            );
        }
        std::optional<int> limitOpt;
        std::string        err;
        if (!getOptionalInt(*params, "limit", limitOpt, err)) {
            recordAud(method, "debug", requestId, false, st::kInvalidParams);
            return makeControlErrorResponse(
                rpcId, st::kInvalidParams, requestId, err, {}, "Pass 'limit' as an integer between 1 and 128."
            );
        }
        if (limitOpt.has_value() && (*limitOpt < 1 || static_cast<std::size_t>(*limitOpt) > st::kMaxAuditEntries)) {
            recordAud(method, "debug", requestId, false, st::kInvalidParams);
            return makeControlErrorResponse(
                rpcId,
                st::kInvalidParams,
                requestId,
                "Field 'limit' must be between 1 and 128.",
                {},
                "Clamp 'limit' to 1..128."
            );
        }
        std::size_t const limit = limitOpt.has_value()
                                      ? static_cast<std::size_t>(*limitOpt)
                                      : std::min<std::size_t>(50, st::kMaxAuditEntries);

        auto const entries = mCallbacks.readAudit ? mCallbacks.readAudit() : std::vector<st::ControlAuditEntry>{};
        auto const start   = entries.size() > limit ? entries.size() - limit : 0u;
        json       arr     = json::array();
        for (std::size_t i = start; i < entries.size(); ++i) {
            auto const& e = entries[i];
            arr.push_back({
                {"seq", e.seq},
                {"timestamp", sanitizeUntrustedText(e.timestamp, 64)},
                {"method", sanitizeUntrustedText(e.method, kMaxMethodBytes)},
                {"scope", sanitizeUntrustedText(e.scope, 16)},
                {"request_id", sanitizeUntrustedText(e.requestId, kMaxRequestIdBytes)},
                {"status", sanitizeUntrustedText(e.status, 16)},
                {"error_code", sanitizeUntrustedText(e.errorCode, 48)},
            });
        }
        recordAud(method, "debug", requestId, true, "");
        return makeResultResponse(
            rpcId,
            json{
                {"entries", std::move(arr)},
                {"total", entries.size()},
                {"max_entries", st::kMaxAuditEntries},
            }
        );
    }

    recordAud(method, "rpc", requestId, false, st::kInvalidParams);
    return makeErrorResponse(
        rpcId,
        404,
        -32601,
        st::kInvalidParams,
        requestId,
        std::string("Method not found: ") + method,
        {"rpc.discover"},
        "Call rpc.discover to list supported methods."
    );
}

} // namespace playback::control
