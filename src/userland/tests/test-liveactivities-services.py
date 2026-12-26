"""Validate paired service staging using synthetic, redistributable fixtures."""
import importlib.util
from pathlib import Path
import plistlib
import tempfile
import unittest

spec = importlib.util.spec_from_file_location('stage', Path(__file__).resolve().parents[1] / 'stage-liveactivities-services.py')
stage = importlib.util.module_from_spec(spec)
spec.loader.exec_module(stage)


class LiveActivitiesTests(unittest.TestCase):
    def fixture(self, base):
        image = base / 'image'
        fs = image / 'rootfs'

        def put(path, data):
            target = fs / path.lstrip('/')
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(plistlib.dumps(data) if isinstance(data, dict) else data)
            return target

        job = dict(Label=stage.LABEL, UserName='mobile', ProgramArguments=[stage.PROGRAM],
                   MachServices={name: True for name in stage.SERVICES},
                   LaunchEvents={'com.apple.notifyd.matching': {'ui-unlocked': {'Notification': 'com.apple.springboard.lockstate'}},
                                 'com.apple.distnoted.matching': {'application-installed': {'fixture': True}}})
        ui = dict(Label='com.apple.MediaRemoteUI', UserName='mobile', ProcessType='App',
                  ProgramArguments=['/Applications/MediaRemoteUI.app/MediaRemoteUI'],
                  MachServices={'com.apple.mediaremoteui.services': {'_ExperimentalNonLaunching': True}},
                  _AdditionalProperties={'RunningBoard': {'Reported': True, 'Managed': True}})
        put(stage.PROGRAM, b'fixture')
        put('/Applications/MediaRemoteUI.app/MediaRemoteUI', b'fixture')
        put('/Applications/MediaRemoteUI.app/Info.plist', dict(CFBundleIdentifier=ui['Label'], LSLaunchDLabel=ui['Label'],
            UIApplicationSceneManifest={'UISceneConfigurations': {'ActivitySceneSessionRoleListItem': [{'fixture': True}]}}))
        put('/System/Library/LaunchDaemons/' + stage.LABEL + '.plist', job)
        ui_source = put('/System/Library/LaunchAngels/com.apple.MediaRemoteUI.plist', ui)
        return image, job, ui, ui_source

    def test_pair_preserves_configuration_and_existing_files(self):
        with tempfile.TemporaryDirectory() as folder:
            base = Path(folder)
            image, stock, ui, _ = self.fixture(base)
            root = base / 'root'
            unrelated = root / 'LaunchDaemons/unrelated.plist'
            unrelated.parent.mkdir(parents=True)
            unrelated.write_bytes(b'existing')
            target = stage.stage(image, root)
            for path, expected in ((target, stock), (target.with_name('com.apple.MediaRemoteUI.plist'), ui)):
                actual = plistlib.loads(path.read_bytes())
                self.assertEqual(actual.pop('StandardErrorPath'), '/dev/console')
                self.assertEqual(actual.pop('StandardOutPath'), '/dev/console')
                self.assertEqual(actual, expected)
                self.assertEqual(path.stat().st_mode & 0o777, 0o644)
            before = {p.name: p.read_bytes() for p in target.parent.iterdir()}
            stage.stage(image, root)
            self.assertEqual(before, {p.name: p.read_bytes() for p in target.parent.iterdir()})

    def test_incomplete_pair_does_not_change_output(self):
        for missing in ('service', 'executable', 'host'):
            with self.subTest(missing=missing), tempfile.TemporaryDirectory() as folder:
                base = Path(folder)
                image, job, _, host = self.fixture(base)
                if missing == 'service':
                    del job['MachServices']['com.apple.sessionservices']
                    (image / 'rootfs/System/Library/LaunchDaemons' / (stage.LABEL + '.plist')).write_bytes(plistlib.dumps(job))
                elif missing == 'executable':
                    (image / 'rootfs' / stage.PROGRAM.lstrip('/')).unlink()
                else:
                    host.unlink()
                root = base / 'root'
                with self.assertRaises((AssertionError, FileNotFoundError)):
                    stage.stage(image, root)
                self.assertFalse(root.exists())


if __name__ == '__main__':
    unittest.main()
