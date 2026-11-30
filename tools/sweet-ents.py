#!/usr/bin/env python3
"""Print the entitlements embedded in a Mach-O's code signature (no codesign/ldid needed; Linux is fine).

  tools/sweet-ents.py BINARY            the XML entitlements (blob 0xfade7171), or a note if there are none
  tools/sweet-ents.py BINARY --keys     only the top-level keys

Reads thin arm64 binaries and fat ones (first arm64 slice). Use it on files copied from your own phone or image:
the output describes Apple's binaries, so keep it out of git.
"""
import plistlib, struct, sys

CSMAGIC_EMBEDDED_SIGNATURE = 0xfade0cc0
CSMAGIC_EMBEDDED_ENTITLEMENTS = 0xfade7171
LC_CODE_SIGNATURE = 0x1d


def thin(data):
    magic = struct.unpack_from('>I', data)[0]
    if magic in (0xcafebabe, 0xcafebabf):
        n = struct.unpack_from('>I', data, 4)[0]
        wide = magic == 0xcafebabf
        for i in range(n):
            if wide:
                cpu, sub, off, size, align, _ = struct.unpack_from('>IIQQII', data, 8 + i * 32)
            else:
                cpu, sub, off, size, align = struct.unpack_from('>IIIII', data, 8 + i * 20)
            if cpu == 0x0100000c:              # CPU_TYPE_ARM64
                return data[off:off + size]
        sys.exit('no arm64 slice')
    return data


def entitlements(data):
    m = thin(data)
    if struct.unpack_from('<I', m)[0] != 0xfeedfacf:
        sys.exit('not a 64-bit Mach-O')
    ncmds = struct.unpack_from('<I', m, 16)[0]
    off = 32
    for _ in range(ncmds):
        cmd, size = struct.unpack_from('<II', m, off)
        if cmd == LC_CODE_SIGNATURE:
            dataoff, datasize = struct.unpack_from('<II', m, off + 8)
            sig = m[dataoff:dataoff + datasize]
            magic, length, count = struct.unpack_from('>III', sig)
            if magic != CSMAGIC_EMBEDDED_SIGNATURE:
                sys.exit('unexpected signature magic %#x' % magic)
            for i in range(count):
                typ, boff = struct.unpack_from('>II', sig, 12 + 8 * i)
                bmagic, blen = struct.unpack_from('>II', sig, boff)
                if bmagic == CSMAGIC_EMBEDDED_ENTITLEMENTS:
                    return sig[boff + 8:boff + blen]
            return None
        off += size
    return None


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    xml = entitlements(open(sys.argv[1], 'rb').read())
    if xml is None:
        print('(no entitlements)')
    elif '--keys' in sys.argv:
        for k in sorted(plistlib.loads(xml)):
            print(k)
    else:
        sys.stdout.write(xml.decode())


if __name__ == '__main__':
    main()
