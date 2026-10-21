#!/usr/bin/env python3
# splice_meso.py OFFICIAL_PACKAGE3 MESOSPHERE_BIN OUT
# Replaces only the mesosphere region (0x56000-0x100000) of an official
# Atmosphère package3 and its two size fields (header.meso_size at 0x0c and
# the "mesosphere" content meta's size); everything else stays byte for byte.
import struct, sys

REGION, REGION_END = 0x56000, 0x100000

pkg = bytearray(open(sys.argv[1], 'rb').read())
meso = open(sys.argv[2], 'rb').read()
assert pkg[:4] == b'PK31' and pkg[0x20:0x24] == b'FSS0', 'not a package3'
assert len(pkg) == 0x800000, hex(len(pkg))
assert len(meso) <= REGION_END - REGION, 'mesosphere.bin too big: %#x' % len(meso)

fw, rel, git = struct.unpack_from('<III', pkg, 0x34)
print('package3: release %d.%d.%d, git %08x, firmware %d.%d.%d' % (
    rel >> 24, (rel >> 16) & 0xff, (rel >> 8) & 0xff, git,
    fw >> 24, (fw >> 16) & 0xff, (fw >> 8) & 0xff))

meta = None
for i in range(0, (0x400 - 0x40) // 0x20):
    off = 0x40 + i * 0x20
    o, s = struct.unpack_from('<II', pkg, off)
    if pkg[off + 0x10:off + 0x20].rstrip(b'\0') == b'mesosphere':
        meta = off
        break
assert meta is not None, 'no mesosphere entry'
o, s = struct.unpack_from('<II', pkg, meta)
old = struct.unpack_from('<I', pkg, 0x0c)[0]
assert o == REGION and s == old, (hex(o), hex(s), hex(old))
print('mesosphere: %#x bytes -> %#x' % (old, len(meso)))
assert not any(pkg[REGION + old:REGION_END]), 'region tail not empty'

pkg[REGION:REGION_END] = meso + bytes(REGION_END - REGION - len(meso))
struct.pack_into('<I', pkg, 0x0c, len(meso))
struct.pack_into('<I', pkg, meta + 4, len(meso))
open(sys.argv[3], 'wb').write(pkg)
