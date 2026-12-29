#pragma once

#include "playback/state/EditorAction.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace playback::state {

inline constexpr std::string_view kAuthRequired               = "AUTH_REQUIRED";
inline constexpr std::string_view kOriginForbidden            = "ORIGIN_FORBIDDEN";
inline constexpr std::string_view kHostForbidden              = "HOST_FORBIDDEN";
inline constexpr std::string_view kScopeDenied                = "SCOPE_DENIED";
inline constexpr std::string_view kInvalidParams              = "INVALID_PARAMS";
inline constexpr std::string_view kRevisionConflict           = "REVISION_CONFLICT";
inline constexpr std::string_view kExportActive               = "EXPORT_ACTIVE";
inline constexpr std::string_view kNotReady                   = "NOT_READY";
inline constexpr std::string_view kIdempotencyPayloadMismatch = "IDEMPOTENCY_PAYLOAD_MISMATCH";
inline constexpr std::string_view kIdempotencyConflict        = "IDEMPOTENCY_CONFLICT";
inline constexpr std::string_view kUnsupportedCapability      = "UNSUPPORTED_CAPABILITY";
inline constexpr std::string_view kRateLimited                = "RATE_LIMITED";
inline constexpr std::string_view kPayloadTooLarge            = "PAYLOAD_TOO_LARGE";
inline constexpr std::string_view kWaitTimeout                = "WAIT_TIMEOUT";
inline constexpr std::string_view kInternalError              = "INTERNAL_ERROR";

[[nodiscard]] constexpr int controlErrorHttpStatus(std::string_view code) noexcept {
    if (code == kAuthRequired) return 401;
    if (code == kOriginForbidden || code == kHostForbidden || code == kScopeDenied) return 403;
    if (code == kInvalidParams) return 400;
    if (code == kRevisionConflict || code == kExportActive || code == kNotReady || code == kIdempotencyConflict) {
        return 409;
    }
    if (code == kIdempotencyPayloadMismatch) return 422;
    if (code == kUnsupportedCapability) return 501;
    if (code == kRateLimited) return 429;
    if (code == kPayloadTooLarge) return 413;
    if (code == kWaitTimeout) return 504;
    return 500;
}

[[nodiscard]] constexpr bool controlErrorRetryable(std::string_view code) noexcept {
    return code == kRevisionConflict || code == kExportActive || code == kNotReady || code == kIdempotencyConflict
        || code == kRateLimited || code == kWaitTimeout;
}

struct ControlError {
    std::string              code;
    std::string              reason;
    std::vector<std::string> valid_options;
    std::string              next_action;
};

enum class CommandStatus {
    Accepted,
    Executed,
    Rejected,
};

struct CommandEnvelope {
    EditorAction                 action;
    std::string                  request_id;
    std::optional<std::uint64_t> expected_revision;
    std::string                  idempotency_key;
    std::uint64_t                payload_fingerprint = 0;
};

struct CommandReceipt {
    std::string                 request_id;
    std::string                 idempotency_key;
    CommandStatus               status   = CommandStatus::Executed;
    std::uint64_t               revision = 0;
    std::optional<ControlError> error;
};

} // namespace playback::state
