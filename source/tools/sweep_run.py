"""Arms the YSF RX-offset sweep on the hotspot and logs the [sweep] lines (run unbuffered: python -u)."""
import serial, time
s = serial.Serial(); s.port = 'COM42'; s.baudrate = 115200; s.timeout = 0.3
s.dtr = False; s.rts = False; s.open()
time.sleep(1); s.write(b'U\n'); time.sleep(0.5); s.write(b'O\n')
t = time.time()
while time.time() - t < 300:
    l = s.readline().decode('latin1').rstrip()
    if '[sweep]' in l: print(l, flush=True)
