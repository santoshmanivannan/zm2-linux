#!/usr/bin/env python3
# zm2-shot: drive the ZM2 UI for testing. tap X Y | key CODE | shot FILE.png | wake
import fcntl, struct, sys, time, zlib, os, glob
def dev(name):
    for p in glob.glob('/sys/class/input/event*/device/name'):
        if name in open(p).read(): return '/dev/input/' + p.split('/')[4]
def absinfo(fd, code):
    buf = fcntl.ioctl(fd, 0x80184540 + code, b'\0' * 24)  # EVIOCGABS(code)
    return struct.unpack('6i', buf)  # value min max fuzz flat res
def ev(fd, t, c, v): os.write(fd, struct.pack('llHHi', 0, 0, t, c, v))
def tap(x, y, hold=0.08):
    fd = os.open(dev('cyttsp5'), os.O_RDWR)
    ax, ay = absinfo(fd, 0x35), absinfo(fd, 0x36)
    X = ax[1] + x * (ax[2] - ax[1]) // 719; Y = ay[1] + y * (ay[2] - ay[1]) // 1279
    ev(fd, 3, 0x2f, 0); ev(fd, 3, 0x39, 4242); ev(fd, 3, 0x35, X); ev(fd, 3, 0x36, Y); ev(fd, 1, 0x14a, 1); ev(fd, 0, 0, 0)
    time.sleep(hold)
    ev(fd, 3, 0x39, -1); ev(fd, 1, 0x14a, 0); ev(fd, 0, 0, 0); os.close(fd)
def swipe(x, y0, y1, steps=12):
    fd = os.open(dev('cyttsp5'), os.O_RDWR)
    ax, ay = absinfo(fd, 0x35), absinfo(fd, 0x36)
    X = ax[1] + x * (ax[2] - ax[1]) // 719
    ev(fd, 3, 0x2f, 0); ev(fd, 3, 0x39, 4243)
    for i in range(steps + 1):
        y = y0 + (y1 - y0) * i // steps; Y = ay[1] + y * (ay[2] - ay[1]) // 1279
        ev(fd, 3, 0x35, X); ev(fd, 3, 0x36, Y)
        if i == 0: ev(fd, 1, 0x14a, 1)
        ev(fd, 0, 0, 0); time.sleep(0.02)
    time.sleep(0.15); ev(fd, 3, 0x39, -1); ev(fd, 1, 0x14a, 0); ev(fd, 0, 0, 0); os.close(fd)
def key(code, devname='gpio-keys'):
    fd = os.open(dev(devname), os.O_RDWR); ev(fd, 1, code, 1); ev(fd, 0, 0, 0); time.sleep(0.05); ev(fd, 1, code, 0); ev(fd, 0, 0, 0); os.close(fd)
def shot(path):
    raw = open('/dev/fb0', 'rb').read(2880 * 1280)
    rows = b''.join(b'\0' + bytes(b for i in range(0, 2880, 4) for b in (raw[y*2880+i+2], raw[y*2880+i+1], raw[y*2880+i])) for y in range(1280))
    def chunk(t, d): c = struct.pack('>I', len(d)) + t + d; return c + struct.pack('>I', zlib.crc32(t + d) & 0xffffffff)
    png = b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', 720, 1280, 8, 2, 0, 0, 0)) + chunk(b'IDAT', zlib.compress(rows, 6)) + chunk(b'IEND', b'')
    open(path, 'wb').write(png)
a = sys.argv
if a[1] == 'tap': tap(int(a[2]), int(a[3]))
elif a[1] == 'key': key(int(a[2]), a[3] if len(a) > 3 else 'gpio-keys')
elif a[1] == 'shot': shot(a[2])
elif a[1] == 'swipe': swipe(int(a[2]), int(a[3]), int(a[4]))
elif a[1] == 'wake':
    if open('/sys/devices/platform/pwm_backlight/backlight/pwm_backlight/bl_power').read().strip() != '0': key(116, 'powerkey')
