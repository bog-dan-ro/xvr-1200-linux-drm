/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Solaris-derived, normal 32-bit/non-interlaced/non-MS first-use bootstrap.
 *
 * This file is deliberately portable: wildcat_3d.c uses it in the kernel and
 * tests/wc3d_bootstrap_dump.c uses the same builder in the host oracle.  The
 * caller supplies the sole endian-boundary callback; every emitted word passes
 * through it.
 */
#ifndef _WILDCAT_3D_BOOTSTRAP_H_
#define _WILDCAT_3D_BOOTSTRAP_H_

#ifdef __KERNEL__
#include <linux/types.h>
typedef u8 wc3d_u8;
typedef u32 wc3d_u32;
typedef u64 wc3d_u64;
#else
#include <stdint.h>
typedef uint8_t wc3d_u8;
typedef uint32_t wc3d_u32;
typedef uint64_t wc3d_u64;
#endif

#define WC3D_EXEC_FUNCTION_COUNT	5u
#define WC3D_EXEC_INSN_WORDS		8u
#define WC3D_EXEC_SECOND_HALF_BYTES	0x800u
#define WC3D_EXEC_ADDRESS_WORDS		(2u + WC3D_EXEC_FUNCTION_COUNT * \
					 (2u + 2u * WC3D_EXEC_INSN_WORDS))
#define WC3D_SYSTEM_WORDS		702u
#define WC3D_BDU_WORDS			203u
#define WC3D_VERTEX_WORDS		898u
#define WC3D_CLIP_FRAME_WORDS		15u
#define WC3D_COLOR_FRAME_WORDS		9u
#define WC3D_TARGET_FRAME_WORDS		22u
#define WC3D_DYNAMIC_PREAMBLE_WORDS	46u
#define WC3D_FIRST_USE_WORDS		1871u
/* A display target emits no explicit per-Cougar pitch/base frame. */
#define WC3D_DYNAMIC_PREAMBLE_DISPLAY_WORDS \
					(WC3D_DYNAMIC_PREAMBLE_WORDS - \
					 WC3D_TARGET_FRAME_WORDS)
#define WC3D_FIRST_USE_DISPLAY_WORDS	(WC3D_FIRST_USE_WORDS - \
					 WC3D_TARGET_FRAME_WORDS)
#define WC3D_IFB_INIT_ORPHAN_WORDS	63u
#define WC3D_PBUFFER_CLEAR_WORDS	24u
#define WC3D_MSAA_CLEAR_WORDS		30u
#define WC3D_MSAA_STATE_WORDS		43u
#define WC3D_MSAA_CLEANUP_BODY_WORDS	28u
#define WC3D_MSAA_CLEANUP_WORDS		(WC3D_MSAA_CLEANUP_BODY_WORDS + 6u)
#define WC3D_MSAA_DITHER_WORDS		32u
#define WC3D_MSAA_TILE_BYTES		0x4000u
#define WC3D_MSAA_SAMPLES_4		4u
#define WC3D_MSAA_MODE_4X		0x800021efu
#define WC3D_MSAA_MODE_DISABLED		0x800021edu
#define WC3D_MSAA_COLOR_ROUTE		0x54ff03ffu
#define WC3D_MSAA_ALPHA_ROUTE		0x54ff0303u
#define WC3D_DEPTHVIS_RESET_WORDS	7u
#define WC3D_FRAGMENT_FLUSH_WORDS	9u
#define WC3D_SWAP_WORDS			17u
#define WC3D_READBACK_SETUP_WORDS	30u
#define WC3D_READBACK_CLOSE_WORDS	3u
#define WC3D_READBACK_WORDS		(WC3D_READBACK_SETUP_WORDS + \
					 WC3D_READBACK_CLOSE_WORDS)
#define WC3D_MAX_DRAW_PREFIX_WORDS	(WC3D_FIRST_USE_WORDS + \
					 WC3D_PBUFFER_CLEAR_WORDS + \
					 WC3D_DYNAMIC_PREAMBLE_WORDS + \
					 WC3D_DEPTHVIS_RESET_WORDS + \
					 WC3D_EXEC_ADDRESS_WORDS)
#define WC3D_MAX_PREAMBLE_WORDS		(WC3D_IFB_INIT_ORPHAN_WORDS + \
					 WC3D_MAX_DRAW_PREFIX_WORDS)

#define WC3D_TILE_BYTES			0x4000u
#define WC3D_ROUTE_BOTH			0x54c00303u
#define WC3D_CLEAR_COLOR		0x1u
#define WC3D_CLEAR_DEPTH		0x2u
#define WC3D_CLEAR_STENCIL		0x4u

/*
 * Colour-mode control words.  Bit 7 (0x80) is the explicit DRAW pixel-buffer
 * base enable and bit 13 (0x2000) the explicit READ base enable; 0x104 is the
 * 32-bit-colour draw/read buffer-0 selector pair and 0x02000000 belongs to the
 * vendor default word.
 *
 * PBUFFER targets the kernel-owned tiled private buffer and therefore must
 * accompany the per-Cougar pitch/base frame.  DISPLAY clears both explicit-base
 * bits, which routes the fragment output at the live display buffer instead, so
 * no base word is emitted at all and the result is directly scanned out.
 *
 * Evidence.  RHEL3 `TCProcessRequestBuffer@0x00033f2f` (fully typed) writes
 * `dwStereoBufferOffset = pDrawable->pixelBufferPitchAndBase` only under
 * `if ((char)dwColorModeControl < 0)` -- exactly bit 7 -- and, when that bit is
 * set with `pixelBufferAllocation == 0`, deliberately forces an empty clip
 * instead.  It also force-ORs 0x02000000.  Solaris
 * `ogl_ifb_init_default_state@0x0016b0ac` initializes the live colour-mode word
 * `aStateWords08[0x22]` to 0x02000004, and `ogl_ifb_init_mpg_info@0x00123cb8`
 * fills a single-buffered 32-bit window's draw/read selector pair with
 * {4, 0x100}, i.e. the same 0x104 the proved pbuffer path already uses.
 *
 * RHEL3's conditional 0x01000000 (a per-drawable flag bit) is deliberately left
 * clear: the Solaris producer this state image mirrors never sets it.
 */
#define WC3D_COLOR_MODE_PBUFFER		0x02002184u
#define WC3D_CLEAR_MODE_PBUFFER		0x02000084u
#define WC3D_COLOR_MODE_DISPLAY		0x02000104u
#define WC3D_CLEAR_MODE_DISPLAY		0x02000004u
#define WC3D_COLOR_MODE_IMAGE1		0x01000000u

struct wc3d_target {
	wc3d_u32 valid;
	wc3d_u32 width;
	wc3d_u32 height;
	wc3d_u32 stride;
	wc3d_u32 num_cougars;
	wc3d_u32 global_byte_offset;
	wc3d_u32 per_cougar_byte_offset;
	wc3d_u32 color_bytes_per_cougar;
	wc3d_u32 accum_bytes_per_cougar;
	wc3d_u32 total_bytes;
	wc3d_u32 pitch32;
	wc3d_u32 pitch64;
	wc3d_u32 tile_rows;
	wc3d_u32 pixel_pitch_base;
	wc3d_u32 accum_pitch_base;
	wc3d_u32 color_mode;
	wc3d_u32 clear_mode;
	wc3d_u32 explicit_base;		/* 0 = live display buffer, 1 = private pbuffer */
	wc3d_u32 window_extent;
	wc3d_u32 clip_enable;
	wc3d_u32 clip_low[3];
	wc3d_u32 clip_high[3];
	wc3d_u32 plane_mask_control;
	wc3d_u32 route;
	/*
	 * Does this target have an alpha buffer?  See
	 * WC3D_SYSTEM_FRAMEBUFFER_MODE_INDEX: 0 keeps the vendor's no-alpha
	 * framebuffer mode, non-zero clears its "no alpha buffer" bit.
	 */
	wc3d_u32 alpha_buffer;
};

struct wc3d_msaa_layout {
	wc3d_u32 samples;
	wc3d_u32 pitch;
	wc3d_u32 tile_rows;
	wc3d_u32 blocks_per_cougar;
	wc3d_u32 bytes_per_cougar;
	wc3d_u32 total_bytes;
	wc3d_u32 per_cougar_byte_offset;
	wc3d_u32 global_byte_offset;
	wc3d_u32 base_tile;
	wc3d_u32 base_word;
};

typedef int (*wc3d_emit_word_fn)(void *opaque, wc3d_u32 word);

struct wc3d_writer {
	wc3d_emit_word_fn emit_word;
	void *opaque;
	wc3d_u32 capacity;
	wc3d_u32 count;
};

/*
 * Exact unreferenced ifb_init@0x0010bde4 packet from the canonical
 * /solaris9/oglSUNWjfb.so.7.  This is host-oracle material, not the live
 * Solaris initialization source.  The production builder never emits it;
 * keeping the portable words beside the builder lets the host dump validate
 * the exact orphan image and its four independently closed frames.
 */
static const wc3d_u32
wc3d_ifb_init_orphan_state[WC3D_IFB_INIT_ORPHAN_WORDS] = {
	0x00400001, 0x540101ff, 0x00400018, 0x617fffff,
	0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0xffffffff, 0x00000000,
	0x00000000, 0xffffffff, 0x00008000, 0x00008000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0xffffffff,
	0xffff0000, 0xffffffff, 0x00000000, 0x00400012,
	0x6301ffff, 0x00000000, 0xffffffff, 0x00000000,
	0x00000000, 0x7fff7fff, 0x03000000, 0x03000000,
	0x80070700, 0x00000000, 0x00000000, 0x00000000,
	0xffffffff, 0xffffffff, 0xffffffff, 0x00030000,
	0xffffffff, 0x00000000, 0x00400010, 0x64083fff,
	0x00000000, 0x00000000, 0x00000000, 0x7fff7fff,
	0x00000000, 0x7fff7fff, 0x00000000, 0x7fff7fff,
	0x00030000, 0x02000104, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000,
};

static inline wc3d_u64 wc3d_align_u64(wc3d_u64 value, wc3d_u64 alignment)
{
	return (value + alignment - 1) & ~(alignment - 1);
}

/*
 * RHEL3 CGInitMSBuffer's fixed-store geometry, placed at the high tail of the
 * framebuffer aperture.  The fixed allocation is aligned to two 16-KiB tiles
 * because the two-Cougar block count and base are both even.  `reserved_end`
 * is a global BAR0 byte offset after IMAGE/overlay/depth/stencil/invalid state;
 * no layout is returned if the high-tail store would overlap it.
 */
static inline int
wc3d_plan_msaa_store(struct wc3d_msaa_layout *layout, wc3d_u32 width,
		      wc3d_u32 height, wc3d_u32 num_cougars,
		      wc3d_u32 samples, wc3d_u64 vram_bytes,
		      wc3d_u64 reserved_end)
{
	wc3d_u64 per_width, pitch, rows, blocks;
	wc3d_u64 bytes_per_cougar, total_bytes, per_cougar_top;
	wc3d_u64 per_cougar_base, global_base;
	wc3d_u64 alignment = 2u * WC3D_MSAA_TILE_BYTES;

	*layout = (struct wc3d_msaa_layout) { 0 };
	if (!width || !height || num_cougars != 2 ||
	    samples != WC3D_MSAA_SAMPLES_4 ||
	    !vram_bytes || vram_bytes % num_cougars)
		return -1;

	per_width = (width + num_cougars - 1) / num_cougars;
	pitch = (per_width + 11) / 12;
	rows = (height + 31) / 32;
	blocks = ((pitch * samples) >> 1) * rows;
	bytes_per_cougar = blocks * WC3D_MSAA_TILE_BYTES;
	total_bytes = bytes_per_cougar * num_cougars;
	per_cougar_top = vram_bytes / num_cougars;
	if (!pitch || pitch > 0x7fff || !rows || !blocks || (blocks & 1) ||
	    bytes_per_cougar > per_cougar_top ||
	    total_bytes > 0xffffffffu)
		return -1;

	per_cougar_base = (per_cougar_top - bytes_per_cougar) &
		~(alignment - 1);
	global_base = per_cougar_base * num_cougars;
	if ((per_cougar_base & (alignment - 1)) ||
	    per_cougar_base + bytes_per_cougar > per_cougar_top ||
	    per_cougar_base / WC3D_MSAA_TILE_BYTES > 0xffff ||
	    global_base < reserved_end ||
	    global_base + total_bytes > vram_bytes ||
	    global_base > 0xffffffffu)
		return -1;

	layout->samples = samples;
	layout->pitch = (wc3d_u32)pitch;
	layout->tile_rows = (wc3d_u32)rows;
	layout->blocks_per_cougar = (wc3d_u32)blocks;
	layout->bytes_per_cougar = (wc3d_u32)bytes_per_cougar;
	layout->total_bytes = (wc3d_u32)total_bytes;
	layout->per_cougar_byte_offset = (wc3d_u32)per_cougar_base;
	layout->global_byte_offset = (wc3d_u32)global_base;
	layout->base_tile = (wc3d_u32)(per_cougar_base /
		WC3D_MSAA_TILE_BYTES);
	layout->base_word = 0x80000000u | ((wc3d_u32)pitch << 16) |
		layout->base_tile;
	return 0;
}

/* Rebase an already-sized explicit target without changing its layout.  The
 * helper exists for the bounded BAR0 alias experiment: normal planning puts
 * the private target after every display/depth/stencil span, in engine-only
 * DDR, while the experiment deliberately overlays descriptor-covered IMAGE1
 * so the CPU aperture can witness the exact tiled writes. */
static inline int
wc3d_rebase_target(struct wc3d_target *target, wc3d_u64 global_offset,
		   wc3d_u64 vram_bytes)
{
	wc3d_u64 allocation_alignment, per_cougar_offset;
	wc3d_u64 accum_delta, accum_encoding;

	if (!target->valid || !target->num_cougars || !target->pitch32 ||
	    !target->pitch64 || !target->tile_rows || !target->total_bytes)
		return -1;
	allocation_alignment =
		(wc3d_u64)target->num_cougars * WC3D_TILE_BYTES;
	if (global_offset & (allocation_alignment - 1))
		return -1;
	per_cougar_offset = global_offset / target->num_cougars;
	if ((per_cougar_offset & (WC3D_TILE_BYTES - 1)) ||
	    per_cougar_offset >> 14 > 0xffff ||
	    global_offset > 0xffffffffu ||
	    global_offset + target->total_bytes > vram_bytes)
		return -1;

	/* Exact ogl_ifb_eval_pbuffer@0x11a84c..0x11a8c8 expression. */
	accum_delta = (target->pitch32 / 2) * target->tile_rows;
	accum_encoding =
		((per_cougar_offset + accum_delta) >> 6) << 8;
	if (accum_encoding > 0xffffffffu)
		return -1;

	target->global_byte_offset = (wc3d_u32)global_offset;
	target->per_cougar_byte_offset = (wc3d_u32)per_cougar_offset;
	target->pixel_pitch_base = (target->pitch32 << 16) |
		(wc3d_u32)(per_cougar_offset >> 14);
	target->accum_pitch_base = (target->pitch64 << 16) |
		(wc3d_u32)accum_encoding;
	return 0;
}

/*
 * Reserve one shared two-Cougar allocation after every buffer base installed
 * by wc_modeset.  The extra `bytes` after INVALID conservatively reserves a
 * full invalid-buffer span.  This is a single-context allocator: no client
 * address and no userspace handle participates.
 */
static inline int
wc3d_plan_target(struct wc3d_target *target, wc3d_u32 width,
		 wc3d_u32 height, wc3d_u32 stride, wc3d_u32 num_cougars,
		 wc3d_u64 vram_bytes, int display_target)
{
	wc3d_u64 bytes, image_span, image1, overlay0, overlay1;
	wc3d_u64 depth, stencil, invalid, global_offset;
	wc3d_u64 per_width, pitch32, pitch64, rows;
	wc3d_u64 color_per_cougar, accum_per_cougar, total;
	wc3d_u64 per_cougar_offset;
	wc3d_u64 allocation_alignment;

	*target = (struct wc3d_target) { 0 };
	if (!width || !height || stride < width || num_cougars != 2 ||
	    width > 0x10000 || height > 0x10000 || stride > 0x10000)
		return -1;

	bytes = (wc3d_u64)stride * height;
	image_span = bytes * 4;
	image1 = wc3d_align_u64(image_span, 0x1000);
	overlay0 = wc3d_align_u64(image1 + image_span, 0x1000);
	overlay1 = wc3d_align_u64(overlay0 + bytes, 0x1000);
	depth = wc3d_align_u64(overlay1 + bytes, 0x1000);
	stencil = wc3d_align_u64(depth + image_span, 0x1000);
	invalid = wc3d_align_u64(stencil + bytes, 0x1000);

	allocation_alignment = (wc3d_u64)num_cougars * WC3D_TILE_BYTES;
	global_offset = wc3d_align_u64(invalid + bytes,
				      allocation_alignment);
	per_cougar_offset = global_offset / num_cougars;
	per_width = (width + num_cougars - 1) / num_cougars;
	pitch32 = (per_width + 31) >> 5;
	pitch64 = (per_width + 63) >> 6;
	rows = (height + 31) >> 5;
	color_per_cougar = pitch32 * rows * WC3D_TILE_BYTES;
	accum_per_cougar = pitch64 * rows * WC3D_TILE_BYTES;
	total = (color_per_cougar + accum_per_cougar) * num_cougars;

	if (!pitch32 || !pitch64 || !rows ||
	    pitch32 > 0xffff || pitch64 > 0xffff ||
	    per_cougar_offset >> 14 > 0xffff ||
	    global_offset > 0xffffffffu || total > 0xffffffffu ||
	    (per_cougar_offset & (WC3D_TILE_BYTES - 1)) ||
	    (total & 0x1fff))
		return -1;

	target->valid = 1;
	target->width = width;
	target->height = height;
	target->stride = stride;
	target->num_cougars = num_cougars;
	target->color_bytes_per_cougar = (wc3d_u32)color_per_cougar;
	target->accum_bytes_per_cougar = (wc3d_u32)accum_per_cougar;
	target->total_bytes = (wc3d_u32)total;
	target->pitch32 = (wc3d_u32)pitch32;
	target->pitch64 = (wc3d_u32)pitch64;
	target->tile_rows = (wc3d_u32)rows;
	target->explicit_base = display_target ? 0 : 1;
	target->color_mode = display_target ? WC3D_COLOR_MODE_DISPLAY :
					     WC3D_COLOR_MODE_PBUFFER;
	target->clear_mode = display_target ? WC3D_CLEAR_MODE_DISPLAY :
					     WC3D_CLEAR_MODE_PBUFFER;
	target->window_extent = (height - 1) << 16;
	target->clip_enable = 1;
	target->clip_high[0] = (width - 1) | ((height - 1) << 16);
	target->plane_mask_control = 0x00030000;
	target->route = WC3D_ROUTE_BOTH;
	return wc3d_rebase_target(target, global_offset, vram_bytes);
}

/*
 * A GLX server builds its immutable FBConfig list before Xorg replaces the
 * firmware console mode.  Report the A11 feature from the exact bounded mode
 * whose complete store was proved, rather than from that transient console
 * layout.  Enabling the lifetime still replans against the live mode and its
 * real reservations in wc_msaa_plan_locked().
 */
#define WC3D_MSAA_FEATURE_WIDTH		1024u
#define WC3D_MSAA_FEATURE_HEIGHT	768u

static inline int
wc3d_plan_msaa_feature_store(struct wc3d_msaa_layout *layout,
			      wc3d_u32 num_cougars, wc3d_u64 vram_bytes)
{
	struct wc3d_target display_target, private_target;
	wc3d_u64 display_end, private_end, reserved_end;

	if (wc3d_plan_target(&display_target, WC3D_MSAA_FEATURE_WIDTH,
			     WC3D_MSAA_FEATURE_HEIGHT,
			     WC3D_MSAA_FEATURE_WIDTH, num_cougars,
			     vram_bytes, 1) ||
	    wc3d_plan_target(&private_target, WC3D_MSAA_FEATURE_WIDTH,
			     WC3D_MSAA_FEATURE_HEIGHT,
			     WC3D_MSAA_FEATURE_WIDTH, num_cougars,
			     vram_bytes, 0))
		return -1;
	display_end = (wc3d_u64)display_target.global_byte_offset +
		display_target.total_bytes;
	private_end = (wc3d_u64)private_target.global_byte_offset +
		private_target.total_bytes;
	reserved_end = display_end > private_end ? display_end : private_end;
	return wc3d_plan_msaa_store(layout, WC3D_MSAA_FEATURE_WIDTH,
				    WC3D_MSAA_FEATURE_HEIGHT, num_cougars,
				    WC3D_MSAA_SAMPLES_4, vram_bytes,
				    reserved_end);
}

/*
 * Zero-backed sparse system payload.  Designators correspond directly to
 * aStateWords08[0x000..0x2bd] in kernel_3d_bootstrap_sparse_state.tsv.
 */
static const wc3d_u32 wc3d_system_state[WC3D_SYSTEM_WORDS] = {
	[0x000] = 0x617fffff,
	[0x001] = 0x80201000,
	[0x005] = 0x00000f00,
	[0x006] = 0xffffffff,
	[0x008] = 0x050ffc00,
	[0x00b] = 0x00080000,
	[0x00c] = 0x00080000,
	[0x00d] = 0x7fffffff,
	[0x013] = 0x3f800000,
	[0x014] = 0xffffffff,
	[0x015] = 0xff000000,
	[0x018] = 0x6400f3ff,
	[0x01a] = 0x00000001,
	[0x01c] = 0x04000400,
	[0x01e] = 0x04000400,
	[0x020] = 0x04000400,
	[0x021] = 0x00030000,
	[0x022] = 0x02000004,
	[0x025] = 0x80000000,
	[0x026] = 0xffffffff,
	[0x027] = 0x6301fffc,
	[0x02a] = 0x10001000,
	[0x02c] = 0x07000000,
	[0x02d] = 0x00010700,
	[0x02e] = 0x0e00ff00,
	[0x02f] = 0x0000ff00,
	[0x030] = 0x00000011,
	[0x033] = 0xffffffff,
	[0x034] = 0x00330000,
	[0x035] = 0xffffffff,
	[0x037] = 0x67000000,
	[0x038 ... 0x057] = 0xffffffff,
	[0x058] = 0x68000000,
	[0x079] = 0x66000000,
	[0x07a] = 0x3f800000,
	[0x07f] = 0x3f800000,
	[0x084] = 0x3f800000,
	[0x089] = 0x3f800000,
	[0x08e] = 0x65020000,
	[0x18f] = 0x65010000,
	[0x290] = 0x6d00000f,
	[0x291] = 0x00021021,
	[0x292] = 0x00000021,
	[0x293] = 0x00000021,
	[0x295] = 0x6d01000f,
	[0x296] = 0x00021021,
	[0x297] = 0x00000021,
	[0x298] = 0x00000021,
	[0x29a] = 0x6d02000f,
	[0x29f] = WC3D_ROUTE_BOTH,
	[0x2a0] = 0x5c0000ff,
	[0x2a1] = 0x64080c00,
	[0x2a5] = 0x64080c00,
	[0x2a9] = 0x6227ffff,
	[0x2aa] = 0x20001600,
	[0x2ac] = 0x7e000000,
};

/* Fixed 203-word first-use image; byte-equivalent to __TCDefaultBDUState. */
static const wc3d_u32 wc3d_bdu_state[WC3D_BDU_WORDS] = {
	0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x3f800000, 0x3f800000, 0x3f800000, 0x3f800000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x3f800000, 0x3f800000, 0x3f800000, 0x3f800000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x3f800000, 0x3f800000, 0x3f800000, 0x3f800000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x3f800000, 0x3f800000, 0x3f800000, 0x3f800000,
	0x00000000, 0x00000000, 0x3f800000, 0x00000001,
	0x00000000, 0x00000000, 0x00000000, 0x3f800000,
	0x00000000, 0x00000000, 0x3f800000, 0x00000001,
	0x00000000, 0x00000000, 0x00000000, 0x3f800000,
	0x00000000, 0x00000000, 0x3f800000, 0x00000001,
	0x00000000, 0x00000000, 0x00000000, 0x3f800000,
	0x00000000, 0x00000000, 0x3f800000, 0x00000001,
	0x00000000, 0x00000000, 0x00000000, 0x3f800000,
	0x3e4ccccd, 0x3e4ccccd, 0x3e4ccccd, 0x00000000,
	0x3f4ccccd, 0x3f4ccccd, 0x3f4ccccd, 0x3f800000,
	0x3e4ccccd, 0x3e4ccccd, 0x3e4ccccd, 0x00000000,
	0x3f4ccccd, 0x3f4ccccd, 0x3f4ccccd, 0x3f800000,
	0x3e4ccccd, 0x3e4ccccd, 0x3e4ccccd, 0x00000000,
	0x3f4ccccd, 0x3f4ccccd, 0x3f4ccccd, 0x3f800000,
	0x3e4ccccd, 0x3e4ccccd, 0x3e4ccccd, 0x00000000,
	0x3f4ccccd, 0x3f4ccccd, 0x3f4ccccd, 0x3f800000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x3e4ccccd, 0x3e4ccccd, 0x3e4ccccd, 0x00000000,
	0x3f4ccccd, 0x3f4ccccd, 0x3f4ccccd, 0x3f800000,
	0x3e4ccccd, 0x3e4ccccd, 0x3e4ccccd, 0x00000000,
	0x3f4ccccd, 0x3f4ccccd, 0x3f4ccccd, 0x3f800000,
	0x3e4ccccd, 0x3e4ccccd, 0x3e4ccccd, 0x00000000,
	0x3f4ccccd, 0x3f4ccccd, 0x3f4ccccd, 0x3f800000,
	0x3e4ccccd, 0x3e4ccccd, 0x3e4ccccd, 0x00000000,
	0x3f4ccccd, 0x3f4ccccd, 0x3f4ccccd, 0x3f800000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x3f800000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x3f800000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x3f800000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x3f800000,
	0x00001030, 0xffffffff, 0x01ffff81, 0xffffffff,
	0x01ffff81, 0xffffffff, 0x01ffff81, 0xffffffff,
	0x01ffff81, 0x0fffffff, 0x03f00000,
};

#define WC3D_VIDX(index)	((index) - 0x2d4)

/* Zero-backed aStateWords08[0x2d4..0x655] vertex payload. */
static const wc3d_u32 wc3d_vertex_state[WC3D_VERTEX_WORDS] = {
	[WC3D_VIDX(0x2d4)] = 0x3f800000,
	[WC3D_VIDX(0x2d9)] = 0x3f800000,
	[WC3D_VIDX(0x2de)] = 0x3f800000,
	[WC3D_VIDX(0x2e3)] = 0x3f800000,
	[WC3D_VIDX(0x2f0)] = 0x000000b4,
	[WC3D_VIDX(0x2f1)] = 0x000000b4,
	[WC3D_VIDX(0x2f2)] = 0x0000008e,
	[WC3D_VIDX(0x2f3)] = 0x0000008e,
	[WC3D_VIDX(0x2f4)] = 0x000000da,
	[WC3D_VIDX(0x2f6)] = 0x000000d0,
	[WC3D_VIDX(0x2f7)] = 0x000000d1,
	[WC3D_VIDX(0x2f8)] = 0x000000d1,
	[WC3D_VIDX(0x2fa)] = 0x000000c4,
	[WC3D_VIDX(0x2fb)] = 0x000000c4,
	[WC3D_VIDX(0x2fc)] = 0x000036d8,
	[WC3D_VIDX(0x2fd)] = 0x10410410,
	[WC3D_VIDX(0x2fe)] = 0x3e4ccccd,
	[WC3D_VIDX(0x2ff)] = 0x3e4ccccd,
	[WC3D_VIDX(0x300)] = 0x3e4ccccd,
	[WC3D_VIDX(0x301)] = 0x000000bc,
	[WC3D_VIDX(0x308)] = 0x3f800000,
	[WC3D_VIDX(0x30c)] = 0x00088000,
	[WC3D_VIDX(0x30d)] = 0x00088000,
	[WC3D_VIDX(0x30e)] = 0x0000001a,
	[WC3D_VIDX(0x313)] = 0x3f000000,
	[WC3D_VIDX(0x314)] = 0xffffffff,
	[WC3D_VIDX(0x315)] = 0x00000001,
	[WC3D_VIDX(0x316)] = 0x3f000000,
	[WC3D_VIDX(0x317)] = 0x0000000c,
	[WC3D_VIDX(0x318)] = 0x3f800000,
	[WC3D_VIDX(0x31d)] = 0x3f800000,
	[WC3D_VIDX(0x322)] = 0x3f800000,
	[WC3D_VIDX(0x327)] = 0x3f800000,
	[WC3D_VIDX(0x328)] = 0x3f800000,
	[WC3D_VIDX(0x32c)] = 0x3f800000,
	[WC3D_VIDX(0x330)] = 0x3f800000,
	[WC3D_VIDX(0x332)] = 0x3f800000,
	[WC3D_VIDX(0x337)] = 0x3f800000,
	[WC3D_VIDX(0x33c)] = 0x3f800000,
	[WC3D_VIDX(0x341)] = 0x3f800000,
	[WC3D_VIDX(0x342)] = 0x000000a8,
	[WC3D_VIDX(0x343)] = 0x000000a8,
	[WC3D_VIDX(0x344)] = 0x000000a8,
	[WC3D_VIDX(0x345)] = 0x000000a8,
	[WC3D_VIDX(0x356)] = 0x3f800000,
	[WC3D_VIDX(0x35b)] = 0x3f800000,
	[WC3D_VIDX(0x360)] = 0x3f800000,
	[WC3D_VIDX(0x365)] = 0x3f800000,
	[WC3D_VIDX(0x366)] = 0x000000a8,
	[WC3D_VIDX(0x367)] = 0x000000a8,
	[WC3D_VIDX(0x368)] = 0x000000a8,
	[WC3D_VIDX(0x369)] = 0x000000a8,
	[WC3D_VIDX(0x37b)] = 0x00000008,
	[WC3D_VIDX(0x394)] = 0x108602c0,
	[WC3D_VIDX(0x655)] = 0x6e00007f,
};

#undef WC3D_VIDX

static inline int wc3d_put(struct wc3d_writer *writer, wc3d_u32 word)
{
	int ret;

	if (writer->count >= writer->capacity)
		return -1;
	ret = writer->emit_word(writer->opaque, word);
	if (ret)
		return ret;
	writer->count++;
	return 0;
}

static inline int
wc3d_put_array(struct wc3d_writer *writer, const wc3d_u32 *words,
	       wc3d_u32 count)
{
	wc3d_u32 i;

	for (i = 0; i < count; i++)
		if (wc3d_put(writer, words[i]))
			return -1;
	return 0;
}

static inline wc3d_u32 wc3d_load_le32(const wc3d_u8 *bytes)
{
	return (wc3d_u32)bytes[0] |
	       (wc3d_u32)bytes[1] << 8 |
	       (wc3d_u32)bytes[2] << 16 |
	       (wc3d_u32)bytes[3] << 24;
}

/*
 * Exact RHEL3 TCProcessRequestBuffer request-list type 3 expansion.  The
 * userspace ICD sends five primitive-function IDs; the kernel driver copies
 * each selected segment-0 instruction pair into live Tomcat slots 0x28..0x2c
 * and 0x68..0x6c.  Function 0x10 is the vendor default for unlit,
 * untextured points, lines, triangles, quads and polygons.
 *
 * `segment0` contains raw little-endian firmware bytes.  As with every other
 * portable builder, the caller's emit callback owns the sole output-endian
 * conversion.
 */
static inline int
wc3d_build_execute_address_table(
	struct wc3d_writer *writer, const wc3d_u8 *segment0,
	wc3d_u32 segment0_bytes,
	const wc3d_u32 function_ids[WC3D_EXEC_FUNCTION_COUNT])
{
	wc3d_u32 start = writer->count;
	wc3d_u32 function;

	if (!segment0 || !function_ids ||
	    wc3d_put(writer, 0x13c00001) ||
	    wc3d_put(writer, 0x00000000))
		return -1;

	for (function = 0; function < WC3D_EXEC_FUNCTION_COUNT; function++) {
		wc3d_u64 first =
			(wc3d_u64)function_ids[function] *
			WC3D_EXEC_INSN_WORDS * sizeof(wc3d_u32);
		wc3d_u64 second = first + WC3D_EXEC_SECOND_HALF_BYTES;
		wc3d_u32 word;

		if (second + WC3D_EXEC_INSN_WORDS * sizeof(wc3d_u32) >
		    segment0_bytes ||
		    wc3d_put(writer, 0xa0000001 |
			      ((0x28u + function) << 12)))
			return -1;
		for (word = 0; word < WC3D_EXEC_INSN_WORDS; word++)
			if (wc3d_put(writer,
				     wc3d_load_le32(segment0 + first +
						     word * sizeof(wc3d_u32))))
				return -1;

		if (wc3d_put(writer, 0xa0000001 |
			      ((0x68u + function) << 12)))
			return -1;
		for (word = 0; word < WC3D_EXEC_INSN_WORDS; word++)
			if (wc3d_put(writer,
				     wc3d_load_le32(segment0 + second +
						     word * sizeof(wc3d_u32))))
				return -1;
	}

	if (writer->count - start != WC3D_EXEC_ADDRESS_WORDS)
		return -1;
	return 0;
}

static inline int wc3d_put_ifb_init_orphan(struct wc3d_writer *writer)
{
	return wc3d_put_array(writer, wc3d_ifb_init_orphan_state,
			      WC3D_IFB_INIT_ORPHAN_WORDS);
}

static inline int
wc3d_put_clip(struct wc3d_writer *writer, const struct wc3d_target *target)
{
	return wc3d_put(writer, 0x0040000e) ||
	       wc3d_put(writer, 0x5b000002) ||
	       wc3d_put(writer, 0x5a000000) ||
	       wc3d_put(writer, 0x640001ff) ||
	       wc3d_put(writer, target->window_extent) ||
	       wc3d_put(writer, target->clip_enable) ||
	       wc3d_put(writer, target->clip_low[0]) ||
	       wc3d_put(writer, target->clip_high[0]) ||
	       wc3d_put(writer, target->clip_low[1]) ||
	       wc3d_put(writer, target->clip_high[1]) ||
	       wc3d_put(writer, target->clip_low[2]) ||
	       wc3d_put(writer, target->clip_high[2]) ||
	       wc3d_put(writer, target->plane_mask_control) ||
	       wc3d_put(writer, 0x5a000001) ||
	       wc3d_put(writer, 0x5b000001) ? -1 : 0;
}

/*
 * aStateWords08[0x025] is dwTcFramebufferMode, and bit 31 is "no alpha buffer".
 *
 * The vendor sets it for a config whose alphaSize is 0 and CLEARS it for one
 * with an 8-bit alpha buffer -- `if (!bHaveAlphaBuffer) uVar7 = 0x80000000;` in
 * WCRendInitializeContext@0004ef2e, driven straight off pFbConfig->alphaSize,
 * with __CGValidateFragmentSystemRegisters@001019da preserving the bit across
 * every later draw-buffer change (& 0xffffe083).  The DDX really did advertise
 * such visuals: WCDescribeVisualConfig@00013cfb sets alphaSize 8 with
 * alphaMask 0xff000000, which is the top byte of the 32-bit pixel this driver
 * already allocates -- so an alpha buffer costs no memory.
 *
 * The static image keeps the vendor's no-alpha value, so the bootstrap oracle
 * still validates that exact stream byte for byte; only this one word is
 * overridden, and only when a target asks for alpha.
 */
#define WC3D_SYSTEM_FRAMEBUFFER_MODE_INDEX	0x025u
#define WC3D_FRAMEBUFFER_MODE_NO_ALPHA		0x80000000u

static inline int wc3d_put_system_state(struct wc3d_writer *writer,
				       wc3d_u32 alpha_buffer)
{
	wc3d_u32 i;

	if (!alpha_buffer)
		return wc3d_put_array(writer, wc3d_system_state,
				      WC3D_SYSTEM_WORDS);
	for (i = 0; i < WC3D_SYSTEM_WORDS; i++) {
		wc3d_u32 word = wc3d_system_state[i];

		if (i == WC3D_SYSTEM_FRAMEBUFFER_MODE_INDEX)
			word &= ~WC3D_FRAMEBUFFER_MODE_NO_ALPHA;
		if (wc3d_put(writer, word))
			return -1;
	}
	return 0;
}

static inline int wc3d_put_first_use(struct wc3d_writer *writer,
				     wc3d_u32 alpha_buffer)
{
	if (wc3d_put(writer, 0x004002c2) ||
	    wc3d_put(writer, 0x5b000002) ||
	    wc3d_put(writer, 0x5a000000) ||
	    wc3d_put_system_state(writer, alpha_buffer) ||
	    wc3d_put(writer, 0x5a000001) ||
	    wc3d_put(writer, 0x5b000001) ||
	    wc3d_put(writer, 0x48000000) ||
	    wc3d_put_array(writer, wc3d_bdu_state, WC3D_BDU_WORDS) ||
	    wc3d_put(writer, 0x10800382) ||
	    wc3d_put_array(writer, wc3d_vertex_state, WC3D_VERTEX_WORDS))
		return -1;
	return 0;
}

static inline int
wc3d_put_color_mode(struct wc3d_writer *writer,
		    const struct wc3d_target *target)
{
	return wc3d_put(writer, 0x00400008) ||
	       wc3d_put(writer, 0x5b000002) ||
	       wc3d_put(writer, 0x5a000000) ||
	       wc3d_put(writer, 0x64000200) ||
	       wc3d_put(writer, target->color_mode) ||
	       wc3d_put(writer, 0x63008000) ||
	       wc3d_put(writer, 0xffffffff) ||
	       wc3d_put(writer, 0x5a000001) ||
	       wc3d_put(writer, 0x5b000001) ? -1 : 0;
}

static inline int
wc3d_put_target(struct wc3d_writer *writer,
		const struct wc3d_target *target)
{
	wc3d_u32 cougar;

	if (wc3d_put(writer, 0x00400015) ||
	    wc3d_put(writer, 0x5b000002) ||
	    wc3d_put(writer, 0x5a000000))
		return -1;
	for (cougar = 0; cougar < 2; cougar++) {
		wc3d_u32 select = 0x54ff0300 | (1u << cougar);

		if (wc3d_put(writer, select) ||
		    wc3d_put(writer, 0x64000c00) ||
		    wc3d_put(writer, target->accum_pitch_base) ||
		    wc3d_put(writer, target->pixel_pitch_base) ||
		    wc3d_put(writer, select) ||
		    wc3d_put(writer, 0x64080200) ||
		    wc3d_put(writer, target->color_mode) ||
		    wc3d_put(writer, target->pixel_pitch_base))
			return -1;
	}
	return wc3d_put(writer, target->route) ||
	       wc3d_put(writer, 0x5a000001) ||
	       wc3d_put(writer, 0x5b000001) ? -1 : 0;
}

static inline int
wc3d_build_preamble(struct wc3d_writer *writer,
		    const struct wc3d_target *target, int first_use)
{
	wc3d_u32 start = writer->count;
	wc3d_u32 expected;

	if (target->explicit_base)
		expected = first_use ? WC3D_FIRST_USE_WORDS :
				      WC3D_DYNAMIC_PREAMBLE_WORDS;
	else
		expected = first_use ? WC3D_FIRST_USE_DISPLAY_WORDS :
				      WC3D_DYNAMIC_PREAMBLE_DISPLAY_WORDS;

	/*
	 * Only an explicit-base (private pbuffer) target carries the per-Cougar
	 * pitch/base frame.  A display target leaves the DRAW/READ pixel-buffer
	 * base registers alone, exactly as the vendors do for a window: RHEL3
	 * TCProcessRequestBuffer writes a base only when colour-mode bit 7 is
	 * set, and Solaris ogl_ifb_eval_buffers emits the colour-mode frame
	 * alone for a non-pbuffer drawable.
	 */
	if (!target->valid || target->num_cougars != 2 ||
	    wc3d_put_clip(writer, target))
		return -1;
	/*
	 * The virgin SYSTEM image contains the default 1024x1024 clip highs
	 * (three 0x04000400 operands in its bank-0x64 frame), after the live
	 * clip frame above.  Restore the current drawable clip after that image
	 * so a first DRAW is not limited to inclusive x == 1024.  This is the
	 * same dynamic clip frame used by every later DRAW.
	 */
	if (first_use &&
	    (wc3d_put_first_use(writer, target->alpha_buffer) ||
	     wc3d_put_clip(writer, target)))
		return -1;
	if (wc3d_put_color_mode(writer, target) ||
	    (target->explicit_base && wc3d_put_target(writer, target)) ||
	    writer->count - start != expected)
		return -1;
	return 0;
}

/*
 * Exact RHEL3 ICDClear -> CGClear/CGClearPbuffer operation.  The target must
 * already be bound.  clear_color uses the vendor's packed AABBGGRR value;
 * 0xff000000 is opaque black.  clear_depth uses the vendor's unsigned depth
 * representation; the GL 1.x maximum is 0xffffff00.  color_write_mask is the
 * vendor RGBA byte mask paired with the packed clear colour.
 *
 * The clear changes routing and fragment state, so the caller must restore the
 * dynamic target preamble before ordinary geometry.
 */
static inline int
wc3d_build_fragment_clear_masked(struct wc3d_writer *writer,
				 const struct wc3d_target *target,
				 wc3d_u32 buffers, wc3d_u32 clear_color,
				 wc3d_u32 clear_depth,
				 wc3d_u32 color_write_mask,
				 wc3d_u32 stencil_word)
{
	wc3d_u32 start = writer->count;

	if (!target->valid || target->num_cougars != 2 ||
	    !target->width || !target->height ||
	    !buffers ||
	    (buffers & ~(WC3D_CLEAR_COLOR | WC3D_CLEAR_DEPTH |
			 WC3D_CLEAR_STENCIL)) ||
	    /*
	     * ABI 1.34.  CG_STEN is `(value & 0xff) | (mask << 8)`, so the word
	     * carries the whole request; a stencil clear whose mask is zero
	     * writes nothing and a non-stencil clear must leave it at the
	     * vendor's plane-protecting zero.  Anything above bit 15 is a field
	     * no producer in either binary writes.
	     */
	    (stencil_word & ~0x0000ffffu) ||
	    !!(buffers & WC3D_CLEAR_STENCIL) != !!(stencil_word & 0xff00u) ||
	    target->width > 0xffff || target->height > 0xffff ||
	    wc3d_put(writer, 0x00400017) ||
	    wc3d_put(writer, 0x5b000002) ||
	    wc3d_put(writer, 0x5a000000) ||
	    wc3d_put(writer, 0x54ff00ff) ||
	    wc3d_put(writer, 0x5c0000ff) ||
	    wc3d_put(writer, 0x61081001) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, buffers & WC3D_CLEAR_DEPTH ?
		      clear_depth : 0x00000000) ||
	    wc3d_put(writer, buffers & WC3D_CLEAR_COLOR ?
		      clear_color : 0x00000000) ||
	    wc3d_put(writer, 0x6300c280) ||
	    wc3d_put(writer, buffers & WC3D_CLEAR_DEPTH ?
		      0x80000000 : 0x00000000) ||
	    /*
	     * CG_STEN.  This slot was a hardcoded zero until ABI 1.34, which is
	     * exactly ICDClear@00010dd4's no-stencil arm (`dwStencilWriteMask =
	     * 0`, planes protected).  CGClear@00011d6a / CGClearPbuffer@00012291
	     * put `(byte)dwClearStencil | dwStencilWriteMask` here, so the value
	     * is going where it always belonged.
	     */
	    wc3d_put(writer, stencil_word) ||
	    wc3d_put(writer, 0x00330000) ||
	    wc3d_put(writer, buffers & WC3D_CLEAR_COLOR ?
		      color_write_mask : 0x00000000) ||
	    wc3d_put(writer, 0x64000303) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, target->plane_mask_control) ||
	    wc3d_put(writer, target->clear_mode) ||
	    wc3d_put(writer, 0x11000000) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, (target->height << 16) | target->width) ||
	    wc3d_put(writer, 0x5a000001) ||
	    wc3d_put(writer, 0x5b000001) ||
	    writer->count - start != WC3D_PBUFFER_CLEAR_WORDS)
		return -1;
	return 0;
}

static inline int
wc3d_build_fragment_clear(struct wc3d_writer *writer,
			  const struct wc3d_target *target,
			  wc3d_u32 buffers, wc3d_u32 clear_color,
			  wc3d_u32 clear_depth)
{
	return wc3d_build_fragment_clear_masked(writer, target, buffers,
					   clear_color, clear_depth, 0xffffffff,
					   0);
}

static inline int
wc3d_build_pbuffer_clear(struct wc3d_writer *writer,
			 const struct wc3d_target *target,
			 wc3d_u32 clear_color)
{
	return wc3d_build_fragment_clear(writer, target, WC3D_CLEAR_COLOR,
					 clear_color, 0);
}

/*
 * Exact RHEL3 ICDClear -> CGClearMS packet for one screen rectangle.  Unlike
 * the ordinary clear, the multisample consumer inserts CG_MSCTRL and emits a
 * paired relative 0x13800000 MS-store clear plus absolute 0x11000001 colour
 * fill.  The caller owns the fixed-store/link/resolver lifetime.
 */
static inline int
wc3d_build_msaa_clear(struct wc3d_writer *writer,
		       const struct wc3d_target *target,
		       wc3d_u32 color_routing, wc3d_u32 alpha_routing,
		       wc3d_u32 buffers, wc3d_u32 clear_color,
		       wc3d_u32 clear_depth, wc3d_u32 color_write_mask,
		       wc3d_u32 stencil_word, wc3d_u32 msctrl,
		       wc3d_u32 x, wc3d_u32 y, wc3d_u32 width,
		       wc3d_u32 height)
{
	wc3d_u32 start = writer->count;
	wc3d_u32 xy, wh;

	if (!target->valid || target->num_cougars != 2 || !buffers ||
	    (buffers & ~(WC3D_CLEAR_COLOR | WC3D_CLEAR_DEPTH |
			 WC3D_CLEAR_STENCIL)) ||
	    (stencil_word & ~0x0000ffffu) ||
	    !!(buffers & WC3D_CLEAR_STENCIL) != !!(stencil_word & 0xff00u) ||
	    !width || !height || x >= target->width || y >= target->height ||
	    width > target->width - x || height > target->height - y ||
	    x > 0xffff || y > 0xffff || width > 0xffff || height > 0xffff)
		return -1;
	xy = (y << 16) | x;
	wh = (height << 16) | width;
	if (wc3d_put(writer, 0x0040001d) ||
	    wc3d_put(writer, 0x5b000002) ||
	    wc3d_put(writer, 0x5a000000) ||
	    wc3d_put(writer, color_routing) ||
	    wc3d_put(writer, 0x5c0000ff) ||
	    wc3d_put(writer, 0x61081001) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, buffers & WC3D_CLEAR_DEPTH ?
		      clear_depth : 0x00000000) ||
	    wc3d_put(writer, buffers & WC3D_CLEAR_COLOR ?
		      clear_color : 0x00000000) ||
	    wc3d_put(writer, 0x6301c280) ||
	    wc3d_put(writer, buffers & WC3D_CLEAR_DEPTH ?
		      0x80000000 : 0x00000000) ||
	    wc3d_put(writer, stencil_word) ||
	    wc3d_put(writer, 0x00330000) ||
	    wc3d_put(writer, buffers & WC3D_CLEAR_COLOR ?
		      color_write_mask : 0x00000000) ||
	    wc3d_put(writer, msctrl) ||
	    wc3d_put(writer, 0x64000303) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, target->plane_mask_control) ||
	    wc3d_put(writer, target->clear_mode) ||
	    wc3d_put(writer, alpha_routing) ||
	    wc3d_put(writer, 0x13800000) ||
	    wc3d_put(writer, xy) ||
	    wc3d_put(writer, wh) ||
	    wc3d_put(writer, color_routing) ||
	    wc3d_put(writer, 0x11000001) ||
	    wc3d_put(writer, xy) ||
	    wc3d_put(writer, wh) ||
	    wc3d_put(writer, 0x5a000001) ||
	    wc3d_put(writer, 0x5b000001) ||
	    writer->count - start != WC3D_MSAA_CLEAR_WORDS)
		return -1;
	return 0;
}

/* __C3ValidateRasterizationRegisters' framed MSCTRL plus 32 dither words. */
static inline int
wc3d_build_msaa_state(struct wc3d_writer *writer, wc3d_u32 route,
		       wc3d_u32 msctrl,
		       const wc3d_u32 dither[WC3D_MSAA_DITHER_WORDS])
{
	wc3d_u32 start = writer->count;
	wc3d_u32 i;

	if (wc3d_put(writer, 0x00400027) ||
	    wc3d_put(writer, 0x5b000002) ||
	    wc3d_put(writer, 0x5a000000) ||
	    wc3d_put(writer, 0x53000000) ||
	    wc3d_put(writer, route) ||
	    wc3d_put(writer, 0x63010000) ||
	    wc3d_put(writer, msctrl) ||
	    wc3d_put(writer, 0x6c000000))
		return -1;
	for (i = 0; i < WC3D_MSAA_DITHER_WORDS; i++)
		if (wc3d_put(writer, dither ? dither[i] : 0))
			return -1;
	if (wc3d_put(writer, 0x00400002) ||
	    wc3d_put(writer, 0x5a000001) ||
	    wc3d_put(writer, 0x5b000001) ||
	    writer->count - start != WC3D_MSAA_STATE_WORDS)
		return -1;
	return 0;
}

/*
 * Complete standalone WCCleanupMsMemory chain for one non-stereo rectangle.
 * The RHEL3 function first opens PassThrough through CGSetMachineState, emits
 * the 28-word Cougar cleanup body, and leaves PassThrough open for later
 * direct-FIFO work.  This builder closes it again because its caller next
 * submits a Tomcat execute-table packet.  tag is the already-derived hardware
 * tag word (0x8000004d for the bounded no-stencil experiment).
 */
static inline int
wc3d_build_msaa_cleanup(struct wc3d_writer *writer,
			 const struct wc3d_target *target,
			 wc3d_u32 color_routing, wc3d_u32 alpha_routing,
			 wc3d_u32 tag,
			 wc3d_u32 cleanup_mode, wc3d_u32 x, wc3d_u32 y,
			 wc3d_u32 width, wc3d_u32 height)
{
	wc3d_u32 start = writer->count;
	wc3d_u32 xy, wh;

	if (!target->valid || target->num_cougars != 2 ||
	    !width || !height || x >= target->width || y >= target->height ||
	    width > target->width - x || height > target->height - y ||
	    x > 0xffff || y > 0xffff || width > 0xffff || height > 0xffff)
		return -1;
	xy = (y << 16) | x;
	wh = (height << 16) | width;
	if (wc3d_put(writer, 0x00400002) ||
	    wc3d_put(writer, 0x5b000002) ||
	    wc3d_put(writer, 0x5a000000) ||
	    wc3d_put(writer, 0x0040000f) ||
	    wc3d_put(writer, 0x54ff00ff) ||
	    wc3d_put(writer, 0x5c0000ff) ||
	    wc3d_put(writer, 0x61000001) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, 0x6301c280) ||
	    wc3d_put(writer, 0x80000000) ||
	    wc3d_put(writer, 0x0000ff00) ||
	    wc3d_put(writer, 0x00330000) ||
	    wc3d_put(writer, 0xffffffff) ||
	    wc3d_put(writer, tag) ||
	    wc3d_put(writer, 0x64000303) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, target->plane_mask_control) ||
	    wc3d_put(writer, cleanup_mode) ||
	    wc3d_put(writer, 0x00400008) ||
	    wc3d_put(writer, alpha_routing) ||
	    wc3d_put(writer, 0x13800000) ||
	    wc3d_put(writer, xy) ||
	    wc3d_put(writer, wh) ||
	    wc3d_put(writer, color_routing) ||
	    wc3d_put(writer, 0x11000001) ||
	    wc3d_put(writer, xy) ||
	    wc3d_put(writer, wh) ||
	    wc3d_put(writer, 0x00400002) ||
	    wc3d_put(writer, 0x63010000) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, 0x00400002) ||
	    wc3d_put(writer, 0x5a000001) ||
	    wc3d_put(writer, 0x5b000001) ||
	    writer->count - start != WC3D_MSAA_CLEANUP_WORDS)
		return -1;
	return 0;
}

/*
 * Exact Solaris ogl_ifb_eval_occlusion_test packet.  Bits 20..23 in the
 * Cougar alpha/depth-test control are write-to-reset depth-visibility bits;
 * the ordinary alpha/depth state is preserved around them.
 */
static inline int
wc3d_build_depthvis_reset(struct wc3d_writer *writer,
			  wc3d_u32 alpha_depth_control)
{
	wc3d_u32 start = writer->count;

	if (wc3d_put(writer, 0x00400006) ||
	    wc3d_put(writer, 0x5b000002) ||
	    wc3d_put(writer, 0x5a000000) ||
	    wc3d_put(writer, 0x63000080) ||
	    wc3d_put(writer, alpha_depth_control | 0x00f00000) ||
	    wc3d_put(writer, 0x5a000001) ||
	    wc3d_put(writer, 0x5b000001) ||
	    writer->count - start != WC3D_DEPTHVIS_RESET_WORDS)
		return -1;
	return 0;
}

/*
 * Exact Solaris jfb_flush_one_screen command side for a command sent to
 * TBus 0x6000: a one-pixel read request broadcast to every Cougar, wrapped in
 * the ordinary PassThrough frame.
 *
 * This is not depth-visibility-specific.  It is the vendor's generic fragment
 * flush/idle command, and the device-to-host read that the DMA layer must place
 * after it is the *fragment-dependent* half: the engine can only return that
 * word once the preceding fragment work has drained.  Two callers use it:
 *
 *   - the render-finished completion boundary, which follows it with one
 *     32-bit read from TBus 0x8000 (source: ogl_ifb_flush_cache_sync's
 *     trailer-then-dependent-readback shape);
 *   - the depth-visibility diagnostic, which appends a second read of the
 *     Cougar alpha/depth register at TBus 0x82dc.
 */
static inline int
wc3d_build_fragment_flush_read(struct wc3d_writer *writer,
			       wc3d_u32 num_cougars)
{
	wc3d_u32 start = writer->count;
	wc3d_u32 cougar_mask;

	if (!num_cougars || num_cougars > 8)
		return -1;
	cougar_mask = (1u << num_cougars) - 1;
	if (wc3d_put(writer, 0x00400008) ||
	    wc3d_put(writer, 0x5b000002) ||
	    wc3d_put(writer, 0x5a000000) ||
	    wc3d_put(writer, 0x54ff0000 |
		      (cougar_mask << 8) | cougar_mask) ||
	    wc3d_put(writer, 0x4170108c) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, 0x00010001) ||
	    wc3d_put(writer, 0x5a000001) ||
	    wc3d_put(writer, 0x5b000001) ||
	    writer->count - start != WC3D_FRAGMENT_FLUSH_WORDS)
		return -1;
	return 0;
}

/*
 * Exact ordinary-RGB, one-rectangle vendor swap sequence.  Solaris
 * ogl_ifb_swap_buffers emits the bank-0x64 bit-1 frame first, then
 * ogl_ifb_fill_control_planes selects physical IMAGE buffer 0 or 1 over the
 * full drawable.  RHEL3 independently uses the same 0x13010000/0x13010100
 * header pair.  Hardware proved both selections at 1280x1024.
 */
static inline int
wc3d_build_swap(struct wc3d_writer *writer, wc3d_u32 buffer,
		wc3d_u32 width, wc3d_u32 height)
{
	wc3d_u32 start = writer->count;

	if (buffer > 1 || !width || !height ||
	    width > 0xffff || height > 0xffff)
		return -1;
	if (wc3d_put(writer, 0x00400006) ||
	    wc3d_put(writer, 0x5b000002) ||
	    wc3d_put(writer, 0x5a000000) ||
	    wc3d_put(writer, 0x64000002) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, 0x5a000001) ||
	    wc3d_put(writer, 0x5b000001) ||
	    wc3d_put(writer, 0x00400009) ||
	    wc3d_put(writer, 0x5b000002) ||
	    wc3d_put(writer, 0x5a000000) ||
	    wc3d_put(writer, 0x51000000) ||
	    wc3d_put(writer, 0x13010000 | (buffer << 8)) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, (height << 16) | width) ||
	    wc3d_put(writer, 0x5c0000ff) ||
	    wc3d_put(writer, 0x5a000001) ||
	    wc3d_put(writer, 0x5b000001) ||
	    writer->count - start != WC3D_SWAP_WORDS)
		return -1;
	return 0;
}

/*
 * Exact render commands selected by __TCReadPixels@0013cf4c for the bounded
 * cases.  The word is 0x4B......02 where B selects the BUFFER and the middle
 * field the host element width, read straight out of that function's arms:
 *
 *	colour   0x41000002 | __CGColorFormatUB[fmt]  (B=1; RGB/UBYTE = 0x41708002)
 *	depth    0x43001002                           (B=3, 4 bytes/pixel)
 *	stencil  0x44001002                           (B=4, 4 bytes/pixel)
 *
 * Depth's and stencil's four-byte forms differ ONLY in the buffer nibble, and
 * the depth one is already proven on silicon here, which is what makes the
 * stencil command a transcription rather than a guess.  (The vendor also has
 * 1- and 2-byte stencil forms, 0x4400a002 and 0x44007002; we do not use them,
 * and its own row stride is wrong for both -- see
 * findings/phase8_go_wild/A2_A3_re_gate_2026-08-22.md section 7.)
 */
#define WC3D_READBACK_RENDER_COLOR	0x41f08002u
#define WC3D_READBACK_RENDER_DEPTH	0x43001002u
#define WC3D_READBACK_RENDER_STENCIL	0x44001002u

/*
 * Exact RHEL3 ICDReadPixels command side for a four-byte pixel rectangle.
 * The caller must place a width*height*4-byte device-to-host DB-read DMA
 * descriptor after this setup and before wc3d_build_readback_close(); those
 * three descriptors are one ordered operation.
 *
 * x/y use the GL lower-left origin.  ICDReadPixels converts y to the
 * hardware's top-origin coordinate in the request packet.
 */
static inline int
wc3d_build_readback_rect_setup_render(struct wc3d_writer *writer,
				      const struct wc3d_target *target,
				      wc3d_u32 x, wc3d_u32 y,
				      wc3d_u32 width, wc3d_u32 height,
				      wc3d_u32 render_command)
{
	wc3d_u32 start = writer->count;
	wc3d_u32 pixel_base;
	wc3d_u32 route;
	wc3d_u32 source;

	if (!target->valid || target->num_cougars != 2 ||
	    !width || !height || width > 0xffff || height > 0xffff ||
	    x >= target->width || y >= target->height ||
	    width > target->width - x || height > target->height - y ||
	    (render_command != WC3D_READBACK_RENDER_COLOR &&
	     render_command != WC3D_READBACK_RENDER_DEPTH &&
	     render_command != WC3D_READBACK_RENDER_STENCIL))
		return -1;
	/*
	 * ICDReadPixels uses the ordinary display route, mode and an implicit
	 * zero base for a window.  Only a private pbuffer enables READ base and
	 * supplies its pitch/base word.
	 */
	route = target->explicit_base ? target->route | 0x0000ff00 :
					 target->route;
	pixel_base = target->explicit_base ? target->pixel_pitch_base : 0;
	source = ((target->height - 1 - y) << 16) | (x & 0xffff);

	/*
	 * Default pixel-transfer state, followed by PassThrough-open and
	 * ICDReadPixels' display/pbuffer packet.
	 */
	if (wc3d_put(writer, 0x00400004) ||
	    wc3d_put(writer, 0x5b000002) ||
	    wc3d_put(writer, 0x5a000000) ||
	    wc3d_put(writer, 0x53000000) ||
	    wc3d_put(writer, 0x54ff00ff) ||
	    wc3d_put(writer, 0x00400004) ||
	    wc3d_put(writer, 0x61000001) ||
	    wc3d_put(writer, 0x00201000) ||
	    wc3d_put(writer, 0x5a000001) ||
	    wc3d_put(writer, 0x5b000001) ||
	    wc3d_put(writer, 0x00400002) ||
	    wc3d_put(writer, 0x5b000002) ||
	    wc3d_put(writer, 0x5a000000) ||
	    wc3d_put(writer, 0x00400010) ||
	    wc3d_put(writer, route) ||
	    wc3d_put(writer, 0x5c0000ff) ||
	    wc3d_put(writer, 0x64080200) ||
	    wc3d_put(writer, target->color_mode) ||
	    wc3d_put(writer, pixel_base) ||
	    wc3d_put(writer, 0x51000000) ||
	    wc3d_put(writer, 0x51000000) ||
	    wc3d_put(writer, 0x51000000) ||
	    wc3d_put(writer, 0x51000000) ||
	    wc3d_put(writer, render_command) ||
	    wc3d_put(writer, source) ||
	    wc3d_put(writer, (height << 16) | width) ||
	    wc3d_put(writer, 0x51000000) ||
	    wc3d_put(writer, 0x51000000) ||
	    wc3d_put(writer, 0x51000000) ||
	    wc3d_put(writer, 0x51000000) ||
	    writer->count - start != WC3D_READBACK_SETUP_WORDS)
		return -1;
	return 0;
}

static inline int
wc3d_build_readback_rect_setup(struct wc3d_writer *writer,
			       const struct wc3d_target *target,
			       wc3d_u32 x, wc3d_u32 y,
			       wc3d_u32 width, wc3d_u32 height)
{
	return wc3d_build_readback_rect_setup_render(
		writer, target, x, y, width, height,
		WC3D_READBACK_RENDER_COLOR);
}

static inline int
wc3d_build_depth_readback_rect_setup(struct wc3d_writer *writer,
				     const struct wc3d_target *target,
				     wc3d_u32 x, wc3d_u32 y,
				     wc3d_u32 width, wc3d_u32 height)
{
	return wc3d_build_readback_rect_setup_render(
		writer, target, x, y, width, height,
		WC3D_READBACK_RENDER_DEPTH);
}

static inline int
wc3d_build_stencil_readback_rect_setup(struct wc3d_writer *writer,
				       const struct wc3d_target *target,
				       wc3d_u32 x, wc3d_u32 y,
				       wc3d_u32 width, wc3d_u32 height)
{
	return wc3d_build_readback_rect_setup_render(
		writer, target, x, y, width, height,
		WC3D_READBACK_RENDER_STENCIL);
}

static inline int
wc3d_build_readback_setup(struct wc3d_writer *writer,
			  const struct wc3d_target *target,
			  wc3d_u32 x, wc3d_u32 y)
{
	return wc3d_build_readback_rect_setup(writer, target, x, y, 1, 1);
}

static inline int wc3d_build_readback_close(struct wc3d_writer *writer)
{
	wc3d_u32 start = writer->count;

	if (wc3d_put(writer, 0x00400002) ||
	    wc3d_put(writer, 0x5a000001) ||
	    wc3d_put(writer, 0x5b000001) ||
	    writer->count - start != WC3D_READBACK_CLOSE_WORDS)
		return -1;
	return 0;
}

/* ---- Texture memory upload/readback ------------------------------------ *
 *
 * Both blocks are transcriptions of the RHEL3 *kernel* driver's own texture
 * DMA immediate-word images.  ABI 1.21 extends the hardware-proved 2D RGBA8
 * case with the same producer's dimension-3 setup/configuration and W/H/D
 * transfer geometry; format, level, border and allocation mode stay bounded.
 * Word-by-word evidence and the envelope arithmetic that pins every packet
 * length are in findings/phase7_dri/p3_texture_command_oracle_2026-07-31.md
 * section 5 (and the companion p3_texture_word_level_spec, sections 5b/6/7).
 *
 * Nothing here depends on the Solaris side.  The two packet lengths that are
 * not already proved in the companion spec are pinned by the RHEL3 envelopes:
 *   0x36|format -> header + 3 geometry words + w*h data  (C3RestoreMap, whose
 *      0x00400000 envelope is (w*h + immWords - 1) and balances only at that);
 *   0x42|format -> header + 3 geometry words             (C3SaveMap, whose
 *      0x00400010 envelope balances only at 4, given 0x51000000 is one word --
 *      itself pinned by WCDmaTransfer's cougarNop descriptor sending exactly
 *      one such word with dwControlAndTransferCount = 0x4000004).
 */
#define WC3D_TEX_UPLOAD_HDR_WORDS	18u
/*
 * A PassThrough segment's word count lives in a 22-bit field and the envelope
 * carries count-1, so one segment reaches 0x400000 words.  A map larger than
 * that -- or, for this driver, larger than one bounce buffer -- is streamed as
 * several segments; see wc3d_build_texture_upload_continue().
 */
#define WC3D_TEX_SEGMENT_MAX_WORDS	0x00400000u
#define WC3D_TEX_READBACK_WORDS		17u
#define WC3D_TEX_OPEN_WORDS		7u
#define WC3D_TEX_CLOSE_WORDS		3u

/* RGBA8: __CGTexelFormatTable[0], restore bits 0x00f08000 / save 0x00f08000. */
#define WC3D_TEX_RGBA8_UPLOAD_CMD	0x36f08000u
#define WC3D_TEX_RGBA8_READBACK_CMD	0x42f08000u
/* CGSetupControl[dimension] | 0x1000000. */
#define WC3D_TEX_SETUP_CONTROL_2D	0x01001000u
#define WC3D_TEX_SETUP_CONTROL_3D	0x01002000u
/* One allocator block is 2048 bytes; the address register counts 4-byte units,
 * so one block advances the address by 0x200.  RGBA8 tiles 16x32 texels. */
#define WC3D_TEX_BLOCK_BYTES		2048u
#define WC3D_TEX_ADDRESS_PER_BLOCK	0x200u
#define WC3D_TEX_RGBA8_TILE_W		16u
#define WC3D_TEX_RGBA8_TILE_H		32u
#define WC3D_TEX_RGBA8_VOLUME_TILE_W	8u
#define WC3D_TEX_RGBA8_VOLUME_TILE_H	8u
#define WC3D_TEX_RGBA8_VOLUME_TILE_D	8u

#define WC3D_TEX_TARGET_2D		2u
#define WC3D_TEX_TARGET_3D		3u

/*
 * PassThrough segment bracket.
 *
 * ATTEMPT 1 OMITTED THIS AND THE ENGINE STALLED (see the write-up, section 5b).
 * Neither C3RestoreMap nor C3FillTextureFrame emits it, because in the vendor
 * flow the CLIENT has already opened the segment: __C3ValidateSystem wraps
 * __CGLoadTextureFrames in `0x400002, 0x5b000002, 0x5a000000` ...
 * `0x400002, 0x5a000001, 0x5b000001`, and the kernel's texture DMAs are issued
 * while that segment is still open.  A kernel-standalone submission has no
 * such enclosing transaction and must open one itself.
 *
 * The open sequence is the one __TCDrawTexelsColor emits immediately before
 * the load frame (companion spec section 5a) -- byte-identical to the prologue
 * of wc3d_build_readback_rect_setup above, which is hardware-proven here.
 */
static inline int wc3d_build_tex_segment_open(struct wc3d_writer *writer)
{
	wc3d_u32 start = writer->count;

	if (wc3d_put(writer, 0x00400006) ||
	    wc3d_put(writer, 0x5b000002) ||
	    wc3d_put(writer, 0x5a000000) ||
	    wc3d_put(writer, 0x53000000) ||
	    wc3d_put(writer, 0x54ff00ff) ||
	    wc3d_put(writer, 0x61080000) ||	/* bit 19 only -> one operand */
	    wc3d_put(writer, 0xff000000) ||
	    writer->count - start != WC3D_TEX_OPEN_WORDS)
		return -1;
	return 0;
}

static inline int wc3d_build_tex_segment_close(struct wc3d_writer *writer)
{
	wc3d_u32 start = writer->count;

	if (wc3d_put(writer, 0x00400002) ||
	    wc3d_put(writer, 0x5a000001) ||
	    wc3d_put(writer, 0x5b000001) ||
	    writer->count - start != WC3D_TEX_CLOSE_WORDS)
		return -1;
	return 0;
}

static inline wc3d_u32 wc3d_tex_log2(wc3d_u32 v)
{
	wc3d_u32 n = 0;

	while (v > 1u) {
		v >>= 1;
		n++;
	}
	return n;
}

static inline int wc3d_tex_is_pot(wc3d_u32 v)
{
	return v && !(v & (v - 1u));
}

/* RGBA8 footprint in allocator blocks.  The RHEL3 map producer uses 16x32 for
 * dimension 2 and 8x8x8 for dimension 3; either tile is exactly 2048 bytes. */
static inline wc3d_u32 wc3d_tex_rgba8_blocks(wc3d_u32 width, wc3d_u32 height)
{
	wc3d_u32 tiles_x = (width + WC3D_TEX_RGBA8_TILE_W - 1u) /
			   WC3D_TEX_RGBA8_TILE_W;
	wc3d_u32 tiles_y = (height + WC3D_TEX_RGBA8_TILE_H - 1u) /
			   WC3D_TEX_RGBA8_TILE_H;

	return tiles_x * tiles_y;
}

static inline wc3d_u32
wc3d_tex_rgba8_volume_blocks(wc3d_u32 width, wc3d_u32 height,
			     wc3d_u32 depth)
{
	wc3d_u32 tiles_x = (width + WC3D_TEX_RGBA8_VOLUME_TILE_W - 1u) /
			   WC3D_TEX_RGBA8_VOLUME_TILE_W;
	wc3d_u32 tiles_y = (height + WC3D_TEX_RGBA8_VOLUME_TILE_H - 1u) /
			   WC3D_TEX_RGBA8_VOLUME_TILE_H;
	wc3d_u32 tiles_z = (depth + WC3D_TEX_RGBA8_VOLUME_TILE_D - 1u) /
			   WC3D_TEX_RGBA8_VOLUME_TILE_D;

	return tiles_x * tiles_y * tiles_z;
}

static inline wc3d_u32
wc3d_tex_rgba8_target_blocks(wc3d_u32 target, wc3d_u32 width,
			     wc3d_u32 height, wc3d_u32 depth)
{
	return target == WC3D_TEX_TARGET_3D ?
		wc3d_tex_rgba8_volume_blocks(width, height, depth) :
		wc3d_tex_rgba8_blocks(width, height);
}

/*
 * configuration register (0x62 group bit 1), load/restore form:
 *   border<<31 | log2(depth)<<8 | log2(width) | log2(height)<<4 | texMemFormat
 * Bounded case: border 0, depth 1, textureMemoryFormat 0 (RGBA8).
 */
static inline wc3d_u32
wc3d_tex_configuration(wc3d_u32 width, wc3d_u32 height, wc3d_u32 depth)
{
	return wc3d_tex_log2(width) | (wc3d_tex_log2(height) << 4) |
	       (wc3d_tex_log2(depth) << 8);
}

static inline wc3d_u32 wc3d_tex_setup_control(wc3d_u32 target)
{
	return target == WC3D_TEX_TARGET_3D ? WC3D_TEX_SETUP_CONTROL_3D :
						 WC3D_TEX_SETUP_CONTROL_2D;
}

static inline int wc3d_tex_target_valid(wc3d_u32 target, wc3d_u32 depth)
{
	return (target == WC3D_TEX_TARGET_2D && depth == 1u) ||
	       (target == WC3D_TEX_TARGET_3D && wc3d_tex_is_pot(depth) &&
		depth <= 2048u);
}

/*
 * Upload command header, C3RestoreMap @0002699f restricted to n = 1.
 * The caller appends exactly `payload_words` texel dwords immediately after.
 *
 * `payload_words` is the whole map when it fits in one segment and the FIRST
 * instalment when it does not.  That split is the vendor's:
 * C3RestoreMap@0002699f (/clean/rhel3_wildcat_kernel_driver) computes
 *
 *   words = (dwByteCount >> 2) + dwImmWordCount - 1;
 *   if (words < 0x400000) { envelope = words | 0x400000; CGStartDma(); }
 *   else {
 *           dwByteCount   = (0x400000 - dwImmWordCount) * 4;
 *           envelope      = (dwImmWordCount - 1) +
 *                           (0x400000 - dwImmWordCount) | 0x400000;
 *           CGStartDma();                      -- header + as much as fits
 *           pHostBuffer  += dwByteCount;
 *           dwImmWordCount = 1;                -- from here, just an envelope
 *           for (left = size - dwByteCount; left; left -= dwByteCount) {
 *                   dwByteCount = min(left, 0xfffffc);
 *                   envelope    = (dwByteCount >> 2) | 0x400000;
 *                   CGStartDma();
 *                   pHostBuffer += dwByteCount;
 *           }
 *   }
 *
 * i.e. the texel stream continues across further bare segments with no second
 * header: the map's configuration and address are established once.
 *
 * load_mask is the Cougar set the texels are broadcast to (3 for the mirrored
 * two-Cougar single-head case); route_mask is HScreen[head].dwSubsystemMask,
 * which for head 0 with 2 subsystem bits per head is also 3 -- that is the
 * mechanism by which one transfer writes both Cougars at the same address.
 */
static inline int
wc3d_build_texture_upload(struct wc3d_writer *writer, wc3d_u32 target,
			  wc3d_u32 width, wc3d_u32 height, wc3d_u32 depth,
			  wc3d_u32 address,
			  wc3d_u32 load_mask, wc3d_u32 route_mask,
			  wc3d_u32 payload_words)
{
	wc3d_u32 start = writer->count;
	wc3d_u64 payload64 = (wc3d_u64)width * height * depth;

	if (!wc3d_tex_is_pot(width) || !wc3d_tex_is_pot(height) ||
	    width > 2048u || height > 2048u ||
	    !wc3d_tex_target_valid(target, depth) ||
	    !payload_words || payload_words > payload64 ||
	    payload_words > WC3D_TEX_SEGMENT_MAX_WORDS -
			    WC3D_TEX_UPLOAD_HDR_WORDS ||
	    !load_mask || load_mask > 0xffu ||
	    !route_mask || route_mask > 0xffu)
		return -1;
	if (wc3d_put(writer, 0x00400000u |
			     (payload_words + WC3D_TEX_UPLOAD_HDR_WORDS - 1u)) ||
	    wc3d_put(writer, 0x54ff00ff) ||
	    wc3d_put(writer, 0x5c000000u | load_mask) ||
	    wc3d_put(writer, 0x61080001) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, 0xff000000) ||
	    wc3d_put(writer, 0x62100003) ||
	    wc3d_put(writer, wc3d_tex_setup_control(target)) ||
	    wc3d_put(writer, wc3d_tex_configuration(width, height, depth)) ||
	    wc3d_put(writer, 0x00000000) ||	/* miscControl: SGIS colour mask */
	    wc3d_put(writer, 0x5c000000u | route_mask) ||
	    wc3d_put(writer, 0x62000008) ||
	    wc3d_put(writer, address) ||
	    wc3d_put(writer, 0x5c000000u | load_mask) ||
	    wc3d_put(writer, WC3D_TEX_RGBA8_UPLOAD_CMD) ||
	    wc3d_put(writer, width << 16) ||
	    wc3d_put(writer, height << 16) ||
	    wc3d_put(writer, depth << 16) ||
	    writer->count - start != WC3D_TEX_UPLOAD_HDR_WORDS)
		return -1;
	return 0;
}

/*
 * The next instalment of a map whose texels did not fit in the header's own
 * segment: one bare envelope word, followed by exactly `payload_words` texel
 * dwords.  C3RestoreMap sets dwImmWordCount = 1 for these and writes the
 * envelope as (dwByteCount >> 2) | 0x400000, so the count field again holds
 * one less than the segment's total word count.
 */
static inline int
wc3d_build_texture_upload_continue(struct wc3d_writer *writer,
				   wc3d_u32 payload_words)
{
	wc3d_u32 start = writer->count;

	if (!payload_words ||
	    payload_words > WC3D_TEX_SEGMENT_MAX_WORDS - 1u ||
	    wc3d_put(writer, 0x00400000u | payload_words) ||
	    writer->count - start != 1u)
		return -1;
	return 0;
}

/*
 * Readback command block, C3SaveMap @000266db restricted to extent 1.
 * The caller follows this with a device-to-host read descriptor of
 * width*height*4 bytes; no data words belong to this block.
 */
static inline int
wc3d_build_texture_readback(struct wc3d_writer *writer, wc3d_u32 target,
			    wc3d_u32 width, wc3d_u32 height,
			    wc3d_u32 depth, wc3d_u32 address,
			    wc3d_u32 cougar)
{
	wc3d_u32 start = writer->count;

	if (!wc3d_tex_is_pot(width) || !wc3d_tex_is_pot(height) ||
	    width > 2048u || height > 2048u ||
	    !wc3d_tex_target_valid(target, depth) || cougar > 7u)
		return -1;
	if (wc3d_put(writer, 0x00400000u | (WC3D_TEX_READBACK_WORDS - 1u)) ||
	    wc3d_put(writer, 0x54ff00ffu | (0x100u << cougar)) ||
	    wc3d_put(writer, 0x5c0000ff) ||
	    wc3d_put(writer, 0x61000001) ||
	    wc3d_put(writer, 0x00000000) ||	/* GCR */
	    wc3d_put(writer, 0x6200000b) ||
	    wc3d_put(writer, wc3d_tex_setup_control(target)) ||
	    wc3d_put(writer, wc3d_tex_configuration(width, height, depth)) ||
	    wc3d_put(writer, address) ||
	    wc3d_put(writer, WC3D_TEX_RGBA8_READBACK_CMD) ||
	    wc3d_put(writer, width << 16) ||
	    wc3d_put(writer, height << 16) ||
	    wc3d_put(writer, depth << 16) ||
	    wc3d_put(writer, 0x51000000) ||
	    wc3d_put(writer, 0x51000000) ||
	    wc3d_put(writer, 0x51000000) ||
	    wc3d_put(writer, 0x51000000) ||
	    writer->count - start != WC3D_TEX_READBACK_WORDS)
		return -1;
	return 0;
}

#endif /* _WILDCAT_3D_BOOTSTRAP_H_ */
