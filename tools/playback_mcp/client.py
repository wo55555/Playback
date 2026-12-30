"""Thin stdlib-only JSON-RPC 2.0 client for Playback's local control endpoint.

Supports:
- Windows/desktop discovery via `<data_dir>/control-endpoint.json`
- Android discovery via `adb -s <serial> shell cat <remote_path>` and ephemeral
  `adb -s <serial> forward tcp:0 tcp:<device_port>` with automatic cleanup on exit
- Liveness probe against `POST /rpc` to distinguish stale crash endpoint files
  from live servers returning `AUTH_REQUIRED` or normal responses
- Clean loopback `Host` header, mandatory `Authorization: Bearer <token>`,
  and strictly NO `Origin` header
- Exact 4-part self-correcting error forwarding (`code`, `reason`,
  `valid_options`, `next_action`) and RFC 9457 Problem Details preservation
"""

from __future__ import annotations

import atexit
from dataclasses import dataclass, field
import http.client
import json
import os
from pathlib import Path
import shlex
import socket
import subprocess
import threading
import uuid
from typing import Any

DEFAULT_CONTROL_PORT = 25695
DEFAULT_TIMEOUT_SECONDS = 10.0
MAX_CONTROL_BODY_BYTES = 256 * 1024
DEFAULT_ANDROID_MINECRAFT_ROOT = (
    "/storage/emulated/0/Android/media/org.levimc.launcher/minecraft"
)
ANDROID_MOD_ENDPOINT_RELPATH = "mods/Playback/data/control-endpoint.json"
DEFAULT_ANDROID_ENDPOINT_PATH = (
    f"{DEFAULT_ANDROID_MINECRAFT_ROOT}/<ver>/{ANDROID_MOD_ENDPOINT_RELPATH}"
)
ENDPOINT_FILENAME = "control-endpoint.json"

RETRYABLE_ERROR_CODES = frozenset(
    {
        "REVISION_CONFLICT",
        "EXPORT_ACTIVE",
        "NOT_READY",
        "IDEMPOTENCY_CONFLICT",
        "RATE_LIMITED",
        "WAIT_TIMEOUT",
    }
)

ERROR_HTTP_STATUS = {
    "AUTH_REQUIRED": 401,
    "ORIGIN_FORBIDDEN": 403,
    "HOST_FORBIDDEN": 403,
    "SCOPE_DENIED": 403,
    "INVALID_PARAMS": 400,
    "REVISION_CONFLICT": 409,
    "EXPORT_ACTIVE": 409,
    "NOT_READY": 409,
    "IDEMPOTENCY_PAYLOAD_MISMATCH": 422,
    "IDEMPOTENCY_CONFLICT": 409,
    "UNSUPPORTED_CAPABILITY": 501,
    "RATE_LIMITED": 429,
    "PAYLOAD_TOO_LARGE": 413,
    "WAIT_TIMEOUT": 504,
    "INTERNAL_ERROR": 500,
    "STALE_ENDPOINT": 503,
    "UNREACHABLE": 503,
}


def sanitize_untrusted_text(value: str, max_bytes: int = 256) -> str:
    """Strip ASCII control chars, fold whitespace controls, and cap UTF-8 bytes."""
    if max_bytes <= 0 or not value:
        return ""
    out_chars: list[str] = []
    used = 0
    truncated = False
    for ch in value:
        code = ord(ch)
        if ch in ("\r", "\n", "\t"):
            ch = " "
            code = 0x20
        elif code < 0x20 or code == 0x7F:
            continue
        encoded_len = len(ch.encode("utf-8", errors="ignore"))
        if encoded_len == 0:
            continue
        if used + encoded_len > max_bytes:
            truncated = True
            break
        out_chars.append(ch)
        used += encoded_len
    if truncated:
        marker = "...[truncated]" if max_bytes >= 32 else ("..." if max_bytes >= 4 else "")
        if marker:
            marker_len = len(marker.encode("utf-8"))
            while out_chars and used + marker_len > max_bytes:
                removed = out_chars.pop()
                used -= len(removed.encode("utf-8", errors="ignore"))
            out_chars.append(marker)
    return "".join(out_chars)


def sanitize_untrusted_value(
    value: Any, max_bytes: int = 256, _depth: int = 0
) -> Any:
    """Recursively sanitize untrusted strings while preserving JSON structure."""
    if _depth > 16:
        return "<depth-limit>"
    if isinstance(value, str):
        return sanitize_untrusted_text(value, max_bytes)
    if isinstance(value, list):
        return [sanitize_untrusted_value(item, max_bytes, _depth + 1) for item in value]
    if isinstance(value, dict):
        return {
            sanitize_untrusted_text(str(k), 128): sanitize_untrusted_value(
                v, max_bytes, _depth + 1
            )
            for k, v in value.items()
        }
    if value is None or isinstance(value, (bool, int, float)):
        return value
    return sanitize_untrusted_text(str(value), max_bytes)


def make_problem_data(
    *,
    code: str,
    reason: str,
    valid_options: list[str] | None = None,
    next_action: str = "",
    http_status: int | None = None,
    request_id: str = "",
    retryable: bool | None = None,
    extra: dict[str, Any] | None = None,
) -> dict[str, Any]:
    """Construct an RFC 9457 Problem Details payload matching ControlHttpCore."""
    safe_code = sanitize_untrusted_text(code or "INTERNAL_ERROR", 64)
    status = (
        http_status
        if http_status is not None
        else ERROR_HTTP_STATUS.get(safe_code, 500)
    )
    hint = (
        sanitize_untrusted_text(next_action, 256)
        if next_action
        else "Inspect error code and adjust the request."
    )
    opts = [sanitize_untrusted_text(str(opt), 128) for opt in (valid_options or [])]
    data: dict[str, Any] = {
        "type": f"urn:playback:error:{safe_code}",
        "status": status,
        "instance": sanitize_untrusted_text(request_id, 64),
        "retryable": (
            retryable if retryable is not None else (safe_code in RETRYABLE_ERROR_CODES)
        ),
        "hint": hint,
        "code": safe_code,
        "reason": sanitize_untrusted_text(reason, 512),
        "valid_options": opts,
        "next_action": hint,
    }
    if extra:
        for k, v in extra.items():
            if k not in data:
                data[k] = sanitize_untrusted_value(v, 512)
    return data


def format_self_correcting_error(
    *,
    code: str,
    reason: str,
    valid_options: list[str] | None = None,
    next_action: str = "",
) -> str:
    """Format the canonical 4-part self-correcting error text."""
    lines = [
        f"code: {sanitize_untrusted_text(code, 64)}",
        f"reason: {sanitize_untrusted_text(reason, 512)}",
    ]
    if valid_options:
        safe_opts = [sanitize_untrusted_text(str(o), 128) for o in valid_options]
        lines.append(f"valid_options: {', '.join(safe_opts)}")
    else:
        lines.append("valid_options: []")
    lines.append(
        "next_action: "
        + sanitize_untrusted_text(
            next_action or "Inspect error code and adjust the request.", 256
        )
    )
    return "\n".join(lines)


class ControlRpcError(Exception):
    """Represents a structured JSON-RPC / control-plane error with 4-part detail."""

    def __init__(
        self,
        *,
        code: str,
        reason: str,
        valid_options: list[str] | None = None,
        next_action: str = "",
        rpc_code: int = -32603,
        http_status: int | None = None,
        request_id: str = "",
        retryable: bool | None = None,
        extra: dict[str, Any] | None = None,
    ) -> None:
        self.code = code or "INTERNAL_ERROR"
        self.reason = reason or "Control RPC failed."
        self.valid_options = [str(o) for o in (valid_options or [])]
        self.next_action = (
            next_action or "Inspect error code and adjust the request."
        )
        self.rpc_code = rpc_code
        self.http_status = (
            http_status
            if http_status is not None
            else ERROR_HTTP_STATUS.get(self.code, 500)
        )
        self.request_id = request_id
        self.retryable = (
            retryable
            if retryable is not None
            else (self.code in RETRYABLE_ERROR_CODES)
        )
        self.extra = dict(extra) if extra else {}
        super().__init__(self.to_self_correcting_text())

    def to_problem_data(self) -> dict[str, Any]:
        return make_problem_data(
            code=self.code,
            reason=self.reason,
            valid_options=self.valid_options,
            next_action=self.next_action,
            http_status=self.http_status,
            request_id=self.request_id,
            retryable=self.retryable,
            extra=self.extra,
        )

    def to_self_correcting_text(self) -> str:
        return format_self_correcting_error(
            code=self.code,
            reason=self.reason,
            valid_options=self.valid_options,
            next_action=self.next_action,
        )


class StaleEndpointError(ControlRpcError):
    """Raised when control-endpoint.json exists but /rpc is unreachable."""

    def __init__(self, reason: str, *, source: str = "", detail: str = "") -> None:
        extra: dict[str, Any] = {}
        if source:
            extra["source"] = source
        if detail:
            extra["detail"] = detail
        super().__init__(
            code="STALE_ENDPOINT",
            reason=reason,
            valid_options=["verify_process_running", "re_enable_control_server"],
            next_action=(
                "control-endpoint.json appears stale (e.g. left after a crash). "
                "Confirm Playback is running with the control server enabled and "
                "re-read control-endpoint.json."
            ),
            rpc_code=-32007,
            http_status=503,
            retryable=False,
            extra=extra,
        )


@dataclass
class ControlEndpoint:
    """Parsed contents of control-endpoint.json (token redacted in repr)."""

    pid: int
    port: int
    token: str = field(repr=False)
    schema_version: str = "1.0.0"
    scopes: list[str] = field(default_factory=list)
    transport: str = "http-jsonrpc"
    updated_at: str = ""
    source: str = ""

    def __repr__(self) -> str:
        return (
            f"ControlEndpoint(pid={self.pid!r}, port={self.port!r}, "
            f"token='***', schema_version={self.schema_version!r}, "
            f"scopes={self.scopes!r}, transport={self.transport!r}, "
            f"source={self.source!r})"
        )


def parse_endpoint_json(raw: str, *, source: str = "") -> ControlEndpoint:
    """Parse and validate control-endpoint.json contents."""
    if not raw or not raw.strip():
        raise ControlRpcError(
            code="NOT_READY",
            reason=f"control-endpoint.json is empty ({source or 'unknown source'}).",
            valid_options=["enable_control_server"],
            next_action="Enable the Playback control server and retry.",
            rpc_code=-32007,
        )
    try:
        data = json.loads(raw)
    except json.JSONDecodeError as exc:
        raise ControlRpcError(
            code="INTERNAL_ERROR",
            reason=f"Invalid JSON in control-endpoint.json: {exc.msg}.",
            valid_options=["restart_control_server"],
            next_action="Wait for atomic write to finish or restart the control server.",
            rpc_code=-32603,
        ) from exc

    if not isinstance(data, dict):
        raise ControlRpcError(
            code="INTERNAL_ERROR",
            reason="control-endpoint.json must be a JSON object.",
            next_action="Verify Playback generated a valid control-endpoint.json.",
            rpc_code=-32603,
        )

    port = data.get("port")
    if isinstance(port, bool) or not isinstance(port, int) or not (1 <= port <= 65535):
        raise ControlRpcError(
            code="INTERNAL_ERROR",
            reason=f"Invalid port in control-endpoint.json: {port!r}.",
            next_action="Verify Playback bound a valid loopback TCP port (1..65535).",
            rpc_code=-32603,
        )

    token = data.get("token")
    if not isinstance(token, str) or not token.strip():
        raise ControlRpcError(
            code="AUTH_REQUIRED",
            reason="control-endpoint.json is missing a non-empty bearer token.",
            valid_options=["re_enable_control_server"],
            next_action="Restart the Playback control server to regenerate a CSPRNG token.",
            rpc_code=-32001,
            http_status=401,
        )

    raw_pid = data.get("pid", 0)
    pid = raw_pid if isinstance(raw_pid, int) and not isinstance(raw_pid, bool) else 0
    raw_scopes = data.get("scopes", [])
    scopes = (
        [sanitize_untrusted_text(s, 32) for s in raw_scopes if isinstance(s, str)]
        if isinstance(raw_scopes, list)
        else []
    )
    return ControlEndpoint(
        pid=pid,
        port=port,
        token=token.strip(),
        schema_version=sanitize_untrusted_text(
            str(data.get("schema_version", "1.0.0")), 32
        ),
        scopes=scopes,
        transport=sanitize_untrusted_text(
            str(data.get("transport", "http-jsonrpc")), 32
        ),
        updated_at=sanitize_untrusted_text(str(data.get("updated_at", "")), 64),
        source=source,
    )


def resolve_local_endpoint_path(
    *,
    data_dir: str | Path | None = None,
    endpoint_file: str | Path | None = None,
) -> Path:
    """Resolve the local control-endpoint.json path from args or env vars."""
    if endpoint_file is not None:
        return Path(endpoint_file)
    if data_dir is not None:
        return Path(data_dir) / ENDPOINT_FILENAME
    env_file = os.environ.get("PLAYBACK_CONTROL_ENDPOINT")
    if env_file:
        return Path(env_file)
    env_dir = os.environ.get("PLAYBACK_DATA_DIR")
    if env_dir:
        return Path(env_dir) / ENDPOINT_FILENAME
    return Path.cwd() / ENDPOINT_FILENAME


class ControlClient:
    """Stateless HTTP/1.1 JSON-RPC 2.0 client for Playback's loopback /rpc endpoint."""

    def __init__(
        self,
        *,
        data_dir: str | Path | None = None,
        endpoint_file: str | Path | None = None,
        android_serial: str | None = None,
        android_remote_path: str | None = None,
        host: str = "127.0.0.1",
        port: int | None = None,
        token: str | None = None,
        timeout: float = DEFAULT_TIMEOUT_SECONDS,
        adb_bin: str = "adb",
        probe_on_connect: bool = True,
    ) -> None:
        if host not in ("127.0.0.1", "localhost", "::1"):
            raise ValueError(
                f"ControlClient only connects to loopback addresses, got {host!r}"
            )
        self._data_dir = Path(data_dir) if data_dir is not None else None
        self._endpoint_file = Path(endpoint_file) if endpoint_file is not None else None
        self._android_serial = android_serial.strip() if android_serial else None
        self._android_remote_path = (
            android_remote_path
            or os.environ.get("PLAYBACK_ANDROID_ENDPOINT_PATH")
            or None
        )
        self._host = host
        self._explicit_port = port
        self._explicit_token = token
        self._timeout = float(timeout)
        self._adb_bin = adb_bin
        self._probe_on_connect = probe_on_connect

        self._lock = threading.Lock()
        self._endpoint: ControlEndpoint | None = None
        self._local_port: int | None = None
        self._host_header_port: int | None = None
        self._forwarded_local_port: int | None = None
        self._scopes_cache: list[str] | None = None
        self._connected = False
        self._atexit_registered = False

    @property
    def endpoint(self) -> ControlEndpoint | None:
        return self._endpoint

    @property
    def scopes(self) -> list[str]:
        if self._scopes_cache is not None:
            return list(self._scopes_cache)
        if self._endpoint is not None:
            return list(self._endpoint.scopes)
        return []

    @property
    def is_connected(self) -> bool:
        return self._connected

    def __enter__(self) -> ControlClient:
        self.connect()
        return self

    def __exit__(self, exc_type: Any, exc: Any, tb: Any) -> None:
        self.close()

    def _register_atexit(self) -> None:
        if not self._atexit_registered:
            atexit.register(self.close)
            self._atexit_registered = True

    def _run_adb(self, args: list[str], *, timeout: float = 10.0) -> str:
        cmd = [self._adb_bin]
        if self._android_serial:
            cmd.extend(["-s", self._android_serial])
        cmd.extend(args)
        try:
            proc = subprocess.run(
                cmd,
                stdin=subprocess.DEVNULL,
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=timeout,
                check=False,
                shell=False,
            )
        except FileNotFoundError as exc:
            raise ControlRpcError(
                code="UNREACHABLE",
                reason=f"adb executable not found: {self._adb_bin}",
                valid_options=["install_platform_tools", "pass_adb_bin"],
                next_action="Ensure adb is on PATH or specify --adb-bin.",
                rpc_code=-32007,
                http_status=503,
            ) from exc
        except subprocess.TimeoutExpired as exc:
            raise ControlRpcError(
                code="UNREACHABLE",
                reason=f"adb command timed out after {timeout}s.",
                next_action="Verify the Android device is responsive via `adb devices`.",
                rpc_code=-32007,
                http_status=503,
            ) from exc

        if proc.returncode != 0:
            stderr = sanitize_untrusted_text(proc.stderr.strip(), 256)
            raise ControlRpcError(
                code="UNREACHABLE",
                reason=(
                    f"adb command failed (exit {proc.returncode}): "
                    f"{stderr or 'no stderr'}"
                ),
                valid_options=["check_adb_devices", "verify_endpoint_path"],
                next_action=(
                    "Confirm the Android serial is online and Playback control "
                    "server is enabled."
                ),
                rpc_code=-32007,
                http_status=503,
            )
        return proc.stdout

    def _resolve_android_remote_path_locked(self) -> str:
        if self._android_remote_path:
            return self._android_remote_path
        glob_pattern = f"{DEFAULT_ANDROID_MINECRAFT_ROOT}/*/{ANDROID_MOD_ENDPOINT_RELPATH}"
        out = self._run_adb(["shell", f"ls -1t {glob_pattern} 2>/dev/null || true"])
        candidates = [
            line.strip()
            for line in out.splitlines()
            if line.strip().endswith(f"/{ANDROID_MOD_ENDPOINT_RELPATH}")
        ]
        if not candidates:
            raise ControlRpcError(
                code="NOT_READY",
                reason=(
                    "No Android control-endpoint.json found under "
                    f"{DEFAULT_ANDROID_ENDPOINT_PATH}."
                ),
                valid_options=["enable_control_server", "pass_android_endpoint_path"],
                next_action=(
                    "Enable the control server in Playback settings or pass "
                    "--android-endpoint-path / PLAYBACK_ANDROID_ENDPOINT_PATH."
                ),
                rpc_code=-32007,
                http_status=409,
            )
        return candidates[0]

    def _load_endpoint_locked(self) -> ControlEndpoint:
        if self._explicit_port is not None and self._explicit_token is not None:
            return ControlEndpoint(
                pid=0,
                port=self._explicit_port,
                token=self._explicit_token,
                scopes=[],
                source="explicit",
            )
        if self._android_serial:
            remote_path = self._resolve_android_remote_path_locked()
            raw = self._run_adb(["shell", f"cat {shlex.quote(remote_path)}"])
            return parse_endpoint_json(
                raw, source=f"android:{self._android_serial}:{remote_path}"
            )
        path = resolve_local_endpoint_path(
            data_dir=self._data_dir, endpoint_file=self._endpoint_file
        )
        if not path.is_file():
            raise ControlRpcError(
                code="NOT_READY",
                reason=f"control-endpoint.json not found at {path}.",
                valid_options=["enable_control_server", "pass_data_dir"],
                next_action=(
                    "Enable the control server in Playback settings or pass "
                    "--data-dir / --endpoint-file / --android-serial."
                ),
                rpc_code=-32007,
                http_status=409,
            )
        raw = path.read_text(encoding="utf-8")
        return parse_endpoint_json(raw, source=str(path))

    def _setup_adb_forward_locked(self, device_port: int) -> int:
        output = self._run_adb(["forward", "tcp:0", f"tcp:{device_port}"])
        line = output.strip().splitlines()[-1].strip() if output.strip() else ""
        try:
            local_port = int(line)
        except ValueError as exc:
            raise ControlRpcError(
                code="UNREACHABLE",
                reason=f"Unexpected output from `adb forward tcp:0`: {line!r}.",
                next_action="Verify adb version supports dynamic `tcp:0` forwarding.",
                rpc_code=-32007,
                http_status=503,
            ) from exc
        if not (1 <= local_port <= 65535):
            raise ControlRpcError(
                code="UNREACHABLE",
                reason=f"Invalid forwarded port from adb: {local_port}.",
                next_action="Retry adb connection.",
                rpc_code=-32007,
                http_status=503,
            )
        self._forwarded_local_port = local_port
        self._register_atexit()
        return local_port

    def _remove_adb_forward_locked(self) -> None:
        if self._forwarded_local_port is None or not self._android_serial:
            self._forwarded_local_port = None
            return
        local_port = self._forwarded_local_port
        self._forwarded_local_port = None
        try:
            subprocess.run(
                [
                    self._adb_bin,
                    "-s",
                    self._android_serial,
                    "forward",
                    "--remove",
                    f"tcp:{local_port}",
                ],
                stdin=subprocess.DEVNULL,
                capture_output=True,
                text=True,
                timeout=5.0,
                check=False,
                shell=False,
            )
        except (OSError, subprocess.SubprocessError):
            pass

    def _format_host_header(self, port: int) -> str:
        if self._host == "::1":
            return f"[::1]:{port}"
        return f"{self._host}:{port}"

    def _post_rpc_raw(
        self,
        *,
        local_port: int,
        host_header_port: int,
        token: str,
        method: str,
        params: dict[str, Any] | None,
        request_id: str,
        timeout: float,
    ) -> dict[str, Any]:
        payload = {
            "jsonrpc": "2.0",
            "id": request_id,
            "method": method,
            "params": params if params is not None else {},
        }
        body = json.dumps(payload, ensure_ascii=False).encode("utf-8")
        if len(body) > MAX_CONTROL_BODY_BYTES:
            raise ControlRpcError(
                code="PAYLOAD_TOO_LARGE",
                reason="Request body exceeds 256 KiB (262144 bytes) limit.",
                next_action="Reduce request payload size.",
                rpc_code=-32010,
                http_status=413,
                request_id=request_id,
            )

        # Clean loopback Host header, Bearer auth, strictly NO Origin header.
        headers = {
            "Host": self._format_host_header(host_header_port),
            "Authorization": f"Bearer {token}",
            "Content-Type": "application/json; charset=utf-8",
            "Content-Length": str(len(body)),
        }

        conn = http.client.HTTPConnection(self._host, local_port, timeout=timeout)
        try:
            conn.request("POST", "/rpc", body=body, headers=headers)
            resp = conn.getresponse()
            raw_body = resp.read()
            http_status = resp.status
        except (ConnectionRefusedError, ConnectionResetError, TimeoutError, socket.timeout, OSError) as exc:
            source = self._endpoint.source if self._endpoint else f"{self._host}:{local_port}"
            raise StaleEndpointError(
                f"Failed to reach /rpc on {self._host}:{local_port}: {exc}",
                source=source,
                detail=type(exc).__name__,
            ) from exc
        except http.client.HTTPException as exc:
            source = self._endpoint.source if self._endpoint else f"{self._host}:{local_port}"
            raise StaleEndpointError(
                f"Malformed or aborted HTTP response from {self._host}:{local_port}: {exc}",
                source=source,
                detail=type(exc).__name__,
            ) from exc
        finally:
            conn.close()

        try:
            doc = json.loads(raw_body.decode("utf-8", errors="replace"))
        except json.JSONDecodeError as exc:
            raise ControlRpcError(
                code="INTERNAL_ERROR",
                reason=f"Server returned non-JSON response (HTTP {http_status}): {exc.msg}.",
                next_action="Verify the bound port belongs to Playback control server.",
                rpc_code=-32603,
                http_status=http_status,
                request_id=request_id,
            ) from exc

        if not isinstance(doc, dict):
            raise ControlRpcError(
                code="INTERNAL_ERROR",
                reason="Server returned non-object JSON-RPC response.",
                next_action="Verify the bound port belongs to Playback control server.",
                rpc_code=-32603,
                http_status=http_status,
                request_id=request_id,
            )

        if "error" in doc and doc["error"] is not None:
            err = doc["error"]
            if not isinstance(err, dict):
                raise ControlRpcError(
                    code="INTERNAL_ERROR",
                    reason="Malformed JSON-RPC error object.",
                    rpc_code=-32603,
                    http_status=http_status,
                    request_id=request_id,
                )
            data = err.get("data") if isinstance(err.get("data"), dict) else {}
            code = str(data.get("code") or ("AUTH_REQUIRED" if http_status == 401 else "INTERNAL_ERROR"))
            reason = str(data.get("reason") or err.get("message") or "Control RPC error.")
            valid_opts = (
                [str(o) for o in data["valid_options"]]
                if isinstance(data.get("valid_options"), list)
                else []
            )
            next_action = str(data.get("next_action") or data.get("hint") or "")
            rpc_code = err.get("code")
            rpc_code_int = rpc_code if isinstance(rpc_code, int) and not isinstance(rpc_code, bool) else -32603
            retryable = data.get("retryable") if isinstance(data.get("retryable"), bool) else None
            reserved = {
                "type",
                "status",
                "instance",
                "retryable",
                "hint",
                "code",
                "reason",
                "valid_options",
                "next_action",
            }
            extra = {k: v for k, v in data.items() if k not in reserved}
            raise ControlRpcError(
                code=code,
                reason=reason,
                valid_options=valid_opts,
                next_action=next_action,
                rpc_code=rpc_code_int,
                http_status=data.get("status") if isinstance(data.get("status"), int) else http_status,
                request_id=str(data.get("instance") or request_id),
                retryable=retryable,
                extra=extra,
            )

        if "result" not in doc:
            raise ControlRpcError(
                code="INTERNAL_ERROR",
                reason="JSON-RPC response missing both 'result' and 'error'.",
                next_action="Inspect server diagnostics.",
                rpc_code=-32603,
                http_status=http_status,
                request_id=request_id,
            )
        result = doc["result"]
        return result if isinstance(result, dict) else {"value": result}

    def connect(self, *, force_reload: bool = False) -> ControlEndpoint:
        """Discover endpoint, optionally open adb forward, and probe /rpc liveness."""
        with self._lock:
            if self._connected and self._endpoint is not None and not force_reload:
                return self._endpoint
            self._remove_adb_forward_locked()
            endpoint = self._load_endpoint_locked()
            local_port = endpoint.port
            host_header_port = endpoint.port
            if self._android_serial:
                local_port = self._setup_adb_forward_locked(endpoint.port)
                # ControlHttpCore enforces Host port == bound port on device.
                host_header_port = endpoint.port

            self._endpoint = endpoint
            self._local_port = local_port
            self._host_header_port = host_header_port
            self._connected = True

        if self._probe_on_connect:
            try:
                self.probe()
            except Exception:
                # Roll back forward on failed probe (e.g. stale crash file).
                self.close()
                raise
        return endpoint

    def probe(self, *, timeout: float = 3.0) -> dict[str, Any]:
        """Probe /rpc to verify the endpoint is genuinely alive (not a stale file)."""
        with self._lock:
            if not self._connected or self._endpoint is None or self._local_port is None:
                endpoint = self._load_endpoint_locked()
                local_port = endpoint.port
                host_header_port = endpoint.port
                if self._android_serial:
                    local_port = self._setup_adb_forward_locked(endpoint.port)
                self._endpoint = endpoint
                self._local_port = local_port
                self._host_header_port = host_header_port
                self._connected = True
            ep = self._endpoint
            local_port = self._local_port
            host_header_port = self._host_header_port or ep.port

        try:
            result = self._post_rpc_raw(
                local_port=local_port,
                host_header_port=host_header_port,
                token=ep.token,
                method="rpc.discover",
                params={},
                request_id=f"probe-{uuid.uuid4().hex[:8]}",
                timeout=timeout,
            )
        except Exception:
            # Roll back any adb forward immediately even when probe() is called directly.
            self.close()
            raise
        scopes = result.get("scopes")
        if isinstance(scopes, list):
            self._scopes_cache = [
                sanitize_untrusted_text(s, 32) for s in scopes if isinstance(s, str)
            ]
        return result

    def call(
        self,
        method: str,
        params: dict[str, Any] | None = None,
        *,
        request_id: str | None = None,
        timeout: float | None = None,
    ) -> dict[str, Any]:
        """Send a JSON-RPC 2.0 POST /rpc call to the Playback control server."""
        if not self._connected or self._endpoint is None or self._local_port is None:
            self.connect()
        with self._lock:
            ep = self._endpoint
            local_port = self._local_port
            host_header_port = self._host_header_port or (ep.port if ep else 0)
        if ep is None or local_port is None:
            raise StaleEndpointError("Control endpoint is not connected.")

        effective_timeout = self._timeout if timeout is None else float(timeout)
        if method == "control.wait" and isinstance(params, dict):
            wait_ms = params.get("timeout_ms")
            if isinstance(wait_ms, (int, float)) and not isinstance(wait_ms, bool):
                effective_timeout = max(effective_timeout, (max(0.0, float(wait_ms)) / 1000.0) + 2.0)

        req_id = request_id or f"mcp-{uuid.uuid4().hex[:12]}"
        return self._post_rpc_raw(
            local_port=local_port,
            host_header_port=host_header_port,
            token=ep.token,
            method=method,
            params=params,
            request_id=req_id,
            timeout=effective_timeout,
        )

    def close(self) -> None:
        """Close state and remove any adb forward created by this client."""
        with self._lock:
            self._connected = False
            self._local_port = None
            self._host_header_port = None
            self._remove_adb_forward_locked()
