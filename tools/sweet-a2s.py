#!/usr/bin/env python3
"""Name offsets inside a Mach-O image from its ld64 link map (-Wl,-map,FILE).

  tools/sweet-a2s.py SweetMetal2.map 0x310470 3212400 ...

Crash, hang and wakeups reports give frames as "SweetMetal2 + OFFSET" (decimal) or image base + offset: the offset
is from the image's __TEXT start. A bundle's __TEXT is at 0, so the offset is the map's address (otherwise give
--base, the __TEXT vmaddr: `otool -l IMAGE | grep -A3 __TEXT`). Each offset is printed with the symbol whose map
range holds it and the object file it came from; Rust and C++ names are demangled with c++filt when that is on
PATH (Rust legacy mangling demangles that way too). The map comes from the metal workflow's "metal-symbols"
artifact; it needs the same build as the binary that produced the report (compare checksums of the stripped
SweetMetal2 on the phone and in metal-userland first).
"""
import argparse
import bisect
import re
import shutil
import subprocess


def parse(path):
    objs, syms = {}, []
    part = None
    with open(path, errors='replace') as f:
        for line in f:
            if line.startswith('# Object files:'):
                part = 'obj'
                continue
            if line.startswith('# Sections:'):
                part = 'sec'
                continue
            if line.startswith('# Symbols:'):
                part = 'sym'
                continue
            if line.startswith('# Dead Stripped Symbols:'):
                break
            if part == 'obj':
                m = re.match(r'\[\s*(\d+)\]\s+(.*)$', line.rstrip('\n'))
                if m:
                    objs[int(m.group(1))] = m.group(2).rsplit('/', 1)[-1]
            elif part == 'sym':
                m = re.match(r'(0x[0-9A-Fa-f]+)\s+(0x[0-9A-Fa-f]+)\s+\[\s*(\d+)\]\s+(.*)$', line.rstrip('\n'))
                if m:
                    syms.append((int(m.group(1), 16), int(m.group(2), 16), int(m.group(3)), m.group(4)))
    syms.sort()
    return objs, syms


def demangle(names):
    tool = shutil.which('c++filt') or shutil.which('llvm-cxxfilt')
    if not tool:
        return names
    raw = [n[1:] if n.startswith('__Z') else n for n in names]   # Mach-O adds one leading underscore
    r = subprocess.run([tool], input='\n'.join(raw), capture_output=True, text=True)
    out = r.stdout.splitlines()
    return out if len(out) == len(names) else names


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('map')
    ap.add_argument('offsets', nargs='+', type=lambda x: int(x, 0))
    ap.add_argument('--base', type=lambda x: int(x, 0), default=0, help='__TEXT vmaddr of the image (default 0)')
    a = ap.parse_args()
    objs, syms = parse(a.map)
    if not syms:
        raise SystemExit(f'{a.map}: no "# Symbols:" section (not an ld64 map?)')
    starts = [s[0] for s in syms]
    rows = []
    for off in a.offsets:
        addr = a.base + off
        i = bisect.bisect_right(starts, addr) - 1
        if i < 0:
            rows.append((off, None, 0, ''))
            continue
        start, size, obj, name = syms[i]
        inside = addr < start + size
        rows.append((off, name if inside else None, addr - start, objs.get(obj, '?')))
    names = demangle([r[1] or '' for r in rows])
    for (off, name, delta, obj), pretty in zip(rows, names):
        if name is None:
            print(f'{off:#x} ({off}): not inside a mapped symbol')
        else:
            print(f'{off:#x} ({off}): {pretty} + {delta:#x}   [{obj}]')


if __name__ == '__main__':
    main()
