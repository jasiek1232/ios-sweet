#!/bin/bash
# Read the phone's unified log (os_log: what daemons and apps log for themselves, which never reaches the
# console) over SSH, on Linux.
#
#   tools/sweet-oslog.sh [-h HOST] OUTDIR [REGEX]
#
# 1. copies /private/var/db/uuidtext (format strings; only the first time) and /private/var/db/diagnostics
#    (the .tracev3 logs; every time) from the phone into OUTDIR/archive, which is then a logarchive
# 2. builds mandiant/macos-UnifiedLogs' unifiedlog_iterator once (needs cargo: rustup.rs) in
#    ~/.cache/sweet-oslog
# 3. writes every entry to OUTDIR/oslog.csv and the entries whose process, subsystem, category or message
#    match REGEX (case-insensitive, Python syntax) to OUTDIR/oslog.txt as "time pid process [subsystem:category] message"
#
#   tools/sweet-oslog.sh -h phone ~/oslog 'assetsd|photo'
set -euo pipefail

HOST=root@192.168.7.2
if [[ ${1:-} == -h ]]; then HOST=$2; shift 2; fi
OUT=${1:?usage: sweet-oslog.sh [-h HOST] OUTDIR [REGEX]}
REGEX=${2:-.}
TOOLS=${XDG_CACHE_HOME:-$HOME/.cache}/sweet-oslog
mkdir -p "$OUT/archive"

if [[ ! -d $OUT/archive/dsc ]]; then
	echo "== uuidtext (format strings, once)"
	ssh "$HOST" 'cd /private/var/db/uuidtext && tar cf - .' | tar xf - -C "$OUT/archive"
fi
echo "== diagnostics (the logs)"
rm -rf "$OUT/archive/Persist" "$OUT/archive/Special" "$OUT/archive/Signpost" "$OUT/archive/HighVolume" "$OUT/archive/timesync"
ssh "$HOST" 'cd /private/var/db/diagnostics && tar cf - .' | tar xf - -C "$OUT/archive"
du -sh "$OUT/archive"

ITER=$TOOLS/macos-UnifiedLogs/target/release/unifiedlog_iterator
[[ -x $ITER ]] || ITER=$TOOLS/macos-UnifiedLogs/examples/target/release/unifiedlog_iterator
if [[ ! -x $ITER ]]; then
	echo "== building unifiedlog_iterator (once)"
	command -v cargo >/dev/null || { [[ -f $HOME/.cargo/env ]] && . "$HOME/.cargo/env"; }
	command -v cargo >/dev/null || { echo "need cargo: curl https://sh.rustup.rs -sSf | sh" >&2; exit 1; }
	mkdir -p "$TOOLS"
	[[ -d $TOOLS/macos-UnifiedLogs ]] || git clone -q --depth 1 https://github.com/mandiant/macos-UnifiedLogs "$TOOLS/macos-UnifiedLogs"
	(cd "$TOOLS/macos-UnifiedLogs" && cargo build --release --manifest-path examples/Cargo.toml -p unifiedlog_iterator)
	ITER=$(find "$TOOLS/macos-UnifiedLogs" -path '*release/unifiedlog_iterator' -type f | head -1)
fi

echo "== parsing"
"$ITER" --mode log-archive --input "$OUT/archive" --format csv --output "$OUT/oslog.csv" 2>"$OUT/parse-warnings.txt" || true
REGEX=$REGEX python3 - "$OUT/oslog.csv" "$OUT/oslog.txt" <<'PY'
import csv, os, re, sys
csv.field_size_limit(1 << 30)
rx = re.compile(os.environ['REGEX'], re.I)
n = m = 0
with open(sys.argv[1], newline='', errors='replace') as f, open(sys.argv[2], 'w') as out:
    for row in csv.DictReader(f):
        n += 1
        proc = os.path.basename(row.get('Process', ''))
        sub = row.get('Subsystem', '')
        cat = row.get('Category', '')
        msg = row.get('Message', '').replace('\n', ' | ')
        if rx.search(proc) or rx.search(sub) or rx.search(cat) or rx.search(msg):
            m += 1
            tag = f' [{sub}:{cat}]' if sub or cat else ''
            out.write(f"{row.get('Timestamp', '')} {row.get('PID', '')} {proc}{tag} {msg}\n")
print(f'{n} entries, {m} matching -> {sys.argv[2]}')
PY
