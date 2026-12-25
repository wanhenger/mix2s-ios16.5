"""Stage the native wallpaper gallery's dependencies for on-demand launch."""
from pathlib import Path
import plistlib
import sys

LABELS = ('com.apple.duetexpertd', 'com.apple.coreduetd', 'com.apple.mobileassetd')
TRIGGERS = ('RunAtLoad', 'KeepAlive', 'StartInterval', 'StartCalendarInterval',
            'WatchPaths', 'QueueDirectories', 'StartOnMount', 'LaunchEvents')

def stage(sysimage, root):
    source = Path(sysimage)/'rootfs'
    jobs = []
    for label in LABELS:
        job = plistlib.loads((source/'System/Library/LaunchDaemons'/(label+'.plist')).read_bytes())
        assert job['Label'] == label and job.get('MachServices') and not job.get('Disabled')
        program = job.get('Program') or job['ProgramArguments'][0]
        assert (source/program.lstrip('/')).is_file(), program
        for key in TRIGGERS:
            job.pop(key, None)
        job['StandardErrorPath'] = job['StandardOutPath'] = '/dev/console'
        jobs.append((label+'.plist', plistlib.dumps(job,fmt=plistlib.FMT_BINARY)))
    destination=Path(root)/'LaunchDaemons'
    destination.mkdir(parents=True,exist_ok=True)
    for name,data in jobs:
        (destination/name).write_bytes(data)
        (destination/name).chmod(0o644)

if __name__ == '__main__':
    stage(*sys.argv[1:])
