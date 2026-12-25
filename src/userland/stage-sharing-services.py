#!/usr/bin/env python3
"""Restore the native local clipboard and share-sheet services on demand."""
from pathlib import Path
import plistlib
import sys

LABELS = ('com.apple.pasteboard.pasted', 'com.apple.sharingd')
TRIGGERS = ('RunAtLoad', 'KeepAlive', 'StartInterval', 'StartCalendarInterval',
            'WatchPaths', 'QueueDirectories', 'StartOnMount', 'LaunchEvents')


def stage(sysimage, root):
    sysimage, root = Path(sysimage), Path(root)
    jobs = []
    for label in LABELS:
        source = sysimage / 'rootfs/System/Library/LaunchDaemons' / (label + '.plist')
        job = plistlib.loads(source.read_bytes())
        assert job['Label'] == label and job.get('MachServices') and not job.get('Disabled')
        program = job.get('Program') or job['ProgramArguments'][0]
        assert (sysimage / 'rootfs' / program.lstrip('/')).is_file(), program
        for key in TRIGGERS:
            job.pop(key, None)
        job['StandardErrorPath'] = '/dev/console'
        job['StandardOutPath'] = '/dev/console'
        jobs.append((source.name, plistlib.dumps(job, fmt=plistlib.FMT_BINARY)))
    destination = root / 'LaunchDaemons'
    destination.mkdir(parents=True, exist_ok=True)
    for name, data in jobs:
        (destination / name).write_bytes(data)
        (destination / name).chmod(0o644)
    print('Staged native sharing services on demand: ' + ', '.join(LABELS))


if __name__ == '__main__':
    stage(*sys.argv[1:])
