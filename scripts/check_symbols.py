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
from typing import NamedTuple

ROOT = pathlib.Path(__file__).resolve().parent.parent
SRC_PLAYBACK_DIR = ROOT / "src" / "playback"
PROFILES_DIR = SRC_PLAYBACK_DIR / "profiles"
PROFILE_TARGETS_DIR = PROFILES_DIR / "targets"
GAME_SYMBOL_KEYS_PATH = PROFILES_DIR / "GameSymbolKeys.h"
SYMBOL_CONTRACTS_PATH = PROFILES_DIR / "SymbolContracts.h"
MATRIX_JSON_PATH = ROOT / "targets" / "matrix.json"

CPP_COMMENT_OR_STR_RE = re.compile(r'("(?:\\.|[^"\\])*"|//[^\n]*|/\*.*?\*/)', re.DOTALL)
LUA_COMMENT_OR_STR_RE = re.compile(
    r'("(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'|--\[\[.*?\]\]|--[^\n]*)',
    re.DOTALL,
)
KEY_DECL_RE = re.compile(r'inline\s+constexpr\s+std::string_view\s+([A-Za-z_]\w*)\s*=\s*"([^"]*)"\s*;')
OPTIONAL_KEYS_BLOCK_RE = re.compile(r'\bkOptionalKeys\s*\{([^}]*)\}', re.DOTALL)
NAMESPACE_ALIAS_RE = re.compile(r'\bnamespace\s+\w+\s*=\s*[^;]+;')
PROFILE_SYM_RE = re.compile(
    r'(?:\b(?:playback::game::sym::keys|game::sym::keys|playback::game::sig::keys|game::sig::keys|sym|sig|keys))::([A-Za-z_]\w*)'
)
CALLSITE_KEY_RE = re.compile(r'\bkeys::([A-Za-z_]\w*)')
BINDING_ARRAY_RE = re.compile(
    r'\barray\s*<\s*(Symbol|Signature|Field)Binding\s*,\s*(\d+)\s*>\s*(\w+)\s*'
    r'(?:=\s*)?\{\s*\{(.*?)\}\s*\}\s*;', re.DOTALL
)
DIRECT_SDK_RE = re.compile(
    r'\binline\s+constexpr\s+std::array\s*<\s*std::string_view\s*,\s*(0|[1-9][0-9]*)\s*>\s*'
    r'kDirectSdkKeys\s*(?:=\s*)?\{([^{};]*)\}\s*;'
)
ANDROID_BASELINE_RE = re.compile(
    r'\bnamespace\s+offline_baseline\s*\{\s*inline\s+constexpr\s+FieldBinding\s+'
    r'kOfflineBaselineFields\s*\[\s*\]\s*=\s*\{([^;]*)\}\s*;\s*\}'
)
UINT_RE = re.compile(r'(0[xX][0-9a-fA-F]+|0|[1-9][0-9]*)(?:[uU](?:ll|LL|l|L)?|(?:ll|LL|l|L)[uU]?)?')
ZERO_ALLOWED_FIELDS = {"android.mc.timer_inlined"}


def _blank_string(value: str) -> bool:
    # Treat adjacent C++ literals as one string, including escaped whitespace.
    return not re.sub(r'\\[tnrvf0]|["\s]', '', value)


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
        if _blank_string(literal):
            errors.append(f"[check_symbols] {path.name}: empty symbol string for '{name}'")
            continue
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


def _qualified_game_symbols() -> dict[str, str]:
    declarations = strip_cpp_comments(GAME_SYMBOL_KEYS_PATH.read_text(encoding="utf-8"))
    qualified = {}
    for namespace, body in re.findall(r'namespace\s+playback::game::(sym|sig)\s*\{\s*namespace\s+keys\s*\{([^}]*)', declarations):
        for name, literal in KEY_DECL_RE.findall(body):
            qualified[f"{namespace}::keys::{name}"] = literal
    return qualified


class LogicalContract(NamedTuple):
    logical: str
    scope: str
    required: bool
    win_key: str
    android_key: str


def parse_symbol_contracts(path: pathlib.Path) -> tuple[list[LogicalContract], list[str]]:
    prefix = f"[check_symbols] {path.name}"
    if not path.is_file():
        return [], [f"{prefix}: missing contract header"]
    text = strip_cpp_comments(path.read_text(encoding="utf-8"))
    block = re.search(r'array\s*<\s*LogicalContract\s*,\s*(\d+)\s*>\s*kLogicalContracts\s*'
                      r'(?:=\s*)?\{\s*\{(.*?)\}\s*\}\s*;', text, re.S)
    if not block:
        return [], [f"{prefix}: missing or malformed kLogicalContracts"]

    qualified = _qualified_game_symbols()
    optional = parse_game_symbols()[2]
    literal = r'"[^"\\]*"'
    win = rf'(?:{literal}|\{{\}}|(?:(?:playback::)?game::)?(?:sym|sig)::keys::\w+)'
    entry = re.compile(
        rf'(?:detail::windowsContract\(\s*({win})\s*,\s*{literal}\s*\)'
        rf'|detail::androidContract\(\s*({literal})\s*,\s*({literal})\s*,\s*{literal}\s*\)'
        rf'|\{{\s*({literal})\s*,\s*ContractScope::(\w+)\s*,\s*(true|false)\s*,\s*'
        rf'({win})\s*,\s*({literal}|\{{\}})\s*,\s*{literal}\s*\}})\s*(?:,|$)\s*'
    )
    contracts = []
    errors = []
    body = block[2].strip()
    while body:
        match = entry.match(body)
        if not match:
            errors.append(f"{prefix}: malformed contract near {body[:80]!r}")
            break
        body = body[match.end():]
        helper, aid, akey, logical, scope, required, wkey, android = match.groups()
        if aid:
            contracts.append(LogicalContract(aid[1:-1], 'AndroidOnly', True, '', akey[1:-1]))
            continue
        ref = (helper or wkey).removeprefix('playback::').removeprefix('game::')
        if ref.startswith(('"', '{')):
            key = ref[1:-1]
        elif ref in qualified:
            key = qualified[ref]
        else:
            errors.append(f"{prefix}: unknown Windows key '{ref}'")
            continue
        if helper:
            contracts.append(LogicalContract(key[3:], 'WindowsOnly', ref.split('::')[-1] not in optional, key, ''))
        else:
            contracts.append(LogicalContract(logical[1:-1], scope, required == 'true', key, android[1:-1]))
    if not contracts or len(contracts) != int(block[1]):
        errors.append(f"{prefix}: empty or incorrect kLogicalContracts count ({len(contracts)}/{block[1]})")
    return contracts, errors


def _validate_contracts(contracts: list[LogicalContract], windows: set[str], android: set[str]) -> list[str]:
    prefix = f"[check_symbols] {SYMBOL_CONTRACTS_PATH.name}"
    scopes = {'Shared': (True, True), 'WindowsOnly': (True, False), 'AndroidOnly': (False, True)}
    errors = []
    seen = set()
    for c in contracts:
        if not c.logical.strip() or c.logical in seen:
            errors.append(f"{prefix}: empty or duplicate logical ID '{c.logical}'")
        seen.add(c.logical)
        if scopes.get(c.scope) != (bool(c.win_key), bool(c.android_key)):
            errors.append(f"{prefix}: {c.logical}: keys inconsistent with scope {c.scope}")
        # This optional hook binds directly, outside the profile key registry.
        direct = LogicalContract('client.update', 'Shared', False, 'ClientInstance::$update', 'android.slot.ci_update')
        if c.win_key and c.win_key not in windows and c != direct:
            errors.append(f"{prefix}: {c.logical}: unknown Windows key '{c.win_key}'")
    for key in sorted(windows - {c.win_key for c in contracts}):
        errors.append(f"{prefix}: missing Windows contract for '{key}'")
    for key in sorted(android - {c.android_key for c in contracts}):
        errors.append(f"{prefix}: missing Android contract for '{key}'")
    return errors


def parse_direct_sdk_keys(path: pathlib.Path, qualified: dict[str, str], optional: set[str]) -> tuple[set[str], list[str]]:
    prefix = f"[check_symbols] {path.name}: kDirectSdkKeys"
    code = CPP_COMMENT_OR_STR_RE.sub('""', strip_cpp_comments(path.read_text(encoding="utf-8")))
    block = DIRECT_SDK_RE.search(code)
    if not block or len(re.findall(r'\bkDirectSdkKeys\b', code)) != 1:
        return set(), [f"{prefix}: expected exactly one metadata declaration and no other uses"]

    body = block[2].strip()
    entries = body.removesuffix(',').split(',') if body else []
    errors = []
    keys = set()
    if len(entries) != int(block[1]):
        errors.append(f"{prefix}: incorrect initializer count ({len(entries)}/{block[1]})")
    for entry in entries:
        ref = entry.strip()
        if not ref.startswith('game::') or ref.removeprefix('game::') not in qualified:
            errors.append(f"{prefix}: invalid or unknown qualified key {ref!r}")
            continue
        name = ref.split('::')[-1]
        if name in optional:
            errors.append(f"{prefix}: optional key '{name}'")
        elif name in keys:
            errors.append(f"{prefix}: duplicate key '{name}'")
        else:
            keys.add(name)
    return keys, errors


def parse_profile_bindings(
    profile_path: pathlib.Path,
    name_to_lit: dict[str, str],
    *,
    active_os: str | None = None,
    signatures: dict[str, str] | None = None,
) -> tuple[set[str], list[str]]:
    errors: list[str] = []
    rel = profile_path.relative_to(ROOT).as_posix() if profile_path.is_relative_to(ROOT) else str(profile_path)
    if not profile_path.is_file():
        return set(), [f"[check_symbols] profile file not found: {rel}"]

    raw = profile_path.read_text(encoding="utf-8")
    if active_os and re.search(r'\bTODO\s*\(', raw):
        errors.append(f"[check_symbols] {rel}: TODO( placeholder in active profile")
    cleaned = strip_cpp_comments(raw)
    cleaned = NAMESPACE_ALIAS_RE.sub("", cleaned)

    bound_names: set[str] = set()
    code = CPP_COMMENT_OR_STR_RE.sub('""', cleaned)
    # SDK metadata must never satisfy a physical fallback reference in a compiled object.
    code = DIRECT_SDK_RE.sub(lambda m: '\n' * m[0].count('\n'), code)
    for lineno, line in enumerate(code.splitlines(), 1):
        for match in PROFILE_SYM_RE.finditer(line):
            name = match.group(1)
            if name not in name_to_lit:
                errors.append(f"[check_symbols] {rel}:{lineno}: unknown symbol/signature key '{name}' in profile")
                continue
            if name in bound_names:
                errors.append(f"[check_symbols] {rel}:{lineno}: duplicate symbol/signature key '{name}' in profile")
                continue
            bound_names.add(name)

    platform = active_os
    if profile_path.match('android_arm64_*.h'):
        platform = 'android'
    elif profile_path.match('win_x64_*.h'):
        platform = 'windows'
    if platform:
        validated, binding_errors = _validate_arrays(profile_path.name, cleaned, platform, signatures)
        errors.extend(binding_errors)
        if platform == "android":
            return validated, errors
        if platform == "windows":
            # A key mentioned outside a binding initializer cannot satisfy a callsite.
            bound_names.intersection_update(validated)
    return bound_names, errors


def _valid_rva(value: str) -> bool:
    number = UINT_RE.fullmatch(value.strip())
    return bool(number and 0 < int(number[1], 0) < 1 << 64)


def _validate_arrays(filename: str, cleaned: str, platform: str,
                     signatures: dict[str, str] | None = None) -> tuple[set[str], list[str]]:
    errors: list[str] = []
    keys: set[str] = set()
    patterns: dict[str, str] = {}
    android = platform == "android"
    if android:
        code = CPP_COMMENT_OR_STR_RE.sub('""', cleaned)
        if re.search(r'\bkFields\b', code):
            errors.append(f"[check_symbols] {filename}: runtime kFields is forbidden")
        if (len(re.findall(r'\bfields\b', code)) != 1
                or not re.search(r'\bprofile\s*\.\s*fields\s*=\s*\{\s*\}\s*;', code)):
            errors.append(f"[check_symbols] {filename}: require exactly one profile.fields = {{}};")
        base_call = re.search(r'\bmakeAndroidArm64ProfileBase\s*\(([^)]*)\)', code)
        if not base_call:
            errors.append(f"[check_symbols] {filename}: missing makeAndroidArm64ProfileBase(...) call")
        else:
            args = [arg.strip() for arg in base_call[1].split(',')]
            proto_raw = args[3] if len(args) >= 4 else "0"
            proto_override = re.search(r'\bprofile\s*\.\s*networkProtocolVersion\s*=\s*([^;]+);', code)
            if proto_override:
                proto_raw = proto_override[1].strip()
            proto = UINT_RE.fullmatch(proto_raw)
            if not proto or int(proto[1], 0) <= 0:
                errors.append(
                    f"[check_symbols] {filename}: networkProtocolVersion must be > 0 (got {proto_raw!r})"
                )
        baseline = ANDROID_BASELINE_RE.search(cleaned)
        if not baseline or len(re.findall(r'\bkOfflineBaselineFields\b', code)) != 1:
            errors.append(f"[check_symbols] {filename}: require one offline_baseline::kOfflineBaselineFields definition only")
            return keys, errors
        arrays = [("Field", None, "kOfflineBaselineFields", baseline[1])]
        arrays.extend(m.groups() for m in BINDING_ARRAY_RE.finditer(cleaned) if m[1] != 'Field')
    else:
        arrays = [match.groups() for match in BINDING_ARRAY_RE.finditer(cleaned)]
        for name, value in re.findall(r'\b(\w+Rva)\s*=\s*([^;]*);', cleaned):
            if not _valid_rva(value):
                errors.append(f"[check_symbols] {filename}: invalid RVA for {name}: {value!r}")
        declared = re.findall(r'\barray\s*<\s*(?:Symbol|Signature)Binding\b', cleaned)
        if len(declared) != sum(array[0] != "Field" for array in arrays):
            errors.append(f"[check_symbols] {filename}: malformed symbol/signature binding array")
    for kind, count, name, body in arrays:
        if not android and kind == "Field":
            continue
        prefix = f"[check_symbols] {filename}: {name}"
        # Parse the entire initializer, including malformed entries and implicit empty slots.
        entries = re.findall(r'\{([^{}]*)\}', body)
        if (count is not None and len(entries) != int(count)) or not re.fullmatch(
            r'\s*(?:\{[^{}]*\}\s*,\s*)*(?:\{[^{}]*\}\s*)?', body
        ):
            errors.append(f"{prefix}: malformed initializer or incorrect binding count")
        for entry in entries:
            key, _, value = entry.partition(',')
            value = value.strip().removesuffix(',').strip()
            if android:
                field = re.fullmatch(r'"(android\.[^"\\\s]+)"', key.strip())
                if not field or not field[1].strip():
                    errors.append(f"{prefix}: empty or invalid field key: {key!r}")
                    continue
                key = field[1].strip()
                if key in keys:
                    errors.append(f"{prefix}: duplicate field key '{key}'")
                keys.add(key)
                if kind != 'Field':
                    if _blank_string(value):
                        errors.append(f"{prefix}: empty binding for '{key}'")
                    continue
                offset = UINT_RE.fullmatch(value)
                if not offset or int(offset[1], 0) >= (1 << 64) - 1:
                    errors.append(f"{prefix}: invalid integer offset for '{key}': {value!r}")
                elif int(offset[1], 0) == 0 and key not in ZERO_ALLOWED_FIELDS:
                    errors.append(f"{prefix}: zero offset for '{key}'")
                continue

            symbol = PROFILE_SYM_RE.fullmatch(key.strip().removeprefix('::'))
            if not symbol:
                errors.append(f"{prefix}: empty or invalid binding key: {key!r}")
                continue
            if symbol[1] in keys:
                errors.append(f"{prefix}: duplicate binding key '{symbol[1]}'")
            keys.add(symbol[1])
            if kind == "Signature":
                pattern = ''.join(re.findall(r'"([^"\n]*)"', value))
                if (not re.fullmatch(r'(?:"[^"\n]*"\s*)+', value)
                        or not re.fullmatch(r'(?:[0-9A-Fa-f]{2}|\?\??)(?: +(?:[0-9A-Fa-f]{2}|\?\??))*', pattern)
                        or sum('?' not in token for token in pattern.split()) < 4):
                    errors.append(f"{prefix}: empty or malformed signature for '{symbol[1]}'")
                    continue
                normalized = ' '.join('??' if t.startswith('?') else t.upper() for t in pattern.split())
                previous = patterns.setdefault(normalized, symbol[1])
                if previous != symbol[1]:
                    errors.append(f"{prefix}: duplicate byte pattern for '{previous}' and '{symbol[1]}'")
                if signatures is not None and name == 'kSignatures':
                    signatures[symbol[1]] = normalized
            else:
                # SymbolBinding uses a module and RVA, with an optional export name.
                parts = [part.strip() for part in value.split(',')]
                if len(parts) < 2 or any(_blank_string(part) for part in parts):
                    errors.append(f"{prefix}: empty symbol binding for '{symbol[1]}'")
                elif not _valid_rva(parts[1]):
                    errors.append(f"{prefix}: invalid RVA for '{symbol[1]}': {parts[1]!r}")
    if not keys:
        errors.append(f"[check_symbols] {filename}: no valid {'kOfflineBaselineFields' if android else 'symbol/signature'} bindings")
    return keys, errors


def _conditional_callsites(source: str) -> set[int]:
    # Match balanced probe conditions and braced arms, including nested requires expressions.
    pairs: dict[int, int] = {}
    stacks: dict[str, list[int]] = {'(': [], '{': []}
    for token in re.finditer(r'[(){}]', source):
        char = token[0]
        if char in stacks:
            stacks[char].append(token.start())
        elif stack := stacks['(' if char == ')' else '{']:
            pairs[stack.pop()] = token.start()

    guarded: set[int] = set()
    probes: set[str] = set()
    for probe in re.finditer(r'\bif\s+constexpr\s*\(', source):
        end = pairs.get(probe.end() - 1)
        if end is None:
            continue
        probes.update(m[1] for m in CALLSITE_KEY_RE.finditer(source, probe.start(), end))
        for arm in (r'\s*\{', r'\s*else\s*\{'):
            start = re.compile(arm).match(source, end + 1)
            if not start or start.end() - 1 not in pairs:
                break
            end = pairs[start.end() - 1]
        guarded.update(m.start() for m in CALLSITE_KEY_RE.finditer(source, probe.start(), end))

    # ContainerHook uses type selection. Hook identifiers and the chunk helper
    # are defined out of line and instantiated only by their matching probe.
    for probe in re.finditer(r'std::conditional_t\s*<\s*profiles::kActiveProfile\.hasSymbol\([^)]*\)', source):
        for key in CALLSITE_KEY_RE.finditer(source, probe.start(), probe.end()):
            probes.add(key[1])
            guarded.add(key.start())
    for helper in re.finditer(r'\b(identifier|getRenderChunkInstancedAtSharedBySig)\s*\([^()]*\)\s*(?:noexcept\s*)?\{', source):
        for key in CALLSITE_KEY_RE.finditer(source, helper.end(), pairs.get(helper.end() - 1, helper.end())):
            if key[1] in probes:
                guarded.add(key.start())
    return guarded


def check_all_profiles(*, summaries: list[str] | None = None) -> list[str]:
    name_to_lit, _, optional_names, errors = parse_game_symbols()
    if not name_to_lit:
        return errors or [f"[check_symbols] no symbol keys parsed from {GAME_SYMBOL_KEYS_PATH.name}"]
    if not MATRIX_JSON_PATH.is_file():
        return [f"[check_symbols] missing {MATRIX_JSON_PATH}"]
    targets = json.loads(MATRIX_JSON_PATH.read_text(encoding="utf-8")).get("targets", [])
    registered = {ROOT / t["profile"] for t in targets if t.get("profile")}
    active: dict[pathlib.Path, str] = {}
    for target in targets:
        platform = target.get("os")
        # The matrix currently lists Android profiles as experimental.
        if target.get("tier") != "active" and not (
            platform == "android" and target.get("tier") == "experimental"
        ):
            continue
        path = ROOT / (target.get("profile") or "")
        prefix = {"windows": "win_x64_", "android": "android_arm64_"}.get(platform)
        if not prefix or path.parent != PROFILE_TARGETS_DIR or not path.match(f"{prefix}*.h"):
            errors.append(f"[check_symbols] {target.get('id')}: missing or invalid active profile: {path}")
            continue
        if path in active:
            errors.append(f"[check_symbols] duplicate active profile: {path.name}")
        active[path] = platform
    if not active:
        errors.append("[check_symbols] no active profiles in targets/matrix.json")
    if 'windows' not in active.values():
        errors.append("[check_symbols] no active Windows profiles in targets/matrix.json")

    referenced_keys: set[str] = set()
    unconditional: set[str] = set()

    # Profile bindings do not count as source callsites.
    if SRC_PLAYBACK_DIR.is_dir():
        for file_path in sorted(SRC_PLAYBACK_DIR.rglob("*")):
            if file_path.suffix not in (".h", ".hpp", ".cpp", ".cc", ".cxx", ".inl"):
                continue
            if file_path.is_relative_to(PROFILES_DIR) or file_path.is_relative_to(SRC_PLAYBACK_DIR / "platform/android"):
                continue
            rel = file_path.relative_to(ROOT).as_posix()
            cleaned = CPP_COMMENT_OR_STR_RE.sub(lambda m: "\n" * m[0].count("\n"), file_path.read_text(encoding="utf-8"))
            if not CALLSITE_KEY_RE.search(cleaned):
                continue
            guarded = _conditional_callsites(cleaned)
            for match in CALLSITE_KEY_RE.finditer(cleaned):
                key_name = match[1]
                if key_name not in name_to_lit:
                    lineno = cleaned.count('\n', 0, match.start()) + 1
                    errors.append(f"[check_symbols] {rel}:{lineno}: unknown symbol/signature key 'keys::{key_name}'")
                else:
                    referenced_keys.add(key_name)
                    if match.start() not in guarded:
                        unconditional.add(key_name)

    required = set(name_to_lit) - optional_names
    qualified = _qualified_game_symbols()
    android_fields: dict[pathlib.Path, set[str]] = {}
    headers = set(PROFILE_TARGETS_DIR.glob("*.h"))
    for path in sorted(headers - registered):
        errors.append(f"[check_symbols] orphan profile {path.name}: not registered in targets/matrix.json")
    for path in sorted(headers.union(active)):
        platform = active.get(path)
        bound, profile_errors = parse_profile_bindings(path, name_to_lit, active_os=platform)
        breakdown = ""
        if platform == "windows" and path.is_file():
            prefix = f"[check_symbols] {path.name}"
            for key in sorted(unconditional - bound):
                profile_errors.append(f"{prefix}: missing unconditional key '{key}'")
            physical = required & bound
            direct, sdk_errors = parse_direct_sdk_keys(path, qualified, optional_names)
            profile_errors.extend(sdk_errors)
            for key in sorted(physical & direct):
                profile_errors.append(f"{prefix}: conflicting physical and direct SDK key '{key}'")

            # RenderChunkEvictionHooks selects one mesh-clear implementation per SDK.
            reset, clear = 'RenderChunkResetIndices', 'RenderChunkClearMeshData'
            covered = physical | direct
            if reset in physical and clear in physical:
                profile_errors.append(f"{prefix}: mutually exclusive physical bindings '{reset}' and '{clear}'")
            if reset in physical:
                covered.add(clear)
            elif clear in covered:
                covered.add(reset)
            missing = required - covered
            if not required or missing:
                profile_errors.append(f"{prefix}: missing required keys: {', '.join(sorted(missing)) or 'empty required set'}")
            alternative = (required & covered) - physical - direct
            breakdown = (f" required={len(required)} physical={len(physical)} sdk={len(direct)}"
                         f" alternative={len(alternative)} missing={len(missing)}")
        if path.match('android_arm64_*.h'):
            android_fields[path] = bound
        errors.extend(profile_errors)
        if platform and not profile_errors and summaries is not None:
            summaries.append(f"[check_symbols] {path.name}: OK{breakdown}")

    referenced_android_fields: set[str] = set()
    for scan_dir in (SRC_PLAYBACK_DIR / "platform" / "android", PROFILES_DIR):
        if scan_dir.is_dir():
            for file_path in sorted(scan_dir.rglob("*")):
                if file_path.is_file() and file_path.suffix in (".h", ".hpp", ".cpp", ".cc"):
                    content = file_path.read_text(encoding="utf-8", errors="ignore")
                    referenced_android_fields.update(re.findall(r'"(android\.[A-Za-z0-9_]+)"', content))

    contracts, contract_errors = parse_symbol_contracts(SYMBOL_CONTRACTS_PATH)
    errors.extend(contract_errors)
    canonical = set().union(*android_fields.values()) | referenced_android_fields
    errors.extend(_validate_contracts(contracts, set(name_to_lit.values()), canonical))
    canonical.update(c.android_key for c in contracts if c.android_key)
    if not android_fields:
        errors.append('[check_symbols] no Android profiles for contract validation')
    for path, fields in android_fields.items():
        if len(fields) < 24:
            errors.append(f"[check_symbols] {path.name}: expected at least 24 offline baseline fields, found {len(fields)}")
        for field in sorted(canonical - fields):
            errors.append(f"[check_symbols] {path.name}: missing required field '{field}'")

    for dead_key in sorted(required - referenced_keys):
        errors.append(
            f'[check_symbols] {GAME_SYMBOL_KEYS_PATH.name}: dead key \'{dead_key}\' ("{name_to_lit[dead_key]}") '
            f"is not referenced anywhere in src/playback/"
        )

    return errors


def check_static_symbols() -> list[str]:
    return check_all_profiles()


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


def _signature_offsets(data: bytes, pattern: str) -> list[int]:
    expression = b''.join(b'.' if token == '??' else re.escape(bytes.fromhex(token))
                          for token in pattern.split())
    matcher = re.compile(expression, re.DOTALL)
    offsets = []
    start = 0
    while match := matcher.search(data, start):
        offsets.append(match.start())
        start = match.start() + 1  # Include overlapping matches.
    return offsets


def check_binary(binary: pathlib.Path, profile: pathlib.Path) -> tuple[list[str], list[str]]:
    if not profile.match('win_x64_*.h'):
        return ['[check_symbols] --binary requires a win_x64_*.h profile'], []
    names, _, optional, errors = parse_game_symbols()
    signatures: dict[str, str] = {}
    _, profile_errors = parse_profile_bindings(profile, names, signatures=signatures)
    errors.extend(profile_errors)
    if not signatures:
        errors.append(f'[check_symbols] {profile.name}: no kSignatures to verify')
    if errors:
        return errors, []
    try:
        data = binary.read_bytes()
    except OSError as exc:
        return [f'[check_symbols] {binary}: {exc}'], []
    summaries = []
    for key, pattern in signatures.items():
        offsets = _signature_offsets(data, pattern)
        if len(offsets) != 1:
            positions = ', '.join(hex(offset) for offset in offsets)
            message = f'[check_symbols] {profile.name}: {key}: {len(offsets)} matches, file offsets: [{positions}]'
            if key in optional:
                summaries.append(f'{message} (optional)')
            else:
                errors.append(message)
    if not errors:
        summaries.append(f'[check_symbols] {profile.name}: binary checks: OK ({len(signatures)} scanned)')
    return errors, summaries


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


def check_all_builds(build_root: pathlib.Path | None = None, *, require_all: bool = False) -> tuple[list[str], list[str]]:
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
            if require_all:
                errors.append(f"[check_symbols] {target.get('id')}: missing build directory {build_dir}")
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
        help="Run static symbol/signature/profile/callsite checks (default when no scan is requested).",
    )
    parser.add_argument(
        "--build-dir",
        type=str,
        help="Build directory containing .objs/playback to scan for unbound required symbols/signatures.",
    )
    parser.add_argument(
        "--profile",
        type=str,
        help="Profile header path (relative to repo root or absolute) for --build-dir or --binary.",
    )
    parser.add_argument('--binary', type=pathlib.Path, help='Verify signature uniqueness in a Windows binary.')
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
    parser.add_argument("--all-profiles", action="store_true", help="Validate and list all active profiles.")
    parser.add_argument("--require-all", action="store_true", help="Require builds for every active Windows target.")
    args = parser.parse_args(argv)
    if args.require_all and not args.all_builds:
        parser.error("--require-all requires --all-builds.")

    if bool(args.build_dir or args.binary) != bool(args.profile):
        parser.error("Pair --profile with --build-dir or --binary.")

    run_static = args.static or args.all_profiles or not (args.build_dir or args.all_builds or args.binary)
    errors: list[str] = []
    summaries: list[str] = []

    if run_static:
        static_errors = check_all_profiles(summaries=summaries) if args.all_profiles else check_static_symbols()
        errors.extend(static_errors)
        if not static_errors:
            summaries.append("[check_symbols] static checks: OK")

    if args.binary:
        binary_errors, binary_summaries = check_binary(args.binary, _resolve_profile_path(args.profile))
        errors.extend(binary_errors)
        summaries.extend(binary_summaries)

    if args.build_dir:
        build_errors, summary = check_build_dir(
            pathlib.Path(args.build_dir),
            _resolve_profile_path(args.profile),
        )
        errors.extend(build_errors)
        if summary:
            summaries.append(summary)

    if args.all_builds:
        all_errors, all_summaries = check_all_builds(resolve_build_root(args.build_root), require_all=args.require_all)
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
