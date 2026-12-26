"""Check stock service preservation and reject incomplete source images."""
import importlib.util
import plistlib
from pathlib import Path
import tempfile
import unittest

W = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('focus_services', W / 'stage-focus-services.py')
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)


class FocusServiceTests(unittest.TestCase):
    def test_native_events_and_existing_files_survive(self):
        with tempfile.TemporaryDirectory() as folder:
            base = Path(folder)
            image, root = base / 'sysimage', base / 'root'
            binary = '/System/Library/PrivateFrameworks/DoNotDisturbServer.framework/Support/donotdisturbd'
            program = image / 'rootfs' / binary.lstrip('/')
            program.parent.mkdir(parents=True)
            program.write_bytes(b'fixture')
            source = image / 'rootfs/System/Library/LaunchDaemons/com.apple.donotdisturbd.plist'
            source.parent.mkdir(parents=True)
            stock = dict(Label=module.LABEL, UserName='mobile', ProgramArguments=[binary],
                         RunAtLoad=False, EnablePressuredExit=True,
                         LaunchEvents={'com.apple.alarm': True, 'com.apple.notifyd.matching': {'unlock': {'Notification': 'unlock'}}},
                         MachServices={name: True for name in ('com.apple.donotdisturb.service', 'com.apple.donotdisturb.availability.service', 'com.apple.donotdisturb.appconfiguration.service', 'com.apple.donotdisturb.service.non-launching')})
            source.write_bytes(plistlib.dumps(stock))
            other = root / 'LaunchDaemons/unrelated.plist'
            other.parent.mkdir(parents=True)
            other.write_bytes(b'existing')
            target = module.stage(image, root)
            result = plistlib.loads(target.read_bytes())
            self.assertEqual({k: result[k] for k in stock}, stock)
            self.assertEqual(other.read_bytes(), b'existing')
            first = target.read_bytes()
            module.stage(image, root)
            self.assertEqual(target.read_bytes(), first)
            incomplete = dict(stock, MachServices={})
            source.write_bytes(plistlib.dumps(incomplete))
            with self.assertRaises(AssertionError):
                module.stage(image, root)
            self.assertEqual(target.read_bytes(), first)
            source.write_bytes(plistlib.dumps(stock))
            program.unlink()
            with self.assertRaises(AssertionError):
                module.stage(image, root)
            self.assertEqual(target.read_bytes(), first)


if __name__ == '__main__':
    unittest.main()
