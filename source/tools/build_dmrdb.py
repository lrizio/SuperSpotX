"""Build the DMR ID -> callsign table (tools/data/dmrdb.bin) from DMRIds.dat (lines: id<TAB>callsign<TAB>name).
Layout: 16-byte header 'DMRDB1\0\0' + u32 count + u32 reserved, then count sorted 12-byte records (u32 id LE, 8-byte callsign, NUL padded).
Flash with:  python -m esptool --port COM42 write_flash 0x610000 tools/data/dmrdb.bin"""
import struct, sys
src = sys.argv[1] if len(sys.argv) > 1 else 'tools/data/DMRIds.dat'
dst = sys.argv[2] if len(sys.argv) > 2 else 'tools/data/dmrdb.bin'
recs = {}
for line in open(src, encoding='utf-8', errors='replace'):
    p = line.rstrip('\r\n').split('\t')
    if len(p) < 2 or not p[0].isdigit(): continue
    cs = p[1].strip().encode('ascii', 'replace')[:8]
    if cs: recs[int(p[0])] = cs
ids = sorted(recs)
with open(dst, 'wb') as f:
    f.write(b'DMRDB1\0\0' + struct.pack('<II', len(ids), 0))
    for i in ids: f.write(struct.pack('<I', i) + recs[i].ljust(8, b'\0'))
print(len(ids), 'records,', 16 + 12 * len(ids), 'bytes ->', dst)
