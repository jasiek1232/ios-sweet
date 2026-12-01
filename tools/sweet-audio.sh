#!/bin/sh
# iOS's sound to the phone's speaker (branch audio, step 4): put SweetAudio.driver where the audio server
# (mediaserverd) loads HAL plug-ins, and turn Apple's VirtualAudio.plugin back on, which builds iOS's speaker route
# on top of it. adspd (`adspd auto`, launchd job org.sweet.adspd - tools/sweet-launchd.py adspd add) plays what
# the plug-in sends. Run on the VM; works over SSH.
#
#   tools/sweet-audio.sh show                     where things are on the phone
#   tools/sweet-audio.sh install PKGDIR           PKGDIR = the unpacked wifi-userland artifact (plugins/, bin/)
#   tools/sweet-audio.sh undo                     the plug-in removed, VirtualAudio back in HAL.disabled
#
# VirtualAudio.plugin was taken out of /Library/Audio/Plug-Ins/HAL in image v12 because with no audio device at all
# it crashed mediaserverd in a loop (NOTES.md, "mediaserverd SIGSEGV loop"); the plug-in gives it its devices
# ("Speaker", "Hawking", ...), as on HackiOS / ios-topaz. If mediaserverd crash-loops anyway: `undo` + reboot.
# Files written on the phone reach the disk within about 30 s: wait that long before a hard reboot.
set -e
HOST=${HOST:-root@192.168.7.2}
SYS_HAL=/System/Library/Audio/Plug-Ins/HAL
LIB_HAL=/Library/Audio/Plug-Ins/HAL
LIB_OFF=/Library/Audio/Plug-Ins/HAL.disabled

case "$1" in
show)
	ssh "$HOST" "echo '$SYS_HAL:'; ls $SYS_HAL; echo '$LIB_HAL:'; ls $LIB_HAL 2>/dev/null; \
		echo '$LIB_OFF:'; ls $LIB_OFF 2>/dev/null; echo '/System/Library/Audio/Plug-Ins/HAL.disabled:'; \
		ls /System/Library/Audio/Plug-Ins/HAL.disabled 2>/dev/null; ls -l /private/var/local/bin/adspd 2>/dev/null; \
		ls -l /private/var/run/sweet-audio.sock 2>/dev/null; true"
	;;
install)
	PKG=$2
	[ -f "$PKG/plugins/SweetAudio.driver/SweetAudio" ] || { echo "no $PKG/plugins/SweetAudio.driver/SweetAudio"; exit 1; }
	[ -f "$PKG/bin/adspd" ] || { echo "no $PKG/bin/adspd"; exit 1; }
	scp -O -r "$PKG/plugins/SweetAudio.driver" "$HOST:/private/var/tmp/"
	scp -O "$PKG/bin/adspd" "$HOST:/private/var/local/bin/"
	ssh "$HOST" "set -e; chmod 755 /private/var/local/bin/adspd; \
		rm -rf $SYS_HAL/SweetAudio.driver; mv /private/var/tmp/SweetAudio.driver $SYS_HAL/; \
		chown -R root:wheel $SYS_HAL/SweetAudio.driver; chmod 755 $SYS_HAL/SweetAudio.driver $SYS_HAL/SweetAudio.driver/SweetAudio; \
		chmod 644 $SYS_HAL/SweetAudio.driver/Info.plist; \
		if [ -d $LIB_OFF/VirtualAudio.plugin ] && [ ! -d $LIB_HAL/VirtualAudio.plugin ]; then \
			mkdir -p $LIB_HAL; mv $LIB_OFF/VirtualAudio.plugin $LIB_HAL/; echo 'VirtualAudio.plugin: back on'; \
		elif [ -d $LIB_HAL/VirtualAudio.plugin ]; then echo 'VirtualAudio.plugin: already on'; \
		else echo 'VirtualAudio.plugin: NOT FOUND (neither $LIB_HAL nor $LIB_OFF)'; fi; \
		ls -l $SYS_HAL/SweetAudio.driver"
	echo "Installed. Now: tools/sweet-launchd.py adspd add, wait 30 s, reboot."
	;;
undo)
	ssh "$HOST" "set -e; rm -rf $SYS_HAL/SweetAudio.driver; \
		if [ -d $LIB_HAL/VirtualAudio.plugin ]; then mkdir -p $LIB_OFF; mv $LIB_HAL/VirtualAudio.plugin $LIB_OFF/; fi; \
		echo 'SweetAudio.driver removed, VirtualAudio.plugin off'"
	echo "Also: tools/sweet-launchd.py adspd remove; wait 30 s, reboot."
	;;
*)
	sed -n '2,15p' "$0"
	exit 2
	;;
esac
