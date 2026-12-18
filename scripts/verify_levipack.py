"""Check the Playback Android package using only the host Python standard library."""

import argparse
import hashlib
import json
from pathlib import Path
import struct
import zipfile


MANIFEST = 'Playback/manifest.json'
LIBRARY = 'Playback/libplayback_android.so'
UI = 'Playback/resources/minecraft_resource_packs/playback-ui/'
UI_MANIFEST = UI + 'manifest.json'
ELF_HEADER = struct.Struct('<16sHHIQQQIHHHHHH')
SECTION = struct.Struct('<IIQQQQIIQQ')
SYMBOL = struct.Struct('<IBBHQQ')


def require(condition, message):
    if not condition:
        raise ValueError(message)


def string_at(table, offset):
    end = table.find(b'\0', offset)
    require(end >= 0, 'invalid ELF string offset or missing terminator')
    return table[offset:end]


def verify_elf(data, stripped):
    require(len(data) >= ELF_HEADER.size, 'truncated ELF header')
    ident, kind, machine, version, _, _, shoff, _, ehsize, _, _, stride, count, names = ELF_HEADER.unpack_from(data)
    require(ident[:7] == b'\x7fELF\x02\x01\x01' and kind == 3 and machine == 183 and version == 1,
            'expected little-endian ELF64 AArch64 ET_DYN')
    require(ehsize == ELF_HEADER.size and stride == SECTION.size and 0 < names < count
            and shoff >= ehsize and shoff + count * stride <= len(data), 'invalid ELF section table')
    sections = [SECTION.unpack_from(data, shoff + i * stride) for i in range(count)]

    def contents(index, expected_type):
        require(index < count and sections[index][1] == expected_type, 'invalid ELF section type or link')
        offset, size = sections[index][4:6]
        require(offset + size <= len(data), 'truncated ELF section')
        return data[offset:offset + size]

    strings = contents(names, 3)  # SHT_STRTAB
    labels = [string_at(strings, section[0]) for section in sections]
    require(labels[names] == b'.shstrtab', 'invalid .shstrtab')
    require(not stripped or b'.debug_info' not in labels, 'unstripped .debug_info section')
    require(labels.count(b'.dynsym') == 1, 'expected one .dynsym section')
    index = labels.index(b'.dynsym')
    symbols = contents(index, 11)  # SHT_DYNSYM
    link = sections[index][6]
    dynstr = contents(link, 3)
    require(labels[link] == b'.dynstr' and sections[index][9] == SYMBOL.size
            and len(symbols) % SYMBOL.size == 0, 'invalid .dynsym or .dynstr')
    for name, info, other, section, _, _ in SYMBOL.iter_unpack(symbols):
        # STB_GLOBAL | STT_FUNC, defined and visible (DEFAULT or PROTECTED).
        if info == 0x12 and 0 < section < count and (other & 3) in (0, 3):
            if string_at(dynstr, name) == b'PLGetModRegistration':
                return
    raise ValueError('missing global defined PLGetModRegistration function in .dynsym')


def unique_fields(pairs):
    result = {}
    for key, value in pairs:
        require(key not in result, f'duplicate JSON field: {key}')
        result[key] = value
    return result


def verify_archive(pack, expected_version, stripped):
    seen = set()
    for item in pack.infolist():
        path = item.filename
        parts = path.rstrip('/').split('/')
        require(path.casefold() not in seen, f'duplicate ZIP member: {path}')
        seen.add(path.casefold())
        require('\\' not in path and not {'', '.', '..'}.intersection(parts), f'invalid ZIP path: {path}')
        if item.is_dir() and (UI.startswith(path) or path in ('Playback/fonts/', 'Playback/lang/')):
            continue
        if path in (MANIFEST, LIBRARY, UI_MANIFEST, 'Playback/fonts/lucide.ttf',
                    'Playback/LICENSE', 'Playback/THIRD_PARTY_NOTICES.md'):
            continue
        translation = len(parts) == 3 and path.startswith('Playback/lang/') and path.endswith('.json')
        require((translation or path.startswith((UI, 'Playback/licenses/')))
                and parts[-1].casefold() not in ('manifest.json', 'playback.dll'),
                f'unexpected ZIP member: {path}')
    for path in (MANIFEST, LIBRARY, UI_MANIFEST):
        require(path in pack.NameToInfo, f'missing {path}')

    manifest = json.loads(pack.read(MANIFEST), object_pairs_hook=unique_fields)
    require(isinstance(manifest, dict) and 'platform' not in manifest, 'invalid or Windows manifest')
    for key, expected in [('name', 'Playback'), ('entry', 'libplayback_android.so'), ('type', 'preload-native')]:
        require(manifest.get(key) == expected, f'{MANIFEST}: expected {key}={expected}')
    version = manifest.get('version')
    require(isinstance(version, str) and version.strip(), 'missing version')
    require(expected_version is None or version == expected_version, f'unexpected version: {version}')
    ui = json.loads(pack.read(UI_MANIFEST), object_pairs_hook=unique_fields)
    require(isinstance(ui, dict) and isinstance(ui.get('header'), dict)
            and ui['header'].get('uuid') == 'e2c7d334-1b48-4f61-a6eb-4bb33a9da0da', 'invalid UI header UUID')
    require(isinstance(ui.get('modules'), list) and any(
        isinstance(module, dict) and module.get('type') == 'resources'
        and module.get('uuid') == '826f6efe-f8d4-45a5-83d4-016896bbdcb8' for module in ui['modules']
    ), 'invalid UI resource module UUID')
    verify_elf(pack.read(LIBRARY), stripped)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('archive', type=Path)
    parser.add_argument('--expected-version')
    parser.add_argument('--require-stripped', action='store_true')
    parser.add_argument('--expected-sha256')
    parser.add_argument('--write-sha256', action='store_true')
    args = parser.parse_args()
    try:
        digest = hashlib.sha256()
        with args.archive.open('rb') as stream:
            for chunk in iter(lambda: stream.read(1024 * 1024), b''):
                digest.update(chunk)
            actual = digest.hexdigest()
            require(args.expected_sha256 is None or actual == args.expected_sha256.lower(),
                    f'SHA-256 mismatch: got {actual}')
            with zipfile.ZipFile(stream) as pack:
                verify_archive(pack, args.expected_version, args.require_stripped)
                bad = pack.testzip()
                require(bad is None, f'bad ZIP member: {bad}')
        line = f'{actual}  {args.archive.name}'
        if args.write_sha256:
            Path(str(args.archive) + '.sha256').write_bytes((line + '\n').encode('utf-8'))
        print(line)
    except (ValueError, OSError, RuntimeError, zipfile.BadZipFile) as error:
        parser.error(str(error))


if __name__ == '__main__':
    main()
