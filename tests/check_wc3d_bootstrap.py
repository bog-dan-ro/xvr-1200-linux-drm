#!/usr/bin/env python3
"""Independent word-for-word oracle for the kernel-owned 3D preamble."""

from __future__ import annotations

import csv
import hashlib
import re
import struct
import subprocess
import sys
import tempfile
from pathlib import Path


SYSTEM_WORDS = 702
BDU_WORDS = 203
VERTEX_WORDS = 898
FIRST_USE_WORDS = 1871
DISPLAY_FIRST_USE_WORDS = FIRST_USE_WORDS - 22
DYNAMIC_WORDS = 46
TARGET_FRAME_WORDS = 22
DISPLAY_DYNAMIC_WORDS = DYNAMIC_WORDS - TARGET_FRAME_WORDS
IFB_INIT_WORDS = 63
IFB_INIT_FIRST_WORDS = IFB_INIT_WORDS + FIRST_USE_WORDS
IFB_INIT_FRAMES = ((0, 2), (2, 25), (27, 19), (46, 17))
PBUFFER_CLEAR_WORDS = 24
FIRST_USE_CLEAR_WORDS = FIRST_USE_WORDS + PBUFFER_CLEAR_WORDS + DYNAMIC_WORDS
DISPLAY_FIRST_CLEAR_WORDS = (
    DISPLAY_FIRST_USE_WORDS + PBUFFER_CLEAR_WORDS + DISPLAY_DYNAMIC_WORDS
)
DEPTHVIS_RESET_WORDS = 7
FRAGMENT_FLUSH_WORDS = 9
SWAP_WORDS = 17
FIRST_USE_CLEAR_DEPTHVIS_WORDS = FIRST_USE_CLEAR_WORDS + DEPTHVIS_RESET_WORDS
READBACK_SETUP_WORDS = 30
READBACK_CLOSE_WORDS = 3
COPY_WORDS = 38
READBACK_WORDS = READBACK_SETUP_WORDS + READBACK_CLOSE_WORDS
EXEC_FUNCTION_COUNT = 5
EXEC_INSN_WORDS = 8
EXEC_SECOND_HALF_BYTES = 0x800
EXEC_ADDRESS_WORDS = 92
FIRST_USE_CLEAR_DEPTHVIS_EXEC_WORDS = (
    FIRST_USE_CLEAR_DEPTHVIS_WORDS + EXEC_ADDRESS_WORDS
)
TILE_BYTES = 0x4000


def align(value: int, alignment: int) -> int:
    return (value + alignment - 1) & -alignment


def parse_sparse_ledger(path: Path) -> tuple[list[int], list[int]]:
    system = [0] * SYSTEM_WORDS
    vertex = [0] * VERTEX_WORDS
    value_re = re.compile(r"^0x[0-9a-fA-F]{8}$")
    index_re = re.compile(r"^0x[0-9a-fA-F]+$")
    range_re = re.compile(
        r"^(0x[0-9a-fA-F]+)\.\.(0x[0-9a-fA-F]+)$"
    )

    with path.open(newline="", encoding="utf-8") as source:
        for row in csv.DictReader(source, delimiter="\t"):
            block = row["block"]
            source_index = row["source_index"]
            value_text = row["normal_value"]
            if block not in {"SYSTEM", "VERTEX"} or not value_re.match(
                value_text
            ):
                continue
            value = int(value_text, 16)
            match = range_re.match(source_index)
            if match:
                if block != "SYSTEM":
                    raise ValueError(f"unexpected vertex range {source_index}")
                first, last = (int(item, 16) for item in match.groups())
                system[first : last + 1] = [value] * (last - first + 1)
                continue
            if not index_re.match(source_index):
                continue
            index = int(source_index, 16)
            if block == "SYSTEM":
                system[index] = value
            else:
                vertex[index - 0x2D4] = value
    return system, vertex


def parse_bdu_oracle(path: Path) -> list[int]:
    source = path.read_text(encoding="utf-8")
    match = re.search(
        r"static\s+const\s+uint32_t\s+bdu_state\s*\[\s*203\s*\]"
        r"\s*=\s*\{(.*?)\};",
        source,
        re.DOTALL,
    )
    if not match:
        raise ValueError(f"could not find bdu_state[203] in {path}")
    words = [
        int(item, 16)
        for item in re.findall(r"0x[0-9a-fA-F]{8}", match.group(1))
    ]
    if len(words) != BDU_WORDS:
        raise ValueError(f"expected {BDU_WORDS} BDU words, found {len(words)}")
    return words


def parse_ifb_init_ledger(path: Path) -> list[int]:
    words: list[int] = []
    value_re = re.compile(r"^0x[0-9a-fA-F]{8}$")

    with path.open(newline="", encoding="utf-8") as source:
        for expected_index, row in enumerate(
            csv.DictReader(source, delimiter="\t")
        ):
            if int(row["word_index"]) != expected_index:
                raise ValueError(
                    f"ifb_init ledger index {row['word_index']} at row "
                    f"{expected_index}"
                )
            if not value_re.match(row["cpu_word"]):
                raise ValueError(
                    f"invalid ifb_init word {row['cpu_word']!r}"
                )
            if row["trust"] != "proved":
                raise ValueError(
                    f"unproved ifb_init word {expected_index}"
                )
            words.append(int(row["cpu_word"], 16))

    if len(words) != IFB_INIT_WORDS:
        raise ValueError(
            f"expected {IFB_INIT_WORDS} ifb_init words, found {len(words)}"
        )
    return words


def validate_ifb_init_frames(words: list[int]) -> None:
    contents = (
        (0x540101FF, None),
        (0x617FFFFF, 0x7FFFFF),
        (0x6301FFFF, 0x01FFFF),
        (0x64083FFF, 0x083FFF),
    )
    for (offset, frame_words), (first_word, sparse_mask) in zip(
        IFB_INIT_FRAMES, contents
    ):
        payload_words = frame_words - 1
        header = words[offset]
        if header != 0x00400000 | payload_words:
            raise AssertionError(
                f"ifb_init frame at {offset}: header 0x{header:08x}"
            )
        if words[offset + 1] != first_word:
            raise AssertionError(
                f"ifb_init frame at {offset}: first Cougar word "
                f"0x{words[offset + 1]:08x}"
            )
        if sparse_mask is not None and 1 + sparse_mask.bit_count() != payload_words:
            raise AssertionError(
                f"ifb_init frame at {offset}: sparse mask/count mismatch"
            )
    if sum(frame_words for _, frame_words in IFB_INIT_FRAMES) != len(words):
        raise AssertionError("ifb_init frames do not close at word 63")


def canonical_target(
    width: int = 1280, height: int = 1024, stride: int = 2048
) -> dict[str, int]:
    cougars = 2
    surface_bytes = stride * height
    image_span = surface_bytes * 4
    image1 = align(image_span, 0x1000)
    overlay0 = align(image1 + image_span, 0x1000)
    overlay1 = align(overlay0 + surface_bytes, 0x1000)
    depth = align(overlay1 + surface_bytes, 0x1000)
    stencil = align(depth + image_span, 0x1000)
    invalid = align(stencil + surface_bytes, 0x1000)
    global_offset = align(invalid + surface_bytes, cougars * TILE_BYTES)

    per_cougar_offset = global_offset // cougars
    per_width = (width + cougars - 1) // cougars
    pitch32 = (per_width + 31) // 32
    pitch64 = (per_width + 63) // 64
    rows = (height + 31) // 32
    color_per_cougar = pitch32 * rows * TILE_BYTES
    accum_per_cougar = pitch64 * rows * TILE_BYTES
    pixel_pb = (pitch32 << 16) | (per_cougar_offset >> 14)
    accum_pb = (pitch64 << 16) | (
        (per_cougar_offset + color_per_cougar) // TILE_BYTES
    )

    return {
        "width": width,
        "height": height,
        "global_byte_offset": global_offset,
        "per_cougar_byte_offset": per_cougar_offset,
        "color_bytes_per_cougar": color_per_cougar,
        "accum_bytes_per_cougar": accum_per_cougar,
        "total_bytes": (color_per_cougar + accum_per_cougar) * cougars,
        "pitch32": pitch32,
        "pitch64": pitch64,
        "tile_rows": rows,
        "pixel_pitch_base": pixel_pb,
        "accum_pitch_base": accum_pb,
    }


def rebase_target(
    source: dict[str, int], global_offset: int
) -> dict[str, int]:
    target = source.copy()
    per_cougar_offset = global_offset // 2

    target["global_byte_offset"] = global_offset
    target["per_cougar_byte_offset"] = per_cougar_offset
    target["pixel_pitch_base"] = (
        target["pitch32"] << 16
    ) | (per_cougar_offset >> 14)
    target["accum_pitch_base"] = (
        target["pitch64"] << 16
    ) | (
        (per_cougar_offset + target["color_bytes_per_cougar"])
        // TILE_BYTES
    )
    return target


def dynamic_words(
    target: dict[str, int], display: bool = False, image1: bool = False
) -> list[int]:
    width, height = target["width"], target["height"]
    pixel_pb = target["pixel_pitch_base"]
    accum_pb = target["accum_pitch_base"]
    # Explicit DRAW/READ pixel-buffer base enables (0x80|0x2000) are set only
    # for a private pbuffer; a display target keeps the 0x104 selector pair
    # alone and emits no base frame at all.
    color_mode = 0x02000104 if display else 0x02002184
    if display and image1:
        color_mode |= 0x01000000

    words = [
        0x0040000E,
        0x5B000002,
        0x5A000000,
        0x640001FF,
        (height - 1) << 16,
        0x00000001,
        0x00000000,
        (width - 1) | ((height - 1) << 16),
        0x00000000,
        0x00000000,
        0x00000000,
        0x00000000,
        0x00030000,
        0x5A000001,
        0x5B000001,
        0x00400008,
        0x5B000002,
        0x5A000000,
        0x64000200,
        color_mode,
        0x63008000,
        0xFFFFFFFF,
        0x5A000001,
        0x5B000001,
    ]
    expected = DISPLAY_DYNAMIC_WORDS
    if not display:
        words.extend([0x00400015, 0x5B000002, 0x5A000000])
        for cougar in range(2):
            select = 0x54FF0300 | (1 << cougar)
            words.extend(
                [
                    select,
                    0x64000C00,
                    accum_pb,
                    pixel_pb,
                    select,
                    0x64080200,
                    color_mode,
                    pixel_pb,
                ]
            )
        words.extend([0x54C00303, 0x5A000001, 0x5B000001])
        expected = DYNAMIC_WORDS
    if len(words) != expected:
        raise AssertionError(f"dynamic oracle has {len(words)} words")
    return words


def first_use_words(
    system: list[int],
    bdu: list[int],
    vertex: list[int],
    target: dict[str, int],
    display: bool = False,
    image1: bool = False,
) -> list[int]:
    clip = dynamic_words(target, display, image1)[:15]
    color_target = dynamic_words(target, display, image1)[15:]
    words = list(clip)
    words += [0x004002C2, 0x5B000002, 0x5A000000]
    words += system
    words += [0x5A000001, 0x5B000001]
    words += [0x48000000]
    words += bdu
    words += [0x10800382]
    words += vertex
    # The virgin SYSTEM image restores its literal 1024x1024 clip highs.
    # Re-emit the live drawable clip before colour/target state.
    words += clip
    words += color_target
    expected = DISPLAY_FIRST_USE_WORDS if display else FIRST_USE_WORDS
    if len(words) != expected:
        raise AssertionError(f"first-use oracle has {len(words)} words")
    return words


def pbuffer_clear_words(
    target: dict[str, int],
    clear_color: int = 0xFF000000,
    color_write_mask: int = 0xFFFFFFFF,
    display: bool = False,
    image1: bool = False,
    clear_depth: bool = False,
    color: bool = True,
    clear_depth_value: int = 0xFFFFFF00,
    stencil_word: int = 0x00000000,
) -> list[int]:
    clear_mode = 0x02000004 if display else 0x02000084
    if display and image1:
        clear_mode |= 0x01000000
    words = [
        0x00400017,
        0x5B000002,
        0x5A000000,
        0x54FF00FF,
        0x5C0000FF,
        0x61081001,
        0x00000000,
        clear_depth_value if clear_depth else 0x00000000,
        clear_color if color else 0x00000000,
        0x6300C280,
        0x80000000 if clear_depth else 0x00000000,
        # CG_STEN: ABI 1.34 puts (value | mask << 8) here.  Zero is the
        # vendor's no-stencil arm, which write-protects the planes.
        stencil_word,
        0x00330000,
        color_write_mask if color else 0x00000000,
        0x64000303,
        0x00000000,
        0x00000000,
        0x00030000,
        clear_mode,
        0x11000000,
        0x00000000,
        (target["height"] << 16) | target["width"],
        0x5A000001,
        0x5B000001,
    ]
    if len(words) != PBUFFER_CLEAR_WORDS:
        raise AssertionError(f"pbuffer clear oracle has {len(words)} words")
    return words


def depthvis_reset_words(alpha_depth_control: int = 0x80000000) -> list[int]:
    words = [
        0x00400006,
        0x5B000002,
        0x5A000000,
        0x63000080,
        alpha_depth_control | 0x00F00000,
        0x5A000001,
        0x5B000001,
    ]
    if len(words) != DEPTHVIS_RESET_WORDS:
        raise AssertionError(
            f"depth-visibility reset oracle has {len(words)} words"
        )
    return words


def fragment_flush_words(num_cougars: int = 2) -> list[int]:
    if not 1 <= num_cougars <= 8:
        raise ValueError("num_cougars must be in range 1..8")
    cougar_mask = (1 << num_cougars) - 1
    words = [
        0x00400008,
        0x5B000002,
        0x5A000000,
        0x54FF0000 | (cougar_mask << 8) | cougar_mask,
        0x4170108C,
        0x00000000,
        0x00010001,
        0x5A000001,
        0x5B000001,
    ]
    if len(words) != FRAGMENT_FLUSH_WORDS:
        raise AssertionError(
            f"fragment flush oracle has {len(words)} words"
        )
    return words


def swap_words(buffer: int, width: int = 1280, height: int = 1024) -> list[int]:
    if buffer not in {0, 1}:
        raise ValueError("swap buffer must be 0 or 1")
    if not 1 <= width <= 0xFFFF or not 1 <= height <= 0xFFFF:
        raise ValueError("swap extent is outside the packet encoding")
    words = [
        0x00400006,
        0x5B000002,
        0x5A000000,
        0x64000002,
        0x00000000,
        0x5A000001,
        0x5B000001,
        0x00400009,
        0x5B000002,
        0x5A000000,
        0x51000000,
        0x13010000 | (buffer << 8),
        0x00000000,
        (height << 16) | width,
        0x5C0000FF,
        0x5A000001,
        0x5B000001,
    ]
    if len(words) != SWAP_WORDS:
        raise AssertionError(f"swap oracle has {len(words)} words")
    return words


def readback_words(
    target: dict[str, int],
    x: int,
    y: int,
    width: int = 1,
    height: int = 1,
    *,
    display: bool = False,
    depth: bool = False,
    stencil: bool = False,
) -> list[int]:
    if (
        width < 1
        or height < 1
        or width > 0xFFFF
        or height > 0xFFFF
        or not 0 <= x <= target["width"] - width
        or not 0 <= y <= target["height"] - height
    ):
        raise ValueError("readback coordinate is outside the target")
    source = ((target["height"] - 1 - y) << 16) | x
    setup = [
        0x00400004,
        0x5B000002,
        0x5A000000,
        0x53000000,
        0x54FF00FF,
        0x00400004,
        0x61000001,
        0x00201000,
        0x5A000001,
        0x5B000001,
        0x00400002,
        0x5B000002,
        0x5A000000,
        0x00400010,
        0x54C00303 if display else 0x54C0FF03,
        0x5C0000FF,
        0x64080200,
        0x02000104 if display else 0x02002184,
        0 if display else target["pixel_pitch_base"],
        0x51000000,
        0x51000000,
        0x51000000,
        0x51000000,
        # 0x4B......02: B selects the buffer.  1 colour, 3 depth, 4 stencil,
        # read out of __TCReadPixels@0013cf4c -- depth and stencil differ only
        # in that nibble.
        0x44001002
        if stencil
        else (0x43001002 if depth else 0x41F08002),
        source,
        (height << 16) | width,
        0x51000000,
        0x51000000,
        0x51000000,
        0x51000000,
    ]
    close = [0x00400002, 0x5A000001, 0x5B000001]
    if len(setup) != READBACK_SETUP_WORDS:
        raise AssertionError(f"readback setup oracle has {len(setup)} words")
    if len(close) != READBACK_CLOSE_WORDS:
        raise AssertionError(f"readback close oracle has {len(close)} words")
    return setup + close


def execute_address_words(
    segment0: bytes, function_ids: tuple[int, ...] = (0x10,) * 5
) -> list[int]:
    if len(function_ids) != EXEC_FUNCTION_COUNT:
        raise ValueError("execute table requires five function IDs")
    words = [0x13C00001, 0x00000000]
    for slot, function_id in enumerate(function_ids):
        first = function_id * EXEC_INSN_WORDS * 4
        second = first + EXEC_SECOND_HALF_BYTES
        if second + EXEC_INSN_WORDS * 4 > len(segment0):
            raise ValueError("execute function lies outside segment 0")
        words.append(0xA0000001 | ((0x28 + slot) << 12))
        words.extend(
            struct.unpack_from(f"<{EXEC_INSN_WORDS}I", segment0, first)
        )
        words.append(0xA0000001 | ((0x68 + slot) << 12))
        words.extend(
            struct.unpack_from(f"<{EXEC_INSN_WORDS}I", segment0, second)
        )
    if len(words) != EXEC_ADDRESS_WORDS:
        raise AssertionError(f"execute-table oracle has {len(words)} words")
    return words


def copy_words(
    target: dict[str, int],
    src_x: int,
    src_y: int,
    dst_x: int,
    dst_y: int,
    width: int,
    height: int,
    *,
    display: bool = False,
) -> list[int]:
    """The ABI 1.45 native copy stream, derived INDEPENDENTLY of the C
    builder from the RE record (docs/12-buffers-and-presentation.md section 12.8): the vendor's default pixel pipeline block, the raster position
    (dest - 0.5) * 4096, the geometry control the READ frame proves, then the
    12-word ICDCopyPixels frame with the 2048-anchored float destination and
    the unit-zoom direction selector of ICDCopyPixels@0001e043..e329.
    Coordinates are top-origin device rows, the builder's contract."""
    for x, y in ((src_x, src_y), (dst_x, dst_y)):
        if (
            width < 1
            or height < 1
            or not 0 <= x <= target["width"] - width
            or not 0 <= y <= target["height"] - height
        ):
            raise ValueError("copy coordinate is outside the target")
    src_gl_y = target["height"] - src_y - height
    dst_gl_y = target["height"] - dst_y - height
    ddx = src_x - dst_x
    ddy = src_gl_y - dst_gl_y
    if abs(ddx) >= width or abs(ddy) >= height:
        direction = 0x8
    elif ddy > 0:
        direction = 0x8
    elif ddy < 0 or ddx > 0:
        direction = 0x2
    elif ddx < 0:
        direction = 0x7
    else:
        direction = 0
    sx = src_x + width - 1 if direction & 0x4 else src_x
    sy = src_y + height - 1 if direction & 0x8 else src_y

    def f32(value: float) -> int:
        return struct.unpack("<I", struct.pack("<f", value))[0]

    words = [
        0x00400004,
        0x5B000002,
        0x5A000000,
        0x53000000,
        0x54FF00FF,
        0x00400003,
        0x61000006,
        # CG_VPXOFF/VPYOFF: (dest - 0.5) at the 2048 scale -- this stack's
        # GCR-bit-1-CLEAR convention, measured pixel-exact  (the
        # 4096 form of the RHEL3 transcription landed at 2*dest-1).
        (dst_x * 2048 - 1024) & 0xFFFFFFFF,
        (dst_gl_y * 2048 - 1024) & 0xFFFFFFFF,
        0x00400003,
        0x61080001,
        0x00201000,
        0x00000000,
        0x00400002,
        0x5A000001,
        0x5B000001,
        0x00400002,
        0x5B000002,
        0x5A000000,
        0x0040000B,
        0x54C00303 if display else 0x54C0FF03,
        0x5C0000FF,
        0x64080A00,
        0x02000104 if display else 0x02002184,
        0 if display else target["pixel_pitch_base"],
        0 if display else target["pixel_pitch_base"],
        0x33F01300 | direction,
        # Direct offscreen COPY measurements bracketed the reverse-walk
        # destination between 2048 and 2048+extent, at half the extent.
        f32(2048.0 + width / 2 if direction & 0x1 else 2048.0),
        f32(2048.0 + height / 2 if direction & 0x2 else 2048.0),
        (height << 16) | width,
        sx | (sy << 16),
        # the viewport-origin restore (-0.5 * 2048 both axes)
        0x00400003,
        0x61000006,
        0xFFFFFC00,
        0xFFFFFC00,
        0x00400002,
        0x5A000001,
        0x5B000001,
    ]
    if len(words) != COPY_WORDS:
        raise AssertionError(f"copy oracle has {len(words)} words")
    return words


def parse_tcat_segment0(path: Path) -> bytes:
    data = path.read_bytes()
    if len(data) < 24 or data[:4] != b"TCAT":
        raise ValueError(f"{path} is not a TCAT container")
    (n_init,) = struct.unpack_from("<I", data, 4)
    offset = 8 + n_init * 4
    if offset + 16 > len(data) or data[offset : offset + 4] != b"TCAT":
        raise ValueError(f"{path} has a malformed second TCAT header")
    _, _, counts = struct.unpack_from("<III", data, offset + 4)
    segment_count = counts & 0xFF
    offset += 16
    segment0 = None
    for _ in range(segment_count):
        if offset + 16 > len(data):
            raise ValueError(f"{path} has a truncated segment header")
        segment_id, _, _, units = struct.unpack_from("<IIII", data, offset)
        offset += 16
        code_bytes = units * 32
        if offset + code_bytes > len(data):
            raise ValueError(f"{path} has truncated segment {segment_id}")
        if segment_id == 0:
            segment0 = data[offset : offset + code_bytes]
        offset += code_bytes
    if offset != len(data) or segment0 is None:
        raise ValueError(f"{path} has an invalid segment layout")
    return segment0


def parse_metadata(stderr: bytes) -> dict[str, int]:
    result: dict[str, int] = {}
    for key, value in re.findall(rb"([a-z0-9_]+)=([0-9a-fA-F]+)", stderr):
        text = value.decode()
        result[key.decode()] = (
            int(text, 16)
            if any(char in "abcdefABCDEF" for char in text)
            or key
            in {
                b"global_byte_offset",
                b"per_cougar_byte_offset",
                b"color_bytes_per_cougar",
                b"accum_bytes_per_cougar",
                b"total_bytes",
                b"pixel_pitch_base",
                b"accum_pitch_base",
            }
            else int(text)
        )
    return result


def run_dump(
    executable: Path, mode: str | None, argument: Path | None = None
) -> tuple[list[int], bytes]:
    command = [str(executable)]
    if mode:
        command.append(mode)
    if argument:
        command.append(str(argument))
    completed = subprocess.run(command, check=True, capture_output=True)
    if len(completed.stdout) % 4:
        raise ValueError("builder output is not a whole number of words")
    words = list(struct.unpack(f"<{len(completed.stdout) // 4}I", completed.stdout))
    return words, completed.stderr


def compare(label: str, actual: list[int], expected: list[int]) -> None:
    if len(actual) != len(expected):
        raise AssertionError(
            f"{label}: expected {len(expected)} words, got {len(actual)}"
        )
    mismatches = [
        (index, got, want)
        for index, (got, want) in enumerate(zip(actual, expected))
        if got != want
    ]
    if mismatches:
        index, got, want = mismatches[0]
        raise AssertionError(
            f"{label}: {len(mismatches)} mismatch(es); first at word {index}: "
            f"builder 0x{got:08x}, oracle 0x{want:08x}"
        )


def oracle_ledger(drm_root: Path, name: str, research_name: str) -> Path:
    """Locate an oracle ledger.

    The ledgers live beside the tests so this checker runs against a clone of
    the driver alone.  The reverse-engineering tree is still consulted as a
    fallback, so a working copy that has it keeps using the original file.
    """
    local = drm_root / "tests" / "data" / name
    if local.exists():
        return local
    return drm_root.parent / "findings" / "phase7_dri" / research_name


def main() -> int:
    drm_root = Path(__file__).resolve().parents[1]
    project_root = drm_root.parent
    executable = (
        Path(sys.argv[1]).resolve()
        if len(sys.argv) > 1
        else drm_root / "tests" / "wc3d_bootstrap_dump"
    )
    system, vertex = parse_sparse_ledger(
        oracle_ledger(drm_root, "kernel_3d_bootstrap_sparse_state.tsv",
                      "kernel_3d_bootstrap_sparse_state.tsv")
    )
    bdu = parse_bdu_oracle(drm_root / "tests" / "wc3dtest.c")
    ifb_init = parse_ifb_init_ledger(
        oracle_ledger(drm_root, "kernel_3d_ifb_init_orphan_words.tsv",
                      "kernel_3d_ifb_init_orphan_words_2026-07-26.tsv")
    )
    validate_ifb_init_frames(ifb_init)
    target = canonical_target()
    display_target = canonical_target()
    rebased_target = rebase_target(target, 0x00800000)
    small_target = rebase_target(canonical_target(256, 128, 256), 0x02000000)
    expected_first = first_use_words(system, bdu, vertex, target)
    expected_display_first = first_use_words(
        system, bdu, vertex, display_target, display=True
    )
    expected_display_dynamic = dynamic_words(display_target, display=True)
    expected_display_clear = pbuffer_clear_words(display_target, display=True)
    expected_display_masked_clear = pbuffer_clear_words(
        display_target,
        clear_color=0x44332211,
        color_write_mask=0xFF00FF00,
        display=True,
    )
    expected_display_depth_clear = pbuffer_clear_words(
        display_target, display=True, clear_depth=True
    )
    expected_display_depth_only = pbuffer_clear_words(
        display_target,
        display=True,
        clear_depth=True,
        color=False,
        clear_depth_value=0x7FFFFF80,
    )
    expected_display_clear_image1 = pbuffer_clear_words(
        display_target, display=True, image1=True
    )
    expected_display_first_image1 = first_use_words(
        system,
        bdu,
        vertex,
        display_target,
        display=True,
        image1=True,
    )
    expected_display_dynamic_image1 = dynamic_words(
        display_target, display=True, image1=True
    )
    expected_display_first_clear_image1 = (
        expected_display_first_image1
        + expected_display_clear_image1
        + expected_display_dynamic_image1
    )
    expected_dynamic = dynamic_words(target)
    expected_rebased_dynamic = dynamic_words(rebased_target)
    expected_small_dynamic = dynamic_words(small_target)
    expected_small_readback = readback_words(
        small_target, 112, 48, 32, 32
    )
    expected_pbuffer_clear = pbuffer_clear_words(target)
    expected_first_clear = (
        expected_first + expected_pbuffer_clear + expected_dynamic
    )
    expected_depthvis_reset = depthvis_reset_words()
    expected_fragment_flush = fragment_flush_words()
    expected_swap_image0 = swap_words(0)
    expected_swap_image1 = swap_words(1)
    expected_first_clear_depthvis = (
        expected_first_clear + expected_depthvis_reset
    )
    expected_ifb_init_first = ifb_init + expected_first
    expected_readback = readback_words(target, 640, 512)
    expected_readback_16 = readback_words(target, 632, 504, 16, 16)
    expected_readback_1280x16 = readback_words(target, 0, 504, 1280, 16)
    expected_copy_16 = copy_words(target, 112, 48, 300, 200, 16, 16)
    expected_copy_up_16 = copy_words(target, 100, 100, 100, 92, 16, 16)
    expected_copy_right_16 = copy_words(target, 100, 100, 108, 100, 16, 16)
    expected_display_copy_16 = copy_words(
        display_target, 112, 48, 300, 200, 16, 16, display=True
    )
    # ICDCopyPixels' independent draw/read bases, with Solaris' separate
    # draw-explicit (0x80) and read-explicit (0x2000) switches. The source is
    # a rebased 256x128 pbuffer; the destination is the 1280x1024 display.
    # Equal x/y is still a disjoint copy, so the source anchor is bottom-left.
    expected_present_copy_16 = copy_words(
        display_target, 112, 48, 112, 48, 16, 16, display=True
    )
    expected_present_copy_16[20] = 0x54C0FF03
    expected_present_copy_16[23] = 0x02002104
    expected_present_copy_16[25] = small_target["pixel_pitch_base"]
    expected_present_copy_16[26] = 0x33F01308
    expected_present_copy_16[30] = 112 | (63 << 16)
    expected_present_copy_image1_16 = expected_present_copy_16.copy()
    # ICDCopyPixels corrects read selector 1 -> 2 when source/destination
    # drawable physical-image flags differ (xor 0x300), not only bit 24.
    expected_present_copy_image1_16[23] = 0x03002204
    if (expected_copy_16[26] & 0xF, expected_copy_up_16[26] & 0xF,
            expected_copy_right_16[26] & 0xF) != (0x8, 0x2, 0x7):
        raise AssertionError("copy direction selector lost its three arms")
    expected_display_depth_readback_16 = readback_words(
        display_target, 632, 504, 16, 16, display=True, depth=True
    )
    # ABI 1.34.  Value 0x5a through a 0xff write-enable mask is CG_STEN 0xff5a.
    expected_display_stencil_clear = pbuffer_clear_words(
        display_target, display=True, clear_depth=True, stencil_word=0xFF5A
    )
    expected_display_stencil_readback_16 = readback_words(
        display_target, 0, 0, 16, 16, display=True, stencil=True
    )
    synthetic_segment = bytes(
        (index * 37 + 11) & 0xFF for index in range(0xC00)
    )
    expected_exec = execute_address_words(synthetic_segment)
    actual_exec, exec_metadata_raw = run_dump(
        executable, "execute-address-table"
    )
    expected_first_clear_depthvis_exec = (
        expected_first_clear_depthvis + expected_exec
    )
    (
        actual_first_clear_depthvis_exec,
        first_clear_depthvis_exec_metadata_raw,
    ) = run_dump(executable, "first-use-clear-depthvis-exec")
    actual_firmware_exec = None
    firmware_exec_metadata_raw = None
    firmware_path = project_root / "findings" / "jfb.ucode"
    if firmware_path.exists():
        segment0 = parse_tcat_segment0(firmware_path)
        expected_firmware_exec = execute_address_words(segment0)
        with tempfile.NamedTemporaryFile() as raw_segment:
            raw_segment.write(segment0)
            raw_segment.flush()
            (
                actual_firmware_exec,
                firmware_exec_metadata_raw,
            ) = run_dump(
                executable,
                "execute-address-table",
                Path(raw_segment.name),
            )
        compare(
            "actual-firmware execute-address table",
            actual_firmware_exec,
            expected_firmware_exec,
        )

    actual_first, first_metadata_raw = run_dump(executable, None)
    actual_dynamic, dynamic_metadata_raw = run_dump(executable, "dynamic")
    actual_rebased_dynamic, rebased_dynamic_metadata_raw = run_dump(
        executable, "rebased-dynamic"
    )
    actual_small_dynamic, small_dynamic_metadata_raw = run_dump(
        executable, "small-dynamic"
    )
    actual_small_readback, small_readback_metadata_raw = run_dump(
        executable, "small-readback-32x32"
    )
    actual_pbuffer_clear, pbuffer_clear_metadata_raw = run_dump(
        executable, "pbuffer-clear"
    )
    actual_first_clear, first_clear_metadata_raw = run_dump(
        executable, "first-use-clear"
    )
    actual_depthvis_reset, depthvis_reset_metadata_raw = run_dump(
        executable, "depthvis-reset"
    )
    actual_fragment_flush, fragment_flush_metadata_raw = run_dump(
        executable, "fragment-flush"
    )
    actual_swap_image0, swap_image0_metadata_raw = run_dump(
        executable, "swap-image0"
    )
    actual_swap_image1, swap_image1_metadata_raw = run_dump(
        executable, "swap-image1"
    )
    (
        actual_first_clear_depthvis,
        first_clear_depthvis_metadata_raw,
    ) = run_dump(executable, "first-use-clear-depthvis")
    actual_ifb_init, ifb_init_metadata_raw = run_dump(
        executable, "ifb-init"
    )
    actual_ifb_init_first, ifb_init_first_metadata_raw = run_dump(
        executable, "ifb-init-first"
    )
    actual_ifb_init_frames = [
        run_dump(executable, f"ifb-init-frame-{index}")
        for index in range(len(IFB_INIT_FRAMES))
    ]
    actual_readback, readback_metadata_raw = run_dump(
        executable, "readback-1x1"
    )
    actual_readback_16, readback_16_metadata_raw = run_dump(
        executable, "readback-16x16"
    )
    actual_readback_1280x16, readback_1280x16_metadata_raw = run_dump(
        executable, "readback-1280x16"
    )
    actual_copy_16, _ = run_dump(executable, "copy-16x16")
    actual_copy_up_16, _ = run_dump(executable, "copy-up-16x16")
    actual_copy_right_16, _ = run_dump(executable, "copy-right-16x16")
    actual_copy_zoom_overlap_16, _ = run_dump(
        executable, "copy-zoom-overlap-16x16"
    )
    actual_copy_neg_both_16, _ = run_dump(executable, "copy-neg-both-16x16")
    actual_display_copy_16, _ = run_dump(executable, "display-copy-16x16")
    actual_present_copy_16, _ = run_dump(executable, "present-copy-16x16")
    actual_present_copy_image1_16, _ = run_dump(
        executable, "present-copy-image1-16x16"
    )
    (
        actual_display_depth_readback_16,
        display_depth_readback_16_metadata_raw,
    ) = run_dump(executable, "display-depth-readback-16x16")
    actual_display_first, display_first_metadata_raw = run_dump(
        executable, "display-first-use"
    )
    actual_display_dynamic, display_dynamic_metadata_raw = run_dump(
        executable, "display-dynamic"
    )
    actual_display_clear, display_clear_metadata_raw = run_dump(
        executable, "display-clear"
    )
    (
        actual_display_masked_clear,
        display_masked_clear_metadata_raw,
    ) = run_dump(executable, "display-masked-clear")
    (
        actual_display_depth_clear,
        display_depth_clear_metadata_raw,
    ) = run_dump(executable, "display-depth-clear")
    (
        actual_display_depth_only,
        display_depth_only_metadata_raw,
    ) = run_dump(executable, "display-depth-only")
    (
        actual_display_stencil_clear,
        display_stencil_clear_metadata_raw,
    ) = run_dump(executable, "display-stencil-clear")
    (
        actual_display_stencil_readback_16,
        display_stencil_readback_16_metadata_raw,
    ) = run_dump(executable, "display-stencil-readback-16x16")
    (
        actual_display_clear_image1,
        display_clear_image1_metadata_raw,
    ) = run_dump(executable, "display-clear-image1")
    (
        actual_display_first_clear_image1,
        display_first_clear_image1_metadata_raw,
    ) = run_dump(executable, "display-first-clear-image1")
    compare("first-use", actual_first, expected_first)
    compare("dynamic", actual_dynamic, expected_dynamic)
    compare("copy-16x16", actual_copy_16, expected_copy_16)
    compare("copy-up-16x16", actual_copy_up_16, expected_copy_up_16)
    compare("copy-right-16x16", actual_copy_right_16, expected_copy_right_16)
    expected_zoom_overlap = expected_copy_right_16.copy()
    expected_zoom_overlap[27] = struct.unpack("<I", struct.pack("<f", 2064.0))[0]
    expected_zoom_overlap[11] = 0x00201800
    expected_zoom_overlap[9:9] = [0x00400003, 0x61000C00, 0x00100000, 0x00080000]
    expected_zoom_overlap[39:39] = [0x00400003, 0x61000C00, 0x00080000, 0x00080000]
    compare("copy-zoom-overlap-16x16", actual_copy_zoom_overlap_16,
            expected_zoom_overlap)
    expected_neg_both = copy_words(target, 100, 100, 300, 200, 16, 16)
    expected_neg_both[8] = ((target["height"] - 200 - 32) * 2048 - 1024) & 0xffffffff
    expected_neg_both[26] = 0x33F0130B
    expected_neg_both[27:29] = [
        struct.unpack("<I", struct.pack("<f", 2064.0))[0]
    ] * 2
    expected_neg_both[11] = 0x00201800
    expected_neg_both[9:9] = [0x00400003, 0x61000C00,
                               0x00100000, 0x00100000]
    expected_neg_both[39:39] = [0x00400003, 0x61000C00,
                                 0x00080000, 0x00080000]
    compare("copy-neg-both-16x16", actual_copy_neg_both_16,
            expected_neg_both)
    compare(
        "display-copy-16x16", actual_display_copy_16, expected_display_copy_16
    )
    compare("present-copy-16x16", actual_present_copy_16, expected_present_copy_16)
    compare("present-copy-image1-16x16", actual_present_copy_image1_16,
            expected_present_copy_image1_16)
    compare(
        "descriptor-covered rebased dynamic target",
        actual_rebased_dynamic,
        expected_rebased_dynamic,
    )
    compare(
        "bounded 256x128 dynamic target",
        actual_small_dynamic,
        expected_small_dynamic,
    )
    compare(
        "bounded 256x128 target readback 32x32",
        actual_small_readback,
        expected_small_readback,
    )
    compare("pbuffer clear", actual_pbuffer_clear, expected_pbuffer_clear)
    compare(
        "first-use plus pbuffer clear and target restore",
        actual_first_clear,
        expected_first_clear,
    )
    compare(
        "depth-visibility reset",
        actual_depthvis_reset,
        expected_depthvis_reset,
    )
    compare(
        "fragment flush/read",
        actual_fragment_flush,
        expected_fragment_flush,
    )
    compare("swap IMAGE0", actual_swap_image0, expected_swap_image0)
    compare("swap IMAGE1", actual_swap_image1, expected_swap_image1)
    compare(
        "first-use plus clear, restore, and depth-visibility reset",
        actual_first_clear_depthvis,
        expected_first_clear_depthvis,
    )
    compare("ifb_init orphan", actual_ifb_init, ifb_init)
    compare(
        "ifb_init plus first-use",
        actual_ifb_init_first,
        expected_ifb_init_first,
    )
    for index, ((offset, frame_words), (actual, _)) in enumerate(
        zip(IFB_INIT_FRAMES, actual_ifb_init_frames)
    ):
        compare(
            f"ifb_init frame {index}",
            actual,
            ifb_init[offset : offset + frame_words],
        )
    compare("readback 1x1", actual_readback, expected_readback)
    compare("readback 16x16", actual_readback_16, expected_readback_16)
    compare(
        "readback 1280x16",
        actual_readback_1280x16,
        expected_readback_1280x16,
    )
    compare(
        "display-target depth readback 16x16",
        actual_display_depth_readback_16,
        expected_display_depth_readback_16,
    )
    compare(
        "display-target stencil clear",
        actual_display_stencil_clear,
        expected_display_stencil_clear,
    )
    compare(
        "display-target stencil readback 16x16",
        actual_display_stencil_readback_16,
        expected_display_stencil_readback_16,
    )
    compare(
        "display-target first-use", actual_display_first, expected_display_first
    )
    compare(
        "display-target dynamic",
        actual_display_dynamic,
        expected_display_dynamic,
    )
    compare(
        "display-target clear", actual_display_clear, expected_display_clear
    )
    compare(
        "display-target masked RGBA clear",
        actual_display_masked_clear,
        expected_display_masked_clear,
    )
    compare(
        "display-target colour+depth clear",
        actual_display_depth_clear,
        expected_display_depth_clear,
    )
    compare(
        "display-target depth-only clear",
        actual_display_depth_only,
        expected_display_depth_only,
    )
    compare(
        "display-target IMAGE1 clear",
        actual_display_clear_image1,
        expected_display_clear_image1,
    )
    compare(
        "display-target IMAGE1 first clear",
        actual_display_first_clear_image1,
        expected_display_first_clear_image1,
    )
    compare("execute-address table", actual_exec, expected_exec)
    compare(
        "first-use plus clear, restore, depth visibility, and execute table",
        actual_first_clear_depthvis_exec,
        expected_first_clear_depthvis_exec,
    )

    metadata_cases = [
        ("first-use", first_metadata_raw, FIRST_USE_WORDS),
        ("dynamic", dynamic_metadata_raw, DYNAMIC_WORDS),
        (
            "pbuffer clear",
            pbuffer_clear_metadata_raw,
            PBUFFER_CLEAR_WORDS,
        ),
        (
            "first-use plus pbuffer clear and target restore",
            first_clear_metadata_raw,
            FIRST_USE_CLEAR_WORDS,
        ),
        (
            "depth-visibility reset",
            depthvis_reset_metadata_raw,
            DEPTHVIS_RESET_WORDS,
        ),
        (
            "fragment flush/read",
            fragment_flush_metadata_raw,
            FRAGMENT_FLUSH_WORDS,
        ),
        ("swap IMAGE0", swap_image0_metadata_raw, SWAP_WORDS),
        ("swap IMAGE1", swap_image1_metadata_raw, SWAP_WORDS),
        (
            "first-use plus clear, restore, and depth-visibility reset",
            first_clear_depthvis_metadata_raw,
            FIRST_USE_CLEAR_DEPTHVIS_WORDS,
        ),
        ("ifb_init", ifb_init_metadata_raw, IFB_INIT_WORDS),
        (
            "ifb_init plus first-use",
            ifb_init_first_metadata_raw,
            IFB_INIT_FIRST_WORDS,
        ),
        ("readback 1x1", readback_metadata_raw, READBACK_WORDS),
        ("readback 16x16", readback_16_metadata_raw, READBACK_WORDS),
        (
            "readback 1280x16",
            readback_1280x16_metadata_raw,
            READBACK_WORDS,
        ),
        (
            "display-target depth readback 16x16",
            display_depth_readback_16_metadata_raw,
            READBACK_WORDS,
        ),
        (
            "display-target first-use",
            display_first_metadata_raw,
            DISPLAY_FIRST_USE_WORDS,
        ),
        (
            "display-target dynamic",
            display_dynamic_metadata_raw,
            DISPLAY_DYNAMIC_WORDS,
        ),
        (
            "display-target clear",
            display_clear_metadata_raw,
            PBUFFER_CLEAR_WORDS,
        ),
        (
            "display-target masked RGBA clear",
            display_masked_clear_metadata_raw,
            PBUFFER_CLEAR_WORDS,
        ),
        (
            "display-target colour+depth clear",
            display_depth_clear_metadata_raw,
            PBUFFER_CLEAR_WORDS,
        ),
        (
            "display-target depth-only clear",
            display_depth_only_metadata_raw,
            PBUFFER_CLEAR_WORDS,
        ),
        (
            "display-target IMAGE1 clear",
            display_clear_image1_metadata_raw,
            PBUFFER_CLEAR_WORDS,
        ),
        (
            "display-target IMAGE1 first clear",
            display_first_clear_image1_metadata_raw,
            DISPLAY_FIRST_CLEAR_WORDS,
        ),
        ("execute-address table", exec_metadata_raw, EXEC_ADDRESS_WORDS),
        (
            "first-use plus clear, restore, depth visibility, and execute table",
            first_clear_depthvis_exec_metadata_raw,
            FIRST_USE_CLEAR_DEPTHVIS_EXEC_WORDS,
        ),
    ]
    if firmware_exec_metadata_raw is not None:
        metadata_cases.append(
            (
                "actual-firmware execute-address table",
                firmware_exec_metadata_raw,
                EXEC_ADDRESS_WORDS,
            )
        )
    metadata_cases.extend(
        (
            f"ifb_init frame {index}",
            actual_ifb_init_frames[index][1],
            frame_words,
        )
        for index, (_, frame_words) in enumerate(IFB_INIT_FRAMES)
    )
    for label, raw, expected_words in metadata_cases:
        metadata = parse_metadata(raw)
        for key, expected in target.items():
            if key in {"width", "height"}:
                continue
            if metadata.get(key) != expected:
                raise AssertionError(
                    f"{label} metadata {key}: builder "
                    f"{metadata.get(key)!r}, oracle 0x{expected:x}"
                )
        if metadata.get("words") != expected_words:
            raise AssertionError(
                f"{label} metadata words: builder {metadata.get('words')!r}, "
                f"oracle {expected_words}"
            )

    for label, raw, expected_target in (
        (
            "descriptor-covered rebased dynamic target",
            rebased_dynamic_metadata_raw,
            rebased_target,
        ),
        (
            "bounded 256x128 dynamic target",
            small_dynamic_metadata_raw,
            small_target,
        ),
    ):
        metadata = parse_metadata(raw)
        for key, expected in expected_target.items():
            if metadata.get(key) != expected:
                raise AssertionError(
                    f"{label} metadata {key}: builder "
                    f"{metadata.get(key)!r}, oracle 0x{expected:x}"
                )
        if metadata.get("words") != DYNAMIC_WORDS:
            raise AssertionError(
                f"{label} metadata words: builder "
                f"{metadata.get('words')!r}, oracle {DYNAMIC_WORDS}"
            )

    small_readback_metadata = parse_metadata(small_readback_metadata_raw)
    for key, expected in small_target.items():
        if small_readback_metadata.get(key) != expected:
            raise AssertionError(
                f"bounded 256x128 target readback metadata {key}: builder "
                f"{small_readback_metadata.get(key)!r}, oracle 0x{expected:x}"
            )
    if small_readback_metadata.get("words") != READBACK_WORDS:
        raise AssertionError(
            "bounded 256x128 target readback metadata words: builder "
            f"{small_readback_metadata.get('words')!r}, "
            f"oracle {READBACK_WORDS}"
        )

    first_bytes = struct.pack(f"<{len(actual_first)}I", *actual_first)
    dynamic_bytes = struct.pack(f"<{len(actual_dynamic)}I", *actual_dynamic)
    pbuffer_clear_bytes = struct.pack(
        f"<{len(actual_pbuffer_clear)}I", *actual_pbuffer_clear
    )
    first_clear_bytes = struct.pack(
        f"<{len(actual_first_clear)}I", *actual_first_clear
    )
    depthvis_reset_bytes = struct.pack(
        f"<{len(actual_depthvis_reset)}I", *actual_depthvis_reset
    )
    fragment_flush_bytes = struct.pack(
        f"<{len(actual_fragment_flush)}I", *actual_fragment_flush
    )
    swap_image0_bytes = struct.pack(
        f"<{len(actual_swap_image0)}I", *actual_swap_image0
    )
    swap_image1_bytes = struct.pack(
        f"<{len(actual_swap_image1)}I", *actual_swap_image1
    )
    first_clear_depthvis_bytes = struct.pack(
        f"<{len(actual_first_clear_depthvis)}I",
        *actual_first_clear_depthvis,
    )
    ifb_init_bytes = struct.pack(
        f"<{len(actual_ifb_init)}I", *actual_ifb_init
    )
    ifb_init_first_bytes = struct.pack(
        f"<{len(actual_ifb_init_first)}I", *actual_ifb_init_first
    )
    readback_bytes = struct.pack(
        f"<{len(actual_readback)}I", *actual_readback
    )
    readback_16_bytes = struct.pack(
        f"<{len(actual_readback_16)}I", *actual_readback_16
    )
    readback_1280x16_bytes = struct.pack(
        f"<{len(actual_readback_1280x16)}I", *actual_readback_1280x16
    )
    exec_bytes = struct.pack(f"<{len(actual_exec)}I", *actual_exec)
    display_first_bytes = struct.pack(
        f"<{len(actual_display_first)}I", *actual_display_first
    )
    display_dynamic_bytes = struct.pack(
        f"<{len(actual_display_dynamic)}I", *actual_display_dynamic
    )
    display_clear_bytes = struct.pack(
        f"<{len(actual_display_clear)}I", *actual_display_clear
    )
    display_clear_image1_bytes = struct.pack(
        f"<{len(actual_display_clear_image1)}I",
        *actual_display_clear_image1,
    )
    display_first_clear_image1_bytes = struct.pack(
        f"<{len(actual_display_first_clear_image1)}I",
        *actual_display_first_clear_image1,
    )
    first_clear_depthvis_exec_bytes = struct.pack(
        f"<{len(actual_first_clear_depthvis_exec)}I",
        *actual_first_clear_depthvis_exec,
    )
    firmware_exec_hash = (
        hashlib.sha256(
            struct.pack(
                f"<{len(actual_firmware_exec)}I", *actual_firmware_exec
            )
        ).hexdigest()
        if actual_firmware_exec is not None
        else "skipped"
    )
    frame_hashes = [
        hashlib.sha256(
            struct.pack(f"<{len(actual)}I", *actual)
        ).hexdigest()
        for actual, _ in actual_ifb_init_frames
    ]
    print(
        "PASS: first-use 1871/1871, dynamic, rebased dynamic, and "
        "bounded 256x128 dynamic 46/46, pbuffer clear 24/24, "
        "first-use+clear+restore 1941/1941, ifb_init 63/63, "
        "depthvis reset 7/7, fragment flush 9/9, "
        "swap IMAGE0/IMAGE1 17/17, "
        "first-use+clear+restore+depthvis 1948/1948, "
        "ifb_init frames 2/2+25/25+19/19+17/17, and "
        "ifb_init+first-use 1934/1934, readback 1x1, 16x16, 1280x16, "
        "bounded-target 32x32, "
        "and display-depth 16x16 33/33, execute-address table 92/92, and "
        "first-use+clear+restore+depthvis+execute 2040/2040, and "
        "display-target first-use 1849/1849, dynamic 24/24, "
        "colour, colour+depth, and depth-only clears 24/24, "
        "IMAGE1 first-clear 1897/1897 "
        "words match; "
        f"target=0x{target['global_byte_offset']:08x}+"
        f"0x{target['total_bytes']:08x}; "
        f"first_sha256={hashlib.sha256(first_bytes).hexdigest()} "
        f"dynamic_sha256={hashlib.sha256(dynamic_bytes).hexdigest()} "
        "pbuffer_clear_sha256="
        f"{hashlib.sha256(pbuffer_clear_bytes).hexdigest()} "
        "first_clear_sha256="
        f"{hashlib.sha256(first_clear_bytes).hexdigest()} "
        "depthvis_reset_sha256="
        f"{hashlib.sha256(depthvis_reset_bytes).hexdigest()} "
        "fragment_flush_sha256="
        f"{hashlib.sha256(fragment_flush_bytes).hexdigest()} "
        "swap_image0_sha256="
        f"{hashlib.sha256(swap_image0_bytes).hexdigest()} "
        "swap_image1_sha256="
        f"{hashlib.sha256(swap_image1_bytes).hexdigest()} "
        "first_clear_depthvis_sha256="
        f"{hashlib.sha256(first_clear_depthvis_bytes).hexdigest()} "
        f"ifb_init_sha256={hashlib.sha256(ifb_init_bytes).hexdigest()} "
        "ifb_init_first_sha256="
        f"{hashlib.sha256(ifb_init_first_bytes).hexdigest()} "
        "readback_1x1_sha256="
        f"{hashlib.sha256(readback_bytes).hexdigest()} "
        "readback_16x16_sha256="
        f"{hashlib.sha256(readback_16_bytes).hexdigest()} "
        "readback_1280x16_sha256="
        f"{hashlib.sha256(readback_1280x16_bytes).hexdigest()} "
        "display_first_sha256="
        f"{hashlib.sha256(display_first_bytes).hexdigest()} "
        "display_dynamic_sha256="
        f"{hashlib.sha256(display_dynamic_bytes).hexdigest()} "
        "display_clear_sha256="
        f"{hashlib.sha256(display_clear_bytes).hexdigest()} "
        "display_clear_image1_sha256="
        f"{hashlib.sha256(display_clear_image1_bytes).hexdigest()} "
        "display_first_clear_image1_sha256="
        f"{hashlib.sha256(display_first_clear_image1_bytes).hexdigest()} "
        "execute_address_sha256="
        f"{hashlib.sha256(exec_bytes).hexdigest()} "
        "first_clear_depthvis_exec_sha256="
        f"{hashlib.sha256(first_clear_depthvis_exec_bytes).hexdigest()} "
        f"firmware_execute_address_sha256={firmware_exec_hash} "
        + " ".join(
            f"ifb_init_frame{index}_sha256={digest}"
            for index, digest in enumerate(frame_hashes)
        )
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
