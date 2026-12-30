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
constexpr std::size_t kDefaultListLimit       = 50;
constexpr std::size_t kMaxListLimit           = 128;

std::string pathToUtf8(std::filesystem::path const& path) {
    auto const u8 = path.u8string();
    return std::string(reinterpret_cast<char const*>(u8.data()), u8.size());
}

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

bool containsIgnoreCaseAscii(std::string_view haystack, std::string_view needle) noexcept {
    if (needle.empty()) return true;
    if (haystack.size() < needle.size()) return false;
    auto const limit = haystack.size() - needle.size();
    for (std::size_t i = 0; i <= limit; ++i) {
        if (equalsIgnoreCaseAscii(haystack.substr(i, needle.size()), needle)) {
            return true;
        }
    }
    return false;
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

std::string_view cameraKeyframeModeToString(st::editing::model::CameraKeyframeMode mode) noexcept {
    using Mode = st::editing::model::CameraKeyframeMode;
    switch (mode) {
    case Mode::Interpolated: return "interpolated";
    case Mode::FirstPerson:  return "first_person";
    case Mode::ThirdPerson:  return "third_person";
    default:                 return "interpolated";
    }
}

bool parseCameraKeyframeMode(std::string_view text, st::editing::model::CameraKeyframeMode& out) noexcept {
    using Mode = st::editing::model::CameraKeyframeMode;
    if (equalsIgnoreCaseAscii(text, "interpolated")) {
        out = Mode::Interpolated;
        return true;
    }
    if (equalsIgnoreCaseAscii(text, "first_person")) {
        out = Mode::FirstPerson;
        return true;
    }
    if (equalsIgnoreCaseAscii(text, "third_person")) {
        out = Mode::ThirdPerson;
        return true;
    }
    return false;
}

std::string_view interpolationTypeToString(st::editing::model::CameraInterpolationType type) noexcept {
    using Interp = st::editing::model::CameraInterpolationType;
    switch (type) {
    case Interp::Smooth:      return "smooth";
    case Interp::Linear:      return "linear";
    case Interp::EaseIn:      return "ease_in";
    case Interp::EaseOut:     return "ease_out";
    case Interp::EaseInOut:   return "ease_in_out";
    case Interp::Hold:        return "hold";
    case Interp::Hermite:     return "hermite";
    case Interp::CubicBezier: return "cubic_bezier";
    default:                  return "smooth";
    }
}

bool parseInterpolationType(std::string_view text, st::editing::model::CameraInterpolationType& out) noexcept {
    using Interp = st::editing::model::CameraInterpolationType;
    if (equalsIgnoreCaseAscii(text, "smooth")) {
        out = Interp::Smooth;
        return true;
    }
    if (equalsIgnoreCaseAscii(text, "linear")) {
        out = Interp::Linear;
        return true;
    }
    if (equalsIgnoreCaseAscii(text, "ease_in")) {
        out = Interp::EaseIn;
        return true;
    }
    if (equalsIgnoreCaseAscii(text, "ease_out")) {
        out = Interp::EaseOut;
        return true;
    }
    if (equalsIgnoreCaseAscii(text, "ease_in_out")) {
        out = Interp::EaseInOut;
        return true;
    }
    if (equalsIgnoreCaseAscii(text, "hold")) {
        out = Interp::Hold;
        return true;
    }
    if (equalsIgnoreCaseAscii(text, "hermite")) {
        out = Interp::Hermite;
        return true;
    }
    if (equalsIgnoreCaseAscii(text, "cubic_bezier")) {
        out = Interp::CubicBezier;
        return true;
    }
    return false;
}

bool parseWeatherOverride(std::string_view text, st::editing::model::WeatherOverride& out) noexcept {
    using W = st::editing::model::WeatherOverride;
    if (equalsIgnoreCaseAscii(text, "recorded")) {
        out = W::Recorded;
        return true;
    }
    if (equalsIgnoreCaseAscii(text, "clear")) {
        out = W::Clear;
        return true;
    }
    if (equalsIgnoreCaseAscii(text, "overcast")) {
        out = W::Overcast;
        return true;
    }
    if (equalsIgnoreCaseAscii(text, "rain")) {
        out = W::Rain;
        return true;
    }
    if (equalsIgnoreCaseAscii(text, "snow")) {
        out = W::Snow;
        return true;
    }
    if (equalsIgnoreCaseAscii(text, "thunder")) {
        out = W::Thunder;
        return true;
    }
    return false;
}

json buildCameraKeyframeJson(int tick, st::editing::model::CameraKeyframe const& kf) {
    return json{
        {"tick", tick},
        {"position", {{"x", kf.position.x}, {"y", kf.position.y}, {"z", kf.position.z}}},
        {"yaw", kf.yaw},
        {"pitch", kf.pitch},
        {"roll", kf.roll},
        {"fov", kf.fov},
        {"mode", cameraKeyframeModeToString(kf.mode)},
        {"interpolation", interpolationTypeToString(kf.interpolationType)},
        {"bezier_ctrl1", json::array({kf.bezierCtrl1.x, kf.bezierCtrl1.y})},
        {"bezier_ctrl2", json::array({kf.bezierCtrl2.x, kf.bezierCtrl2.y})},
        {"subject", sanitizeUntrustedText(kf.subject, 128)},
        {"ignore_clip_speed", kf.ignoreClipSpeed},
        {"third_person_custom", kf.thirdPersonCustom},
        {"third_person_distance", kf.thirdPersonDistance},
        {"third_person_yaw", kf.thirdPersonYaw},
        {"third_person_pitch", kf.thirdPersonPitch},
        {"third_person_roll", kf.thirdPersonRoll},
        {"third_person_fov", kf.thirdPersonFov},
        {"third_person_offset",
         {{"x", kf.thirdPersonOffset.x}, {"y", kf.thirdPersonOffset.y}, {"z", kf.thirdPersonOffset.z}}},
        {"third_person_follow_rotation", kf.thirdPersonFollowRotation},
        {"third_person_collide_blocks", kf.thirdPersonCollideBlocks},
        {"look_at_enabled", kf.lookAtEnabled},
        {"look_at_target", sanitizeUntrustedText(kf.lookAtTarget, 128)},
        {"look_at_offset_y", kf.lookAtOffsetY},
    };
}

json buildCameraJson(st::ControlSnapshot const& snap) {
    json out = {
        {"mode", sanitizeUntrustedText(snap.cameraMode, 32)},
        {"active_camera_id", sanitizeUntrustedText(snap.editor.activeCameraId, 128)},
        {"selected_camera_id", sanitizeUntrustedText(snap.editor.selectedCameraId, 128)},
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
        {"frame_seq", snap.frameSeq},
        {"seek_generation", snap.seekGeneration},
        {"load_phase", sanitizeUntrustedText(snap.loadPhase, 64)},
        {"camera_mode", sanitizeUntrustedText(snap.cameraMode, 32)},
        {"editor_visible", snap.editorVisible},
        {"browser_visible", snap.browserVisible},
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
        {"terrain_loads_pending", t.terrainLoadsPending ? json(*t.terrainLoadsPending) : json(nullptr)},
        {"terrain_render_progress", t.terrainRenderProgress ? json(*t.terrainRenderProgress) : json(nullptr)},
        {"top_screen", t.topScreen},
        {"screen_open", t.screenOpen},
        {"scheduled_pop_count", t.scheduledPopCount},
        {"replay_preview", t.replayPreview},
        {"has_active_screen_preview", t.hasActiveScreenPreview},
        {"screen_preview_ticks", t.screenPreviewTicks},
        {"screen_preview_tried_open_tick", t.screenPreviewTriedOpenTick},
        {"screen_preview_close_wait_ticks", t.screenPreviewCloseWaitTicks},
        {"recorded_screen_count", t.recordedScreenCount},
    };
}

json buildPlayerViewJson(st::ReplayPlayerView const& p) {
    return json{
        {"uuid", sanitizeUntrustedText(p.uuid, 64)},
        {"name", sanitizeUntrustedText(p.name, 128)},
        {"recorder", p.recorder},
        {"present", p.present},
        {"x", p.x},
        {"y", p.y},
        {"z", p.z},
        {"sneaking", p.sneaking},
        {"blocking", p.blocking},
        {"using_item", p.usingItem},
        {"on_fire", p.onFire},
        {"sleeping", p.sleeping},
        {"suffocating", p.suffocating},
    };
}

json buildPlayersJson(st::ControlSnapshot const& snap) {
    json players = json::array();
    for (auto const& p : snap.editor.replayPlayers) {
        players.push_back(buildPlayerViewJson(p));
    }
    return json{
        {"players", std::move(players)},
        {"entity_count", snap.editor.replayEntities.size()},
    };
}

json buildReplayListJson(st::ControlSnapshot const& snap, std::size_t limit) {
    auto const& browser     = snap.editor.browser;
    auto const& browserSnap = browser.snapshot;
    json        replays     = json::array();
    std::size_t total       = 0;
    if (browserSnap) {
        total                  = browserSnap->replays.size();
        std::size_t const emit = std::min(total, limit);
        for (std::size_t i = 0; i < emit; ++i) {
            auto const& e = browserSnap->replays[i];
            replays.push_back({
                {"replay_id", sanitizeUntrustedText(e.replayId, 128)},
                {"name", sanitizeUntrustedText(e.displayName(), 128)},
                {"world_name", sanitizeUntrustedText(e.worldName, 128)},
                {"game_version", sanitizeUntrustedText(e.gameVersion, 64)},
                {"protocol_version", e.protocolVersion},
                {"compatibility_mode", core::format::compatibilityModeName(e.compatibilityMode)},
                {"duration_ticks", e.durationTicks},
                {"total_ticks", e.totalTicks},
                {"file_size", static_cast<std::uint64_t>(e.fileSize)},
                {"can_open", e.canOpen},
                {"problem", sanitizeUntrustedText(e.problem, 256)},
                {"path", sanitizeUntrustedText(pathToUtf8(e.path), 512)},
            });
        }
    }
    return json{
        {"revision", snap.revision},
        {"browser_visible", snap.browserVisible},
        {"browser_busy", browser.busy()},
        {"browser_error", sanitizeUntrustedText(browser.error, 256)},
        {"snapshot_revision", browserSnap ? browserSnap->revision : 0u},
        {"total", total},
        {"truncated", total > replays.size()},
        {"replays", std::move(replays)},
    };
}

json buildProjectJson(st::ControlSnapshot const& snap, std::string_view cameraIdFilter) {
    auto const& proj    = snap.editor.project;
    json        cameras = json::array();
    json        tracks  = json::object();
    if (proj) {
        for (auto const& cam : proj->cameras) {
            bool const matchesFilter = cameraIdFilter.empty() || cam.id == cameraIdFilter;
            if (!cameraIdFilter.empty() && !matchesFilter) {
                continue;
            }
            json entry = {
                {"id", sanitizeUntrustedText(cam.id, 128)},
                {"name", sanitizeUntrustedText(cam.name, 128)},
                {"enabled", cam.enabled},
                {"locked", cam.locked},
                {"keyframe_count", cam.keysByTick.size()},
                {"clip_count", cam.clips.size()},
                {"has_shake", cam.shake.has_value()},
            };
            if (!cameraIdFilter.empty()) {
                json kfs = json::array();
                for (auto const& [tick, kf] : cam.keysByTick) {
                    kfs.push_back(buildCameraKeyframeJson(tick, kf));
                }
                entry["keyframes"] = std::move(kfs);
            }
            cameras.push_back(std::move(entry));
        }
        tracks = {
            {"speed",
             {{"present", proj->speedTrack.present},
              {"enabled", proj->speedTrack.enabled},
              {"locked", proj->speedTrack.locked},
              {"keyframe_count", proj->speedTrack.keysByTick.size()}}},
            {"freeze",
             {{"present", proj->freezeTrack.present},
              {"enabled", proj->freezeTrack.enabled},
              {"locked", proj->freezeTrack.locked},
              {"keyframe_count", proj->freezeTrack.keysByTick.size()}}},
            {"timelapse",
             {{"present", proj->timelapseTrack.present},
              {"enabled", proj->timelapseTrack.enabled},
              {"locked", proj->timelapseTrack.locked},
              {"keyframe_count", proj->timelapseTrack.keysByTick.size()}}},
            {"time_of_day",
             {{"present", proj->timeOfDayTrack.present},
              {"enabled", proj->timeOfDayTrack.enabled},
              {"locked", proj->timeOfDayTrack.locked},
              {"keyframe_count", proj->timeOfDayTrack.keysByTick.size()}}},
            {"weather",
             {{"present", proj->weatherTrack.present},
              {"enabled", proj->weatherTrack.enabled},
              {"locked", proj->weatherTrack.locked},
              {"keyframe_count", proj->weatherTrack.keysByTick.size()}}},
            {"audio_track_count", proj->audioTracks.size()},
            {"marker_count", proj->markers.size()},
        };
    }
    return json{
        {"revision", snap.revision},
        {"frame_seq", snap.frameSeq},
        {"has_project", proj != nullptr},
        {"project_name", proj ? sanitizeUntrustedText(proj->projectName, 128) : std::string{}},
        {"active_scene_id", proj ? sanitizeUntrustedText(proj->activeSceneId, 128) : std::string{}},
        {"scene_count", proj ? proj->scenes.size() : 0u},
        {"total_ticks", proj ? proj->totalTicks : snap.editor.totalTicks},
        {"cameras", std::move(cameras)},
        {"tracks", std::move(tracks)},
    };
}

json buildEntitiesJson(st::ControlSnapshot const& snap, std::string_view filter, std::size_t limit) {
    json        players     = json::array();
    std::size_t playerTotal = 0;
    for (auto const& p : snap.editor.replayPlayers) {
        if (!filter.empty() && !containsIgnoreCaseAscii(p.name, filter) && !containsIgnoreCaseAscii(p.uuid, filter)) {
            continue;
        }
        ++playerTotal;
        if (players.size() < limit) {
            players.push_back(buildPlayerViewJson(p));
        }
    }

    json        viewportEntities = json::array();
    std::size_t viewportTotal    = 0;
    for (auto const& e : snap.editor.viewportEntities) {
        if (!filter.empty() && !containsIgnoreCaseAscii(e.label, filter)
            && !containsIgnoreCaseAscii(e.choice, filter)) {
            continue;
        }
        ++viewportTotal;
        if (viewportEntities.size() < limit) {
            viewportEntities.push_back({
                {"choice", sanitizeUntrustedText(e.choice, 128)},
                {"label", sanitizeUntrustedText(e.label, 128)},
                {"x", e.x},
                {"y", e.y},
                {"z", e.z},
                {"height", e.height},
                {"distance", e.distance},
                {"recorder", e.recorder},
                {"player", e.player},
                {"mob", e.mob},
                {"filter", e.filter},
            });
        }
    }

    bool const truncated = (playerTotal > players.size()) || (viewportTotal > viewportEntities.size());
    return json{
        {"revision", snap.revision},
        {"frame_seq", snap.frameSeq},
        {"players", std::move(players)},
        {"player_total", playerTotal},
        {"viewport_entities", std::move(viewportEntities)},
        {"viewport_entity_total", viewportTotal},
        {"entity_count", snap.editor.replayEntities.size()},
        {"truncated", truncated},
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
        {"selected_camera_id", sanitizeUntrustedText(ed.selectedCameraId, 128)},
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
        {"frame_seq", snap.frameSeq},
        {"seek_generation", snap.seekGeneration},
        {"load_phase", sanitizeUntrustedText(snap.loadPhase, 64)},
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
             {"mode", sanitizeUntrustedText(snap.cameraMode, 32)},
             {"active_camera_id", sanitizeUntrustedText(ed.activeCameraId, 128)},
             {"selected_camera_id", sanitizeUntrustedText(ed.selectedCameraId, 128)},
             {"following_recorded_player", ed.followingRecordedPlayer},
             {"follow_third_person", ed.followThirdPerson},
             {"preview_free_view", ed.previewFreeView},
         }},
        {"player_count", ed.replayPlayers.size()},
        {"editor_visible", snap.editorVisible},
        {"browser_visible", snap.browserVisible},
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

void attachPreDispatchBaselines(json& receiptJson, st::ControlSnapshot const* preSnap) {
    if (!preSnap) return;
    receiptJson["pre_dispatch_revision"]        = preSnap->revision;
    receiptJson["pre_dispatch_tick"]            = preSnap->editor.currentTick;
    receiptJson["pre_dispatch_frame_seq"]       = preSnap->frameSeq;
    receiptJson["pre_dispatch_seek_generation"] = preSnap->seekGeneration;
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

bool getOptionalI64(json const& params, char const* key, std::optional<std::int64_t>& out, std::string& outErr) {
    auto const it = params.find(key);
    if (it == params.end() || it->is_null()) return true;
    if (!it->is_number_integer()) {
        outErr = std::string("Field '") + key + "' must be an integer.";
        return false;
    }
    if (it->is_number_unsigned()
        && it->get<std::uint64_t>() > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        outErr = std::string("Field '") + key + "' is out of 64-bit signed integer range.";
        return false;
    }
    out = it->get<std::int64_t>();
    return true;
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
    json const&               params,
    std::string_view          actionName,
    st::EditorAction&         outAction,
    std::string_view&         outScope,
    std::string&              outErr,
    std::vector<std::string>& outValidOptions
) {
    using Type = st::EditorActionType;
    outScope   = "edit";
    outAction  = st::EditorAction{};
    outValidOptions.clear();

    if (actionName == "toggle_pause") {
        outAction.type = Type::TogglePause;
        return true;
    }
    if (actionName == "set_paused") {
        std::optional<bool> paused;
        if (!getOptionalBool(params, "paused", paused, outErr)) {
            outValidOptions = {"paused", "value"};
            return false;
        }
        if (!paused.has_value() && !getOptionalBool(params, "value", paused, outErr)) {
            outValidOptions = {"paused", "value"};
            return false;
        }
        if (!paused.has_value()) {
            outErr          = "Action 'set_paused' requires boolean field 'paused' (or 'value').";
            outValidOptions = {"paused", "value"};
            return false;
        }
        outAction.type  = Type::SetPaused;
        outAction.value = *paused;
        return true;
    }
    if (actionName == "seek") {
        std::optional<int> tick;
        if (!getOptionalInt(params, "tick", tick, outErr)) {
            outValidOptions = {"tick"};
            return false;
        }
        if (!tick.has_value() || *tick < 0) {
            outErr          = "Action 'seek' requires non-negative integer field 'tick'.";
            outValidOptions = {"tick"};
            return false;
        }
        outAction.type = Type::Seek;
        outAction.tick = *tick;
        return true;
    }
    if (actionName == "set_speed") {
        std::optional<double> speed;
        if (!getOptionalDouble(params, "speed", speed, outErr)) {
            outValidOptions = {"speed"};
            return false;
        }
        if (!speed.has_value() || *speed < 0.01 || *speed > 32.0) {
            outErr          = "Action 'set_speed' requires numeric field 'speed' in [0.01, 32.0].";
            outValidOptions = {"speed"};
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
        if (!getOptionalBool(params, "hidden", hidden, outErr)) {
            outValidOptions = {"hidden", "value"};
            return false;
        }
        if (!hidden.has_value() && !getOptionalBool(params, "value", hidden, outErr)) {
            outValidOptions = {"hidden", "value"};
            return false;
        }
        if (!hidden.has_value()) {
            outErr          = "Action 'set_editor_ui_hidden' requires boolean field 'hidden' (or 'value').";
            outValidOptions = {"hidden", "value"};
            return false;
        }
        outAction.type  = Type::SetEditorUiHidden;
        outAction.value = *hidden;
        return true;
    }
    if (actionName == "undo" || actionName == "redo") {
        std::optional<int> steps;
        if (!getOptionalInt(params, "steps", steps, outErr)) {
            outValidOptions = {"steps"};
            return false;
        }
        if (steps.has_value() && *steps < 1) {
            outErr          = "Field 'steps' must be >= 1.";
            outValidOptions = {"steps"};
            return false;
        }
        outAction.type         = (actionName == "undo") ? Type::UndoEditorEdit : Type::RedoEditorEdit;
        outAction.historySteps = steps.has_value() ? static_cast<std::size_t>(*steps) : 1u;
        return true;
    }
    if (actionName == "add_camera") {
        std::string name;
        if (!getOptionalString(params, "name", name, outErr)) {
            outValidOptions = {"name"};
            return false;
        }
        outAction.type = Type::AddFreeCamera;
        outAction.name = sanitizeUntrustedText(name, 128);
        return true;
    }
    if (actionName == "delete_camera" || actionName == "select_camera") {
        std::string id;
        if (!getOptionalString(params, "camera_id", id, outErr)) {
            outValidOptions = {"camera_id", "id"};
            return false;
        }
        if (id.empty() && !getOptionalString(params, "id", id, outErr)) {
            outValidOptions = {"camera_id", "id"};
            return false;
        }
        if (id.empty()) {
            outErr = std::string("Action '") + std::string(actionName) + "' requires non-empty 'camera_id' (or 'id').";
            outValidOptions = {"camera_id", "id"};
            return false;
        }
        outAction.type = (actionName == "delete_camera") ? Type::DeleteCamera : Type::SetPreviewCamera;
        outAction.id   = std::move(id);
        return true;
    }
    if (actionName == "set_follow_recorded_player") {
        std::optional<bool> enabled;
        if (!getOptionalBool(params, "enabled", enabled, outErr)) {
            outValidOptions = {"enabled", "value", "subject_choice", "id"};
            return false;
        }
        if (!enabled.has_value() && !getOptionalBool(params, "value", enabled, outErr)) {
            outValidOptions = {"enabled", "value", "subject_choice", "id"};
            return false;
        }
        std::string subject;
        if (!getOptionalString(params, "subject_choice", subject, outErr)) {
            outValidOptions = {"enabled", "value", "subject_choice", "id"};
            return false;
        }
        if (subject.empty() && !getOptionalString(params, "id", subject, outErr)) {
            outValidOptions = {"enabled", "value", "subject_choice", "id"};
            return false;
        }
        outAction.type  = Type::SetFollowRecordedPlayer;
        outAction.value = enabled.value_or(true);
        outAction.id    = std::move(subject);
        return true;
    }
    if (actionName == "set_follow_third_person") {
        std::optional<bool> enabled;
        if (!getOptionalBool(params, "enabled", enabled, outErr)) {
            outValidOptions = {"enabled", "value"};
            return false;
        }
        if (!enabled.has_value() && !getOptionalBool(params, "value", enabled, outErr)) {
            outValidOptions = {"enabled", "value"};
            return false;
        }
        if (!enabled.has_value()) {
            outErr          = "Action 'set_follow_third_person' requires boolean field 'enabled' (or 'value').";
            outValidOptions = {"enabled", "value"};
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
                outErr          = "Field 'settings' must be an object.";
                outValidOptions = {"settings"};
                return false;
            }
            exporting::ExportSettings s;
            std::string               outputName;
            auto const                settingsFields = std::vector<std::string>{
                "output_name", "start_tick", "end_tick", "resolution_x", "resolution_y"
            };
            if (!getOptionalString(*it, "output_name", outputName, outErr)) {
                outValidOptions = settingsFields;
                return false;
            }
            if (!outputName.empty()) s.outputName = sanitizeUntrustedText(outputName, 128);
            std::optional<int> startTick;
            std::optional<int> endTick;
            std::optional<int> resX;
            std::optional<int> resY;
            if (!getOptionalInt(*it, "start_tick", startTick, outErr)
                || !getOptionalInt(*it, "end_tick", endTick, outErr)
                || !getOptionalInt(*it, "resolution_x", resX, outErr)
                || !getOptionalInt(*it, "resolution_y", resY, outErr)) {
                outValidOptions = settingsFields;
                return false;
            }
            if (startTick.has_value()) {
                if (*startTick < 0) {
                    outErr          = "Field 'settings.start_tick' must be non-negative.";
                    outValidOptions = settingsFields;
                    return false;
                }
                s.startTick = *startTick;
            }
            if (endTick.has_value()) {
                if (*endTick < 0) {
                    outErr          = "Field 'settings.end_tick' must be non-negative.";
                    outValidOptions = settingsFields;
                    return false;
                }
                s.endTick = *endTick;
            }
            if (resX.has_value()) {
                if (*resX < 0 || static_cast<std::uint32_t>(*resX) > exporting::MaxExportResolution) {
                    outErr          = "Field 'settings.resolution_x' is out of range.";
                    outValidOptions = settingsFields;
                    return false;
                }
                s.resolutionX = static_cast<std::uint32_t>(*resX);
            }
            if (resY.has_value()) {
                if (*resY < 0 || static_cast<std::uint32_t>(*resY) > exporting::MaxExportResolution) {
                    outErr          = "Field 'settings.resolution_y' is out of range.";
                    outValidOptions = settingsFields;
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
        if (!getOptionalString(params, "path", path, outErr)) {
            outValidOptions = {"path"};
            return false;
        }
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
        if (!getOptionalString(params, "replay_id", replayId, outErr)) {
            outValidOptions = {"replay_id", "path"};
            return false;
        }
        if (!getOptionalString(params, "path", path, outErr)) {
            outValidOptions = {"replay_id", "path"};
            return false;
        }
        if (replayId.empty() && path.empty()) {
            outErr          = "Action 'open_replay' requires non-empty 'replay_id' or 'path'.";
            outValidOptions = {"replay_id", "path"};
            return false;
        }
        outAction.type     = Type::OpenReplay;
        outAction.replayId = std::move(replayId);
        if (!path.empty()) outAction.path = std::filesystem::path(path);
        return true;
    }
    if (actionName == "teleport_to_recorded_player") {
        std::string subject;
        if (!getOptionalString(params, "subject_choice", subject, outErr)) {
            outValidOptions = {"subject_choice", "id"};
            return false;
        }
        if (subject.empty() && !getOptionalString(params, "id", subject, outErr)) {
            outValidOptions = {"subject_choice", "id"};
            return false;
        }
        outAction.type = Type::TeleportToRecordedPlayer;
        outAction.id   = std::move(subject);
        return true;
    }

    outErr          = std::string("Unsupported action: ") + sanitizeUntrustedText(actionName, 64);
    outValidOptions = supportedDispatchActions();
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
                      {"duration_ticks",
                       json{{"type", "integer"},
                            {"minimum", st::editing::model::MinFreezeDelayTicks},
                            {"maximum", st::editing::model::MaxFreezeDelayTicks}}},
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
                      {"output_ticks",
                       json{{"type", "integer"},
                            {"minimum", st::editing::model::MinTimelapseOutputTicks},
                            {"maximum", st::editing::model::MaxTimelapseOutputTicks}}},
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
                      {"ticks",
                       json{{"type", "integer"},
                            {"minimum", st::editing::model::MinTimeOfDayTicks},
                            {"maximum", st::editing::model::MaxTimeOfDayTicks}}},
                      {"interpolation",
                       json{{"type", "string"},
                            {"enum", json::array({"smooth", "linear", "ease_in", "ease_out", "ease_in_out", "hold", "hermite", "cubic_bezier"})}}},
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
                      {"weather", json{{"type", "string"}, {"enum", json::array({"recorded", "clear", "overcast", "rain", "snow", "thunder"})}}},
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
        {{"name", "state.project"}, {"scope", "read"}, {"summary", "Read structured project summary (cameras, tracks, total_ticks, revision, frame_seq)."}},
        {{"name", "state.entities"}, {"scope", "read"}, {"summary", "Read sanitized players and viewport entities with optional filter and limit."}},
        {{"name", "replay.list"}, {"scope", "read"}, {"summary", "List sanitized replay browser entries with limit (1..128)."}},
        {{"name", "control.dispatch"}, {"scope", "edit|export"}, {"summary", "Dispatch a typed editor/replay/export command."}},
        {{"name", "edit.keyframe.upsert"}, {"scope", "edit"}, {"summary", "Upsert a camera keyframe at camera_id + tick (AddCameraKeyframe)."}},
        {{"name", "edit.track.set_keyframe"}, {"scope", "edit"}, {"summary", "Set or upsert a keyframe on speed, freeze, timelapse, time_of_day, or weather track."}},
        {{"name", "control.receipt"}, {"scope", "read"}, {"summary", "Query a command receipt by request_id."}},
        {{"name", "control.wait"}, {"scope", "read"}, {"summary", "Wait up to timeout_ms (max 15000) for state or receipt predicates."}},
        {{"name", "export.status"}, {"scope", "read"}, {"summary", "Read current export status snapshot."}},
        {{"name", "export.cancel"}, {"scope", "export"}, {"summary", "Request cancellation of the active export job."}},
        {{"name", "recording.status"}, {"scope", "read"}, {"summary", "Read current recording UI visibility and activity flags."}},
        {{"name", "schema.list_keyframe_types"}, {"scope", "read"}, {"summary", "List supported keyframe track types."}},
        {{"name", "schema.describe_keyframe_type"}, {"scope", "read"}, {"summary", "Describe JSON Schema and Merge Patch rules for a keyframe type."}},
        {{"name", "control.ui_tree"}, {"scope", "debug"}, {"summary", "Read on-demand semantic UI tree snapshot (debug scope)."}},
        {{"name", "control.audit"}, {"scope", "debug"}, {"summary", "Read recent redacted control audit entries (debug scope)."}},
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

bool getOptionalVec3(json const& params, char const* key, st::editing::model::Vec3& out, bool& present, std::string& outErr) {
    present = false;
    auto const it = params.find(key);
    if (it == params.end() || it->is_null()) return true;
    if (!it->is_object()) {
        outErr = std::string("Field '") + key + "' must be an object with numeric x, y, z.";
        return false;
    }
    auto const readComp = [&](char const* comp, float& target) -> bool {
        auto const cit = it->find(comp);
        if (cit == it->end() || cit->is_null()) return true;
        if (!cit->is_number() || !std::isfinite(cit->get<double>())) {
            outErr = std::string("Field '") + key + "." + comp + "' must be a finite number.";
            return false;
        }
        target = static_cast<float>(cit->get<double>());
        return true;
    };
    if (!readComp("x", out.x) || !readComp("y", out.y) || !readComp("z", out.z)) {
        return false;
    }
    present = true;
    return true;
}

bool getOptionalVec2Array(json const& params, char const* key, st::editing::model::Vec2& out, bool& present, std::string& outErr) {
    present = false;
    auto const it = params.find(key);
    if (it == params.end() || it->is_null()) return true;
    if (!it->is_array() || it->size() != 2 || !(*it)[0].is_number() || !(*it)[1].is_number()) {
        outErr = std::string("Field '") + key + "' must be a 2-element numeric array [x, y].";
        return false;
    }
    double const x = (*it)[0].get<double>();
    double const y = (*it)[1].get<double>();
    if (!std::isfinite(x) || !std::isfinite(y)) {
        outErr = std::string("Field '") + key + "' elements must be finite numbers.";
        return false;
    }
    out.x   = static_cast<float>(x);
    out.y   = static_cast<float>(y);
    present = true;
    return true;
}

bool applyCameraKeyframePatch(
    json const&                         params,
    st::editing::model::CameraKeyframe& kf,
    std::string&                        outErr,
    std::vector<std::string>&           outValidOptions
) {
    static std::vector<std::string> const kCameraKfFields = {
        "camera_id",
        "tick",
        "position",
        "yaw",
        "pitch",
        "roll",
        "fov",
        "mode",
        "interpolation",
        "bezier_ctrl1",
        "bezier_ctrl2",
        "subject",
        "ignore_clip_speed",
        "third_person_custom",
        "third_person_distance",
        "third_person_yaw",
        "third_person_pitch",
        "third_person_roll",
        "third_person_fov",
        "third_person_offset",
        "third_person_follow_rotation",
        "third_person_collide_blocks",
        "look_at_enabled",
        "look_at_target",
        "look_at_offset_y",
    };

    bool hasPos = false;
    if (!getOptionalVec3(params, "position", kf.position, hasPos, outErr)) {
        outValidOptions = kCameraKfFields;
        return false;
    }
    std::optional<double> num;
    if (!getOptionalDouble(params, "yaw", num, outErr)) { outValidOptions = kCameraKfFields; return false; }
    if (num) kf.yaw = static_cast<float>(*num);
    num.reset();
    if (!getOptionalDouble(params, "pitch", num, outErr)) { outValidOptions = kCameraKfFields; return false; }
    if (num) kf.pitch = static_cast<float>(*num);
    num.reset();
    if (!getOptionalDouble(params, "roll", num, outErr)) { outValidOptions = kCameraKfFields; return false; }
    if (num) kf.roll = static_cast<float>(*num);
    num.reset();
    if (!getOptionalDouble(params, "fov", num, outErr)) { outValidOptions = kCameraKfFields; return false; }
    if (num) {
        if (*num < 1.0 || *num > 170.0) {
            outErr          = "Field 'fov' must be in [1, 170].";
            outValidOptions = {"fov"};
            return false;
        }
        kf.fov = static_cast<float>(*num);
    }

    if (auto const it = params.find("mode"); it != params.end() && !it->is_null()) {
        if (!it->is_string() || !parseCameraKeyframeMode(it->get_ref<std::string const&>(), kf.mode)) {
            outErr          = "Field 'mode' must be 'interpolated', 'first_person', or 'third_person'.";
            outValidOptions = {"interpolated", "first_person", "third_person"};
            return false;
        }
    }
    if (auto const it = params.find("interpolation"); it != params.end() && !it->is_null()) {
        if (!it->is_string() || !parseInterpolationType(it->get_ref<std::string const&>(), kf.interpolationType)) {
            outErr = "Field 'interpolation' must be a valid interpolation type.";
            outValidOptions = {
                "smooth", "linear", "ease_in", "ease_out", "ease_in_out", "hold", "hermite", "cubic_bezier"
            };
            return false;
        }
    }

    bool hasCtrl = false;
    if (!getOptionalVec2Array(params, "bezier_ctrl1", kf.bezierCtrl1, hasCtrl, outErr)
        || !getOptionalVec2Array(params, "bezier_ctrl2", kf.bezierCtrl2, hasCtrl, outErr)) {
        outValidOptions = kCameraKfFields;
        return false;
    }

    if (auto const it = params.find("subject"); it != params.end()) {
        if (it->is_null()) {
            kf.subject.clear();
        } else if (it->is_string()) {
            kf.subject = sanitizeUntrustedText(it->get_ref<std::string const&>(), 128);
        } else {
            outErr          = "Field 'subject' must be a string or null.";
            outValidOptions = kCameraKfFields;
            return false;
        }
    }

    std::optional<bool> flag;
    if (!getOptionalBool(params, "ignore_clip_speed", flag, outErr)) { outValidOptions = kCameraKfFields; return false; }
    if (flag) kf.ignoreClipSpeed = *flag;
    flag.reset();
    if (!getOptionalBool(params, "third_person_custom", flag, outErr)) { outValidOptions = kCameraKfFields; return false; }
    if (flag) kf.thirdPersonCustom = *flag;
    flag.reset();
    if (!getOptionalBool(params, "third_person_follow_rotation", flag, outErr)) {
        outValidOptions = kCameraKfFields;
        return false;
    }
    if (flag) kf.thirdPersonFollowRotation = *flag;
    flag.reset();
    if (!getOptionalBool(params, "third_person_collide_blocks", flag, outErr)) {
        outValidOptions = kCameraKfFields;
        return false;
    }
    if (flag) kf.thirdPersonCollideBlocks = *flag;
    flag.reset();
    if (!getOptionalBool(params, "look_at_enabled", flag, outErr)) { outValidOptions = kCameraKfFields; return false; }
    if (flag) kf.lookAtEnabled = *flag;

    num.reset();
    if (!getOptionalDouble(params, "third_person_distance", num, outErr)) { outValidOptions = kCameraKfFields; return false; }
    if (num) kf.thirdPersonDistance = static_cast<float>(*num);
    num.reset();
    if (!getOptionalDouble(params, "third_person_yaw", num, outErr)) { outValidOptions = kCameraKfFields; return false; }
    if (num) kf.thirdPersonYaw = static_cast<float>(*num);
    num.reset();
    if (!getOptionalDouble(params, "third_person_pitch", num, outErr)) { outValidOptions = kCameraKfFields; return false; }
    if (num) kf.thirdPersonPitch = static_cast<float>(*num);
    num.reset();
    if (!getOptionalDouble(params, "third_person_roll", num, outErr)) { outValidOptions = kCameraKfFields; return false; }
    if (num) kf.thirdPersonRoll = static_cast<float>(*num);
    num.reset();
    if (!getOptionalDouble(params, "third_person_fov", num, outErr)) { outValidOptions = kCameraKfFields; return false; }
    if (num) {
        if (*num < 1.0 || *num > 170.0) {
            outErr          = "Field 'third_person_fov' must be in [1, 170].";
            outValidOptions = {"third_person_fov"};
            return false;
        }
        kf.thirdPersonFov = static_cast<float>(*num);
    }
    if (!getOptionalVec3(params, "third_person_offset", kf.thirdPersonOffset, hasPos, outErr)) {
        outValidOptions = kCameraKfFields;
        return false;
    }

    if (auto const it = params.find("look_at_target"); it != params.end()) {
        if (it->is_null()) {
            kf.lookAtTarget.clear();
        } else if (it->is_string()) {
            kf.lookAtTarget = sanitizeUntrustedText(it->get_ref<std::string const&>(), 128);
        } else {
            outErr          = "Field 'look_at_target' must be a string or null.";
            outValidOptions = kCameraKfFields;
            return false;
        }
    }
    num.reset();
    if (!getOptionalDouble(params, "look_at_offset_y", num, outErr)) { outValidOptions = kCameraKfFields; return false; }
    if (num) kf.lookAtOffsetY = static_cast<float>(*num);

    return true;
}

bool parseLimitParam(json const& params, std::size_t& outLimit, std::string& outErr) {
    std::optional<int> limitOpt;
    if (!getOptionalInt(params, "limit", limitOpt, outErr)) {
        return false;
    }
    if (limitOpt.has_value() && (*limitOpt < 1 || static_cast<std::size_t>(*limitOpt) > kMaxListLimit)) {
        outErr = "Field 'limit' must be between 1 and 128.";
        return false;
    }
    outLimit = limitOpt.has_value() ? static_cast<std::size_t>(*limitOpt) : kDefaultListLimit;
    return true;
}

struct WaitPredicates {
    std::optional<std::uint64_t> minRevision;
    std::optional<std::int64_t>  minTick;
    std::optional<std::int64_t>  maxTick;
    std::optional<std::int64_t>  exactTick;
    std::optional<std::uint64_t> afterFrameSeq;
    std::optional<std::uint64_t> afterSeekGeneration;
    std::optional<bool>          paused;
    std::optional<bool>          settled;
    std::optional<bool>          seekPending;
    std::optional<bool>          exportActive;
    std::optional<bool>          replayActive;
    std::optional<bool>          editorVisible;
    std::optional<bool>          browserVisible;
    std::optional<bool>          screenPreviewClosed;
    std::optional<std::string>   loadPhase;

    [[nodiscard]] bool hasAny() const noexcept {
        return minRevision.has_value() || minTick.has_value() || maxTick.has_value() || exactTick.has_value()
            || afterFrameSeq.has_value() || afterSeekGeneration.has_value() || paused.has_value()
            || settled.has_value() || seekPending.has_value() || exportActive.has_value()
            || replayActive.has_value() || editorVisible.has_value() || browserVisible.has_value()
            || screenPreviewClosed.has_value() || loadPhase.has_value();
    }
};

bool evaluateWaitPredicates(st::ControlSnapshot const& snap, WaitPredicates const& pred) noexcept {
    auto const tick = static_cast<std::int64_t>(snap.editor.currentTick);
    if (pred.minRevision.has_value() && snap.revision < *pred.minRevision) return false;
    if (pred.minTick.has_value() && tick < *pred.minTick) return false;
    if (pred.maxTick.has_value() && tick > *pred.maxTick) return false;
    if (pred.exactTick.has_value() && tick != *pred.exactTick) return false;
    if (pred.afterFrameSeq.has_value() && snap.frameSeq <= *pred.afterFrameSeq) return false;
    if (pred.afterSeekGeneration.has_value() && snap.seekGeneration <= *pred.afterSeekGeneration) return false;
    if (pred.paused.has_value() && snap.replayPaused != *pred.paused) return false;
    if (pred.settled.has_value() && snap.telemetry.replaySettled != *pred.settled) return false;
    if (pred.seekPending.has_value() && snap.editor.seekPending != *pred.seekPending) return false;
    if (pred.exportActive.has_value() && snap.exportActive != *pred.exportActive) return false;
    if (pred.replayActive.has_value() && snap.replayActive != *pred.replayActive) return false;
    if (pred.editorVisible.has_value() && snap.editorVisible != *pred.editorVisible) return false;
    if (pred.browserVisible.has_value() && snap.browserVisible != *pred.browserVisible) return false;
    if (pred.loadPhase.has_value() && snap.loadPhase != *pred.loadPhase) return false;
    if (pred.screenPreviewClosed.has_value()) {
        bool const isClosed = !snap.telemetry.hasActiveScreenPreview && !snap.telemetry.waitingForScreenClose;
        if (isClosed != *pred.screenPreviewClosed) return false;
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

        auto const preSnap = mCallbacks.readSnapshot ? mCallbacks.readSnapshot() : nullptr;
        auto const receipt = mCallbacks.dispatchCommand(std::move(env));
        json       receiptJson = buildReceiptJson(receipt);
        attachPreDispatchBaselines(receiptJson, preSnap.get());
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
                {"receipt", std::move(receiptJson)},
            };
            recordAud(auditMethod, scope, requestId, false, code);
            return makeControlErrorResponse(
                rpcId, code, requestId, reason, validOpts, nextAction, &extra
            );
        }

        recordAud(auditMethod, scope, requestId, true, "");
        return makeResultResponse(rpcId, receiptJson);
    };

    // --- Method routing ---

    if (method == "rpc.discover") {
        auto const snap = mCallbacks.readSnapshot ? mCallbacks.readSnapshot() : nullptr;
        recordAud(method, "read", requestId, true, "");
        return makeResultResponse(rpcId, buildDiscoverJson(snap.get(), debugOn));
    }

    if (method == "control.snapshot") {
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
                {"frame_seq", snap->frameSeq},
                {"seek_generation", snap->seekGeneration},
                {"load_phase", sanitizeUntrustedText(snap->loadPhase, 64)},
                {"editor_visible", snap->editorVisible},
                {"browser_visible", snap->browserVisible},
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

    if (method == "replay.list") {
        if (!mCallbacks.readSnapshot) {
            recordAud(method, "read", requestId, false, st::kNotReady);
            return makeControlErrorResponse(rpcId, st::kNotReady, requestId, "Snapshot source is not ready.");
        }
        std::size_t limit = kDefaultListLimit;
        std::string err;
        if (!parseLimitParam(*params, limit, err)) {
            recordAud(method, "read", requestId, false, st::kInvalidParams);
            return makeControlErrorResponse(
                rpcId, st::kInvalidParams, requestId, err, {"limit"}, "Pass 'limit' as an integer between 1 and 128."
            );
        }
        auto const snap = mCallbacks.readSnapshot();
        if (!snap) {
            recordAud(method, "read", requestId, false, st::kNotReady);
            return makeControlErrorResponse(
                rpcId, st::kNotReady, requestId, "No control snapshot has been published yet."
            );
        }
        recordAud(method, "read", requestId, true, "");
        return makeResultResponse(rpcId, buildReplayListJson(*snap, limit));
    }

    if (method == "state.project") {
        if (!mCallbacks.readSnapshot) {
            recordAud(method, "read", requestId, false, st::kNotReady);
            return makeControlErrorResponse(rpcId, st::kNotReady, requestId, "Snapshot source is not ready.");
        }
        std::string cameraId;
        std::string err;
        if (!getOptionalString(*params, "camera_id", cameraId, err)) {
            recordAud(method, "read", requestId, false, st::kInvalidParams);
            return makeControlErrorResponse(
                rpcId, st::kInvalidParams, requestId, err, {"camera_id"}, "Pass 'camera_id' as a string."
            );
        }
        auto const snap = mCallbacks.readSnapshot();
        if (!snap) {
            recordAud(method, "read", requestId, false, st::kNotReady);
            return makeControlErrorResponse(
                rpcId, st::kNotReady, requestId, "No control snapshot has been published yet."
            );
        }
        recordAud(method, "read", requestId, true, "");
        return makeResultResponse(rpcId, buildProjectJson(*snap, cameraId));
    }

    if (method == "state.entities") {
        if (!mCallbacks.readSnapshot) {
            recordAud(method, "read", requestId, false, st::kNotReady);
            return makeControlErrorResponse(rpcId, st::kNotReady, requestId, "Snapshot source is not ready.");
        }
        std::string filter;
        std::size_t limit = kDefaultListLimit;
        std::string err;
        if (!getOptionalString(*params, "filter", filter, err)) {
            recordAud(method, "read", requestId, false, st::kInvalidParams);
            return makeControlErrorResponse(
                rpcId, st::kInvalidParams, requestId, err, {"filter", "limit"}, "Pass 'filter' as a string."
            );
        }
        if (!parseLimitParam(*params, limit, err)) {
            recordAud(method, "read", requestId, false, st::kInvalidParams);
            return makeControlErrorResponse(
                rpcId, st::kInvalidParams, requestId, err, {"filter", "limit"}, "Pass 'limit' as an integer between 1 and 128."
            );
        }
        auto const snap = mCallbacks.readSnapshot();
        if (!snap) {
            recordAud(method, "read", requestId, false, st::kNotReady);
            return makeControlErrorResponse(
                rpcId, st::kNotReady, requestId, "No control snapshot has been published yet."
            );
        }
        recordAud(method, "read", requestId, true, "");
        return makeResultResponse(rpcId, buildEntitiesJson(*snap, filter, limit));
    }

    if (method == "edit.keyframe.upsert") {
        std::string        cameraId;
        std::optional<int> tick;
        std::string        err;
        if (!getOptionalString(*params, "camera_id", cameraId, err)
            || (cameraId.empty() && !getOptionalString(*params, "id", cameraId, err))) {
            recordAud(method, "edit", requestId, false, st::kInvalidParams);
            return makeControlErrorResponse(
                rpcId, st::kInvalidParams, requestId, err, {"camera_id", "id", "tick"}, "Provide 'camera_id' and 'tick'."
            );
        }
        if (cameraId.empty()) {
            recordAud(method, "edit", requestId, false, st::kInvalidParams);
            return makeControlErrorResponse(
                rpcId,
                st::kInvalidParams,
                requestId,
                "Field 'camera_id' (or 'id') is required and must be a non-empty string.",
                {"camera_id", "id", "tick"},
                "Query state.project to list valid camera IDs."
            );
        }
        if (!getOptionalInt(*params, "tick", tick, err) || !tick.has_value() || *tick < 0) {
            recordAud(method, "edit", requestId, false, st::kInvalidParams);
            return makeControlErrorResponse(
                rpcId,
                st::kInvalidParams,
                requestId,
                err.empty() ? "Field 'tick' is required and must be a non-negative integer." : err,
                {"tick"},
                "Provide a non-negative integer 'tick'."
            );
        }

        st::editing::model::CameraKeyframe kf;
        if (auto const snap = mCallbacks.readSnapshot ? mCallbacks.readSnapshot() : nullptr;
            snap && snap->editor.project) {
            auto const& cameras = snap->editor.project->cameras;
            auto const  camIt   = std::find_if(cameras.begin(), cameras.end(), [&](auto const& cam) {
                return cam.id == cameraId;
            });
            if (camIt == cameras.end()) {
                std::vector<std::string> cameraIds;
                cameraIds.reserve(cameras.size());
                for (auto const& cam : cameras) {
                    cameraIds.push_back(sanitizeUntrustedText(cam.id, 128));
                }
                recordAud(method, "edit", requestId, false, st::kInvalidParams);
                return makeControlErrorResponse(
                    rpcId,
                    st::kInvalidParams,
                    requestId,
                    std::string("Camera not found: ") + sanitizeUntrustedText(cameraId, 128),
                    cameraIds,
                    "Query state.project to list valid camera IDs."
                );
            }
            if (camIt->locked) {
                recordAud(method, "edit", requestId, false, st::kInvalidParams);
                return makeControlErrorResponse(
                    rpcId,
                    st::kInvalidParams,
                    requestId,
                    std::string("Camera is locked: ") + sanitizeUntrustedText(cameraId, 128),
                    {"control.dispatch"},
                    "Unlock the camera before modifying its keyframes."
                );
            }
            if (auto const it = camIt->keysByTick.find(*tick); it != camIt->keysByTick.end()) {
                kf = it->second;
            }
        }
        std::vector<std::string> validOptions;
        if (!applyCameraKeyframePatch(*params, kf, err, validOptions)) {
            recordAud(method, "edit", requestId, false, st::kInvalidParams);
            return makeControlErrorResponse(
                rpcId,
                st::kInvalidParams,
                requestId,
                err,
                validOptions,
                "Fix the invalid camera keyframe field and retry."
            );
        }

        st::EditorAction action;
        action.type     = st::EditorActionType::AddCameraKeyframe;
        action.id       = std::move(cameraId);
        action.tick     = *tick;
        action.keyframe = std::move(kf);
        return dispatchEnvelope(std::move(action), "edit", method);
    }

    if (method == "edit.track.set_keyframe") {
        std::string        track;
        std::optional<int> tick;
        std::string        err;
        if (!getOptionalString(*params, "track", track, err)
            || (track.empty() && !getOptionalString(*params, "type_id", track, err))) {
            recordAud(method, "edit", requestId, false, st::kInvalidParams);
            return makeControlErrorResponse(
                rpcId,
                st::kInvalidParams,
                requestId,
                err,
                {"speed", "freeze", "timelapse", "time_of_day", "weather"},
                "Provide 'track' (or 'type_id') and 'tick'."
            );
        }
        if (track.empty()) {
            recordAud(method, "edit", requestId, false, st::kInvalidParams);
            return makeControlErrorResponse(
                rpcId,
                st::kInvalidParams,
                requestId,
                "Field 'track' (or 'type_id') is required.",
                {"speed", "freeze", "timelapse", "time_of_day", "weather"},
                "Choose one of the supported track names."
            );
        }
        if (!getOptionalInt(*params, "tick", tick, err) || !tick.has_value() || *tick < 0) {
            recordAud(method, "edit", requestId, false, st::kInvalidParams);
            return makeControlErrorResponse(
                rpcId,
                st::kInvalidParams,
                requestId,
                err.empty() ? "Field 'tick' is required and must be a non-negative integer." : err,
                {"tick"},
                "Provide a non-negative integer 'tick'."
            );
        }

        auto const snap = mCallbacks.readSnapshot ? mCallbacks.readSnapshot() : nullptr;
        auto const proj = snap ? snap->editor.project : nullptr;

        int resolvedTick = *tick;
        if (proj) {
            resolvedTick = std::clamp(resolvedTick, 0, std::max(0, proj->totalTicks));
        } else if (snap) {
            resolvedTick = std::clamp(resolvedTick, 0, std::max(0, snap->editor.totalTicks));
        }

        st::EditorAction action;
        action.tick = resolvedTick;

        if (track == "speed") {
            std::optional<double> val;
            if (!getOptionalDouble(*params, "value", val, err)
                || (!val.has_value() && !getOptionalDouble(*params, "speed", val, err))
                || !val.has_value() || *val < 0.01 || *val > 32.0) {
                recordAud(method, "edit", requestId, false, st::kInvalidParams);
                return makeControlErrorResponse(
                    rpcId,
                    st::kInvalidParams,
                    requestId,
                    err.empty() ? "Track 'speed' requires numeric field 'value' (or 'speed') in [0.01, 32.0]." : err,
                    {"value", "speed"},
                    "Provide a finite number in [0.01, 32.0]."
                );
            }
            action.type       = st::EditorActionType::SetSpeedKeyframeValue;
            action.speedValue = static_cast<float>(*val);
            return dispatchEnvelope(std::move(action), "edit", method);
        }
        if (track == "freeze") {
            std::optional<bool> enabled;
            if (!getOptionalBool(*params, "enabled", enabled, err)
                || (!enabled.has_value() && !getOptionalBool(*params, "frozen", enabled, err))
                || !enabled.has_value()) {
                recordAud(method, "edit", requestId, false, st::kInvalidParams);
                return makeControlErrorResponse(
                    rpcId,
                    st::kInvalidParams,
                    requestId,
                    err.empty() ? "Track 'freeze' requires boolean field 'enabled' (or 'frozen')." : err,
                    {"enabled", "frozen", "duration_ticks", "frozen_delay"},
                    "Provide boolean 'enabled' (or 'frozen') and optional integer 'duration_ticks' in [0, 10]."
                );
            }
            std::optional<int> delay;
            if (!getOptionalInt(*params, "duration_ticks", delay, err)
                || (!delay.has_value() && !getOptionalInt(*params, "frozen_delay", delay, err))) {
                recordAud(method, "edit", requestId, false, st::kInvalidParams);
                return makeControlErrorResponse(
                    rpcId,
                    st::kInvalidParams,
                    requestId,
                    err,
                    {"enabled", "frozen", "duration_ticks", "frozen_delay"},
                    "Provide optional integer 'duration_ticks' in [0, 10]."
                );
            }
            if (delay.has_value()
                && (*delay < st::editing::model::MinFreezeDelayTicks
                    || *delay > st::editing::model::MaxFreezeDelayTicks)) {
                recordAud(method, "edit", requestId, false, st::kInvalidParams);
                return makeControlErrorResponse(
                    rpcId,
                    st::kInvalidParams,
                    requestId,
                    "Field 'duration_ticks' must be between 0 and 10.",
                    {"duration_ticks", "frozen_delay"},
                    "Clamp duration_ticks to [0, 10]."
                );
            }
            int resolvedDelay = 0;
            if (delay.has_value()) {
                resolvedDelay = *delay;
            } else if (proj) {
                if (auto const it = proj->freezeTrack.keysByTick.find(resolvedTick);
                    it != proj->freezeTrack.keysByTick.end()) {
                    resolvedDelay = it->second.frozenDelay;
                }
            }
            action.type  = st::EditorActionType::SetFreezeKeyframe;
            action.value = *enabled;
            action.kind  = resolvedDelay;
            return dispatchEnvelope(std::move(action), "edit", method);
        }
        if (track == "timelapse") {
            std::optional<int> outputTicks;
            if (!getOptionalInt(*params, "output_ticks", outputTicks, err) || !outputTicks.has_value()
                || *outputTicks < st::editing::model::MinTimelapseOutputTicks
                || *outputTicks > st::editing::model::MaxTimelapseOutputTicks) {
                recordAud(method, "edit", requestId, false, st::kInvalidParams);
                return makeControlErrorResponse(
                    rpcId,
                    st::kInvalidParams,
                    requestId,
                    err.empty() ? "Track 'timelapse' requires integer field 'output_ticks' in [0, 1728000]." : err,
                    {"output_ticks"},
                    "Provide non-negative integer 'output_ticks'."
                );
            }
            action.type          = st::EditorActionType::SetTimelapseKeyframeOutputTicks;
            action.secondaryTick = *outputTicks;
            return dispatchEnvelope(std::move(action), "edit", method);
        }
        if (track == "time_of_day") {
            std::optional<int> todTicks;
            if (!getOptionalInt(*params, "ticks", todTicks, err)
                || (!todTicks.has_value() && !getOptionalInt(*params, "time_of_day", todTicks, err))
                || !todTicks.has_value()
                || *todTicks < st::editing::model::MinTimeOfDayTicks
                || *todTicks > st::editing::model::MaxTimeOfDayTicks) {
                recordAud(method, "edit", requestId, false, st::kInvalidParams);
                return makeControlErrorResponse(
                    rpcId,
                    st::kInvalidParams,
                    requestId,
                    err.empty() ? "Track 'time_of_day' requires integer field 'ticks' (or 'time_of_day') in [0, 240000]." : err,
                    {"ticks", "time_of_day", "interpolation"},
                    "Provide integer 'ticks' in [0, 240000]."
                );
            }
            std::optional<st::editing::model::CameraInterpolationType> interp;
            st::editing::model::CameraInterpolationType                parsed =
                st::editing::model::CameraInterpolationType::Linear;
            std::string interpStr;
            bool const  okInterp = getOptionalString(*params, "interpolation", interpStr, err)
                                && (interpStr.empty() || parseInterpolationType(interpStr, parsed));
            if (!okInterp) {
                recordAud(method, "edit", requestId, false, st::kInvalidParams);
                return makeControlErrorResponse(
                    rpcId,
                    st::kInvalidParams,
                    requestId,
                    err.empty() ? "Field 'interpolation' must be a valid interpolation type." : err,
                    {"smooth", "linear", "ease_in", "ease_out", "ease_in_out", "hold", "hermite", "cubic_bezier"},
                    "Provide a valid interpolation type."
                );
            }
            if (!interpStr.empty()) interp = parsed;
            action.type          = st::EditorActionType::AddTimeOfDayKeyframe;
            action.secondaryTick = *todTicks;
            action.interpolation = interp;
            return dispatchEnvelope(std::move(action), "edit", method);
        }
        if (track == "weather") {
            std::string weatherStr;
            st::editing::model::WeatherOverride weather = st::editing::model::WeatherOverride::Clear;
            if (!getOptionalString(*params, "weather", weatherStr, err) || weatherStr.empty()
                || !parseWeatherOverride(weatherStr, weather)) {
                recordAud(method, "edit", requestId, false, st::kInvalidParams);
                return makeControlErrorResponse(
                    rpcId,
                    st::kInvalidParams,
                    requestId,
                    err.empty() ? "Track 'weather' requires valid string field 'weather'." : err,
                    {"recorded", "clear", "overcast", "rain", "snow", "thunder"},
                    "Provide one of the valid weather override values."
                );
            }
            action.type = st::EditorActionType::AddWeatherKeyframe;
            action.kind = static_cast<int>(weather);
            return dispatchEnvelope(std::move(action), "edit", method);
        }

        recordAud(method, "edit", requestId, false, st::kInvalidParams);
        return makeControlErrorResponse(
            rpcId,
            st::kInvalidParams,
            requestId,
            std::string("Unsupported track: ") + sanitizeUntrustedText(track, 64),
            {"speed", "freeze", "timelapse", "time_of_day", "weather"},
            "Choose one of the supported track names."
        );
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
        st::EditorAction         action;
        std::string_view         scope = "edit";
        std::vector<std::string> validOptions;
        if (!parseDispatchAction(*params, actionName, action, scope, err, validOptions)) {
            bool const unknownAction = err.starts_with("Unsupported action:");
            recordAud(method, scope, requestId, false, st::kInvalidParams);
            return makeControlErrorResponse(
                rpcId,
                st::kInvalidParams,
                requestId,
                err,
                validOptions,
                unknownAction
                    ? std::string("Provide one of the supported action names.")
                    : std::string("Provide valid parameter fields for action '")
                          + sanitizeUntrustedText(actionName, 64) + "'."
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

        std::string        err;
        std::optional<int> timeoutOpt;
        std::optional<int> pollOpt;
        WaitPredicates     pred;
        std::string        loadPhaseRaw;
        std::string        waitForRequestIdRaw;

        if (!getOptionalInt(*params, "timeout_ms", timeoutOpt, err)
            || !getOptionalInt(*params, "poll_ms", pollOpt, err)
            || !getOptionalU64(*params, "min_revision", pred.minRevision, err)
            || !getOptionalI64(*params, "min_tick", pred.minTick, err)
            || !getOptionalI64(*params, "max_tick", pred.maxTick, err)
            || !getOptionalI64(*params, "tick", pred.exactTick, err)
            || !getOptionalU64(*params, "after_frame_seq", pred.afterFrameSeq, err)
            || !getOptionalU64(*params, "after_seek_generation", pred.afterSeekGeneration, err)
            || !getOptionalBool(*params, "paused", pred.paused, err)
            || !getOptionalBool(*params, "settled", pred.settled, err)
            || !getOptionalBool(*params, "seek_pending", pred.seekPending, err)
            || !getOptionalBool(*params, "export_active", pred.exportActive, err)
            || !getOptionalBool(*params, "replay_active", pred.replayActive, err)
            || !getOptionalBool(*params, "editor_visible", pred.editorVisible, err)
            || !getOptionalBool(*params, "browser_visible", pred.browserVisible, err)
            || !getOptionalBool(*params, "screen_preview_closed", pred.screenPreviewClosed, err)
            || !getOptionalString(*params, "load_phase", loadPhaseRaw, err)
            || !getOptionalString(*params, "wait_for_request_id", waitForRequestIdRaw, err)) {
            recordAud(method, "read", requestId, false, st::kInvalidParams);
            return makeControlErrorResponse(
                rpcId, st::kInvalidParams, requestId, err, {}, "Verify control.wait predicate types."
            );
        }

        if (auto const it = params->find("load_phase"); it != params->end() && !it->is_null()) {
            pred.loadPhase = std::move(loadPhaseRaw);
        }
        std::optional<std::string> waitForRequestId;
        if (auto const it = params->find("wait_for_request_id"); it != params->end() && !it->is_null()) {
            if (waitForRequestIdRaw.empty()) {
                recordAud(method, "read", requestId, false, st::kInvalidParams);
                return makeControlErrorResponse(
                    rpcId,
                    st::kInvalidParams,
                    requestId,
                    "Field 'wait_for_request_id' must be a non-empty string.",
                    {"wait_for_request_id"},
                    "Pass the request_id returned by control.dispatch."
                );
            }
            if (!mCallbacks.findReceipt) {
                recordAud(method, "read", requestId, false, st::kNotReady);
                return makeControlErrorResponse(
                    rpcId, st::kNotReady, requestId, "Receipt lookup is not configured.", {}, "Retry once initialized."
                );
            }
            waitForRequestId = std::move(waitForRequestIdRaw);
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
        auto const isStopping = [&]() -> bool { return mCallbacks.isStopping && mCallbacks.isStopping(); };

        std::shared_ptr<st::ControlSnapshot const> lastSnap;
        std::optional<st::CommandReceipt>          lastReceipt;
        auto const makeStoppingResponse = [&]() {
            auto const waitedMs =
                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - startTime)
                    .count();
            json extra = {{"waited_ms", waitedMs}};
            if (lastSnap) extra["snapshot"] = buildSnapshotSummaryJson(*lastSnap, debugOn);
            if (lastReceipt.has_value()) extra["receipt"] = buildReceiptJson(*lastReceipt);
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
        bool seenRequest = false;
        while (true) {
            if (isStopping()) {
                return makeStoppingResponse();
            }
            lastSnap = mCallbacks.readSnapshot();
            bool receiptReady = true;
            if (waitForRequestId.has_value()) {
                lastReceipt = mCallbacks.findReceipt(*waitForRequestId);
                if (lastReceipt.has_value()) {
                    seenRequest  = true;
                    receiptReady = lastReceipt->status != st::CommandStatus::Accepted;
                } else if (seenRequest) {
                    auto const waitedMs =
                        std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - startTime
                        )
                            .count();
                    json extra = {
                        {"waited_ms", waitedMs},
                        {"receipt_evicted", true},
                    };
                    if (lastSnap) extra["snapshot"] = buildSnapshotSummaryJson(*lastSnap, debugOn);
                    recordAud(method, "read", requestId, false, st::kWaitTimeout);
                    return makeControlErrorResponse(
                        rpcId,
                        st::kWaitTimeout,
                        requestId,
                        "Tracked command receipt was evicted before reaching a terminal status.",
                        {"control.snapshot", "control.receipt"},
                        "Inspect the returned snapshot summary to verify current state.",
                        &extra
                    );
                } else {
                    receiptReady = false;
                }
            }
            bool const snapReady = waitForRequestId.has_value() && !pred.hasAny()
                                       ? true
                                       : (lastSnap && evaluateWaitPredicates(*lastSnap, pred));
            if (receiptReady && snapReady) {
                auto const waitedMs =
                    std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - startTime)
                        .count();
                json out = {
                    {"matched", true},
                    {"waited_ms", waitedMs},
                    {"snapshot", lastSnap ? buildSnapshotSummaryJson(*lastSnap, debugOn) : json(nullptr)},
                };
                if (waitForRequestId.has_value() && lastReceipt.has_value()) {
                    out["receipt"] = buildReceiptJson(*lastReceipt);
                }
                recordAud(method, "read", requestId, true, "");
                return makeResultResponse(rpcId, out);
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
        if (lastReceipt.has_value()) extra["receipt"] = buildReceiptJson(*lastReceipt);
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

    if (method == "control.audit") {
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
