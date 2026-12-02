#!/usr/bin/env python3
"""Lightweight architecture boundary & single-source-of-truth validator."""

from __future__ import annotations

import json
import pathlib
import re
import sys

sys.dont_write_bytecode = True

SCRIPT_DIR = pathlib.Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

from check_symbols import check_static_symbols, strip_cpp_comments, strip_lua_comments

ROOT = SCRIPT_DIR.parent

FORBIDDEN_CORE_INCLUDES = re.compile(
    r'^\s*#\s*include\s*[<"](mc/|ll/|Windows\.h|windows\.h|d3d|dxgi|wrl/|jni\.h|imgui\.h)',
    re.IGNORECASE,
)

FORBIDDEN_LEGACY_COMPAT_PATTERNS = (
    (
        re.compile(r'\bPLAYBACK_STRATEGY_'),
        "PLAYBACK_STRATEGY_* macros are forbidden; use per-target variants under src/playback/game/variants/",
    ),
    (
        re.compile(r'\bPLAYBACK_SDK_HAS_'),
        "PLAYBACK_SDK_HAS_* macros are forbidden; use per-target variants under src/playback/game/variants/",
    ),
    (
        re.compile(r'playback/generated/SdkExports\.h'),
        "playback/generated/SdkExports.h is removed; use per-target variants under src/playback/game/variants/",
    ),
    (
        re.compile(r'\bPLAYBACK_MC_CODE\b'),
        "PLAYBACK_MC_CODE is forbidden in src/playback/ (zero version conditionals); use TargetProfile or per-target variants",
    ),
)
FORBIDDEN_LL_I18N_INCLUDE = re.compile(r'^\s*#\s*include\s*[<"]ll/api/i18n/I18n\.h[>"]')
DIRECT_MOD_LOGGER_CALL = re.compile(r'getSelf\(\)\.getLogger\(\)')
FORBIDDEN_ANDROID_IN_WINDOWS = re.compile(r'^\s*#\s*include\s*[<"](jni\.h|android/)', re.IGNORECASE)
FORBIDDEN_WINDOWS_IN_ANDROID = re.compile(
    r'^\s*#\s*include\s*[<"](Windows\.h|windows\.h|d3d|dxgi|wrl/|shellapi\.h|shobjidl\.h|mmsystem\.h)',
    re.IGNORECASE,
)
FORBIDDEN_DIRECT_PLATFORM_INCLUDE = re.compile(r'^\s*#\s*include\s*[<"]playback/platform/(windows|android)/')
FORBIDDEN_EDITOR_D3D_INCLUDES = re.compile(
    r'^\s*#\s*include\s*[<"](d3d11\.h|d3d12\.h|d3dcompiler\.h|dxgi[^>"]*\.h|wrl/[^>"]*\.h)[>"]',
    re.IGNORECASE,
)
FORBIDDEN_D3D_TYPES = re.compile(r'\b(IDXGISwapChain\w*|ID3D12\w*|ID3D11\w*)\b')
FORBIDDEN_STATE_UI_INCLUDES = re.compile(r'^\s*#\s*include\s*[<"]playback/editor/ui/')
FORBIDDEN_UI_SESSION_INCLUDES = re.compile(r'^\s*#\s*include\s*[<"]playback/(replay|record)/')
FORBIDDEN_EXPORTING_RENDER_INCLUDES = re.compile(
    r'^\s*#\s*include\s*[<"]playback/(platform/windows/|editor/graphics/ImGuiRenderer\.h)'
)
FORBIDDEN_LL_SERVICE_INCLUDE = re.compile(r'^\s*#\s*include\s*[<"]ll/api/service/')
FORBIDDEN_LL_SERVICE_USAGE = re.compile(r'\bll::service::')
LL_VERSION_CONSTRAINT_RE = re.compile(r'^\d+\.\d+\.\*$')
XMAKE_MATRIX_SHARED_FIELDS = (
    "os",
    "arch",
    "platform",
    "mc_version",
    "mc_code",
    "levilamina",
    "tooth_label",
    "tooth_ll_dep",
    "asset_name",
    "toolchain",
    "profile",
    "tier",
)
REQUIRED_VARIANT_KEYS = (
    "weather_hook",
    "rain_update_hook",
    "render_chunk_eviction",
    "bgfx_lifecycle",
    "attachable_abi",
    "sound_hook",
    "chunk_hook",
    "mc_sdk",
    "hand_hooks",
    "audio_hooks",
    "screen_hooks",
    "client_hooks",
)


def check_core_purity() -> list[str]:
    errors: list[str] = []
    for rel_dir in ("src/playback/core", "src/playback/ports", "src/playback/profiles", "src/playback/keyframe"):
        base = ROOT / rel_dir
        if not base.exists():
            continue
        for file_path in sorted(base.rglob("*")):
            if file_path.suffix not in (".h", ".hpp", ".cpp"):
                continue
            for lineno, line in enumerate(file_path.read_text(encoding="utf-8").splitlines(), 1):
                if FORBIDDEN_CORE_INCLUDES.search(line):
                    rel = file_path.relative_to(ROOT).as_posix()
                    errors.append(f"[core-purity] {rel}:{lineno}: forbidden include: {line.strip()}")
    return errors


def check_no_legacy_compat_macros() -> list[str]:
    errors: list[str] = []
    src_root = ROOT / "src" / "playback"
    if not src_root.exists():
        return errors
    for file_path in sorted(src_root.rglob("*")):
        if file_path.suffix not in (".h", ".hpp", ".cpp"):
            continue
        rel = file_path.relative_to(ROOT).as_posix()
        cleaned = strip_cpp_comments(file_path.read_text(encoding="utf-8"))
        for lineno, line in enumerate(cleaned.splitlines(), 1):
            for pattern, message in FORBIDDEN_LEGACY_COMPAT_PATTERNS:
                if pattern.search(line):
                    errors.append(
                        f"[legacy-compat-macro] {rel}:{lineno}: {message}: {line.strip()}"
                    )
    return errors


def check_matrix_variants(targets: list[dict]) -> list[str]:
    errors: list[str] = []
    for target in targets:
        tid = target.get("id", "<unknown>")
        variants = target.get("variants")
        if not isinstance(variants, dict):
            errors.append(f"[matrix] target '{tid}' is missing 'variants' object")
            continue
        for key in REQUIRED_VARIANT_KEYS:
            val = variants.get(key)
            if not isinstance(val, str) or not val.strip():
                errors.append(f"[matrix] target '{tid}' variants.{key} must be a non-empty string")
                continue
            if not (ROOT / val).is_file():
                errors.append(f"[matrix] target '{tid}' variants.{key} file does not exist: '{val}'")
        extra_keys = sorted(set(variants.keys()) - set(REQUIRED_VARIANT_KEYS))
        if extra_keys:
            errors.append(f"[matrix] target '{tid}' has unknown variants keys: {extra_keys}")
    return errors


def _parse_xmake_targets(xmake_path: pathlib.Path) -> tuple[str | None, str | None, list[dict] | None, list[str]]:
    if not xmake_path.is_file():
        return None, None, None, ["[matrix] xmake.lua is missing"]

    cleaned = strip_lua_comments(xmake_path.read_text(encoding="utf-8"))
    ver_match = re.search(r'\blocal\s+playback_version\s*=\s*"([^"]*)"', cleaned)
    def_match = re.search(r'\blocal\s+default_target_id\s*=\s*"([^"]*)"', cleaned)
    list_match = re.search(r'\blocal\s+target_list\s*=\s*\{', cleaned)
    if not list_match:
        return None, None, None, ["[matrix] could not find local target_list in xmake.lua"]

    pos = list_match.end() - 1
    n = len(cleaned)

    def skip_ws() -> None:
        nonlocal pos
        while pos < n and cleaned[pos].isspace():
            pos += 1

    def parse_string() -> str:
        nonlocal pos
        quote = cleaned[pos]
        pos += 1
        chars: list[str] = []
        while pos < n:
            ch = cleaned[pos]
            pos += 1
            if ch == "\\" and pos < n:
                chars.append(cleaned[pos])
                pos += 1
            elif ch == quote:
                return "".join(chars)
            else:
                chars.append(ch)
        raise ValueError("unterminated string in xmake.lua target_list")

    def parse_value():
        nonlocal pos
        skip_ws()
        if pos >= n:
            raise ValueError("unexpected EOF in xmake.lua target_list")
        ch = cleaned[pos]
        if ch == "{":
            return parse_table()
        if ch in ('"', "'"):
            return parse_string()
        m_int = re.match(r'-?\d+', cleaned[pos:])
        if m_int:
            pos += len(m_int.group(0))
            return int(m_int.group(0))
        m_bool = re.match(r'\b(true|false)\b', cleaned[pos:])
        if m_bool:
            pos += len(m_bool.group(0))
            return m_bool.group(1) == "true"
        raise ValueError(f"unsupported Lua literal in target_list at offset {pos}: {cleaned[pos:pos+20]!r}")

    def parse_table():
        nonlocal pos
        assert cleaned[pos] == "{"
        pos += 1
        items: list = []
        mapping: dict = {}
        is_dict: bool | None = None
        while True:
            skip_ws()
            if pos >= n:
                raise ValueError("unterminated table in xmake.lua target_list")
            if cleaned[pos] == "}":
                pos += 1
                return mapping if is_dict else items
            m_key = re.match(r'([A-Za-z_]\w*)\s*=\s*', cleaned[pos:])
            if m_key:
                if is_dict is False:
                    raise ValueError("mixed list and dict entries in xmake.lua target_list")
                is_dict = True
                pos += len(m_key.group(0))
                mapping[m_key.group(1)] = parse_value()
            else:
                if is_dict is True:
                    raise ValueError("mixed dict and list entries in xmake.lua target_list")
                is_dict = False
                items.append(parse_value())
            skip_ws()
            if pos < n and cleaned[pos] in (",", ";"):
                pos += 1

    try:
        parsed = parse_table()
    except ValueError as exc:
        return None, None, None, [f"[matrix] failed to parse xmake.lua target_list: {exc}"]

    if not isinstance(parsed, list):
        return None, None, None, ["[matrix] xmake.lua target_list did not parse as a list"]

    return (
        ver_match.group(1) if ver_match else None,
        def_match.group(1) if def_match else None,
        parsed,
        [],
    )


def check_xmake_matrix_sync(matrix: dict, targets_by_id: dict[str, dict]) -> list[str]:
    xmake_ver, xmake_default, xmake_targets, errors = _parse_xmake_targets(ROOT / "xmake.lua")
    if errors or xmake_targets is None:
        return errors

    if xmake_ver != matrix.get("version"):
        errors.append(
            f"[matrix] xmake.lua playback_version '{xmake_ver}' != targets/matrix.json '{matrix.get('version')}'"
        )
    if xmake_default != matrix.get("default_pr_target"):
        errors.append(
            f"[matrix] xmake.lua default_target_id '{xmake_default}' != targets/matrix.json '{matrix.get('default_pr_target')}'"
        )

    xmake_by_id: dict[str, dict] = {}
    for entry in xmake_targets:
        if not isinstance(entry, dict):
            errors.append("[matrix] xmake.lua target_list contains a non-table entry")
            continue
        tid = entry.get("id", "")
        if not tid or tid in xmake_by_id:
            errors.append(f"[matrix] invalid or duplicate target id in xmake.lua: '{tid}'")
            continue
        xmake_by_id[tid] = entry

        matrix_entry = targets_by_id.get(tid)
        if not matrix_entry:
            errors.append(f"[matrix] xmake.lua target '{tid}' is missing from targets/matrix.json")
            continue

        for field in XMAKE_MATRIX_SHARED_FIELDS:
            if entry.get(field) != matrix_entry.get(field):
                errors.append(
                    f"[matrix] xmake.lua target '{tid}'.{field} ({entry.get(field)!r}) "
                    f"!= targets/matrix.json ({matrix_entry.get(field)!r})"
                )

        if (entry.get("extra_defines") or []) != (matrix_entry.get("extra_defines") or []):
            errors.append(
                f"[matrix] xmake.lua target '{tid}'.extra_defines ({entry.get('extra_defines')!r}) "
                f"!= targets/matrix.json ({matrix_entry.get('extra_defines')!r})"
            )

        if (entry.get("variants") or {}) != (matrix_entry.get("variants") or {}):
            errors.append(
                f"[matrix] xmake.lua target '{tid}'.variants != targets/matrix.json variants"
            )

    missing_in_xmake = sorted(set(targets_by_id.keys()) - set(xmake_by_id.keys()))
    if missing_in_xmake:
        errors.append(f"[matrix] targets/matrix.json target(s) missing from xmake.lua: {missing_in_xmake}")

    return errors


def check_matrix_and_tooth() -> list[str]:
    errors: list[str] = []
    matrix_path = ROOT / "targets" / "matrix.json"
    tooth_path = ROOT / "tooth.json"

    if not matrix_path.is_file():
        return ["[matrix] targets/matrix.json is missing"]
    if not tooth_path.is_file():
        return ["[tooth] tooth.json is missing"]

    matrix = json.loads(matrix_path.read_text(encoding="utf-8"))
    tooth = json.loads(tooth_path.read_text(encoding="utf-8"))

    version = matrix.get("version")
    if tooth.get("version") != version:
        errors.append(f"[tooth] version '{tooth.get('version')}' does not match targets/matrix.json '{version}'")

    targets = matrix.get("targets", [])
    seen_ids: dict[str, dict] = {}
    active_by_label: dict[str, dict] = {}
    default_pr = matrix.get("default_pr_target")
    default_found = False

    for target in targets:
        tid = target.get("id", "")
        if not tid or tid in seen_ids:
            errors.append(f"[matrix] invalid or duplicate target id: '{tid}'")
            continue
        seen_ids[tid] = target
        if tid == default_pr:
            default_found = True

        ll_ver = target.get("levilamina", "")
        tooth_dep = target.get("tooth_ll_dep", "")
        if not isinstance(ll_ver, str) or not LL_VERSION_CONSTRAINT_RE.match(ll_ver):
            errors.append(
                f"[matrix] target '{tid}' levilamina '{ll_ver}' must match ^\\d+\\.\\d+\\.\\*$ (latest release per fixed game version)"
            )
        if not isinstance(tooth_dep, str) or not LL_VERSION_CONSTRAINT_RE.match(tooth_dep):
            errors.append(
                f"[matrix] target '{tid}' tooth_ll_dep '{tooth_dep}' must match ^\\d+\\.\\d+\\.\\*$ (latest release per fixed game version)"
            )
        if ll_ver != tooth_dep:
            errors.append(
                f"[matrix] target '{tid}' levilamina '{ll_ver}' != tooth_ll_dep '{tooth_dep}'"
            )

        profile_rel = target.get("profile", "")
        if not profile_rel or not (ROOT / profile_rel).is_file():
            errors.append(f"[matrix] target '{tid}' profile does not exist: '{profile_rel}'")

        if target.get("tier") == "active":
            label = target.get("tooth_label", "")
            if "." in label:
                errors.append(f"[matrix] tooth_label '{label}' for '{tid}' must not contain dots")
            active_by_label[label] = target

    if not default_found:
        errors.append(f"[matrix] default_pr_target '{default_pr}' is not listed in targets[]")

    tooth_variants = {v.get("label"): v for v in tooth.get("variants", [])}
    for label, target in active_by_label.items():
        variant = tooth_variants.get(label)
        if not variant:
            errors.append(f"[tooth] missing variant '{label}' required by active target '{target['id']}'")
            continue
        if variant.get("platform") != target.get("platform"):
            errors.append(
                f"[tooth] variant '{label}' platform '{variant.get('platform')}' != '{target.get('platform')}'"
            )
        deps = variant.get("dependencies", {})
        dep_val = deps.get("github.com/LiteLDev/LeviLamina#client")
        if dep_val != target.get("tooth_ll_dep"):
            errors.append(
                f"[tooth] variant '{label}' LeviLamina dep '{dep_val}' != '{target.get('tooth_ll_dep')}'"
            )
        assets = variant.get("assets", [])
        url = assets[0]["urls"][0] if assets and assets[0].get("urls") else ""
        expected_suffix = "/" + target.get("asset_name", "")
        if not url.endswith(expected_suffix):
            errors.append(f"[tooth] variant '{label}' asset URL '{url}' does not end with '{expected_suffix}'")

    extra_labels = sorted(set(tooth_variants.keys()) - set(active_by_label.keys()))
    if extra_labels:
        errors.append(f"[tooth] unexpected variant(s) not marked active in targets/matrix.json: {extra_labels}")

    errors.extend(check_xmake_matrix_sync(matrix, seen_ids))
    errors.extend(check_matrix_variants(targets))
    return errors


def check_host_port_discipline() -> list[str]:
    errors: list[str] = []
    src_root = ROOT / "src" / "playback"
    allowed_logger_files = {
        "src/playback/platform/windows/WindowsPlatformHost.cpp",
        "src/playback/platform/android/AndroidPlatformHost.cpp",
        "src/playback/app/PlaybackApp.cpp",
    }
    for file_path in sorted(src_root.rglob("*")):
        if file_path.suffix not in (".h", ".hpp", ".cpp"):
            continue
        rel = file_path.relative_to(ROOT).as_posix()
        for lineno, line in enumerate(file_path.read_text(encoding="utf-8").splitlines(), 1):
            if FORBIDDEN_LL_I18N_INCLUDE.search(line):
                errors.append(
                    f"[host-port] {rel}:{lineno}: use playback/core/i18n/I18n.h instead of ll/api/i18n/I18n.h"
                )
            if rel not in allowed_logger_files and DIRECT_MOD_LOGGER_CALL.search(line):
                errors.append(
                    f"[host-port] {rel}:{lineno}: direct getSelf().getLogger() is restricted; use playback::ports::log*"
                )
    return errors


def check_ui_shell_purity() -> list[str]:
    errors: list[str] = []
    shells_dir = ROOT / "src" / "playback" / "editor" / "ui" / "shells"
    if not shells_dir.exists():
        return errors
    forbidden = re.compile(
        r'^\s*#\s*include\s*[<"](mc/|ll/|Windows\.h|windows\.h|d3d|dxgi|wrl/|jni\.h)',
        re.IGNORECASE,
    )
    for file_path in sorted(shells_dir.rglob("*")):
        if file_path.suffix not in (".h", ".hpp", ".cpp"):
            continue
        rel = file_path.relative_to(ROOT).as_posix()
        for lineno, line in enumerate(file_path.read_text(encoding="utf-8").splitlines(), 1):
            if forbidden.search(line):
                errors.append(f"[ui-shell-purity] {rel}:{lineno}: forbidden platform/engine include: {line.strip()}")
    return errors


def check_platform_isolation() -> list[str]:
    errors: list[str] = []

    windows_dir = ROOT / "src" / "playback" / "platform" / "windows"
    if windows_dir.exists():
        for file_path in sorted(windows_dir.rglob("*")):
            if file_path.suffix not in (".h", ".hpp", ".cpp"):
                continue
            rel = file_path.relative_to(ROOT).as_posix()
            for lineno, line in enumerate(file_path.read_text(encoding="utf-8").splitlines(), 1):
                if FORBIDDEN_ANDROID_IN_WINDOWS.search(line):
                    errors.append(
                        f"[platform-isolation] {rel}:{lineno}: Windows backend must not include Android/JNI headers: {line.strip()}"
                    )

    android_dir = ROOT / "src" / "playback" / "platform" / "android"
    if android_dir.exists():
        for file_path in sorted(android_dir.rglob("*")):
            if file_path.suffix not in (".h", ".hpp", ".cpp"):
                continue
            rel = file_path.relative_to(ROOT).as_posix()
            for lineno, line in enumerate(file_path.read_text(encoding="utf-8").splitlines(), 1):
                if FORBIDDEN_WINDOWS_IN_ANDROID.search(line):
                    errors.append(
                        f"[platform-isolation] {rel}:{lineno}: Android backend must not include Windows/D3D headers: {line.strip()}"
                    )

    entry_files: list[pathlib.Path] = []
    playback_cpp = ROOT / "src" / "playback" / "Playback.cpp"
    if playback_cpp.is_file():
        entry_files.append(playback_cpp)
    app_dir = ROOT / "src" / "playback" / "app"
    if app_dir.exists():
        entry_files.extend(
            p for p in sorted(app_dir.rglob("*")) if p.suffix in (".h", ".hpp", ".cpp")
        )

    for file_path in entry_files:
        rel = file_path.relative_to(ROOT).as_posix()
        for lineno, line in enumerate(file_path.read_text(encoding="utf-8").splitlines(), 1):
            if FORBIDDEN_DIRECT_PLATFORM_INCLUDE.search(line):
                errors.append(
                    f"[platform-isolation] {rel}:{lineno}: direct platform backend include is forbidden; "
                    f"use playback/platform/PlatformFactory.h and playback/ports/: {line.strip()}"
                )

    return errors


def check_editor_d3d_isolation() -> list[str]:
    errors: list[str] = []
    for rel_dir in ("src/playback/editor", "src/playback/exporting", "src/playback/platform/android"):
        base_dir = ROOT / rel_dir
        if not base_dir.exists():
            continue
        for file_path in sorted(base_dir.rglob("*")):
            if file_path.suffix not in (".h", ".hpp", ".cpp"):
                continue
            rel = file_path.relative_to(ROOT).as_posix()
            cleaned = strip_cpp_comments(file_path.read_text(encoding="utf-8"))
            for lineno, line in enumerate(cleaned.splitlines(), 1):
                if FORBIDDEN_EDITOR_D3D_INCLUDES.search(line):
                    errors.append(
                        f"[editor-d3d-isolation] {rel}:{lineno}: DirectX/WRL headers belong in "
                        f"src/playback/platform/windows/render/: {line.strip()}"
                    )
                if FORBIDDEN_D3D_TYPES.search(line):
                    errors.append(
                        f"[editor-d3d-isolation] {rel}:{lineno}: DirectX/DXGI types belong in "
                        f"src/playback/platform/windows/render/: {line.strip()}"
                    )
    return errors


def check_state_ui_isolation() -> list[str]:
    errors: list[str] = []
    state_dir = ROOT / "src" / "playback" / "state"
    if not state_dir.exists():
        return errors
    for file_path in sorted(state_dir.rglob("*")):
        if file_path.suffix not in (".h", ".hpp", ".cpp"):
            continue
        rel = file_path.relative_to(ROOT).as_posix()
        cleaned = strip_cpp_comments(file_path.read_text(encoding="utf-8"))
        for lineno, line in enumerate(cleaned.splitlines(), 1):
            if FORBIDDEN_STATE_UI_INCLUDES.search(line):
                errors.append(
                    f"[state-ui-isolation] {rel}:{lineno}: state layer must not include "
                    f"playback/editor/ui/: {line.strip()}"
                )
    return errors


def check_ui_layer_isolation() -> list[str]:
    errors: list[str] = []
    ui_dir = ROOT / "src" / "playback" / "editor" / "ui"
    if not ui_dir.exists():
        return errors
    for file_path in sorted(ui_dir.rglob("*")):
        if file_path.suffix not in (".h", ".hpp", ".cpp"):
            continue
        rel = file_path.relative_to(ROOT).as_posix()
        cleaned = strip_cpp_comments(file_path.read_text(encoding="utf-8"))
        for lineno, line in enumerate(cleaned.splitlines(), 1):
            if FORBIDDEN_UI_SESSION_INCLUDES.search(line):
                errors.append(
                    f"[ui-layer-isolation] {rel}:{lineno}: editor/ui must not include "
                    f"playback/replay/ or playback/record/: {line.strip()}"
                )
    return errors


def check_exporting_isolation() -> list[str]:
    errors: list[str] = []
    export_dir = ROOT / "src" / "playback" / "exporting"
    if not export_dir.exists():
        return errors
    for file_path in sorted(export_dir.rglob("*")):
        if file_path.suffix not in (".h", ".hpp", ".cpp"):
            continue
        rel = file_path.relative_to(ROOT).as_posix()
        cleaned = strip_cpp_comments(file_path.read_text(encoding="utf-8"))
        for lineno, line in enumerate(cleaned.splitlines(), 1):
            if FORBIDDEN_EXPORTING_RENDER_INCLUDES.search(line):
                errors.append(
                    f"[exporting-isolation] {rel}:{lineno}: exporting must use "
                    f"playback/visuals/ExportFrameCapture.h instead of Windows renderer headers: {line.strip()}"
                )
    return errors


def parse_windows_only_files() -> tuple[list[str], list[str]]:
    xmake_path = ROOT / "xmake.lua"
    if not xmake_path.is_file():
        return [], ["[windows-only] xmake.lua is missing"]

    cleaned = strip_lua_comments(xmake_path.read_text(encoding="utf-8"))
    match = re.search(r'\blocal\s+windows_only_files\s*=\s*\{([^}]*)\}', cleaned, re.DOTALL)
    if not match:
        return [], ["[windows-only] could not find windows_only_files block in xmake.lua"]

    files = re.findall(r'["\']([^"\']+)["\']', match.group(1))
    return files, []


def _collect_windows_only_variants() -> set[str]:
    matrix_path = ROOT / "targets" / "matrix.json"
    if not matrix_path.is_file():
        return set()
    try:
        matrix = json.loads(matrix_path.read_text(encoding="utf-8"))
    except json.JSONDecodeError:
        return set()
    variant_oses: dict[str, set[str]] = {}
    for target in matrix.get("targets", []):
        os_name = target.get("os")
        variants = target.get("variants")
        if not isinstance(os_name, str) or not isinstance(variants, dict):
            continue
        for variant_path in variants.values():
            if isinstance(variant_path, str) and variant_path.strip():
                variant_oses.setdefault(variant_path, set()).add(os_name)
    return {path for path, oses in variant_oses.items() if oses == {"windows"}}


def check_windows_only_files() -> list[str]:
    windows_only_list, errors = parse_windows_only_files()
    if errors:
        return errors

    for rel_path in windows_only_list:
        if not (ROOT / rel_path).is_file():
            errors.append(f"[windows-only] xmake.lua lists missing file: '{rel_path}'")

    windows_only_set = set(windows_only_list) | _collect_windows_only_variants()
    windows_include_re = re.compile(r'^\s*#\s*include\s*[<"]Windows\.h[>"]', re.IGNORECASE)
    pp_directive_re = re.compile(r'^\s*#\s*(ifdef|ifndef|if|elif|else|endif)\b(.*)$')

    src_root = ROOT / "src" / "playback"
    if not src_root.exists():
        return errors

    for file_path in sorted(src_root.rglob("*")):
        if file_path.suffix not in (".h", ".hpp", ".cpp"):
            continue
        rel = file_path.relative_to(ROOT).as_posix()
        if rel.startswith("src/playback/platform/windows/") or rel in windows_only_set:
            continue

        cleaned = strip_cpp_comments(file_path.read_text(encoding="utf-8"))
        # Stack of (is_positive_win32_guard, is_ifndef_win32) for active #if blocks.
        pp_stack: list[tuple[bool, bool]] = []
        for lineno, line in enumerate(cleaned.splitlines(), 1):
            pp_match = pp_directive_re.match(line)
            if pp_match:
                directive, rest = pp_match.group(1), pp_match.group(2)
                if directive == "ifdef":
                    pp_stack.append((bool(re.search(r'\b_WIN32\b', rest)), False))
                elif directive == "ifndef":
                    is_ifndef_win32 = bool(re.search(r'\b_WIN32\b', rest))
                    pp_stack.append((False, is_ifndef_win32))
                elif directive == "if":
                    is_win32 = bool(re.search(r'\b_WIN32\b', rest)) and not bool(
                        re.search(r'!\s*defined\s*(?:\(\s*_WIN32\s*\)|_WIN32\b)', rest)
                    )
                    pp_stack.append((is_win32, False))
                elif directive == "elif" and pp_stack:
                    is_win32 = bool(re.search(r'\b_WIN32\b', rest)) and not bool(
                        re.search(r'!\s*defined\s*(?:\(\s*_WIN32\s*\)|_WIN32\b)', rest)
                    )
                    pp_stack[-1] = (is_win32, False)
                elif directive == "else" and pp_stack:
                    _, was_ifndef_win32 = pp_stack[-1]
                    pp_stack[-1] = (was_ifndef_win32, False)
                elif directive == "endif" and pp_stack:
                    pp_stack.pop()
                continue

            if windows_include_re.search(line):
                if not any(is_win32 for is_win32, _ in pp_stack):
                    errors.append(
                        f"[windows-guard] {rel}:{lineno}: unguarded Windows.h include outside "
                        f"platform/windows/ and windows_only_files: {line.strip()}"
                    )

    return errors


def check_game_service_discipline() -> list[str]:
    errors: list[str] = []
    src_root = ROOT / "src" / "playback"
    if not src_root.exists():
        return errors
    allowed_file = "src/playback/game/Services.h"
    guidance = (
        "use playback/game/Services.h "
        "(clientInstance(), clientLevel(), serverLevel(), serverNetworkHandler())"
    )
    for file_path in sorted(src_root.rglob("*")):
        if file_path.suffix not in (".h", ".hpp", ".cpp"):
            continue
        rel = file_path.relative_to(ROOT).as_posix()
        if rel == allowed_file:
            continue
        cleaned = strip_cpp_comments(file_path.read_text(encoding="utf-8"))
        for lineno, line in enumerate(cleaned.splitlines(), 1):
            if FORBIDDEN_LL_SERVICE_INCLUDE.search(line):
                errors.append(
                    f"[game-service] {rel}:{lineno}: direct ll/api/service/ include is forbidden; "
                    f"{guidance}: {line.strip()}"
                )
            if FORBIDDEN_LL_SERVICE_USAGE.search(line):
                errors.append(
                    f"[game-service] {rel}:{lineno}: direct ll::service:: access is forbidden; "
                    f"{guidance}: {line.strip()}"
                )
    return errors


def check_compat_api_header() -> list[str]:
    errors: list[str] = []
    header_path = ROOT / "include" / "playback" / "CompatApi.h"
    if not header_path.is_file():
        return ["[compat-abi] missing include/playback/CompatApi.h"]

    cleaned = strip_cpp_comments(header_path.read_text(encoding="utf-8"))
    if not re.search(r'^\s*#\s*define\s+PLAYBACK_API_VERSION\s+1u\b', cleaned, re.MULTILINE):
        errors.append("[compat-abi] include/playback/CompatApi.h must define PLAYBACK_API_VERSION 1u")
    if not re.search(r'\bplayback_acquire_api\s*\(', cleaned):
        errors.append("[compat-abi] include/playback/CompatApi.h must declare playback_acquire_api")
    if re.search(r'\bplayback_get_compat_state\b', cleaned):
        errors.append(
            "[compat-abi] include/playback/CompatApi.h must not declare legacy playback_get_compat_state"
        )
    return errors


def main() -> int:
    errors: list[str] = []
    errors.extend(check_core_purity())
    errors.extend(check_no_legacy_compat_macros())
    errors.extend(check_compat_api_header())
    errors.extend(check_host_port_discipline())
    errors.extend(check_game_service_discipline())
    errors.extend(check_ui_shell_purity())
    errors.extend(check_editor_d3d_isolation())
    errors.extend(check_state_ui_isolation())
    errors.extend(check_ui_layer_isolation())
    errors.extend(check_exporting_isolation())
    errors.extend(check_platform_isolation())
    errors.extend(check_windows_only_files())
    errors.extend(check_matrix_and_tooth())
    errors.extend(check_static_symbols())

    if errors:
        for err in errors:
            print(err, file=sys.stderr)
        return 1

    print("Architecture checks passed.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
