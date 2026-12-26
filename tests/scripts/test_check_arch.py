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


if __name__ == '__main__':
    unittest.main()
