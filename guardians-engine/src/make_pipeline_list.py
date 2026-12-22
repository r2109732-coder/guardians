# make_pipeline_list.py <out> <pipelines2.bin> [more...]: the pipeline list the engine carries (src\pipelines.list) from the
# pipeline caches of play sessions (data\cache\pipelines2.bin). Only descriptions go in - input layouts, blend / depth /
# rasterizer states, formats - with each shader named by its hash: never a shader's bytes. An existing <out> is kept and
# added to. The order is that of first use, so what a new game needs first is made first (gx_psocache.inl, "the list").
import os, struct, sys
MAGIC = b'guardians pipelines 2'.ljust(32, b'\0')

def records(path):
    b = open(path, 'rb').read()
    assert b[:32] == MAGIC, path
    o = 32
    while o + 4 <= len(b):
        t, s = b[o:o + 4], o
        o += 4
        if t == b'GSH2':
            n, = struct.unpack_from('<I', b, o + 12); o += 16 + n
        elif t == b'GLY2':
            n, = struct.unpack_from('<I', b, o + 8); o += 12
            for _ in range(n):
                k, = struct.unpack_from('<H', b, o); o += 2 + k + 24
        elif t == b'GST2':
            n, = struct.unpack_from('<I', b, o + 12); o += 16 + n
        elif t == b'GSO2':
            n, = struct.unpack_from('<I', b, o + 40); o += 44
            for _ in range(n):
                k, = struct.unpack_from('<H', b, o + 20); o += 22 + k
        elif t == b'GPS2': o += 124
        elif t == b'GCS2': o += 8
        else: raise SystemExit('%s: unknown record %r at %d' % (path, t, s))
        if o > len(b): break                       # (a tail cut short by a run that ended mid-write)
        yield t, b[s:o]

out, src = sys.argv[1], sys.argv[2:]
seen, data, count = set(), [MAGIC], {}
for path in ([out] if os.path.exists(out) else []) + src:
    for t, r in records(path):
        if t == b'GSH2': continue
        k = r if t in (b'GPS2', b'GCS2') else r[:12]
        if k in seen: continue
        seen.add(k); data.append(r); count[t.decode()] = count.get(t.decode(), 0) + 1
data = b''.join(data)
assert b'DXBC' not in data
open(out, 'wb').write(data)
print(out, len(data), 'bytes', count)
