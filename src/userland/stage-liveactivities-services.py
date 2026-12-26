#!/usr/bin/env python3
"""Restore ActivityKit's native service used by the iOS 16 lock-screen player."""
from pathlib import Path
import plistlib
import sys

LABEL = 'com.apple.liveactivitiesd'
PROGRAM = '/System/Library/PrivateFrameworks/SessionCore.framework/Support/liveactivitiesd'
SERVICES = ('com.apple.sessionservices', 'com.apple.aps.sessioncore.PushNotifications',
            'com.apple.aps.sessioncore.PushNotifications.dev', 'com.apple.private.alloy.sessionkit-idswake')

def stage(sysimage, root):
    sysimage, root = Path(sysimage), Path(root)
    source = sysimage / 'rootfs/System/Library/LaunchDaemons' / (LABEL + '.plist')
    job = plistlib.loads(source.read_bytes())
    assert job['Label'] == LABEL and job['UserName'] == 'mobile'
    assert not job.get('Disabled')
    program = job.get('Program') or job['ProgramArguments'][0]
    assert program == PROGRAM
    assert (sysimage / 'rootfs' / program.lstrip('/')).is_file(), program
    assert set(job['MachServices']) == set(SERVICES)
    assert all(job['MachServices'][name] is True for name in SERVICES)
    assert job['LaunchEvents']['com.apple.notifyd.matching']['ui-unlocked']['Notification'] == 'com.apple.springboard.lockstate'
    assert job['LaunchEvents']['com.apple.distnoted.matching']['application-installed']
    job['StandardErrorPath'] = '/dev/console'
    job['StandardOutPath'] = '/dev/console'
    destination = root / 'LaunchDaemons' / source.name
    # Validate the UI host before staging either member of this pair.
    ui_source = sysimage / 'rootfs/System/Library/LaunchAngels/com.apple.MediaRemoteUI.plist'
    ui = plistlib.loads(ui_source.read_bytes())
    assert ui['Label'] == 'com.apple.MediaRemoteUI' and ui['UserName'] == 'mobile'
    assert not ui.get('Disabled') and not ui.get('RunAtLoad') and not ui.get('KeepAlive')
    assert ui['ProgramArguments'] == ['/Applications/MediaRemoteUI.app/MediaRemoteUI']
    assert (sysimage / 'rootfs/Applications/MediaRemoteUI.app/MediaRemoteUI').is_file()
    assert ui['MachServices'] == {'com.apple.mediaremoteui.services': {'_ExperimentalNonLaunching': True}}
    assert ui['ProcessType'] == 'App'
    assert ui['_AdditionalProperties']['RunningBoard'] == {'Reported': True, 'Managed': True}
    info = plistlib.loads((sysimage / 'rootfs/Applications/MediaRemoteUI.app/Info.plist').read_bytes())
    assert info['CFBundleIdentifier'] == info['LSLaunchDLabel'] == ui['Label']
    assert info['UIApplicationSceneManifest']['UISceneConfigurations']['ActivitySceneSessionRoleListItem']
    ui['StandardErrorPath'] = '/dev/console'
    ui['StandardOutPath'] = '/dev/console'
    destination.parent.mkdir(parents=True, exist_ok=True)
    destination.write_bytes(plistlib.dumps(job, fmt=plistlib.FMT_BINARY))
    destination.chmod(0o644)
    ui_destination = destination.with_name('com.apple.MediaRemoteUI.plist')
    ui_destination.write_bytes(plistlib.dumps(ui, fmt=plistlib.FMT_BINARY))
    ui_destination.chmod(0o644)
    return destination

if __name__ == '__main__': stage(*sys.argv[1:])
