"""Fake YSF reflector on the PC for debugging SuperSpot: answers YSFP polls and dumps every YSFD packet it receives.
With --echo it acts as a parrot: after a call ends (end flag or 1 s gap) it plays the same frames back to the sender at 10 frames/s,
which exercises the reflector -> RF transmit path without anyone else on the air.
usage: python -u fake_ysf_reflector.py [--port 42000] [--seconds 120] [--dump out.bin] [--echo]"""
import argparse, socket, time
ap = argparse.ArgumentParser(); ap.add_argument('--port', type=int, default=42000); ap.add_argument('--seconds', type=float, default=120)
ap.add_argument('--dump', default='ysfd_dump.bin'); ap.add_argument('--echo', action='store_true')
a = ap.parse_args()
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.bind(('', a.port)); s.settimeout(0.2)
t0 = time.time(); n = 0; out = open(a.dump, 'wb'); call = []; last = 0; client = None
print('fake YSF reflector listening on UDP', a.port, 'echo' if a.echo else '', flush=True)
def replay():
    global call
    if len(call) < 5: call = []; return
    print(f'{time.time()-t0:5.0f}s echo: playing back {len(call)} frames', flush=True)
    time.sleep(2.0)
    for i, d in enumerate(call):
        d = bytearray(d); d[34] = ((i & 0x7F) << 1) | (1 if i == len(call) - 1 else 0)
        s.sendto(bytes(d), client); time.sleep(0.1)
    print(f'{time.time()-t0:5.0f}s echo: done', flush=True); call = []
while time.time() - t0 < a.seconds:
    try: d, addr = s.recvfrom(400)
    except socket.timeout:
        if call and time.time() - last > 1.0 and a.echo: replay()
        continue
    if d[:4] == b'YSFP': s.sendto(b'YSFP' + b'FAKEREFL  ', addr); continue
    if d[:4] == b'YSFU': print('unlink from', addr, flush=True); continue
    if d[:4] == b'YSFD':
        n += 1; out.write(d); out.flush(); client = addr; last = time.time(); call.append(d)
        if n <= 2 or n % 20 == 0 or d[34] & 1: print(f'{time.time()-t0:5.0f}s YSFD #{n} cnt={d[34]>>1} end={d[34]&1} sync={d[35:40].hex()}', flush=True)
        if d[34] & 1 and a.echo: replay()
        continue
    print('other', len(d), d[:16], flush=True)
print('total YSFD:', n)
