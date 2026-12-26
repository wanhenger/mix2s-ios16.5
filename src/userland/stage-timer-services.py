#!/usr/bin/env python3
"""Register the stock alarm/timer server hidden by the Polaris launchd overlay."""
from pathlib import Path
import plistlib
import sys

LABEL = 'com.apple.mobiletimerd'


def stage(sysimage, root):
    source = Path(sysimage) / 'rootfs/System/Library/LaunchDaemons' / (LABEL + '.plist')
    job = plistlib.loads(source.read_bytes())
    assert job['Label'] == LABEL and job['UserName'] == 'mobile'
    assert not job.get('Disabled')
    assert all(job['MachServices'].get(s) for s in (
        'com.apple.MobileTimer.alarmserver', 'com.apple.MobileTimer.timerserver'))
    program = job.get('Program') or job['ProgramArguments'][0]
    assert (Path(sysimage) / 'rootfs' / program.lstrip('/')).is_file(), program
    # Preserve Apple's startup and alarm/time-change/unlock events. This server
    # must reload saved alarms after boot, even before Clock is opened.
    assert job['RunAtLoad'] and job['LaunchEvents']['com.apple.alarm']
    job['StandardErrorPath'] = '/dev/console'
    job['StandardOutPath'] = '/dev/console'
    destination = Path(root) / 'LaunchDaemons' / source.name
    destination.parent.mkdir(parents=True, exist_ok=True)
    destination.write_bytes(plistlib.dumps(job, fmt=plistlib.FMT_BINARY))
    destination.chmod(0o644)
    return destination


if __name__ == '__main__':
    stage(*sys.argv[1:])
