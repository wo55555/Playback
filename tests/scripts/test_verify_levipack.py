import hashlib
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
import zipfile


ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / 'scripts/verify_levipack.py'
MOD = 'Playback/manifest.json'
UI = 'Playback/resources/minecraft_resource_packs/playback-ui/manifest.json'
SO = 'Playback/libplayback_android.so'


def elf(symbol='PLGetModRegistration', info=0x12, defined=True, debug=False, machine=183):
    names = b'\0.shstrtab\0.dynstr\0.dynsym\0.text\0.debug_info\0'
    strings = b'\0' + symbol.encode() + b'\0'
    symbols = bytes(24) + struct.pack('<IBBHQQ', 1, info, 0, 4 if defined else 0, 0, 4)
    data = bytearray(64)
    headers = [bytes(64)]

    def add(name, kind, content, link=0, entry_size=0, flags=0):
        data.extend(bytes(-len(data) % 8))
        headers.append(struct.pack('<IIQQQQIIQQ', names.index(name), kind, flags, 0,
                                   len(data), len(content), link, int(kind == 11), 8, entry_size))
        data.extend(content)

    add(b'.shstrtab', 3, names)
    add(b'.dynstr', 3, strings, flags=2)
    add(b'.dynsym', 11, symbols, link=2, entry_size=24, flags=2)
    add(b'.text', 1, b'\xc0\x03\x5f\xd6', flags=6)
    if debug:
        add(b'.debug_info', 1, b'debug')
    data.extend(bytes(-len(data) % 8))
    struct.pack_into('<16sHHIQQQIHHHHHH', data, 0, b'\x7fELF\x02\x01\x01', 3, machine, 1,
                     0, 0, len(data), 0, 64, 0, 0, 64, len(headers), 1)
    return data + b''.join(headers)


class VerifyLevipack(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.path = Path(temp.name) / 'Playback fixture.levipack'
        self.mod = json.loads((ROOT / 'android/manifest.json').read_text(encoding='utf-8'))
        self.ui = json.loads((ROOT / 'resources/manifest.json').read_text(encoding='utf-8'))
        self.files = {MOD: self.mod, UI: self.ui, SO: elf(), 'Playback/': b''}

    def check(self, *options, error=None):
        with zipfile.ZipFile(self.path, 'w', zipfile.ZIP_DEFLATED) as pack:
            for name, value in self.files.items():
                pack.writestr(name, json.dumps(value) if isinstance(value, dict) else value)
        self.run_cli(*options, error=error)

    def run_cli(self, *options, error=None):
        result = subprocess.run([sys.executable, str(SCRIPT), str(self.path), *options],
                                capture_output=True, text=True)
        if error is None:
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn(hashlib.sha256(self.path.read_bytes()).hexdigest(), result.stdout)
        else:
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(error, result.stderr)

    def test_stripped_checksum_round_trip(self):
        self.check('--require-stripped', '--expected-version', self.mod['version'], '--write-sha256')
        digest = hashlib.sha256(self.path.read_bytes()).hexdigest()
        checksum = Path(str(self.path) + '.sha256').read_text(encoding='utf-8')
        self.assertEqual(checksum, f'{digest}  {self.path.name}\n')
        self.run_cli('--expected-sha256', digest)

    def test_wrong_checksum(self):
        self.check('--expected-sha256', '0' * 64, error='SHA-256 mismatch')

    def test_registration_export(self):
        for kwargs in [{'symbol': 'Other'}, {'defined': False}, {'info': 2}, {'info': 0x11}]:
            with self.subTest(kwargs=kwargs):
                self.files[SO] = elf(**kwargs)
                self.check(error='PLGetModRegistration')

    def test_wrong_architecture(self):
        self.files[SO] = elf(machine=62)
        self.check(error='AArch64')

    def test_stripping_optional(self):
        self.files[SO] = elf(debug=True)
        self.check()
        self.run_cli('--require-stripped', error='.debug_info')

    def test_staged_assets(self):
        self.files.update({
            'Playback/fonts/': b'', 'Playback/fonts/lucide.ttf': b'font',
            'Playback/lang/': b'', 'Playback/lang/en_US.json': {},
            'Playback/LICENSE': b'license', 'Playback/THIRD_PARTY_NOTICES.md': b'notices',
            'Playback/licenses/': b'', 'Playback/licenses/vendor/LICENSE': b'license',
        })
        self.check()
        for path in ['Playback/unexpected.txt', 'Playback/fonts/other.ttf', 'Playback/lang/manifest.json',
                     'Playback/licenses/playback.dll', 'manifest.json']:
            with self.subTest(path=path):
                self.files[path] = b''
                self.check(error='unexpected ZIP member')
                del self.files[path]

    def test_windows_and_extra_manifests(self):
        for path in ['manifest.json', 'Playback/playback.dll', UI.replace('manifest', 'nested/manifest')]:
            with self.subTest(path=path):
                self.files[path] = (ROOT / 'manifest.json').read_bytes()
                self.check(error='unexpected ZIP member')
                del self.files[path]

    def test_duplicate_manifest(self):
        self.files[MOD.upper()] = {}
        self.check(error='duplicate ZIP member')

    def test_mod_fields(self):
        for key, value in [('name', 'Other'), ('entry', 'playback.dll'), ('type', 'native'),
                           ('platform', 'Windows'), ('version', ' ')]:
            with self.subTest(key=key):
                self.files[MOD] = {**self.mod, key: value}
                self.check(error='Windows manifest' if key == 'platform' else key)

    def test_wrong_version(self):
        self.check('--expected-version', 'wrong', error='unexpected version')

    def test_missing_ui(self):
        del self.files[UI]
        self.check(error='missing ' + UI)

    def test_ui_uuids(self):
        for part in [self.ui['header'], self.ui['modules'][0]]:
            with self.subTest(uuid=part['uuid']):
                original = part['uuid']
                part['uuid'] = 'wrong'
                self.check(error='UUID')
                part['uuid'] = original
