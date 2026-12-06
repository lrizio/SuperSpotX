"""Fake YSF reflector that replays a saved call (YSFD packets in a .bin file) to the hotspot every time the file replay.flag appears.
usage: python -u ysf_replay.py saved.bin [--seconds 600]"""
import os, socket, sys, time
src = sys.argv[1]; secs = float(sys.argv[3]) if len(sys.argv) > 3 else 600
d = open(src, 'rb').read(); pk = [d[i:i+155] for i in range(0, len(d) - 154, 155)]
# use the last complete call: frames after the previous end flag
ends = [i for i, p in enumerate(pk) if p[34] & 1]; start = (ends[-2] + 1) if len(ends) >= 2 else 0
call = pk[start:ends[-1] + 1] if ends else pk
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.bind(('', 42000)); s.settimeout(0.2)
client = None; t0 = time.time()
print('replay reflector ready, call of', len(call), 'frames', flush=True)
while time.time() - t0 < secs:
    try:
        x, a = s.recvfrom(400)
        if x[:4] == b'YSFP': client = a; s.sendto(b'YSFP' + b'FAKEREFL  ', a)
    except socket.timeout: pass
    if os.path.exists('replay.flag') and client:
        os.remove('replay.flag'); print(f'{time.time()-t0:5.0f}s replaying', len(call), 'frames to', client, flush=True)
        for i, p in enumerate(call):
            p = bytearray(p); p[34] = ((i & 0x7F) << 1) | (1 if i == len(call) - 1 else 0); s.sendto(bytes(p), client); time.sleep(0.1)
        print('replay done', flush=True)
