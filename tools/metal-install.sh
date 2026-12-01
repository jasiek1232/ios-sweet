#!/bin/bash
# Put the Turnip smoke test (vktest) on the phone's iOS root and make it run by itself.
#
#   sudo tools/metal-install.sh OLD.img metal-userland.tar.gz OUT.simg
#
# OLD.img  the image that is on the phone's userdata partition right now (never modified here)
# the tar  the "metal-userland" artifact of the GitHub workflow "metal"
# OUT.simg a sparse image (or - for none; use - : this bootloader refuses userdata writes, flash the whole NEW via adb) with only the changed blocks: fastboot flash userdata OUT.simg
#
# It works on a copy of OLD (16 GiB sparse: check `df -h` first), mounted read-write the way
# tools/sweet-root-tweaks.py wants it, and adds
#   /private/var/local/bin/vktest, /private/var/local/lib/libvulkan_freedreno.dylib
#   (+ m2vtest in /private/var/local/metal2/, SweetMetal2.bundle in /System/Library/Extensions (used with boot-arg
#   sweetmtl=2), /private/var/local/{mtl2.log,mtl2-clients,m2v-cache})
#   a launchd job org.sweet.vktest: runs vktest once, 150 s after boot (m2vtest once, 480 s after boot), stdout and stderr on the
#   console, environment TU_DARWIN_SERVICE=SweetGPUService TU_DARWIN_OPEN_TYPE=0x4147 (Turnip's darwin backend
#   otherwise looks for IOAcceleratorES). Boot with sweetgpu=5 or more so that the service exists.
# Afterwards the copy is what the phone holds: keep it as the OLD of the next run.
set -euo pipefail
[[ $# -eq 3 ]] || { sed -n '2,19p' "$0"; exit 2; }
[[ $EUID -eq 0 ]] || { echo "run as root (sudo)" >&2; exit 1; }
here=$(cd "$(dirname "$0")" && pwd)
old=$(realpath "$1") pkg=$(realpath "$2") out=$3
work=${WORK:-$(dirname "$old")}
new=$work/$(basename "${old%.img}")-metal.img
mnt=$work/metal-mnt
[[ ! -e $new ]] || { echo "refusing to overwrite $new (move it away, or use it as OLD)" >&2; exit 1; }
for t in fsck.hfsplus python3 tar; do command -v "$t" >/dev/null || { echo "missing $t" >&2; exit 1; }; done

stage=$(mktemp -d)
cleanup() { mountpoint -q "$mnt" 2>/dev/null && umount "$mnt" || true; rm -rf "$stage"; }
trap cleanup EXIT
tar -xzf "$pkg" -C "$stage"
for f in vktest libvulkan_freedreno.dylib; do [[ -s $stage/$f ]] || { echo "$pkg has no $f" >&2; exit 1; }; done

echo "== copy $old -> $new"
cp --sparse=always "$old" "$new"
fsck.hfsplus -fy "$new" || true
mkdir -p "$mnt"
mount -t hfsplus -o loop,force "$new" "$mnt"
[[ -d $mnt/System/Library/xpc ]] || { echo "not an iOS root: $mnt" >&2; exit 1; }

echo "== files"
install -d -o 0 -g 0 -m 755 "$mnt/private/var/local" "$mnt/private/var/local/bin" "$mnt/private/var/local/lib"
install -o 0 -g 0 -m 755 "$stage/vktest" "$mnt/private/var/local/bin/vktest"
install -o 0 -g 0 -m 755 "$stage/libvulkan_freedreno.dylib" "$mnt/private/var/local/lib/libvulkan_freedreno.dylib"
if [[ -d $stage/SweetMetal2.bundle ]]; then
	install -d -o 0 -g 0 -m 755 "$mnt/private/var/local/metal2"
	rm -rf "$mnt/private/var/local/metal2/SweetMetal2.bundle"
	cp -a "$stage/SweetMetal2.bundle" "$mnt/private/var/local/metal2/"
	[[ ! -s $stage/m2vtest ]] || install -o 0 -g 0 -m 755 "$stage/m2vtest" "$mnt/private/var/local/metal2/m2vtest"
	chown -R 0:0 "$mnt/private/var/local/metal2"
	# Metal for backboardd (boot with sweetmtl=2 and a kernel with patches 0096/0097): Metal.framework loads the plugin
	# named by the accelerator's MetalPluginName from /System/Library/Extensions; SweetMetal2 reads these files.
	install -d -o 0 -g 0 -m 755 "$mnt/System/Library/Extensions"
	rm -rf "$mnt/System/Library/Extensions/SweetMetal2.bundle"
	cp -a "$stage/SweetMetal2.bundle" "$mnt/System/Library/Extensions/"
	chown -R 0:0 "$mnt/System/Library/Extensions/SweetMetal2.bundle"
	# rm first: with M2V_DIAG it is a link to /dev/console, and install would follow it to the host's /dev/console
	rm -f "$mnt/private/var/local/mtl2.log"
	install -o 0 -g 0 -m 666 /dev/null "$mnt/private/var/local/mtl2.log"
	printf 'SpringBoard\n' > "$mnt/private/var/local/mtl2-clients"
	chown 0:0 "$mnt/private/var/local/mtl2-clients"; chmod 644 "$mnt/private/var/local/mtl2-clients"
	install -d -o 0 -g 0 -m 777 "$mnt/private/var/local/m2v-cache"
	# Each metal2vulkan runtime build keeps its own folder (m2v-cache/[PROC/]v1/BUILD, BUILD = a hash of the runtime's
	# sources), and its startup sweep stats every file of every build: on the polled UFS that was ~45000 wakeups in
	# backboardd over the first ~70 s of every boot. Old builds are never read again (they go only after 30 days
	# unused), so keep the most recently written build per process and remove the others. Same runtime sources =
	# same BUILD, so a rebuild of the same pin keeps its cache.
	shopt -s nullglob
	for layout in "$mnt"/private/var/local/m2v-cache/v1 "$mnt"/private/var/local/m2v-cache/*/v1; do
		[[ -d $layout ]] || continue
		first=1
		while IFS= read -r build; do
			if (( first )); then
				first=0
				echo "m2v-cache: keeping ${layout#"$mnt"}/$build"
				continue
			fi
			echo "m2v-cache: removing old build ${layout#"$mnt"}/$build"
			rm -rf -- "${layout:?}/$build"
		done < <(ls -t "$layout")
	done
	shopt -u nullglob
	# No Bluetooth here (bluetoothd off): mediaserverd's BTAudioHALPlugin retried the lookup of
	# com.apple.BTAudioHALPlugin.xpc in a loop, ~0.5 CPU in mediaserverd + ~0.3-0.7 in launchd at idle (log110-112).
	# Same as sweet-root-tweaks.py's audio step, for images made before it.
	hal="$mnt/System/Library/Audio/Plug-Ins/HAL"
	if [[ -d $hal/BTAudioHALPlugin.driver ]]; then
		mkdir -p "$hal.disabled"
		mv "$hal/BTAudioHALPlugin.driver" "$hal.disabled/"
		echo "BTAudioHALPlugin.driver -> System/Library/Audio/Plug-Ins/HAL.disabled"
	fi
# optional: TU_DEBUG_OPTS=sysmem sudo ./metal-install.sh ...  -> Turnip options + log (/var/local/turnip-<proc>.log) in every Metal client
if [[ -n ${TU_DEBUG_OPTS:-} ]]; then
	printf '%s\n' "$TU_DEBUG_OPTS" > "$mnt/private/var/local/mtl2-tu-debug"; chmod 644 "$mnt/private/var/local/mtl2-tu-debug"
else
	rm -f "$mnt/private/var/local/mtl2-tu-debug"
fi
# optional: M2V_DIAG=1 sudo ./metal-install.sh ...  -> the bridge's own reports on the console (no rebuild): its degrade
# notices (each copy, extra pass or stand-in it adds where Metal pays none, once per kind) and backboardd's telemetry every
# 10 s (per command buffer: render passes, draws, pixels, dispatches and the blits Metal itself asked for). MTL2 lines
# then show up twice on the console (once through the mtl2.log link).
env_line='SWEET_M2V_MESSAGES=/dev/console'
if [[ -n ${M2V_DIAG:-} ]]; then
	rm -f "$mnt/private/var/local/mtl2.log"
	ln -s /dev/console "$mnt/private/var/local/mtl2.log"
	install -o 0 -g 0 -m 644 /dev/null "$mnt/private/var/local/mtl2-telemetry"
	printf '%s\n' "$env_line" > "$mnt/private/var/local/mtl2-env"; chown 0:0 "$mnt/private/var/local/mtl2-env"; chmod 644 "$mnt/private/var/local/mtl2-env"
else
	rm -f "$mnt/private/var/local/mtl2-telemetry"
	# only the file this option writes (one written by hand stays)
	if [[ -f $mnt/private/var/local/mtl2-env && $(cat "$mnt/private/var/local/mtl2-env") == "$env_line" ]]; then
		rm -f "$mnt/private/var/local/mtl2-env"
	fi
fi
fi

# optional: TZ_NAME=Europe/Warsaw sudo ./metal-install.sh ...  -> the system time zone. iOS keeps it as the link
# /private/var/db/timezone/localtime (where /etc/localtime points) to a zoneinfo file; Settings -> Date & Time, which
# normally changes it, hangs on this port. The link keeps the zoneinfo directory it already uses when that one has the
# zone, else the first of /var/db/timezone/zoneinfo and /usr/share/zoneinfo that has it.
if [[ -n ${TZ_NAME:-} ]]; then
	echo "== time zone $TZ_NAME"
	MNT=$mnt TZN=$TZ_NAME python3 - <<'PY'
import os, sys
root, name = os.environ['MNT'], os.environ['TZN']

def inside(path, depth=0):
    """path on the phone -> path here, following links the way the phone would"""
    parts, cur = [p for p in path.split('/') if p], '/'
    for i, part in enumerate(parts):
        nxt = os.path.join(cur, part)
        host = root + nxt
        if os.path.islink(host) and depth < 40:
            t = os.readlink(host)
            t = t if t.startswith('/') else os.path.normpath(os.path.join(cur, t))
            return inside(t + '/' + '/'.join(parts[i + 1:]), depth + 1)
        cur = nxt
    return root + cur

lt = '/private/var/db/timezone/localtime'
cur = os.readlink(root + lt) if os.path.islink(root + lt) else None
print('now:', lt, '->', cur)
dirs = []
if cur and '/zoneinfo/' in cur:
    dirs.append(cur.split('/zoneinfo/')[0] + '/zoneinfo')
dirs += ['/var/db/timezone/zoneinfo', '/usr/share/zoneinfo']
for d in dirs:
    if os.path.isfile(inside(d + '/' + name)):
        target = d + '/' + name
        break
else:
    sys.exit(f'no zoneinfo file for {name} in {dirs}')
os.makedirs(os.path.dirname(root + lt), exist_ok=True)
if os.path.lexists(root + lt):
    os.remove(root + lt)
os.symlink(target, root + lt)
print('set: ', lt, '->', target)
etc = '/private/etc/localtime'
print('     /etc/localtime ->', os.readlink(root + etc) if os.path.islink(root + etc) else '(not a link)')
PY
fi

# optional: SSH_PKG=ssh-userland.tar.gz [SSH_PUBKEY=~/.ssh/id_ed25519.pub] sudo -E ./metal-install.sh ...  -> SSH over the
# USB Ethernet link (artifact of the workflow "ssh"): Dropbear, dash and toybox in /private/var/local/ssh, /bin/sh (stock iOS
# has none; root's shell is /bin/sh), the key in /var/root/.ssh/authorized_keys and a launchd job org.sweet.dropbear on
# port 22. Then from the PC: ssh root@192.168.7.2 (host keys are made on the first connection, which takes a few seconds).
if [[ -n ${SSH_PKG:-} ]]; then
	echo "== ssh"
	sshd=$mnt/private/var/local/ssh
	rm -rf "$sshd"
	install -d -o 0 -g 0 -m 755 "$sshd" "$sshd/bin"
	tar -xzf "$SSH_PKG" -C "$sshd" --no-same-owner
	chown -R 0:0 "$sshd"
	for p in dropbearkey scp dbclient; do ln -sf ../dropbearmulti "$sshd/bin/$p"; done
	ln -sf dash "$sshd/bin/sh"
	if [[ -x $sshd/bin/toybox && -f $sshd/toybox-commands.txt ]]; then
		n=0
		for c in $(cat "$sshd/toybox-commands.txt"); do
			c=${c##*/}
			[[ -n $c && $c != toybox && ! -e $sshd/bin/$c ]] || continue
			ln -s toybox "$sshd/bin/$c"
			n=$((n + 1))
		done
		echo "toybox: $n commands"
	else
		echo "toybox: not in the package (shell built-ins only)"
	fi
	if [[ -e $mnt/bin/sh || -L $mnt/bin/sh ]]; then
		echo "/bin/sh already there: $(ls -l "$mnt/bin/sh" | cut -c1-120)"
	else
		install -d "$mnt/bin"
		ln -s /private/var/local/ssh/bin/dash "$mnt/bin/sh"
		echo "/bin/sh -> /private/var/local/ssh/bin/dash"
	fi
	if [[ -n ${SSH_PUBKEY:-} ]]; then
		install -d -o 0 -g 0 -m 700 "$mnt/private/var/root/.ssh"
		install -o 0 -g 0 -m 600 "$SSH_PUBKEY" "$mnt/private/var/root/.ssh/authorized_keys"
		echo "authorized_keys: $(cut -c1-60 "$SSH_PUBKEY")..."
	else
		echo "no SSH_PUBKEY: only password login (root's password from the image's /etc/master.passwd)"
	fi
	ls -la "$sshd" | head -20
fi

# The 32 removable stock apps (Calculator, Clock, Notes, ...): into /Applications, their AppPlaceholders stubs and
# LaunchServices' database set aside in /private/var/local/stock-apps (sweet-root-tweaks.py stockapps step; lsd
# rebuilds the database at the first boot; tools/sweet-stock-apps.sh undo reverses it). STOCK_APPS=0 skips it.
if [[ ${STOCK_APPS:-1} != 0 ]]; then
	echo "== stock apps"
	python3 "$here/sweet-root-tweaks.py" --only stockapps "$mnt"
fi

# Wi-Fi (branch wifi; kernel 0133/0134 and an ADT made with tools/mkadt.py --wlan):
#   configd's preferences.plist gets a Wi-Fi service for en0 if it has none (always; sweet-root-tweaks.py network step)
#   optional: WIFI_PKG=wifi-userland.tar.gz   (artifact of the workflow "wifi") -> /private/var/local/bin/{wland,netsvc,...}
#             and the boot job org.sweet.wland (wland auto; WLAND_JOB=0 leaves it out)
#   optional: WIFI_FW=DIR   a folder laid out like the phone's /var/local/fw (modem/ with the modem + WLAN firmware and
#             bdwlan_miami_ipa.bin, rmtfs/ with COPIES of this phone's modemst1/2, fsg, fsc as .img, rw/) - your own
#             files, kept out of git (e.g. ~/fw on the VM); copied as is
#   optional: WLAN_CONF=FILE   ssid=/psk= lines -> /private/var/local/wlan.conf (root, 0600): wland's join before wifid has
#             the network (or instead of it)
echo "== wifi"
python3 "$here/sweet-root-tweaks.py" --only network "$mnt"
if [[ -n ${WIFI_PKG:-} ]]; then
	wstage=$(mktemp -d)
	tar -xzf "$WIFI_PKG" -C "$wstage"
	[[ -s $wstage/bin/wland ]] || { echo "$WIFI_PKG has no bin/wland" >&2; exit 1; }
	install -d -o 0 -g 0 -m 755 "$mnt/private/var/local/bin"
	for f in "$wstage"/bin/*; do install -o 0 -g 0 -m 755 "$f" "$mnt/private/var/local/bin/"; echo "wifi: ${f##*/}"; done
	# the speaker (branch audio): the audio server's plug-in from the same artifact
	if [[ -d $wstage/plugins/SweetAudio.driver ]]; then
		hal="$mnt/System/Library/Audio/Plug-Ins/HAL"
		rm -rf "$hal/SweetAudio.driver"
		cp -a "$wstage/plugins/SweetAudio.driver" "$hal/"
		chown -R 0:0 "$hal/SweetAudio.driver"
		chmod 755 "$hal/SweetAudio.driver" "$hal/SweetAudio.driver/SweetAudio"
		chmod 644 "$hal/SweetAudio.driver/Info.plist"
		echo "audio: SweetAudio.driver"
	fi
	rm -rf "$wstage"
fi
# Audio (branch audio): VirtualAudio back on when SweetAudio.driver is there (sweet-root-tweaks.py speaker step),
#   and MobileGestalt's cache says Taptic Engine so iOS plays its haptics for adspd (haptics step)
#   optional: AUDIO_FW=DIR   laid out like the phone's /var/local/fw for audio: adsp/ (the ADSP firmware + .jsn),
#             dsp/ (the dsp partition: adsp/*.so ...), acdb/ (adsp_avs_config.acdb from the vendor partition) - your own
#             files, kept out of git; simplest: scp -O -r root@192.168.7.2:/var/local/fw/{adsp,dsp,acdb} DIR/
#   the boot job org.sweet.adspd (adspd auto) is added when adspd, SweetAudio.driver and AUDIO_FW are all in;
#   ADSPD_JOB=0 leaves it out, ADSPD_ATT=DB sets the amp's level (dB under its loudest, default 6)
echo "== audio"
python3 "$here/sweet-root-tweaks.py" --only speaker "$mnt"
python3 "$here/sweet-root-tweaks.py" --only haptics "$mnt"
if [[ -n ${AUDIO_FW:-} ]]; then
	for d in adsp dsp acdb; do
		[[ -d $AUDIO_FW/$d ]] || { echo "AUDIO_FW=$AUDIO_FW needs adsp/, dsp/ and acdb/" >&2; exit 1; }
	done
	[[ -f $AUDIO_FW/adsp/adsp.mdt && -f $AUDIO_FW/acdb/adsp_avs_config.acdb ]] ||
		{ echo "AUDIO_FW=$AUDIO_FW: no adsp/adsp.mdt or acdb/adsp_avs_config.acdb" >&2; exit 1; }
	install -d -o 0 -g 0 -m 755 "$mnt/private/var/local/fw"
	for d in adsp dsp acdb; do
		rm -rf "$mnt/private/var/local/fw/$d"
		cp -a "$AUDIO_FW/$d" "$mnt/private/var/local/fw/"
	done
	chown -R 0:0 "$mnt/private/var/local/fw"
	echo "audio: firmware adsp $(ls "$mnt/private/var/local/fw/adsp" | wc -l) files, dsp $(find "$mnt/private/var/local/fw/dsp" -type f | wc -l), acdb $(ls "$mnt/private/var/local/fw/acdb" | wc -l)"
fi
export ADSPD_JOB=${ADSPD_JOB-1} ADSPD_ATT=${ADSPD_ATT:-}
if [[ -n ${WIFI_FW:-} ]]; then
	[[ -d $WIFI_FW/modem && -d $WIFI_FW/rmtfs ]] || { echo "WIFI_FW=$WIFI_FW needs modem/ and rmtfs/" >&2; exit 1; }
	install -d -o 0 -g 0 -m 755 "$mnt/private/var/local/fw"
	cp -a "$WIFI_FW"/. "$mnt/private/var/local/fw/"
	install -d -o 0 -g 0 -m 755 "$mnt/private/var/local/fw/rw"
	chown -R 0:0 "$mnt/private/var/local/fw"
	echo "wifi: firmware $(find "$mnt/private/var/local/fw/modem" -type f | wc -l) files, rmtfs: $(ls "$mnt/private/var/local/fw/rmtfs" | tr '\n' ' ')"
fi
if [[ -n ${WLAN_CONF:-} ]]; then
	install -o 0 -g 0 -m 600 "$WLAN_CONF" "$mnt/private/var/local/wlan.conf"
	echo "wifi: wlan.conf for '$(sed -n 's/^ssid=//p' "$WLAN_CONF")'"
fi
export WLAND_JOB=${WLAND_JOB-1}

# launchd jobs to turn off (labels; see tools/sweet-launchd.py list). Default: the ones that hang apps here
# (no modem, Bluetooth, GPS/Wi-Fi or FairPlay hardware). JOBS_OFF= (empty) keeps all of them.
# lskdd and nanotimekitcompaniond (no paired watch): launchd relaunched them ~57 and ~7 times a minute (log106).
JOBS_OFF=${JOBS_OFF-com.apple.voicemail.vmd com.apple.bluetoothd com.apple.locationd com.apple.fairplayd.H2 com.apple.lskdd com.apple.nanotimekitcompaniond}
export JOBS_OFF
echo "== launchd job"
MNT="$mnt" M2V="$mnt/private/var/local/metal2/m2vtest" python3 - "$mnt/System/Library/xpc/launchd.plist" <<'PY'
import os, plistlib, sys
path = sys.argv[1]
st = os.stat(path)
with open(path, 'rb') as f:
    plist = plistlib.load(f)
key = '/System/Library/LaunchDaemons/org.sweet.vktest.plist'
plist['LaunchDaemons'][key] = {
    'Label': 'org.sweet.vktest',
    'ProgramArguments': ['/private/var/local/bin/vktest', '/private/var/local/lib/libvulkan_freedreno.dylib'],
    'EnvironmentVariables': {'TU_DARWIN_SERVICE': 'SweetGPUService', 'TU_DARWIN_OPEN_TYPE': '0x4147'},
    'StartInterval': 150,
    'LaunchOnlyOnce': True,
    'JetsamProperties': {'JetsamMemoryLimit': 2048},
    'RunAtLoad': False,
    'UserName': 'root',
    'StandardOutPath': '/dev/console',
    'StandardErrorPath': '/dev/console',
}
if os.path.exists(os.path.join(os.path.dirname(os.environ['M2V']), 'm2vtest')):
    key2 = '/System/Library/LaunchDaemons/org.sweet.m2vtest.plist'
    plist['LaunchDaemons'][key2] = {
        'Label': 'org.sweet.m2vtest',
        'ProgramArguments': ['/private/var/local/metal2/m2vtest', '/private/var/local/lib/libvulkan_freedreno.dylib',
                             '/private/var/local/m2v-cache'],
        'EnvironmentVariables': {'TU_DARWIN_SERVICE': 'SweetGPUService', 'TU_DARWIN_OPEN_TYPE': '0x4147', 'NMB_LIST': '1'},
        'StartInterval': 480,
        'LaunchOnlyOnce': True,
        'JetsamProperties': {'JetsamMemoryLimit': 3072},
        'RunAtLoad': False,
        'UserName': 'root',
        'StandardOutPath': '/dev/console',
        'StandardErrorPath': '/dev/console',
    }
    print('org.sweet.m2vtest added')
if os.path.exists(os.path.join(os.path.dirname(os.path.dirname(os.environ['M2V'])), 'ssh', 'dropbearmulti')):
    plist['LaunchDaemons']['/System/Library/LaunchDaemons/org.sweet.dropbear.plist'] = {
        'Label': 'org.sweet.dropbear',
        'ProgramArguments': ['/private/var/local/ssh/dropbearmulti', 'dropbear', '-F', '-E', '-R', '-p', '22'],
        'RunAtLoad': True,
        'KeepAlive': True,
        'UserName': 'root',
        'StandardOutPath': '/dev/console',
        'StandardErrorPath': '/dev/console',
    }
    print('org.sweet.dropbear added (ssh root@192.168.7.2)')
# Wi-Fi at boot (same job as tools/sweet-launchd.py wland add): only with wland in the image
wkey = '/System/Library/LaunchDaemons/org.sweet.wland.plist'
if os.environ.get('WLAND_JOB') == '1' and os.path.exists(os.path.join(os.environ['MNT'], 'private/var/local/bin/wland')):
    plist['LaunchDaemons'][wkey] = {
        'Label': 'org.sweet.wland',
        'ProgramArguments': ['/private/var/local/bin/wland', 'auto'],
        'RunAtLoad': True,
        'UserName': 'root',
        'StandardOutPath': '/dev/console',
        'StandardErrorPath': '/dev/console',
    }
    print('org.sweet.wland added (Wi-Fi at boot; log /var/local/wland.log)')
elif os.environ.get('WLAND_JOB') == '0' and plist['LaunchDaemons'].pop(wkey, None) is not None:
    print('org.sweet.wland removed (WLAND_JOB=0)')
# the speaker at boot (same job as tools/sweet-launchd.py adspd add): only with adspd, the plug-in and the firmware
akey = '/System/Library/LaunchDaemons/org.sweet.adspd.plist'
m = os.environ['MNT']
have = all(os.path.exists(os.path.join(m, x)) for x in (
    'private/var/local/bin/adspd', 'System/Library/Audio/Plug-Ins/HAL/SweetAudio.driver',
    'private/var/local/fw/adsp/adsp.mdt', 'private/var/local/fw/acdb/adsp_avs_config.acdb'))
if os.environ.get('ADSPD_JOB') == '1' and have:
    job = {
        'Label': 'org.sweet.adspd',
        'ProgramArguments': ['/private/var/local/bin/adspd', 'auto'],
        'RunAtLoad': True,
        'UserName': 'root',
        'StandardOutPath': '/dev/console',
        'StandardErrorPath': '/dev/console',
    }
    if os.environ.get('ADSPD_ATT'):
        job['EnvironmentVariables'] = {'ADSPD_ATT': str(int(os.environ['ADSPD_ATT']))}
    plist['LaunchDaemons'][akey] = job
    print('org.sweet.adspd added (the speaker at boot; log /var/local/adspd.log)')
elif os.environ.get('ADSPD_JOB') == '1':
    print('org.sweet.adspd: not added (needs adspd, SweetAudio.driver and AUDIO_FW in the image)')
elif os.environ.get('ADSPD_JOB') == '0' and plist['LaunchDaemons'].pop(akey, None) is not None:
    print('org.sweet.adspd removed (ADSPD_JOB=0)')
# JOBS_OFF: Apple daemons that cannot work on this hardware and make their clients wait forever (same marking
# as tools/sweet-launchd.py off, so `sweet-launchd.py on LABEL` undoes it on the phone)
want = os.environ.get('JOBS_OFF', '').split()
found = set()
for section in ('LaunchDaemons', 'LaunchAgents'):
    for job in plist.get(section, {}).values():
        if isinstance(job, dict) and job.get('Label') in want:
            found.add(job['Label'])
            if '_SweetOff' not in job:
                job['_SweetOff'] = {'Disabled': job['Disabled']} if 'Disabled' in job else {}
                job['Disabled'] = True
if want:
    print('jobs off:', ' '.join(sorted(found)) or '-', ('(not found: ' + ' '.join(sorted(set(want) - found)) + ')') if set(want) - found else '')
with open(path, 'wb') as f:
    plistlib.dump(plist, f, fmt=plistlib.FMT_BINARY)
os.chown(path, st.st_uid, st.st_gid)
os.chmod(path, st.st_mode & 0o7777)
print('launchd.plist:', len(plist['LaunchDaemons']), 'jobs, org.sweet.vktest added')
PY

sync
umount "$mnt"
if [[ $out != - ]]; then
	echo "== sparse image"
	python3 "$here/sparsediff.py" "$old" "$new" "$out"
	ls -la "$out"
fi
echo
echo "Flash the whole $new (recovery + adb push to /dev/block/by-name/userdata, then compare sha256sum)."
echo "A diff ($out) is only valid while the phone has NOT booted since its last full flash."
echo "from now on the phone's image is $new (use it as OLD next time)"
