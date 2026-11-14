#!/usr/bin/env python3
"""Compare XYZW RGB/depth interiors to software vertex and raster controls."""
import argparse
from pathlib import Path
import struct


def read(path):
    with path.open('rb') as f:
        kind = f.readline().strip()
        width, height = map(int, f.readline().split())
        maximum = int(f.readline())
        data = f.read()
    expected = width * height * (3 if kind == b'P6' else 2)
    if len(data) != expected:
        raise ValueError(f'{path}: expected {expected} bytes, got {len(data)}')
    return width, height, data if maximum == 255 else struct.unpack(f'>{width * height}H', data)


def compare(native, reference):
    failures = 0
    for image in sorted(reference.glob('*.ppm')):
        w, h, ref = read(image)
        nw, nh, got = read(native / image.name)
        _, _, zref = read(image.with_suffix('.pgm'))
        _, _, zgot = read((native / image.name).with_suffix('.pgm'))
        if (w, h) != (nw, nh):
            raise ValueError('image sizes differ')
        tested = foreground = bad_rgb = bad_z = max_rgb = max_z = 0
        for y in range(1, h - 1):
            for x in range(1, w - 1):
                i = y * w + x
                neighbours = [(y + dy) * w + x + dx for dy in (-1, 0, 1) for dx in (-1, 0, 1)]
                # Skip raster/texture boundaries, where rounding moves an edge.
                if any(max(ref[j * 3 + c] for j in neighbours) -
                       min(ref[j * 3 + c] for j in neighbours) > 8 for c in range(3)):
                    continue
                inside = zref[i] != 65535
                if any((zref[j] != 65535) != inside for j in neighbours):
                    continue
                tested += 1
                foreground += inside
                rgb_error = max(abs(got[i * 3 + c] - ref[i * 3 + c]) for c in range(3))
                z_error = abs(zgot[i] - zref[i])
                max_rgb = max(max_rgb, rgb_error)
                max_z = max(max_z, z_error)
                bad_rgb += rgb_error > 3
                bad_z += z_error > 8
        ok = tested > 100 and foreground > 20 and not bad_rgb and not bad_z
        print(f'{"PASS" if ok else "FAIL"}: {image.stem} vs {reference.name}: '
              f'{tested} stable pixels, {foreground} foreground; '
              f'RGB bad={bad_rgb} max={max_rgb}, depth bad={bad_z} max={max_z}')
        failures += not ok
    return failures


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('native', type=Path)
    parser.add_argument('references', type=Path, nargs='+')
    args = parser.parse_args()
    if len(list(args.native.glob('*.ppm'))) != 12:
        raise SystemExit('FAIL: expected all twelve XYZW cases')
    raise SystemExit(bool(sum(compare(args.native, ref) for ref in args.references)))
