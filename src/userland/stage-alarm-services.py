#!/usr/bin/env python3
"""Register Apple's native event monitor, which publishes com.apple.alarm."""
from pathlib import Path
import plistlib
import sys

LABEL = 'com.apple.UserEventAgent-System'


def stage(sysimage, root):
    source = Path(sysimage) / 'rootfs/System/Library/LaunchDaemons' / (LABEL + '.plist')
    job = plistlib.loads(source.read_bytes())
    assert job['Label'] == LABEL and job['EventMonitor'] is True
    assert job['KeepAlive'] is True and not job.get('Disabled')
    assert job['ProgramArguments'] == ['/usr/libexec/UserEventAgent', '(System)']
    assert (Path(sysimage) / 'rootfs/usr/libexec/UserEventAgent').is_file()
    plugin = Path(sysimage) / 'rootfs/System/Library/UserEventPlugins/com.apple.alarm.plugin'
    info = plistlib.loads((plugin / 'Info.plist').read_bytes())
    assert info['XPCEventModuleInitializer'] == 'init_alarm_module'
    assert (plugin / info['CFBundleExecutable']).is_file()
    job['StandardErrorPath'] = job['StandardOutPath'] = '/dev/console'
    destination = Path(root) / 'LaunchDaemons' / source.name
    destination.parent.mkdir(parents=True, exist_ok=True)
    destination.write_bytes(plistlib.dumps(job, fmt=plistlib.FMT_BINARY))
    destination.chmod(0o644)
    return destination


if __name__ == '__main__':
    stage(*sys.argv[1:])
