#!/usr/bin/env python3
# fbgrad.py — draw a full-screen XRGB8888 gradient via /dev/fb0 (the DRM fbdev
# emulation), exercising the wildcat_kms truecolor flush path end-to-end
# (fb write -> shadow -> damage flush -> IMAGE0). First run 2026-07-10:
# user-confirmed crystal-clear gradient through the DRIVER path (v0.3).
#
# Pixels are written CPU-NATIVE (big-endian '>I' on sparc64): the driver reads
# the shadow as native u32 and does the LE aperture swab itself (M6 model).
# Expected picture: top-left blue, top-right pink, bottom-left green,
# bottom-right yellow. Restore the console with: printf '\033c' > /dev/tty1
import struct

W, H = 1280, 1024
STRIDE = int(open("/sys/class/graphics/fb0/stride").read())

f = open("/dev/fb0", "r+b")
for y in range(H):
    g = y * 255 // (H - 1)
    row = bytearray()
    for x in range(W):
        r = x * 255 // (W - 1)
        b = 255 - ((r + g) >> 1)
        row += struct.pack(">I", (r << 16) | (g << 8) | b)
    row += b"\x00" * (STRIDE - 4 * W)
    f.write(bytes(row))
f.close()
print("gradient written")
