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
#include "wildcat_cougar_regs.h"
#ifdef __KERNEL__
#include <linux/types.h>
typedef u8 wc3d_u8;
typedef u32 wc3d_u32;
typedef u64 wc3d_u64;
typedef s32 wc3d_s32;
#else
#include <stdint.h>
typedef uint8_t wc3d_u8;
typedef uint32_t wc3d_u32;
typedef uint64_t wc3d_u64;
typedef int32_t wc3d_s32;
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
/*
 * One accumulation operation: the ogl_ifb_accum stage bracket before and
 * after, the kernel's base/write-mask bind, the ogl_ifb_eval_scissor frame,
 * the 41-word operation frame with its 35-word inline restore, and the
 * write-mask return.
 */
#define WC3D_ACCUM_CLEAR_WORDS		26u
#define WC3D_ACCUM_STAGE_BRACKET_WORDS	11u
#define WC3D_ACCUM_BIND_WORDS		9u
#define WC3D_ACCUM_SCISSOR_WORDS	10u
#define WC3D_ACCUM_OP_WORDS		41u
#define WC3D_ACCUM_RESTORE_WORDS	35u
#define WC3D_ACCUM_MASK_RETURN_WORDS	7u
#define WC3D_ACCUM_WORDS		(2u * WC3D_ACCUM_STAGE_BRACKET_WORDS + \
					 WC3D_ACCUM_BIND_WORDS + \
					 WC3D_ACCUM_SCISSOR_WORDS + \
					 WC3D_ACCUM_OP_WORDS + \
					 WC3D_ACCUM_RESTORE_WORDS + \
					 WC3D_ACCUM_MASK_RETURN_WORDS)
#define WC3D_ACCUM_MAX_WORDS		WC3D_ACCUM_WORDS
/*
 * Bootstrap-image values of every register the Sun accumulation envelope
 * saves around its operation, by wc3d_system_state index.  Solaris restores
 * them from its context shadow; on this stack the shadow is the first-use
 * image, because Mesa re-emits CG_GCR/CG_ADTSTCTRL on every submission and
 * CG_STEN/CG_BLNDCTRL/CG_DLCTRL/the stage words whenever the feature is live,
 * the kernel preamble re-emits the colour mode, and the 2D machine restore
 * rewrites CG_DEPTH and the foreground colour.  The colour matrix has no other
 * producer at all.  check_wc3d_accum verifies each value against the image.
 */
#define WC3D_ACCUM_GCR_NORMAL		0x80201000u	/* [0x001] CG_GCR */
#define WC3D_ACCUM_GCR_SCISSOR		0x00100000u	/* ogl_ifb_eval_scissor */
#define WC3D_ACCUM_GCR_KEEP_MASK	0x7035d7cfu
#define WC3D_ACCUM_GCR_RMW		0x0c000010u
#define WC3D_ACCUM_DEPTH_NORMAL		0x7fffffffu	/* [0x00d] CG_DEPTH */
#define WC3D_ACCUM_FG_NORMAL		0xffffffffu	/* [0x014] 0x2093 */
#define WC3D_ACCUM_ADTST_NORMAL		0x00010700u	/* [0x02d] CG_ADTSTCTRL */
#define WC3D_ACCUM_STEN_NORMAL		0x0000ff00u	/* [0x02f] CG_STEN */
#define WC3D_ACCUM_BLEND_NORMAL		0x00000011u	/* [0x030] CG_BLNDCTRL */
#define WC3D_ACCUM_DLCTRL_NORMAL	0x00330000u	/* [0x034] CG_DLCTRL */
#define WC3D_ACCUM_STAGE01_NORMAL	0x00021021u	/* [0x291], [0x296] */
#define WC3D_ACCUM_STAGE2_NORMAL	0x00000000u	/* [0x29b] */
#define WC3D_MSAA_TILE_BYTES		0x4000u
#define WC3D_MSAA_SAMPLES_4		4u
#define WC3D_MSAA_SAMPLES_8		8u
#define WC3D_MSAA_SAMPLES_16		16u
#define WC3D_MSAA_MODE_4X		0x800021efu
#define WC3D_MSAA_MODE_DISABLED		0x800021edu
#define WC3D_MSAA_MODE_8X		0x000011dfu
#define WC3D_MSAA_MODE_8X_DISABLED	0x000011ddu
#define WC3D_MSAA_MODE_16X		0x000001cfu
#define WC3D_MSAA_MODE_16X_DISABLED	0x000001cdu

static inline wc3d_u32 wc3d_msaa_mode_disabled(wc3d_u32 samples)
{
	switch (samples) {
	case WC3D_MSAA_SAMPLES_4:
		return WC3D_MSAA_MODE_DISABLED;
	case WC3D_MSAA_SAMPLES_8:
		return WC3D_MSAA_MODE_8X_DISABLED;
	case WC3D_MSAA_SAMPLES_16:
		return WC3D_MSAA_MODE_16X_DISABLED;
	default:
		return 0;
	}
}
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

#define WC3D_ACCUM_CLEAR		0u
#define WC3D_ACCUM_LOAD		1u
#define WC3D_ACCUM_ACCUM		2u
#define WC3D_ACCUM_RETURN		3u
#define WC3D_ACCUM_MULT		4u
#define WC3D_ACCUM_ADD		5u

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
	 * Does this target have an alpha buffer?  0 sets the colour mode's
	 * "no alpha buffer" bit (WC3D_FRAMEBUFFER_MODE_NO_ALPHA) and makes an
	 * accumulation RETURN write opaque alpha.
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
	WC_CG_PACKET_HEADER(1), WC_CG_SET_PIPELINE_ROUTING(0x0101ffu), WC_CG_PACKET_HEADER(24), WC_CG_LOAD_RANGE(0x61, CG_GCR, CG_FOGFACTOR),
	0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0xffffffff, 0x00000000,
	0x00000000, 0xffffffff, 0x00008000, 0x00008000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0xffffffff,
	0xffff0000, 0xffffffff, 0x00000000, WC_CG_PACKET_HEADER(18),
	WC_CG_LOAD_RANGE(0x63, CG_TXTENV, CG_MSCTRL), 0x00000000, 0xffffffff, 0x00000000,
	0x00000000, 0x7fff7fff, 0x03000000, 0x03000000,
	0x80070700, 0x00000000, 0x00000000, 0x00000000,
	0xffffffff, 0xffffffff, 0xffffffff, 0x00030000,
	0xffffffff, 0x00000000, WC_CG_PACKET_HEADER(16), WC_CG_INIT_SYSTEM_GROUP,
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
	    (samples != WC3D_MSAA_SAMPLES_4 &&
	     samples != WC3D_MSAA_SAMPLES_8 &&
	     samples != WC3D_MSAA_SAMPLES_16) ||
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
	wc3d_u64 accum_per_cougar_offset, accum_base_tile;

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

	/*
	 * RHEL3 is authoritative for accumulation.  CGFBufMemMap returns a tile
	 * index, and both ICDAccumHW's global target and
	 * CGPixelBufferAccumFBufMem's private target encode exactly
	 *
	 *     (pitch_in_64_pixel_blocks << 16) | allocation_base_tile
	 *
	 * Keep the colour and accumulation allocations contiguous in our one
	 * kernel-owned reservation, but point ACCUM at the first tile after the
	 * colour half.  The Solaris pbuffer expression previously used here has
	 * unresolved units and produced an out-of-range framebuffer address.
	 */
	accum_per_cougar_offset = per_cougar_offset +
		target->color_bytes_per_cougar;
	if (accum_per_cougar_offset & (WC3D_TILE_BYTES - 1))
		return -1;
	accum_base_tile = accum_per_cougar_offset / WC3D_TILE_BYTES;
	if (accum_base_tile > 0xffff)
		return -1;

	target->global_byte_offset = (wc3d_u32)global_offset;
	target->per_cougar_byte_offset = (wc3d_u32)per_cougar_offset;
	target->pixel_pitch_base = (target->pitch32 << 16) |
		(wc3d_u32)(per_cougar_offset >> 14);
	target->accum_pitch_base = (target->pitch64 << 16) |
		(wc3d_u32)accum_base_tile;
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
	target->plane_mask_control = WC_CG_MSKCTRL_TRUECOLOR;
	target->route = WC3D_ROUTE_BOTH;
	return wc3d_rebase_target(target, global_offset, vram_bytes);
}

/*
 * A GLX server builds its immutable FBConfig list before Xorg replaces the
 * firmware console mode.  Report the multisample feature from the exact bounded mode
 * whose complete store was proved, rather than from that transient console
 * layout.  Enabling the lifetime still replans against the live mode and its
 * real reservations in wc_msaa_plan_locked().
 */
#define WC3D_MSAA_FEATURE_WIDTH		1024u
#define WC3D_MSAA_FEATURE_HEIGHT	768u

static inline int
wc3d_plan_msaa_feature_store_at(struct wc3d_msaa_layout *layout,
			      wc3d_u32 width, wc3d_u32 height,
			      wc3d_u32 samples, wc3d_u32 num_cougars,
			      wc3d_u64 vram_bytes)
{
	struct wc3d_target display_target, private_target;
	wc3d_u64 display_end, private_end, reserved_end;

	if (wc3d_plan_target(&display_target, width, height,
			     width, num_cougars,
			     vram_bytes, 1) ||
	    wc3d_plan_target(&private_target, width, height,
			     width, num_cougars,
			     vram_bytes, 0))
		return -1;
	display_end = (wc3d_u64)display_target.global_byte_offset +
		display_target.total_bytes;
	private_end = (wc3d_u64)private_target.global_byte_offset +
		private_target.total_bytes;
	reserved_end = display_end > private_end ? display_end : private_end;
	return wc3d_plan_msaa_store(layout, width, height, num_cougars,
				    samples, vram_bytes,
				    reserved_end);
}

static inline int
wc3d_plan_msaa_feature_store(struct wc3d_msaa_layout *layout,
			      wc3d_u32 num_cougars, wc3d_u64 vram_bytes)
{
	return wc3d_plan_msaa_feature_store_at(layout,
			WC3D_MSAA_FEATURE_WIDTH, WC3D_MSAA_FEATURE_HEIGHT,
			WC3D_MSAA_SAMPLES_4, num_cougars, vram_bytes);
}

/*
 * Zero-backed sparse system payload.  Designators correspond directly to
 * aStateWords08[0x000..0x2bd] in kernel_3d_bootstrap_sparse_state.tsv.
 */
static const wc3d_u32 wc3d_system_state[WC3D_SYSTEM_WORDS] = {
	[0x000] = WC_CG_LOAD_RANGE(0x61, CG_GCR, CG_FOGFACTOR),
	[0x001] = WC_CG_GEOMETRY_MODE_BASE,
	[0x005] = 0x00000f00,
	[0x006] = 0xffffffff,
	[0x008] = 0x050ffc00,
	[0x00b] = 0x00080000,
	[0x00c] = 0x00080000,
	[0x00d] = WC3D_ACCUM_DEPTH_NORMAL,
	[0x013] = WC_F32_ONE,
	[0x014] = WC3D_ACCUM_FG_NORMAL,
	[0x015] = 0xff000000,
	[0x018] = WC_CG_DEFAULT_SYSTEM_GROUP,
	[0x01a] = 0x00000001,
	[0x01c] = 0x04000400,
	[0x01e] = 0x04000400,
	[0x020] = 0x04000400,
	[0x021] = WC_CG_MSKCTRL_TRUECOLOR,
	[0x022] = WC3D_CLEAR_MODE_DISPLAY,
	[0x025] = 0x80000000,
	[0x026] = 0xffffffff,
	[0x027] = WC_CG_LOAD_RANGE(0x63, CG_FOGCTRL, CG_MSCTRL),
	[0x02a] = 0x10001000,
	[0x02c] = 0x07000000,
	[0x02d] = WC3D_ACCUM_ADTST_NORMAL,
	[0x02e] = 0x0e00ff00,
	[0x02f] = WC3D_ACCUM_STEN_NORMAL,
	[0x030] = WC3D_ACCUM_BLEND_NORMAL,
	[0x033] = 0xffffffff,
	[0x034] = WC_CG_DLCTRL_COPY,
	[0x035] = 0xffffffff,
	[0x037] = WC_CG_OPCODE(WC_CG_OP_LOAD_POLYGON_STIPPLE),
	[0x038 ... 0x057] = 0xffffffff,
	[0x058] = WC_CG_OPCODE(WC_CG_OP_LOAD_FOG_TABLE),
	[0x079] = WC_CG_LOAD_COLOR_MATRIX,
	[0x07a] = WC_F32_ONE,
	[0x07f] = WC_F32_ONE,
	[0x084] = WC_F32_ONE,
	[0x089] = WC_F32_ONE,
	[0x08e] = (WC_CG_OPCODE(WC_CG_OP_LOAD_PIPELINE_COLOR_TABLE) | 0x20000u),
	[0x18f] = (WC_CG_OPCODE(WC_CG_OP_LOAD_PIPELINE_COLOR_TABLE) | 0x10000u),
	[0x290] = WC_CG_LOAD_TEX_STAGE(0, 0xf),
	[0x291] = 0x00021021,
	[0x292] = 0x00000021,
	[0x293] = 0x00000021,
	[0x295] = WC_CG_LOAD_TEX_STAGE(1, 0xf),
	[0x296] = 0x00021021,
	[0x297] = 0x00000021,
	[0x298] = 0x00000021,
	[0x29a] = WC_CG_LOAD_TEX_STAGE(2, 0xf),
	[0x29f] = WC3D_ROUTE_BOTH,
	[0x2a0] = WC_CG_LOAD_ROUTING_ALL,
	[0x2a1] = WC_CG_ACCUMBUFBASE_PIXELBUFRDBASE_GROUP,
	[0x2a5] = WC_CG_ACCUMBUFBASE_PIXELBUFRDBASE_GROUP,
	[0x2a9] = WC_CG_DEFAULT_TEXTURE_GROUP,
	[0x2aa] = 0x20001600,
	[0x2ac] = 0x7e000000,
};

/* Fixed 203-word first-use image; byte-equivalent to __TCDefaultBDUState. */
static const wc3d_u32 wc3d_bdu_state[WC3D_BDU_WORDS] = {
	0x00000000, 0x00000000, 0x00000000, 0x00000000,
	WC_F32_ONE, WC_F32_ONE, WC_F32_ONE, WC_F32_ONE,
	0x00000000, 0x00000000, 0x00000000, 0x00000000,
	WC_F32_ONE, WC_F32_ONE, WC_F32_ONE, WC_F32_ONE,
	0x00000000, 0x00000000, 0x00000000, 0x00000000,
	WC_F32_ONE, WC_F32_ONE, WC_F32_ONE, WC_F32_ONE,
	0x00000000, 0x00000000, 0x00000000, 0x00000000,
	WC_F32_ONE, WC_F32_ONE, WC_F32_ONE, WC_F32_ONE,
	0x00000000, 0x00000000, WC_F32_ONE, 0x00000001,
	0x00000000, 0x00000000, 0x00000000, WC_F32_ONE,
	0x00000000, 0x00000000, WC_F32_ONE, 0x00000001,
	0x00000000, 0x00000000, 0x00000000, WC_F32_ONE,
	0x00000000, 0x00000000, WC_F32_ONE, 0x00000001,
	0x00000000, 0x00000000, 0x00000000, WC_F32_ONE,
	0x00000000, 0x00000000, WC_F32_ONE, 0x00000001,
	0x00000000, 0x00000000, 0x00000000, WC_F32_ONE,
	WC_F32_POINT_TWO, WC_F32_POINT_TWO, WC_F32_POINT_TWO, 0x00000000,
	WC_F32_POINT_EIGHT, WC_F32_POINT_EIGHT, WC_F32_POINT_EIGHT, WC_F32_ONE,
	WC_F32_POINT_TWO, WC_F32_POINT_TWO, WC_F32_POINT_TWO, 0x00000000,
	WC_F32_POINT_EIGHT, WC_F32_POINT_EIGHT, WC_F32_POINT_EIGHT, WC_F32_ONE,
	WC_F32_POINT_TWO, WC_F32_POINT_TWO, WC_F32_POINT_TWO, 0x00000000,
	WC_F32_POINT_EIGHT, WC_F32_POINT_EIGHT, WC_F32_POINT_EIGHT, WC_F32_ONE,
	WC_F32_POINT_TWO, WC_F32_POINT_TWO, WC_F32_POINT_TWO, 0x00000000,
	WC_F32_POINT_EIGHT, WC_F32_POINT_EIGHT, WC_F32_POINT_EIGHT, WC_F32_ONE,
	0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000,
	WC_F32_POINT_TWO, WC_F32_POINT_TWO, WC_F32_POINT_TWO, 0x00000000,
	WC_F32_POINT_EIGHT, WC_F32_POINT_EIGHT, WC_F32_POINT_EIGHT, WC_F32_ONE,
	WC_F32_POINT_TWO, WC_F32_POINT_TWO, WC_F32_POINT_TWO, 0x00000000,
	WC_F32_POINT_EIGHT, WC_F32_POINT_EIGHT, WC_F32_POINT_EIGHT, WC_F32_ONE,
	WC_F32_POINT_TWO, WC_F32_POINT_TWO, WC_F32_POINT_TWO, 0x00000000,
	WC_F32_POINT_EIGHT, WC_F32_POINT_EIGHT, WC_F32_POINT_EIGHT, WC_F32_ONE,
	WC_F32_POINT_TWO, WC_F32_POINT_TWO, WC_F32_POINT_TWO, 0x00000000,
	WC_F32_POINT_EIGHT, WC_F32_POINT_EIGHT, WC_F32_POINT_EIGHT, WC_F32_ONE,
	0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, WC_F32_ONE,
	0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, WC_F32_ONE,
	0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, WC_F32_ONE,
	0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, WC_F32_ONE,
	0x00001030, 0xffffffff, 0x01ffff81, 0xffffffff,
	0x01ffff81, 0xffffffff, 0x01ffff81, 0xffffffff,
	0x01ffff81, 0x0fffffff, 0x03f00000,
};

#define WC3D_VIDX(index)	((index) - 0x2d4)

/* Zero-backed aStateWords08[0x2d4..0x655] vertex payload. */
static const wc3d_u32 wc3d_vertex_state[WC3D_VERTEX_WORDS] = {
	[WC3D_VIDX(0x2d4)] = WC_F32_ONE,
	[WC3D_VIDX(0x2d9)] = WC_F32_ONE,
	[WC3D_VIDX(0x2de)] = WC_F32_ONE,
	[WC3D_VIDX(0x2e3)] = WC_F32_ONE,
	[WC3D_VIDX(0x2f0)] = WC_TC_RASTER_OUTPUT_FN,
	[WC3D_VIDX(0x2f1)] = WC_TC_RASTER_OUTPUT_FN,
	[WC3D_VIDX(0x2f2)] = 0x0000008e,
	[WC3D_VIDX(0x2f3)] = 0x0000008e,
	[WC3D_VIDX(0x2f4)] = WC_TC_CLIP_MODE_DISABLED,
	[WC3D_VIDX(0x2f6)] = 0x000000d0,
	[WC3D_VIDX(0x2f7)] = 0x000000d1,
	[WC3D_VIDX(0x2f8)] = 0x000000d1,
	[WC3D_VIDX(0x2fa)] = WC_TC_CULL_FN_UNTEXTURED,
	[WC3D_VIDX(0x2fb)] = WC_TC_CULL_FN_UNTEXTURED,
	[WC3D_VIDX(0x2fc)] = 0x000036d8,
	[WC3D_VIDX(0x2fd)] = 0x10410410,
	[WC3D_VIDX(0x2fe)] = WC_F32_POINT_TWO,
	[WC3D_VIDX(0x2ff)] = WC_F32_POINT_TWO,
	[WC3D_VIDX(0x300)] = WC_F32_POINT_TWO,
	[WC3D_VIDX(0x301)] = WC_TC_VERTEX_OUTPUT_FN_PLAIN,
	[WC3D_VIDX(0x308)] = WC_F32_ONE,
	[WC3D_VIDX(0x30c)] = 0x00088000,
	[WC3D_VIDX(0x30d)] = 0x00088000,
	[WC3D_VIDX(0x30e)] = WC_TC_EXEC_CULL,
	[WC3D_VIDX(0x313)] = WC_F32_HALF,
	[WC3D_VIDX(0x314)] = 0xffffffff,
	[WC3D_VIDX(0x315)] = 0x00000001,
	[WC3D_VIDX(0x316)] = WC_F32_HALF,
	[WC3D_VIDX(0x317)] = WC_TC_POINT_MODE_NON_SMOOTH,
	[WC3D_VIDX(0x318)] = WC_F32_ONE,
	[WC3D_VIDX(0x31d)] = WC_F32_ONE,
	[WC3D_VIDX(0x322)] = WC_F32_ONE,
	[WC3D_VIDX(0x327)] = WC_F32_ONE,
	[WC3D_VIDX(0x328)] = WC_F32_ONE,
	[WC3D_VIDX(0x32c)] = WC_F32_ONE,
	[WC3D_VIDX(0x330)] = WC_F32_ONE,
	[WC3D_VIDX(0x332)] = WC_F32_ONE,
	[WC3D_VIDX(0x337)] = WC_F32_ONE,
	[WC3D_VIDX(0x33c)] = WC_F32_ONE,
	[WC3D_VIDX(0x341)] = WC_F32_ONE,
	[WC3D_VIDX(0x342)] = WC_TC_TEXGEN_OFF,
	[WC3D_VIDX(0x343)] = WC_TC_TEXGEN_OFF,
	[WC3D_VIDX(0x344)] = WC_TC_TEXGEN_OFF,
	[WC3D_VIDX(0x345)] = WC_TC_TEXGEN_OFF,
	[WC3D_VIDX(0x356)] = WC_F32_ONE,
	[WC3D_VIDX(0x35b)] = WC_F32_ONE,
	[WC3D_VIDX(0x360)] = WC_F32_ONE,
	[WC3D_VIDX(0x365)] = WC_F32_ONE,
	[WC3D_VIDX(0x366)] = WC_TC_TEXGEN_OFF,
	[WC3D_VIDX(0x367)] = WC_TC_TEXGEN_OFF,
	[WC3D_VIDX(0x368)] = WC_TC_TEXGEN_OFF,
	[WC3D_VIDX(0x369)] = WC_TC_TEXGEN_OFF,
	[WC3D_VIDX(0x37b)] = 0x00000008,
	[WC3D_VIDX(0x394)] = 0x108602c0,
	[WC3D_VIDX(0x655)] = WC_CG_LOAD_FAST_CLEAR_GRADIENT,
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
	    wc3d_put(writer, WC_TC_LOAD_WCS_SYNC) ||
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
		    wc3d_put(writer, WC_TC_LOAD_WCS_INSTRUCTION |
			      ((0x28u + function) << 12)))
			return -1;
		for (word = 0; word < WC3D_EXEC_INSN_WORDS; word++)
			if (wc3d_put(writer,
				     wc3d_load_le32(segment0 + first +
						     word * sizeof(wc3d_u32))))
				return -1;

		if (wc3d_put(writer, WC_TC_LOAD_WCS_INSTRUCTION |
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
	return wc3d_put(writer, WC_CG_PACKET_HEADER(14)) ||
	       wc3d_put(writer, WC_CG_ENVELOPE_OPEN_TOKEN) ||
	       wc3d_put(writer, WC_CG_ENVELOPE_OPEN) ||
	       wc3d_put(writer, WC_CG_LOAD_RANGE(0x64, CG_WNDORG, CG_MSKCTRL)) ||
	       wc3d_put(writer, target->window_extent) ||
	       wc3d_put(writer, target->clip_enable) ||
	       wc3d_put(writer, target->clip_low[0]) ||
	       wc3d_put(writer, target->clip_high[0]) ||
	       wc3d_put(writer, target->clip_low[1]) ||
	       wc3d_put(writer, target->clip_high[1]) ||
	       wc3d_put(writer, target->clip_low[2]) ||
	       wc3d_put(writer, target->clip_high[2]) ||
	       wc3d_put(writer, target->plane_mask_control) ||
	       wc3d_put(writer, WC_CG_ENVELOPE_CLOSE) ||
	       wc3d_put(writer, WC_CG_ENVELOPE_CLOSE_TOKEN) ? -1 : 0;
}

/*
 * Bit 31 of the colour-mode word (CG_PLSCTRL) is "no alpha buffer".  The
 * vendor sets it for a config whose alphaSize is 0 and clears it for one with
 * an 8-bit alpha buffer -- `if (!bHaveAlphaBuffer) uVar7 = 0x80000000;` in
 * WCRendInitializeContext@0004ef2e -- and the colour-mode words this driver
 * builds carry it the same way (docs/12-buffers-and-presentation.md section
 * 12.2.2).
 *
 * The first-use system image is sent exactly as the vendor's: its bank-0x64
 * load (word 0x018, mask 0xf3ff) puts CG_PLSCTRL at index 0x022 and
 * CG_FASTCLREN at 0x025, so nothing in it is per-target.
 */
#define WC3D_FRAMEBUFFER_MODE_NO_ALPHA		0x80000000u

static inline int wc3d_put_first_use(struct wc3d_writer *writer)
{
	if (wc3d_put(writer, WC_CG_PACKET_HEADER(706)) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN_TOKEN) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN) ||
	    wc3d_put_array(writer, wc3d_system_state, WC3D_SYSTEM_WORDS) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE_TOKEN) ||
	    wc3d_put(writer, WC_TC_LOAD_BDU_DEFAULTS) ||
	    wc3d_put_array(writer, wc3d_bdu_state, WC3D_BDU_WORDS) ||
	    wc3d_put(writer, WC_TC_LOAD_VERTEX_DEFAULTS) ||
	    wc3d_put_array(writer, wc3d_vertex_state, WC3D_VERTEX_WORDS))
		return -1;
	return 0;
}

static inline int
wc3d_put_color_mode(struct wc3d_writer *writer,
		    const struct wc3d_target *target)
{
	return wc3d_put(writer, WC_CG_PACKET_HEADER(8)) ||
	       wc3d_put(writer, WC_CG_ENVELOPE_OPEN_TOKEN) ||
	       wc3d_put(writer, WC_CG_ENVELOPE_OPEN) ||
	       wc3d_put(writer, WC_CG_LOAD(0x64, CG_PLSCTRL)) ||
	       wc3d_put(writer, target->color_mode) ||
	       wc3d_put(writer, WC_CG_LOAD(0x63, CG_IMGWRTMASK)) ||
	       wc3d_put(writer, 0xffffffff) ||
	       wc3d_put(writer, WC_CG_ENVELOPE_CLOSE) ||
	       wc3d_put(writer, WC_CG_ENVELOPE_CLOSE_TOKEN) ? -1 : 0;
}

static inline int
wc3d_put_target(struct wc3d_writer *writer,
		const struct wc3d_target *target)
{
	wc3d_u32 cougar;

	if (wc3d_put(writer, WC_CG_PACKET_HEADER(21)) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN_TOKEN) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN))
		return -1;
	for (cougar = 0; cougar < 2; cougar++) {
		wc3d_u32 select = WC_CG_SET_PIPELINE_ROUTING(0xff0300u) | (1u << cougar);

		if (wc3d_put(writer, select) ||
		    wc3d_put(writer, WC_CG_LOAD_RANGE(0x64, CG_ACCUMBUFBASE, CG_PIXELBUFWRTBASE)) ||
		    wc3d_put(writer, target->accum_pitch_base) ||
		    wc3d_put(writer, target->pixel_pitch_base) ||
		    wc3d_put(writer, select) ||
		    wc3d_put(writer, WC_CG_PLSCTRL_PIXELBUFRDBASE_GROUP) ||
		    wc3d_put(writer, target->color_mode) ||
		    wc3d_put(writer, target->pixel_pitch_base))
			return -1;
	}
	return wc3d_put(writer, target->route) ||
	       wc3d_put(writer, WC_CG_ENVELOPE_CLOSE) ||
	       wc3d_put(writer, WC_CG_ENVELOPE_CLOSE_TOKEN) ? -1 : 0;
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
	    (wc3d_put_first_use(writer) ||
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
	    wc3d_put(writer, WC_CG_PACKET_HEADER(23)) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN_TOKEN) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN) ||
	    wc3d_put(writer, WC_CG_ROUTING_BROADCAST) ||
	    wc3d_put(writer, WC_CG_LOAD_ROUTING_ALL) ||
	    wc3d_put(writer, WC_CG_GCR_DEPTH_FG_GROUP) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, buffers & WC3D_CLEAR_DEPTH ?
		      clear_depth : 0x00000000) ||
	    wc3d_put(writer, buffers & WC3D_CLEAR_COLOR ?
		      clear_color : 0x00000000) ||
	    wc3d_put(writer, WC_CG_CLEAR_FRAGMENT_GROUP) ||
	    wc3d_put(writer, buffers & WC3D_CLEAR_DEPTH ?
		      WC_CG_ADTST_DEPTH_WRITE : 0x00000000) ||
	    /*
	     * CG_STEN.  This slot was a hardcoded zero until ABI 1.34, which is
	     * exactly ICDClear@00010dd4's no-stencil arm (`dwStencilWriteMask =
	     * 0`, planes protected).  CGClear@00011d6a / CGClearPbuffer@00012291
	     * put `(byte)dwClearStencil | dwStencilWriteMask` here, so the value
	     * is going where it always belonged.
	     */
	    wc3d_put(writer, stencil_word) ||
	    wc3d_put(writer, WC_CG_DLCTRL_COPY) ||
	    wc3d_put(writer, buffers & WC3D_CLEAR_COLOR ?
		      color_write_mask : 0x00000000) ||
	    wc3d_put(writer, WC_CG_2D_WINDOW_GROUP) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, target->plane_mask_control) ||
	    wc3d_put(writer, target->clear_mode) ||
	    wc3d_put(writer, WC_CG_RECTANGLE_2D) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, (target->height << 16) | target->width) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE_TOKEN) ||
	    writer->count - start != WC3D_PBUFFER_CLEAR_WORDS)
		return -1;
	return 0;
}

/* ---- hardware fast clear (tag-plane clear) ------------------------------
 *
 * Three frames, all kernel-built.  The ARM frame is the ordinary clear above
 * with three insertions: the 0x6407c000 fast-clear register group, the
 * 0x6e00007f gradient block, and a 0x13 ControlPlanesFill in place of the
 * 0x11000000 RectangleFill.  Words 03..18 are byte-identical to the ordinary
 * clear, which is already hardware-proved on this board.
 *
 * Evidence.  RHEL3 ICDClear@00010dd4 emits 0x6407c000 with exactly these five
 * payloads in this order; CGClearFC@00011eb8 emits the 0x13 triple per rect.
 * Solaris ogl_ifb_fast_clear@0011c684 computes the same operation word rather
 * than using a literal, which is what pins the selector arithmetic below.
 * The vendor register names are in /solaris9/jfb itself: ifb_save_fastclear@0011b25c
 * passes "cougar->FastClearEnable" .. "cougar->FastClearStencil" (strings at
 * 0x00129dc0..0x00129e28) against display-register offsets 0x358..0x368, i.e.
 * exactly CG_FASTCLREN..CG_FASTCLRSTEN.
 *
 * The FILL and QUIESCE frames take only a `struct wc3d_fastclear_tag` and never
 * a `struct wc3d_target`, deliberately: they must remain emittable at teardown,
 * modeset and file-close time, when the target that armed the tag may already
 * be gone.  A tag that cannot be retired is the failure this whole feature is
 * built to avoid.
 *
 * What is NOT copied from either vendor, and why:
 *  - Solaris's tag-expansion self-blits (0x33f01002 / 0x39001002 / 0x3b001002).
 *    They depend on an inferred "tag expands on read" semantic that no
 *    instruction in any binary states.  We materialize by re-emitting the fill
 *    we deferred, which is correct by construction.
 *  - the 0x6d texture-stage bracket, which is raster-copy hygiene around those
 *    blits, not part of arming.
 *  - Solaris's 0x130E0000 (its PM replay's control-plane reset): it enables
 *    planes 1..3 with data 0, and nothing explains why it resets plane 1.
 */

#define WC3D_FASTCLEAR_ARM_WORDS	38u
#define WC3D_FASTCLEAR_FILL_WORDS	45u
#define WC3D_FASTCLEAR_QUIESCE_WORDS	12u

/*
 * CG_FASTCLREN.  Bit 31 is a base/global enable the vendor seeds once and every
 * later mask preserves (Solaris ogl_ifb_init_default_state seeds ctx+0x9c =
 * 0x80000000 under a run-once sentinel); bit 8 is the depth enable; bits 0..7
 * are the stencil plane mask.  RHEL3 CGLoadFastClearStructure@000118a8 builds
 * the same word.  v1 never arms stencil, so bits 0..7 are always zero here.
 */
#define WC3D_FASTCLEAR_EN_BASE		0x80000000u
#define WC3D_FASTCLEAR_EN_DEPTH		0x00000100u

struct wc3d_fastclear_tag {
	wc3d_u32 armed;			/* 0 = nothing outstanding */
	wc3d_u32 buffers;		/* WC3D_CLEAR_* actually armed */
	wc3d_u32 clear_color;
	wc3d_u32 clear_depth;
	wc3d_u32 color_write_mask;
	wc3d_u32 stencil_word;
	wc3d_u32 color_mode;		/* the ColorMode the tag was armed with */
	wc3d_u32 op_word;		/* the exact 0x13 word emitted */
	wc3d_u32 rect_origin;
	wc3d_u32 rect_extent;
	wc3d_u32 plane_mask_control;
	/*
	 * What CG_FASTCLREN is left holding after the untag.  RHEL3 writes a
	 * literal 0 at all five of its cleanup sites, but this board RESTS at
	 * 0x80000000 (measured: BAR1 0x8358 reads 0x80000000 twice
	 * running on an idle board, with 0x835c = 0xffffffff and 0x8360 =
	 * 0xffffffdf).  Nothing in our driver ever writes 0x20d6, so a literal 0
	 * would PERSISTENTLY change a register we did not set -- exactly the
	 * cross-process register-leak class this project has already been bitten
	 * by.  Default therefore restores the observed resting value, keeping
	 * only the base enable and clearing the depth/stencil pending bits;
	 * WC3D_FASTCLEAR_EN_BASE and RHEL3's 0 are both selectable.
	 */
	wc3d_u32 disarm_value;
	/* The exact CG_FASTCLREN the ARM emitted; the materialize re-arms with
	 * it so the fill expands tags instead of repainting the surface. */
	wc3d_u32 fastclr_en;
};

/*
 * The operation word.  Solaris builds it arithmetically at 0011d520-0011d558 /
 * 0011d690 / 0011d6b8 / 0011d718: imageBit = (ColorMode & 0x01000000) >> 24;
 * sel = 0; if (ColorMode & 4) sel = imageBit + 1; if (ColorMode & 8)
 * sel += ((imageBit + 1) & 1) + 1.  Bits 23:16 of a ControlPlanesFill are a
 * per-plane write-enable mask and bits 15:8 the per-plane data byte, so this is
 * the data == enable special case (__CGControlPlanesFillRequestHeaders at
 * /clean/rhel3_wildcat_kernel_driver 0x00049760 is the general form).
 *
 * For our targets: WC3D_CLEAR_MODE_DISPLAY (bit 2, no bit 24) -> sel 1 ->
 * 0x13040400, and with WC3D_COLOR_MODE_IMAGE1 -> sel 2 -> 0x13080800.  Those
 * are exactly the two literals RHEL3 CGClearFC selects between on its drawable
 * flag bit 0, which is what closes the formula.  Never hard-code them: the
 * selector must follow whatever ColorMode the fill itself uses, or the tag
 * lands in an image the fill does not write.
 */
static inline wc3d_u32 wc3d_fastclear_op_word(wc3d_u32 color_mode)
{
	wc3d_u32 image_bit = (color_mode >> 24) & 1u;
	wc3d_u32 sel = 0u;

	if (color_mode & 4u)
		sel = image_bit + 1u;
	if (color_mode & 8u)
		sel += ((image_bit + 1u) & 1u) + 1u;
	return WC_CG_CONTROL_PLANES_FILL | (sel << 10) | (sel << 18);
}

/*
 * Fill in the tag a later FILL/QUIESCE will replay.  Returns -1 for every shape
 * v1 refuses; the caller then emits the ordinary clear and nothing is armed.
 *
 * The refusals are the intersection of what both vendors accept, plus our own:
 * colour is mandatory (RHEL3 CGLoadFastClearStructure requires the colour bit,
 * and without it the emitted ColorMode is masked with 0xffffffe3 so the
 * selector collapses to 0 and the operation enables no plane at all); stencil is
 * refused because Solaris refuses it outright at 0011dfd4; pbuffer/explicit-base
 * is refused because RHEL3 requires !(dwFlags & 0x100000) and Solaris requires
 * nDrawableType != 2; a masked colour write is refused because neither vendor
 * arms one outside its multisample path.
 */
static inline int
wc3d_fastclear_tag_init(struct wc3d_fastclear_tag *tag,
			const struct wc3d_target *target,
			wc3d_u32 buffers, wc3d_u32 clear_color,
			wc3d_u32 clear_depth, wc3d_u32 color_write_mask,
			wc3d_u32 stencil_word)
{
	wc3d_u32 op;

	tag->armed = 0;
	if (!target->valid || target->num_cougars != 2 ||
	    !target->width || !target->height ||
	    target->width > 0xffffu || target->height > 0xffffu ||
	    target->explicit_base ||
	    !(buffers & WC3D_CLEAR_COLOR) ||
	    (buffers & ~(WC3D_CLEAR_COLOR | WC3D_CLEAR_DEPTH)) ||
	    color_write_mask != 0xffffffffu ||
	    stencil_word)
		return -1;
	op = wc3d_fastclear_op_word(target->clear_mode);
	/* Selector 0 enables no control plane; there would be nothing to untag. */
	if (!(op & WC_CG_CONTROL_PLANES_ENABLE_MASK))
		return -1;
	tag->buffers = buffers;
	tag->clear_color = clear_color;
	tag->clear_depth = (buffers & WC3D_CLEAR_DEPTH) ? clear_depth : 0u;
	tag->color_write_mask = color_write_mask;
	tag->stencil_word = stencil_word;
	tag->color_mode = target->clear_mode;
	tag->op_word = op;
	tag->rect_origin = 0u;
	tag->rect_extent = (target->height << 16) | target->width;
	tag->plane_mask_control = target->plane_mask_control;
	tag->disarm_value = WC3D_FASTCLEAR_EN_BASE;
	tag->fastclr_en = WC3D_FASTCLEAR_EN_BASE |
			  ((buffers & WC3D_CLEAR_DEPTH) ?
			   WC3D_FASTCLEAR_EN_DEPTH : 0u);
	return 0;
}

/*
 * A CLEAR that arrives while a tag is armed.
 *
 * Measured (tests/probe/glwcfcalpha, both images, fastclear=1
 * against fastclear=0 on the same build):
 *
 *   - an ORDINARY fill run under an armed colour tag -- a depth-only or
 *     stencil-only clear, which v1 cannot tag -- leaves the tag's later
 *     expansion restoring RGB but NOT the alpha plane; the readback carries
 *     the alpha the previous draw wrote.  That is Piglit draw-pixels' one
 *     fastclear=1 failure (its depth and stencil arms clear colour, then
 *     depth or stencil, then read).
 *   - a colour-only tag that "supersedes" a colour+depth tag drops the
 *     deferred depth clear: depth read back 1.0 where 0.25 was cleared.
 *
 * The vendor never runs either shape.  RHEL3 ICDClear@00010dd4 emits
 * CGFastClearBufferedCleanupWindow@0001241e -- the materialize -- BEFORE any
 * clear that CGLoadFastClearStructure@000118a8 refused while a fast clear was
 * pending on the drawable, and CGLoadFastClearStructure refuses every clear
 * without the colour bit (ushClearMask & 0x4000).
 *
 * So a new clear may re-arm only with the UNION of the buffers, carrying the
 * armed values for the buffers it does not itself clear; a union arm is
 * byte-identical to the combined clear the hardware has already proved.
 * Everything else must materialize first.  Returns 0 when the request may be
 * armed as (possibly) merged, -1 when the caller must retire the tag before
 * the ordinary clear.
 */
static inline int
wc3d_fastclear_merge(const struct wc3d_fastclear_tag *armed,
		     wc3d_u32 *buffers, wc3d_u32 *clear_color,
		     wc3d_u32 *clear_depth, wc3d_u32 *color_write_mask,
		     wc3d_u32 *alpha_buffer, wc3d_u32 stencil_word)
{
	if (!armed->armed)
		return 0;
	if (stencil_word ||
	    (*buffers & ~(WC3D_CLEAR_COLOR | WC3D_CLEAR_DEPTH)) ||
	    ((*buffers & WC3D_CLEAR_COLOR) && *color_write_mask != 0xffffffffu))
		return -1;
	if (!(*buffers & WC3D_CLEAR_COLOR)) {
		*clear_color = armed->clear_color;
		*color_write_mask = armed->color_write_mask;
		*alpha_buffer =
			!(armed->color_mode & WC3D_FRAMEBUFFER_MODE_NO_ALPHA);
	}
	if (!(*buffers & WC3D_CLEAR_DEPTH) && (armed->buffers & WC3D_CLEAR_DEPTH))
		*clear_depth = armed->clear_depth;
	*buffers |= armed->buffers;
	return 0;
}

/* ARM: 38 words.  Emits the state, arms the five fast-clear registers, and
 * tags the control planes.  Nothing is drawn. */
static inline int
wc3d_build_fastclear_arm(struct wc3d_writer *writer,
			 const struct wc3d_fastclear_tag *tag)
{
	wc3d_u32 start = writer->count;
	wc3d_u32 depth = tag->clear_depth;
	wc3d_u32 color = tag->clear_color;
	wc3d_u32 enable = tag->fastclr_en;

	if (!tag->rect_extent ||
	    wc3d_put(writer, WC_CG_PACKET_HEADER(37)) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN_TOKEN) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN) ||
	    wc3d_put(writer, WC_CG_ROUTING_BROADCAST) ||
	    wc3d_put(writer, WC_CG_LOAD_ROUTING_ALL) ||
	    /* bank 0x61 bits 0,12,19: CG_GCR, CG_DEPTH, CG_PCI_FG_COLOR */
	    wc3d_put(writer, WC_CG_GCR_DEPTH_FG_GROUP) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, depth) ||
	    wc3d_put(writer, color) ||
	    /* bank 0x63 bits 7,9,14,15 */
	    wc3d_put(writer, WC_CG_CLEAR_FRAGMENT_GROUP) ||
	    wc3d_put(writer, (tag->buffers & WC3D_CLEAR_DEPTH) ?
		      WC_CG_ADTST_DEPTH_WRITE : 0x00000000) ||
	    wc3d_put(writer, tag->stencil_word) ||
	    wc3d_put(writer, WC_CG_DLCTRL_COPY) ||
	    wc3d_put(writer, tag->color_write_mask) ||
	    /* bank 0x64 bits 0,1,8,9 */
	    wc3d_put(writer, WC_CG_2D_WINDOW_GROUP) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, tag->plane_mask_control) ||
	    wc3d_put(writer, tag->color_mode) ||
	    /* bank 0x64 bits 14..18: the five fast-clear registers.  Byte-for-byte
	     * RHEL3 ICDClear@000113db, and kept a SEPARATE group from 0x64000303
	     * for exactly that reason. */
	    wc3d_put(writer, WC_CG_LOAD_RANGE(0x64, CG_FASTCLREN, CG_FASTCLRSTEN)) ||
	    wc3d_put(writer, enable) ||
	    wc3d_put(writer, tag->color_write_mask) ||
	    wc3d_put(writer, color) ||
	    wc3d_put(writer, depth) ||
	    wc3d_put(writer, 0x00000000) ||
	    /* bank 0x6e "LoadFastClearGradiengRegs" (the vendor's own spelling).
	     * REQUIRED on this silicon: RHEL3 gates the whole block on
	     * hwConfig.dwFscPllType > 2 and the XVR-1200 is 3.  The seven register
	     * indices behind mask 0x7f are UNKNOWN in every binary we have read,
	     * so emit this exact mask with these exact flat words or nothing --
	     * any other mask writes registers we cannot name. */
	    wc3d_put(writer, WC_CG_LOAD_FAST_CLEAR_GRADIENT) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, (color & 0x000000ffu) << 12) ||
	    wc3d_put(writer, ((color >> 8) & 0xffu) << 12) ||
	    wc3d_put(writer, ((color >> 16) & 0xffu) << 12) ||
	    wc3d_put(writer, (color & 0x000000ffu) << 12) ||
	    wc3d_put(writer, ((color >> 8) & 0xffu) << 12) ||
	    wc3d_put(writer, ((color >> 16) & 0xffu) << 12) ||
	    wc3d_put(writer, tag->op_word) ||
	    wc3d_put(writer, tag->rect_origin) ||
	    wc3d_put(writer, tag->rect_extent) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE_TOKEN) ||
	    writer->count - start != WC3D_FASTCLEAR_ARM_WORDS)
		return -1;
	return 0;
}

/* FILL: 26 words.  The deferred ordinary clear.  Disarms CG_FASTCLREN FIRST so
 * the fill below cannot be intercepted or re-tagged, then performs exactly the
 * RectangleFill the ARM deferred, with the values captured at arm time. */
static inline int
wc3d_build_fastclear_fill(struct wc3d_writer *writer,
			  const struct wc3d_fastclear_tag *tag)
{
	wc3d_u32 start = writer->count;

	wc3d_u32 image1 = tag->color_mode & WC3D_COLOR_MODE_IMAGE1;
	wc3d_u32 no_alpha = tag->color_mode & WC3D_FRAMEBUFFER_MODE_NO_ALPHA;
	/*
	 * The two passes RHEL3 uses, mirrored: its `dwFlags & 4` selects which
	 * image is current and swaps the pair, which for us is the IMAGE1 bit of
	 * the ColorMode the tag was armed with.
	 */
	wc3d_u32 mode1 = no_alpha | (image1 ? WC_CG_PLSCTRL_DISPLAY_IMAGE1 : WC3D_COLOR_MODE_DISPLAY);
	wc3d_u32 mode2 = no_alpha | (image1 ? WC_CG_PLSCTRL_IMAGE0 : WC_CG_PLSCTRL_IMAGE1);

	if (!tag->rect_extent ||
	    wc3d_put(writer, WC_CG_PACKET_HEADER(44)) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN_TOKEN) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN) ||
	    wc3d_put(writer, WC_CG_ROUTING_BROADCAST) ||
	    wc3d_put(writer, WC_CG_LOAD_ROUTING_ALL) ||
	    /*
	     * CG_GCR = 0x00200000, then bank 0x63 bits 7/9/15/16 all ZERO --
	     * crucially CG_IMGWRTMASK = 0.  With no colour write mask the
	     * RectangleFill below writes NOTHING directly; the only pixels it can
	     * reach are the ones the fast-clear tag expands, which is what leaves
	     * drawn geometry untouched.  This is the whole mechanism, and getting
	     * it wrong (a full 0xffffffff write mask) is what repainted the frame
	     * and took most of the GL suite red.
	     */
	    wc3d_put(writer, WC_CG_LOAD(0x61, CG_GCR)) ||
	    wc3d_put(writer, WC_CG_GEOMETRY_MODE_FASTCLEAR_FILL) ||
	    wc3d_put(writer, WC_CG_FASTCLEAR_FILL_FRAGMENT_GROUP) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, 0x00000000) ||
	    /* CG_WNDORG / CG_DSKTPCLPCTRL / CG_MSKCTRL, exactly as RHEL3 frames
	     * it: the window origin carries (bottom - 1) << 16 | left. */
	    wc3d_put(writer, WC_CG_WNDORG_CLIP_MASK_GROUP) ||
	    wc3d_put(writer, ((tag->rect_extent >> 16) - 1u) << 16) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, WC_CG_MSKCTRL_TRUECOLOR) ||
	    /* pass 1: current image, with the tag's ARMED enable */
	    wc3d_put(writer, WC_CG_ROUTING_BROADCAST) ||
	    wc3d_put(writer, WC_CG_LOAD_ROUTING_ALL) ||
	    wc3d_put(writer, WC_CG_PLSCTRL_FASTCLREN_GROUP) ||
	    wc3d_put(writer, mode1) ||
	    wc3d_put(writer, tag->fastclr_en) ||
	    wc3d_put(writer, WC_CG_RECTANGLE_2D) ||
	    wc3d_put(writer, tag->rect_origin) ||
	    wc3d_put(writer, tag->rect_extent) ||
	    /* pass 2: the other image, with nothing pending */
	    wc3d_put(writer, WC_CG_PLSCTRL_FASTCLREN_GROUP) ||
	    wc3d_put(writer, mode2) ||
	    wc3d_put(writer, WC3D_FASTCLEAR_EN_BASE) ||
	    wc3d_put(writer, WC_CG_RECTANGLE_2D) ||
	    wc3d_put(writer, tag->rect_origin) ||
	    wc3d_put(writer, tag->rect_extent) ||
	    /* epilogue: RHEL3's disarm, with the residual (here always none) */
	    wc3d_put(writer, WC_CG_ROUTING_BROADCAST) ||
	    wc3d_put(writer, WC_CG_LOAD_ROUTING_ALL) ||
	    wc3d_put(writer, WC_CG_LOAD(0x64, CG_FASTCLREN)) ||
	    wc3d_put(writer, tag->disarm_value) ||
	    /*
	     * Put back the fragment state this frame changed.  RHEL3 can leave it
	     * dirty because its cleanup is spliced into a stream whose caller
	     * re-establishes state immediately; ours is a standalone submission,
	     * so CG_GCR 0x00200000 and CG_IMGWRTMASK 0 would persist into the next
	     * draw.  Measured: without this, glnativetexborder renders wrong
	     * texels while fastclear=0 passes.  These are the same resting values
	     * the ordinary clear emits.
	     */
	    wc3d_put(writer, WC_CG_GCR_DEPTH_FG_GROUP) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, WC_CG_CLEAR_FRAGMENT_GROUP) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, WC_CG_DLCTRL_COPY) ||
	    wc3d_put(writer, 0xffffffff) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE_TOKEN) ||
	    writer->count - start != WC3D_FASTCLEAR_FILL_WORDS)
		return -1;
	return 0;
}

/* QUIESCE: 12 words.  Untag the control planes with a data byte of 0, then
 * disarm CG_FASTCLREN.  Always emitted in the SAME submission as the fill, and
 * unconditionally before modeset, suspend, file close and teardown.
 *
 * Disarming the enable does not by itself untag the planes, which is why the
 * untag comes first; RHEL3 orders its cleanup the same way (materialize, zero
 * the screen record, then 0x64004000 with the now-zero flags).  The untag's
 * FORM is proved by __CGControlPlanesFillRequestHeaders, and data-0 fills are
 * attested at three vendor sites (ddx ifbClearScreen 0x130F0000 / 0x13100000,
 * jfb 0x130E0000) -- but this exact value is not a literal in any binary.  It
 * has run at every teardown since fast clear shipped on by default; the three
 * frames are docs/10-fragment-pipeline.md section 10.17.3.
 */
static inline int
wc3d_build_fastclear_quiesce(struct wc3d_writer *writer,
			     const struct wc3d_fastclear_tag *tag)
{
	wc3d_u32 start = writer->count;

	if (!tag->rect_extent || !(tag->op_word & WC_CG_CONTROL_PLANES_ENABLE_MASK) ||
	    wc3d_put(writer, WC_CG_PACKET_HEADER(11)) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN_TOKEN) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN) ||
	    wc3d_put(writer, WC_CG_ROUTING_BROADCAST) ||
	    wc3d_put(writer, WC_CG_LOAD_ROUTING_ALL) ||
	    /* same enable byte as the arm, data byte 0 */
	    wc3d_put(writer, WC_CG_CONTROL_PLANES_FILL | (tag->op_word & WC_CG_CONTROL_PLANES_ENABLE_MASK)) ||
	    wc3d_put(writer, tag->rect_origin) ||
	    wc3d_put(writer, tag->rect_extent) ||
	    wc3d_put(writer, WC_CG_LOAD(0x64, CG_FASTCLREN)) ||
	    wc3d_put(writer, tag->disarm_value) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE_TOKEN) ||
	    writer->count - start != WC3D_FASTCLEAR_QUIESCE_WORDS)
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

static inline int wc3d_accum_mask_valid(wc3d_u32 mask)
{
	wc3d_u32 shift;

	for (shift = 0; shift < 32; shift += 8) {
		wc3d_u32 lane = (mask >> shift) & 0xff;

		if (lane && lane != 0xff)
			return 0;
	}
	return 1;
}

/* The ogl_ifb_accum@00129f68 bracket: the first register of each 0x6d
 * texture-combiner stage bank is zeroed around every Solaris accumulation
 * operation (and around its fast clear) and restored afterwards. */
static inline int
wc3d_put_accum_stage_bracket(struct wc3d_writer *writer, int restore)
{
	wc3d_u32 stage01 = restore ? WC3D_ACCUM_STAGE01_NORMAL : 0u;
	wc3d_u32 stage2 = restore ? WC3D_ACCUM_STAGE2_NORMAL : 0u;

	return wc3d_put(writer, WC_CG_PACKET_HEADER(10)) ||
	       wc3d_put(writer, WC_CG_ENVELOPE_OPEN_TOKEN) ||
	       wc3d_put(writer, WC_CG_ENVELOPE_OPEN) ||
	       wc3d_put(writer, WC_CG_LOAD_TEX_STAGE(0, 1)) ||
	       wc3d_put(writer, stage01) ||
	       wc3d_put(writer, WC_CG_LOAD_TEX_STAGE(1, 1)) ||
	       wc3d_put(writer, stage01) ||
	       wc3d_put(writer, WC_CG_LOAD_TEX_STAGE(2, 1)) ||
	       wc3d_put(writer, stage2) ||
	       wc3d_put(writer, WC_CG_ENVELOPE_CLOSE) ||
	       wc3d_put(writer, WC_CG_ENVELOPE_CLOSE_TOKEN) ? -1 : 0;
}

/*
 * Exact Solaris accumulation operation for the simple two-Cougar screen
 * (dwScreenConfigFlags & 3 == 0), from /solaris9/oglSUNWjfb.so.7:
 * ogl_ifb_load_accum@00111fd0, ogl_ifb_accum_accum@00112868,
 * ogl_ifb_return_accum@001144e8, ogl_ifb_mult_accum@00113b70 and
 * ogl_ifb_add_accum@001131e8 (and ogl_ifb_clear_accum@001113f0) all emit this
 * one envelope -- 41-word operation frame plus 35-word inline normal-state
 * restore inside one PassThrough bracket -- and differ only in the blend word,
 * the colour-mode rewrite and the matrix/constant values.  It is bracketed the
 * way ogl_ifb_accum@00129f68 brackets it.
 *
 * Why not RHEL3's ICDAccumHW forms: the Sun engine accepted them, retired the
 * DMA and answered the fragment finish, but after RETURN, MULT and ADD --
 * the three RHEL3 forms that leave CG_GCR 0x10 with CG_BLNDCTRL 0 -- it never
 * reported WC_STATUS.DONE again, so the next 2D transition wedged it.  Every
 * Solaris form carries CG_GCR 0x0c000010 and a live blend word, the same pair
 * RHEL3 itself uses for LOAD/ACCUM (the two RHEL3 forms that did not wedge).
 *
 * Coordinates: the rectangle is always the whole target.  Solaris scissors
 * glAccum through the hardware scissor: ogl_ifb_eval_scissor@0012c524 loads
 * CG_SCISSORLOW/HIGH in the drawable-relative bottom-origin frame that word A
 * uses and sets CG_GCR bit 0x100000, which the operation's 0x7035d7cf mask
 * preserves.  Word A is the drawable pixel offset (zero without a pixel
 * transform); word B is the CG_WNDORG value ogl_ifb_update_drawable@001250d4
 * caches -- our window_extent.
 *
 * Kernel-owned bindings: the accumulation base is not part of any Solaris
 * operation (it lives in the persistent state image, which our first-use
 * image sends as zero), and the image write mask is live GL state there
 * (ogl_ifb_eval_color_mask); the kernel loads both in one record before the
 * scissor frame and returns the mask to the preamble's 0xffffffff afterwards.
 *
 * The restore values are the first-use image words (WC3D_ACCUM_*_NORMAL) and
 * the target's own colour mode; Solaris's float((double)(uint32)shadow)
 * conversion of CG_DEPTH (0x4f000000 for the image's 0x7fffffff) is not
 * copied -- the raw image word is the only shadow this kernel owns and the 2D
 * machine restore rewrites the register regardless.
 *
 * The caller translates the public GLfloat once and supplies its binary32
 * bits: LOAD/ACCUM use value*0.50194544, RETURN value*1.9922483, MULT value,
 * and ADD value*127.99609 (the RHEL3 32767 full-scale family, which is the one
 * under which the hardware mirror equals Mesa's SNORM16 shadow; Solaris's
 * 0.5 / 2 / 127.5 are the same family at 255*128 = 32640 full scale).  CLEAR
 * instead supplies the four signed values from round(clamp(c, -1, 1)*32767)
 * and keeps the RHEL3 fill (see below).  No userspace word can select a bank,
 * route or address.
 */
static inline int
wc3d_build_accum(struct wc3d_writer *writer,
		 const struct wc3d_target *target, wc3d_u32 op,
		 wc3d_u32 factor_bits, const wc3d_s32 clear[4],
		 wc3d_u32 color_write_mask, wc3d_u32 x, wc3d_u32 y,
		 wc3d_u32 width, wc3d_u32 height)
{
	wc3d_u32 start = writer->count;
	wc3d_u32 matrix[16] = { 0 };
	wc3d_u32 constant[4] = { 0 };
	wc3d_u32 blend = 0x00000011, write_mask = 0xffffffffu;
	wc3d_u32 color_mode, cougar_mask, gcr_scissor, xy, wh, fill_xy, i;

	if (!target || !clear || !target->valid ||
	    target->num_cougars != 2 || !target->width || !target->height ||
	    !target->accum_pitch_base || op > WC3D_ACCUM_ADD ||
	    !width || !height || x >= target->width || y >= target->height ||
	    width > target->width - x || height > target->height - y ||
	    x > 0xffff || y > 0xffff || width > 0xffff || height > 0xffff ||
	    target->width > 0xffff || target->height > 0xffff)
		return -1;
	if (op == WC3D_ACCUM_CLEAR) {
		if (factor_bits || color_write_mask || clear[0] < -32767 ||
		    clear[0] > 32767 || clear[1] < -32767 ||
		    clear[1] > 32767 || clear[2] < -32767 ||
		    clear[2] > 32767 || clear[3] < -32767 ||
		    clear[3] > 32767)
			return -1;
	} else {
		if (clear[0] || clear[1] || clear[2] || clear[3])
			return -1;
		if (op == WC3D_ACCUM_RETURN) {
			if (!wc3d_accum_mask_valid(color_write_mask))
				return -1;
		} else if (color_write_mask) {
			return -1;
		}
	}

	cougar_mask = (1u << target->num_cougars) - 1u;
	/*
	 * The engine's vertical coordinate space is BOTTOM-ORIGIN, and Mesa
	 * already places the rectangle in it: the proved scissor producer
	 * converts framebuffer rows to bottom-origin device rows and adds the
	 * framebuffer's placement (`miny * target_height / map_height +
	 * map->y_off`, wildcat_vbuf.c) before loading CG_SCISSORLOW/HIGH.  The
	 * accumulation ioctl carries a rectangle in that same space, so it is
	 * used verbatim -- no flip here.
	 *
	 * Getting this wrong is invisible on a full-target rectangle, where
	 * `height - y - height` equals `y`, and mirrors everything else: with
	 * the flip in place a 400x200 window's RETURN wrote rows 0..199 while
	 * the window's pixels live at rows 568..767, so `clear-accum` and
	 * `accumwin 400 200` left the destination untouched.
	 */
	gcr_scissor = WC3D_ACCUM_GCR_NORMAL | WC3D_ACCUM_GCR_SCISSOR;
	xy = (y << 16) | x;
	wh = (height << 16) | width;
	color_mode = target->color_mode;
	if (op == WC3D_ACCUM_CLEAR) {
		/*
		 * Exact RHEL3 ICDAccumHW private operation 0x99: the four signed-15
		 * values are loaded as two packed CG_DEPTH/foreground words and a
		 * Rectangle2D fill writes them into the accumulation surface.  This
		 * stays the RHEL3 form because the Sun form clears through the
		 * float bias path, and on hardware that path returned the ABSOLUTE
		 * value of a negative component (glwcaccum section A);
		 * the raw fill kept the sign.  It uses the same bottom-origin
		 * rectangle as the copies above, so both forms agree on where an
		 * accumulation row lives.
		 */
		color_mode = (color_mode & ~WC_CG_PLSCTRL_DRAW_FORMAT_MASK) | WC_CG_PLSCTRL_DRAW_ACCUM;
		/*
		 * Every copy above reaches the accumulation surface with the row
		 * order inverted relative to the colour surface -- that is what
		 * makes an accumulate operation update in place while a RETURN
		 * reads the accumulation for the colour row it writes.  This fill
		 * is a Rectangle2D PRIMITIVE, not a copy, so it addresses the
		 * surface directly and has to carry the inversion itself.
		 *
		 * Uniform full-target content hides the difference completely, in
		 * both directions, which is how it survived a full-screen probe,
		 * a 400x200 probe run after a full-screen one, and a whole Piglit
		 * profile: `clear-accum` only failed once an earlier client had
		 * left the store non-uniform, returning that client's colour
		 * (0.2/0.3/0.4 -> 50,76,102) instead of its own green.
		 */
		fill_xy = ((target->height - y - height) << 16) | x;
		if (wc3d_put(writer, WC_CG_PACKET_HEADER(25)) ||
		    wc3d_put(writer, WC_CG_ENVELOPE_OPEN_TOKEN) ||
		    wc3d_put(writer, WC_CG_ENVELOPE_OPEN) ||
		    wc3d_put(writer, WC_CG_ROUTING_BROADCAST) ||
		    wc3d_put(writer, WC_CG_LOAD_ROUTING_ALL) ||
		    wc3d_put(writer, WC_CG_GCR_DEPTH_FG_GROUP) ||
		    wc3d_put(writer, 0x00000000) ||
		    wc3d_put(writer, ((wc3d_u32)clear[3] & 0xffff) << 16 |
				     ((wc3d_u32)clear[2] & 0xffff)) ||
		    wc3d_put(writer, ((wc3d_u32)clear[1] & 0xffff) << 16 |
				     ((wc3d_u32)clear[0] & 0xffff)) ||
		    wc3d_put(writer, WC_CG_LOAD(0x63, CG_MSCTRL)) ||
		    wc3d_put(writer, 0x00000000) ||
		    wc3d_put(writer, WC_CG_ACCUM_CLEAR_WINDOW_GROUP) ||
		    wc3d_put(writer, 0x00000000) ||
		    wc3d_put(writer, 0x00000000) ||
		    wc3d_put(writer, target->plane_mask_control) ||
		    wc3d_put(writer, color_mode) ||
		    wc3d_put(writer, target->accum_pitch_base) ||
		    wc3d_put(writer, target->route) ||
		    wc3d_put(writer, WC_CG_LOAD_ROUTING_ALL) ||
		    wc3d_put(writer, WC_CG_LOAD(0x63, CG_DLCTRL)) ||
		    wc3d_put(writer, WC_CG_DLCTRL_COPY) ||
		    wc3d_put(writer, WC_CG_RECTANGLE_2D) ||
		    wc3d_put(writer, fill_xy) ||
		    wc3d_put(writer, wh) ||
		    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE) ||
		    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE_TOKEN) ||
		    writer->count - start != WC3D_ACCUM_CLEAR_WORDS)
			return -1;
		return 0;
	}
	switch (op) {
	case WC3D_ACCUM_LOAD:
	case WC3D_ACCUM_ACCUM:
		color_mode = (color_mode & ~WC_CG_PLSCTRL_DRAW_FORMAT_MASK) | WC_CG_PLSCTRL_DRAW_ACCUM;
		if (op == WC3D_ACCUM_ACCUM)
			blend = WC_CG_BLEND_ONE_ONE;
		matrix[0] = factor_bits;
		matrix[5] = factor_bits;
		matrix[10] = factor_bits;
		matrix[15] = factor_bits;
		break;
	case WC3D_ACCUM_RETURN:
		color_mode = (color_mode & ~WC_CG_PLSCTRL_READ_FORMAT_MASK) | WC_CG_PLSCTRL_READ_ACCUM;
		matrix[0] = factor_bits;
		matrix[5] = factor_bits;
		matrix[10] = factor_bits;
		/*
		 * ogl_ifb_return_accum's bFormatFlag39 arm: a drawable without an
		 * alpha buffer returns opaque alpha (bias 255.0f, zero diagonal)
		 * instead of the accumulation alpha.
		 */
		if (target->alpha_buffer)
			matrix[15] = factor_bits;
		else
			constant[3] = WC_F32_255;
		write_mask = color_write_mask;
		break;
	case WC3D_ACCUM_MULT:
		color_mode = (color_mode & ~WC_CG_PLSCTRL_READ_DRAW_FORMAT_MASK) | WC_CG_PLSCTRL_READ_DRAW_ACCUM;
		matrix[0] = factor_bits;
		matrix[5] = factor_bits;
		matrix[10] = factor_bits;
		matrix[15] = factor_bits;
		break;
	case WC3D_ACCUM_ADD:
		color_mode = (color_mode & ~WC_CG_PLSCTRL_READ_DRAW_FORMAT_MASK) | WC_CG_PLSCTRL_READ_DRAW_ACCUM;
		matrix[0] = WC_F32_ONE;
		matrix[5] = WC_F32_ONE;
		matrix[10] = WC_F32_ONE;
		matrix[15] = WC_F32_ONE;
		for (i = 0; i < 4; i++)
			constant[i] = factor_bits;
		break;
	default:
		return -1;
	}

	if (wc3d_put_accum_stage_bracket(writer, 0))
		return -1;
	/* Kernel bindings: CG_ACCUMBUFBASE and CG_IMGWRTMASK. */
	if (wc3d_put(writer, WC_CG_PACKET_HEADER(8)) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN_TOKEN) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN) ||
	    wc3d_put(writer, WC_CG_LOAD(0x64, CG_ACCUMBUFBASE)) ||
	    wc3d_put(writer, target->accum_pitch_base) ||
	    wc3d_put(writer, WC_CG_LOAD(0x63, CG_IMGWRTMASK)) ||
	    wc3d_put(writer, write_mask) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE_TOKEN))
		return -1;
	/*
	 * ogl_ifb_eval_scissor@0012c524's frame.  The operation below copies
	 * the whole drawable, exactly as every Solaris accumulation producer
	 * does, and this is what bounds it to the requested rectangle.
	 */
	if (wc3d_put(writer, WC_CG_PACKET_HEADER(9)) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN_TOKEN) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN) ||
	    wc3d_put(writer, WC_CG_LOAD(0x61, CG_GCR)) ||
	    wc3d_put(writer, gcr_scissor) ||
	    wc3d_put(writer, WC_CG_LOAD_RANGE(0x63, CG_SCISSORLOW, CG_SCISSORHIGH)) ||
	    wc3d_put(writer, xy) ||
	    wc3d_put(writer, ((y + height - 1u) << 16) | (x + width - 1u)) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE_TOKEN))
		return -1;
	/* Operation frame: words 0..40 of the Solaris stream. */
	if (wc3d_put(writer, WC_CG_PACKET_HEADER(40)) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN_TOKEN) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN) ||
	    wc3d_put(writer, WC_CG_GCR_DEPTH_FG_GROUP) ||
	    wc3d_put(writer, (gcr_scissor & WC3D_ACCUM_GCR_KEEP_MASK) |
			     WC3D_ACCUM_GCR_RMW) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, WC_CG_ACCUM_FRAGMENT_GROUP) ||
	    wc3d_put(writer, WC3D_ACCUM_ADTST_NORMAL & ~WC_CG_ADTST_DEPTH_FUNCTION_MASK) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, blend) ||
	    wc3d_put(writer, (WC3D_ACCUM_DLCTRL_NORMAL & ~WC_CG_DLCTRL_ROP_MASK) |
			     WC_CG_DLCTRL_COPY) ||
	    wc3d_put(writer, WC_CG_LOAD(0x64, CG_PLSCTRL)) ||
	    wc3d_put(writer, color_mode) ||
	    wc3d_put(writer, WC_CG_LOAD_COLOR_MATRIX_BIAS))
		return -1;
	for (i = 0; i < 16; i++)
		if (wc3d_put(writer, matrix[i]))
			return -1;
	for (i = 0; i < 4; i++)
		if (wc3d_put(writer, constant[i]))
			return -1;
	/*
	 * The Solaris whole-drawable copy, bounded by the scissor above.  Its
	 * `0x33f01008` carries the Y direction our 2D copy calls
	 * WC_BLT_BACKWARDS_Y, and the operation's effect therefore appears
	 * mirrored inside the drawable -- the same orientation the proved
	 * readback path describes with `last_flip_y`.  Mesa mirrors the GL
	 * rectangle within the framebuffer before placing it with the
	 * framebuffer's offset, so the rectangle this builder receives is
	 * already in the engine's space and is used verbatim.
	 *
	 * The explicit-rectangle RHEL3 form (`0x33f01000` with dst == src ==
	 * the rectangle) was measured as an alternative: it
	 * placed correctly but changed the arithmetic of the accumulate ops --
	 * `glwcaccum`'s five-operation chain came out 70,60,79 where GL wants
	 * 64,45,83 -- so the vendor's own copy shape is what this emits.
	 */
	if (wc3d_put(writer, WC_CG_SET_PIPELINE_ROUTING(0xff0000u) | (cougar_mask << 8) | cougar_mask) ||
	    wc3d_put(writer, WC_CG_ACCUM_COPY) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, (target->height << 16) | target->width) ||
	    wc3d_put(writer, target->window_extent) ||
	    wc3d_put(writer, target->route))
		return -1;
	/* Inline normal-state restore: words 41..75, closing the bracket. */
	if (wc3d_put(writer, WC_CG_PACKET_HEADER(34)) ||
	    wc3d_put(writer, WC_CG_GCR_DEPTH_FG_GROUP) ||
	    wc3d_put(writer, WC3D_ACCUM_GCR_NORMAL) ||
	    wc3d_put(writer, WC3D_ACCUM_DEPTH_NORMAL) ||
	    wc3d_put(writer, WC3D_ACCUM_FG_NORMAL) ||
	    wc3d_put(writer, WC_CG_ACCUM_FRAGMENT_GROUP) ||
	    wc3d_put(writer, WC3D_ACCUM_ADTST_NORMAL) ||
	    wc3d_put(writer, WC3D_ACCUM_STEN_NORMAL) ||
	    wc3d_put(writer, WC3D_ACCUM_BLEND_NORMAL) ||
	    wc3d_put(writer, WC3D_ACCUM_DLCTRL_NORMAL) ||
	    wc3d_put(writer, WC_CG_LOAD(0x64, CG_PLSCTRL)) ||
	    wc3d_put(writer, target->color_mode) ||
	    wc3d_put(writer, WC_CG_LOAD_COLOR_MATRIX_BIAS))
		return -1;
	for (i = 0; i < 16; i++)
		if (wc3d_put(writer, (i % 5u) ? 0u : WC_F32_ONE))
			return -1;
	for (i = 0; i < 4; i++)
		if (wc3d_put(writer, 0u))
			return -1;
	if (wc3d_put(writer, WC_CG_ENVELOPE_CLOSE) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE_TOKEN) ||
	    wc3d_put_accum_stage_bracket(writer, 1))
		return -1;
	/* Return CG_IMGWRTMASK to the preamble's value. */
	if (wc3d_put(writer, WC_CG_PACKET_HEADER(6)) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN_TOKEN) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN) ||
	    wc3d_put(writer, WC_CG_LOAD(0x63, CG_IMGWRTMASK)) ||
	    wc3d_put(writer, 0xffffffffu) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE_TOKEN) ||
	    writer->count - start != WC3D_ACCUM_WORDS)
		return -1;
	return 0;
}

/*
 * A standalone kernel submission: the target's dynamic preamble, then the
 * exact operation with its own inline restore, and nothing after it.  The
 * synchronous caller sends its ordered fragment finish next.
 */
static inline int
wc3d_build_accum_submission(struct wc3d_writer *writer,
			    const struct wc3d_target *target, int first_use,
			    wc3d_u32 op, wc3d_u32 factor_bits,
			    const wc3d_s32 clear[4],
			    wc3d_u32 color_write_mask, wc3d_u32 x,
			    wc3d_u32 y, wc3d_u32 width, wc3d_u32 height)
{
	if (wc3d_build_preamble(writer, target, first_use))
		return -1;
	return wc3d_build_accum(writer, target, op, factor_bits, clear,
				   color_write_mask, x, y, width, height);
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
	if (wc3d_put(writer, WC_CG_PACKET_HEADER(29)) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN_TOKEN) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN) ||
	    wc3d_put(writer, color_routing) ||
	    wc3d_put(writer, WC_CG_LOAD_ROUTING_ALL) ||
	    wc3d_put(writer, WC_CG_GCR_DEPTH_FG_GROUP) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, buffers & WC3D_CLEAR_DEPTH ?
		      clear_depth : 0x00000000) ||
	    wc3d_put(writer, buffers & WC3D_CLEAR_COLOR ?
		      clear_color : 0x00000000) ||
	    wc3d_put(writer, WC_CG_ADTSTCTRL_STEN_DLCTRL_GROUP) ||
	    wc3d_put(writer, buffers & WC3D_CLEAR_DEPTH ?
		      WC_CG_ADTST_DEPTH_WRITE : 0x00000000) ||
	    wc3d_put(writer, stencil_word) ||
	    wc3d_put(writer, WC_CG_DLCTRL_COPY) ||
	    wc3d_put(writer, buffers & WC3D_CLEAR_COLOR ?
		      color_write_mask : 0x00000000) ||
	    wc3d_put(writer, msctrl) ||
	    wc3d_put(writer, WC_CG_2D_WINDOW_GROUP) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, target->plane_mask_control) ||
	    wc3d_put(writer, target->clear_mode) ||
	    wc3d_put(writer, alpha_routing) ||
	    wc3d_put(writer, WC_CG_MSAA_CLEAR) ||
	    wc3d_put(writer, xy) ||
	    wc3d_put(writer, wh) ||
	    wc3d_put(writer, color_routing) ||
	    wc3d_put(writer, WC_CG_RECTANGLE_2D_ABSOLUTE) ||
	    wc3d_put(writer, xy) ||
	    wc3d_put(writer, wh) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE_TOKEN) ||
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

	if (wc3d_put(writer, WC_CG_PACKET_HEADER(39)) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN_TOKEN) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN) ||
	    wc3d_put(writer, WC_CG_WAIT) ||
	    wc3d_put(writer, route) ||
	    wc3d_put(writer, WC_CG_LOAD(0x63, CG_MSCTRL)) ||
	    wc3d_put(writer, msctrl) ||
	    wc3d_put(writer, 0x6c000000))
		return -1;
	for (i = 0; i < WC3D_MSAA_DITHER_WORDS; i++)
		if (wc3d_put(writer, dither ? dither[i] : 0))
			return -1;
	if (wc3d_put(writer, WC_CG_PACKET_HEADER(2)) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE_TOKEN) ||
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
	if (wc3d_put(writer, WC_CG_PACKET_HEADER(2)) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN_TOKEN) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN) ||
	    wc3d_put(writer, WC_CG_PACKET_HEADER(15)) ||
	    wc3d_put(writer, WC_CG_ROUTING_BROADCAST) ||
	    wc3d_put(writer, WC_CG_LOAD_ROUTING_ALL) ||
	    wc3d_put(writer, WC_CG_LOAD(0x61, CG_GCR)) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, WC_CG_ADTSTCTRL_STEN_DLCTRL_GROUP) ||
	    wc3d_put(writer, WC_CG_ADTST_DEPTH_WRITE) ||
	    wc3d_put(writer, WC3D_ACCUM_STEN_NORMAL) ||
	    wc3d_put(writer, WC_CG_DLCTRL_COPY) ||
	    wc3d_put(writer, 0xffffffff) ||
	    wc3d_put(writer, tag) ||
	    wc3d_put(writer, WC_CG_2D_WINDOW_GROUP) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, target->plane_mask_control) ||
	    wc3d_put(writer, cleanup_mode) ||
	    wc3d_put(writer, WC_CG_PACKET_HEADER(8)) ||
	    wc3d_put(writer, alpha_routing) ||
	    wc3d_put(writer, WC_CG_MSAA_CLEAR) ||
	    wc3d_put(writer, xy) ||
	    wc3d_put(writer, wh) ||
	    wc3d_put(writer, color_routing) ||
	    wc3d_put(writer, WC_CG_RECTANGLE_2D_ABSOLUTE) ||
	    wc3d_put(writer, xy) ||
	    wc3d_put(writer, wh) ||
	    wc3d_put(writer, WC_CG_PACKET_HEADER(2)) ||
	    wc3d_put(writer, WC_CG_LOAD(0x63, CG_MSCTRL)) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, WC_CG_PACKET_HEADER(2)) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE_TOKEN) ||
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

	if (wc3d_put(writer, WC_CG_PACKET_HEADER(6)) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN_TOKEN) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN) ||
	    wc3d_put(writer, WC_CG_LOAD(0x63, CG_ADTSTCTRL)) ||
	    wc3d_put(writer, alpha_depth_control | WC_CG_ADTST_RESET_VISIBILITY) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE_TOKEN) ||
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
	if (wc3d_put(writer, WC_CG_PACKET_HEADER(8)) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN_TOKEN) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN) ||
	    wc3d_put(writer, WC_CG_SET_PIPELINE_ROUTING(0xff0000u) |
		      (cougar_mask << 8) | cougar_mask) ||
	    wc3d_put(writer, WC_CG_FRAGMENT_FLUSH_READ) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, 0x00010001) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE_TOKEN) ||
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
	if (wc3d_put(writer, WC_CG_PACKET_HEADER(6)) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN_TOKEN) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN) ||
	    wc3d_put(writer, WC_CG_LOAD(0x64, CG_DSKTPCLPCTRL)) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE_TOKEN) ||
	    wc3d_put(writer, WC_CG_PACKET_HEADER(9)) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN_TOKEN) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN) ||
	    wc3d_put(writer, WC_CG_NOOP(0)) ||
	    wc3d_put(writer, WC_CG_SWAP_IMAGE | (buffer << 8)) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, (height << 16) | width) ||
	    wc3d_put(writer, WC_CG_LOAD_ROUTING_ALL) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE_TOKEN) ||
	    writer->count - start != WC3D_SWAP_WORDS)
		return -1;
	return 0;
}

/*
 * LAB: the same swap with the vendor's in-stream vertical-blank wait.
 * RHEL3 CGSwapBuffers@000219c0 patches its swap request's sync slots, under
 * SysConfig.SynVerBlank or a swap interval, with
 *
 *	0x530d0000, 0x51000000, 0x535e0000 | interval, 0x531c0000, 0x51000004
 *
 * (Wait 0x0d, Noop, Wait 0x5e, Wait 0x1c, then a Noop skipping its four
 * unused slots) ahead of the control-plane FILL.  The Solaris form above has a
 * lone 0x51000000 Noop in that position; this variant puts the four live words
 * there.  What each wait condition means is NOT decoded -- that is what the
 * swap_stream_wait probe measures.
 */
#define WC3D_SWAP_WAIT_WORDS		(WC3D_SWAP_WORDS + 3u)
/* `mode` 1 = the vendor's four words; 2, 3, 4 = only its Wait 0x0d, 0x5e or
 * 0x1c, the other slots Noop, so the stream keeps its length. */
static inline int
wc3d_build_swap_wait(struct wc3d_writer *writer, wc3d_u32 buffer,
		     wc3d_u32 width, wc3d_u32 height, wc3d_u32 mode)
{
	static const wc3d_u32 slots[4][4] = {
		{ (WC_CG_WAIT | 0x000d0000u), WC_CG_NOOP(0), (WC_CG_WAIT | 0x005e0000u), (WC_CG_WAIT | 0x001c0000u) },
		{ (WC_CG_WAIT | 0x000d0000u), WC_CG_NOOP(0), WC_CG_NOOP(0), WC_CG_NOOP(0) },
		{ WC_CG_NOOP(0), WC_CG_NOOP(0), (WC_CG_WAIT | 0x005e0000u), WC_CG_NOOP(0) },
		{ WC_CG_NOOP(0), WC_CG_NOOP(0), WC_CG_NOOP(0), (WC_CG_WAIT | 0x001c0000u) },
	};
	wc3d_u32 start = writer->count;

	if (buffer > 1 || !width || !height ||
	    width > 0xffff || height > 0xffff || mode < 1 || mode > 4)
		return -1;
	if (wc3d_put(writer, WC_CG_PACKET_HEADER(6)) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN_TOKEN) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN) ||
	    wc3d_put(writer, WC_CG_LOAD(0x64, CG_DSKTPCLPCTRL)) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE_TOKEN) ||
	    wc3d_put(writer, WC_CG_PACKET_HEADER(12)) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN_TOKEN) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN) ||
	    wc3d_put(writer, slots[mode - 1][0]) ||
	    wc3d_put(writer, slots[mode - 1][1]) ||
	    wc3d_put(writer, slots[mode - 1][2]) ||
	    wc3d_put(writer, slots[mode - 1][3]) ||
	    wc3d_put(writer, WC_CG_SWAP_IMAGE | (buffer << 8)) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, (height << 16) | width) ||
	    wc3d_put(writer, WC_CG_LOAD_ROUTING_ALL) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE_TOKEN) ||
	    writer->count - start != WC3D_SWAP_WAIT_WORDS)
		return -1;
	return 0;
}

/*
 * LAB: the RHEL3 swap request itself, for one screen and one rectangle, as
 * WCCreateSwapRequestBuffers@00021df1 builds it and CGSwapBuffers@000219c0
 * patches it: an envelope over 18 words, nine sync slots, SetPipelineRouting
 * 0x54ff00ff, SetPipeLineLoadRouting 0x5c0000ff, bank 0x64 register 9 (the
 * stereo word, 0), the screen's dwAlphaRouting (0x54ff00ff for one head,
 * WCDrmInit@00022644), the control-plane FILL from
 * __CGControlPlanesFillRequestHeaders, and PassToken 3.  No PassThrough
 * bracket: the vendor sends it to the head Cougar's own FIFO (TBus
 * 0x4000 | cougar << 10, WCDmaTransfer flag 0x8000), and each other Cougar
 * gets wc3d_build_swap_vendor_stop().  `slots` 1 = the vsync patch, 2 = only
 * Wait 0x0d.
 */
#define WC3D_SWAP_VENDOR_WORDS		19u
#define WC3D_SWAP_VENDOR_STOP_WORDS	2u
static inline int
wc3d_build_swap_vendor(struct wc3d_writer *writer, wc3d_u32 buffer,
		       wc3d_u32 width, wc3d_u32 height, wc3d_u32 slots)
{
	static const wc3d_u32 sync[2][9] = {
		{ (WC_CG_WAIT | 0x000d0000u), WC_CG_NOOP(0), (WC_CG_WAIT | 0x005e0000u), (WC_CG_WAIT | 0x001c0000u), WC_CG_NOOP(4),
		  0, 0, 0, 0 },
		{ (WC_CG_WAIT | 0x000d0000u), WC_CG_NOOP(7), 0, 0, 0, 0, 0, 0, 0 },
	};
	wc3d_u32 start = writer->count, i;

	if (buffer > 1 || !width || !height ||
	    width > 0xffff || height > 0xffff || slots < 1 || slots > 2)
		return -1;
	if (wc3d_put(writer, WC_CG_PACKET_HEADER(0) | (WC3D_SWAP_VENDOR_WORDS - 1)))
		return -1;
	for (i = 0; i < 9; i++)
		if (wc3d_put(writer, sync[slots - 1][i]))
			return -1;
	if (wc3d_put(writer, WC_CG_ROUTING_BROADCAST) ||
	    wc3d_put(writer, WC_CG_LOAD_ROUTING_ALL) ||
	    wc3d_put(writer, WC_CG_LOAD(0x64, CG_PLSCTRL)) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, WC_CG_ROUTING_BROADCAST) ||
	    wc3d_put(writer, WC_CG_SWAP_IMAGE | (buffer << 8)) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, (height << 16) | width) ||
	    wc3d_put(writer, WC_CG_PASS_TOKEN(3)) ||
	    writer->count - start != WC3D_SWAP_VENDOR_WORDS)
		return -1;
	return 0;
}

static inline int
wc3d_build_swap_vendor_stop(struct wc3d_writer *writer)
{
	return wc3d_put(writer, WC_CG_PACKET_HEADER(1)) || wc3d_put(writer, WC_CG_PASS_TOKEN(3));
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
 * docs/10-fragment-pipeline.md section 10.7.)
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
	route = target->explicit_base ? target->route | WC_CG_ROUTING_READ_ALL :
					 target->route;
	pixel_base = target->explicit_base ? target->pixel_pitch_base : 0;
	source = ((target->height - 1 - y) << 16) | (x & 0xffff);

	/*
	 * Default pixel-transfer state, followed by PassThrough-open and
	 * ICDReadPixels' display/pbuffer packet.
	 */
	if (wc3d_put(writer, WC_CG_PACKET_HEADER(4)) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN_TOKEN) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN) ||
	    wc3d_put(writer, WC_CG_WAIT) ||
	    wc3d_put(writer, WC_CG_ROUTING_BROADCAST) ||
	    wc3d_put(writer, WC_CG_PACKET_HEADER(4)) ||
	    wc3d_put(writer, WC_CG_LOAD(0x61, CG_GCR)) ||
	    wc3d_put(writer, WC_CG_GEOMETRY_MODE_READ) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE_TOKEN) ||
	    wc3d_put(writer, WC_CG_PACKET_HEADER(2)) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN_TOKEN) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN) ||
	    wc3d_put(writer, WC_CG_PACKET_HEADER(16)) ||
	    wc3d_put(writer, route) ||
	    wc3d_put(writer, WC_CG_LOAD_ROUTING_ALL) ||
	    wc3d_put(writer, WC_CG_PLSCTRL_PIXELBUFRDBASE_GROUP) ||
	    wc3d_put(writer, target->color_mode) ||
	    wc3d_put(writer, pixel_base) ||
	    wc3d_put(writer, WC_CG_NOOP(0)) ||
	    wc3d_put(writer, WC_CG_NOOP(0)) ||
	    wc3d_put(writer, WC_CG_NOOP(0)) ||
	    wc3d_put(writer, WC_CG_NOOP(0)) ||
	    wc3d_put(writer, render_command) ||
	    wc3d_put(writer, source) ||
	    wc3d_put(writer, (height << 16) | width) ||
	    wc3d_put(writer, WC_CG_NOOP(0)) ||
	    wc3d_put(writer, WC_CG_NOOP(0)) ||
	    wc3d_put(writer, WC_CG_NOOP(0)) ||
	    wc3d_put(writer, WC_CG_NOOP(0)) ||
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

	if (wc3d_put(writer, WC_CG_PACKET_HEADER(2)) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE_TOKEN) ||
	    writer->count - start != WC3D_READBACK_CLOSE_WORDS)
		return -1;
	return 0;
}

/*
 * ABI 1.45: the vendor's native in-framebuffer rectangle copy -- glCopyPixels'
 * fast arm.  RE: docs/12-buffers-and-presentation.md section 12.8 (the
 * 12-word ICDCopyPixels@0001deca frame and the direction bits).
 *
 * The stream is the vendor's two halves, concatenated, since this kernel owns
 * both: __TCCopyPixelsColor@001505ea's client block for the default pixel
 * pipeline (transfer defaults 0x53/0x54, the raster position 0x61000006 as
 * `round((dest - 0.5) * scale)` from __CGSetupPipeLine@000f7fa8, the geometry
 * control 0x2080 = 0x00201000 exactly as the READ frame sends it, and the
 * packed raster colour 0x2093 = 0 -- a copy consumes no foreground), then
 * ICDCopyPixels' 12-word frame: header 0x64080a00 = the READ frame's
 * 0x64080200 plus CG_PIXELBUFWRTBASE 0x20d3 (the destination base beside the
 * source base 0x20db), render 0x33f01300 | direction bits, the 2048-anchored
 * float destination, packed extent and packed top-origin source.
 *
 * The float words are built with integer arithmetic (wc3d_f32_bits_uint):
 * this header is kernel-shared and the values are small exact integers.
 */
#define WC3D_COPY_WORDS	38u
/* ABI 1.49: + the zoom pair load and its tail restore (4 words each). */
#define WC3D_COPY_ZOOM_WORDS	46u

/* IEEE-754 single-precision bits of a small unsigned integer (v < 2^18 is
 * exact), with no floating-point arithmetic: kernel-safe. */
static inline wc3d_u32 wc3d_f32_bits_uint(wc3d_u32 v)
{
	wc3d_u32 e = 0, m = v;

	if (!v)
		return 0;
	while (m >> 1) {
		m >>= 1;
		e++;
	}
	return ((127u + e) << 23) | ((v << (23u - e)) & 0x7fffffu);
}

/*
 * The overlap-safe walk-direction bits, transcribed from
 * ICDCopyPixels@0001e043..0001e329 for unit zoom (the only zoom this driver
 * emits).  ddx/ddy = source minus destination position in GL (y-up) window
 * coordinates.  Bits: 0x1 X walked right-to-left, 0x2 Y anchored at the top
 * edge, 0x4 X source anchored right, 0x8 Y source anchored bottom.
 *
 *   disjoint rectangles      -> 0x8   (the plain arm, positive zoom)
 *   source above the dest    -> 0x8   (bottom-up read stays ahead)
 *   source below or right    -> 0x2   (top-down)
 *   source left of the dest  -> 0x7   (right-to-left, top anchor, right edge)
 *   the identity copy        -> 0
 */
static inline wc3d_u32 wc3d_copy_direction(int ddx, int ddy,
					   wc3d_u32 width, wc3d_u32 height)
{
	int ax = ddx < 0 ? -ddx : ddx;
	int ay = ddy < 0 ? -ddy : ddy;

	if (ax >= (int)width || ay >= (int)height)
		return 0x8u;
	if (ddy > 0)
		return 0x8u;
	if (ddy < 0 || ddx > 0)
		return 0x2u;
	if (ddx < 0)
		return 0x7u;
	return 0;
}

/*
 * The complete copy stream.  src/dst x,y are TOP-ORIGIN device rows of the
 * rectangle's top-left corner, like the readback ioctl speaks; the builder
 * converts to the frame's GL lower-left and top-origin-source conventions.
 * Same drawable, same image: source and destination base words are equal and
 * the colour-mode word's source/destination selects already agree
 * (WC3D_COLOR_MODE_DISPLAY/PBUFFER carry 0x104/0x2184), which is the vendor's
 * own same-drawable condition for the overlap analysis.
 */
static inline int wc3d_build_copy_between(struct wc3d_writer *writer,
				  const struct wc3d_target *source,
				  const struct wc3d_target *target,
				  wc3d_u32 src_x, wc3d_u32 src_y,
				  wc3d_u32 dst_x, wc3d_u32 dst_y,
				  wc3d_u32 width, wc3d_u32 height,
				  wc3d_u32 zoom_x, wc3d_u32 zoom_y)
{
	wc3d_u32 start = writer->count;
	wc3d_u32 route, src_base, dst_base, mode, dir, sx, sy, src_gl_y, dst_gl_y;
	wc3d_u32 abs_zx, abs_zy;
	const int separate = source != target;
	/*
	 * Signed s12.19 zoom (1.0 = 0x00080000).  The scaled destination
	 * extents drive bounds and GL-origin arithmetic.  The caller admits
	 * only measured negative shapes and the rightward 2x overlap.
	 */
	const int zoomed = zoom_x != WC_CG_ZOOM_ONE || zoom_y != WC_CG_ZOOM_ONE;
	wc3d_u32 dst_w, dst_h;

	/* The ioctl bounds both signed magnitudes before calling the builder.
	 * Reject INT_MIN here as well so the absolute-value conversion is safe. */
	if (!zoom_x || !zoom_y || zoom_x == 0x80000000u ||
	    zoom_y == 0x80000000u)
		return -1;
	abs_zx = (wc3d_s32)zoom_x < 0 ?
		 (wc3d_u32)(-(wc3d_s32)zoom_x) : zoom_x;
	abs_zy = (wc3d_s32)zoom_y < 0 ?
		 (wc3d_u32)(-(wc3d_s32)zoom_y) : zoom_y;
	dst_w = (wc3d_u32)(((wc3d_u64)width * abs_zx +
				     (1u << 19) - 1) >> 19);
	dst_h = (wc3d_u32)(((wc3d_u64)height * abs_zy +
				     (1u << 19) - 1) >> 19);
	if (!dst_w || !dst_h)
		return -1;
	if (!source->valid || source->num_cougars != 2 ||
	    !target->valid || target->num_cougars != 2 ||
	    !width || !height || width > 0xffff || height > 0xffff ||
	    src_x >= source->width || src_y >= source->height ||
	    width > source->width - src_x || height > source->height - src_y ||
	    dst_x >= target->width || dst_y >= target->height ||
	    dst_w > target->width - dst_x || dst_h > target->height - dst_y)
		return -1;
	/* ICDCopyPixels supplies distinct source and destination base words.
	 * Solaris ogl_ifb_eval_buffers@11a020 proves 0x2000 enables the read
	 * base, independently of 0x80 for the draw base. Read-image selects are
	 * bits 10:8; preserve every other bit from the destination, including
	 * its physical IMAGE1 selector. See
	 * docs/12-buffers-and-presentation.md section 12.8.3.
	 * Separate descriptors MUST name disjoint memory; the caller owns that
	 * proof. Such a copy never uses same-drawable overlap directions. */
	route = source->explicit_base ? target->route | WC_CG_ROUTING_READ_ALL :
					target->route;
	src_base = source->explicit_base ? source->pixel_pitch_base : 0;
	dst_base = target->explicit_base ? target->pixel_pitch_base : 0;
	mode = (target->color_mode & ~WC_CG_PLSCTRL_READ_SELECTION_MASK) |
	       (source->color_mode & WC_CG_PLSCTRL_READ_SELECTION_MASK);
	/* Physical-image polarity is shared by read and draw. ICDCopyPixels
	 * @0001deca flips read selector 1 <-> 2 (xor 0x300) when the two
	 * drawables' image-polarity flags differ. TCProcessRequestBuffer
	 * @00033f2f maps that destination flag to bit 24. Omitting this
	 * read-selector correction copies the wrong private plane whenever the
	 * destination is IMAGE1. */
	if (((source->color_mode ^ target->color_mode) & WC3D_COLOR_MODE_IMAGE1) &&
	    ((mode & WC_CG_PLSCTRL_READ_FORMAT_MASK) == WC_CG_PLSCTRL_READ_IMAGE0 || (mode & WC_CG_PLSCTRL_READ_FORMAT_MASK) == WC_CG_PLSCTRL_READ_IMAGE1))
		mode ^= WC_CG_PLSCTRL_READ_IMAGE_XOR;
	src_gl_y = source->height - src_y - height;
	dst_gl_y = target->height - dst_y - dst_h;
	/* Disjoint negative zoom uses X/Y reverse walk bits from ICDCopyPixels.
	 * The only measured scaled overlap is 2x X, unit Y, same row, moving
	 * right.  Reverse walking preserves unread source pixels. */
	dir = (wc3d_s32)zoom_x < 0 || (wc3d_s32)zoom_y < 0 ?
	      0x8u | ((wc3d_s32)zoom_x < 0 ? 0x1u : 0u) |
	      ((wc3d_s32)zoom_y < 0 ? 0x2u : 0u) :
	      zoomed && !separate && zoom_x == WC_CG_ZOOM_TWO &&
	      zoom_y == WC_CG_ZOOM_ONE && dst_y == src_y &&
	      dst_x > src_x && dst_x < src_x + width ? 0x7u :
	      (zoomed || separate) ? 0x8u :
	      wc3d_copy_direction((int)src_x - (int)dst_x,
				  (int)src_gl_y - (int)dst_gl_y,
				  width, height);
	/* Top-origin source anchor: left/top, or right/bottom per the bits. */
	sx = (dir & 0x4u) ? src_x + width - 1u : src_x;
	sy = (dir & 0x8u) ? src_y + height - 1u : src_y;

	if (wc3d_put(writer, WC_CG_PACKET_HEADER(4)) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN_TOKEN) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN) ||
	    wc3d_put(writer, WC_CG_WAIT) ||
	    wc3d_put(writer, WC_CG_ROUTING_BROADCAST) ||
	    wc3d_put(writer, WC_CG_PACKET_HEADER(3)) ||
	    wc3d_put(writer, WC_CG_LOAD_RANGE(0x61, CG_VPXOFF, CG_VPYOFF)) ||
	    /*
	     * CG_VPXOFF/CG_VPYOFF -- the destination as the viewport origin,
	     * (dest - 0.5) at the 2048 scale.  MEASURED: GCR bit 1
	     * selects the scale the raster engine divides these by.  This
	     * driver's whole 3D stack runs bit-1 CLEAR -- the Solaris-derived
	     * viewport companion writes VPXOFF = 0xfffffc00 = -0.5 * 2048 under
	     * GCR 0x80201000 -- and in that convention the divisor is 2048.
	     * That is the vendor's own bit-clear arm: __CGSetupPipeLine picks
	     * the scale from GCR bit 1 with an FCMOVE ladder over the constants
	     * at 0x22c704..0x22c714 -- 2048 when clear, 1024 when set (an
	     * earlier reading of 4096 for the set arm was wrong).  With a 4096
	     * scale here the copy landed at exactly 2*dest-1; with 2048 the
	     * probe's single-pixel edge columns land pixel-exact (glwccopy
	     * `edge`, 950/951).
	     */
	    wc3d_put(writer, (wc3d_u32)((int)dst_x * 2048 - 1024)) ||
	    wc3d_put(writer, (wc3d_u32)((int)dst_gl_y * 2048 - 1024)) ||
	    /* CG_ZOOMX/CG_ZOOMY.  The XVR-1200 COPY consumer treats the
	     * negative s12.19 word as a huge unsigned scale; supply its positive
	     * magnitude and use render-command direction bits to reverse it. */
	    (zoomed &&
	     (wc3d_put(writer, WC_CG_PACKET_HEADER(3)) ||
	      wc3d_put(writer, WC_CG_LOAD_RANGE(0x61, CG_ZOOMX, CG_ZOOMY)) ||
	      wc3d_put(writer, abs_zx) ||
	      wc3d_put(writer, abs_zy))) ||
	    wc3d_put(writer, WC_CG_PACKET_HEADER(3)) ||
	    wc3d_put(writer, WC_CG_GCR_PCI_FG_COLOR_GROUP) ||
	    /* The READ frame's geometry control, bit 1 clear like the rest of
	     * this stack (see the position comment above; setting bit 1 here
	     * with the live state's 2048-scaled viewport registers made the
	     * copy vanish entirely).  Bit 0x800 arms the zoom
	     * (__CGSetupZoomRegisters). */
	    wc3d_put(writer, zoomed ? WC_CG_GEOMETRY_MODE_READ_ZOOM : WC_CG_GEOMETRY_MODE_READ) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, WC_CG_PACKET_HEADER(2)) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE_TOKEN) ||
	    wc3d_put(writer, WC_CG_PACKET_HEADER(2)) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN_TOKEN) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN) ||
	    wc3d_put(writer, WC_CG_PACKET_HEADER(11)) ||
	    wc3d_put(writer, route) ||
	    wc3d_put(writer, WC_CG_LOAD_ROUTING_ALL) ||
	    wc3d_put(writer, WC_CG_PLSCTRL_PIXELBUFWRTBASE_PIXELBUFRDBASE_GROUP) ||
	    wc3d_put(writer, mode) ||
	    wc3d_put(writer, dst_base) ||
	    wc3d_put(writer, src_base) ||
	    wc3d_put(writer, WC_CG_COPY_PIXELS | dir) ||
	    /* On reverse walks, 2048+destination extent lands one extent too
	     * far back, while 2048 lands one extent too far forward.  Half the
	     * scaled destination extent positions the result.  Compute it
	     * exactly, including odd extents, by halving 4096+extent. */
	    wc3d_put(writer, (dir & 0x1u) ?
		     wc3d_f32_bits_uint(4096u + dst_w) - 0x00800000u :
		     wc3d_f32_bits_uint(2048u)) ||
	    wc3d_put(writer, (dir & 0x2u) ?
		     wc3d_f32_bits_uint(4096u + dst_h) - 0x00800000u :
		     wc3d_f32_bits_uint(2048u)) ||
	    wc3d_put(writer, (height << 16) | width) ||
	    wc3d_put(writer, sx | (sy << 16)) ||
	    /* Restore the viewport origin the copy repositioned: the ordinary
	     * -0.5 * 2048 pair every draw runs under, so the operation is
	     * self-contained instead of relying on the client's next state
	     * emission (the vendor leaves this to its GL revalidation). */
	    wc3d_put(writer, WC_CG_PACKET_HEADER(3)) ||
	    wc3d_put(writer, WC_CG_LOAD_RANGE(0x61, CG_VPXOFF, CG_VPYOFF)) ||
	    wc3d_put(writer, WC_CG_VIEWPORT_ORIGIN) ||
	    wc3d_put(writer, WC_CG_VIEWPORT_ORIGIN) ||
	    /* And the zoom back to 1.0 for the same reason. */
	    (zoomed &&
	     (wc3d_put(writer, WC_CG_PACKET_HEADER(3)) ||
	      wc3d_put(writer, WC_CG_LOAD_RANGE(0x61, CG_ZOOMX, CG_ZOOMY)) ||
	      wc3d_put(writer, WC_CG_ZOOM_ONE) ||
	      wc3d_put(writer, WC_CG_ZOOM_ONE))) ||
	    wc3d_put(writer, WC_CG_PACKET_HEADER(2)) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE_TOKEN) ||
	    writer->count - start !=
		    (zoomed ? WC3D_COPY_ZOOM_WORDS : WC3D_COPY_WORDS))
		return -1;
	return 0;
}

/* Existing same-drawable ABI; its word stream and overlap handling are
 * unchanged. Distinct-descriptor copies are not exposed by that ioctl. */
static inline int wc3d_build_copy(struct wc3d_writer *writer,
				  const struct wc3d_target *target,
				  wc3d_u32 src_x, wc3d_u32 src_y,
				  wc3d_u32 dst_x, wc3d_u32 dst_y,
				  wc3d_u32 width, wc3d_u32 height,
				  wc3d_u32 zoom_x, wc3d_u32 zoom_y)
{
	return wc3d_build_copy_between(writer, target, target, src_x, src_y,
				       dst_x, dst_y, width, height, zoom_x, zoom_y);
}

/* ---- Texture memory upload/readback ------------------------------------ *
 *
 * Both blocks are transcriptions of the RHEL3 *kernel* driver's own texture
 * DMA immediate-word images.  ABI 1.21 extends the hardware-proved 2D RGBA8
 * case with the same producer's dimension-3 setup/configuration and W/H/D
 * transfer geometry; format, level, border and allocation mode stay bounded.
 * Word-by-word evidence and the envelope arithmetic that pins every packet
 * length are in docs/11-textures.md section 11.5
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
#define WC3D_TEX_UPLOAD_OP		0x36000000u
#define WC3D_TEX_READBACK_OP		0x42000000u

/*
 * ABI 1.92: the eight native texel formats.  The index is the vendor's
 * systemMemoryFormat, which is what DRM_WILDCAT_TEX_FORMAT_* number.
 *
 * host_bytes, restore and save are __CGTexelFormatTable@00048c60 in the RHEL3
 * kernel verbatim (dwBytesPerTexel, dwRestoreFormatBits, dwSaveFormatBits;
 * C3RestoreMap@0002699f ORs restore into 0x36000000, C3SaveMap@000266db save
 * into 0x42000000).  They describe the HOST side of a transfer: the DRI's
 * __TCDrawTexels@0016ba00 builds the same 0x36 word from __CGPixelFormatTable
 * by GL format and type, so bits [23:20] are the components present (R=1, G=2,
 * B=4, A=8) and [15:12] how they are packed (8 = one byte each, 9 = a luminance
 * byte, 0xb = an intensity byte, 3 = GL_UNSIGNED_SHORT_4_4_4_4_REV, 6 =
 * GL_UNSIGNED_SHORT_1_5_5_5_REV, both little-endian on the vendor's host).
 *
 * memory_format and memory_bytes describe texture MEMORY.  They come from the
 * DRI's __CGTextureInternalFormatTable@0022cac0, whose entries pair each
 * systemMemoryFormat with a dwHardwareFormat (the configuration word's
 * textureMemoryFormat, bits [30:28]) and a bBlockFormat of 4 or 2 bytes; and
 * __CGCreateTextureMap@0012d1f4 sizes a map with 16x32 tiles when
 * textureMemoryFormat is 0 and 32x32 otherwise -- 2048 bytes either way.  So
 * RGB8 is stored like RGBA8 (only the upload is narrower), and every other
 * class takes half the memory of RGBA8.
 */
struct wc3d_tex_format {
	wc3d_u32 host_bytes;
	wc3d_u32 memory_bytes;
	wc3d_u32 memory_format;
	wc3d_u32 restore;
	wc3d_u32 save;
};

#define WC3D_TEX_FORMATS		8u

static const struct wc3d_tex_format wc3d_tex_formats[WC3D_TEX_FORMATS] = {
	{ 4, 4, 0x00000000u, 0x00f08000u, 0x00f08000u },	/* RGBA8 */
	{ 2, 2, 0x10000000u, 0x00f06000u, 0x00f06000u },	/* RGB5_A1 */
	{ 2, 2, 0x20000000u, 0x00f03000u, 0x00f03000u },	/* RGBA4 */
	{ 2, 2, 0x30000000u, 0x00809000u, 0x00908000u },	/* LA8 */
	{ 3, 4, 0x00000000u, 0x00708000u, 0x00708000u },	/* RGB8 */
	{ 1, 2, 0x30000000u, 0x00808000u, 0x00808000u },	/* A8 */
	{ 1, 2, 0x30000000u, 0x00009000u, 0x00108000u },	/* L8 */
	{ 1, 2, 0x40000000u, 0x0000b000u, 0x00108000u },	/* I8 */
};

static inline const struct wc3d_tex_format *wc3d_tex_format(wc3d_u32 format)
{
	return format < WC3D_TEX_FORMATS ? &wc3d_tex_formats[format] : 0;
}

/* Two formats can fill and read the same map when they store the same texture
 * memory: RGBA8 and RGB8, or the three luminance/alpha classes. */
static inline int wc3d_tex_format_compatible(wc3d_u32 a, wc3d_u32 b)
{
	const struct wc3d_tex_format *fa = wc3d_tex_format(a);
	const struct wc3d_tex_format *fb = wc3d_tex_format(b);

	return fa && fb && fa->memory_format == fb->memory_format &&
	       fa->memory_bytes == fb->memory_bytes;
}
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

	if (wc3d_put(writer, WC_CG_PACKET_HEADER(6)) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN_TOKEN) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN) ||
	    wc3d_put(writer, WC_CG_WAIT) ||
	    wc3d_put(writer, WC_CG_ROUTING_BROADCAST) ||
	    wc3d_put(writer, WC_CG_LOAD(0x61, CG_PCI_FG_COLOR)) ||	/* bit 19 only -> one operand */
	    wc3d_put(writer, WC_RGBA8_A_MASK) ||
	    writer->count - start != WC3D_TEX_OPEN_WORDS)
		return -1;
	return 0;
}

static inline int wc3d_build_tex_segment_close(struct wc3d_writer *writer)
{
	wc3d_u32 start = writer->count;

	if (wc3d_put(writer, WC_CG_PACKET_HEADER(2)) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE_TOKEN) ||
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
 * ABI 1.92: the footprint of any native format.  __CGCreateTextureMap@0012d1f4
 * doubles the tile's first axis for a two-byte texture-memory format: 32x32 in
 * 2D, 16x8x8 in 3D, still one 2048-byte block each.
 */
static inline wc3d_u32
wc3d_tex_format_blocks(wc3d_u32 format, wc3d_u32 target, wc3d_u32 width,
		       wc3d_u32 height, wc3d_u32 depth)
{
	const struct wc3d_tex_format *f = wc3d_tex_format(format);

	if (!f)
		return 0;
	if (f->memory_bytes == 4u)
		return wc3d_tex_rgba8_target_blocks(target, width, height, depth);
	if (target == WC3D_TEX_TARGET_3D)
		return ((width + 15u) / 16u) *
		       ((height + WC3D_TEX_RGBA8_VOLUME_TILE_H - 1u) /
			WC3D_TEX_RGBA8_VOLUME_TILE_H) *
		       ((depth + WC3D_TEX_RGBA8_VOLUME_TILE_D - 1u) /
			WC3D_TEX_RGBA8_VOLUME_TILE_D);
	return ((width + 31u) / 32u) * ((height + 31u) / 32u);
}

/*
 * configuration register (0x62 group bit 1), load/restore form:
 *   border<<31 | log2(depth)<<8 | log2(width) | log2(height)<<4 | texMemFormat
 * Bounded case: border 0.  textureMemoryFormat is the format's memory_format
 * (C3RestoreMap@0002699f ORs pTexture->map[lod].textureMemoryFormat in).
 */
static inline wc3d_u32
wc3d_tex_configuration_format(wc3d_u32 width, wc3d_u32 height, wc3d_u32 depth,
			      wc3d_u32 format)
{
	const struct wc3d_tex_format *f = wc3d_tex_format(format);

	return wc3d_tex_log2(width) | (wc3d_tex_log2(height) << 4) |
	       (wc3d_tex_log2(depth) << 8) | (f ? f->memory_format : 0u);
}

static inline wc3d_u32
wc3d_tex_configuration(wc3d_u32 width, wc3d_u32 height, wc3d_u32 depth)
{
	return wc3d_tex_configuration_format(width, height, depth, 0u);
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
/*
 * `rows` != 0 loads only the band of `rows` rows from row `y` of a 2D map
 * (ABI 1.67): the height word becomes rows << 16 | y, the packing the vendor's
 * sibling copy command 0x37 uses for its destination ((height << 16) | dst_y,
 * ICDCopyTexels -- see wildcat_texcopy_probe.h).  The configuration word still
 * describes the whole map.  Proven on the XVR-1200 by tests/wc3dtexsub.c:
 * bands at rows 0, 5, 24 and 63 change exactly those rows.
 */
/*
 * `cols` != 0 narrows that band to columns [x, x + cols) (ABI 1.70): the width
 * word becomes cols << 16 | x, the same packing in the other axis -- 0x37's
 * destination x word is (width << 16) | dst_x.  A rectangle is always a band
 * too, so `rows` must be set with it.  Proven by tests/wc3dtexsub.c `rect`:
 * odd offsets, the last column and full-height strips change exactly the
 * rectangle.
 */
/*
 * ABI 1.92: `map_format` and `host_format` are DRM_WILDCAT_TEX_FORMAT_*
 * indices.  The configuration word carries the map's textureMemoryFormat and
 * the 0x36 word the host format's restore bits -- the vendor composes them
 * separately too, the configuration from the texture (C3RestoreMap@0002699f
 * [8], __TCImageCreateTextureMemory) and the 0x36 word from the source pixels'
 * GL format and type (__TCDrawTexels@0016ba00).  The payload is host_bytes per
 * texel, packed with no row padding -- C3RestoreMap's dwByteCount is the map's
 * size, (bytes * w * h * d + 3) & ~3, as __CGCreateTextureMap computes it -- so
 * the last payload word may carry up to three bytes of padding.
 */
static inline int
wc3d_build_texture_upload_format(struct wc3d_writer *writer, wc3d_u32 target,
				 wc3d_u32 width, wc3d_u32 height,
				 wc3d_u32 depth, wc3d_u32 address,
				 wc3d_u32 load_mask, wc3d_u32 route_mask,
				 wc3d_u32 payload_words, wc3d_u32 y,
				 wc3d_u32 rows, wc3d_u32 x, wc3d_u32 cols,
				 wc3d_u32 map_format, wc3d_u32 host_format)
{
	const struct wc3d_tex_format *f = wc3d_tex_format(host_format);
	wc3d_u32 start = writer->count;
	wc3d_u64 payload64 = f ? ((wc3d_u64)(cols ? cols : width) *
				  (rows ? rows : height) * depth *
				  f->host_bytes + 3u) / 4u : 0u;

	if (!f || !wc3d_tex_format(map_format))
		return -1;
	if (rows && (target != WC3D_TEX_TARGET_2D || y >= height ||
		     rows > height - y))
		return -1;
	if (!rows && y)
		return -1;
	if (cols && (!rows || x >= width || cols > width - x))
		return -1;
	if (!cols && x)
		return -1;
	if (!wc3d_tex_is_pot(width) || !wc3d_tex_is_pot(height) ||
	    width > 2048u || height > 2048u ||
	    !wc3d_tex_target_valid(target, depth) ||
	    !payload_words || payload_words > payload64 ||
	    payload_words > WC3D_TEX_SEGMENT_MAX_WORDS -
			    WC3D_TEX_UPLOAD_HDR_WORDS ||
	    !load_mask || load_mask > 0xffu ||
	    !route_mask || route_mask > 0xffu)
		return -1;
	if (wc3d_put(writer, WC_CG_PACKET_HEADER(0) |
			     (payload_words + WC3D_TEX_UPLOAD_HDR_WORDS - 1u)) ||
	    wc3d_put(writer, WC_CG_ROUTING_BROADCAST) ||
	    wc3d_put(writer, WC_CG_SET_PIPELINE_LOAD_ROUTING(0) | load_mask) ||
	    wc3d_put(writer, WC_CG_GCR_PCI_FG_COLOR_GROUP) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, WC_RGBA8_A_MASK) ||
	    wc3d_put(writer, WC_CG_TXTCFG_20AC_GROUP) ||
	    wc3d_put(writer, wc3d_tex_setup_control(target)) ||
	    wc3d_put(writer, wc3d_tex_configuration_format(width, height,
							   depth, map_format)) ||
	    wc3d_put(writer, 0x00000000) ||	/* miscControl: SGIS colour mask */
	    wc3d_put(writer, WC_CG_SET_PIPELINE_LOAD_ROUTING(0) | route_mask) ||
	    wc3d_put(writer, WC_CG_LOAD(0x62, CG_TXTMAP0BASEADD)) ||
	    wc3d_put(writer, address) ||
	    wc3d_put(writer, WC_CG_SET_PIPELINE_LOAD_ROUTING(0) | load_mask) ||
	    wc3d_put(writer, WC3D_TEX_UPLOAD_OP | f->restore) ||
	    wc3d_put(writer, cols ? (cols << 16) | x : width << 16) ||
	    wc3d_put(writer, rows ? (rows << 16) | y : height << 16) ||
	    wc3d_put(writer, depth << 16) ||
	    writer->count - start != WC3D_TEX_UPLOAD_HDR_WORDS)
		return -1;
	return 0;
}

static inline int
wc3d_build_texture_upload(struct wc3d_writer *writer, wc3d_u32 target,
			  wc3d_u32 width, wc3d_u32 height, wc3d_u32 depth,
			  wc3d_u32 address,
			  wc3d_u32 load_mask, wc3d_u32 route_mask,
			  wc3d_u32 payload_words, wc3d_u32 y, wc3d_u32 rows,
			  wc3d_u32 x, wc3d_u32 cols)
{
	return wc3d_build_texture_upload_format(writer, target, width, height,
						depth, address, load_mask,
						route_mask, payload_words, y,
						rows, x, cols, 0u, 0u);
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
	    wc3d_put(writer, WC_CG_PACKET_HEADER(0) | payload_words) ||
	    writer->count - start != 1u)
		return -1;
	return 0;
}

/*
 * Readback command block, C3SaveMap @000266db restricted to extent 1.
 * The caller follows this with a device-to-host read descriptor of
 * width*height*4 bytes; no data words belong to this block.
 */
/* ABI 1.92: the configuration carries the map's format and the 0x42 word the
 * host format's save bits -- __TCReadTexels@0016c7e0 takes the latter from
 * __CGPixelFormatTable by the caller's GL format and type, which is how the
 * vendor's glGetTexImage returns a map in any format.  The device-to-host read
 * is (host_bytes * w * h * d + 3) & ~3 bytes, C3SaveMap's map size. */
static inline int
wc3d_build_texture_readback_format(struct wc3d_writer *writer, wc3d_u32 target,
				   wc3d_u32 width, wc3d_u32 height,
				   wc3d_u32 depth, wc3d_u32 address,
				   wc3d_u32 cougar, wc3d_u32 map_format,
				   wc3d_u32 host_format)
{
	const struct wc3d_tex_format *f = wc3d_tex_format(host_format);
	wc3d_u32 start = writer->count;

	if (!f || !wc3d_tex_format(map_format) || !wc3d_tex_is_pot(width) || !wc3d_tex_is_pot(height) ||
	    width > 2048u || height > 2048u ||
	    !wc3d_tex_target_valid(target, depth) || cougar > 7u)
		return -1;
	if (wc3d_put(writer, WC_CG_PACKET_HEADER(0) | (WC3D_TEX_READBACK_WORDS - 1u)) ||
	    wc3d_put(writer, WC_CG_ROUTING_BROADCAST | (0x100u << cougar)) ||
	    wc3d_put(writer, WC_CG_LOAD_ROUTING_ALL) ||
	    wc3d_put(writer, WC_CG_LOAD(0x61, CG_GCR)) ||
	    wc3d_put(writer, 0x00000000) ||	/* GCR */
	    wc3d_put(writer, WC_CG_TXTCFG_TXTMAP0BASEADD_GROUP) ||
	    wc3d_put(writer, wc3d_tex_setup_control(target)) ||
	    wc3d_put(writer, wc3d_tex_configuration_format(width, height,
							   depth, map_format)) ||
	    wc3d_put(writer, address) ||
	    wc3d_put(writer, WC3D_TEX_READBACK_OP | f->save) ||
	    wc3d_put(writer, width << 16) ||
	    wc3d_put(writer, height << 16) ||
	    wc3d_put(writer, depth << 16) ||
	    wc3d_put(writer, WC_CG_NOOP(0)) ||
	    wc3d_put(writer, WC_CG_NOOP(0)) ||
	    wc3d_put(writer, WC_CG_NOOP(0)) ||
	    wc3d_put(writer, WC_CG_NOOP(0)) ||
	    writer->count - start != WC3D_TEX_READBACK_WORDS)
		return -1;
	return 0;
}

static inline int
wc3d_build_texture_readback(struct wc3d_writer *writer, wc3d_u32 target,
			    wc3d_u32 width, wc3d_u32 height,
			    wc3d_u32 depth, wc3d_u32 address,
			    wc3d_u32 cougar)
{
	return wc3d_build_texture_readback_format(writer, target, width,
						  height, depth, address,
						  cougar, 0u, 0u);
}

#endif /* _WILDCAT_3D_BOOTSTRAP_H_ */
