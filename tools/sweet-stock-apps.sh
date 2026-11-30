#!/bin/sh
# Put iOS's removable stock apps (Calculator, Clock, Notes, Weather, Maps, ... - 32 of them) on the home screen.
#
#   tools/sweet-stock-apps.sh show      what is where (reads only)
#   tools/sweet-stock-apps.sh install   move them from /private/var/staged_system_apps to /Applications, set aside
#                                       LaunchServices' app database, restart lsd and rebuild the database with
#                                       Apple's LaunchServices migrator (runmigrator, from the wifi workflow)
#   tools/sweet-stock-apps.sh undo      move the apps back and restore the old database
#   HOST=root@192.168.7.2 (default)
#
# Why: iOS ships them parked in staged_system_apps; the first-boot data migration installs them through installd.
# This image skips that migration (sweet-root-tweaks.py: it ran for an hour on every boot), and on ios-flame installd
# could not install them anyway (clonefile on HFS+, extension points, code signature checks). What worked there:
# the apps in /Applications (root:wheel) like the built-in ones, the LaunchServices database deleted and rebuilt by
# running 00LaunchServicesMigrator by hand (lsd alone waits for "seeding" forever). Reboot afterwards.
# Nothing is deleted: the moved apps are listed in /var/local/stock-apps/moved.txt, the old database files are
# kept in /var/local/stock-apps/lsdb (paths in lsdb.txt), the placeholders in /var/local/stock-apps/placeholders.
# Observed on miami (os_log, 2026-11-30): lsd rebuilds the database in ~20 s, but registers each of these apps from
# its stub in /System/Library/AppPlaceholders (LSBundleClassSystemPlaceholder, "incomplete") - ios-flame removed the
# placeholders too - and runmigrator never returns after its last step (ManagedConfiguration ... complete), so it is
# stopped once the new database file has stopped growing.
set -eu
HOST=${HOST:-root@192.168.7.2}
cmd=${1:-show}

case $cmd in
show)
	ssh "$HOST" 'sh -s' <<'PHONE'
echo "staged: $(ls /private/var/staged_system_apps 2>/dev/null | wc -l) apps in /private/var/staged_system_apps"
echo "placeholders: $(ls /System/Library/AppPlaceholders 2>/dev/null | wc -l) in /System/Library/AppPlaceholders"
echo "/Applications: $(ls /Applications | wc -l) entries"
[ -f /var/local/stock-apps/moved.txt ] && echo "moved earlier by this tool: $(wc -l < /var/local/stock-apps/moved.txt)"
echo "LaunchServices databases:"
find /private/var -name 'com.apple.LaunchServices*.csstore' 2>/dev/null | while read -r f; do ls -l "$f"; done
echo "migrators:"; ls /System/Library/DataClassMigrators | grep -i launch
[ -x /private/var/local/bin/runmigrator ] && echo "runmigrator: installed" || echo "runmigrator: MISSING (scp it from the wifi-userland artifact)"
PHONE
	;;
install)
	ssh "$HOST" 'sh -s' <<'PHONE'
set -e
B=/var/local/stock-apps
M=/System/Library/DataClassMigrators/00LaunchServicesMigrator.migrator
[ -x /private/var/local/bin/runmigrator ] || { echo "runmigrator missing in /private/var/local/bin"; exit 1; }
[ -d "$M" ] || { echo "no $M"; ls /System/Library/DataClassMigrators; exit 1; }
mkdir -p "$B/lsdb"
n=0
for a in /private/var/staged_system_apps/*.app; do
	[ -d "$a" ] || continue
	name=${a##*/}
	if [ -e "/Applications/$name" ]; then echo "skip $name (already in /Applications)"; continue; fi
	mv "$a" "/Applications/$name"
	chown -R 0:0 "/Applications/$name"
	echo "$name" >> "$B/moved.txt"
	n=$((n + 1))
done
echo "moved $n apps to /Applications"
mkdir -p "$B/placeholders"
k=0
while read -r name; do
	if [ -d "/System/Library/AppPlaceholders/$name" ]; then
		mv "/System/Library/AppPlaceholders/$name" "$B/placeholders/$name"
		echo "$name" >> "$B/placeholders.txt"
		k=$((k + 1))
	fi
done < "$B/moved.txt"
echo "set aside $k placeholders from /System/Library/AppPlaceholders"
i=0
find /private/var -name 'com.apple.LaunchServices*.csstore' 2>/dev/null | while read -r f; do
	i=$((i + 1))
	echo "$i $f" >> "$B/lsdb.txt"
	mv "$f" "$B/lsdb/$i.csstore"
	echo "set aside $f"
done
for p in $(ps -A -o pid,comm | grep '/lsd$' | cut -c1-6); do kill "$p" && echo "lsd ($p) restarted"; done
sleep 3
echo "== LaunchServices migrator (the screen does not respond until the database is back)"
OS_ACTIVITY_DT_MODE=YES /private/var/local/bin/runmigrator "$M" > "$B/migrator.log" 2>&1 &
mpid=$!
last=-1; same=0; t=0
while [ $t -lt 600 ]; do
	sleep 5; t=$((t + 5))
	kill -0 "$mpid" 2>/dev/null || { echo "runmigrator finished by itself after ${t} s"; break; }
	db=$(find /private/var -name 'com.apple.LaunchServices*.csstore' 2>/dev/null | head -1)
	size=$([ -n "$db" ] && wc -c < "$db" | tr -d ' ' || echo -1)
	if [ "$size" -gt 0 ] && [ "$size" = "$last" ]; then same=$((same + 5)); else same=0; fi
	last=$size
	echo "  ${t} s: database ${size} bytes"
	if [ $same -ge 20 ]; then
		kill "$mpid" 2>/dev/null && echo "database stable for 20 s: runmigrator stopped (it does not return by itself here)"
		break
	fi
done
tail -5 "$B/migrator.log"
echo "== now: $(find /private/var -name 'com.apple.LaunchServices*.csstore' 2>/dev/null | wc -l) database file(s)"
echo "Wait ~30 s (disk), then reboot the phone."
PHONE
	;;
undo)
	ssh "$HOST" 'sh -s' <<'PHONE'
set -e
B=/var/local/stock-apps
[ -f "$B/moved.txt" ] || { echo "nothing to undo"; exit 0; }
while read -r name; do
	[ -d "/Applications/$name" ] && mv "/Applications/$name" "/private/var/staged_system_apps/$name" && echo "back: $name"
done < "$B/moved.txt"
if [ -f "$B/placeholders.txt" ]; then
	while read -r name; do
		mv "$B/placeholders/$name" "/System/Library/AppPlaceholders/$name" && echo "placeholder back: $name"
	done < "$B/placeholders.txt"
fi
if [ -f "$B/lsdb.txt" ]; then
	find /private/var -name 'com.apple.LaunchServices*.csstore' 2>/dev/null | while read -r f; do rm -f "$f"; done
	while read -r i f; do mv "$B/lsdb/$i.csstore" "$f" && echo "restored $f"; done < "$B/lsdb.txt"
fi
mv "$B" "$B.undone.$(date +%s)"
echo "Wait ~30 s, then reboot the phone."
PHONE
	;;
*)
	sed -n '2,17p' "$0"; exit 2 ;;
esac
