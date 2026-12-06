"""Debug listener: joins a YSF reflector as a second client (callsign N0CALL-PC) and reports the YSFD voice packets it relays.
usage: python ysf_listen.py <ip> <port> <seconds>"""
import socket, sys, time
ip, port, secs = sys.argv[1], int(sys.argv[2]), float(sys.argv[3])
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.bind(('', 42010)); s.settimeout(0.5)
poll = b'YSFP' + b'N0CALL     '[:10]
t0 = time.time(); last = 0; n = 0; linked = False; src = set()
while time.time() - t0 < secs:
    if time.time() - last > 4: s.sendto(poll, (ip, port)); last = time.time()
    try: d, a = s.recvfrom(400)
    except socket.timeout: continue
    if d[:4] == b'YSFP' and not linked: linked = True; print('linked; reflector answers', d[4:14])
    if d[:4] == b'YSFD' and len(d) == 155:
        n += 1; src.add(d[14:24])
        if n == 1 or n % 20 == 0: print(f'{time.time()-t0:5.0f}s YSFD #{n} gw={d[4:14]} src={d[14:24]} dst={d[24:34]} n={d[34]>>1} end={d[34]&1}')
print('total YSFD packets relayed to the PC client:', n, 'sources', src)
s.sendto(b'YSFU' + b'N0CALL     '[:10], (ip, port))
