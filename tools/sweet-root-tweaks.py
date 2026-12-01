#!/usr/bin/env python3
"""Apply the SWEET bring-up changes to an iOS root made by tools/mkiosroot.sh.

  sudo sweet-root-tweaks.py MOUNTED_ROOT

MOUNTED_ROOT is the HFS+ image mounted read-write (Linux: run
`fsck.hfsplus -fy` on the image, then `mount -t hfsplus -o loop,force`).
Run as root (it writes root/mobile owned files). Idempotent. This is what
turned the plain mkiosroot.sh output into the images that reach the home
screen (image versions v8-v14 in NOTES.md):

  launchd.plist   _PanicOnCrash -> _PanicOnCrasX (a crashing daemon must not
                  panic the system); CommCenter jobs removed (no baseband: it
                  crash-loops and Setup blocks on its CoreTelephony XPC)
  containers      /private/var/containers/{Bundle,Data/System,Shared/SystemGroup,Temp}
                  (on iOS they live on the data volume)
  migration       LastSystemVersion so DataMigration does not run for an hour
                  on every boot
  audio           VirtualAudio HAL plug-in disabled (mediaserverd crash);
                  BTAudioHALPlugin disabled (no Bluetooth: mediaserverd retried
                  the lookup of com.apple.BTAudioHALPlugin.xpc in a loop, ~0.8
                  CPUs with launchd)
  MediaToolbox    StartRecorderServer=false (camera filter prewarm calls a
                  NULL OpenGL function without a GPU -> mediaserverd crash loop)
  SpringBoard     BKNoWatchdogs (one slow CPU path, no scene-create watchdog
                  kills), no cloud-configuration UI
  Setup           skipped: SetupDone, SetupFinishedAllSteps, SetupVersion 11,
                  mini-buddy flags off
  activation      mobileactivationd data ark seeded; the actual Activated state
                  comes from its Hactivation branch, selected by the /chosen
                  security-status properties in tools/mkadt.py
  network         configd's preferences.plist gets a Wi-Fi service for en0 (only
                  when it has no network services): configd writes its default at
                  its start, before en0 exists (wland makes it ~30 s later), so
                  without this it never runs DHCP on Wi-Fi (NOTES.md, 2026-11-30)

  stockapps       the 32 removable stock apps (Calculator, Clock, Notes, Weather, ...) from
                  /private/var/staged_system_apps into /Applications (root:wheel), their
                  stubs in /System/Library/AppPlaceholders and LaunchServices' database set
                  aside in /private/var/local/stock-apps (same layout as
                  tools/sweet-stock-apps.sh, whose `undo` works on it): lsd rebuilds the
                  database at the first boot. On the phone the same steps + a reboot worked
                  (2026-11-30); offline like this it is untested - if the apps are missing after
                  the first boot, run tools/sweet-stock-apps.sh install once.

  speaker         (only when SweetAudio.driver is in System/Library/Audio/Plug-Ins/HAL - metal-install.sh with
                  WIFI_PKG puts it there) VirtualAudio.plugin back from HAL.disabled: it builds iOS's speaker route on
                  the plug-in's devices, and crashed mediaserverd only with no audio device at all (branch audio,
                  2026-12-01: sound from adspd's boot job)

  haptics         (only with SweetAudio.driver too) MobileGestalt's cache says the phone has a Taptic Engine
                  (tools/sweet-gestalt.py's answers, written into the image's com.apple.MobileGestalt.plist; the
                  original kept beside it as .sweet-orig): iOS then plays its haptics on the plug-in's Actuator,
                  adspd drives the motor (branch audio, step 5, 2026-12-01). MobileGestalt writes that cache at the
                  first boot: an image that never booted has none, then run sweet-gestalt.py haptics once + reboot.

  sudo sweet-root-tweaks.py --only network|stockapps|speaker|haptics MOUNTED_ROOT   just that step (metal-install.sh)
"""
import glob, os, plistlib, shutil, sys, uuid

BUILD, VERSION = '20H392', '16.7.16'
MOBILE = 501


def load(path):
    with open(path, 'rb') as f:
        return plistlib.load(f)


def save(path, data, uid, gid, mode, fmt=plistlib.FMT_BINARY):
    with open(path, 'wb') as f:
        plistlib.dump(data, f, fmt=fmt)
    os.chown(path, uid, gid)
    os.chmod(path, mode)


def merge_pref(root, name, values):
    """Merge keys into /var/mobile/Library/Preferences/NAME.plist (mobile, 0600)."""
    path = os.path.join(root, 'private/var/mobile/Library/Preferences', name + '.plist')
    data = load(path) if os.path.exists(path) else {}
    data.update(values)
    save(path, data, MOBILE, MOBILE, 0o600)
    print('pref', name, sorted(values))


def launchd(root):
    path = os.path.join(root, 'System/Library/xpc/launchd.plist')
    st = os.stat(path)
    plist = load(path)
    jobs = plist['LaunchDaemons']
    renamed = 0
    for job in jobs.values():
        if '_PanicOnCrash' in job:
            job['_PanicOnCrasX'] = job.pop('_PanicOnCrash')
            renamed += 1
    removed = [k for k, j in jobs.items() if j.get('Label') == 'com.apple.CommCenter']
    for k in removed:
        del jobs[k]
    save(path, plist, st.st_uid, st.st_gid, st.st_mode & 0o7777)
    print(f'launchd.plist: {renamed} _PanicOnCrash renamed, {len(removed)} CommCenter jobs removed')


def containers(root):
    base = os.path.join(root, 'private/var/containers')
    for sub, uid in (('Bundle', 33), ('Data/System', 0), ('Shared/SystemGroup', 0), ('Temp', 0)):
        d = os.path.join(base, sub)
        if not os.path.isdir(d):
            os.makedirs(d)
            os.chown(d, uid, uid)
            os.chmod(d, 0o755)
            print('mkdir', d)


def find_container(root, kind, identifier):
    for meta in glob.glob(os.path.join(root, 'private/var/containers', kind, '*',
                                       '.com.apple.mobile_container_manager.metadata.plist')):
        if load(meta).get('MCMMetadataIdentifier') == identifier:
            return os.path.dirname(meta)
    return None


def activation(root):
    c = find_container(root, 'Data/System', 'com.apple.mobileactivationd')
    if c is None:
        print('warning: no mobileactivationd system container in the image; skipped data ark')
        return
    d = os.path.join(c, 'Library/internal')
    os.makedirs(d, exist_ok=True)
    os.chown(d, MOBILE, MOBILE)
    os.chmod(d, 0o755)
    save(os.path.join(d, 'data_ark.plist'), {
        '-ActivationState': 'Activated', '-BrickState': False,
        '-BuildVersion': BUILD, '-ProductVersion': VERSION,
        '-DataMigrationCompleted': True, '-PreSydroDataMigrationCompleted': True,
    }, MOBILE, MOBILE, 0o600)
    print('data ark', d)


def audio(root):
    src = os.path.join(root, 'Library/Audio/Plug-Ins/HAL/VirtualAudio.plugin')
    dst_dir = os.path.join(root, 'Library/Audio/Plug-Ins/HAL.disabled')
    if os.path.exists(src):
        os.makedirs(dst_dir, exist_ok=True)
        shutil.move(src, dst_dir)
        print('VirtualAudio.plugin disabled')
    src = os.path.join(root, 'System/Library/Audio/Plug-Ins/HAL/BTAudioHALPlugin.driver')
    dst_dir = os.path.join(root, 'System/Library/Audio/Plug-Ins/HAL.disabled')
    if os.path.exists(src):
        os.makedirs(dst_dir, exist_ok=True)
        shutil.move(src, dst_dir)
        print('BTAudioHALPlugin.driver disabled')
    for conf in glob.glob(os.path.join(root, 'System/Library/Frameworks/MediaToolbox.framework/*/SubServerConfiguration.plist')):
        st = os.stat(conf)
        data = load(conf)
        data['StartRecorderServer'] = False
        save(conf, data, st.st_uid, st.st_gid, st.st_mode & 0o7777, plistlib.FMT_XML)
        print('StartRecorderServer off', os.path.relpath(conf, root))


def speaker(root):
    if not os.path.isdir(os.path.join(root, 'System/Library/Audio/Plug-Ins/HAL/SweetAudio.driver')):
        print('speaker: no SweetAudio.driver - VirtualAudio stays off')
        return
    on = os.path.join(root, 'Library/Audio/Plug-Ins/HAL/VirtualAudio.plugin')
    off = os.path.join(root, 'Library/Audio/Plug-Ins/HAL.disabled/VirtualAudio.plugin')
    if os.path.isdir(on):
        print('speaker: VirtualAudio.plugin already on')
    elif os.path.isdir(off):
        os.makedirs(os.path.dirname(on), exist_ok=True)
        shutil.move(off, on)
        print('speaker: VirtualAudio.plugin back on')
    else:
        print('speaker: VirtualAudio.plugin NOT FOUND')


def haptics(root):
    if not os.path.isdir(os.path.join(root, 'System/Library/Audio/Plug-Ins/HAL/SweetAudio.driver')):
        print('haptics: no SweetAudio.driver - MobileGestalt left alone')
        return
    import importlib.util
    spec = importlib.util.spec_from_file_location('sweet_gestalt', os.path.join(os.path.dirname(
        os.path.abspath(__file__)), 'sweet-gestalt.py'))
    g = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(g)
    path = os.path.join(root, g.CACHE.lstrip('/'))
    if not os.path.exists(path):
        print('haptics: no MobileGestalt cache in this image (never booted) - after the first boot run '
              'tools/sweet-gestalt.py haptics and reboot')
        return
    data = load(path)
    extra = data.setdefault('CacheExtra', {})
    want = {g.mgkey(k): v for k, v in g.HAPTICS.items()}
    if all(extra.get(k) == v for k, v in want.items()):
        print('haptics: MobileGestalt already says Taptic Engine')
        return
    if not os.path.exists(path + '.sweet-orig'):
        shutil.copy2(path, path + '.sweet-orig')
        st = os.stat(path)
        os.chown(path + '.sweet-orig', st.st_uid, st.st_gid)
    extra.update(want)
    st = os.stat(path)
    save(path, data, st.st_uid, st.st_gid, st.st_mode & 0o7777)
    print('haptics: MobileGestalt says Taptic Engine (%d answers set)' % len(want))


def network(root):
    """A Wi-Fi service for en0 in configd's preferences, as configd itself writes it when en0 exists at its start
    (copied from the phone, 2026-11-30); its System/__VERSION__ keys are kept."""
    d = os.path.join(root, 'private/var/preferences/SystemConfiguration')
    path = os.path.join(d, 'preferences.plist')
    data = load(path) if os.path.exists(path) else {}
    if data.get('NetworkServices'):
        print('network: preferences.plist already has', len(data['NetworkServices']), 'service(s), left alone')
        return
    svc, nset = str(uuid.uuid4()).upper(), str(uuid.uuid4()).upper()
    data.update({
        'CurrentSet': '/Sets/' + nset,
        'Model': 'D22AP',
        'NetworkServices': {svc: {
            'DNS': {},
            'IPv4': {'ConfigMethod': 'DHCP'},
            'IPv6': {'ConfigMethod': 'Automatic'},
            'Interface': {'DeviceName': 'en0', 'Hardware': 'AirPort', 'Type': 'Ethernet', 'UserDefinedName': 'Wi-Fi'},
            'Proxies': {'ExceptionsList': ['*.local', '169.254/16'], 'FTPPassive': 1},
            'UserDefinedName': 'Wi-Fi',
        }},
        'Sets': {nset: {
            'Network': {
                'Global': {'IPv4': {'ServiceOrder': [svc]}},
                'Interface': {'en0': {'AirPort': {'JoinMode': 'Automatic'}}},
                'Service': {svc: {'__LINK__': '/NetworkServices/' + svc}},
            },
            'UserDefinedName': 'Automatic',
        }},
    })
    data.setdefault('__VERSION__', 20191120)
    if not os.path.isdir(d):
        os.makedirs(d, 0o755)
    save(path, data, 0, 0, 0o644)
    print('network: Wi-Fi service', svc, 'on en0 (DHCP) in preferences.plist')


def _chown_tree(path, uid, gid):
    os.lchown(path, uid, gid)
    for d, dirs, files in os.walk(path):
        for n in dirs + files:
            os.lchown(os.path.join(d, n), uid, gid)


def stockapps(root):
    staged = os.path.join(root, 'private/var/staged_system_apps')
    apps = os.path.join(root, 'Applications')
    holders = os.path.join(root, 'System/Library/AppPlaceholders')
    keep = os.path.join(root, 'private/var/local/stock-apps')
    os.makedirs(os.path.join(keep, 'placeholders'), exist_ok=True)
    os.makedirs(os.path.join(keep, 'lsdb'), exist_ok=True)
    moved = []
    for name in sorted(os.listdir(staged)) if os.path.isdir(staged) else []:
        if not name.endswith('.app') or os.path.exists(os.path.join(apps, name)):
            continue
        shutil.move(os.path.join(staged, name), os.path.join(apps, name))
        _chown_tree(os.path.join(apps, name), 0, 0)
        moved.append(name)
    if moved:
        with open(os.path.join(keep, 'moved.txt'), 'a') as f:
            f.writelines(n + '\n' for n in moved)
    done = []
    listed = os.path.join(keep, 'moved.txt')
    for name in (open(listed).read().split() if os.path.exists(listed) else []):
        src = os.path.join(holders, name)
        if os.path.isdir(src) and not os.path.exists(os.path.join(keep, 'placeholders', name)):
            shutil.move(src, os.path.join(keep, 'placeholders', name))
            done.append(name)
    if done:
        with open(os.path.join(keep, 'placeholders.txt'), 'a') as f:
            f.writelines(n + '\n' for n in done)
    dbs = sorted(glob.glob(os.path.join(root, 'private/var/mobile/Containers/Data/InternalDaemon/*/Library/Caches/'
                                        '*com.apple.LaunchServices*.csstore')))
    if dbs:
        lst = os.path.join(keep, 'lsdb.txt')
        n0 = len(open(lst).read().splitlines()) if os.path.exists(lst) else 0
        with open(lst, 'a') as f:
            for i, db in enumerate(dbs, n0 + 1):
                shutil.move(db, os.path.join(keep, 'lsdb', '%d.csstore' % i))
                f.write('%d /%s\n' % (i, os.path.relpath(db, root)))
    print('stockapps: %d apps -> /Applications, %d placeholders and %d database file(s) set aside'
          % (len(moved), len(done), len(dbs)))


def main():
    args = sys.argv[1:]
    only = None
    if len(args) == 3 and args[0] == '--only':
        only, args = args[1], args[2:]
    if len(args) != 1 or not os.path.isdir(os.path.join(args[0], 'System/Library/xpc')) or only not in (None, 'network', 'stockapps', 'speaker', 'haptics'):
        sys.exit(__doc__)
    root = args[0]
    if only:
        {'network': network, 'stockapps': stockapps, 'speaker': speaker, 'haptics': haptics}[only](root)
        return
    launchd(root)
    containers(root)
    activation(root)
    audio(root)
    speaker(root)
    haptics(root)
    network(root)
    stockapps(root)
    merge_pref(root, 'com.apple.migration', {
        'LastSystemVersion': BUILD,
        'DMUserDataDisposition': {'SyntheticDidUpgrade': False, 'buildVersion': BUILD}})
    merge_pref(root, 'com.apple.springboard', {
        'BKNoWatchdogs': True,
        'FBLaunchWatchdogExceptions': {'com.apple.purplebuddy': 100.0},
        'MCForceShowCloudConfigurationUI': False})
    merge_pref(root, 'com.apple.purplebuddy', {
        'SetupDone': True, 'SetupFinishedAllSteps': True, 'SetupVersion': 11,
        'daemonizeNeedsToRun': False})
    merge_pref(root, 'com.apple.purplebuddy.notbackedup', {
        k: False for k in ('ShouldRunDiagnosticsMiniBuddy', 'ShouldRunHSA2MiniBuddy',
                           'ShouldRunKeychainSyncMiniBuddy', 'ShouldRunMesaMiniBuddy',
                           'ShouldRunPaymentMiniBuddy', 'ShouldRunStandardMiniBuddy',
                           'SilentICDPUpgrade')})
    merge_pref(root, 'com.apple.managedconfiguration.notbackedup', {
        'LockdownActivationIndicatesCloudConfigurationAvailable': False})


if __name__ == '__main__':
    main()
