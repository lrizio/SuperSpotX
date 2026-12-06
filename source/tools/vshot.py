"""Screenshot / tap helper for SuperSpot on the VIEWE 4.3 over USB serial.
usage: python vshot.py COM42 out.png            -> screenshot
       python vshot.py COM42 "P 3" wait1 w.png "T 100 240" wait1 x.png     (page 3, screenshot, tap, screenshot ...)
Args: 'P n' = show page, 'T x y' = tap, 'waitN' = sleep N s, anything ending .png = screenshot (2x; this unit's screen is not upside down)."""
import sys, time, struct, serial
from PIL import Image

def shot(s, timeout=40):
    s.reset_input_buffer()
    s.write(b'S')
    buf = b''; t0 = time.time()
    while time.time() - t0 < timeout:
        buf += s.read(65536)
        if buf.count(b'END') and buf.find(b'SHOT') >= 0:
            i = buf.find(b'SHOT '); j = buf.find(b'\n', i)
            hdr = buf[i:j].decode().split()
            w, h, runs = int(hdr[1]), int(hdr[2]), int(hdr[3])
            need = j + 1 + runs * 4
            if len(buf) >= need:
                data = buf[j + 1:need]
                break
    else:
        raise RuntimeError('screenshot timeout')
    img = Image.new('RGB', (w, h)); px = img.load(); pos = 0
    for k in range(runs):
        cnt, col = struct.unpack_from('<HH', data, k * 4)
        r, g, b = ((col >> 11) & 31) << 3, ((col >> 5) & 63) << 2, (col & 31) << 3
        for _ in range(cnt):
            px[pos % w, pos // w] = (r, g, b); pos += 1
    return img.resize((w * 2, h * 2), Image.NEAREST)

def main():
    s = serial.Serial(); s.port = sys.argv[1]; s.baudrate = 115200; s.timeout = 0.3
    s.dtr = False; s.rts = False; s.open()      # set the lines low BEFORE opening: opening with them high resets the board
    time.sleep(0.4)
    for a in sys.argv[2:]:
        if a.endswith('.png'):
            shot(s).save(a); print('saved', a)
        elif a.startswith('wait'):
            time.sleep(float(a[4:]))
        else:
            s.write((a + '\n').encode()); time.sleep(0.5); s.read(4096)
    s.close()

main()
