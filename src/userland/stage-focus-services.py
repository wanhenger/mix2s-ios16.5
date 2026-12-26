#!/usr/bin/env python3
"""Restore the stock Focus service hidden by the Polaris launchd overlay."""
from pathlib import Path
import plistlib
import sys

LABEL = 'com.apple.donotdisturbd'


def stage(sysimage, root):
    source = Path(sysimage) / 'rootfs/System/Library/LaunchDaemons' / (LABEL + '.plist')
    job = plistlib.loads(source.read_bytes())
    assert job['Label'] == LABEL and job['UserName'] == 'mobile'
    assert not job.get('Disabled')
    for name in ('com.apple.donotdisturb.service', 'com.apple.donotdisturb.availability.service',
                 'com.apple.donotdisturb.appconfiguration.service', 'com.apple.donotdisturb.service.non-launching'):
        assert job['MachServices'].get(name), name
    program = job.get('Program') or job['ProgramArguments'][0]
    assert (Path(sysimage) / 'rootfs' / program.lstrip('/')).is_file(), program
    assert job['LaunchEvents']['com.apple.alarm']
    job['StandardErrorPath'] = '/dev/console'
    job['StandardOutPath'] = '/dev/console'
    destination = Path(root) / 'LaunchDaemons' / source.name
    destination.parent.mkdir(parents=True, exist_ok=True)
    destination.write_bytes(plistlib.dumps(job, fmt=plistlib.FMT_BINARY))
    destination.chmod(0o644)
    return destination


if __name__ == '__main__':
    stage(*sys.argv[1:])
