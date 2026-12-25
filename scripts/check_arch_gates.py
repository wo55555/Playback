#!/usr/bin/env python3
"""Run architecture and platform parity gates, optionally verifying release inputs."""

from __future__ import annotations

import argparse
import json
import re
import subprocess
import sys
import time
from pathlib import Path

sys.dont_write_bytecode = True

ROOT = Path(__file__).resolve().parents[1]
PLATFORM = ROOT / 'src/playback/platform'

# Keep these checks independent so a missing core checker is reported by run_script.
ANDROID_STUB_MARKER = re.compile(
    r'\bTODO\s*\(\s*android-|\b(?:not[ _-]*(?:yet[ _-]*)?implemented|unimplemented|stubbed)\b|'
    r'(?://\s*|/\*+\s*|"|\b(?:android|temporary|todo:?)[ _-]+)(?:stub|placeholder)\b|'
    r'\b(?-i:STUB|PLACEHOLDER)\b|\b(?:stub|placeholder)\s*:',
    re.IGNORECASE | re.MULTILINE,
)
STUB_DIAGNOSTIC = re.compile(
    r'\b(?:not\s+implemented|unimplemented|unsupported\s+on\s+android|android\s+stub)\b', re.IGNORECASE
)
CPP_TOKEN = re.compile(r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\\n])*\'', re.DOTALL)
STUB_BODY = re.compile(
    r'\{\s*(?P<discard>(?:(?:\(\s*void\s*\)\s*\w+|static_cast\s*<\s*void\s*>\s*\(\s*\w+\s*\))\s*;\s*)*)'
    r'(?:return\b\s*(?P<expr>(?P<noop>false|true|0|\{\s*\}|std\s*::\s*nullopt|'
    r'(?:\w+\s*::\s*)*Status\s*::\s*ok\s*\(\s*\))\s*|'
    r'[^;?]*?\b(?:Unavailable|NotImplemented|Unsupported|unavailable)\b[^;?]*);\s*)?\}'
)


def namespace_path(code: str, offset: int) -> list[str]:
    scopes: list[list[str]] = []
    for token in re.finditer(r'\bnamespace\s+([\w:\s]*)\{|[{}]', code[:offset]):
        if token[0] == '}':
            if scopes:
                scopes.pop()
        else:
            name = re.sub(r'\s+', '', token[1] or '')
            scopes.append(name.split('::') if name else [''])
    return [part for scope in scopes for part in scope]


def in_game_namespace(code: str, offset: int) -> bool:
    return 'game' in namespace_path(code, offset)


def strip_lua_comments(text: str) -> str:
    return re.sub(
        r'"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'|--\[(=*)\[.*?\]\1\]|--[^\n]*',
        lambda m: m[0] if m[0].startswith(('"', "'")) else '\n' * m[0].count('\n'), text, flags=re.DOTALL,
    )


def android_stub_errors(path: Path, text: str) -> list[str]:
    errors = []

    def report(offset: int, reason: str) -> None:
        line = text.count('\n', 0, offset) + 1
        errors.append(f'{path.relative_to(ROOT)}:{line}: {reason}')

    marker = ANDROID_STUB_MARKER.search(text) or re.search(r'\bANDROID_STUB_MARKER\b', text)
    if marker:
        report(marker.start(), 'stub marker')

    def mask(token: re.Match[str]) -> str:
        if not marker and token[0].startswith('"') and STUB_DIAGNOSTIC.search(token[0]):
            report(token.start(), 'stub diagnostic')
        return ' ' * len(token[0])

    code = CPP_TOKEN.sub(mask, text)
    in_drivers = path.is_relative_to(PLATFORM / 'android/drivers')
    for body in STUB_BODY.finditer(code):
        # Inspect the declaration before the opening brace, excluding guarded blocks.
        start = max(code.rfind(c, 0, body.start()) for c in ';{}') + 1
        declaration = code[start:body.start()].strip()
        if in_drivers:
            declaration = re.sub(r'(?m)^\s*#\s*(?:if|elif|else|endif)\b.*', '', declaration).strip()
        if '(' not in declaration or re.search(r'\b(?:if|else|switch|for|while|catch)\b', declaration):
            continue
        if body['expr'] is None:
            # Empty initializers, constructors and destructors are not driver operations.
            if not in_drivers or not re.search(
                r'\b\w+\s*\((?:[^();{}]|\([^();{}]*\))*\)\s*(?:(?:const|noexcept|override|final)\s*)*$', declaration
            ) or re.search(r'~\s*\w+\s*\(|\)\s*(?:noexcept\s*)?:(?!:)', declaration):
                continue
        if body['noop'] == 'true' and not body['discard']:
            # Touch is the primary input on this platform.
            if (path == PLATFORM / 'android/drivers/SystemDriver.cpp'
                    and declaration == 'bool AndroidSystemDriver::isTouchPrimary()'
                    and namespace_path(code, body.start()) == ['playback', 'game', '']):
                continue
        if body['noop']:
            if not (in_drivers
                    or re.search(r'\bgame\s*::\s*(?:\w+\s*::\s*)*\w+\s*\(', declaration)
                    or in_game_namespace(code, body.start())):
                continue
            # Memory events lack emitter coordinates; playback uses recorder-relative gain.
            ns = namespace_path(code, body.start())
            if (path == PLATFORM / 'android/drivers/AudioDriver.cpp' and body['noop'] == 'false'
                    and ((declaration == 'bool spatialAudioAvailable()' and ns in (['playback', 'game'], ['playback', 'game', 'audio'], ['game', 'audio']))
                         or declaration in ('bool playback::game::spatialAudioAvailable()', 'bool playback::game::audio::spatialAudioAvailable()', 'bool game::audio::spatialAudioAvailable()'))):
                continue
        # This shared error factory forwards the caller's primitive and reason.
        if (path == PLATFORM / 'android/mc/Context.h' and re.search(r'\bError\s+unavailable\s*\(', declaration)
                and re.sub(r'\s+', '', body['expr'] or '') == 'failure(ErrorCode::Unavailable,std::move(primitive),std::move(reason))'):
            continue
        report(body.start(), 'unconditional stub return' if body['expr'] else 'empty driver method')
    return errors


def run_script(script: str, *args: str) -> str:
    result = subprocess.run(
        [sys.executable, '-B', ROOT / 'scripts' / script, *args],
        capture_output=True, text=True, errors='replace',
    )
    if result.returncode:
        output = (result.stderr.strip() or result.stdout.strip())
        raise ValueError(f'exit {result.returncode}: {output or script}')
    return result.stdout.strip() or f'{script} passed'


def files(directory: Path) -> list[Path]:
    if not directory.is_dir():
        raise ValueError(f'Missing directory: {directory.relative_to(ROOT)}')
    paths = sorted(path for path in directory.rglob('*') if path.is_file())
    if not paths:
        raise ValueError(f'Empty directory: {directory.relative_to(ROOT)}')
    return paths


def zero_soft_degradation() -> str:
    contract = json.loads((ROOT / 'targets/parity_contract.json').read_text(encoding='utf-8'))
    domains = contract['game_domains']
    if not isinstance(domains, dict) or not domains:
        raise ValueError('Expected a non-empty game_domains object')
    errors = []
    required_domains = {'audio', 'client', 'render', 'system', 'view', 'world'}
    for name in sorted(required_domains - domains.keys()):
        errors.append(f'Missing game_domains.{name}')
    for name, domain in domains.items():
        if not isinstance(domain, dict):
            raise ValueError(f'Invalid game_domains.{name}')
        if domain.get('parity_status') != 'full_parity':
            errors.append(f'{name}.parity_status must be full_parity')
        if name == 'system':
            if domain.get('header') != 'src/playback/game/System.h':
                errors.append('system.header must be src/playback/game/System.h')
            if 'cap_headers' in domain:
                errors.append('system.cap_headers is forbidden')
        elif 'header' in domain:
            errors.append(f'{name}.header is forbidden')
        for key in ('header' if name == 'system' else 'cap_headers', 'windows_impl', 'android_impl'):
            paths = domain.get(key)
            if key == 'header' or (key != 'cap_headers' and isinstance(paths, str)):
                paths = [paths]
            if not isinstance(paths, list) or not paths or not all(isinstance(p, str) and p.strip() for p in paths):
                errors.append(f'{name}.{key} requires non-empty paths')
                continue
            for path in paths:
                if not (ROOT / path).is_file():
                    errors.append(f'{name}.{key} missing file: {path}')
    capabilities = contract['capabilities']
    if not isinstance(capabilities, dict) or not capabilities:
        raise ValueError('Expected a non-empty capabilities object')
    for name, capability in capabilities.items():
        if not isinstance(capability, dict) or capability.get('status') != 'full_parity':
            errors.append(f'capabilities.{name}.status must be full_parity')
    manifest = json.loads((ROOT / 'targets/sources.json').read_text(encoding='utf-8'))
    android_tests = manifest['tests'].get('android_unit')
    if not isinstance(android_tests, list) or not android_tests:
        errors.append('Expected a non-empty tests.android_unit source list')
    else:
        has_android_test = False
        for source in android_tests:
            if not isinstance(source, str) or not (ROOT / source).is_file():
                errors.append(f'tests.android_unit missing file: {source}')
            elif source.endswith('_test.cpp') and (ROOT / source).resolve().is_relative_to(ROOT / 'tests/platform/android'):
                has_android_test = True
        if not has_android_test:
            errors.append('tests.android_unit must include a tests/platform/android/**/*_test.cpp file')
    for folder in ('mc', 'drivers'):
        for path in files(PLATFORM / 'android' / folder):
            if path.is_relative_to(PLATFORM / 'android/mc/anchors'):
                continue
            errors.extend(android_stub_errors(path, path.read_text(encoding='utf-8-sig')))
    if errors:
        raise ValueError('; '.join(errors))
    return f'{len(domains)} full parity domains; no stub markers'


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


def mirrored_drivers() -> str:
    def names(platform: str) -> set[str]:
        directory = PLATFORM / platform / 'drivers'
        return {path.relative_to(directory).as_posix() for path in files(directory)}

    windows, android = names('windows'), names('android')
    if windows != android:
        raise ValueError(f'Windows only: {sorted(windows - android)}; Android only: {sorted(android - windows)}')
    if windows != EXPECTED_DRIVER_FILES:
        raise ValueError(
            f'Missing expected: {sorted(EXPECTED_DRIVER_FILES - windows)}; '
            f'Unexpected: {sorted(windows - EXPECTED_DRIVER_FILES)}'
        )
    return f'{len(windows)} matching files per platform'


def abi_isolation_dirs() -> str:
    counts = []
    for platform in ('windows', 'android'):
        headers = [p for p in files(PLATFORM / platform / 'abi') if p.suffix.lower() in ('.h', '.hpp', '.hh', '.hxx')]
        if not headers:
            raise ValueError(f'No ABI headers for {platform}')
        counts.append(f'{platform}: {len(headers)} headers')
    return '; '.join(counts)


def registers_contract(unit: str) -> bool:
    # The target's on_load callback is unconditional; branches inside or around it are not.
    blocks = []
    tokens = re.compile(
        r'''"(?:\\.|[^"\\])*"|'(?:\\.|[^'\\])*'|\[(=*)\[.*?\]\1\]|'''
        r'\b(?:if|do|function|repeat|end|until)\b|'
        r'^[ \t]*add_source_list\s*\(\s*target\s*,\s*sources\s*\.\s*tests\s*\.\s*contract\s*\)',
        re.DOTALL | re.MULTILINE,
    )
    for token in tokens.finditer(unit):
        if token[0] in ('end', 'until'):
            if not blocks:
                return False
            blocks.pop()
        elif token[0] in ('if', 'do', 'function', 'repeat'):
            callback = token[0] == 'function' and re.search(r'\bon_load\s*\(\s*$', unit[:token.start()])
            blocks.append('on_load' if callback else token[0])
        elif token[0].lstrip().startswith('add_source_list') and blocks in ([], ['on_load']):
            return True
    return False


def lua_block_depth(lua: str) -> int:
    depth = 0
    tokens = re.compile(
        r'''"(?:\\.|[^"\\])*"|'(?:\\.|[^'\\])*'|\[(=*)\[.*?\]\1\]|\b(?:if|do|function|repeat|end|until)\b''',
        re.DOTALL,
    )
    for token in tokens.finditer(lua):
        if token[0] in ('if', 'do', 'function', 'repeat'):
            depth += 1
        elif token[0] in ('end', 'until'):
            depth -= 1
    return depth


def contract_tests_wired() -> str:
    tests = sorted(p.relative_to(ROOT).as_posix() for p in files(ROOT / 'tests/contract') if p.name.endswith('_test.cpp'))
    if not tests:
        raise ValueError('No *_test.cpp files in tests/contract')
    manifest = json.loads((ROOT / 'targets/sources.json').read_text(encoding='utf-8'))
    listed = manifest['tests'].get('contract')
    if not isinstance(listed, list) or not listed or not all(isinstance(p, str) for p in listed):
        raise ValueError('Expected a non-empty tests.contract source list')
    if listed != tests:
        diff = sorted(set(listed) ^ set(tests))
        raise ValueError(f'tests.contract mismatch: {diff or "duplicate or unsorted entries"}')
    lua = strip_lua_comments((ROOT / 'xmake.lua').read_text(encoding='utf-8'))
    cmake = (ROOT / 'android/CMakeLists.txt').read_text(encoding='utf-8')
    unit = re.search(
        r'''^\s*target\s*\(\s*["']playback_unit_tests["']\s*\)(.*?)(?=^\s*target(?:_end)?\s*\(|\Z)''',
        lua, re.MULTILINE | re.DOTALL,
    )
    if not unit or lua_block_depth(lua[:unit.start()]) != 0 or not registers_contract(unit[1]):
        raise ValueError('playback_unit_tests must register sources.tests.contract unconditionally')

    cmake = re.sub(r'#\[(=*)\[.*?\]\1\]|#[^\n]*', '', cmake, flags=re.DOTALL)
    binding = re.search(
        r'^\s*(?i:_pb_read_manifest_sources)\s*\(\s*(\w+)\s+"?\$\{playback_sources\}"?\s+"?tests"?\s+"?contract"?\s*\)',
        cmake, re.MULTILINE,
    )
    if not binding:
        raise ValueError('Missing Android tests.contract manifest binding')
    executable = re.search(r'^\s*(?i:add_executable)\s*\(\s*playback_android_unit_tests\s+([^)]*)\)',
                           cmake, re.MULTILINE)
    variable = '${' + binding[1] + '}'
    if (not executable or binding.end() > executable.start()
            or variable not in [arg.strip('"') for arg in executable[1].split()]):
        raise ValueError(f'playback_android_unit_tests must use {variable}')
    return f'{len(tests)} contract tests registered for both platforms'


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--bins', metavar='DIR', help='Strictly verify Android anchors in DIR')
    parser.add_argument('--levipack', metavar='PATH', help='Verify a stripped package archive')
    parser.add_argument('--expected-version', metavar='VER', help='Require this package version')
    parser.add_argument('--all-profiles', action='store_true', help='Validate all active symbol profiles')
    parser.add_argument('--json-out', type=Path, metavar='PATH', help='Write a JSON summary')
    args = parser.parse_args()
    if args.expected_version is not None and args.levipack is None:
        parser.error('--expected-version requires --levipack')

    gates = []

    def run(name, check, *params):
        start = time.perf_counter()
        try:
            detail = check(*params)
            status = 'PASS'
        except (OSError, ValueError, KeyError, TypeError, AttributeError) as exc:
            status, detail = 'FAIL', str(exc)
        gates.append(dict(name=name, status=status, detail=detail,
                          duration_ms=round((time.perf_counter() - start) * 1000)))

    run('arch_core', run_script, 'check_arch.py')
    run('zero_soft_degradation', zero_soft_degradation)
    run('mirrored_drivers', mirrored_drivers)
    run('abi_isolation_dirs', abi_isolation_dirs)
    run('contract_tests_wired', contract_tests_wired)
    if args.bins is not None:
        run('android_anchors', run_script, 'verify_android_anchors.py', '--bins-dir', args.bins, '--strict')
    if args.levipack is not None:
        version = ['--expected-version', args.expected_version] if args.expected_version is not None else []
        run('levipack', run_script, 'verify_levipack.py', args.levipack, '--require-stripped', *version)
    if args.all_profiles:
        run('all_profiles', run_script, 'check_symbols.py', '--all-profiles')

    passed = all(gate['status'] == 'PASS' for gate in gates)
    print(f'{"Gate":<21} | Status | Detail')
    for gate in gates:
        detail = ' '.join(gate['detail'].split())
        if len(detail) > 110:
            detail = detail[:107] + '...'
        print(f'{gate["name"]:<21} | {gate["status"]:<6} | {detail}')
    if args.json_out is not None:
        try:
            args.json_out.parent.mkdir(parents=True, exist_ok=True)
            summary = json.dumps({'overall_pass': passed, 'gates': gates}, indent=2)
            args.json_out.write_text(summary + '\n', encoding='utf-8')
        except OSError as exc:
            print(f'Cannot write summary: {exc}', file=sys.stderr)
            return 1
    return 0 if passed else 1


if __name__ == '__main__':
    sys.exit(main())
