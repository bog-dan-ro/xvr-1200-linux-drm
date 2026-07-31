#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Gate for the command streams the Mesa Gallium driver emits.

Reads the output of

    WILDCAT_NATIVE=1 WILDCAT_NO_SUBMIT=1 WILDCAT_DUMP_STREAM=1 \\
        wildcat-triangle-probe /dev/dri/card0 modeset

and checks every dumped stream against an independently derived expectation, so
drift in the draw-module backend, in the window-to-NDC conversion, or in the
viewport arithmetic fails here rather than on the engine.

The state, companion and trailer words are the literal hardware-proved ones.
The five words that depend on the live target size are recomputed here from the
target the probe reports, using the vendor's own double-precision arithmetic.
Vertex positions are compared numerically: they reach the driver as window
coordinates and are normalized back, so a round trip of one float ulp is
expected and is not drift.
"""

import re
import struct
import sys

# ---- hardware-proved words -------------------------------------------------

TRANSFORM = [0x1D000010] + [
    0x3F800000 if (i % 5) == 0 else 0x00000000 for i in range(16)
]

# Viewport companion block; index 7 is the target-dependent window extent.
COMPANION = [
    0x0040000B, 0x5B000002, 0x5A000000, 0x61000006, 0xFFFFFC00,
    0xFFFFFC00, 0x64000001, None, 0x61000001, 0x80201000,
    0x5A000001, 0x5B000001,
]

DEFAULT_STATE = [
    0x1C010001, 0x000000DA,
    0x1C012801, 0x00000000,
    0x1C811003, 0x000000D0, 0x000000D1, 0x000000D1,
    0x1C014001, 0x00000048,
    0x1C01D801, 0x00000000,
    0x1C41C002, 0x00000000, 0x00000000,
    0x1C421002, 0x3F000000, 0x0000000C,
    0x1080B005, 0x20004302, 0x20004302, 0x20004302, 0x20004302, 0x20004300,
    0x1C016801, 0x000000BC,
    0x1C40E002, 0x000000B4, 0x000000B4,
    0x1C40F002, 0x0000008F, 0x0000008F,
    0x1C01D001, 0x0000001A,
    0x1C413002, 0x000000C4, 0x000000C4,
]

# ABI 1.6 explicitly restores disabled depth, alpha test and blend after the
# baseline state.  The no-blend combined frame is word-identical to ABI 1.5's
# depth-only frame, but its typed entry class is 12.
FRAGMENT_DISABLED = [
    0x00400008, 0x5B000002, 0x5A000000, 0x53000000,
    0x54FF00FF, 0x63000080, 0x00000000, 0x61000001,
    0x80201000, 0x00400002, 0x5A000001, 0x5B000001,
    0x1080B005, 0x20004302, 0x20004302, 0x20004302,
    0x20004302, 0x20004300,
]

# GL_GREATER/reference-zero alpha test plus GL_SRC_ALPHA/GL_ONE additive blend,
# with depth disabled.  This is the `fragment` probe's exact vendor state.
FRAGMENT_BLEND = [
    0x0040000A, 0x5B000002, 0x5A000000, 0x53000000,
    0x54FF00FF, 0x63000080, 0x00000400, 0x63000400,
    0x00001166, 0x61000001, 0x8CA01000, 0x00400002,
    0x5A000001, 0x5B000001,
    0x1080B005, 0x2000C302, 0x2000C302, 0x2000C302,
    0x2000C302, 0x2000C300,
]

PRIM_HEADER = 0x6201433A
PRIM_END = 0x61C00000
TRAILER = [0x00400006, 0x5B000002, 0x5A000000, 0x63800000, 0x00000000,
           0x5A000001, 0x5B000001]

# Entry classes, in the order wildcat_3d_client.h emits them.
EXPECTED_ENTRY_TYPES = [
    1, 2, 3, 3, 4, 3, 3, 4, 4, 8, 3, 4, 4, 3, 4,
    12, 8,
]
ENTRY_PRIM = 5
ENTRY_TRAILER = 6

# The triangle wildcat_triangle_probe draws, colour then clip position.
EXPECTED_VERTICES = [
    (1.0, 0.0, 0.0,  0.0,  0.8, 0.0),
    (0.0, 1.0, 0.0, -0.8, -0.8, 0.0),
    (0.0, 0.0, 1.0,  0.8, -0.8, 0.0),
]
EXPECTED_FRAGMENT_VERTICES = [
    (1.0, 0.0, 0.0, 0.5,  0.0,  0.8, 0.0),
    (0.0, 1.0, 0.0, 0.5, -0.8, -0.8, 0.0),
    (0.0, 0.0, 1.0, 0.5,  0.8, -0.8, 0.0),
]
# One float ulp near 1.0 is 1.2e-7; allow a couple to absorb the window
# coordinate round trip without hiding a real error (one pixel at 1920 wide is
# 1.0e-3 in NDC, three orders of magnitude larger).
VERTEX_TOLERANCE = 5e-7


def f32(value):
    """Round a Python float to float32 and return it as a float."""
    return struct.unpack("<f", struct.pack("<f", value))[0]


def f32_bits(value):
    return struct.unpack("<I", struct.pack("<f", value))[0]


def bits_f32(word):
    return struct.unpack("<f", struct.pack("<I", word))[0]


def expected_viewport(width, height):
    """wc3c_emit_viewport for this target, derived independently."""
    xscale = f32(width * 0.5)
    yscale = f32(height * 0.5)
    zscale = f32(0.5 * 2147483647.0)
    words = [
        0x10808006,
        f32_bits(xscale),
        f32_bits(f32(xscale + 4096.005)),
        f32_bits(yscale),
        f32_bits(f32(yscale + 4096.005)),
        f32_bits(zscale),
        f32_bits(zscale),
    ]
    extent = ((height - 1) << 16) & 0xFFFFFFFF
    words += [extent if w is None else w for w in COMPANION]
    return words


# ---- dump parsing ----------------------------------------------------------

STREAM_RE = re.compile(r"DRAW stream (\d+) words, (\d+) entries")
ENTRY_RE = re.compile(r"entry\s+(\d+) type (\d+) offset (\d+) words (\d+)")
TARGET_RE = re.compile(r"^target=(\d+)x(\d+)")
FRAGMENT_RE = re.compile(r"^fragment=(0|1)$")
WORDS_RE = re.compile(r"^ (?:[0-9a-f]{8} ?)+$")


def parse(text):
    target = None
    fragment = None
    streams = []
    current = None

    for line in text.splitlines():
        match = TARGET_RE.match(line)
        if match:
            target = (int(match.group(1)), int(match.group(2)))
            continue
        match = FRAGMENT_RE.match(line)
        if match:
            fragment = bool(int(match.group(1)))
            continue
        match = STREAM_RE.search(line)
        if match:
            current = {"n_words": int(match.group(1)),
                       "n_entries": int(match.group(2)),
                       "words": [], "entries": []}
            streams.append(current)
            continue
        if current is None:
            continue
        if WORDS_RE.match(line):
            current["words"] += [int(w, 16) for w in line.split()]
            continue
        match = ENTRY_RE.search(line)
        if match:
            current["entries"].append(tuple(int(match.group(i))
                                            for i in (2, 3, 4)))
    return target, fragment, streams


# ---- checks ----------------------------------------------------------------

FAILURES = []


def check(condition, what, detail=""):
    print("  [%s] %s" % ("PASS" if condition else "FAIL", what))
    if not condition:
        FAILURES.append(what)
        if detail:
            print("        " + detail)


def check_stream(index, stream, target, fragment):
    width, height = target
    fragment_words = FRAGMENT_BLEND if fragment else FRAGMENT_DISABLED
    expected_vertices = (EXPECTED_FRAGMENT_VERTICES if fragment
                         else EXPECTED_VERTICES)
    stride = 7 if fragment else 6
    expected = (
        TRANSFORM + expected_viewport(width, height) +
        DEFAULT_STATE + fragment_words
    )
    words = stream["words"]

    print("stream %d (%u words, %u entries)" % (index, stream["n_words"],
                                                stream["n_entries"]))
    check(len(words) == stream["n_words"],
          "the dump carries every word it announced",
          "parsed %d, announced %d" % (len(words), stream["n_words"]))
    check(len(stream["entries"]) == stream["n_entries"],
          "the dump carries every entry it announced")
    if len(words) != stream["n_words"]:
        return

    n_state = len(expected)
    mismatch = next((i for i in range(min(n_state, len(words)))
                     if words[i] != expected[i]), None)
    check(len(words) >= n_state and mismatch is None,
          "state, viewport and companion words are the proved ones",
          "" if mismatch is None else
          "word %d: emitted %08x, expected %08x" % (mismatch, words[mismatch],
                                                    expected[mismatch]))

    # One primitive packet of three vertices, then the trailer.
    n_vertices = len(expected_vertices)
    prim = words[n_state:n_state + 3 + n_vertices * stride]
    check(len(prim) == 3 + n_vertices * stride and prim[0] == PRIM_HEADER,
          "primitive packet has the proved begin framing")
    check(len(prim) > 1 and (prim[1] & 0x1FF) == n_vertices,
          "begin word carries the vertex count")
    expected_begin = 0x74004403 if fragment else 0x74003403
    check(len(prim) > 1 and prim[1] == expected_begin,
          "begin word is the proved packed-%s selector" %
          ("RGBA4+XYZ3" if fragment else "RGB3+XYZ3"),
          "" if len(prim) < 2 else "got %08x" % prim[1])
    check(len(prim) and prim[-1] == PRIM_END,
          "primitive packet ends at 0x61c00000")

    worst = 0.0
    worst_at = None
    for v, want in enumerate(expected_vertices):
        for c in range(stride):
            offset = 2 + v * stride + c
            if offset >= len(prim) - 1:
                break
            got = bits_f32(prim[offset])
            delta = abs(got - want[c])
            if delta > worst:
                worst, worst_at = delta, (v, c, got, want[c])
    check(worst <= VERTEX_TOLERANCE,
          "vertex colours and normalized positions are correct",
          "" if worst_at is None else
          "vertex %d component %d: emitted %.9g, expected %.9g (delta %.3g)"
          % (*worst_at, worst))
    print("        worst vertex delta %.3g (tolerance %.3g)"
          % (worst, VERTEX_TOLERANCE))

    tail = words[n_state + len(prim):]
    check(tail == TRAILER, "stream ends at the proved flush trailer")

    # The kernel requires the entries to tile the stream and to end at the
    # trailer; check that here rather than by getting an EINVAL on the Blade.
    cursor = 0
    tiled = True
    for etype, offset, count in stream["entries"]:
        if offset != cursor or not count:
            tiled = False
            break
        cursor += count
    check(tiled and cursor == len(words), "entries tile the whole stream")
    types = [e[0] for e in stream["entries"]]
    check(types == EXPECTED_ENTRY_TYPES + [ENTRY_PRIM, ENTRY_TRAILER],
          "entry classes are the proved sequence",
          "got %s" % types)


def main():
    if len(sys.argv) != 2:
        print("usage: check_mesa_draw_stream.py <probe-dump>", file=sys.stderr)
        return 2

    with open(sys.argv[1], encoding="utf-8", errors="replace") as handle:
        text = handle.read()

    target, fragment, streams = parse(text)
    print("== Mesa native draw streams vs the proved emitter ==")
    check(target is not None, "the dump reports its target size")
    if target is None:
        return 1
    print("  target %ux%u, %d stream(s)" % (target[0], target[1],
                                            len(streams)))
    check(fragment is not None, "the dump reports fragment mode")
    if fragment is None:
        fragment = False
    print("  fragment mode %s" % ("enabled" if fragment else "disabled"))
    check(len(streams) >= 2,
          "both the array draw and the indexed draw emitted a stream")
    for index, stream in enumerate(streams):
        check_stream(index, stream, target, fragment)
    if len(streams) >= 2:
        check(all(s["words"] == streams[0]["words"] for s in streams[1:]),
              "the indexed draw emits the same stream as the array draw")

    print("== %s: %d failure(s) ==" % ("FAIL" if FAILURES else "PASS",
                                       len(FAILURES)))
    return 1 if FAILURES else 0


if __name__ == "__main__":
    sys.exit(main())
