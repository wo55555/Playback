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

from check_symbols import check_static_symbols

ROOT = SCRIPT_DIR.parent

FORBIDDEN_CORE_INCLUDES = re.compile(
    r'^\s*#\s*include\s*[<"](mc/|ll/|Windows\.h|windows\.h|d3d|dxgi|wrl/|jni\.h|imgui\.h)',
    re.IGNORECASE,
)

FORBIDDEN_PROFILE_MACRO = re.compile(r'\bPLAYBACK_MC_CODE\b')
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
REQUIRED_STRATEGY_KEYS = (
    "weather_hook",
    "rain_update_hook",
    "bgfx_lifecycle",
    "attachable_abi",
    "sound_hook",
    "chunk_hook",
)


def check_core_purity() -> list[str]:
    errors: list[str] = []
    for rel_dir in ("src/playback/core", "src/playback/ports", "src/playback/profiles"):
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


def check_version_macro_spread() -> list[str]:
    errors: list[str] = []
    src_root = ROOT / "src" / "playback"
    allowed_prefixes = (
        "src/playback/profiles/",
        "src/playback/game/compat/",
        "src/playback/game/sym/",
        "src/playback/game/field/",
    )
    for file_path in sorted(src_root.rglob("*")):
        if file_path.suffix not in (".h", ".hpp", ".cpp"):
            continue
        rel = file_path.relative_to(ROOT).as_posix()
        if rel.startswith(allowed_prefixes):
            continue
        for lineno, line in enumerate(file_path.read_text(encoding="utf-8").splitlines(), 1):
            if FORBIDDEN_PROFILE_MACRO.search(line):
                errors.append(
                    f"[version-macro] {rel}:{lineno}: PLAYBACK_MC_CODE is restricted to profiles/ and game/compat/"
                )
    return errors


def check_matrix_strategies(targets: list[dict]) -> list[str]:
    errors: list[str] = []
    for target in targets:
        tid = target.get("id", "<unknown>")
        strategies = target.get("strategies")
        if not isinstance(strategies, dict):
            errors.append(f"[matrix] target '{tid}' is missing 'strategies' object")
            continue
        for key in REQUIRED_STRATEGY_KEYS:
            val = strategies.get(key)
            if not isinstance(val, str) or not val.strip():
                errors.append(f"[matrix] target '{tid}' strategies.{key} must be a non-empty string")
        extra_keys = sorted(set(strategies.keys()) - set(REQUIRED_STRATEGY_KEYS))
        if extra_keys:
            errors.append(f"[matrix] target '{tid}' has unknown strategies keys: {extra_keys}")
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
    seen_ids: set[str] = set()
    active_by_label: dict[str, dict] = {}
    default_pr = matrix.get("default_pr_target")
    default_found = False

    for target in targets:
        tid = target.get("id", "")
        if not tid or tid in seen_ids:
            errors.append(f"[matrix] invalid or duplicate target id: '{tid}'")
            continue
        seen_ids.add(tid)
        if tid == default_pr:
            default_found = True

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

    errors.extend(check_matrix_strategies(targets))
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
    editor_dir = ROOT / "src" / "playback" / "editor"
    if not editor_dir.exists():
        return errors
    for file_path in sorted(editor_dir.rglob("*")):
        if file_path.suffix not in (".h", ".hpp", ".cpp"):
            continue
        rel = file_path.relative_to(ROOT).as_posix()
        for lineno, line in enumerate(file_path.read_text(encoding="utf-8").splitlines(), 1):
            if FORBIDDEN_EDITOR_D3D_INCLUDES.search(line):
                errors.append(
                    f"[editor-d3d-isolation] {rel}:{lineno}: DirectX/WRL headers belong in "
                    f"src/playback/platform/windows/render/: {line.strip()}"
                )
    return errors


def main() -> int:
    errors: list[str] = []
    errors.extend(check_core_purity())
    errors.extend(check_version_macro_spread())
    errors.extend(check_host_port_discipline())
    errors.extend(check_ui_shell_purity())
    errors.extend(check_editor_d3d_isolation())
    errors.extend(check_platform_isolation())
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
