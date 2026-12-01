#!/usr/bin/env python3
"""MobileGestalt answers on the phone, from the VM over SSH: show them, or set the haptics ones (branch audio, step 5).

  tools/sweet-gestalt.py show                 the haptics answers in the phone's MobileGestalt cache
  tools/sweet-gestalt.py haptics              say "this phone has a Taptic Engine" (keys below), then reboot
  tools/sweet-gestalt.py undo                 put back the cache as it was before the first `haptics`

iOS asks MobileGestalt whether the phone has haptics; with "no" it never plays on the audio plug-in's "Actuator"
(ios-topaz: only with closed-loop haptics) and Settings has no Keyboard Feedback > Haptic. MobileGestalt keeps its
answers in a cache, com.apple.MobileGestalt.plist (NOTES.md, 0059), whose dict CacheExtra holds them under hashed
names: base64(md5("MGCopyAnswer" + name))[:22] (theapplewiki.com "List of MobileGestalt keys"). An answer found
there is used as it is, which is how this sets them.

The phone's original cache is kept twice before the first change: on the phone as ...MobileGestalt.plist.sweet-orig
and on the VM in ~/fw/backup/. The file is written back in place (owner and mode stay). HOST=root@192.168.7.2.
"""
import base64
import hashlib
import os
import plistlib
import subprocess
import sys
import tempfile

HOST = os.environ.get('HOST', 'root@192.168.7.2')
CACHE = ('/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/'
         'Library/Caches/com.apple.MobileGestalt.plist')
ORIG = CACHE + '.sweet-orig'
LOCAL_BACKUP = os.path.expanduser('~/fw/backup/MobileGestalt-orig.plist')

HAPTICS = {
    'DeviceSupportsHaptics': True,              # "has a Taptic Engine"
    'haptics': True,                            # the same, as a device capability
    'DeviceSupportsClosedLoopHaptics': True,
    'DeviceSupports3rdPartyHaptics': True,      # CoreHaptics for apps
    'VibratorCapability': True,
}
SHOW = list(HAPTICS) + ['ActuatorResonantFrequency', 'DeviceAlwaysPrewarmActuator', 'HapticsPowerControlFeatures']


def mgkey(name):
    return base64.b64encode(hashlib.md5(b'MGCopyAnswer' + name.encode()).digest()).decode()[:22]


def ssh(cmd, **kw):
    return subprocess.run(['ssh', HOST, cmd], check=True, **kw)


def fetch(path=CACHE):
    with tempfile.NamedTemporaryFile(suffix='.plist', delete=False) as t:
        local = t.name
    subprocess.run(['scp', '-O', '-q', f'{HOST}:{path}', local], check=True)
    data = open(local, 'rb').read()
    os.unlink(local)
    return data


def push(data):
    ssh(f"cat > '{CACHE}'", input=data)  # no sync on the phone: on disk within ~30 s


def show(pl):
    extra = pl.get('CacheExtra', {})
    print(f"cache: build {pl.get('CacheVersion', '?')}, {len(extra)} answers in CacheExtra")
    for name in SHOW:
        k = mgkey(name)
        print(f"  {name:34} {k}  {extra[k]!r}" if k in extra else f"  {name:34} {k}  (not in the cache)")


def main():
    cmd = sys.argv[1] if len(sys.argv) > 1 else ''
    if cmd == 'show':
        show(plistlib.loads(fetch()))
    elif cmd == 'haptics':
        data = fetch()
        pl = plistlib.loads(data)
        if subprocess.run(['ssh', HOST, f"test -f '{ORIG}'"]).returncode != 0:
            ssh(f"cp -p '{CACHE}' '{ORIG}'")
            print(f'phone: original kept as {ORIG}')
        if not os.path.exists(LOCAL_BACKUP):
            os.makedirs(os.path.dirname(LOCAL_BACKUP), exist_ok=True)
            open(LOCAL_BACKUP, 'wb').write(data)
            print(f'VM: original kept as {LOCAL_BACKUP}')
        extra = pl.setdefault('CacheExtra', {})
        for name, v in HAPTICS.items():
            extra[mgkey(name)] = v
        push(plistlib.dumps(pl, fmt=plistlib.FMT_BINARY))
        show(plistlib.loads(fetch()))
        print('Set. Wait 30 s, then reboot the phone.')
    elif cmd == 'undo':
        if subprocess.run(['ssh', HOST, f"test -f '{ORIG}'"]).returncode == 0:
            ssh(f"cat '{ORIG}' > '{CACHE}'")
        elif os.path.exists(LOCAL_BACKUP):
            push(open(LOCAL_BACKUP, 'rb').read())
        else:
            sys.exit('no backup found (phone or VM)')
        show(plistlib.loads(fetch()))
        print('Original back. Wait 30 s, then reboot the phone.')
    else:
        print(__doc__.split('\n\n')[0] + '\n' + __doc__.split('\n\n')[1])
        sys.exit(2)


if __name__ == '__main__':
    main()
