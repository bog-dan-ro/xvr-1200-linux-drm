#!/usr/bin/env python3
"""Generate frame.bin + geomprobe.py — an fbcon-side equivalent of
tests/x11scancheck for validating scanout integrity WITHOUT X.

geomprobe.py (run on the blade) writes a deterministic full 1920x1080 frame
plus 300 glyph-sized rects through /dev/fb0 (the driver's deferred-io ->
DMA-ring scanout path), reads IMAGE0 back over BAR0 resource0, and byte-
compares. Used to prove raw 2D image-write DMA lands byte-exact
under the resident full geometry ucode (ucode=2): 0/1260 samples bad.

Usage:
  python3 gen_geomprobe.py          # writes frame.bin + geomprobe.py here
  scp frame.bin geomprobe.py root@BLADE:/root/wildcat/
  ssh root@BLADE python3 /root/wildcat/geomprobe.py
The pattern (test_pixel) is identical to tests/x11scancheck.c so results
are directly comparable between the X and fbcon paths.
"""
import random
import struct

W, H = 1920, 1080


def pix(x, y, phase):
    r = (x * 13 + y * 3 + phase * 17) & 0xff
    g = (x * 5 + y * 11 + phase * 29) & 0xff
    b = (x * 7 + y * 19 + phase * 43) & 0xff
    return (r << 16) | (g << 8) | b


out = bytearray()
for y in range(H):
    out += struct.pack(">%dI" % W, *(pix(x, y, 0) for x in range(W)))
open("frame.bin", "wb").write(out)

random.seed(42)
rects = []
for _ in range(300):
    rects.append((random.randrange(0, W - 8), random.randrange(0, H - 16)))

samples = []


def expected_phase(x, y):
    for (rx, ry) in rects:
        if rx <= x < rx + 8 and ry <= y < ry + 16:
            return 1
    return 0


for gy in range(0, H, 36):
    for gx in range(0, W, 60):
        p = pix(gx, gy, expected_phase(gx, gy))
        samples.append((gx, gy, p))
for (rx, ry) in rects:
    x, y = rx + 4, ry + 8
    samples.append((x, y, pix(x, y, 1)))

with open("geomprobe.py", "w") as f:
    f.write(r"""#!/usr/bin/env python3
# Scanout integrity check on the fb console: write pattern via /dev/fb0
# (driver deferred-io flush path), read IMAGE0 back over BAR0, byte-compare.
import mmap, os, re, struct, time

W, H, LL, ST = 1920, 1080, 1920*4, 8192
bar_generation = None

def bar_guard():
    global bar_generation
    # RAM only. This reports loss; it cannot exclude unrelated recovery
    # between the check and a CPU load. Run without other engine clients.
    try:
        with open("/sys/kernel/debug/dri/0/wildcat_health") as health:
            report = health.read()
    except OSError:
        raise SystemExit("cannot read wildcat_health; BAR left alone")
    match = re.fullmatch(r"wedged ([01])\nrecovering ([01])\nrecovery_attempts ([0-9]+)\n", report)
    if match is None:
        raise SystemExit("invalid wildcat_health report; BAR left alone")
    wedged, recovering, generation = map(int, match.groups())
    if wedged or recovering:
        raise SystemExit("engine wedged or recovering; BAR left alone")
    if bar_generation is not None and generation != bar_generation:
        raise SystemExit("device recovered during this test; BAR left alone")
    bar_generation = generation

def pix(x, y, phase):
    r = (x*13 + y*3 + phase*17) & 0xff
    g = (x*5 + y*11 + phase*29) & 0xff
    b = (x*7 + y*19 + phase*43) & 0xff
    return (r << 16) | (g << 8) | b

rects = %r
samples = %r

bar_guard()
fb = os.open("/dev/fb0", os.O_RDWR)
frame = open("/root/wildcat/frame.bin", "rb").read()
os.pwrite(fb, frame, 0)
time.sleep(2)
for (rx, ry) in rects:
    for yy in range(ry, ry + 16):
        row = struct.pack(">8I", *(pix(xx, yy, 1) for xx in range(rx, rx+8)))
        os.pwrite(fb, row, (yy*1920 + rx) * 4)
time.sleep(2)
os.close(fb)

bar_guard()
fd = os.open("/sys/bus/pci/devices/0003:00:02.0/resource0", os.O_RDONLY)
m = mmap.mmap(fd, 0x2000000, mmap.MAP_SHARED, mmap.PROT_READ, offset=0)
bad = 0
for (x, y, p) in samples:
    bar_guard()
    want = bytes(((p >> 16) & 0xff, (p >> 8) & 0xff, p & 0xff, 0))
    got = m[y*ST + x*4 : y*ST + x*4 + 4]
    if got != want:
        bad += 1
        if bad <= 8:
            print("MISMATCH (%%4d,%%4d): got %%s want %%s" %% (x, y, got.hex(), want.hex()))
print("geomprobe: %%d/%%d samples bad -> %%s" %% (bad, len(samples), "FAIL" if bad else "PASS (byte-exact)"))
""" % (rects, samples))
print("generated frame.bin (%d bytes) + geomprobe.py (%d rects, %d samples)"
      % (len(out), len(rects), len(samples)))
