#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Gate for the command streams the Mesa Gallium driver emits.

Reads the output of

    WILDCAT_NATIVE=1 WILDCAT_NO_SUBMIT=1 WILDCAT_DUMP_STREAM=1 \\
        wildcat-triangle-probe /dev/dri/card0 modeset [fragment]

and checks every dumped stream against an independently derived expectation, so
drift in the draw-module backend, in the window-to-NDC conversion, or in the
viewport arithmetic fails here rather than on the engine.  `make
mesa-stream-gate` captures both arms from the blade and runs them.

WHAT IS LITERAL AND WHAT IS COMPOSED, and why the difference matters.  The
transform, baseline state and trailer are the literal hardware-proved words.
Everything whose shape depends on driver state is COMPOSED here from the rules
the vendor's validators were traced to -- the fragment frame, its dependent
vertex modes, the primitive's begin word and the vertex stride.  Those four were
frozen word lists until 2026-08-18, and they went stale: ABI 1.20's
destination-alpha pair, the multitexture routing word and the split of the
vertex modes into their own typed entry each added a word the lists did not
have, and the gate reported 14 failures against a driver that was correct.  A
frozen list cannot tell "composed wrongly" from "composes one more thing"; that
is the only question a gate is for, so the rules live here now and the words
fall out of them.

Vertex positions are compared numerically: they reach the driver as window
coordinates and are normalized back, so a round trip of one float ulp is
expected and is not drift.

PAYLOAD BYTE ORDER IS CHECKED, not worked around.  The dump prints cs->words[]
as the host sees it and the packer has already written the primitive payload as
little-endian words, so on a big-endian host those words print byte-reversed and
the command words around them do not.  The dump says which host produced it and
payload_f32() undoes exactly that -- which means a packer that stopped writing
little-endian floats fails here, on x86, without a hardware round trip.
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

# ---- the fragment frame, composed rather than frozen ------------------------
#
# This block used to be two literal word lists, and they went stale: ABI 1.20
# added the destination-alpha pair, the multitexture work split the vertex modes
# into their own typed entry, and the gate then failed 14 checks on a driver that
# was correct.  A frozen list cannot tell "the emitter composed this wrongly"
# from "the emitter now composes one more thing", which is the only question a
# gate is for.
#
# So the words are composed here from the rules the vendor's
# __CGValidateFragmentRegisters and __TC3ValidateFunctions were traced to,
# independently of the emitter that also implements them:
#
#   header      0x00400008 + 2 blend + 3 scissor + 4 destination alpha
#               (the low bits are the payload word count)
#   route       0x54ff00ff broadcast, 0x540800ff with two texture units
#   geometry    0x80201000 | 0x02000000 depth | 0x00800000 alpha test
#                          | 0x0c000000 blend | 0x00020000 texture
#                          | 0x00100000 scissor
#   vertex mode 0x20004300 | 0x800 depth output | 0x8000 alpha output
#                          | target bits | 0x20 for a second unit
#
# and the vertex-output predicates, which are what decide whether the primitive
# carries alpha at all:
#
#   alpha output  blend, or an alpha test that is neither NEVER nor ALWAYS, or
#                 an enabled alpha write into a real alpha buffer (ABI 1.20)
#   depth output  the depth test enabled, func not NEVER, and either a write or
#                 a func other than ALWAYS


def fragment_frame(state):
    """__CGValidateFragmentRegisters' transaction for this state."""
    header = (0x00400008 + (2 if state["blend"] else 0) +
              (3 if state["scissor"] else 0) +
              (4 if state["dest_alpha"] else 0))
    geometry = 0x80201000
    if state["depth_test"]:
        geometry |= 0x02000000
    if state["alpha_effective"]:
        geometry |= 0x00800000
    if state["blend"]:
        geometry |= 0x0C000000
    if state["texture"]:
        geometry |= 0x00020000
    if state["scissor"]:
        geometry |= 0x00100000

    alpha_depth = 0x80000000 if state["depth_write"] else 0
    if state["depth_test"]:
        alpha_depth |= state["depth_func"] << 16
    if state["alpha_effective"]:
        alpha_depth |= state["alpha_ref"] | state["alpha_func"] << 8

    words = [header, 0x5B000002, 0x5A000000, 0x53000000,
             route_word(state["units"]), 0x63000080, alpha_depth]
    if state["blend"]:
        words += [0x63000400, state["blend_control"]]
    if state["dest_alpha"]:
        # The kernel replaces the last word's abstract bit with the target's
        # colour mode, so a target WITH alpha contributes nothing here.
        words += [0x63008000, state["write_mask"], 0x64000200,
                  0 if state["alpha_buffer"] else 0x80000000]
    words += [0x61000001, geometry, 0x00400002, 0x5A000001, 0x5B000001]
    return words


def route_word(units):
    return 0x540800FF if units > 1 else 0x54FF00FF


def vertex_mode(state):
    mode = 0x20004300
    if depth_output(state):
        mode |= 0x00000800
    if alpha_output(state):
        mode |= 0x00008000
    mode |= 0x00060000 if state["texture"] == 1 else state["texture"]
    if state["units"] > 1:
        mode |= 0x00000020
    return mode


def vmodes_frame(state):
    """__TC3ValidateFunctions' dependent vertex modes, its own typed entry."""
    mode = vertex_mode(state)
    return [0x1080B005, mode | 2, mode | 2, mode | 2, mode | 2, mode]


def alpha_output(state):
    return bool(state["blend"] or
                (state["alpha_test"] and state["alpha_func"] not in (0, 7)) or
                (state["dest_alpha"] and state["alpha_buffer"] and
                 (state["write_mask"] & 0xFF000000)))


def depth_output(state):
    return bool(state["depth_test"] and state["depth_func"] != 0 and
                (state["depth_write"] or state["depth_func"] != 7))

PRIM_HEADER = 0x6201433A
PRIM_END = 0x61C00000
TRAILER = [0x00400006, 0x5B000002, 0x5A000000, 0x63800000, 0x00000000,
           0x5A000001, 0x5B000001]

# Entry classes, in the order wildcat_3d_client.h emits them.  The trailing
# 12, 8 is the fragment frame followed by its dependent vertex modes -- ONE
# wc3c_emit_fragment_state call, two typed entries, because the kernel arms a
# "next entry must be VMODES" requirement when a fragment transition implies a
# new vertex mode.  The 8 earlier in the list is the baseline state's own.
EXPECTED_ENTRY_TYPES = [
    1, 2, 3, 3, 4, 3, 3, 4, 4, 8, 3, 4, 4, 3, 4,
    12, 8,
]
ENTRY_PRIM = 5
ENTRY_TRAILER = 6


def probe_fragment_state(fragment, alpha_buffer):
    """The fragment state wildcat_triangle_probe configures.

    `fragment` is the probe's own flag: GL_GREATER/reference-zero alpha test
    plus GL_SRC_ALPHA/GL_ONE additive blend.  Its colour mask is always RGBA and
    it never enables depth, texturing or scissor.

    destination_alpha is ABI 1.20 behaviour and is unconditional in the driver
    (wildcat_vbuf_fragment_state sets it whenever the kernel supports it), so it
    is asserted here rather than reported.  If that ever stops being true this
    gate SHOULD fail -- that is the drift it exists to catch.
    """
    # PIPE_FUNC_*: NEVER 0, ALWAYS 7, GREATER 4.
    state = {
        "blend": 1 if fragment else 0,
        "blend_control": (6 | 6 << 4 | 1 << 8 | 1 << 12) if fragment else 0,
        "alpha_test": 1 if fragment else 0,
        "alpha_func": 4 if fragment else 7,
        "alpha_ref": 0,
        "depth_test": 0,
        "depth_func": 7,
        "depth_write": 0,
        "texture": 0,
        "units": 0,
        "scissor": 0,
        "dest_alpha": 1,
        "alpha_buffer": 1 if alpha_buffer else 0,
        # wildcat_vbuf_fragment_write_mask(PIPE_MASK_RGBA, alpha_buffer): every
        # lane written, and the alpha lane is forced on for a target without one.
        "write_mask": 0xFFFFFFFF,
    }
    # GL_ALWAYS is optimized away by the emitter, so it raises neither the
    # geometry bit nor the alpha_depth field.
    state["alpha_effective"] = bool(state["alpha_test"] and
                                    state["alpha_func"] != 7)
    return state


def expected_begin(n_vertices, rgba, texcoords=0, exec_function=0x10):
    """wc3c_emit_primitive_iva's begin word, derived not tabulated.

    begin = (exec_word & 0x8ffffbfe) | iva | n_vertices, with
    exec_word = (exec_function << 22) | 0x70000401 and the IVA word chosen by
    wc3c_vertex_layout.  exec_function 0x10 is __TC3VertexFunctionTable[0], the
    non-culling routine this probe draws with.
    """
    iva = {
        (0, False): 0x70003400, (0, True): 0x70004400,
        (2, False): 0x70013400, (2, True): 0x70014400,
        (3, False): 0x7001B400, (3, True): 0x7001C400,
        (4, False): 0x70023400, (4, True): 0x70024400,
    }[(texcoords, bool(rgba))]
    exec_word = (exec_function << 22) | 0x70000401
    return ((exec_word & 0x8FFFFBFE) | iva | n_vertices) & 0xFFFFFFFF

# The triangle wildcat_triangle_probe draws: colour, then clip position.  The
# `fragment` mode uses alpha 0.5 so the additive blend has something to show;
# every other run leaves it opaque.
#
# WHETHER ALPHA IS IN THE VERTEX AT ALL is not a property of the probe -- it is
# alpha_output (above), which ABI 1.20's destination-alpha state now raises even
# with no blend and no alpha test.  That is what turned this probe's ordinary
# triangle from RGB3+XYZ3 into RGBA4+XYZ3, and hardcoding the old stride is what
# made this gate read every vertex one word early.
BASE_VERTICES = [
    (1.0, 0.0, 0.0,  0.0,  0.8, 0.0),
    (0.0, 1.0, 0.0, -0.8, -0.8, 0.0),
    (0.0, 0.0, 1.0,  0.8, -0.8, 0.0),
]


def expected_vertices(rgba, alpha):
    if not rgba:
        return BASE_VERTICES
    return [v[:3] + (alpha,) + v[3:] for v in BASE_VERTICES]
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


def payload_f32(word, big_endian):
    """Decode one primitive payload word from a dump.

    The dump prints cs->words[] as the HOST sees it, and the packer
    (wildcat_pack_float) has already written the payload as little-endian
    words -- so on a big-endian host a payload word prints byte-reversed while
    the command words around it do not.  Undoing that here is what checks the
    invariant rather than working around it: a packer that stopped writing
    little-endian floats would make these values wrong, which is exactly what
    the ATTR-stride work must not do.
    """
    if big_endian:
        word = int.from_bytes(word.to_bytes(4, "big"), "little")
    return bits_f32(word)


def expected_viewport(width, height):
    """wc3c_emit_viewport for this target, derived independently."""
    xscale = f32(width * 0.5)
    yscale = f32(height * 0.5)
    # RHEL3 __CGValidateGeometry@000fc134: 0.5 * (double)(unsigned)0xffffff00
    zscale = f32(0.5 * 4294967040.0)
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
HOST_ENDIAN_RE = re.compile(r"host (big|little)-endian")
ENTRY_RE = re.compile(r"entry\s+(\d+) type (\d+) offset (\d+) words (\d+)")
TARGET_RE = re.compile(r"^target=(\d+)x(\d+)")
FRAGMENT_RE = re.compile(r"^fragment=(0|1)$")
ALPHA_BUFFER_RE = re.compile(r"^alpha_buffer=(0|1)$")
WORDS_RE = re.compile(r"^ (?:[0-9a-f]{8} ?)+$")


def parse(text):
    target = None
    fragment = None
    alpha_buffer = None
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
        match = ALPHA_BUFFER_RE.match(line)
        if match:
            alpha_buffer = bool(int(match.group(1)))
            continue
        match = STREAM_RE.search(line)
        if match:
            endian = HOST_ENDIAN_RE.search(line)
            current = {"n_words": int(match.group(1)),
                       "n_entries": int(match.group(2)),
                       "big_endian": endian is not None and
                                     endian.group(1) == "big",
                       "has_endian": endian is not None,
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
    return target, fragment, alpha_buffer, streams


# ---- checks ----------------------------------------------------------------

FAILURES = []


def check(condition, what, detail=""):
    print("  [%s] %s" % ("PASS" if condition else "FAIL", what))
    if not condition:
        FAILURES.append(what)
        if detail:
            print("        " + detail)


def check_stream(index, stream, target, fragment, alpha_buffer):
    width, height = target
    state = probe_fragment_state(fragment, alpha_buffer)
    rgba = alpha_output(state)
    vertices = expected_vertices(rgba, 0.5 if fragment else 1.0)
    stride = 7 if rgba else 6
    expected = (
        TRANSFORM + expected_viewport(width, height) +
        DEFAULT_STATE + fragment_frame(state) + vmodes_frame(state)
    )
    words = stream["words"]

    print("stream %d (%u words, %u entries)" % (index, stream["n_words"],
                                                stream["n_entries"]))
    check(len(words) == stream["n_words"],
          "the dump carries every word it announced",
          "parsed %d, announced %d" % (len(words), stream["n_words"]))
    check(len(stream["entries"]) == stream["n_entries"],
          "the dump carries every entry it announced")
    check(stream["has_endian"],
          "the dump says which host byte order produced it",
          "an older driver prints only \"(host order)\"; rebuild it, or the "
          "payload floats below cannot be decoded")
    if not stream["has_endian"]:
        return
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
    n_vertices = len(vertices)
    prim = words[n_state:n_state + 3 + n_vertices * stride]
    check(len(prim) == 3 + n_vertices * stride and prim[0] == PRIM_HEADER,
          "primitive packet has the proved begin framing")
    check(len(prim) > 1 and (prim[1] & 0x1FF) == n_vertices,
          "begin word carries the vertex count")
    begin = expected_begin(n_vertices, rgba)
    check(len(prim) > 1 and prim[1] == begin,
          "begin word is the proved packed-%s selector" %
          ("RGBA4+XYZ3" if rgba else "RGB3+XYZ3"),
          "" if len(prim) < 2 else "got %08x, expected %08x" % (prim[1], begin))
    check(len(prim) and prim[-1] == PRIM_END,
          "primitive packet ends at 0x61c00000")

    worst = 0.0
    worst_at = None
    for v, want in enumerate(vertices):
        for c in range(stride):
            offset = 2 + v * stride + c
            if offset >= len(prim) - 1:
                break
            got = payload_f32(prim[offset], stream["big_endian"])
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

    target, fragment, alpha_buffer, streams = parse(text)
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
    check(alpha_buffer is not None,
          "the dump reports whether its target has an alpha channel",
          "an older probe does not print alpha_buffer=; rebuild it")
    if alpha_buffer is None:
        return 1
    print("  target alpha channel %s" % ("present" if alpha_buffer
                                         else "absent"))
    check(len(streams) >= 2,
          "both the array draw and the indexed draw emitted a stream")
    for index, stream in enumerate(streams):
        check_stream(index, stream, target, fragment, alpha_buffer)
    if len(streams) >= 2:
        check(all(s["words"] == streams[0]["words"] for s in streams[1:]),
              "the indexed draw emits the same stream as the array draw")

    print("== %s: %d failure(s) ==" % ("FAIL" if FAILURES else "PASS",
                                       len(FAILURES)))
    return 1 if FAILURES else 0


if __name__ == "__main__":
    sys.exit(main())
