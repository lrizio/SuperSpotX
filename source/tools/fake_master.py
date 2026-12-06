"""Fake DMR network master (MMDVM "Homebrew" protocol) for testing the SuperSpot client WITHOUT touching a real network.

    python tools/fake_master.py [--port 62031] [--password testpass123] [--send-dmrd 20] [--seconds 60]

It behaves like a real master: RPTL -> RPTACK+salt, RPTK -> checks SHA-256(salt + password) -> RPTACK or MSTNAK, RPTC -> parses and
prints the 302-byte configuration, RPTO -> prints the options, RPTPING -> MSTPONG, RPTCL -> logout. With --send-dmrd N it sends a
test DMRD call (src 1234567 -> TG 505, slot 2) N seconds after the login completes. Everything is printed with timestamps."""
import argparse, hashlib, os, socket, struct, time

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--port', type=int, default=62031)
    ap.add_argument('--password', default='testpass123')
    ap.add_argument('--send-dmrd', type=float, default=0, help='seconds after login to send a test DMRD call (0 = never)')
    ap.add_argument('--seconds', type=float, default=90)
    a = ap.parse_args()
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(('0.0.0.0', a.port)); s.settimeout(0.5)
    print(f'[master] listening on UDP {a.port}, password length {len(a.password)}')
    salts, ok_since, sent_test = {}, {}, set()
    t0 = time.time(); seq = 0
    def log(m): print(f'[{time.time() - t0:6.1f}s] {m}', flush=True)
    while time.time() - t0 < a.seconds:
        # optional test call
        for addr, t in list(ok_since.items()):
            if a.send_dmrd and addr not in sent_test and time.time() - t > a.send_dmrd:
                sent_test.add(addr)
                rid = salts[addr][1]
                lc = bytes.fromhex('00420dd01c1c29885b90fa40846d5d7f77fd757e323c28d816c0d3e114016b01a1')   # voice LC header TG 505 (from test_dmr_burst)
                quiet = bytes.fromhex('b9e881526173002a6bb9e881526000000000000173002a6bb9e881526173002a6b')   # three silent AMBE frames
                frames = [(2, 1, lc)]                                                                       # header
                for i in range(30):                                                                         # 5 superframes, 1.8 s
                    frames.append((1 if i % 6 == 0 else 0, i % 6, quiet))
                frames.append((2, 2, lc))                                                                   # terminator (body not checked)
                for k, (ft, n, burst) in enumerate(frames):
                    pkt = b'DMRD' + bytes([k & 255]) + (1234567).to_bytes(3, 'big') + (505).to_bytes(3, 'big') + rid + bytes([0x80 | ft << 4 | n]) + b'\x12\x34\x56\x78' + burst + b'\x00\x00'
                    s.sendto(pkt, addr); time.sleep(0.06)
                log(f'sent a test DMRD call ({len(frames)} packets, src 1234567 -> TG 505, TS2) to {addr}')
        try:
            data, addr = s.recvfrom(1024)
        except socket.timeout:
            continue
        if data.startswith(b'RPTL') and len(data) == 8:
            rid = data[4:8]; salt = os.urandom(4); salts[addr] = (salt, rid)
            s.sendto(b'RPTACK' + salt, addr); log(f'RPTL from {addr}, id {int.from_bytes(rid, "big")} -> RPTACK + salt')
        elif data.startswith(b'RPTK') and len(data) == 40 and addr in salts:
            salt, rid = salts[addr]
            want = hashlib.sha256(salt + a.password.encode()).digest()
            if data[8:40] == want:
                s.sendto(b'RPTACK' + rid, addr); log('RPTK: password hash CORRECT -> RPTACK')
            else:
                s.sendto(b'MSTNAK' + rid, addr); log('RPTK: password hash WRONG -> MSTNAK')
        elif data.startswith(b'RPTC') and not data.startswith(b'RPTCL'):
            rid = data[4:8]
            f = lambda o, n: data[o:o+n].decode('latin1').rstrip()
            log(f'RPTC len {len(data)} (expect 302): callsign "{f(8,8)}" rx {f(16,9)} tx {f(25,9)} power {f(34,2)} cc {f(36,2)} lat "{f(38,8)}" lon "{f(46,9)}" '
                f'height {f(55,3)} location "{f(58,20)}" desc "{f(78,19)}" slots "{f(97,1)}" url "{f(98,124)}" software "{f(222,40)}" package "{f(262,40)}"')
            s.sendto(b'RPTACK' + rid, addr)
            ok_since[addr] = time.time()
        elif data.startswith(b'RPTO'):
            rid = data[4:8]; log(f'RPTO options: "{data[8:].decode("latin1")}" -> RPTACK'); s.sendto(b'RPTACK' + rid, addr)
        elif data.startswith(b'RPTPING'):
            s.sendto(b'MSTPONG' + data[7:11], addr); log('RPTPING -> MSTPONG')
        elif data.startswith(b'RPTCL'):
            log('RPTCL: the client logged out'); ok_since.pop(addr, None)
        elif data.startswith(b'DMRD') and len(data) == 55:
            fl = data[15]
            log(f'DMRD from client: seq {data[4]:3d} src {int.from_bytes(data[5:8], "big")} dst {int.from_bytes(data[8:11], "big")} TS{2 if fl & 0x80 else 1} '
                f'{"private" if fl & 0x40 else "group"} {["voice", "voice-sync", "data-sync", "?"][fl >> 4 & 3]} {fl & 15} stream {data[16:20].hex()}')
        else:
            log(f'unknown packet {data[:12]!r} len {len(data)}')
    log('done')

main()
