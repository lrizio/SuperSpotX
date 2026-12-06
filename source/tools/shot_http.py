"""Screenshot / tap helper over Wi-Fi (the serial one in vshot.py loses bytes now and then).
usage: python shot_http.py [--host 192.168.4.26] "P 2" wait1 out.png "T 80 200" wait1 other.png ...
Args: 'P n' = show page n (0 HOME, 1 HEARD, 2 RADIO, 3 WIFI, 4 REFLECT), 'T x y' = tap, 'waitN' = sleep N s, anything ending .png = save a screenshot
(2x, rotated like the screen is read). The web password is read from include/web_secrets.h."""
import base64, io, os, re, sys, time, urllib.parse, urllib.request
from PIL import Image
args = sys.argv[1:]; host = '192.168.4.26'
if args and args[0] == '--host': host = args[1]; args = args[2:]
root = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..')
auth = {}
if os.environ.get('HOTSPOT_USER'):
    auth = {'Authorization': 'Basic ' + base64.b64encode((os.environ['HOTSPOT_USER'] + ':' + os.environ.get('HOTSPOT_PASS', '')).encode()).decode()}
try:
    pw = re.search(r'WEB_PASSWORD "([^"]+)"', open(os.path.join(root, 'include', 'web_secrets.h')).read()).group(1)
    auth = auth or {'Authorization': 'Basic ' + base64.b64encode(('admin:' + pw).encode()).decode()}
except Exception:
    pass
def call(path, data=None):
    req = urllib.request.Request('http://%s%s' % (host, path), data=data, headers=auth)
    return urllib.request.urlopen(req, timeout=15).read()
for a in args:
    if a.endswith('.png'):
        im = Image.open(io.BytesIO(call('/api/screen.bmp'))).convert('RGB')
        im.resize((im.width * 2, im.height * 2), Image.NEAREST).save(a); print('saved', a)
    elif a.startswith('wait'): time.sleep(float(a[4:]))
    elif a.startswith('P '): call('/api/cmd', urllib.parse.urlencode({'c': 'page', 'v': a[2:]}).encode())
    elif a.startswith('T '):
        x, y = a[2:].split(); call('/api/cmd', urllib.parse.urlencode({'c': 'tap', 'x': x, 'y': y}).encode())
