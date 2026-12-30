import contextlib
import datetime
import io
import json
from pathlib import Path
import re
import sys
import tempfile
import unittest
from unittest.mock import patch


ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'scripts'))
import check_arch


ANDROID = Path('src/playback/platform/android/mc/ClientRenderClock.cpp')
CAMERA = ANDROID.with_name('Camera.cpp')
ENTITIES = ANDROID.with_name('Entities.cpp')
WINDOWS = Path('src/playback/platform/windows/hooks/CameraRenderHooks.cpp')
EDITOR = Path('src/playback/state/EditorContext.cpp')


class WindowsFfmpegPreload(unittest.TestCase):
    call = 'preloadBundledFfmpegDlls(mod.getModDir());'

    def check_entry(self, load, enable='exporting::startEncoderDetection();'):
        text = f'bool load() {{ {load}\n }}\nbool enable() try {{ {enable} }} catch (...) {{}}'
        return check_arch._windows_ffmpeg_preload_ok(text)

    def test_preload_in_load(self):
        self.assertTrue(self.check_entry('if (ready) { init(); } ' + self.call))

    def test_missing_preload(self):
        self.assertFalse(self.check_entry(''))
        self.assertFalse(self.check_entry('', ''))

    def test_commented_preload(self):
        self.assertFalse(self.check_entry('// ' + self.call))
        self.assertFalse(self.check_entry('/* ' + self.call + ' */'))

    def test_late_preload(self):
        self.assertFalse(self.check_entry('', 'exporting::startEncoderDetection(); ' + self.call))
        self.assertFalse(self.check_entry('exporting::startEncoderDetection(); ' + self.call))
        self.assertFalse(self.check_entry('', self.call + ' exporting::startEncoderDetection();'))


class ReplaySessionContract(unittest.TestCase):
    fields = ('nativeMenuOpen', 'editorUiHidden', 'nonSpectatorMode')
    exact = 'session.worldName == mLaunch.worldName'
    filtered = 'for (auto ch : spec.levelName) if (ch >= 0x20u && ch <= 0x7Eu) name.push_back(ch);'

    def check(self, *, caller='', runtime='auto name = spec.levelName;', comparison=exact,
              edit='replayer && simulation.joined && !recorder.isActive()'):
        files = {
            'editor/Caller.h': caller,
            'platform/android/renderer/AndroidHudOverlay.cpp': f'frame.canEdit = {edit};',
            'platform/android/mc/WorldRuntime.cpp': runtime,
            'core/replay/WorldSync.cpp': f'bool WorldSync::matchesLaunch(Session const& session) const {{\n'
                                         f'    return session.levelId == mLaunch.levelId && {comparison};\n}}',
        }
        with tempfile.TemporaryDirectory() as tmp, patch.object(check_arch, 'ROOT', Path(tmp)):
            for rel, text in files.items():
                path = Path(tmp) / 'src/playback' / rel
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(text, encoding='utf-8')
            return check_arch.check_replay_session_contract()

    def test_inline_and_local_policy_inputs(self):
        inline = ', '.join(f'.{key} = read(flag())' for key in self.fields)
        local = ''.join(f'frame.{key} = sample();' for key in self.fields)
        self.assertEqual(self.check(caller=f'''
            auto evaluateOverlayFramePolicy(OverlayFrameInputs const& in) noexcept {{ return in; }}
            // evaluateOverlayFramePolicy({{}});
            evaluateOverlayFramePolicy({{{inline}}});
            OverlayFrameInputs frame{{}}; {local} evaluateOverlayFramePolicy(frame);
        '''), [])

    def test_each_call_must_supply_every_field(self):
        for key in self.fields:
            with self.subTest(missing=key):
                inline = ', '.join(f'.{k} = read()' for k in self.fields if k != key)
                local = ''.join(f'f.{k} = read();' for k in self.fields if k != key)
                errors = self.check(caller=f'''
                    evaluateOverlayFramePolicy({{{inline} /* , .{key} = true */ }});
                    OverlayFrameInputs f{{}}; {local} other.{key} = true;
                    evaluateOverlayFramePolicy(f); f.{key} = true; evaluateOverlayFramePolicy(f);
                ''')
                self.assertEqual(errors, [f'[overlay-policy] src/playback/editor/Caller.h: missing {key}'] * 2)

    def test_exact_identity_rejects_each_lossy_conversion(self):
        for runtime in (self.filtered, 'auto name = spec.levelName.substr(0, 22);',
                        'for (auto ch : spec.levelName) { if (name.size() >= 22u) break; }'):
            with self.subTest(runtime=runtime):
                self.assertIn('requires exact worldName', '\n'.join(self.check(runtime=runtime)))

    def test_id_only_or_lossless_launch(self):
        self.assertEqual(self.check(runtime=self.filtered, comparison='!session.inServer'), [])
        self.assertEqual(self.check(runtime='auto name = spec.levelName; // if (ch <= 0x7E) ...'), [])

    def test_fallback_editor_requires_replay(self):
        for edit in ('replayer && !recorder.isActive()', '!replay && replayer', 'replay || replayer',
                     'replayer /* && simulation.joined */'):
            with self.subTest(edit=edit):
                self.assertIn('frame.canEdit', '\n'.join(self.check(edit=edit)))
        for edit in ('false', 'replayer && replayer->isReplayWorldReady()', 'simulation.joined && replayer'):
            self.assertEqual(self.check(edit=edit), [])


class RenderClockDiscipline(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.sources = {}
        for rel in (ANDROID, CAMERA, ENTITIES, WINDOWS, EDITOR):
            text = (ROOT / rel).read_text(encoding='utf-8-sig')
            self.sources[rel] = text
            (self.root / rel).parent.mkdir(parents=True, exist_ok=True)
            (self.root / rel).write_text(text, encoding='utf-8')
        root = patch.object(check_arch, 'ROOT', self.root)
        root.start()
        self.addCleanup(root.stop)

    def reject(self, rel, old, new, diagnostic):
        with self.subTest(file=rel.name, replacement=new):
            original = self.sources[rel]
            self.assertEqual(original.count(old), 1, f'Expected a unique mutation site: {old}')
            path = self.root / rel
            try:
                path.write_text(original.replace(old, new), encoding='utf-8')
                errors = check_arch.check_render_clock_discipline()
                target = ANDROID if rel in (CAMERA, ENTITIES) else rel
                self.assertIn(f'[render-clock] {target.as_posix()}: {diagnostic}', '\n'.join(errors))
            finally:
                path.write_text(original, encoding='utf-8')

    def test_current_render_paths(self):
        self.assertEqual(check_arch.check_render_clock_discipline(), [])

    def test_local_names_and_non_code(self):
        for rel, text in self.sources.items():
            text = re.sub(r'\b(samples|inputs|flags|partialTick|time|entity|sampler|captureProjection|orig|lock)\b',
                          r'renamed_\1', text)
            text += '\n// ui->currentTick; editor->snapshot();\nconst char* s = "cameraSample()";\n'
            (self.root / rel).write_text(text, encoding='utf-8')
        self.assertEqual(check_arch.check_render_clock_discipline(), [])

    def test_ui_fallback_and_independent_clocks(self):
        clock = 'c.editorContext->liveRenderClock();'
        for rel in (ANDROID, WINDOWS):
            for field in ('ui->currentTick', 'ui.playbackSpeed'):
                self.reject(rel, clock, f'valid ? c.editorContext->liveRenderClock() : {field};', 'UI clock read')
            self.reject(rel, clock, clock + ' inputs.clock = other;', 'require preview flags and live clock')
            self.reject(rel, clock, clock + ' auto state = c.editorContext->snapshot();', 'use previewFlags()')
            for call in ('cameraSample()', 'entitySample()', 'resolvePreviewPartial()', 'resolveCameraPreviewPartial()',
                         'editor->previewPartialTick()', 'editor->liveRenderClock()'):
                self.reject(rel, clock, clock + f' auto other = {call};', 'platform bypasses shared preview sampling')
        self.reject(ANDROID, 'if (!time ||', 'auto state = editor->snapshot(); if (!time ||', 'use previewFlags()')
        self.reject(ANDROID, 'inputs, nativePartial);', 'inputs, other);', 'preserve native partial')
        self.reject(ANDROID, 'samples.worldPartial;', 'samples.worldPartial; samples.followTime = other;',
                    'preserve native partial')

    def test_shared_decision_and_consumers(self):
        diagnostic = 'consume shared world, camera and entity samples'
        for rel in (ANDROID, WINDOWS):
            self.reject(rel, 'core::replay::resolvePreviewFrame(', 'resolveLocally(', 'missing shared preview decision')
            self.reject(rel, 'samples.worldPartial;', 'other.worldPartial;', diagnostic)
            self.reject(rel, 'sampleFollowCamera(samples,', 'sampleFollowCamera(other,', diagnostic)
        for rel, old, new in (
            (ANDROID, 'previewFrame(samples,', 'previewFrame(other,'),
            (ANDROID, 'ci, samples.entityTime,', 'ci, samples.cameraTime,'),
            (ANDROID, 'samples.followTime : samples.cameraTime;', 'samples.followTime : samples.entityTime;'),
            (ANDROID, '*time, {}, samples.entityTime)', '*time, {}, samples.cameraTime)'),
            (ENTITIES, 'sampler.sample(uid, *entityTime)', 'sampler.sample(uid, *other)'),
            (WINDOWS, 'renderEntityPoses(*samples.entityTime)', 'renderEntityPoses(*samples.cameraTime)'),
            (WINDOWS, 'createReplayEntityRenderScope(targets, time,', 'createReplayEntityRenderScope(targets, other,'),
            (WINDOWS, 'samples.entityTime,', 'other.entityTime,'),
            (WINDOWS, '*time, {}, entityTime)', '*time, {}, time)'),
        ):
            self.reject(rel, old, new, diagnostic)

    def test_follow_helper_consumes_both_samples(self):
        for old, new in (
            ('samples.followTime;', 'samples.cameraTime;'),
            ('samples.entityTime;', 'samples.followTime;'),
            ('timeline->sample(*time, entity)', 'timeline->sample(*time, time)'),
            ('sampleManualFollowCamera(*entity,', 'sampleManualFollowCamera(*time,'),
            ('sampleEntityAnchor(*entity,', 'sampleEntityAnchor(*time,'),
            ('samples.followTime;', 'samples.followTime; auto clock = liveRenderClock();'),
            ('samples.entityTime;', 'samples.entityTime; auto state = snapshot();'),
        ):
            self.reject(EDITOR, old, new, 'follow camera must consume shared follow and entity samples')

    def test_empty_projection_still_occupies_one_slot(self):
        diagnostic = 'queue one slot per captured scene'
        for rel, queue in ((CAMERA, 'mProjectionQueue'), (WINDOWS, 'gProjectionQueue')):
            enqueue = f'{queue}.enqueueFrame();'
            for replacement in ('', enqueue + enqueue, 'if (published) ' + enqueue, 'if (!published) return; ' + enqueue):
                self.reject(rel, enqueue, replacement, diagnostic)
        self.reject(ANDROID, 'mProjectionQueue.clearLatest();', '', diagnostic)
        self.reject(ANDROID, 'if (captureProjection) enqueueCurrentCameraProjection();',
                    'if (captureProjection && published) enqueueCurrentCameraProjection();', diagnostic)


def _write_files(root: Path, files: dict[str, str]) -> None:
    for rel, text in files.items():
        path = root / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding='utf-8')


class ParityContractChecks(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        root_patch = patch.object(check_arch, 'ROOT', self.root)
        root_patch.start()
        self.addCleanup(root_patch.stop)

    def test_android_soft_skip_markers(self):
        rel = 'src/playback/platform/android/drivers/RenderDriver.cpp'
        waivers = {
            'W1': {
                'id': 'W1',
                'behavior': 'eco_mode_recovery',
                'platform': 'android',
                'rationale': 'temporary',
                'owner': 'team',
                'expires': '2026-12-31',
            },
        }
        today = datetime.date(2026, 6, 1)

        _write_files(self.root, {rel: '// ecoMode is a desktop scheduling hint\nvoid apply() {}\n'})
        errors = check_arch._check_android_soft_skip_markers(waivers, today=today)
        self.assertEqual(len(errors), 1)
        self.assertIn('missing PARITY-WAIVER:<ID>', errors[0])

        _write_files(self.root, {rel: '// PARITY-WAIVER:W1\n// ecoMode is a desktop scheduling hint\nvoid apply() {}\n'})
        self.assertEqual(check_arch._check_android_soft_skip_markers(waivers, today=today), [])

        expired = check_arch._check_android_soft_skip_markers(waivers, today=datetime.date(2027, 1, 1))
        self.assertEqual(len(expired), 1)
        self.assertIn('expired PARITY-WAIVER:W1', expired[0])

    def test_offline_render_settings_parity(self):
        cap = 'src/playback/game/caps/RenderAudioCap.h'
        win = 'src/playback/platform/windows/drivers/RenderDriver.cpp'
        and_ = 'src/playback/platform/android/drivers/RenderDriver.cpp'
        files = {
            cap: 'struct OfflineRenderSettings {\n    bool ecoMode = false;\n    int quality = 0;\n};\n',
            win: 'void apply(OfflineRenderSettings const& s) { (void)s.ecoMode; (void)s.quality; }\n',
            and_: 'void apply(OfflineRenderSettings const& s) { (void)s.ecoMode; (void)s.quality; }\n',
        }
        _write_files(self.root, files)
        self.assertEqual(check_arch.check_offline_render_settings_parity(), [])

        _write_files(self.root, {and_: 'void apply(OfflineRenderSettings const& s) { (void)s.quality; /* ecoMode */ }\n'})
        errors = check_arch.check_offline_render_settings_parity()
        self.assertEqual(errors, [f"[offline-render-settings] {and_}: missing field 'ecoMode'"])

    def test_android_anchor_predicate_closure(self):
        contract = 'targets/parity_contract.json'
        game_h = 'src/playback/platform/android/runtime/AndroidGameAnchors.h'
        pkt_h = 'src/playback/platform/android/runtime/AndroidPacketAnchors.h'
        payload = {
            'android_anchor_policy': {
                'required_all_versions': ['hasCoreAnchors'],
                'version_boundaries': [],
                'internal_predicates': [],
            },
        }
        _write_files(self.root, {
            contract: json.dumps(payload),
            game_h: 'struct A { bool hasCoreAnchors() const noexcept { return true; } };\n',
            pkt_h: 'struct P {};\n',
        })
        self.assertEqual(check_arch.check_android_anchor_predicate_closure(), [])

        _write_files(self.root, {
            game_h: (
                'struct A {\n'
                '    bool hasCoreAnchors() const noexcept { return true; }\n'
                '    bool hasFooAnchors() const noexcept { return true; }\n'
                '};\n'
            ),
        })
        errors = check_arch.check_android_anchor_predicate_closure()
        self.assertEqual(len(errors), 1)
        self.assertIn("predicate 'hasFooAnchors' is unlisted", errors[0])

    def test_pose_write_discipline(self):
        android = 'src/playback/platform/android/mc/Entities.cpp'
        windows = 'src/playback/platform/windows/visuals/ReplayEntityInterpolator.cpp'
        _write_files(self.root, {
            android: 'void writePose(bool snap) { (void)snap; } // bool snap = false\n',
            windows: 'void writePose(bool snap) { (void)snap; }\n',
        })
        self.assertEqual(check_arch.check_pose_write_discipline(), [])

        _write_files(self.root, {android: 'void writePose(bool snap = false) { (void)snap; }\n'})
        errors = check_arch.check_pose_write_discipline()
        self.assertEqual(len(errors), 1)
        self.assertIn(f'[pose-write] {android}:1:', errors[0])

    def test_observer_readback_isolation(self):
        android = 'src/playback/platform/android'
        windows = 'src/playback/platform/windows'
        hooks = f'{android}/mc/ClientSessionHooks.cpp'
        client = f'{windows}/drivers/ClientDriver.cpp'
        overlay = f'{android}/renderer/AndroidHudOverlay.cpp'
        editor = 'src/playback/editor/EditorRuntimeHost.cpp'
        files = {
            hooks: 'auto result = core::replay::resolveLogicalObserverGameType(inputs);',
            client: 's.gameType = resolveLogicalObserverGameType(inputs).logicalGameType;',
            f'{android}/drivers/ViewDriver.cpp': 'ObserverModeLease lease; evaluatePresentationTransition({});',
            f'{windows}/drivers/ViewDriver.cpp': 'ObserverOwnerIdentity owner; evaluatePresentationTransition({});',
            overlay: 'bool const nonSpectatorMode = session.gameType != 6; .nonSpectatorMode = nonSpectatorMode,',
            editor: ('bool nonSpectatorMode = false; if (visible) nonSpectatorMode = core::replay::isNonSpectatorSession(session);'
                     ' .nonSpectatorMode = nonSpectatorMode,'),
        }
        _write_files(self.root, files)
        self.assertEqual(check_arch.check_observer_readback_isolation(self.root), [])
        for rel, old, new, diagnostic in (
            (hooks, 'resolveLogicalObserverGameType', 'raw /* resolveLogicalObserverGameType() */', 'resolveLogicalObserverGameType'),
            (client, 'resolveLogicalObserverGameType(inputs)', 'resolveLogicalObserverGameType', 'resolveLogicalObserverGameType'),
            (f'{android}/drivers/ViewDriver.cpp', 'ObserverModeLease', 'OtherLease', 'ObserverModeLease'),
            (f'{windows}/drivers/ViewDriver.cpp', 'evaluatePresentationTransition', 'other', 'evaluatePresentationTransition'),
            (overlay, 'session.gameType != 6', 'false', 'nonSpectatorMode'),
            (editor, 'core::replay::isNonSpectatorSession(session)', 'false', 'nonSpectatorMode'),
            (overlay, '.nonSpectatorMode = nonSpectatorMode', '.nonSpectatorMode = true', 'nonSpectatorMode'),
            (editor, '.nonSpectatorMode = nonSpectatorMode', '.nonSpectatorMode = false', 'nonSpectatorMode'),
        ):
            with self.subTest(rel=rel, old=old):
                _write_files(self.root, {rel: files[rel].replace(old, new)})
                errors = check_arch.check_observer_readback_isolation(self.root)
                _write_files(self.root, {rel: files[rel]})
                self.assertEqual(len(errors), 1, errors)
                self.assertIn(rel, errors[0])
                self.assertIn(diagnostic, errors[0])

    def test_batch1_driver_purity(self):
        android = 'src/playback/platform/android'
        windows = 'src/playback/platform/windows'
        persistent = f'{windows}/drivers/WorldPersistentDriver.cpp'
        files = {
            f'{android}/mc/Chunks.cpp': 'planBlockNbtVersion(inputs);',
            persistent: ('auto& block = e.layer ? source.getExtraBlock(pos) : source.getBlock(pos); '
                         'planBlockNbtVersion(block.mSerializationId);'),
        }
        for base in (android, windows):
            files[f'{base}/mc/Context.h'] = 'struct Context {};'
            files[f'{base}/drivers/ClientDriver.cpp'] = (
                'bool Driver::popTopScreenIfExpected() { return rt.popTopScreenIfExpected(top); } '
                'SessionState Driver::sessionState() { return {}; }'
            )
            files[f'{base}/drivers/WorldSessionDriver.cpp'] = 'core::replay::isValidReplayLaunchTarget(target);'
            files[f'{base}/drivers/ViewDriver.cpp'] = 'validateCameraPitch(pitch);'
        files[f'{windows}/drivers/ViewDriver.cpp'] += 'overlayOwnsPointerDown(input);'
        _write_files(self.root, files)
        self.assertEqual(check_arch.check_batch1_driver_purity(self.root), [])

        for rel, code, diagnostic in (
            (f'{windows}/drivers/WorldSessionDriver.cpp', '// isValidReplayLaunchTarget(target);',
             'isValidReplayLaunchTarget'),
            (f'{android}/drivers/ClientDriver.cpp', 'void sessionState() { if (ready) { rt.popTopScreenIfExpected(top); } }',
             'popTopScreenIfExpected'),
            (f'{windows}/mc/Context.h', 'Time replayReturnToStartDeadline;', 'replayReturnToStartDeadline'),
            (f'{windows}/drivers/ClientDriver.cpp', 'void refresh(Context& c) { static Time lastReturnToStartPop; }',
             'lastReturnToStartPop'),
            (persistent, 'planBlockNbtVersion(source.getBlock(pos).mSerializationId);', 'target block layer'),
        ):
            with self.subTest(rel=rel):
                _write_files(self.root, {rel: code})
                errors = check_arch.check_batch1_driver_purity(self.root)
                _write_files(self.root, {rel: files[rel]})
                self.assertEqual(len(errors), 1, errors)
                self.assertIn(rel, errors[0])
                self.assertIn(diagnostic, errors[0])

    def test_required_behaviors_tokens(self):
        shared = 'src/playback/game/Shared.h'
        unit = 'tests/unit/test_behavior.cpp'
        win = 'src/playback/platform/windows/WinBinding.cpp'
        and_ = 'src/playback/platform/android/AndBinding.cpp'
        _write_files(self.root, {
            shared: '// shared\n',
            unit: '// unit\n',
            win: 'void f() { baseToken(); reqToken(); }\n',
            and_: 'void f() { baseToken(); reqToken(); }\n',
        })
        behaviors = {
            name: {
                'shared_header': shared,
                'windows_binding': {'file': win, 'tokens': ['reqToken' if name == 'render_pose_scope' else 'baseToken']},
                'android_binding': {'file': and_, 'tokens': ['reqToken' if name == 'render_pose_scope' else 'baseToken']},
                'unit_test': unit,
            }
            for name in check_arch.REQUIRED_BEHAVIORS
        }
        contract = 'tests/contract/observer_presentation_contract_test.cpp'
        cases = [f'Case{i}' for i in range(7)]
        tests = [f'TEST(ObserverPresentationContractTest, {case}) {{}}' for case in cases]
        behaviors['observer_identity_isolation'].update(unit_test=contract, test_tokens=cases)
        _write_files(self.root, {contract: '\n'.join(tests)})
        self.assertEqual(check_arch._check_required_behaviors(behaviors, {unit}, {contract}), [])

        _write_files(self.root, {contract: '// ' + '\n'.join(tests)})
        errors = check_arch._check_required_behaviors(behaviors, {unit}, {contract})
        self.assertEqual(len(errors), 1)
        self.assertIn("missing test 'Case0'", errors[0])
        _write_files(self.root, {contract: '\n'.join(tests)})

        _write_files(self.root, {and_: 'void f() { baseToken(); /* reqToken(); */ }\n'})
        errors = check_arch._check_required_behaviors(behaviors, {unit}, {contract})
        self.assertEqual(
            errors,
            [f"[parity-contract] required_behaviors.render_pose_scope.android_binding: missing token 'reqToken' in {and_}"],
        )

    def test_windows_hook_mapping(self):
        hooks = 'src/playback/platform/windows/hooks'
        eq = 'src/playback/platform/android/mc/Camera.cpp'
        _write_files(self.root, {
            f'{hooks}/CameraRenderHooks.cpp': '// hook\n',
            eq: '// eq\n',
        })
        mapping = {
            'CameraRenderHooks.cpp': {
                'kind': 'parity',
                'behaviors': ['render_pose_scope'],
                'android_equivalent': eq,
            },
        }
        self.assertEqual(check_arch._check_windows_hook_mapping(mapping, {}), [])

        _write_files(self.root, {f'{hooks}/UnmappedHook.cpp': '// extra\n'})
        errors = check_arch._check_windows_hook_mapping(mapping, {})
        self.assertEqual(errors, ['[parity-contract] windows_hook_mapping: missing mapping for UnmappedHook.cpp'])

        hand = 'ReplayFirstPersonHandHooks.cpp'
        _write_files(self.root, {f'src/playback/platform/windows/visuals/{hand}': '// hand pass\n'})
        errors = check_arch._check_windows_hook_mapping(mapping, {})
        self.assertIn(f'[parity-contract] windows_hook_mapping: missing mapping for {hand}', errors)

    def test_mod_entry_line_count_warns_not_fails(self):
        win = 'src/playback/platform/windows/WindowsModEntry.cpp'
        and_ = 'src/playback/platform/android/AndroidModEntry.cpp'
        filler = '\n'.join(['// filler'] * 305)
        preload = 'bool load() { preloadBundledFfmpegDlls(); return true; }\nbool enable() { return true; }\n'
        _write_files(self.root, {win: preload + filler + '\n', and_: filler + '\n'})
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            errors = check_arch.check_clean_u1()
        self.assertEqual(errors, [])
        self.assertIn('[mod-entry][warn] windows/WindowsModEntry.cpp', buf.getvalue())
        self.assertIn('[mod-entry][warn] android/AndroidModEntry.cpp', buf.getvalue())

        _write_files(self.root, {win: 'bool load() { return true; }\nbool enable() { startEncoderDetection(); }\n'})
        with contextlib.redirect_stdout(io.StringIO()):
            errors = check_arch.check_clean_u1()
        self.assertEqual(len(errors), 1)
        self.assertIn('preloadBundledFfmpegDlls', errors[0])

    def test_anchor_policy_no_count_floor_or_nonempty_boundary(self):
        _write_files(self.root, {
            'targets/matrix.json': json.dumps({'targets': [{'os': 'android', 'tier': 'active', 'mc_version': '26.10'}]}),
            'src/playback/platform/android/runtime/AndroidGameAnchors.h':
                'struct A { bool hasCoreAnchors() const noexcept { return true; } };\n',
            'src/playback/platform/android/runtime/AndroidPacketAnchors.h': 'struct P {};\n',
        })
        policy = {
            'supported_version_lines': ['1.26.10'],
            'required_all_versions': ['hasCoreAnchors'],
            'version_boundaries': [],
            'internal_predicates': [],
        }
        self.assertEqual(check_arch._check_anchor_policy(policy), set())

        overlap = dict(policy, internal_predicates=['hasCoreAnchors'])
        with self.assertRaisesRegex(ValueError, 'overlaps'):
            check_arch._check_anchor_policy(overlap)

        unknown = dict(policy, required_all_versions=['hasMissingAnchors'])
        with self.assertRaisesRegex(ValueError, 'unknown Android anchor predicates'):
            check_arch._check_anchor_policy(unknown)

    def test_driver_filename_parity_allows_different_names(self):
        _write_files(self.root, {
            'src/playback/platform/windows/drivers/WinUnifiedDriver.cpp': '// win\n',
            'src/playback/platform/android/drivers/AndWorldDriver.cpp': '// android\n',
        })
        self.assertEqual(check_arch.check_driver_filename_parity(), [])

        methods = {'ISystemCap': {'bool init()'}}
        found = {}
        ok = 'struct Impl final : public ISystemCap { bool init() override { return true; } };\n'
        self.assertEqual(check_arch._driver_errors('WinUnifiedDriver.cpp', ok, None, methods, found), [])
        self.assertEqual(found, {'ISystemCap': ['WinUnifiedDriver.cpp']})

        missing_override = 'struct Impl final : public ISystemCap {};\n'
        errors = check_arch._driver_errors('WinUnifiedDriver.cpp', missing_override, None, methods, {})
        self.assertEqual(len(errors), 1)
        self.assertIn('missing override definition for ISystemCap', errors[0])

        unknown_iface = 'struct Impl final : public IUnknownCap {};\n'
        errors = check_arch._driver_errors('WinUnifiedDriver.cpp', unknown_iface, None, methods, {})
        self.assertEqual(len(errors), 1)
        self.assertIn('unexpected or duplicate final subclass of IUnknownCap', errors[0])


if __name__ == '__main__':
    unittest.main()
