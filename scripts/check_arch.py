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
    r'^\s*#\s*include\s*[<"](mc/|ll/|Windows\.h|windows\.h|d3d|dxgi|wrl/|jni\.h|android/|imgui\.h|imgui_internal|playback/platform/(windows|android)/)',
    re.IGNORECASE,
)

FORBIDDEN_LEGACY_COMPAT_PATTERNS = (
    (
        re.compile(r'\bPLAYBACK_STRATEGY_'),
        "PLAYBACK_STRATEGY_* macros are forbidden; use compile-time SDK probing or TargetProfile",
    ),
    (
        re.compile(r'\bPLAYBACK_SDK_HAS_'),
        "PLAYBACK_SDK_HAS_* macros are forbidden; use compile-time SDK probing (`requires` / `__has_include`) or TargetProfile",
    ),
    (
        re.compile(r'playback/generated/SdkExports\.h'),
        "playback/generated/SdkExports.h is removed; use src/playback/game/compat/ and TargetProfile",
    ),
    (
        re.compile(r'\bPLAYBACK_MC_CODE\b'),
        "PLAYBACK_MC_CODE is forbidden in src/playback/ (zero version conditionals); use TargetProfile or compile-time SDK probing",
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
FORBIDDEN_STATE_UI_INCLUDES = re.compile(
    r'^\s*#\s*include\s*[<"](playback/editor/ui/|imgui\.h|imgui_internal\.h|mc/|ll/|Windows\.h|d3d11\.h|d3d12\.h|dxgi\.h|jni\.h)',
    re.IGNORECASE,
)
FORBIDDEN_UI_SESSION_INCLUDES = re.compile(r'^\s*#\s*include\s*[<"]playback/(replay|record)/')
FORBIDDEN_UI_ENGINE_PLATFORM_INCLUDES = re.compile(
    r'^\s*#\s*include\s*[<"](mc/|ll/|(?:windows|intrin|jni)\.h[>"]|d3d|dxgi|wrl/|android/|playback/platform/(windows|android)/)',
    re.IGNORECASE,
)
FORBIDDEN_EXPORTING_RENDER_INCLUDES = re.compile(
    r'^\s*#\s*include\s*[<"]playback/(platform/windows/|editor/graphics/ImGuiRenderer\.h)'
)
FORBIDDEN_LL_SERVICE_INCLUDE = re.compile(r'^\s*#\s*include\s*[<"]ll/api/service/')
FORBIDDEN_LL_SERVICE_USAGE = re.compile(r'\bll::service::')
FORBIDDEN_RAW_SIG_LITERAL = re.compile(r'"\s*_sig\b')
FORBIDDEN_SHARED_PLATFORM_MACRO = re.compile(
    r'\b(_WIN32|__ANDROID__|PLAYBACK_PLATFORM_ANDROID|PLAYBACK_ANDROID_PRELOADER)\b'
)
LL_VERSION_CONSTRAINT_RE = re.compile(r'^\d+\.\d+\.\*$')
VALID_PACKAGING_MODES = {"levilamina", "preloader-universal"}


def strip_cmake_comments(text: str) -> str:
    pattern = re.compile(r'("(?:\\.|[^"\\])*"|#[^\n]*)')
    return pattern.sub(lambda m: m.group(0) if m.group(0).startswith('"') else "", text)


def parse_cmake_source_list(var_name: str, tag: str) -> tuple[list[str], list[str]]:
    cmake_path = ROOT / "android" / "CMakeLists.txt"
    if not cmake_path.is_file():
        return [], [f"[{tag}] android/CMakeLists.txt is missing"]

    cleaned = strip_cmake_comments(cmake_path.read_text(encoding="utf-8"))
    match = re.search(rf'\bset\s*\(\s*{re.escape(var_name)}\b(.*?)\)', cleaned, re.DOTALL)
    if not match:
        return [], [f"[{tag}] could not find {var_name} block in android/CMakeLists.txt"]

    files: list[str] = []
    for quoted, bare in re.findall(r'"([^"]+)"|(\S+)', match.group(1)):
        token = (quoted or bare).strip()
        if not token:
            continue
        if token.startswith("${PLAYBACK_ROOT}/"):
            token = token[len("${PLAYBACK_ROOT}/"):]
        files.append(token)
    return files, []


def parse_lua_file_list(var_name: str, tag: str) -> tuple[list[str], list[str]]:
    xmake_path = ROOT / "xmake.lua"
    if not xmake_path.is_file():
        return [], [f"[{tag}] xmake.lua is missing"]

    cleaned = strip_lua_comments(xmake_path.read_text(encoding="utf-8"))
    match = re.search(rf'\blocal\s+{re.escape(var_name)}\s*=\s*\{{([^}}]*)\}}', cleaned, re.DOTALL)
    if not match:
        return [], [f"[{tag}] could not find {var_name} block in xmake.lua"]

    files = re.findall(r'["\']([^"\']+)["\']', match.group(1))
    return files, []


def _scan_core_purity_file(file_path: pathlib.Path, rel: str, errors: list[str]) -> None:
    cleaned = strip_cpp_comments(file_path.read_text(encoding="utf-8"))
    for lineno, line in enumerate(cleaned.splitlines(), 1):
        if FORBIDDEN_CORE_INCLUDES.search(line):
            errors.append(f"[core-purity] {rel}:{lineno}: forbidden include: {line.strip()}")


def check_core_purity() -> list[str]:
    errors: list[str] = []
    checked_paths: set[str] = set()

    for rel_dir in (
        "src/playback/core",
        "src/playback/ports",
        "src/playback/profiles",
        "src/playback/keyframe",
        "src/playback/configuration",
    ):
        base = ROOT / rel_dir
        if not base.exists():
            continue
        for file_path in sorted(base.rglob("*")):
            if file_path.suffix not in (".h", ".hpp", ".cpp"):
                continue
            rel = file_path.relative_to(ROOT).as_posix()
            checked_paths.add(rel)
            _scan_core_purity_file(file_path, rel, errors)

    core_files, parse_errors = parse_lua_file_list("playback_core_files", "core-purity")
    errors.extend(parse_errors)
    for rel_path in core_files:
        file_path = ROOT / rel_path
        if not file_path.is_file():
            errors.append(f"[core-purity] xmake.lua lists missing file: '{rel_path}'")
            continue
        if rel_path not in checked_paths:
            checked_paths.add(rel_path)
            _scan_core_purity_file(file_path, rel_path, errors)
        if file_path.suffix == ".cpp":
            sibling_h = file_path.with_suffix(".h")
            sibling_rel = sibling_h.relative_to(ROOT).as_posix()
            if sibling_h.is_file() and sibling_rel not in checked_paths:
                checked_paths.add(sibling_rel)
                _scan_core_purity_file(sibling_h, sibling_rel, errors)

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


def check_no_game_variants() -> list[str]:
    variants_dir = ROOT / "src" / "playback" / "game" / "variants"
    if variants_dir.exists():
        return [
            "[game-variants] src/playback/game/variants/ is forbidden; "
            "use unified compile-time SDK probing and TargetProfile bindings"
        ]
    return []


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

        packaging = target.get("packaging")
        if packaging not in VALID_PACKAGING_MODES:
            errors.append(
                f"[matrix] target '{tid}' packaging '{packaging}' must be one of {sorted(VALID_PACKAGING_MODES)}"
            )
        elif packaging == "levilamina":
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
        elif packaging == "preloader-universal":
            if target.get("os") != "android":
                errors.append(f"[matrix] target '{tid}' packaging 'preloader-universal' is only valid for android")
            expected_asset = f"playback-android-{version}-arm64-v8a.levipack"
            if target.get("asset_name") != expected_asset:
                errors.append(
                    f"[matrix] target '{tid}' asset_name '{target.get('asset_name')}' != '{expected_asset}'"
                )
            for forbidden_key in ("levilamina", "tooth_label", "tooth_ll_dep"):
                if forbidden_key in target:
                    errors.append(
                        f"[matrix] target '{tid}' with packaging 'preloader-universal' must not define '{forbidden_key}'"
                    )

        profile_rel = target.get("profile", "")
        if not profile_rel or not (ROOT / profile_rel).is_file():
            errors.append(f"[matrix] target '{tid}' profile does not exist: '{profile_rel}'")

        if "variants" in target:
            errors.append(
                f"[matrix] target '{tid}' must not define legacy 'variants'; "
                "all SDK adaptation belongs in unified sources and TargetProfile"
            )

        if target.get("tier") == "active" and packaging == "levilamina":
            label = target.get("tooth_label", "")
            if not label or "." in label:
                errors.append(f"[matrix] tooth_label '{label}' for '{tid}' must be non-empty and contain no dots")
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

    return errors


def check_host_port_discipline() -> list[str]:
    errors: list[str] = []
    src_root = ROOT / "src" / "playback"
    allowed_logger_files = {
        "src/playback/platform/windows/WindowsPlatformHost.cpp",
        "src/playback/platform/android/AndroidPlatformHost.cpp",
        "src/playback/platform/windows/app/WindowsPlaybackApp.cpp",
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


FORBIDDEN_PLAYBACK_UI_INCLUDES = re.compile(
    r'^\s*#\s*include\s*[<"](playback/state/|playback/replay/|playback/record/|playback/editor/|mc/|ll/|Windows\.h|windows\.h|d3d|dxgi|wrl/|jni\.h)',
    re.IGNORECASE,
)


def check_playback_ui_purity() -> list[str]:
    errors: list[str] = []
    ui_dir = ROOT / "src" / "playback" / "ui"
    if not ui_dir.exists():
        return errors
    for file_path in sorted(ui_dir.rglob("*")):
        if file_path.suffix not in (".h", ".hpp", ".cpp"):
            continue
        rel = file_path.relative_to(ROOT).as_posix()
        for lineno, line in enumerate(file_path.read_text(encoding="utf-8").splitlines(), 1):
            if FORBIDDEN_PLAYBACK_UI_INCLUDES.search(line):
                errors.append(f"[playback-ui-purity] {rel}:{lineno}: forbidden include: {line.strip()}")
    return errors


def check_ui_shell_purity() -> list[str]:
    errors: list[str] = []
    shells_dir = ROOT / "src" / "playback" / "editor" / "ui" / "shells"
    if not shells_dir.exists():
        return errors
    for file_path in sorted(shells_dir.rglob("*")):
        if file_path.suffix not in (".h", ".hpp", ".cpp"):
            continue
        rel = file_path.relative_to(ROOT).as_posix()
        for lineno, line in enumerate(file_path.read_text(encoding="utf-8").splitlines(), 1):
            if FORBIDDEN_UI_ENGINE_PLATFORM_INCLUDES.search(line):
                errors.append(f"[ui-shell-purity] {rel}:{lineno}: forbidden platform/engine include: {line.strip()}")
    return errors


def check_no_common_directories() -> list[str]:
    errors: list[str] = []
    playback_dir = ROOT / "src" / "playback"
    if not playback_dir.exists():
        return errors

    for path in sorted(playback_dir.rglob("*")):
        if path.is_dir() and path.name == "common":
            rel = path.relative_to(ROOT).as_posix()
            errors.append(
                f"[no-common-dir] {rel}: 'common' directories are forbidden under src/playback/; "
                f"place utilities in a domain-specific directory"
            )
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
        shared = rel_dir != "src/playback/platform/android"
        base_dir = ROOT / rel_dir
        if not base_dir.exists():
            continue
        for file_path in sorted(base_dir.rglob("*")):
            if file_path.suffix.lower() not in (".h", ".hh", ".hpp", ".hxx", ".inl", ".ipp", ".inc", ".c", ".cc", ".cpp", ".cxx"):
                continue
            rel = file_path.relative_to(ROOT).as_posix()
            cleaned = strip_cpp_comments(file_path.read_text(encoding="utf-8"))
            for lineno, line in enumerate(cleaned.splitlines(), 1):
                if shared and FORBIDDEN_UI_ENGINE_PLATFORM_INCLUDES.search(line):
                    errors.append(f"[editor-exporting-purity] {rel}:{lineno}: forbidden platform or engine include: {line.strip()}")
                elif FORBIDDEN_EDITOR_D3D_INCLUDES.search(line):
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
                    f"UI/screen/platform/game headers: {line.strip()}"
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
            if FORBIDDEN_UI_ENGINE_PLATFORM_INCLUDES.search(line):
                errors.append(
                    f"[ui-layer-isolation] {rel}:{lineno}: editor/ui must not include "
                    f"engine or platform headers: {line.strip()}"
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


def check_windows_only_files() -> list[str]:
    windows_only_list, errors = parse_windows_only_files()
    if errors:
        return errors

    for rel_path in windows_only_list:
        if not (ROOT / rel_path).is_file():
            errors.append(f"[windows-only] xmake.lua lists missing file: '{rel_path}'")

    windows_only_set = set(windows_only_list)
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
    allowed_file = "src/playback/platform/windows/game/Services.h"
    guidance = (
        "use playback/platform/windows/game/Services.h "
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


def check_no_raw_signatures() -> list[str]:
    errors: list[str] = []
    src_root = ROOT / "src" / "playback"
    if not src_root.exists():
        return errors
    excluded_file = "src/playback/platform/windows/game/sym/SignatureResolve.h"
    for file_path in sorted(src_root.rglob("*")):
        if file_path.suffix not in (".h", ".hpp", ".cpp"):
            continue
        rel = file_path.relative_to(ROOT).as_posix()
        if rel.startswith("src/playback/profiles/") or rel == excluded_file:
            continue
        cleaned = strip_cpp_comments(file_path.read_text(encoding="utf-8"))
        for lineno, line in enumerate(cleaned.splitlines(), 1):
            if FORBIDDEN_RAW_SIG_LITERAL.search(line):
                errors.append(
                    f"[raw-signature] {rel}:{lineno}: raw \"\"_sig literal is forbidden; "
                    "bind signatures in GameSymbols.h (sig::keys) + profiles/targets/*.h "
                    f"and resolve via playback/platform/windows/game/sym/SignatureResolve.h: {line.strip()}"
                )
    return errors


def _check_xmake_cmake_list_sync(lua_var: str, cmake_var: str, ignored_cmake_token: str = "") -> list[str]:
    errors: list[str] = []
    xmake_files, xmake_errs = parse_lua_file_list(lua_var, "android-cmake-sync")
    cmake_files, cmake_errs = parse_cmake_source_list(cmake_var, "android-cmake-sync")
    errors.extend(xmake_errs)
    errors.extend(cmake_errs)

    if not xmake_errs and not cmake_errs:
        if len(xmake_files) != len(set(xmake_files)):
            errors.append(f"[android-cmake-sync] duplicate entries in xmake.lua {lua_var}")
        if len(cmake_files) != len(set(cmake_files)):
            errors.append(f"[android-cmake-sync] duplicate entries in android/CMakeLists.txt {cmake_var}")

        xmake_set = set(xmake_files)
        cmake_set = set(cmake_files)
        cmake_set.discard(ignored_cmake_token)
        for missing in sorted(xmake_set - cmake_set):
            errors.append(
                f"[android-cmake-sync] xmake.lua {lua_var} entry missing from "
                f"android/CMakeLists.txt {cmake_var}: '{missing}'"
            )
        for extra in sorted(cmake_set - xmake_set):
            errors.append(
                f"[android-cmake-sync] android/CMakeLists.txt {cmake_var} entry missing from "
                f"xmake.lua {lua_var}: '{extra}'"
            )
    return errors


def check_android_cmake_sync() -> list[str]:
    errors: list[str] = []
    errors.extend(_check_xmake_cmake_list_sync("playback_core_files", "PLAYBACK_CORE_SOURCES"))
    errors.extend(_check_xmake_cmake_list_sync("playback_ui_files", "PLAYBACK_UI_SOURCES"))
    errors.extend(_check_xmake_cmake_list_sync(
        "playback_android_mod_files", "PLAYBACK_ANDROID_MOD_SOURCES", "${PLAYBACK_EDITOR_UI_SOURCES}"
    ))

    cmake_path = ROOT / "android" / "CMakeLists.txt"
    if cmake_path.is_file():
        cmake = strip_cmake_comments(cmake_path.read_text(encoding="utf-8"))
        if not re.search(r'\bfile\s*\(\s*READ\s+"\$\{PLAYBACK_ROOT\}/targets/matrix\.json"', cmake, re.I):
            errors.append("[android-cmake-sync] android/CMakeLists.txt must read targets/matrix.json")
        if re.search(r'\bPLAYBACK_MC_VERSION\s*=\s*"?\d|\bandroid_arm64_\d+\.h\b', cmake):
            errors.append("[android-cmake-sync] Android MC version and profile must come from targets/matrix.json")

    manifest_path = ROOT / "android" / "manifest.json"
    matrix_path = ROOT / "targets" / "matrix.json"
    if not manifest_path.is_file():
        errors.append("[android-cmake-sync] android/manifest.json is missing")
    elif matrix_path.is_file():
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        matrix = json.loads(matrix_path.read_text(encoding="utf-8"))
        manifest_ver = manifest.get("version")
        matrix_ver = matrix.get("version")
        if not isinstance(manifest_ver, str) or not manifest_ver:
            errors.append("[android-cmake-sync] android/manifest.json missing valid 'version'")
        elif manifest_ver != matrix_ver:
            errors.append(
                f"[android-cmake-sync] android/manifest.json version '{manifest_ver}' "
                f"does not match targets/matrix.json '{matrix_ver}'"
            )

    return errors


def check_no_platform_macros_in_shared() -> list[str]:
    errors: list[str] = []
    shared_dirs = (
        "src/playback/core",
        "src/playback/ports",
        "src/playback/profiles",
        "src/playback/state",
        "src/playback/keyframe",
        "src/playback/configuration",
        "src/playback/ui",
    )
    for rel_dir in shared_dirs:
        base = ROOT / rel_dir
        if not base.exists():
            continue
        for file_path in sorted(base.rglob("*")):
            if file_path.suffix not in (".h", ".hpp", ".cpp"):
                continue
            rel = file_path.relative_to(ROOT).as_posix()
            cleaned = strip_cpp_comments(file_path.read_text(encoding="utf-8"))
            for lineno, line in enumerate(cleaned.splitlines(), 1):
                if FORBIDDEN_SHARED_PLATFORM_MACRO.search(line):
                    errors.append(
                        f"[shared-platform-macro] {rel}:{lineno}: platform macro forbidden in shared layer: "
                        f"{line.strip()}"
                    )
    return errors


FORBIDDEN_LEGACY_UI_TOKENS = re.compile(
    r'\b(UiTokens|buildUiTokens|currentUiTokens|setCurrentUiTokens|activeTokens|setActiveTokens|DesignTokens)\b'
)
FORBIDDEN_UI_GET_INSTANCE = re.compile(r'\bgetInstance\s*\(')
FORBIDDEN_SCREEN_SINGLETON_DEF = re.compile(r'\bstatic\s+[^;]*\bgetInstance\s*\(')
FORBIDDEN_LEGACY_UI_GOD_CLASSES = re.compile(
    r'(?<!PreviewScreen::)(?<!")\b(ReplayEditor|PanelContext|EditorCommands|ModeManager|ErrorDialog|EditorToast|CompactLayoutModel|RecordDialogBackend)\b'
)


def check_no_ui_singletons() -> list[str]:
    errors: list[str] = []
    ui_dir = ROOT / "src" / "playback" / "editor" / "ui"
    if ui_dir.exists():
        for file_path in sorted(ui_dir.rglob("*")):
            if file_path.suffix not in (".h", ".hpp", ".cpp"):
                continue
            rel = file_path.relative_to(ROOT).as_posix()
            cleaned = strip_cpp_comments(file_path.read_text(encoding="utf-8"))
            for lineno, line in enumerate(cleaned.splitlines(), 1):
                if FORBIDDEN_UI_GET_INSTANCE.search(line):
                    errors.append(
                        f"[no-ui-singletons] {rel}:{lineno}: getInstance() is forbidden in "
                        f"src/playback/editor/ui/: {line.strip()}"
                    )

    screen_dir = ROOT / "src" / "playback" / "screen"
    if screen_dir.exists():
        for file_path in sorted(screen_dir.rglob("*")):
            if file_path.suffix not in (".h", ".hpp", ".cpp"):
                continue
            rel = file_path.relative_to(ROOT).as_posix()
            cleaned = strip_cpp_comments(file_path.read_text(encoding="utf-8"))
            for lineno, line in enumerate(cleaned.splitlines(), 1):
                if FORBIDDEN_SCREEN_SINGLETON_DEF.search(line):
                    errors.append(
                        f"[no-ui-singletons] {rel}:{lineno}: static getInstance() definition is "
                        f"forbidden in src/playback/screen/: {line.strip()}"
                    )
    return errors


def check_no_legacy_ui_god_classes() -> list[str]:
    errors: list[str] = []
    scan_dirs = ("src/playback", "tools/ui_preview", "tests")
    for rel_dir in scan_dirs:
        base = ROOT / rel_dir
        if not base.exists():
            continue
        for file_path in sorted(base.rglob("*")):
            if file_path.suffix not in (".h", ".hpp", ".cpp"):
                continue
            rel = file_path.relative_to(ROOT).as_posix()
            cleaned = strip_cpp_comments(file_path.read_text(encoding="utf-8"))
            for lineno, line in enumerate(cleaned.splitlines(), 1):
                if "enum class PreviewScreen" in line:
                    continue
                match = FORBIDDEN_LEGACY_UI_GOD_CLASSES.search(line)
                if match:
                    errors.append(
                        f"[legacy-ui-god-classes] {rel}:{lineno}: banned legacy UI god class "
                        f"'{match.group(1)}': {line.strip()}"
                    )
    return errors


def check_no_legacy_ui_tokens() -> list[str]:
    errors: list[str] = []
    scan_dirs = ("src/playback", "tests", "tools/ui_preview")
    for rel_dir in scan_dirs:
        base = ROOT / rel_dir
        if not base.exists():
            continue
        for file_path in sorted(base.rglob("*")):
            if file_path.suffix not in (".h", ".hpp", ".cpp"):
                continue
            rel = file_path.relative_to(ROOT).as_posix()
            cleaned = strip_cpp_comments(file_path.read_text(encoding="utf-8"))
            for lineno, line in enumerate(cleaned.splitlines(), 1):
                match = FORBIDDEN_LEGACY_UI_TOKENS.search(line)
                if match:
                    errors.append(
                        f"[legacy-ui-tokens] {rel}:{lineno}: banned legacy UI token '{match.group(1)}': "
                        f"{line.strip()}"
                    )
    return errors


def check_test_architecture() -> list[str]:
    errors: list[str] = []

    for legacy_dir in ("core", "editor", "support"):
        if (ROOT / "tests" / legacy_dir).exists():
            errors.append(
                f"[test-arch] legacy directory tests/{legacy_dir} is forbidden; "
                "use tests/{testing,unit,integration,platform}/"
            )

    errors.extend(_check_xmake_cmake_list_sync("playback_unit_test_files", "PLAYBACK_UNIT_TEST_SOURCES"))
    errors.extend(
        _check_xmake_cmake_list_sync("playback_integration_test_files", "PLAYBACK_INTEGRATION_TEST_SOURCES")
    )

    forbidden_cross_platform_include = re.compile(
        r'^\s*#\s*include\s*[<"]'
        r"(Windows\.h|windows\.h|d3d11\.h|d3d12\.h|d3dcompiler\.h|dxgi[^>\"']*\.h|wrl/|jni\.h|"
        r"imgui\.h|imgui_internal\.h|mc/|ll/|playback/platform/windows/|playback/platform/android/)",
        re.IGNORECASE,
    )
    for rel_dir in ("tests/testing", "tests/unit", "tests/integration"):
        base = ROOT / rel_dir
        if not base.exists():
            continue
        for file_path in sorted(base.rglob("*")):
            if file_path.suffix not in (".h", ".hpp", ".cpp"):
                continue
            rel = file_path.relative_to(ROOT).as_posix()
            cleaned = strip_cpp_comments(file_path.read_text(encoding="utf-8"))
            for lineno, line in enumerate(cleaned.splitlines(), 1):
                match = forbidden_cross_platform_include.search(line)
                if match:
                    errors.append(
                        f"[test-arch] {rel}:{lineno}: platform/UI/game include '{match.group(1)}' "
                        f"forbidden in cross-platform tests: {line.strip()}"
                    )

    forbidden_unit_io_include = re.compile(
        r'^\s*#\s*include\s*[<"](testing/scoped_temp_dir\.h|playback/platform/io/LibzipArchive\.h)'
    )
    unit_base = ROOT / "tests" / "unit"
    if unit_base.exists():
        for file_path in sorted(unit_base.rglob("*")):
            if file_path.suffix not in (".h", ".hpp", ".cpp"):
                continue
            rel = file_path.relative_to(ROOT).as_posix()
            cleaned = strip_cpp_comments(file_path.read_text(encoding="utf-8"))
            for lineno, line in enumerate(cleaned.splitlines(), 1):
                match = forbidden_unit_io_include.search(line)
                if match:
                    errors.append(
                        f"[test-arch] {rel}:{lineno}: disk/ZIP include '{match.group(1)}' "
                        f"belongs in tests/integration/: {line.strip()}"
                    )

    test_cpp_name_re = re.compile(r"^[a-z][a-z0-9_]*_test\.cpp$")
    for rel_dir in ("tests/unit", "tests/integration", "tests/platform"):
        base = ROOT / rel_dir
        if not base.exists():
            continue
        for file_path in sorted(base.rglob("*.cpp")):
            if not test_cpp_name_re.match(file_path.name):
                rel = file_path.relative_to(ROOT).as_posix()
                errors.append(
                    f"[test-arch] {rel}: test source filename must match snake_case '*_test.cpp'"
                )

    testing_file_name_re = re.compile(r"^[a-z][a-z0-9_]*\.(h|hpp|cpp)$")
    testing_base = ROOT / "tests" / "testing"
    if testing_base.exists():
        for file_path in sorted(testing_base.rglob("*")):
            if not file_path.is_file():
                continue
            if not testing_file_name_re.match(file_path.name):
                rel = file_path.relative_to(ROOT).as_posix()
                errors.append(
                    f"[test-arch] {rel}: testing helper filename must be lowercase snake_case"
                )

    using_namespace_re = re.compile(r"\busing\s+namespace\b")
    fixture_name_re = re.compile(r"\b(?:class|struct)\s+(\w+Fixture)\s*:\s*(?:public\s+)?(?:::)?testing::Test\b")
    test_macro_re = re.compile(r"\bTEST(?:_F)?\s*\(\s*([A-Za-z0-9_]+)\s*,\s*([A-Za-z0-9_]+)\s*\)")

    tests_base = ROOT / "tests"
    if tests_base.exists():
        for file_path in sorted(tests_base.rglob("*")):
            if file_path.suffix not in (".h", ".hpp", ".cpp"):
                continue
            rel = file_path.relative_to(ROOT).as_posix()
            cleaned = strip_cpp_comments(file_path.read_text(encoding="utf-8"))
            for lineno, line in enumerate(cleaned.splitlines(), 1):
                if using_namespace_re.search(line):
                    errors.append(
                        f"[test-arch] {rel}:{lineno}: 'using namespace' is forbidden in tests/: {line.strip()}"
                    )
                fixture_match = fixture_name_re.search(line)
                if fixture_match:
                    errors.append(
                        f"[test-arch] {rel}:{lineno}: test fixture '{fixture_match.group(1)}' must "
                        "use '<Subject>Test' fixture naming instead of '*Fixture'"
                    )
                test_match = test_macro_re.search(line)
                if test_match:
                    suite_name, case_name = test_match.group(1), test_match.group(2)
                    if "_" in suite_name or "_" in case_name:
                        errors.append(
                            f"[test-arch] {rel}:{lineno}: TEST/TEST_F identifiers must not contain '_' "
                            f"('{suite_name}', '{case_name}')"
                        )

    return errors


def check_no_retired_legacy_modules() -> list[str]:
    errors: list[str] = []
    retired_paths = (
        "src/playback/action",
        "src/playback/io/ReplayReader.h",
        "src/playback/io/ReplayReader.cpp",
        "src/playback/io/AsyncReplaySaver.h",
        "src/playback/io/AsyncReplaySaver.cpp",
        "src/playback/io/ReplayWriter.h",
        "src/playback/io/ReplayWriter.cpp",
        "src/playback/io/CachedChunkPacket.h",
        "src/playback/io/CachedChunkPacket.cpp",
        "src/playback/core/replay/PacketReplaySession.h",
        "src/playback/core/replay/PacketReplaySession.cpp",
        "src/playback/audio/MemorySoundAttenuation.h",
        "src/playback/replay/ReplaySession.h",
        "src/playback/replay/ReplaySession.cpp",
        "src/playback/replay/ReplaySessionInternal.h",
        "src/playback/replay/ReplaySessionActions.cpp",
        "src/playback/replay/ReplaySessionChunks.cpp",
        "src/playback/replay/ReplaySessionObserver.cpp",
        "src/playback/replay/ReplaySessionPacks.cpp",
        "src/playback/replay/ReplaySessionPackets.cpp",
        "src/playback/replay/ReplaySessionScreenPreview.cpp",
        "src/playback/replay/ReplaySessionWorld.cpp",
        "src/playback/replay/WindowsWorldEnvironment.h",
        "src/playback/replay/EntityVisibilitySync.h",
        "src/playback/replay/EntityVisibilitySync.cpp",
        "src/playback/replay/handlers",
        "src/playback/record",
    )
    for rel in retired_paths:
        if (ROOT / rel).exists():
            errors.append(
                f"[retired-legacy] {rel} must not exist; retired pre-unification legacy module cannot return"
            )
    return errors


def main() -> int:
    errors: list[str] = []
    errors.extend(check_core_purity())
    errors.extend(check_no_legacy_compat_macros())
    errors.extend(check_no_game_variants())
    errors.extend(check_no_retired_legacy_modules())
    errors.extend(check_no_raw_signatures())
    errors.extend(check_compat_api_header())
    errors.extend(check_host_port_discipline())
    errors.extend(check_game_service_discipline())
    errors.extend(check_playback_ui_purity())
    errors.extend(check_ui_shell_purity())
    errors.extend(check_editor_d3d_isolation())
    errors.extend(check_state_ui_isolation())
    errors.extend(check_ui_layer_isolation())
    errors.extend(check_exporting_isolation())
    errors.extend(check_platform_isolation())
    errors.extend(check_no_common_directories())
    errors.extend(check_windows_only_files())
    errors.extend(check_no_platform_macros_in_shared())
    errors.extend(check_no_legacy_ui_tokens())
    errors.extend(check_no_ui_singletons())
    errors.extend(check_no_legacy_ui_god_classes())
    errors.extend(check_android_cmake_sync())
    errors.extend(check_test_architecture())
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
