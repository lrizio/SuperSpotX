# SuperSpotX over its native USB port: reset + boot log, send test commands, save screenshots.
#   python tools/usb_shot.py [--reset] [--log SECONDS] [CMD ...] [shot:FILE.png]
# CMD is a serial test command of the firmware, e.g. "P 2" (page), "T x y" (tap), "d" (D-STAR mode), "w" (Wi-Fi status).
import sys, time, struct, zlib, serial

def save_png(name, w, h, rgb):
    chunk = lambda t, d: struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d))
    rows = b''.join(bytes(1) + rgb[y * w * 3:(y + 1) * w * 3] for y in range(h))
    open(name, 'wb').write(bytes([137, 80, 78, 71, 13, 10, 26, 10]) + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 2, 0, 0, 0)) + chunk(b'IDAT', zlib.compress(rows)) + chunk(b'IEND', b''))

port = serial.Serial()
port.port, port.baudrate, port.timeout = 'COM11', 115200, 0.2
port.dtr, port.rts = True, False
port.open()

def drain(seconds, show=True):
    end = time.time() + seconds
    while time.time() < end:
        d = port.read(4096)
        if d and show:
            sys.stdout.write(d.decode('utf-8', 'replace'))

def shot(name):
    port.reset_input_buffer()
    port.write(b'S')
    buf, end = b'', time.time() + 20
    while time.time() < end:
        buf += port.read(65536)
        i = buf.find(b'SHOT ')
        if i >= 0 and buf.find(b'\n', i) > 0:
            j = buf.find(b'\n', i)
            parts = buf[i:j].split()
            if parts[1] == b'ERR':
                print(buf[i:j]); return
            w, h, runs = int(parts[1]), int(parts[2]), int(parts[3])
            need = runs * 4
            while len(buf) < j + 1 + need and time.time() < end:
                buf += port.read(65536)
            data = buf[j + 1:j + 1 + need]
            if len(data) < need:
                print('screenshot truncated', len(data), need); return
            px = bytearray()
            for k in range(0, need, 4):
                cnt, c = struct.unpack_from('<HH', data, k)
                r, g, b = (c >> 11) & 31, (c >> 5) & 63, c & 31
                px += bytes(((r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2))) * cnt
            save_png(name, w, h, bytes(px[:w * h * 3]))
            print('saved', name, w, h)
            return
    print('no screenshot reply')

for a in sys.argv[1:]:
    if a == '--reset':
        port.dtr = False; port.rts = True; time.sleep(0.2); port.rts = False
        time.sleep(0.3)
    elif a.startswith('log:'):
        drain(float(a[4:]))
    elif a.startswith('shot:'):
        shot(a[5:])
    else:
        port.write((a + '\n').encode() if len(a) > 1 else a.encode())
        drain(1.2, show=False)
port.close()
