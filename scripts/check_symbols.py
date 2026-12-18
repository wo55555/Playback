#!/usr/bin/env python3
"""Static and build-time (.obj) symbol & signature binding validator for GameSymbolKeys.h."""

from __future__ import annotations

import argparse
import json
import os
import pathlib
import re
import sys
from collections import defaultdict

ROOT = pathlib.Path(__file__).resolve().parent.parent
SRC_PLAYBACK_DIR = ROOT / "src" / "playback"
PROFILES_DIR = SRC_PLAYBACK_DIR / "profiles"
PROFILE_TARGETS_DIR = PROFILES_DIR / "targets"
GAME_SYMBOL_KEYS_PATH = PROFILES_DIR / "GameSymbolKeys.h"
SYMBOL_HEADERS = {
    GAME_SYMBOL_KEYS_PATH,
    SRC_PLAYBACK_DIR / "game/sym/GameSymbols.h",
    SRC_PLAYBACK_DIR / "platform/windows/game/sym/GameSymbols.h",
}
MATRIX_JSON_PATH = ROOT / "targets" / "matrix.json"

CPP_COMMENT_OR_STR_RE = re.compile(r'("(?:\\.|[^"\\])*"|//[^\n]*|/\*.*?\*/)', re.DOTALL)
LUA_COMMENT_OR_STR_RE = re.compile(
    r'("(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'|--\[\[.*?\]\]|--[^\n]*)',
    re.DOTALL,
)
KEY_DECL_RE = re.compile(r'inline\s+constexpr\s+std::string_view\s+([A-Za-z_]\w*)\s*=\s*"([^"]+)"\s*;')
OPTIONAL_KEYS_BLOCK_RE = re.compile(r'\bkOptionalKeys\s*\{([^}]*)\}', re.DOTALL)
NAMESPACE_ALIAS_RE = re.compile(r'\bnamespace\s+\w+\s*=\s*[^;]+;')
PROFILE_SYM_RE = re.compile(
    r'(?:\b(?:playback::game::sym::keys|game::sym::keys|playback::game::sig::keys|game::sig::keys|sym|sig|keys))::([A-Za-z_]\w*)'
)
CALLSITE_KEY_RE = re.compile(r'\bkeys::([A-Za-z_]\w*)')


def strip_cpp_comments(text: str) -> str:
    def _repl(match: re.Match[str]) -> str:
        token = match.group(0)
        if token.startswith('"'):
            return token
        return "\n" * token.count("\n")

    return CPP_COMMENT_OR_STR_RE.sub(_repl, text)


def strip_lua_comments(text: str) -> str:
    def _repl(match: re.Match[str]) -> str:
        token = match.group(0)
        if token.startswith(('"', "'")):
            return token
        return "\n" * token.count("\n")

    return LUA_COMMENT_OR_STR_RE.sub(_repl, text)


def parse_game_symbols(
    path: pathlib.Path = GAME_SYMBOL_KEYS_PATH,
) -> tuple[dict[str, str], dict[str, str], set[str], list[str]]:
    errors: list[str] = []
    if not path.is_file():
        return {}, {}, set(), [f"[check_symbols] missing {path.relative_to(ROOT).as_posix()}"]

    cleaned = strip_cpp_comments(path.read_text(encoding="utf-8"))
    name_to_lit: dict[str, str] = {}
    lit_to_name: dict[str, str] = {}

    for match in KEY_DECL_RE.finditer(cleaned):
        name, literal = match.group(1), match.group(2)
        if name in name_to_lit:
            errors.append(f"[check_symbols] {path.name}: duplicate key name '{name}'")
        if literal in lit_to_name:
            errors.append(f"[check_symbols] {path.name}: duplicate key literal '{literal}'")
        name_to_lit[name] = literal
        lit_to_name[literal] = name

    optional_names: set[str] = set()
    opt_block = OPTIONAL_KEYS_BLOCK_RE.search(cleaned)
    if opt_block:
        for opt_name in re.findall(r'(?:keys::)?([A-Za-z_]\w*)', opt_block.group(1)):
            if opt_name not in name_to_lit:
                errors.append(f"[check_symbols] {path.name}: unknown key '{opt_name}' in kOptionalKeys")
            else:
                optional_names.add(opt_name)

    return name_to_lit, lit_to_name, optional_names, errors


def parse_profile_bindings(
    profile_path: pathlib.Path,
    name_to_lit: dict[str, str],
) -> tuple[set[str], list[str]]:
    errors: list[str] = []
    rel = profile_path.relative_to(ROOT).as_posix() if profile_path.is_relative_to(ROOT) else str(profile_path)
    if not profile_path.is_file():
        return set(), [f"[check_symbols] profile file not found: {rel}"]

    cleaned = strip_cpp_comments(profile_path.read_text(encoding="utf-8"))
    cleaned = NAMESPACE_ALIAS_RE.sub("", cleaned)

    bound_names: set[str] = set()
    for lineno, line in enumerate(cleaned.splitlines(), 1):
        for match in PROFILE_SYM_RE.finditer(line):
            name = match.group(1)
            if name not in name_to_lit:
                errors.append(f"[check_symbols] {rel}:{lineno}: unknown symbol/signature key '{name}' in profile")
                continue
            if name in bound_names:
                errors.append(f"[check_symbols] {rel}:{lineno}: duplicate symbol/signature key '{name}' in profile")
                continue
            bound_names.add(name)

    return bound_names, errors


def check_static_symbols() -> list[str]:
    name_to_lit, _, _, errors = parse_game_symbols()
    if not name_to_lit and errors:
        return errors

    referenced_keys: set[str] = set()

    # 1. Check every profile target header under src/playback/profiles/targets/
    if PROFILE_TARGETS_DIR.is_dir():
        for profile_path in sorted(PROFILE_TARGETS_DIR.glob("*.h")):
            bound_names, prof_errors = parse_profile_bindings(profile_path, name_to_lit)
            errors.extend(prof_errors)
            referenced_keys.update(bound_names)

    # 2. Scan callsites under src/playback/ (excluding symbol headers and profiles/)
    if SRC_PLAYBACK_DIR.is_dir():
        for file_path in sorted(SRC_PLAYBACK_DIR.rglob("*")):
            if file_path.suffix not in (".h", ".hpp", ".cpp"):
                continue
            if file_path in SYMBOL_HEADERS or file_path.is_relative_to(PROFILES_DIR):
                continue
            rel = file_path.relative_to(ROOT).as_posix()
            cleaned = strip_cpp_comments(file_path.read_text(encoding="utf-8"))
            for lineno, line in enumerate(cleaned.splitlines(), 1):
                for match in CALLSITE_KEY_RE.finditer(line):
                    key_name = match.group(1)
                    if key_name not in name_to_lit:
                        errors.append(f"[check_symbols] {rel}:{lineno}: unknown symbol/signature key 'keys::{key_name}'")
                    else:
                        referenced_keys.add(key_name)

    # 3. Dead key check
    for dead_key in sorted(set(name_to_lit.keys()) - referenced_keys):
        errors.append(
            f'[check_symbols] {GAME_SYMBOL_KEYS_PATH.name}: dead key \'{dead_key}\' ("{name_to_lit[dead_key]}") '
            f"is not referenced anywhere in src/playback/"
        )

    return errors


def _find_playback_obj_dir(build_dir: pathlib.Path) -> pathlib.Path | None:
    direct = build_dir / ".objs" / "playback"
    if direct.is_dir():
        return direct
    if not build_dir.is_dir():
        return None
    for candidate in sorted(build_dir.rglob("playback")):
        if candidate.is_dir() and candidate.parent.name == ".objs":
            return candidate
    return None


def check_build_dir(build_dir: pathlib.Path, profile_path: pathlib.Path) -> tuple[list[str], str]:
    name_to_lit, lit_to_name, optional_names, errors = parse_game_symbols()
    if not name_to_lit:
        return errors or [f"[check_symbols] no symbol keys parsed from {GAME_SYMBOL_KEYS_PATH.name}"], ""

    obj_dir = _find_playback_obj_dir(build_dir)
    if obj_dir is None:
        return [f"[check_symbols] missing .objs/playback directory under {build_dir}"], ""

    obj_files = sorted(
        p for p in obj_dir.rglob("*") if p.is_file() and p.suffix.lower() in (".obj", ".o")
    )
    if not obj_files:
        return [f"[check_symbols] no compiled .obj files found under {obj_dir}"], ""

    bound_names, prof_errors = parse_profile_bindings(profile_path, name_to_lit)
    errors.extend(prof_errors)

    optional_lits = {name_to_lit[n] for n in optional_names if n in name_to_lit}
    bound_lits = {name_to_lit[n] for n in bound_names if n in name_to_lit}

    all_lits = sorted(lit_to_name.keys(), key=len, reverse=True)
    lit_pattern = re.compile(
        rb"(?<![A-Za-z0-9_.])("
        + b"|".join(re.escape(lit.encode("ascii")) for lit in all_lits)
        + rb")(?![A-Za-z0-9_.])"
    )

    used_by_lit: dict[str, list[str]] = defaultdict(list)
    for obj_file in obj_files:
        data = obj_file.read_bytes()
        seen_in_obj = {m.group(1).decode("ascii") for m in lit_pattern.finditer(data)}
        if seen_in_obj:
            obj_rel = obj_file.relative_to(obj_dir).as_posix()
            for lit in seen_in_obj:
                used_by_lit[lit].append(obj_rel)

    unbound_required = sorted(
        lit for lit in used_by_lit if lit not in bound_lits and lit not in optional_lits
    )
    for lit in unbound_required:
        key_name = lit_to_name[lit]
        objs = used_by_lit[lit]
        preview = ", ".join(objs[:5])
        if len(objs) > 5:
            preview += f" (+{len(objs) - 5} more)"
        errors.append(
            f'[check_symbols] {profile_path.name}: unbound required key {key_name} ("{lit}") '
            f"referenced in: {preview}"
        )

    if errors:
        return errors, ""

    summary = (
        f"[check_symbols] {profile_path.name}: OK "
        f"({len(used_by_lit)} used, {len(bound_lits)} bound, 0 unbound required)"
    )
    return [], summary


def _resolve_profile_path(raw: str) -> pathlib.Path:
    p = pathlib.Path(raw)
    if p.is_absolute():
        return p
    return ROOT / p


DEFAULT_BUILD_ROOT = pathlib.Path(r"E:\build")


def resolve_build_root(cli_build_root: str | None = None) -> pathlib.Path:
    raw = cli_build_root or os.environ.get("PLAYBACK_BUILD_ROOT")
    if raw:
        return pathlib.Path(raw)
    return DEFAULT_BUILD_ROOT


def check_all_builds(build_root: pathlib.Path | None = None) -> tuple[list[str], list[str]]:
    if not MATRIX_JSON_PATH.is_file():
        return [f"[check_symbols] missing {MATRIX_JSON_PATH}"], []

    resolved_root = build_root if build_root is not None else resolve_build_root()
    matrix = json.loads(MATRIX_JSON_PATH.read_text(encoding="utf-8"))

    errors: list[str] = []
    summaries: list[str] = []
    checked = 0

    for target in matrix.get("targets", []):
        if target.get("tier") != "active":
            continue
        if target.get("os") != "windows":
            continue
        ver = target.get("mc_version")
        profile_rel = target.get("profile")
        if not ver or not profile_rel:
            errors.append(f"[check_symbols] active target '{target.get('id')}' missing mc_version or profile in targets/matrix.json")
            continue
        build_dir = resolved_root / f"pb-arch-unified-{ver}"
        if not build_dir.exists():
            continue
        checked += 1
        errs, summary = check_build_dir(build_dir, ROOT / profile_rel)
        errors.extend(errs)
        if summary:
            summaries.append(summary)

    if checked == 0 and not errors:
        summaries.append(f"[check_symbols] no build directories found under {resolved_root / 'pb-arch-unified-*'}")

    return errors, summaries


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Validate Playback symbol and signature bindings.")
    parser.add_argument(
        "--static",
        action="store_true",
        help="Run static symbol/signature/profile/callsite checks (default if no build flags are given).",
    )
    parser.add_argument(
        "--build-dir",
        type=str,
        help="Build directory containing .objs/playback to scan for unbound required symbols/signatures.",
    )
    parser.add_argument(
        "--profile",
        type=str,
        help="Profile header path (relative to repo root or absolute) corresponding to --build-dir.",
    )
    parser.add_argument(
        "--build-root",
        type=str,
        default=None,
        help=(
            "Windows build root directory containing pb-arch-unified-<mc_version> "
            "(defaults to PLAYBACK_BUILD_ROOT env var or E:\\build)."
        ),
    )
    parser.add_argument(
        "--all-builds",
        action="store_true",
        help="Check <build-root>\\pb-arch-unified-<mc_version> for all active targets in targets/matrix.json when present.",
    )
    args = parser.parse_args(argv)

    if bool(args.build_dir) != bool(args.profile):
        parser.error("--build-dir and --profile must be provided together.")

    run_static = args.static or (not args.build_dir and not args.all_builds)
    errors: list[str] = []
    summaries: list[str] = []

    if run_static:
        static_errors = check_static_symbols()
        errors.extend(static_errors)
        if not static_errors:
            summaries.append("[check_symbols] static checks: OK")

    if args.build_dir:
        build_errors, summary = check_build_dir(
            pathlib.Path(args.build_dir),
            _resolve_profile_path(args.profile),
        )
        errors.extend(build_errors)
        if summary:
            summaries.append(summary)

    if args.all_builds:
        all_errors, all_summaries = check_all_builds(resolve_build_root(args.build_root))
        errors.extend(all_errors)
        summaries.extend(all_summaries)

    for line in summaries:
        print(line)

    if errors:
        for err in errors:
            print(err, file=sys.stderr)
        return 1

    return 0


if __name__ == "__main__":
    sys.exit(main())
