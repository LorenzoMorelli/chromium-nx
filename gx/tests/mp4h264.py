"""Extract the first H.264 track of an mp4 into gx's test format:
u32 avcC length, avcC payload, u32 sample count, then (u32 length, bytes) per sample."""
import struct, sys

data = open(sys.argv[1], 'rb').read()

def boxes(buf, off, end):
    while off + 8 <= end:
        size, kind = struct.unpack('>I4s', buf[off:off + 8])
        hdr = 8
        if size == 1:
            size = struct.unpack('>Q', buf[off + 8:off + 16])[0]; hdr = 16
        elif size == 0:
            size = end - off
        yield kind.decode('latin1'), off + hdr, off + size
        off += size

def find(buf, off, end, path):
    for kind, s, e in boxes(buf, off, end):
        if kind == path[0]:
            if len(path) == 1:
                return s, e
            r = find(buf, s, e, path[1:])
            if r:
                return r
    return None

moov = find(data, 0, len(data), ['moov'])
for kind, s, e in boxes(data, *moov):
    if kind != 'trak':
        continue
    stbl = find(data, s, e, ['mdia', 'minf', 'stbl'])
    stsd = find(data, *stbl, ['stsd'])
    entry = stsd[0] + 8
    if data[entry + 4:entry + 8] != b'avc1':
        continue
    avcc = find(data, entry + 8 + 78, stsd[1], ['avcC'])
    extradata = data[avcc[0]:avcc[1]]
    s0, e0 = find(data, *stbl, ['stsz'])
    size_all, count = struct.unpack('>II', data[s0 + 4:s0 + 12])
    sizes = [size_all] * count if size_all else list(struct.unpack('>%dI' % count, data[s0 + 12:s0 + 12 + 4 * count]))
    r = find(data, *stbl, ['stco'])
    if r:
        n = struct.unpack('>I', data[r[0] + 4:r[0] + 8])[0]
        chunks = list(struct.unpack('>%dI' % n, data[r[0] + 8:r[0] + 8 + 4 * n]))
    else:
        r = find(data, *stbl, ['co64'])
        n = struct.unpack('>I', data[r[0] + 4:r[0] + 8])[0]
        chunks = list(struct.unpack('>%dQ' % n, data[r[0] + 8:r[0] + 8 + 8 * n]))
    s2, e2 = find(data, *stbl, ['stsc'])
    m = struct.unpack('>I', data[s2 + 4:s2 + 8])[0]
    stsc = [struct.unpack('>III', data[s2 + 8 + 12 * i:s2 + 20 + 12 * i]) for i in range(m)]
    samples, k = [], 0
    for ci, off in enumerate(chunks, 1):
        per = [x[1] for x in stsc if x[0] <= ci][-1]
        for _ in range(per):
            if k >= count:
                break
            samples.append(data[off:off + sizes[k]]); off += sizes[k]; k += 1
    out = open(sys.argv[2], 'wb')
    out.write(struct.pack('<I', len(extradata)) + extradata + struct.pack('<I', len(samples)))
    for smp in samples:
        out.write(struct.pack('<I', len(smp)) + smp)
    print(len(extradata), 'bytes of avcC,', len(samples), 'samples,', sum(map(len, samples)), 'bytes')
    break
