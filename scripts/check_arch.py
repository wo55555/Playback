#!/usr/bin/env python3
"""Lightweight architecture boundary & single-source-of-truth validator."""

from __future__ import annotations

import datetime
import json
import pathlib
import posixpath
import re
import sys
import tomllib
from bisect import bisect_right

sys.dont_write_bytecode = True

SCRIPT_DIR = pathlib.Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

from check_symbols import CPP_COMMENT_OR_STR_RE, check_static_symbols, strip_cpp_comments, strip_lua_comments

ROOT = SCRIPT_DIR.parent

FORBIDDEN_CORE_INCLUDES = re.compile(
    r'^\s*#\s*include\s*[<"](mc/|ll/|Windows\.h|windows\.h|d3d|dxgi|wrl/|jni\.h|android/|imgui\.h|imgui_internal|playback/platform/(windows|android)/)',
    re.IGNORECASE,
)

FORBIDDEN_CORE_REPLAY_STATE_INCLUDE = re.compile(r'^\s*#\s*include\s*[<"]playback[/\\]state[/\\]', re.IGNORECASE)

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
        "playback/generated/SdkExports.h is removed; use src/playback/platform/windows/game/compat/ and TargetProfile",
    ),
    (
        re.compile(r'\bPLAYBACK_MC_CODE\b'),
        "PLAYBACK_MC_CODE is forbidden in src/playback/ (zero version conditionals); use TargetProfile or compile-time SDK probing",
    ),
)
FORBIDDEN_LL_I18N_INCLUDE = re.compile(r'^\s*#\s*include\s*[<"]ll/api/i18n/I18n\.h[>"]')
DIRECT_MOD_LOGGER_CALL = re.compile(r'\bgetSelf\s*\(\s*\)\s*\.\s*getLogger\s*\(\s*\)')
FORBIDDEN_ANDROID_IN_WINDOWS = re.compile(
    r'^\s*#\s*include\s*[<"](jni\.h|android/|egl/|gles[23]?/|aaudio/)', re.IGNORECASE
)
FORBIDDEN_WINDOWS_IN_ANDROID = re.compile(
    r'^\s*#\s*include\s*[<"](Windows\.h|windows\.h|d3d|dxgi|wrl/|shellapi\.h|shobjidl\.h|mmsystem\.h)',
    re.IGNORECASE,
)
FORBIDDEN_SHARED_INCLUDE = re.compile(
    r'(?:^|/)(?:mc/|ll/|platform/|'
    r'windows\.h|winuser\.h|winbase\.h|wingdi\.h|winsock2?\.h|d3d|dxgi|wrl[./]|'
    r'shellapi\.h|shobjidl(?:_core)?\.h|shlobj\.h|mmsystem\.h|jni\.h|android/|egl/|gles[23]?/|aaudio/|bgfx[./])',
    re.IGNORECASE,
)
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
    r'^\s*#\s*(?:if|elif)(?:n?def)?\b.*\b(?:_WIN32|_WIN64|WIN32|__WIN32__|_WINDOWS|WINAPI_FAMILY|'
    r'_MSC_VER|__ANDROID__|__ANDROID_API__|PLAYBACK_PLATFORM_ANDROID|'
    r'PLAYBACK_ANDROID_PRELOADER|PLAYBACK_PLATFORM_WINDOWS)\b'
)
CPP_IMPLEMENTATIONS = {'.cpp', '.cc', '.cxx', '.c++', '.C', '.cppm', '.ixx'}
CPP_FILES = CPP_IMPLEMENTATIONS | {'.h', '.hh', '.hpp', '.hxx', '.inl', '.ipp', '.inc', '.tpp', '.tcc', '.c'}
CORE_PLATFORM_GROUPS = {'core_platform.windows': 'windows', 'core_platform.android': 'android'}
SOURCE_GROUPS = ('core', *CORE_PLATFORM_GROUPS, 'ui', 'editor_ui', 'mod.shared', 'mod.windows', 'mod.android', 'ui_gallery')
TEST_GROUPS = ('tests.support', 'tests.unit', 'tests.contract', 'tests.integration', 'tests.windows_integration', 'tests.android_unit')
LL_VERSION_CONSTRAINT_RE = re.compile(
    r'^(?:(?P<wildcard>\d+\.\d+)\.\*|>=(?P<lower>\d+\.\d+)\.\d+\s+<(?P<upper>\d+\.\d+\.\d+))$'
)
VALID_PACKAGING_MODES = {"levilamina", "preloader-universal"}


def strip_cmake_comments(text: str) -> str:
    pattern = re.compile(r'("(?:\\.|[^"\\])*"|#[^\n]*)')
    return pattern.sub(lambda m: m.group(0) if m.group(0).startswith('"') else "", text)


def _load_source_manifest() -> tuple[dict[str, list[str]], list[str]]:
    try:
        manifest = json.loads((ROOT / 'targets/sources.json').read_text(encoding='utf-8'))
    except (OSError, ValueError) as exc:
        return {}, [f'[source-manifest] cannot read targets/sources.json: {exc}']
    if not isinstance(manifest, dict) or type(manifest.get('schema')) is not int or manifest['schema'] != 1:
        return {}, ['[source-manifest] targets/sources.json requires schema 1']

    groups: dict[str, list[str]] = {}
    errors: list[str] = []
    for key in (*SOURCE_GROUPS, *TEST_GROUPS, 'tests.unit_shared_sources'):
        entries = manifest
        for part in key.split('.'):
            entries = entries.get(part) if isinstance(entries, dict) else None
        if not isinstance(entries, list) or not all(isinstance(p, str) for p in entries):
            errors.append(f'[source-manifest] {key} must be a list of paths')
            continue
        if entries != sorted(entries):
            errors.append(f'[source-manifest] {key} must be lexicographically sorted')
        seen: set[str] = set()
        groups[key] = []
        for rel in entries:
            if rel in seen:
                errors.append(f'[source-manifest] duplicate in {key}: {rel}')
                continue
            seen.add(rel)
            path = pathlib.Path(rel)
            if ('\\' in rel or path.anchor or '..' in path.parts or path.as_posix() != rel or '\0' in rel):
                errors.append(f'[source-manifest] {key} requires relative paths with forward slashes: {rel!r}')
            elif not (ROOT / path).is_file():
                errors.append(f'[source-manifest] {key} lists missing file: {rel!r}')
            else:
                groups[key].append(rel)
    return groups, errors


def _scan_core_purity_file(file_path: pathlib.Path, rel: str, errors: list[str]) -> None:
    cleaned = strip_cpp_comments(file_path.read_text(encoding="utf-8"))
    for lineno, line in enumerate(cleaned.splitlines(), 1):
        if FORBIDDEN_CORE_INCLUDES.search(line):
            errors.append(f"[core-purity] {rel}:{lineno}: forbidden include: {line.strip()}")


def check_core_purity(groups: dict[str, list[str]] | None = None) -> list[str]:
    errors: list[str] = []
    checked_paths: set[str] = set()

    for rel_dir in (
        "src/playback/core",
        "src/playback/game",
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

    if groups is None:
        groups, parse_errors = _load_source_manifest()
        errors.extend(parse_errors)
    for rel_path in groups.get('core', []):
        file_path = ROOT / rel_path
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


GAME_DOMAINS = {'audio', 'client', 'render', 'system', 'view', 'world'}
GAME_HEADERS = {'System.h', 'PlatformHost.h'}
CAP_HEADERS = {
    'WorldTypes.h', 'SessionCap.h', 'PacketBridgeCap.h', 'ActorAccessCap.h', 'TerrainAccessCap.h',
    'PersistentWorldCap.h', 'CameraPresentationCap.h', 'RenderAudioCap.h',
}
GAME_DOMAIN_CAPS = {
    'audio': {'RenderAudioCap.h'},
    'client': {'SessionCap.h', 'PacketBridgeCap.h'},
    'render': {'RenderAudioCap.h'},
    'view': {'CameraPresentationCap.h'},
    'world': CAP_HEADERS - {'WorldTypes.h', 'CameraPresentationCap.h', 'RenderAudioCap.h'},
}
GAME_CAP_INCLUDES = {
    'PlatformHost.h': CAP_HEADERS - {'WorldTypes.h'},
    'SessionCap.h': {'WorldTypes.h'},
    'PacketBridgeCap.h': {'WorldTypes.h', 'SessionCap.h'},
    'ActorAccessCap.h': {'WorldTypes.h'},
    'TerrainAccessCap.h': {'WorldTypes.h'},
    'PersistentWorldCap.h': {'WorldTypes.h'},
}
GAME_STANDARD_INCLUDE = re.compile(
    r'<(?:array|cstddef|cstdint|functional|optional|span|string|string_view|utility|variant|vector)>'
)
GAME_VALUE_HEADERS = {
    'ActorAccessCap.h': {'"playback/core/replay/EntityRenderPoseStore.h"'},
    'RenderAudioCap.h': {'"playback/core/replay/ReplaySampleTime.h"'},
    'CameraPresentationCap.h': {'"playback/core/model/SceneVisibility.h"', '"playback/core/recording/CaptureValues.h"'},
    'WorldTypes.h': {'"playback/core/protocol/WorldConfiguration.h"', '"playback/core/recording/CaptureValues.h"'},
}


def check_game_headers() -> list[str]:
    base = ROOT / 'src/playback/game'
    if not base.is_dir() or base.is_symlink():
        return ['[game-headers] expected directory src/playback/game/']
    errors: list[str] = []
    headers = []
    for directory, expected in ((base, GAME_HEADERS | {'caps'}), (base / 'caps', CAP_HEADERS)):
        if directory.is_symlink() or not directory.is_dir():
            break  # Already reported while checking the parent.
        found = set()
        for path in sorted(directory.iterdir()):
            is_caps = directory == base and path.name == 'caps'
            if (path.name not in expected or path.is_symlink() or
                    not (path.is_dir() if is_caps else path.is_file())):
                errors.append(f'[game-headers] unexpected entry: {path.relative_to(ROOT).as_posix()}')
                continue
            found.add(path.name)
            if not is_caps:
                headers.append(path)
        for name in sorted(expected - found):
            errors.append(f'[game-headers] missing {directory.relative_to(ROOT).as_posix()}/{name}')

    for path in headers:
        rel = path.relative_to(ROOT).as_posix()
        allowed = {f'"playback/game/caps/{h}"' for h in GAME_CAP_INCLUDES.get(path.name, ())}
        required = allowed.copy() if path.parent == base else set()
        allowed.update(GAME_VALUE_HEADERS.get(path.name, ()))
        if path.name != 'System.h':
            allowed.add('"playback/game/System.h"')
            if path.parent == base:
                allowed.add('"System.h"')
        for lineno, line in enumerate(_cpp_directive_text(path).splitlines(), 1):
            directive = re.match(r'^\s*(?:#|%:)\s*(.*?)\s*$', line)
            if not directive or re.fullmatch(r'pragma\s+once', directive[1]):
                continue
            include = re.fullmatch(r'include\s*(.*)', directive[1])
            if include and (GAME_STANDARD_INCLUDE.fullmatch(include[1]) or include[1] in allowed):
                required.discard(include[1])
                continue
            errors.append(f'[game-headers] {rel}:{lineno}: forbidden directive: {line.strip()}')
        for missing in sorted(required):
            errors.append(f'[game-headers] {rel}: missing required include {missing}')
    return errors


PARITY_CAPABILITIES = {
    'recording', 'replay_isolation', 'live_world_snapshots', 'followed_hud_and_hands',
    'entity_visibility_filtering', 'solid_sky_override', 'particle_render_and_clear',
    'fmod_nrt_audio_export', 'memory_sound_recording', 'export_frame_control',
    'resource_pack_loading', 'screen_preview_capture',
}
# The offline test includes these providers on Windows; Android links them directly.
ANCHOR_TEST = 'tests/unit/platform/android_anchors_and_policy_test.cpp'
ANCHOR_PROVIDERS = {
    f'src/playback/platform/android/mc/anchors/{name}.cpp'
    for name in ('RuntimeImage', 'ElfImage', 'AndroidGameAnchors')
}
ANCHOR_TEST_INCLUDES = {f'#include "{path[4:]}"' for path in ANCHOR_PROVIDERS} | {
    '#include "playback/platform/android/mc/AndroidCapabilityProbe.h"',
    '#include "playback/platform/android/runtime/AndroidGameAnchors.h"',
}
ANDROID_STUB_MARKER = re.compile(
    r'\bTODO\s*\(\s*android-|\b(?:not[ _-]*(?:yet[ _-]*)?implemented|unimplemented|stubbed)\b|'
    r'(?://\s*|/\*+\s*|"|\b(?:android|temporary|todo:?)[ _-]+)(?:stub|placeholder)\b|'
    r'\b(?-i:STUB|PLACEHOLDER)\b|\b(?:stub|placeholder)\s*:',
    re.IGNORECASE | re.MULTILINE,
)
ANDROID_SOFT_SKIP_MARKER = re.compile(
    r'desktop\b.{0,24}\bhint|accepts?\s+it\s+without|without\s+changing\s+policy|'
    r'no-op\s+on\s+android|ignored\s+on\s+android',
    re.IGNORECASE,
)
PARITY_WAIVER_TAG_RE = re.compile(r'PARITY-WAIVER:([A-Za-z0-9._-]+)')
PARITY_WAIVER_KEYS = frozenset({'id', 'behavior', 'platform', 'rationale', 'owner', 'expires'})
REQUIRED_BEHAVIORS = frozenset({
    'render_pose_scope',
    'tick_move',
    'simulation_reset',
    'walk_history',
    'idle_route',
    'auto_pause',
    'focus_override',
    'eco_mode_recovery',
    'observer_identity_isolation',
})
ANDROID_ANCHOR_PREDICATE_RE = re.compile(r'\bbool\s+(has\w+(?:Anchors|Hooks))\s*\(\s*\)\s*const\b')
POSE_SNAP_DEFAULT_RE = re.compile(r'\bbool\s+snap\s*=\s*false\b')


def _strip_disabled_blocks(text: str) -> str:
    """Discard literal-zero branches while retaining possible macro-dependent paths."""
    output = []
    # Each frame tracks parent activity and whether another branch can run.
    stack = []
    active = True
    for line in text.splitlines(keepends=True):
        directive = re.match(r'\s*#\s*(if|ifdef|ifndef|elif|else|endif)\b(.*)', line)
        if not directive:
            if active:
                output.append(line)
            continue
        kind, expr = directive.groups()
        if kind in ('if', 'ifdef', 'ifndef'):
            stack.append((active, active))
        elif not stack:
            raise ValueError(f'unmatched #{kind}')
        if kind == 'endif':
            active, _ = stack.pop()
        else:
            parent, available = stack[-1]
            condition = re.sub(r'\s+', '', expr) if kind in ('if', 'elif') else ''
            active = available and condition not in ('0', '(0)')
            if kind == 'else' or condition in ('1', '(1)'):
                stack[-1] = (parent, False)
    if stack:
        raise ValueError('unterminated conditional directive')
    return ''.join(output)


def _api_signature(result: str, name: str, params: str) -> str:
    def canonical(value: str) -> str:
        value = re.sub(r'\b(?:playback::)?game::|\bplayback::(?=core::)', '', value)
        value = re.sub(r'\bworld::(?=ActorCapture(?:Options|Batch)\b)', '', value)
        value = re.sub(r'\bstd::(?=u?int\d+_t\b)|\bcore::model::(?=Vec3\b)', '', value)
        return re.sub(r'\s+', '', value)

    # Strip optional argument names, keeping nested callback and template types intact.
    args = []
    depth = begin = 0
    for i, char in enumerate(params + ','):
        if char in '(<[':
            depth += 1
        elif char in ')>]':
            depth -= 1
        elif char == ',' and not depth:
            arg = params[begin:i].split('=', 1)[0].strip()
            arg = re.sub(r'(?<=[\s*&>])(?!const\b|volatile\b)[A-Za-z_]\w*$', '', arg)
            args.append(canonical(arg))
            begin = i + 1
    return f"{canonical(result)} {name}({','.join(args)})"


def _game_signatures(text: str, *, definitions: bool, inline_only: bool = False) -> list[str]:
    """Scan namespace-level signatures in the game API's value-type C++ subset."""
    text = CPP_COMMENT_OR_STR_RE.sub(' ', text.replace('\\\n', ''))
    text = _strip_disabled_blocks(text)
    text = re.sub(r"(?m)^[ \t]*#.*|'(?:\\.|[^'\\\n])'|\[\[.*?\]\]", ' ', text)
    signatures = []
    # None denotes a non-public scope (class, anonymous namespace, function body, etc.).
    scopes = ['']
    start = 0
    for token in re.finditer(r'[{};]', text):
        delimiter = token[0]
        head = text[start:token.start()].strip()
        start = token.end()
        if delimiter == '}':
            if len(scopes) > 1:
                scopes.pop()
            continue
        scope = scopes[-1]
        if delimiter == '{':
            ns = re.fullmatch(r'namespace\s+([\w:]+)', head)
            scopes.append(scope + ns[1] + '::' if ns and scope is not None else None)
        if scope is None or definitions != (delimiter == '{') or '(' not in head:
            continue
        if re.match(r'(?:static|static_assert|using|typedef)\b', head):
            continue
        match = re.fullmatch(r'([^()=]+?)[\s*&]([\w:]+)\s*\((.*)\)\s*(noexcept)?\s*(?:try)?', head, re.S)
        if not match:
            if not definitions and scope.startswith('playback::game::'):
                raise ValueError(f'unsupported game declaration: {head}')
            continue
        name = scope + match[2]
        if definitions and not name.startswith('playback::game::'):
            continue
        result = head[:match.start(2)]
        if inline_only and not re.search(r'\binline\b', result):
            continue
        result = re.sub(r'\b(?:inline|extern)\b', '', result)
        signatures.append(_api_signature(result, name, match[3]) + (' noexcept' if match[4] else ''))
    return signatures


def _unique_contract_keys(pairs: list[tuple[str, object]]) -> dict:
    result = {}
    for key, value in pairs:
        if key in result:
            raise ValueError(f'duplicate JSON key: {key}')
        result[key] = value
    return result


def _contract_object(value, label: str, keys: set[str]) -> dict:
    if not isinstance(value, dict) or set(value) != keys:
        raise ValueError(f'{label} requires keys {sorted(keys)}')
    return value


def _contract_strings(value, label: str) -> set[str]:
    if (not isinstance(value, list) or not value or not all(isinstance(v, str) and v.strip() for v in value)
            or len(set(value)) != len(value)):
        raise ValueError(f'{label} requires a non-empty list of unique strings')
    return set(value)


def _check_anchor_policy(policy: dict) -> set[str]:
    _contract_object(policy, 'android_anchor_policy', {
        'supported_version_lines',
        'required_all_versions',
        'version_boundaries',
        'internal_predicates',
    })
    lines = _contract_strings(policy['supported_version_lines'], 'supported_version_lines')
    matrix = json.loads((ROOT / 'targets/matrix.json').read_text(encoding='utf-8'))
    # Experimental Android packages are shipped and must be covered too.
    expected = {f"1.{t.get('mc_version')}" for t in matrix['targets'] if isinstance(t, dict)
                and t.get('os') == 'android' and t.get('tier') in ('active', 'experimental')}
    if lines != expected or any(not re.fullmatch(r'1\.\d+\.\d+', line) for line in lines):
        raise ValueError(f'supported_version_lines: missing {sorted(expected - lines)}, stale {sorted(lines - expected)}')

    required = _contract_strings(policy['required_all_versions'], 'required_all_versions')
    if len(required) < 25:
        raise ValueError('incomplete required_all_versions predicate list')
    boundaries = policy['version_boundaries']
    if not isinstance(boundaries, list) or not boundaries:
        raise ValueError('version_boundaries requires a non-empty list')
    conditional = set()
    for entry in boundaries:
        _contract_object(entry, 'version boundary', {'predicate', 'required_from', 'reason'})
        if not all(isinstance(v, str) and v.strip() for v in entry.values()):
            raise ValueError(f'invalid version boundary: {entry}')
        name = entry['predicate']
        if name in required or name in conditional or entry['required_from'] not in lines:
            raise ValueError(f'duplicate predicate or unsupported version boundary: {entry}')
        conditional.add(name)
    raw_internal = policy['internal_predicates']
    if (not isinstance(raw_internal, list)
            or not all(isinstance(v, str) and v.strip() for v in raw_internal)
            or len(set(raw_internal)) != len(raw_internal)):
        raise ValueError('internal_predicates requires a list of unique non-empty strings')
    internal = set(raw_internal)
    overlap = (internal & required) | (internal & conditional)
    if overlap:
        raise ValueError(f'internal_predicates overlaps required/boundary predicates: {sorted(overlap)}')
    runtime = ROOT / 'src/playback/platform/android/runtime'
    known = set()
    for header in ('AndroidGameAnchors.h', 'AndroidPacketAnchors.h'):
        source = strip_cpp_comments((runtime / header).read_text(encoding='utf-8'))
        known.update(re.findall(r'\bbool\s+(has\w+)\s*\(\s*\)\s*const\b', source))
    unknown = (required | conditional | internal) - known
    if unknown:
        raise ValueError(f'unknown Android anchor predicates: {sorted(unknown)}')
    return conditional


def _parse_parity_waivers(raw: object) -> dict[str, dict]:
    if not isinstance(raw, list):
        raise ValueError('parity_waivers must be a list')
    waivers: dict[str, dict] = {}
    for entry in raw:
        _contract_object(entry, 'parity waiver', set(PARITY_WAIVER_KEYS))
        for field in PARITY_WAIVER_KEYS:
            if not isinstance(entry[field], str) or not entry[field].strip():
                raise ValueError(f'parity waiver field {field!r} must be a non-empty string')
        wid = entry['id']
        if wid in waivers:
            raise ValueError(f'duplicate parity waiver id: {wid}')
        if entry['platform'] not in ('windows', 'android'):
            raise ValueError(f'invalid parity waiver platform for {wid}: {entry["platform"]!r}')
        try:
            datetime.date.fromisoformat(entry['expires'])
        except ValueError as exc:
            raise ValueError(f'invalid ISO expiry date for parity waiver {wid}: {entry["expires"]!r}') from exc
        waivers[wid] = entry
    return waivers


def _check_required_behaviors(
    behaviors: object, registered_unit_tests: set[str], registered_contract_tests: set[str],
) -> list[str]:
    errors: list[str] = []
    if not isinstance(behaviors, dict) or set(behaviors) != REQUIRED_BEHAVIORS:
        raise ValueError(f'required_behaviors requires keys {sorted(REQUIRED_BEHAVIORS)}')
    for name, entry in sorted(behaviors.items()):
        label = f'required_behaviors.{name}'
        keys = {'shared_header', 'windows_binding', 'android_binding', 'unit_test'}
        observer = name == 'observer_identity_isolation'
        if observer:
            keys.add('test_tokens')
        _contract_object(entry, label, keys)
        shared_rel = entry['shared_header']
        if not isinstance(shared_rel, str) or not (ROOT / shared_rel).is_file():
            errors.append(f'[parity-contract] required_behaviors.{name}: missing shared_header {shared_rel!r}')
        unit_rel = entry['unit_test']
        group, registered = ('tests.contract', registered_contract_tests) if observer else ('tests.unit', registered_unit_tests)
        if not isinstance(unit_rel, str) or unit_rel not in registered or not (ROOT / unit_rel).is_file():
            errors.append(f'[parity-contract] {label}: unit_test not registered in {group}: {unit_rel!r}')
        elif observer:
            tokens = _contract_strings(entry['test_tokens'], f'{label}.test_tokens')
            if len(tokens) < 7:
                errors.append(f'[parity-contract] {label}: expected at least seven observer tests')
            code = _contract_code((ROOT / unit_rel).read_text(encoding='utf-8-sig'))
            cases = set(re.findall(r'\bTEST\s*\(\s*ObserverPresentationContractTest\s*,\s*(\w+)\s*\)', code))
            for missing in sorted(tokens - cases):
                errors.append(f'[parity-contract] {label}: missing test {missing!r} in {unit_rel}')
        for platform in ('windows', 'android'):
            label = f'required_behaviors.{name}.{platform}_binding'
            binding = entry[f'{platform}_binding']
            if not isinstance(binding, dict):
                raise ValueError(f'{label} must be an object')
            allowed = {'file', 'tokens'} | ({'optional', 'rationale'} if name == 'simulation_reset' else set())
            extra = set(binding) - allowed
            if extra or 'file' not in binding or 'tokens' not in binding:
                raise ValueError(f'{label} requires file and tokens (allowed: {sorted(allowed)})')
            is_optional = bool(binding.get('optional', False))
            if is_optional and (not isinstance(binding.get('rationale'), str) or not binding['rationale'].strip()):
                raise ValueError(f'{label}: optional binding requires a non-empty rationale')
            rel = binding['file']
            path = ROOT / rel if isinstance(rel, str) else None
            if not isinstance(rel, str) or path is None or not path.is_file():
                if not is_optional:
                    errors.append(f'[parity-contract] {label}: missing file {rel!r}')
                continue
            tokens = _contract_strings(binding['tokens'], f'{label}.tokens')
            code = strip_cpp_comments(path.read_text(encoding='utf-8-sig'))
            for token in sorted(tokens):
                if token not in code:
                    errors.append(f'[parity-contract] {label}: missing token {token!r} in {rel}')
    return errors


def _check_windows_hook_mapping(mapping: object, optional_features: dict) -> list[str]:
    errors: list[str] = []
    if not isinstance(mapping, dict):
        raise ValueError('windows_hook_mapping must be an object')
    windows = ROOT / 'src/playback/platform/windows'
    actual = {p.name for folder in ('hooks', 'visuals') for p in (windows / folder).glob('*.cpp') if p.is_file()}
    mapped = set(mapping)
    for missing in sorted(actual - mapped):
        errors.append(f'[parity-contract] windows_hook_mapping: missing mapping for {missing}')
    for stale in sorted(mapped - actual):
        errors.append(f'[parity-contract] windows_hook_mapping: stale mapping for {stale}')
    for hook_name, entry in sorted(mapping.items()):
        if not isinstance(entry, dict) or entry.get('kind') not in ('parity', 'platform_optional'):
            raise ValueError(f'windows_hook_mapping.{hook_name}: kind must be "parity" or "platform_optional"')
        if entry['kind'] == 'parity':
            _contract_object(entry, f'windows_hook_mapping.{hook_name}', {'kind', 'behaviors', 'android_equivalent'})
            _contract_strings(entry['behaviors'], f'windows_hook_mapping.{hook_name}.behaviors')
            eq = entry['android_equivalent']
            if not isinstance(eq, str) or not (ROOT / eq).is_file():
                errors.append(f'[parity-contract] windows_hook_mapping.{hook_name}: missing android_equivalent {eq!r}')
        else:
            _contract_object(entry, f'windows_hook_mapping.{hook_name}', {'kind', 'optional_feature', 'rationale'})
            if entry['optional_feature'] not in optional_features:
                errors.append(
                    f'[parity-contract] windows_hook_mapping.{hook_name}: unknown optional_feature '
                    f'{entry["optional_feature"]!r}'
                )
            if not isinstance(entry['rationale'], str) or not entry['rationale'].strip():
                raise ValueError(f'windows_hook_mapping.{hook_name}.rationale must be a non-empty string')
    return errors


def _check_android_soft_skip_markers(
    waivers: dict[str, dict],
    today: datetime.date | None = None,
) -> list[str]:
    errors: list[str] = []
    check_date = today or datetime.date.today()
    for path in _platform_game_files('android'):
        text = path.read_text(encoding='utf-8-sig')
        lines = text.splitlines()
        for marker in ANDROID_SOFT_SKIP_MARKER.finditer(text):
            line_no = text.count('\n', 0, marker.start()) + 1
            window = '\n'.join(lines[max(0, line_no - 3):min(len(lines), line_no + 2)])
            tags = PARITY_WAIVER_TAG_RE.findall(window)
            valid = False
            reason = 'missing PARITY-WAIVER:<ID>'
            for wid in tags:
                waiver = waivers.get(wid)
                if waiver is None:
                    reason = f'unknown PARITY-WAIVER:{wid}'
                    continue
                if datetime.date.fromisoformat(waiver['expires']) < check_date:
                    reason = f'expired PARITY-WAIVER:{wid} (expired {waiver["expires"]})'
                    continue
                valid = True
                break
            if not valid:
                errors.append(
                    f'[parity-contract] {path.relative_to(ROOT)}:{line_no}: '
                    f'soft-skip marker {marker[0].strip()!r} ({reason})'
                )
    return errors


def _platform_game_files(platform: str) -> list[pathlib.Path]:
    base = ROOT / 'src/playback/platform' / platform
    return sorted(path for layer in ('mc', 'drivers') for path in (base / layer).rglob('*')
                  if path.suffix.lower() in CPP_FILES and path.is_file())


EXPECTED_DRIVER_FILES = frozenset({
    'AudioDriver.cpp',
    'ClientDriver.cpp',
    'RenderDriver.cpp',
    'SystemDriver.cpp',
    'ViewDriver.cpp',
    'WorldActorDriver.cpp',
    'WorldInternal.h',
    'WorldPacketDriver.cpp',
    'WorldPersistentDriver.cpp',
    'WorldSessionDriver.cpp',
    'WorldTerrainDriver.cpp',
})


def check_driver_filename_parity() -> list[str]:
    errors: list[str] = []
    files: dict[str, set[str]] = {}
    for platform in ('windows', 'android'):
        directory = ROOT / 'src/playback/platform' / platform / 'drivers'
        if not directory.is_dir():
            errors.append(f'[driver-parity] missing directory: {directory.relative_to(ROOT)}')
            continue
        files[platform] = {p.relative_to(directory).as_posix() for p in directory.rglob('*') if p.is_file()}
        if not files[platform]:
            errors.append(f'[driver-parity] empty directory: {directory.relative_to(ROOT)}')
    if not errors:
        for platform, peer in (('windows', 'android'), ('android', 'windows')):
            for name in sorted(files[peer] - files[platform]):
                errors.append(f'[driver-parity] missing {platform}/drivers/{name}')
        for name in sorted(EXPECTED_DRIVER_FILES - files['windows']):
            errors.append(f'[driver-parity] missing expected driver file: {name}')
        for name in sorted(files['windows'] - EXPECTED_DRIVER_FILES):
            errors.append(f'[driver-parity] unexpected driver file: {name}')
    return errors


DRIVER_INTERFACES = {
    'SystemDriver.cpp': {'ISystemCap', 'IPlatformHost'},
    'ClientDriver.cpp': {'IClientSessionCap', 'IClientPacketCap'},
    'ViewDriver.cpp': {'ICameraPresentationCap'},
    'RenderDriver.cpp': {'IRenderCap'},
    'AudioDriver.cpp': {'IAudioCap'},
    'WorldSessionDriver.cpp': {'IWorldSessionCap'},
    'WorldPacketDriver.cpp': {'IWorldPacketCap'},
    'WorldActorDriver.cpp': {'IActorAccessCap'},
    'WorldTerrainDriver.cpp': {'ITerrainAccessCap'},
    'WorldPersistentDriver.cpp': {'IPersistentWorldCap'},
}
HOST_ACCESSORS = {
    'ISystemCap': 'system', 'IClientSessionCap': 'clientSession', 'IWorldSessionCap': 'worldSession',
    'IClientPacketCap': 'clientPackets', 'IWorldPacketCap': 'worldPackets', 'IActorAccessCap': 'actors',
    'ITerrainAccessCap': 'terrain', 'IPersistentWorldCap': 'persistentWorld',
    'ICameraPresentationCap': 'camera', 'IRenderCap': 'render', 'IAudioCap': 'audio',
}
INTERFACE_HEADERS = {
    'System.h': {'ISystemCap'}, 'PlatformHost.h': {'IPlatformHost'},
    'SessionCap.h': {'IClientSessionCap', 'IWorldSessionCap'},
    'PacketBridgeCap.h': {'IClientPacketCap', 'IWorldPacketCap'},
    'RenderAudioCap.h': {'IRenderCap', 'IAudioCap'},
    'ActorAccessCap.h': {'IActorAccessCap'}, 'TerrainAccessCap.h': {'ITerrainAccessCap'},
    'PersistentWorldCap.h': {'IPersistentWorldCap'}, 'CameraPresentationCap.h': {'ICameraPresentationCap'},
}
LIFECYCLE = {
    'Context& playback::game::activeContext()', 'Context* playback::game::createContext()',
    'void playback::game::destroyContext(Context*)',
}
INTERFACE_NAME = r'I(?:\w+Cap|PlatformHost)'
FINAL_CLASS = re.compile(r'\b(class|struct)\s+(\w+)\s+final\s*:\s*([^;{}]+)\{')


def _contract_code(text: str) -> str:
    code = _strip_disabled_blocks(ABI_NON_CODE.sub(' ', text.replace('\\\n', '')))
    return re.sub(r'(?m)^[ \t]*#.*|\[\[.*?\]\]', ' ', code)


def _members(code: str, start: int):
    """Yield direct member heads, skipping nested classes and function bodies."""
    depth = 0
    for token in re.compile(r'[{};]').finditer(code, start):
        if token[0] == '}':
            if not depth:
                return
            depth -= 1
        elif not depth:
            yield code[start:token.start()].strip(), token[0]
            depth += token[0] == '{'
        elif token[0] == '{':
            depth += 1
        if not depth:
            start = token.end()
    raise ValueError('unterminated contract class')


def _method_signature(head: str) -> str:
    head = re.sub(r'^(?:(?:public|private|protected)\s*:\s*|(?:inline|virtual)\s+)*', '', head)
    match = re.fullmatch(r'([^()]+?)[\s*&](\w+)\s*\((.*)\)\s*(const\s*)?(noexcept)?\s*(?:try)?', head, re.S)
    if not match:
        raise ValueError(f'unsupported contract method: {head}')
    return (_api_signature(head[:match.start(2)], match[2], match[3])
            + (' const' if match[4] else '') + (' noexcept' if match[5] else ''))


CAP_NAMESPACE = {
    'ISystemCap': 'system', 'IClientSessionCap': 'client', 'IClientPacketCap': 'client',
    'IWorldSessionCap': 'world', 'IWorldPacketCap': 'world', 'IActorAccessCap': 'world',
    'ITerrainAccessCap': 'world', 'IPersistentWorldCap': 'world',
    'ICameraPresentationCap': 'view', 'IRenderCap': 'render', 'IAudioCap': 'audio',
}


def _wrapper_signature(interface: str, method: str) -> str:
    result, function = method.split(' ', 1)
    name, args = function.split('(', 1)
    separator = '' if args.startswith(')') else ','
    return f'{result} playback::game::{CAP_NAMESPACE[interface]}::{name}(Context&{separator}{args}'


def _interfaces(headers: dict[str, str]) -> tuple[dict[str, set[str]], set[str]]:
    methods = {}
    system_api = set()
    for rel, text in headers.items():
        code = _contract_code(text)
        filename = pathlib.Path(rel).name
        required = set(LIFECYCLE) if filename == 'System.h' else set()
        wrappers = set(_game_signatures(text, definitions=True, inline_only=True))
        for cls in re.finditer(rf'\b(class|struct)\s+({INTERFACE_NAME})\s*\{{', code):
            name = cls[2]
            if name in methods or name not in INTERFACE_HEADERS.get(filename, set()):
                raise ValueError(f'{rel}: duplicate or unexpected interface {name}')
            accessor = 'host' if name == 'IPlatformHost' else name[1].lower() + name[2:]
            required.add(f'{name}& playback::game::{accessor}(Context&) noexcept')
            public = cls[1] == 'struct'
            pure = set()
            for head, delimiter in _members(code, cls.end()):
                access = re.match(r'(public|private|protected)\s*:', head)
                if access:
                    public = access[1] == 'public'
                if '~' in head or (name == 'IPlatformHost' and delimiter == '{' and not re.search(r'\bvirtual\b', head)):
                    continue
                if (not public or delimiter != ';' or not re.search(r'\bvirtual\b', head)
                        or not re.search(r'=\s*0$', head)):
                    raise ValueError(f'{name}: expected public pure virtual method: {head}')
                signature = _method_signature(head.rsplit('=', 1)[0].strip())
                if signature in pure:
                    raise ValueError(f'{name}: duplicate {signature}')
                pure.add(signature)
            if not pure:
                raise ValueError(f'{name}: no pure virtual methods')
            if name != 'IPlatformHost':
                missing = {_wrapper_signature(name, method) for method in pure} - wrappers
                if missing:
                    raise ValueError(f'{rel}: {name} missing inline forwarding wrappers: {sorted(missing)}')
            methods[name] = pure
        declared = set(_game_signatures(text, definitions=False))
        if required != declared:
            raise ValueError(f'{rel}: missing declarations {sorted(required - declared)}, '
                             f'unassigned game declarations {sorted(declared - required)}')
        system_api.update(required)
    missing = {*HOST_ACCESSORS, 'IPlatformHost'} - methods.keys()
    if missing:
        raise ValueError(f'missing interfaces: {sorted(missing)}')
    required = {f'{cap}& {accessor}() noexcept' for cap, accessor in HOST_ACCESSORS.items()}
    if missing := required - methods['IPlatformHost']:
        raise ValueError(f'IPlatformHost missing accessors: {sorted(missing)}')
    return methods, system_api


def _out_of_line_methods(code: str, owner: str) -> list[str]:
    signatures = []
    qualifier = re.compile(rf'\b(?:\w+\s*::\s*)*{owner}\s*::\s*(?=\w+\s*\()')
    for body in re.finditer(r'(?:^|(?<=[;{}]))([^;{}]+)\{', code):
        head = body[1].strip()
        match = qualifier.search(head)
        if match and match.start() and '(' not in head[:match.start()] and '=' not in head:
            signatures.append(_method_signature(head[:match.start()] + head[match.end():]))
    return signatures


def _driver_errors(rel: str, text: str, expected: set[str], methods: dict[str, set[str]]) -> list[str]:
    code = _contract_code(text)
    errors = []
    seen = set()
    for cls in FINAL_CLASS.finditer(code):
        bases = set()
        for base in cls[3].split(','):
            if cls[1] == 'class' and not re.search(r'\bpublic\b', base):
                continue
            if re.search(r'\b(?:private|protected)\b', base):
                continue
            if match := re.search(rf'\b({INTERFACE_NAME})\s*$', base):
                bases.add(match[1])
        if not bases:
            continue
        overrides = set()
        definitions = _out_of_line_methods(code, cls[2])
        for head, delimiter in _members(code, cls.end()):
            if re.search(r'\boverride\b', head) and '~' not in head:
                signature = _method_signature(re.sub(r'\b(?:override|final)\b', '', head).strip())
                if delimiter == '{':
                    definitions.append(signature)
                if signature in overrides or definitions.count(signature) > 1:
                    errors.append(f'{rel}: duplicate override {cls[2]}::{signature}')
                if signature in definitions:
                    overrides.add(signature)
        for base in sorted(bases):
            if base not in expected or base in seen:
                errors.append(f'{rel}: unexpected or duplicate final subclass of {base}')
            seen.add(base)
            for missing in sorted(methods.get(base, set()) - overrides):
                errors.append(f'{rel}: {cls[2]} missing override definition for {base}: {missing}')
    for base in sorted(expected - seen):
        errors.append(f'{rel}: missing final subclass of {base}')
    return [f'[parity-contract] {error}' for error in errors]


def _has_game_definition(text: str, *, header: bool = False) -> bool:
    code = ABI_NON_CODE.sub(' ', text.replace('\\\n', ''))
    code = re.sub(r'(?m)^[ \t]*#.*|\[\[.*?\]\]', ' ', code)
    subclasses = re.finditer(r'\b(?:class|struct)\s+\w+(?:\s+final)?\s*:(?!:)\s*([^;{}]+)\{', code)
    if any(re.search(rf'\b{INTERFACE_NAME}\b', cls[1]) for cls in subclasses):
        return True
    # Track namespace boundaries so a forward declaration cannot absorb a later body.
    scopes = ['']
    start = 0
    for token in re.finditer(r'[{};]', code):
        head = code[start:token.start()].strip()
        start = token.end()
        if token[0] == '}':
            if len(scopes) > 1:
                scopes.pop()
        elif token[0] == '{':
            ns = re.fullmatch(r'(?:inline\s+)?namespace\s+([\w:\s]+)', head)
            scopes.append(scopes[-1] + (re.sub(r'\s+', '', ns[1]) + '::' if ns else ''))
            if ns or '(' not in head or re.match(r'(?:if|for|while|switch|catch)\b', head):
                continue
            # Match the function name, not a qualified type or a call in a condition.
            qualifier = '' if re.search(r'\bgame::', scopes[-1]) else r'(?:playback\s*::\s*)?game\s*::\s*'
            prefix = r'(?:[^()=]*\bdecltype\s*\([^)]*\)\s*|[^()=]*?)'
            match = re.fullmatch(prefix + r'\b(' + qualifier + r'(?:\w+\s*::\s*)*\w+)\s*\(.*\)\s*'
                                 r'(?:noexcept\s*)?(?:->\s*[^;{}]+)?(?:try)?', head, re.S)
            if match:
                name = scopes[-1] + re.sub(r'\s+', '', match[1])
                if not header or re.search(r'\bgame::(?:(?:system|client|world|view|render|audio)::|'
                                           r'(?:activeContext|createContext|destroyContext|host|\w+Cap)$)', name):
                    return True
    return False


def check_no_game_defs_in_mc(errors: list[str]) -> None:
    for platform in ('windows', 'android'):
        directory = ROOT / 'src/playback/platform' / platform / 'mc'
        for path in sorted(directory.rglob('*')):
            if path.suffix.lower() not in CPP_FILES or not path.is_file():
                continue
            implementation = path.suffix == '.C' or path.suffix.lower() in CPP_IMPLEMENTATIONS
            if _has_game_definition(path.read_text(encoding='utf-8-sig'), header=not implementation):
                errors.append(f'[game-drivers] {path.relative_to(ROOT).as_posix()}: move game definitions to drivers/')


def _render_body(code: str, signature: str) -> tuple[tuple[str, ...], str]:
    """Capture parameter names and isolate the definition, including nested lambdas."""
    head = re.search(rf'\b{signature}\s*\{{', code)
    if head:
        depth = 1
        for token in re.compile(r'[{}]').finditer(code, head.end()):
            depth += 1 if token[0] == '{' else -1
            if not depth:
                body = code[head.end():token.start()]
                return head.groups(), re.sub(r'\s*([^\w\s])\s*', r'\1', body).strip()
    return (), ''


_FRAME_PARAM = r'\s*\(\s*(?:\w+::)*PreviewFrameSamples\s+const\s*&\s*(\w+)\s*,'
_TIME_PARAM = r'\s*[^,()]*?ReplaySampleTime\s*>?\s*const\s*&\s*(\w+)\s*'
_UI_CLOCK = re.compile(r'(?:\.|->|::)\s*(currentTick|playbackSpeed)\b')
_INDEPENDENT_SAMPLE = re.compile(
    r'\b(?:cameraSample|entitySample|resolveCameraPreviewPartial|resolvePreviewPartial|'
    r'previewPartialTick|fromPreview|fromRational)\s*\('
)


def _resamples_in_helper(body: str) -> bool:
    return bool(_UI_CLOCK.search(body) or _INDEPENDENT_SAMPLE.search(body)
                or re.search(r'(?<!\.)(?<!->)\b(?:snapshot|liveRenderClock|resolvePreviewFrame)\(', body))


def _follow_consumes_samples(code: str) -> bool:
    params, body = _render_body(code, r'EditorContext::sampleFollowCamera' + _FRAME_PARAM + r'[^)]*\)\s*const')
    if not params:
        return False
    # The replay tick is used to validate the shot; neither sample may be built from it.
    time = re.search(rf'\b(\w+)={params[0]}\.followTime;', body)
    entity = re.search(rf'\b(\w+)={params[0]}\.entityTime;', body)
    return bool(time and entity and time[1] != entity[1]
                and f'->sample(*{time[1]},{entity[1]})' in body
                and f'.sampleManualFollowCamera(*{entity[1]},' in body
                and f'.sampleEntityAnchor(*{entity[1]},' in body
                and not _resamples_in_helper(body))


def _android_render_samples(code: str, consumers: str, result: str, entities: str) -> bool:
    params, camera = _render_body(code, 'previewFrame' + _FRAME_PARAM + r'[^)]*\)')
    pose, entity = _render_body(entities, r'ScopedEntityRenderPose::ScopedEntityRenderPose\s*\([^,]+,[^,]+,'
                                + _TIME_PARAM + r',[^,]+,[^,()]*?\b(\w+)\s*\)')
    if not params or not pose:
        return False
    frame = params[0]
    time = re.search(rf'\b(\w+)={frame}\.followTime\?{frame}\.followTime:{frame}\.cameraTime;', camera)
    return bool(time and not _resamples_in_helper(entity) and re.search(rf'\bpreviewFrame\({result},', consumers)
                and re.search(rf'\bScopedEntityRenderPose\s+\w+\(\*this,\w+,{result}\.entityTime,', consumers)
                and re.search(rf'\b{pose[1]}\.sample\(\w+,\*{pose[0]}\)', entity)
                and re.search(rf'\b{frame}\.followTime\?\w+->sampleFollowCamera\({frame},', camera)
                and re.search(rf':(?:\w+::)*sampleCameraTimeline\(\w+,\*{time[1]},\{{\}},{frame}\.entityTime\);', camera))


def _windows_render_samples(code: str, consumers: str, result: str) -> bool:
    params, camera = _render_body(code, r'makePreviewRenderContext\s*\(' + _TIME_PARAM + ',' + _TIME_PARAM
                                  + r',[^)]*\)\s*noexcept')
    pose, entity = _render_body(code, r'renderEntityPoses\s*\(' + _TIME_PARAM + r'\)')
    return bool(params and pose
                and re.search(rf'\bmakePreviewRenderContext\({result}\.cameraTime,{result}\.entityTime,', consumers)
                and re.search(rf'\bsampleCameraTimeline\([^,]+,\*{params[0]},\{{\}},{params[1]}\)', camera)
                and re.search(rf'\b{result}\.followTime\?[^;?]+->sampleFollowCamera\({result},', consumers)
                and re.search(rf'\brenderEntityPoses\(\*{result}\.entityTime\)', consumers)
                and re.search(rf'\bcreateReplayEntityRenderScope\(\w+,{pose[0]},', entity))


def _android_projection_slots(body: str, alpha: str, queue: str) -> bool:
    _, enqueue = _render_body(queue, r'enqueueCurrentCameraProjection\s*\(\s*\)')
    render = re.search(r'\b(\w+)=reinterpret_cast<GameRendererRenderCurrentFrameFn>', body)
    # Capture eligibility is decided before rendering and must not depend on publication.
    # Inside the queue lock only disabling the camera may cancel the submission.
    return bool(render and re.search(
        r'\b(\w+)=\w+&&\w+&&mCameraRenderEnabled\.load\([^()]*\);if\(\1\)\{'
        r'[^{}]*mProjectionQueue\.clearLatest\(\);\}'
        rf'{render[1]}\(\w+,{alpha}\);if\(\1\)enqueueCurrentCameraProjection\(\);', body)
        and body.count('enqueueCurrentCameraProjection(') == 1
        and len(re.findall(r'mProjectionQueue\s*\.\s*enqueueFrame\s*\(', queue)) == 1
        and re.fullmatch(r'std::(?:lock_guard|scoped_lock)\s+\w+\(mCameraProjectionMutex\);'
                         r'(?:if\(!mCameraRenderEnabled\.load\([^()]*\)\)return;)?'
                         r'mProjectionQueue\.enqueueFrame\(\);', enqueue))


def _windows_projection_slots(code: str) -> bool:
    _, submit = _render_body(code, r'ReplayCameraSubmitFrameHook\s*,[^;{}]*\)')
    return bool(len(re.findall(r'gProjectionQueue\s*\.\s*enqueueFrame\s*\(', code)) == 1
                and re.fullmatch(r'\{std::(?:lock_guard|scoped_lock)\s+\w+\(gRendererCameraMutex\);'
                                 r'gProjectionQueue\.enqueueFrame\(\);\}return origin\(\w+\);', submit))


_YIELD_FIELDS = ('nativeMenuOpen', 'editorUiHidden', 'nonSpectatorMode')


def _overlay_inputs(code: str, call: re.Match) -> set[str]:
    """Read a designated initializer or assignments to the local passed at this call."""
    depth = 1
    for token in re.compile(r'[()]').finditer(code, call.end()):
        depth += 1 if token[0] == '(' else -1
        if not depth:
            arg = code[call.end():token.start()].strip()
            break
    else:
        return set()
    if re.fullmatch(r'\w+', arg):
        prefix = code[:call.start()]
        declarations = list(re.finditer(rf'\bOverlayFrameInputs\s+(?:const\s+)?{arg}\b', prefix))
        if not declarations:
            return set()
        local = prefix[declarations[-1].end():]
        init, _, rest = local.partition(';')
        fields = set(re.findall(rf'\b{arg}\s*\.\s*(\w+)\s*=(?!=)', rest))
    else:
        init, fields = arg, set()
    fields.update(re.findall(r'[{,]\s*\.\s*(\w+)\s*=(?!=)', init))
    return fields


def check_replay_session_contract() -> list[str]:
    errors = []
    root = ROOT / 'src/playback'
    android = root / 'platform/android'
    hud = android / 'renderer/AndroidHudOverlay.cpp'
    runtime = android / 'mc/WorldRuntime.cpp'
    sync = root / 'core/replay/WorldSync.cpp'
    sources = {}
    for path in sorted(root.rglob('*')):
        if path.suffix not in CPP_FILES or not path.is_file():
            continue
        text = path.read_text(encoding='utf-8-sig')
        if path not in (hud, runtime, sync) and 'evaluateOverlayFramePolicy' not in text:
            continue
        code = _contract_code(text)
        sources[path] = code
        rel = path.relative_to(ROOT).as_posix()
        for call in re.finditer(r'\bevaluateOverlayFramePolicy\s*\(', code):
            if re.match(r'\s*OverlayFrameInputs\s+const\s*&', code[call.end():]):
                continue  # policy definition
            fields = _overlay_inputs(code, call)
            missing = [field for field in _YIELD_FIELDS if field not in fields]
            if missing:
                errors.append(f'[overlay-policy] {rel}: missing {", ".join(missing)}')

    missing_sources = [path for path in (hud, runtime, sync) if path not in sources]
    if missing_sources:
        errors.extend(f'[replay-session] missing {path.relative_to(ROOT).as_posix()}' for path in missing_sources)
        return errors

    # Keep unrelated SSO handling (e.g. world paths) out of the name check.
    _, matches = _render_body(sources[sync], r'matchesLaunch\s*\([^)]*\)\s*const')
    exact = re.search(r'\b\w+\.worldName==mLaunch\.worldName|mLaunch\.worldName==\w+\.worldName', matches)
    launch = re.sub(r'\s+', '', sources[runtime]).partition('spec.levelName')[2]
    name = launch.partition('MsmStartLocalServerFn')[0]
    lossy = re.search(r'(?:[<>]=?(?:0x7e|126)u?\b|(?:>=?|==)22u?\b|substr\(0,22u?\b)', name, re.I)
    if exact and lossy:
        errors.append('[replay-session] Android WorldRuntime filters/truncates levelName but WorldSync requires exact worldName')

    # A replayer object exists in ordinary saves too. Require a positive replay
    # predicate in every assignment, or remove the fallback editor action entirely.
    for assignment in re.finditer(r'\bframe\s*\.\s*canEdit\s*=\s*(?!=)([^;]+);', sources[hud]):
        expr = re.sub(r'\s+', '', assignment[1])
        terms = expr.split('&&')
        allowed = {'false', 'replay', 'simulation.joined', 'replayer->isReplayWorldReady()',
                   'replayer->hasJoinedReplayWorld()'}
        if '||' in expr or '?' in expr or not allowed.intersection(terms):
            errors.append('[replay-session] AndroidHudOverlay frame.canEdit requires a replay-world guard')
    return errors


def check_render_clock_discipline() -> list[str]:
    def source(path: pathlib.Path) -> str:
        return _contract_code(path.read_text(encoding='utf-8-sig')) if path.is_file() else ''

    errors = []
    editor = 'src/playback/state/EditorContext.cpp'
    if not _follow_consumes_samples(source(ROOT / editor)):
        errors.append(f'[render-clock] {editor}: follow camera must consume shared follow and entity samples')
    for rel, entry in (
        ('src/playback/platform/android/mc/ClientRenderClock.cpp', 'onGameRendererRenderCurrentFrame'),
        ('src/playback/platform/windows/hooks/CameraRenderHooks.cpp', 'ReplayCameraFrameScopeHook'),
    ):
        path = ROOT / rel
        if not path.is_file():
            errors.append(f'[render-clock] {rel}: missing render hook')
            continue
        code = source(path)
        # Ban the UI members regardless of receiver, including references, pointers and ternary arms.
        for field in sorted(set(_UI_CLOCK.findall(code))):
            errors.append(f'[render-clock] {rel}: UI clock read: {field}')
        params, body = _render_body(code, rf'{entry}\b[^;{{]*\bfloat\s+(\w+)\s*\)')
        if not params:
            errors.append(f'[render-clock] {rel}: missing {entry} body')
            continue
        # Keep identifier boundaries and follow the local names from the actual sampling call.
        alpha = params[0]
        if re.search(r'\bsnapshot\s*\(', code):
            errors.append(f'[render-clock] {rel}: use previewFlags() instead of copying EditorState')
        if (_INDEPENDENT_SAMPLE.search(code) or re.search(r'\bgetCurrentTick\s*\(', code)
                or any(len(re.findall(rf'\b{call}\s*\(', code)) != 1 for call in (
                    'liveRenderClock', 'resolvePreviewFrame', 'sampleFollowCamera', 'sampleCameraTimeline'
                ))):
            errors.append(f'[render-clock] {rel}: platform bypasses shared preview sampling')
        decision = re.search(r'\b(\w+)=core::replay::resolvePreviewFrame\(\w+,(\w+),(\w+)\);', body)
        if not decision:
            errors.append(f'[render-clock] {rel}: missing shared preview decision in {entry}')
            continue
        result, inputs, native = decision.groups()
        before, after = body[:decision.start()], body[decision.end():]
        if ((native != alpha and not re.search(rf'\b{native}={alpha};', before))
                or re.search(rf'\b{result}(?:\.\w+)?=(?!=)', after)):
            errors.append(f'[render-clock] {rel}: preserve native partial and shared preview samples')
        flags = re.search(r'\b(\w+)=(\w+\.editorContext)->previewFlags\(\);', before)
        if (not flags or not re.search(rf'\b{inputs}\.clock={re.escape(flags[2])}->liveRenderClock\(\);', before)
                or len(re.findall(rf'\b{inputs}\.clock\b', body)) != 1
                or not re.search(rf'\b{inputs}\.previewPaused={flags[1]}\.paused;', before)
                or not re.search(rf'\b{inputs}\.source\.freeView={flags[1]}\.previewFreeView;', before)
                or not re.search(rf'\b{inputs}\.source\.following=[^;]*\bobserver\.followActive;', before)
                or not re.search(rf'\b{inputs}\.seekPending=(?:[^;]+\|\|)?{flags[1]}\.seekPending;', before)):
            errors.append(f'[render-clock] {rel}: require preview flags and live clock on the shared input')
        assigned = re.search(rf'\b{alpha}={result}\.worldPartial;', after)
        consumers = after[assigned.end():] if assigned else ''
        if entry == 'onGameRendererRenderCurrentFrame':
            shared = _android_render_samples(code, consumers, result, source(path.with_name('Entities.cpp')))
            slots = _android_projection_slots(body, alpha, source(path.with_name('Camera.cpp')))
        else:
            shared = _windows_render_samples(code, consumers, result)
            slots = _windows_projection_slots(code)
        if not shared:
            errors.append(f'[render-clock] {rel}: consume shared world, camera and entity samples')
        if not slots:
            errors.append(f'[render-clock] {rel}: queue one slot per captured scene, including empty scenes')
    return errors


def check_parity_contract(groups: dict[str, list[str]] | None = None) -> list[str]:
    errors = []
    if groups is None:
        groups, errors = _load_source_manifest()
    try:
        contract = json.loads((ROOT / 'targets/parity_contract.json').read_text(encoding='utf-8'),
                              object_pairs_hook=_unique_contract_keys)
        _contract_object(contract, 'contract', {'schema_version', 'game_domains', 'capabilities',
                                                 'android_anchor_policy', 'real_backend_tests',
                                                 'min_public_game_functions', 'platform_optional_features',
                                                 'required_behaviors', 'windows_hook_mapping',
                                                 'parity_waivers'})
        minimum = contract['min_public_game_functions']
        if type(minimum) is not int or minimum < 1:
            raise ValueError('min_public_game_functions must be a positive integer')
        if type(contract['schema_version']) is not int or contract['schema_version'] != 2:
            raise ValueError('expected schema_version 2')
        conditional = _check_anchor_policy(contract['android_anchor_policy'])
        waivers = _parse_parity_waivers(contract['parity_waivers'])
        registered_unit_tests = {p for p in groups.get('tests.unit', []) if isinstance(p, str)}
        registered_contract_tests = {p for p in groups.get('tests.contract', []) if isinstance(p, str)}
        errors.extend(_check_required_behaviors(contract['required_behaviors'], registered_unit_tests, registered_contract_tests))
        platforms = ('windows', 'android')
        domains = _contract_object(contract['game_domains'], 'game_domains', GAME_DOMAINS)
        caps = {f'src/playback/game/caps/{h}' for h in CAP_HEADERS}
        covered_caps = set()
        covered_drivers = set()
        headers = {}
        for rel in sorted(caps | {f'src/playback/game/{h}' for h in GAME_HEADERS}):
            path = ROOT / rel
            if path.is_symlink() or path.parent.is_symlink() or not path.is_file():
                raise ValueError(f'missing or invalid game header {rel}')
            headers[rel] = path.read_text(encoding='utf-8-sig')
        methods, system_api = _interfaces(headers)
        fake = 'tests/fakes/FakeGame.cpp'
        errors.extend(_driver_errors(fake, (ROOT / fake).read_text(encoding='utf-8-sig'), set(methods), methods))

        # Index every registered source once, keeping one path per definition occurrence.
        definitions = {platform: {} for platform in platforms}
        for platform in platforms:
            for rel in sorted(set(groups.get(f'mod.{platform}', []))):
                path = ROOT / rel
                if not path.is_file() or path.is_symlink():
                    raise ValueError(f'missing or invalid mod.{platform} source {rel}')
                text = path.read_text(encoding='utf-8-sig')
                expected = DRIVER_INTERFACES.get(path.name, set()) if path.parent.name == 'drivers' else set()
                if expected or 'final' in text:
                    errors.extend(_driver_errors(rel, text, expected, methods))
                for signature in _game_signatures(text, definitions=True):
                    definitions[platform].setdefault(signature, []).append(rel)

        for name, domain in domains.items():
            keys = {'windows_impl', 'android_impl', 'parity_status', 'platform_notes'}
            keys.add('header' if name == 'system' else 'cap_headers')
            _contract_object(domain, name, keys)
            if (domain['parity_status'] != 'full_parity' or not isinstance(domain['platform_notes'], str)
                    or not domain['platform_notes'].strip()):
                raise ValueError(f'{name} requires full_parity and platform_notes')
            if name == 'system':
                if domain['header'] != 'src/playback/game/System.h':
                    raise ValueError('system requires header src/playback/game/System.h')
                selected = {domain['header']}
            else:
                selected = _contract_strings(domain['cap_headers'], f'{name}.cap_headers')
                expected = {f'src/playback/game/caps/{h}' for h in GAME_DOMAIN_CAPS[name]}
                if selected != expected:
                    raise ValueError(f'{name}.cap_headers must match domain capabilities: {sorted(expected)}')
                covered_caps.update(selected)
            expected_files = {file for file in DRIVER_INTERFACES if file.lower().startswith(name)}
            domain_basenames: dict[str, set[str]] = {}
            for platform in platforms:
                value = domain[f'{platform}_impl']
                label = f'{name}.{platform}_impl'
                impls = _contract_strings([value] if isinstance(value, str) else value, label)
                drivers = ROOT / 'src/playback/platform' / platform / 'drivers'
                basenames: set[str] = set()
                for impl in sorted(impls):
                    path = ROOT / impl
                    if (not impl.endswith('.cpp') or impl not in groups.get(f'mod.{platform}', [])
                            or not path.is_file() or path.is_symlink()):
                        raise ValueError(f'{label} requires registered implementation {impl}')
                    resolved = path.resolve()
                    if not path.is_relative_to(drivers) or not resolved.is_relative_to(drivers):
                        raise ValueError(f'{label} requires implementation under {platform}/drivers/: {impl}')
                    basenames.add(path.relative_to(drivers).as_posix())
                domain_basenames[platform] = basenames
                if basenames != expected_files:
                    errors.append(f'[parity-contract] {label}: expected {sorted(expected_files)}, got {sorted(basenames)}')
                if name != 'system':
                    continue
                for signature in sorted(system_api):
                    owners = definitions[platform].get(signature, [])
                    if len(owners) > 1:
                        errors.append(f'[parity-contract] {label}: duplicate definition of {signature} '
                                      f'in {", ".join(owners)}')
                    for impl in sorted(set(owners) - impls):
                        errors.append(f'[parity-contract] {label}: definition of {signature} in unlisted file {impl}')
                    if impls.isdisjoint(owners):
                        errors.append(f'[parity-contract] {label}: missing definition of {signature}')
            if domain_basenames['windows'] != domain_basenames['android']:
                errors.append(
                    f'[parity-contract] {name}: windows_impl and android_impl basenames differ: '
                    f'windows={sorted(domain_basenames["windows"])}, android={sorted(domain_basenames["android"])}'
                )
            covered_drivers.update(domain_basenames['windows'] | domain_basenames['android'])

        expected_driver_cpps = {name for name in EXPECTED_DRIVER_FILES if name.endswith('Driver.cpp')}
        for missing in sorted(expected_driver_cpps - covered_drivers):
            errors.append(f'[parity-contract] unregistered driver file: {missing}')
        for extra in sorted(covered_drivers - expected_driver_cpps):
            errors.append(f'[parity-contract] unexpected driver file in game_domains: {extra}')

        for rel in sorted(caps - covered_caps):
            if rel.endswith('Cap.h'):
                errors.append(f'[parity-contract] uncovered capability header: {rel}')
        count = len(LIFECYCLE) + sum(len(methods[cap]) for cap in HOST_ACCESSORS)
        if count < minimum:
            errors.append(f'[parity-contract] found {count} public game functions; minimum is {minimum}')

        optional_features = contract['platform_optional_features']
        if not isinstance(optional_features, dict) or not optional_features:
            raise ValueError('platform_optional_features must be a non-empty object')
        for feat_name, feat in optional_features.items():
            if not isinstance(feat_name, str) or not feat_name.strip():
                raise ValueError('platform_optional_features keys must be non-empty strings')
            _contract_object(feat, f'platform_optional_features.{feat_name}',
                             {'platforms', 'preconditions', 'reason', 'expected_behavior'})
            feat_platforms = _contract_strings(feat['platforms'], f'platform_optional_features.{feat_name}.platforms')
            if any(p not in platforms for p in feat_platforms):
                raise ValueError(f'platform_optional_features.{feat_name}.platforms contains unknown platform')
            for field in ('preconditions', 'reason', 'expected_behavior'):
                if not isinstance(feat[field], str) or not feat[field].strip():
                    raise ValueError(f'platform_optional_features.{feat_name}.{field} must be a non-empty string')

        errors.extend(_check_windows_hook_mapping(contract['windows_hook_mapping'], optional_features))

        for path in _platform_game_files('android'):
            text = path.read_text(encoding='utf-8-sig')
            for marker in ANDROID_STUB_MARKER.finditer(text):
                line = text.count('\n', 0, marker.start()) + 1
                errors.append(f'[parity-contract] {path.relative_to(ROOT)}:{line}: stub marker {marker[0].strip()!r}')
        errors.extend(_check_android_soft_skip_markers(waivers))

        capabilities = _contract_object(contract['capabilities'], 'capabilities', PARITY_CAPABILITIES)
        for name, capability in capabilities.items():
            keys = {'windows_evidence', 'android_evidence', 'status'}
            if name == 'live_world_snapshots':
                keys.add('version_boundaries')
            _contract_object(capability, name, keys)
            if capability['status'] != 'full_parity':
                raise ValueError(f'{name} requires full_parity')
            if 'version_boundaries' in keys and _contract_strings(capability['version_boundaries'], name) != conditional:
                raise ValueError(f'{name} version boundaries must match android_anchor_policy')
            for platform in platforms:
                key = f'{platform}_evidence'
                for rel in _contract_strings(capability[key], f'{name}.{key}'):
                    if (not rel.startswith(f'src/playback/platform/{platform}/') or '\\' in rel or '\0' in rel
                            or '..' in rel.split('/') or not (ROOT / rel).is_file()
                            or not (ROOT / rel).resolve().is_relative_to(ROOT)):
                        errors.append(f'[parity-contract] {name}.{key}: missing or invalid path {rel!r}')

        registered = {p for key in TEST_GROUPS if key != 'tests.support' for p in groups.get(key, [])
                      if p.startswith('tests/') and p.endswith('_test.cpp')}
        tests = _contract_strings(contract['real_backend_tests'], 'real_backend_tests')
        if ANCHOR_TEST not in tests:
            raise ValueError(f'real_backend_tests must include {ANCHOR_TEST}')
        for rel in tests:
            if rel not in registered or not (ROOT / rel).is_file():
                errors.append(f'[parity-contract] real_backend_tests: missing or unregistered in targets/sources.json: {rel}')
                continue
            source = (ROOT / rel).read_text(encoding='utf-8-sig').replace('\\\n', '')
            source = _strip_disabled_blocks(strip_cpp_comments(source))
            includes = re.findall(r'(?m)^\s*#\s*include\s*[<"]([^>"\n]+)[>"]', source)
            headers = [path.replace('\\', '/') for path in includes]
            if any(path.split('/')[-1] == 'FakeGame.h' for path in headers):
                errors.append(f'[parity-contract] {rel}: must not include FakeGame.h')
            if not any(path.startswith('playback/platform/') and path.endswith(('.h', '.hpp')) for path in headers):
                errors.append(f'[parity-contract] {rel}: missing platform header')
            code = re.sub(r'(?m)^\s*#.*', '', CPP_COMMENT_OR_STR_RE.sub(' ', source))
            test_matches = list(re.finditer(r'\b(?:TEST_CASE|PB_TEST|TEST)\s*\(', code))
            if not test_matches:
                errors.append(f'[parity-contract] {rel}: missing test case')
            else:
                for match in test_matches:
                    idx = match.end() - 1
                    paren_depth = 0
                    while idx < len(code):
                        if code[idx] == '(':
                            paren_depth += 1
                        elif code[idx] == ')':
                            paren_depth -= 1
                            if paren_depth == 0:
                                idx += 1
                                break
                        idx += 1
                    while idx < len(code) and code[idx].isspace():
                        idx += 1
                    if idx >= len(code) or code[idx] != '{':
                        errors.append(f'[parity-contract] {rel}: test case missing body')
                        continue
                    brace_depth = 0
                    body_start = idx + 1
                    while idx < len(code):
                        if code[idx] == '{':
                            brace_depth += 1
                        elif code[idx] == '}':
                            brace_depth -= 1
                            if brace_depth == 0:
                                break
                        idx += 1
                    body = code[body_start:idx]
                    if not re.search(r'\b(?:CHECK|REQUIRE|EXPECT_\w+|ASSERT_\w+|expect[A-Z]\w*|verify[A-Z]\w*|check[A-Z]\w*)\s*\(', body):
                        errors.append(f'[parity-contract] {rel}: test case missing assertion')
    except (OSError, ValueError) as exc:
        errors.append(f'[parity-contract] targets/parity_contract.json: {exc}')
    return errors


def _matches_ll_line(constraint: object, target: dict) -> bool:
    match = isinstance(constraint, str) and LL_VERSION_CONSTRAINT_RE.fullmatch(constraint)
    if not match:
        return False
    line = target.get('mc_version')
    # The legacy 26.50 Windows target ships for Minecraft 26.51.
    if target.get('id') == 'win-x64-26.50' and line == '26.50':
        line = '26.51'
    if match['wildcard']:
        return match['wildcard'] == line
    major, minor = match['lower'].split('.')
    return match['lower'] == line and match['upper'] == f'{major}.{int(minor) + 1}.0'


def check_matrix_and_lip() -> list[str]:
    errors: list[str] = []
    matrix_path = ROOT / "targets" / "matrix.json"
    lip_path = ROOT / "lip.toml"

    if not matrix_path.is_file():
        return ["[matrix] targets/matrix.json is missing"]
    if not lip_path.is_file():
        return ["[lip] lip.toml is missing"]

    matrix = json.loads(matrix_path.read_text(encoding="utf-8"))
    lip = tomllib.loads(lip_path.read_text(encoding="utf-8"))

    version = matrix.get("version")
    android_path = ROOT / 'android/manifest.json'
    if not android_path.is_file():
        errors.append('[matrix] android/manifest.json is missing')
    else:
        android_version = json.loads(android_path.read_text(encoding='utf-8')).get('version')
        if not isinstance(version, str) or not version.strip() or version != android_version:
            errors.append(f'[matrix] version {version!r} must match android/manifest.json version {android_version!r}')
    if lip.get("format") != 4:
        errors.append(f"[lip] format {lip.get('format')!r} must be 4")
    lip_id = lip.get("id")
    if not isinstance(lip_id, str) or not lip_id.strip():
        errors.append(f"[lip] id {lip_id!r} must be a non-empty string")
    if lip.get("version") != version:
        errors.append(f"[lip] version '{lip.get('version')}' does not match targets/matrix.json '{version}'")

    targets = matrix.get("targets", [])
    seen_ids: dict[str, dict] = {}
    active_by_label: dict[str, dict] = {}
    default_pr = matrix.get("default_pr_target")
    default_found = False

    for target in targets:
        if not isinstance(target, dict):
            errors.append('[matrix] each target must be an object')
            continue
        tid = target.get("id", "")
        if target.get('os') not in ('windows', 'android'):
            errors.append(f"[matrix] target '{tid}' os must be windows or android")
        if not isinstance(target.get('arch'), str) or not target['arch'].strip():
            errors.append(f"[matrix] target '{tid}' requires a non-empty arch")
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
            tooth_pkg = target.get("tooth_ll_pkg", "")
            for key, value in (('levilamina', ll_ver), ('tooth_ll_dep', tooth_dep)):
                if not _matches_ll_line(value, target):
                    errors.append(
                        f"[matrix] target '{tid}' {key} '{value}' must be a wildcard or bounded range "
                        f"for mc_version {target.get('mc_version')!r} (exclusive upper bound: next minor .0)"
                    )
            if ll_ver != tooth_dep:
                errors.append(
                    f"[matrix] target '{tid}' levilamina '{ll_ver}' != tooth_ll_dep '{tooth_dep}'"
                )
            if tooth_pkg not in ("github.com/LiteLDev/LeviLamina#client", "github.com/LiteLDev/LeviLamina"):
                errors.append(
                    f"[matrix] target '{tid}' tooth_ll_pkg {tooth_pkg!r} must be "
                    "'github.com/LiteLDev/LeviLamina#client' or 'github.com/LiteLDev/LeviLamina'"
                )
        elif packaging == "preloader-universal":
            if target.get("os") != "android":
                errors.append(f"[matrix] target '{tid}' packaging 'preloader-universal' is only valid for android")
            expected_asset = f"playback-android-{version}-arm64-v8a.levipack"
            if target.get("asset_name") != expected_asset:
                errors.append(
                    f"[matrix] target '{tid}' asset_name '{target.get('asset_name')}' != '{expected_asset}'"
                )
            for forbidden_key in ("levilamina", "tooth_label", "tooth_ll_pkg", "tooth_ll_dep"):
                if forbidden_key in target:
                    errors.append(
                        f"[matrix] target '{tid}' with packaging 'preloader-universal' must not define '{forbidden_key}'"
                    )

        profile_rel = target.get("profile", "")
        if not isinstance(profile_rel, str) or not profile_rel or not (ROOT / profile_rel).is_file():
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
    default_android = matrix.get('default_android_target')
    if not isinstance(default_android, str) or seen_ids.get(default_android, {}).get('os') != 'android':
        errors.append(f'[matrix] default_android_target {default_android!r} must identify an Android target')

    lip_variants = lip.get("variants")
    if not isinstance(lip_variants, dict):
        errors.append("[lip] variants must be a table")
        return errors

    for label, target in active_by_label.items():
        entries = lip_variants.get(label)
        if not isinstance(entries, list) or len(entries) != 1 or not isinstance(entries[0], dict):
            errors.append(f"[lip] missing or invalid variant '{label}' required by active target '{target['id']}'")
            continue
        variant = entries[0]
        if variant.get("side") != "client":
            errors.append(f"[lip] variant '{label}' side '{variant.get('side')}' != 'client'")
        if variant.get("platform") != target.get("platform"):
            errors.append(
                f"[lip] variant '{label}' platform '{variant.get('platform')}' != '{target.get('platform')}'"
            )
        deps = variant.get("deps", {})
        dep_pkg = target.get("tooth_ll_pkg", "")
        dep_val = deps.get(dep_pkg)
        if dep_val != target.get("tooth_ll_dep"):
            errors.append(
                f"[lip] variant '{label}' dep '{dep_pkg}'='{dep_val}' != '{target.get('tooth_ll_dep')}'"
            )
        assets = variant.get("assets", [])
        if not assets or not isinstance(assets[0], dict):
            errors.append(f"[lip] variant '{label}' missing assets entry")
            continue
        asset = assets[0]
        if asset.get("type") != "zip":
            errors.append(f"[lip] variant '{label}' asset type '{asset.get('type')}' != 'zip'")
        url = asset["urls"][0] if asset.get("urls") else ""
        expected_suffix = "/" + target.get("asset_name", "")
        if "{{id}}" not in url or "{{version}}" not in url or "{{tooth}}" in url:
            errors.append(f"[lip] variant '{label}' asset URL '{url}' must use {{{{id}}}} and {{{{version}}}}")
        if not url.endswith(expected_suffix):
            errors.append(f"[lip] variant '{label}' asset URL '{url}' does not end with '{expected_suffix}'")

    android_entries = lip_variants.get("")
    if not isinstance(android_entries, list) or len(android_entries) != 1 or not isinstance(android_entries[0], dict):
        errors.append("[lip] missing or invalid default android-arm64 variant ''")
    else:
        android_variant = android_entries[0]
        if android_variant.get("side") != "client":
            errors.append(f"[lip] default variant '' side '{android_variant.get('side')}' != 'client'")
        if android_variant.get("platform") != "android-arm64":
            errors.append(
                f"[lip] default variant '' platform '{android_variant.get('platform')}' != 'android-arm64'"
            )
        a_assets = android_variant.get("assets", [])
        if not a_assets or not isinstance(a_assets[0], dict):
            errors.append("[lip] default variant '' missing assets entry")
        else:
            a_asset = a_assets[0]
            if a_asset.get("type") != "mcmod":
                errors.append(f"[lip] default variant '' asset type '{a_asset.get('type')}' != 'mcmod'")
            a_url = a_asset["urls"][0] if a_asset.get("urls") else ""
            if "{{id}}" not in a_url or "{{version}}" not in a_url or "{{tooth}}" in a_url:
                errors.append(f"[lip] default variant '' asset URL '{a_url}' must use {{{{id}}}} and {{{{version}}}}")
            if not a_url.endswith("/Playback-client-android-arm64.mcmod"):
                errors.append(
                    f"[lip] default variant '' asset URL '{a_url}' does not end with "
                    "'/Playback-client-android-arm64.mcmod'"
                )

    extra_labels = sorted(set(lip_variants.keys()) - set(active_by_label.keys()) - {""})
    if extra_labels:
        errors.append(f"[lip] unexpected variant(s) not marked active in targets/matrix.json: {extra_labels}")

    return errors


def check_host_port_discipline() -> list[str]:
    errors: list[str] = []
    src_root = ROOT / "src" / "playback"
    allowed_logger_files = {
        "src/playback/platform/windows/drivers/SystemDriver.cpp",
        "src/playback/platform/android/drivers/SystemDriver.cpp",
    }
    for file_path in sorted(src_root.rglob("*")):
        if file_path.suffix.lower() not in CPP_FILES or not file_path.is_file():
            continue
        rel = file_path.relative_to(ROOT).as_posix()
        text = file_path.read_text(encoding="utf-8")
        stripped = CPP_COMMENT_OR_STR_RE.sub(lambda m: re.sub(r"[^\n]", " ", m.group(0)), text)
        for lineno, line in enumerate(stripped.splitlines(), 1):
            if FORBIDDEN_LL_I18N_INCLUDE.search(line):
                errors.append(
                    f"[host-port] {rel}:{lineno}: use playback/core/i18n/I18n.h instead of ll/api/i18n/I18n.h"
                )
        if rel not in allowed_logger_files:
            for match in DIRECT_MOD_LOGGER_CALL.finditer(stripped):
                lineno = stripped.count("\n", 0, match.start()) + 1
                errors.append(
                    f"[host-port] {rel}:{lineno}: direct getSelf().getLogger() is restricted; use playback::game::log"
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

    return errors


ABI_NON_CODE = re.compile(
    r'//[^\n]*|/\*.*?\*/|R"(?P<delimiter>[^\s()\\]{0,16})\(.*?\)(?P=delimiter)"'
    r'|"(?:\\.|[^"\\\n])*"'
    r"|(?<!\w)(?:u8|[uUL])?'(?:\\.|[^'\\\n])+'",
    re.DOTALL,
)
ABI_VERSION = re.compile(r'\b(?:PLAYBACK_)?(?:MC|TARGET)_VERSION\b')
ABI_ANDROID_VERSION = re.compile(r'\bPLAYBACK_MC_VERSION\b')
ABI_MC_PROBE = re.compile(r'\b__has_include\s*\(')
ABI_FILES = CPP_FILES | {'.inl', '.inc', '.hh', '.cc', '.cxx'}


def _mask_abi_literal(match: re.Match) -> str:
    # Preserve offsets; comments count as whitespace, literals do not.
    return (' ' if match[0].startswith('/') else '"') * len(match[0])


def check_abi_isolation(errors: list[str]) -> None:
    base = ROOT / 'src/playback'
    shared = (ABI_VERSION, ABI_MC_PROBE)
    scopes = {base / layer: shared for layer in ('core', 'editor', 'game')}
    for platform, rules in (('windows', (ABI_MC_PROBE,)), ('android', (ABI_ANDROID_VERSION,))):
        root = base / 'platform' / platform
        abi = root / 'abi'
        if not abi.is_dir() or not any(p.suffix.lower() in ABI_FILES and p.is_file() for p in abi.rglob('*')):
            errors.append(f'[abi-isolation] {abi.relative_to(ROOT).as_posix()}: expected ABI headers')
        for layer in ('drivers', 'mc'):
            scopes[root / layer] = rules

    for scope, rules in scopes.items():
        for path in sorted(scope.rglob('*')):
            if path.suffix.lower() not in ABI_FILES or not path.is_file():
                continue
            # read_text normalizes CRLF. Record each splice's offset in the joined text.
            text = path.read_text(encoding='utf-8-sig')
            splices = [m.start() - 2 * i for i, m in enumerate(re.finditer(r'\\\n', text))]
            code = ABI_NON_CODE.sub(_mask_abi_literal, text.replace('\\\n', ''))
            for rule in rules:
                for match in rule.finditer(code):
                    offset = match.start() + 2 * bisect_right(splices, match.start())
                    line = text.count('\n', 0, offset) + 1
                    rel = path.relative_to(ROOT).as_posix()
                    errors.append(f'[abi-isolation] {rel}:{line}: forbidden {match[0]}')


def check_mc_editor_input_isolation() -> list[str]:
    errors: list[str] = []
    include = re.compile(r'^[ \t]*#\s*include\s*[<"](?:[^>"\n]*/)?editor/input/', re.MULTILINE)
    reference = re.compile(r'\beditor\s*::\s*input\b')
    for platform in ('windows', 'android'):
        for path in _platform_game_files(platform):
            text = _cpp_directive_text(path)
            code = CPP_COMMENT_OR_STR_RE.sub(lambda m: ' ' + '\n' * m[0].count('\n'), text)
            for pattern, source in ((include, text.replace('\\', '/')), (reference, code)):
                for match in pattern.finditer(source):
                    line = source.count('\n', 0, match.start()) + 1
                    rel = path.relative_to(ROOT).as_posix()
                    errors.append(f'[mc-editor-input] {rel}:{line}: mc and drivers must not depend on editor input')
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


def _check_xmake_mod_wiring(text: str) -> list[str]:
    errors: list[str] = []
    if re.search(r'''\bos\s*\.\s*projectdir\s*\(\s*\)\s*(?:,|\.\.|/)\s*["']/*(?:\./)*bin(?:/|["'])''', text):
        errors.append('[build-parity] xmake.lua: hardcoded os.projectdir()/bin packaging')

    required = {
        'playback_core': ('core', *CORE_PLATFORM_GROUPS),
        'playback_ui': ('ui',),
        'playback': ('editor_ui', 'mod.shared', 'mod.android', 'mod.windows'),
        'playback_unit_tests': ('tests.support', 'tests.unit_shared_sources', 'tests.unit', 'tests.contract', 'tests.android_unit'),
        'playback_integration_tests': ('tests.support', 'tests.integration', 'tests.windows_integration'),
        'ui-preview': ('editor_ui', 'ui_gallery'),
    }
    platforms = {**CORE_PLATFORM_GROUPS, 'mod.android': 'android', 'mod.windows': 'windows',
                 'tests.android_unit': 'android', 'tests.windows_integration': 'windows'}
    # Count only direct additions in the consuming target's load callback.
    for name, keys in required.items():
        target = re.search(
            rf'''(?ms)^[ \t]*target\s*\(\s*["']{name}["']\s*\)(.*?)(?=^[ \t]*target(?:_end)?\s*\(|\Z)''', text
        )
        body = target[1] if target else ''
        callback = re.search(r'(?ms)^[ \t]*on_load\s*\(\s*function\s*\(\s*target\s*\)(.*?)^[ \t]*end\s*\)', body)
        load = callback[1] if callback else ''
        shared = re.split(r'(?m)^[ \t]*if\b', load, maxsplit=1)[0]
        for key in keys:
            source = r'\bsources\s*\.\s*' + r'\s*\.\s*'.join(key.split('.')) + r'\b'
            addition = rf'add_source_list\s*\(\s*target\s*,\s*{source}\s*\)'
            platform = platforms.get(key)
            if platform:
                guard = rf'''^[ \t]*(?:if|elseif)\s+active_target\s*\.\s*os\s*==\s*["']{platform}["']\s+then\s+'''
                valid = re.search(guard + addition, load, re.MULTILINE) and len(re.findall(source, body)) == 1
            else:
                valid = re.search(r'^[ \t]*' + addition, shared, re.MULTILINE)
            if not valid:
                where = f' only in the active_target.os == "{platform}" branch' if platform else ' unconditionally'
                errors.append(f'[build-parity] xmake.lua: {name} must add sources.{key}{where}')
    return errors


def _check_android_mod_wiring(text: str) -> list[str]:
    errors: list[str] = []
    for group in ('mod', 'core_platform'):
        if re.search(rf'''\b{group}["']?(?:\s+|\.)["']?windows\b''', text, re.IGNORECASE):
            errors.append(f'[build-parity] android/CMakeLists.txt must not reference {group}.windows')

    # Follow manifest variables through set(...) into each consuming target.
    required = {
        'playback_core': ('add_library', 'STATIC', {'core', 'core_platform.android'}),
        'playback_ui': ('add_library', 'STATIC', {'ui'}),
        'playback_android': ('add_library', 'SHARED', {'mod.shared', 'mod.android', 'editor_ui'}),
        'playback_android_unit_tests': ('add_executable', '', {
            'tests.support', 'tests.unit_shared_sources', 'tests.unit', 'tests.contract', 'tests.android_unit',
        }),
        'playback_android_integration_tests': ('add_executable', '', {'tests.support', 'tests.integration'}),
    }
    groups: dict[str, set[str]] = {}
    linked: dict[str, set[str]] = {}
    for command, arguments in re.findall(
        r'(?im)^[ \t]*(_pb_read_manifest_sources|set|add_library|add_executable)\s*\(([^()]*)\)', text
    ):
        args = arguments.replace('"', '').split()
        if not args:
            continue
        if command.lower() == '_pb_read_manifest_sources':
            if len(args) in (3, 4) and args[1] == '${playback_sources}':
                groups[args[0]] = {'.'.join(args[2:])}
            else:
                groups.pop(args[0], None)
            continue
        used = set()
        for arg in args[1:]:
            if var := re.fullmatch(r'\$\{(\w+)\}', arg):
                used.update(groups.get(var[1], ()))
        if command.lower() == 'set':
            groups[args[0]] = used
        elif args[0] in required:
            kind, linkage, _ = required[args[0]]
            if command.lower() == kind and (not linkage or args[1:2] == [linkage]):
                linked[args[0]] = used
    for name, (_, _, keys) in required.items():
        for missing in sorted(keys - linked.get(name, set())):
            errors.append(f'[build-parity] android/CMakeLists.txt: {name} must load {missing}')
    return errors


def check_source_manifest_and_build_parity(groups: dict[str, list[str]] | None = None) -> list[str]:
    errors: list[str] = []
    if groups is None:
        groups, errors = _load_source_manifest()

    # unit_shared_sources references production providers; it does not own test files.
    for directory, keys in (('src', SOURCE_GROUPS), ('tests', TEST_GROUPS)):
        if not all(key in groups for key in keys):
            continue
        expected = {
            path.relative_to(ROOT).as_posix() for path in (ROOT / directory).rglob('*')
            if (path.suffix == '.C' or path.suffix.lower() in CPP_IMPLEMENTATIONS) and path.is_file()
        }
        owners: dict[str, str] = {}
        for key in keys:
            for rel in groups[key]:
                if key == 'tests.android_unit' and rel in ANCHOR_PROVIDERS and rel in groups.get('mod.android', []):
                    continue  # Production providers already have a source owner.
                if rel in owners:
                    errors.append(f'[source-manifest] {rel} provided by both {owners[rel]} and {key}')
                owners[rel] = key
        for rel in sorted(expected - owners.keys()):
            errors.append(f'[source-manifest] orphan implementation: {rel}')
        for rel in sorted(owners.keys() - expected):
            errors.append(f'[source-manifest] {owners[rel]}: not a {directory}/ implementation: {rel}')

    windows = 'src/playback/platform/windows/'
    android = 'src/playback/platform/android/'
    for key, platform in CORE_PLATFORM_GROUPS.items():
        for rel in groups.get(key, []):
            if not rel.startswith(f'src/playback/platform/{platform}/'):
                errors.append(f'[source-manifest] {key} must not provide {rel}')
    for key in ('core', 'ui', 'editor_ui', 'mod.shared', 'mod.windows', 'mod.android'):
        forbidden = {'mod.windows': (android,), 'mod.android': (windows,)}.get(key, (windows, android))
        for rel in groups.get(key, []):
            if rel.startswith(forbidden):
                errors.append(f'[source-manifest] {key} must not provide {rel}')

    pending = list(groups.get('tests.unit_shared_sources', []))
    pending.extend(ANCHOR_PROVIDERS.intersection(groups.get('tests.android_unit', [])))
    visited: set[str] = set()
    while pending:
        rel = pending.pop()
        if rel in visited:
            continue
        visited.add(rel)
        if rel.lower().startswith(windows):
            errors.append(f'[source-manifest] tests.unit_shared_sources must not provide {rel}')
            continue
        errors.extend(_scan_shared_purity(rel, unit_pending=pending))

    build_rules = {
        'legacy windows_only_files': r'\bwindows_only_files\b',
        'production source glob': (
            r'''\b(?:src|editor/ui)/[^\s"')]*?[*?\[][^\s"')]*?'''
            r'''(?:\.(?:c|cc|cpp|cxx|c\+\+|cppm|ixx)\b|[*?](?=[\s"')]|$))'''
        ),
        'hardcoded MC version': r'''\bPLAYBACK_MC_VERSION\s*=\s*["']?\d''',
        'hardcoded profile path': (
            r'''\bPLAYBACK_ACTIVE_PROFILE_HEADER\s*=\s*["'][^"'$]'''
            r'|\bprofiles/targets/[\w.-]+\.h\b|\b(?:android_arm64|win_x64)_\d+\.h\b'
        ),
    }
    for rel, strip_comments in (('xmake.lua', strip_lua_comments), ('android/CMakeLists.txt', strip_cmake_comments)):
        path = ROOT / rel
        if not path.is_file():
            errors.append(f'[build-parity] {rel} is missing')
            continue
        text = strip_comments(path.read_text(encoding='utf-8')).replace('\\', '/')
        errors.extend(_check_xmake_mod_wiring(text) if rel == 'xmake.lua' else _check_android_mod_wiring(text))
        for name in ('sources', 'matrix'):
            if not re.search(rf'''\btargets(?:/|["']\s*,\s*["']){name}\.json\b''', text):
                errors.append(f'[build-parity] {rel} must reference targets/{name}.json')
        for reason, pattern in build_rules.items():
            for match in re.finditer(pattern, text, re.IGNORECASE):
                errors.append(f'[build-parity] {rel}: {reason}: {match.group()}')
    return errors


def _forbidden_shared_include(line: str, rel: str, unit_pending: list[str] | None = None) -> bool:
    directive = re.match(r'^\s*(?:#|%:)\s*include\b\s*(.*)', line)
    if not directive:
        return False
    literal = re.fullmatch(r'(?:<([^>]+)>|"([^"]+)")\s*', directive[1])
    if not literal:  # Macro-expanded operands cannot be audited statically.
        return not (unit_pending is None and rel == 'src/playback/profiles/ActiveProfile.h'
                    and directive[1].strip() == 'PLAYBACK_ACTIVE_PROFILE_HEADER')
    name = (literal[1] or literal[2]).replace('\\', '/')
    candidates = [posixpath.normpath(name)]
    if unit_pending is not None:
        android = 'src/playback/platform/android/'
        target = posixpath.normpath(posixpath.join('src', name))
        if literal[2]:  # Quoted includes search the including file's directory first.
            local = posixpath.normpath(posixpath.join(posixpath.dirname(rel), name))
            if local.startswith(android) and (ROOT / local).is_file():
                target = local
        if target.startswith(android):
            path = ROOT / target
            sub_rel = target[len(android):]
            # Scheme U1 stores Android bindings under platform/android/mc/; only strip this
            # leading subdirectory name so external Bedrock SDK `mc/...` headers stay blocked
            # and the included header itself is still recursively scanned via unit_pending.
            checked_sub = sub_rel[len('mc/'):] if sub_rel.startswith('mc/') else sub_rel
            if (FORBIDDEN_SHARED_INCLUDE.search(checked_sub) or not path.is_file()
                    or not path.resolve().is_relative_to((ROOT / android).resolve())):
                return True
            unit_pending.append(target)
            return False
    if '..' in name.split('/'):
        candidates.append(posixpath.normpath(posixpath.join(posixpath.dirname(rel), name)))
    return any(FORBIDDEN_SHARED_INCLUDE.search(path) for path in candidates)


def _cpp_directive_text(path: pathlib.Path) -> str:
    text = path.read_text(encoding='utf-8-sig').replace('\\\n', '')
    # C++ comments separate tokens: #include/**/HEADER is still a macro include.
    cleaned = CPP_COMMENT_OR_STR_RE.sub(
        lambda m: m[0] if m[0].startswith('"') else ' ' + '\n' * m[0].count('\n'), text
    )
    return cleaned


def _scan_shared_purity(
    rel: str, *, allow_portability: bool = False, public_api: bool = False, unit_pending: list[str] | None = None
) -> list[str]:
    errors: list[str] = []
    cleaned = _cpp_directive_text(ROOT / rel)
    lines = cleaned.splitlines()
    export_guard = None
    if public_api:
        # Exempt just the guard introducing PLAYBACK_API's visibility definitions.
        export = re.search(
            r'(?m)^[ \t]*#\s*if\s+defined\s*\(\s*_WIN32\s*\)\s*\n'
            r'\s*#\s*ifdef\s+PLAYBACK_API_EXPORTS\s*\n'
            r'\s*#\s*define\s+PLAYBACK_API\s+__declspec\s*\(\s*dllexport\s*\)', cleaned
        )
        if export:
            export_guard = cleaned.count('\n', 0, export.start()) + 1
    for lineno, line in enumerate(lines, 1):
        if rel == ANCHOR_TEST and line.strip() in ANCHOR_TEST_INCLUDES:
            continue
        if rel.startswith('src/playback/core/replay/') and FORBIDDEN_CORE_REPLAY_STATE_INCLUDE.search(line):
            errors.append(f'[core-state-dep] {rel}:{lineno}: forbidden include: {line.strip()}')
        if _forbidden_shared_include(line, rel, unit_pending):
            errors.append(f'[shared-purity] {rel}:{lineno}: forbidden include: {line.strip()}')
        if not allow_portability and lineno != export_guard and FORBIDDEN_SHARED_PLATFORM_MACRO.search(line):
            # Keep the existing compiler-specific file open, warning pragmas and test paths local.
            following = lines[lineno].strip() if lineno < len(lines) else ''
            if (rel == ANCHOR_TEST and line.strip() == '#ifdef _WIN32'
                    and following == '#define PLAYBACK_OFFLINE_ELF_LOADER'):
                continue
            if (rel == 'src/playback/exporting/ExportNaming.cpp' and line.strip() == '#if defined(_MSC_VER)'
                    and following == 'std::FILE* file = nullptr;' and lineno + 1 < len(lines)
                    and '_wfopen_s(' in lines[lineno + 1]):
                continue
            if (rel == 'src/playback/media/ImageCodec.cpp' and line.strip() == '#elif defined(_MSC_VER)'
                    and following in ('#pragma warning(push, 0)', '#pragma warning(pop)')):
                continue
            if (rel.startswith('tests/unit/') and line.strip() == '#ifdef _WIN32' and lineno > 1
                    and lines[lineno - 2].strip() == 'std::filesystem::path androidTestExportRoot() {'):
                continue
            errors.append(f'[shared-platform-macro] {rel}:{lineno}: forbidden guard: {line.strip()}')
    return errors


def check_shared_layer_purity() -> list[str]:
    errors: list[str] = []
    portability_headers = {'src/playback/utils/AbiCompat.h'}
    for directory in ('src/playback', 'include/playback'):
        for path in sorted((ROOT / directory).rglob('*')):
            if path.suffix.lower() not in CPP_FILES or not path.is_file():
                continue
            rel = path.relative_to(ROOT).as_posix()
            if rel.startswith(('src/playback/platform/windows/', 'src/playback/platform/android/')):
                continue
            errors.extend(_scan_shared_purity(
                rel, allow_portability=rel in portability_headers, public_api=rel == 'include/playback/CompatApi.h'
            ))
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


_RETIRED_GAME_HEADER_RE = re.compile(r'(?:^|/)playback/game/(?:audio|client|render|view|world)\.h$')
_RETIRED_DIRECTIVE_RE = re.compile(r'^\s*(?:#|%:)\s*(?:include|define)\b', re.IGNORECASE)
_RETIRED_PATH_TOKEN_RE = re.compile(r'[<"]([^>"]+)[>"]')


def _is_retired_game_header(raw_path: str, rel: str) -> bool:
    path = raw_path.replace('\\', '/').lower()
    local = posixpath.join(posixpath.dirname(rel).lower(), path)
    return any(_RETIRED_GAME_HEADER_RE.search(posixpath.normpath(p)) for p in (path, local))


def _retired_game_includes(text: str, rel: str) -> list[tuple[int, str]]:
    text = text.replace('\r\n', '\n')
    pos = 0
    line = 1
    n = len(text)
    out: list[str] = []
    line_map: list[int] = []
    while pos < n:
        ch = text[pos]
        if ch == '\\' and pos + 1 < n and text[pos + 1] == '\n':
            line += 1
            pos += 2
            continue
        if ch == '"' or ch == "'":
            quote = ch
            out.append(ch)
            line_map.append(line)
            pos += 1
            while pos < n:
                c = text[pos]
                if c == '\\' and pos + 1 < n:
                    if text[pos + 1] == '\n':
                        line += 1
                        pos += 2
                        continue
                    out.append(c)
                    line_map.append(line)
                    out.append(text[pos + 1])
                    line_map.append(line)
                    pos += 2
                    continue
                out.append(c)
                line_map.append(line)
                if c == '\n':
                    line += 1
                pos += 1
                if c == quote:
                    break
            continue
        if ch == '/' and pos + 1 < n and text[pos + 1] == '*':
            end = text.find('*/', pos + 2)
            if end == -1:
                break
            line += text.count('\n', pos, end + 2)
            out.append(' ')
            line_map.append(line)
            pos = end + 2
            continue
        if ch == '/' and pos + 1 < n and text[pos + 1] == '/':
            end = text.find('\n', pos + 2)
            if end == -1:
                break
            pos = end
            continue
        out.append(ch)
        line_map.append(line)
        if ch == '\n':
            line += 1
        pos += 1
    hits: list[tuple[int, str]] = []
    collapsed = ''.join(out)
    offset = 0
    for logical_line in collapsed.splitlines(True):
        stripped = logical_line.rstrip('\n')
        if _RETIRED_DIRECTIVE_RE.match(stripped):
            if any(_is_retired_game_header(m[1], rel) for m in _RETIRED_PATH_TOKEN_RE.finditer(stripped)):
                orig_line = line_map[offset] if offset < len(line_map) else line
                hits.append((orig_line, stripped.strip()))
        offset += len(logical_line)
    return hits


def _retired_game_include(line: str, rel: str) -> bool:
    return bool(_retired_game_includes(line, rel))


def check_test_architecture(groups: dict[str, list[str]] | None = None) -> list[str]:
    errors: list[str] = []

    for legacy_dir in ("core", "editor", "support"):
        if (ROOT / "tests" / legacy_dir).exists():
            errors.append(
                f"[test-arch] legacy directory tests/{legacy_dir} is forbidden; "
                "use tests/{testing,unit,contract,integration,platform}/"
            )

    if groups is None:
        groups, parse_errors = _load_source_manifest()
        errors.extend(parse_errors)
    for kind in ('unit', 'contract', 'integration'):
        listed = set(groups.get(f'tests.{kind}', []))
        expected = {p.relative_to(ROOT).as_posix() for p in (ROOT / 'tests' / kind).rglob('*')
                    if (p.suffix == '.C' or p.suffix.lower() in CPP_IMPLEMENTATIONS) and p.is_file()}
        for rel in sorted(expected - listed):
            errors.append(f'[test-arch] tests.{kind} missing implementation: {rel}')
        for rel in sorted(listed - expected):
            if kind == 'unit' and rel.startswith('tests/platform/'):
                continue
            errors.append(f'[test-arch] tests.{kind} unexpected implementation: {rel}')
    for key, prefix in (('tests.windows_integration', 'tests/platform/windows/'),
                        ('tests.android_unit', 'tests/platform/android/')):
        for rel in groups.get(key, []):
            if key == 'tests.android_unit' and rel in ANCHOR_PROVIDERS:
                continue
            if not rel.startswith(prefix):
                errors.append(f'[test-arch] {key} must reside under {prefix}: {rel}')

    forbidden_cross_platform_include = re.compile(
        r'^\s*#\s*include\s*[<"]'
        r"(Windows\.h|windows\.h|d3d11\.h|d3d12\.h|d3dcompiler\.h|dxgi[^>\"']*\.h|wrl/|jni\.h|"
        r"imgui\.h|imgui_internal\.h|mc/|ll/|playback/platform/windows/|playback/platform/android/)",
        re.IGNORECASE,
    )
    for rel_dir in ("tests/testing", "tests/unit", "tests/contract", "tests/integration", "tests/fakes"):
        base = ROOT / rel_dir
        if not base.exists():
            continue
        for file_path in sorted(base.rglob("*")):
            if file_path.suffix.lower() not in CPP_FILES or not file_path.is_file():
                continue
            rel = file_path.relative_to(ROOT).as_posix()
            if rel_dir in ('tests/fakes', 'tests/contract'):
                errors.extend(_scan_shared_purity(rel))
            for lineno, line in enumerate(_cpp_directive_text(file_path).splitlines(), 1):
                if rel == ANCHOR_TEST and line.strip() in ANCHOR_TEST_INCLUDES:
                    continue
                match = forbidden_cross_platform_include.search(line)
                if match:
                    errors.append(
                        f"[test-arch] {rel}:{lineno}: platform/UI/game include '{match.group(1)}' "
                        f"forbidden in cross-platform tests: {line.strip()}"
                    )

    # Concrete archive tests use testing/scoped_temp_dir.h for isolated temporary files.
    unit_base = ROOT / "tests" / "unit"
    if unit_base.exists():
        for file_path in sorted(unit_base.rglob("*")):
            if file_path.suffix.lower() not in CPP_FILES or not file_path.is_file():
                continue
            rel = file_path.relative_to(ROOT).as_posix()
            errors.extend(_scan_shared_purity(rel))

    test_cpp_name_re = re.compile(r"^[a-z][a-z0-9_]*_test\.cpp$")
    for rel_dir in ("tests/unit", "tests/contract", "tests/integration", "tests/platform"):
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


SHARED_MACHINES = {
    'ObserverSyncState', 'ChunkInjectionQueue', 'WorldConfiguration',
    'SnapshotStepper', 'TerrainReconstruction', 'EntityDeltaState',
}
PLATFORM_MACHINE_DEFINITION = re.compile(
    r'\b(?:class|struct|namespace)\s+(?:\w+::)*(?:' + '|'.join(sorted(SHARED_MACHINES)) + r')\b\s*(?:final\s*)?[:{]'
)
RETIRED_REFERENCE = re.compile(r'\bplayback[/\\](?:ports|app)[/\\]|\bports\s*::')


def _windows_ffmpeg_preload_ok(text: str) -> bool:
    code = _contract_code(text)
    preload = re.compile(r'\bpreloadBundledFfmpegDlls\s*\(')
    if not re.search(r'\bstartEncoderDetection\s*\(', code):
        return bool(preload.search(code))

    load = r'load\s*\(\s*\)\s*(?:noexcept\s*)?(?:override\s*)?(?:try\s*)?'
    boundary = re.compile(r'\b(?:enable|startEncoderDetection)\s*\(')
    if not re.search(rf'\b{load}\{{', boundary.split(code, maxsplit=1)[0]):
        return False
    _, body = _render_body(code, load)
    return bool(preload.search(boundary.split(body, maxsplit=1)[0]))


def check_clean_u1() -> list[str]:
    errors: list[str] = []
    base = ROOT / 'src/playback'
    for entry in ('windows/WindowsModEntry.cpp', 'android/AndroidModEntry.cpp'):
        path = base / 'platform' / entry
        if not path.is_file():
            errors.append(f'[mod-entry] missing src/playback/platform/{entry}')
            continue
        text = path.read_text(encoding='utf-8')
        count = len(text.splitlines())
        if entry == 'windows/WindowsModEntry.cpp' and not _windows_ffmpeg_preload_ok(text):
            errors.append(f'[mod-entry] {entry}: call preloadBundledFfmpegDlls() in load() before enable()/startEncoderDetection()')
        if count >= 300:
            errors.append(f'[mod-entry] {entry}: {count} physical lines; expected fewer than 300')

    for path in sorted(base.rglob('*')):
        if path.suffix.lower() not in CPP_FILES or not path.is_file():
            continue
        rel = path.relative_to(ROOT).as_posix()
        text = path.read_text(encoding='utf-8-sig')
        for match in RETIRED_REFERENCE.finditer(text):
            line = text.count('\n', 0, match.start()) + 1
            errors.append(f'[retired-legacy] {rel}:{line}: forbidden reference {match[0]!r}')
        if rel.startswith('src/playback/platform/'):
            if path.stem in SHARED_MACHINES or PLATFORM_MACHINE_DEFINITION.search(strip_cpp_comments(text)):
                errors.append(f'[platform-state] {rel}: state machine belongs in shared core')
    return errors


def check_no_retired_legacy_modules() -> list[str]:
    errors: list[str] = []
    retired_paths = (
        "src/playback/game/Audio.h",
        "src/playback/game/Client.h",
        "src/playback/game/Render.h",
        "src/playback/game/View.h",
        "src/playback/game/World.h",
        "src/playback/ports",
        "src/playback/app",
        "src/playback/platform/PlatformFactory.h",
        "src/playback/platform/windows/app",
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
    for base in (ROOT / 'src', ROOT / 'tests'):
        for path in sorted(base.rglob('*')):
            if path.suffix.lower() not in CPP_FILES or not path.is_file():
                continue
            rel = path.relative_to(ROOT).as_posix()
            for lineno, line in _retired_game_includes(path.read_text(encoding='utf-8-sig'), rel):
                errors.append(f'[retired-legacy] {rel}:{lineno}: include playback/game/caps/*.h '
                              f'directly: {line}')
    return errors


def _parse_struct_fields(source: str, struct_name: str) -> list[str]:
    match = re.search(rf'\bstruct\s+{re.escape(struct_name)}\s*\{{', source)
    if not match:
        return []
    idx = match.end()
    depth = 1
    while idx < len(source) and depth > 0:
        if source[idx] == '{':
            depth += 1
        elif source[idx] == '}':
            depth -= 1
        idx += 1
    if depth != 0:
        return []
    body = source[match.end():idx - 1]
    fields: list[str] = []
    for stmt in body.split(';'):
        stmt = stmt.strip()
        if not stmt:
            continue
        parts: list[str] = []
        nested = 0
        start = 0
        for pos, ch in enumerate(stmt):
            if ch in '{(<':
                nested += 1
            elif ch in '})>':
                nested -= 1
            elif ch == ',' and nested == 0:
                parts.append(stmt[start:pos])
                start = pos + 1
        parts.append(stmt[start:])
        for part in parts:
            cleaned = re.sub(r'\{[^{}]*\}', '', part)
            cleaned = cleaned.split('=')[0].strip()
            cleaned = re.sub(r'\[[^\]]*\]', '', cleaned)
            idents = re.findall(r'[A-Za-z_]\w*', cleaned)
            if idents:
                fields.append(idents[-1])
    return fields


def check_offline_render_settings_parity() -> list[str]:
    errors: list[str] = []
    cap_rel = 'src/playback/game/caps/RenderAudioCap.h'
    cap_path = ROOT / cap_rel
    if not cap_path.is_file():
        return [f'[offline-render-settings] missing {cap_rel}']
    cap_code = strip_cpp_comments(cap_path.read_text(encoding='utf-8-sig'))
    fields = _parse_struct_fields(cap_code, 'OfflineRenderSettings')
    if not fields:
        return [f'[offline-render-settings] could not parse struct OfflineRenderSettings in {cap_rel}']
    for platform in ('windows', 'android'):
        rel = f'src/playback/platform/{platform}/drivers/RenderDriver.cpp'
        path = ROOT / rel
        if not path.is_file():
            errors.append(f'[offline-render-settings] missing {rel}')
            continue
        code = strip_cpp_comments(path.read_text(encoding='utf-8-sig'))
        for field in fields:
            if not re.search(rf'\b{re.escape(field)}\b', code):
                errors.append(f'[offline-render-settings] {rel}: missing field {field!r}')
    return errors


def check_android_anchor_predicate_closure() -> list[str]:
    errors: list[str] = []
    contract_path = ROOT / 'targets/parity_contract.json'
    if not contract_path.is_file():
        return ['[android-anchor-closure] missing targets/parity_contract.json']
    try:
        contract = json.loads(contract_path.read_text(encoding='utf-8'), object_pairs_hook=_unique_contract_keys)
        policy = contract['android_anchor_policy']
        listed = (
            set(policy.get('required_all_versions', []))
            | {e['predicate'] for e in policy.get('version_boundaries', []) if isinstance(e, dict) and 'predicate' in e}
            | set(policy.get('internal_predicates', []))
        )
    except (OSError, ValueError, KeyError, TypeError) as exc:
        return [f'[android-anchor-closure] invalid targets/parity_contract.json: {exc}']
    runtime = ROOT / 'src/playback/platform/android/runtime'
    declared: set[str] = set()
    for header in ('AndroidGameAnchors.h', 'AndroidPacketAnchors.h'):
        path = runtime / header
        if not path.is_file():
            errors.append(f'[android-anchor-closure] missing src/playback/platform/android/runtime/{header}')
            continue
        code = strip_cpp_comments(path.read_text(encoding='utf-8-sig'))
        declared.update(ANDROID_ANCHOR_PREDICATE_RE.findall(code))
    for missing in sorted(declared - listed):
        errors.append(
            f'[android-anchor-closure] predicate {missing!r} is unlisted in '
            f'required_all_versions, version_boundaries, or internal_predicates'
        )
    return errors


def check_pose_write_discipline() -> list[str]:
    errors: list[str] = []
    targets = (
        'src/playback/platform/android/mc/Entities.cpp',
        'src/playback/platform/windows/visuals/ReplayEntityInterpolator.cpp',
    )
    for rel in targets:
        path = ROOT / rel
        if not path.is_file():
            errors.append(f'[pose-write] missing {rel}')
            continue
        code = strip_cpp_comments(path.read_text(encoding='utf-8-sig'))
        for match in POSE_SNAP_DEFAULT_RE.finditer(code):
            line_no = code.count('\n', 0, match.start()) + 1
            errors.append(
                f'[pose-write] {rel}:{line_no}: bare default parameter {match.group(0)!r} is forbidden'
            )
    return errors


def check_observer_readback_isolation(repo_root: pathlib.Path) -> list[str]:
    errors: list[str] = []
    platform = 'src/playback/platform'
    resolver = 'resolveLogicalObserverGameType'
    transition = 'evaluatePresentationTransition'
    editor = 'src/playback/editor/EditorRuntimeHost.cpp'
    targets = {
        f'{platform}/android/mc/ClientSessionHooks.cpp': (resolver,),
        f'{platform}/windows/drivers/ClientDriver.cpp': (resolver,),
        f'{platform}/android/drivers/ViewDriver.cpp': ('ObserverModeLease', transition),
        f'{platform}/windows/drivers/ViewDriver.cpp': ('ObserverOwnerIdentity', transition),
        f'{platform}/android/renderer/AndroidHudOverlay.cpp': (),
        editor: (),
    }
    for rel, symbols in targets.items():
        label = f'[observer-readback] {rel}'
        try:
            code = _contract_code((repo_root / rel).read_text(encoding='utf-8-sig'))
        except (OSError, ValueError) as exc:
            errors.append(f'{label}: {exc}')
            continue
        for symbol in symbols:
            suffix = r'\s*\(' if symbol in (resolver, transition) else r'\b'
            if not re.search(rf'\b{symbol}{suffix}', code):
                errors.append(f'{label}: missing {symbol}')
        if symbols:
            continue

        # The editor starts with a false local default until it queries the session.
        derived = False
        assignments = re.finditer(r'(\bbool\s+)?\bnonSpectatorMode\s*=(?!=)\s*([^;,}]+)', code)
        for assignment in assignments:
            declaration, rhs = assignment.groups()
            rhs = rhs.strip()
            if rel == editor and declaration and rhs == 'false':
                continue
            if re.search(r'\bsession\s*\.\s*gameType\b|\bisNonSpectatorSession\s*\(\s*session\s*\)', rhs):
                derived = True
            elif rhs != 'nonSpectatorMode':
                derived = False
                break
        if not derived:
            errors.append(f'{label}: nonSpectatorMode must derive from session.gameType or isNonSpectatorSession(session)')
    return errors


def check_batch1_driver_purity(repo_root: pathlib.Path) -> list[str]:
    errors: list[str] = []
    label = '[batch1-driver-purity]'

    def read(rel: str, *required_calls: str) -> str:
        try:
            code = _contract_code((repo_root / rel).read_text(encoding='utf-8-sig'))
        except (OSError, ValueError) as exc:
            errors.append(f'{label} {rel}: {exc}')
            return ''
        for name in required_calls:
            if not re.search(rf'\b{name}\s*\(', code):
                errors.append(f'{label} {rel}: missing call to {name}')
        return code

    for platform in ('android', 'windows'):
        base = f'src/playback/platform/{platform}'
        context = f'{base}/mc/Context.h'
        deadline = re.search(r'\b(?:replayReturnToStartDeadline|returnToStartScreenDeadline)\b', read(context))
        if deadline:
            errors.append(f'{label} {context}: remove {deadline[0]}')

        # The explicit pop operation may delegate to the runtime; session reads must never pop.
        client = f'{base}/drivers/ClientDriver.cpp'
        code = read(client)
        methods = ('sessionState', 'refresh') if platform == 'windows' else ('sessionState',)
        for method in methods:
            _, body = _render_body(code, rf'{method}\s*\([^;{{}}]*\)[\w\s]*')
            if re.search(r'\bpopTopScreenIfExpected\s*\(', body):
                errors.append(f'{label} {client}: {method} must not call popTopScreenIfExpected')
            timer = re.search(r'\b\w*returnToStart\w*(?:Deadline|Timer|Cooldown|Pop(?:Time|At)?)\b', body, re.I)
            if timer:
                errors.append(f'{label} {client}: {method} must not keep a local pop timer ({timer[0]})')

        read(f'{base}/drivers/WorldSessionDriver.cpp', 'isValidReplayLaunchTarget')
        view_calls = ('validateCameraPitch', 'overlayOwnsPointerDown') if platform == 'windows' else ('validateCameraPitch',)
        read(f'{base}/drivers/ViewDriver.cpp', *view_calls)
        if platform == 'android':
            read(f'{base}/mc/Chunks.cpp', 'planBlockNbtVersion')
            continue

        persistent = f'{base}/drivers/WorldPersistentDriver.cpp'
        code = read(persistent, 'planBlockNbtVersion')
        for statement in code.split(';'):
            if (re.search(r'\bgetBlock\s*\(\s*\w+\s*\)\s*\.\s*mSerializationId\b', statement)
                    and not re.search(r'\bgetExtraBlock\s*\(', statement)):
                errors.append(f'{label} {persistent}: recover NBT version from the target block layer')
                break
    return errors


def main() -> int:
    groups, errors = _load_source_manifest()
    errors.extend(check_source_manifest_and_build_parity(groups))
    errors.extend(check_core_purity(groups))
    errors.extend(check_no_legacy_compat_macros())
    errors.extend(check_no_game_variants())
    errors.extend(check_game_headers())
    errors.extend(check_parity_contract(groups))
    errors.extend(check_offline_render_settings_parity())
    errors.extend(check_android_anchor_predicate_closure())
    errors.extend(check_pose_write_discipline())
    errors.extend(check_observer_readback_isolation(ROOT))
    errors.extend(check_batch1_driver_purity(ROOT))
    errors.extend(check_render_clock_discipline())
    errors.extend(check_replay_session_contract())
    check_no_game_defs_in_mc(errors)
    errors.extend(check_clean_u1())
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
    check_abi_isolation(errors)
    errors.extend(check_driver_filename_parity())
    errors.extend(check_mc_editor_input_isolation())
    errors.extend(check_no_common_directories())
    errors.extend(check_shared_layer_purity())
    errors.extend(check_no_legacy_ui_tokens())
    errors.extend(check_no_ui_singletons())
    errors.extend(check_no_legacy_ui_god_classes())
    errors.extend(check_test_architecture(groups))
    errors.extend(check_matrix_and_lip())
    errors.extend(check_static_symbols())

    if errors:
        for err in errors:
            print(err, file=sys.stderr)
        return 1

    print("Architecture checks passed.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
