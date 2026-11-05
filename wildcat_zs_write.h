/* SPDX-License-Identifier: GPL-2.0 */
#ifndef WILDCAT_ZS_WRITE_H
#define WILDCAT_ZS_WRITE_H

#include "wildcat_3d_bootstrap.h"

/*
 * Host depth words into the depth plane: the vendor's glDrawPixels
 * (GL_DEPTH_COMPONENT, GL_UNSIGNED_INT) at unit zoom, scale 1 and bias 0.
 * It is the only engine path that writes depth from the host, so it is what
 * a software draw needs to hand depth back to the engine.  Not a userspace
 * ABI: the caller names a rectangle and its depth words, the kernel builds
 * every word.
 *
 * The pixels are converted by Tomcat microcode, not by a Cougar opcode (there
 * is no WriteDepthImage, docs/08-command-stream.md section 8.4.2).  The
 * request word selects the image-conversion overlay, group-B segment 9, which
 * the CALLER must have made resident before this stream executes, and must
 * replace with the ordinary group-B segment afterwards
 * (docs/10-fragment-pipeline.md section 10.5.4).
 *
 * ABI 1.101 adds the stencil variant: __TCDrawPixels@001606e4 chooses
 * render 0x3a001300 for direct unsigned-int stencil with zero index shift
 * and offset, and __TCDrawPixelsStencil@00162c3c loads those shift/offset
 * words through 0x1c9f8003.  The kernel uses an ALWAYS stencil test with a
 * full write mask, and disables depth writes.  A direct 8x4 ioctl/readback
 * probe verifies the stencil values, outside guard, and depth preservation.
 * The colour arm of the same path (__TCDrawPixelsColor, render
 * 0x3100f380) wedges this board -- the Cougar raises a request error on the
 * render word it is handed -- so colour goes back through the texture path.
 *
 * Canonical RHEL3 producers (DRI):
 *   __TCDrawPixels@001606e4       request 0xbf800000 (__TC2ConversionFunctionTable[0],
 *                                 nothing OR'd in for UINT at scale 1, bias 0) and
 *                                 render command 0x38001300 (top byte 0x38 = depth);
 *   __TCRequestOverlaySegment     (request & 0xf800) >> 11 = 0 indexes
 *                                 __TCImageConversionSegmentIDTable -> segment 9;
 *   __TCDrawPixelsDepth@0016282e  every frame word below, in this order;
 *   __TCCalculateTileSize@00164758 a row of at most 124 units is one packet
 *                                 (__TCMaxUnitsPerTileTable[1]), one row high,
 *                                 repeated once per row;
 *   __TCDrawPixelsTiles@00163fc6  packet A (0x109f4007 + 7) and packet B
 *                                 (request | dwords per row, rows-1 << 16, payload).
 *
 * Coordinates.  __TCDrawPixelsDepth takes the scale and the packet anchor from
 * GCR bit 1: clear -> raster position = round((pos - 0.5) * 2048) and anchor
 * 4096.0; set -> 1024 and 8192.0.  This driver's whole 3D stack runs with bit 1
 * clear (the 0xfffffc00 = -0.5 * 2048 viewport origin every draw runs under),
 * so the clear arm is the one used.  x/y are the rectangle's TOP-ORIGIN
 * top-left corner, like the depth readback; the frame positions its GL
 * lower-left corner.  `depth` holds height rows of width words, `stride`
 * words apart, top row first: the readback's own layout.  The payload is sent
 * bottom row first, which is GL image order.
 *
 * Payload bytes reach the engine in ascending host order (no swizzle in
 * __TCDrawPixelsTiles), so each depth word goes out through the writer's
 * ordinary little-endian conversion, exactly as the x86 reference stores it.
 *
 * Left out, deliberately: the once-per-context CG_FOGFACTOR load (0x61400000,
 * the raster fog value), since this frame's GCR has fog off; zoom and texture
 * coordinate setup, which only run for a zoomed or textured raster.
 */
#define WC3D_ZS_WRITE_OVERLAY		9u
#define WC3D_ZS_WRITE_MAX_WIDTH		124u	/* one packet per row */
#define WC3D_ZS_WRITE_REQUEST_UINT	0xbf800000u
#define WC3D_ZS_WRITE_RENDER_DEPTH	0x38001300u
#define WC3D_ZS_WRITE_RENDER_STENCIL	0x3a001300u
#define WC3D_ZS_WRITE_ANCHOR		0x45800000u	/* 4096.0f */
/* CG_GCR for the frame: the ordinary base plus one target plane. */
#define WC3D_ZS_WRITE_GCR		0x82201000u
#define WC3D_ZS_WRITE_GCR_STENCIL	0x81201000u
#define WC3D_ZS_WRITE_GCR_RESTORE	0x80201000u

/* Words besides the payload: the fragment state frame (12, or 16 for stencil), the pixel
 * setup (14), the conversion load (4), packet A (8), packet B's header (2),
 * the vendor close (11) and the write-mask restore (7). */
#define WC3D_ZS_WRITE_FIXED_WORDS	58u
#define WC3D_STENCIL_WRITE_FIXED_WORDS	62u

static inline wc3d_u32
wc3d_zs_write_words(wc3d_u32 width, wc3d_u32 height)
{
	return WC3D_ZS_WRITE_FIXED_WORDS + width * height;
}

static inline wc3d_u32
wc3d_stencil_write_words(wc3d_u32 width, wc3d_u32 height)
{
	return WC3D_STENCIL_WRITE_FIXED_WORDS + width * height;
}

static inline int
wc3d_build_zs_write_plane(struct wc3d_writer *writer,
		    const struct wc3d_target *target,
		    wc3d_u32 x, wc3d_u32 y, wc3d_u32 width, wc3d_u32 height,
		    const wc3d_u32 *depth, wc3d_u32 stride,
		    wc3d_u32 color_write_mask, wc3d_u32 raster_color,
		    int stencil)
{
	wc3d_u32 start = writer->count;
	wc3d_u32 gl_y, row, column;

	if (!target->valid || target->num_cougars != 2 || !depth ||
	    !width || !height || width > WC3D_ZS_WRITE_MAX_WIDTH ||
	    stride < width ||
	    height > 0x10000u ||
	    x >= target->width || y >= target->height ||
	    width > target->width - x || height > target->height - y)
		return -1;
	gl_y = target->height - y - height;

	/*
	 * Fragment state for the image: one ZS plane written unconditionally,
	 * and the colour planes masked by CG_IMGWRTMASK.  A depth DrawPixels
	 * fragment carries the raster colour, so without the mask it would paint
	 * the rectangle.  Stencil adds CG_STENCTRL=ALWAYS and CG_STEN=full mask.
	 */
	if (wc3d_put(writer, stencil ? WC_CG_PACKET_HEADER(12) : WC_CG_PACKET_HEADER(8)) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN_TOKEN) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN) ||
	    wc3d_put(writer, WC_CG_WAIT) ||
	    wc3d_put(writer, WC_CG_ROUTING_BROADCAST) ||
	    wc3d_put(writer, WC_CG_LOAD(0x63, CG_ADTSTCTRL)) ||	/* CG_ADTSTCTRL */
	    wc3d_put(writer, stencil ? WC_CG_ADTST_DEPTH_ALWAYS : WC_CG_ADTST_DEPTH_MASK))
		return -1;
	if (stencil &&
	    (wc3d_put(writer, WC_CG_LOAD(0x63, CG_STENCTRL)) ||	/* CG_STENCTRL */
	     wc3d_put(writer, WC_CG_STENCIL_ALWAYS_FULL_MASK) ||
	     wc3d_put(writer, WC_CG_LOAD(0x63, CG_STEN)) ||	/* CG_STEN */
	     wc3d_put(writer, WC_CG_STENCIL_WRITE_MASK)))
		return -1;
	if (wc3d_put(writer, WC_CG_LOAD(0x63, CG_IMGWRTMASK)) ||	/* CG_IMGWRTMASK */
	    wc3d_put(writer, color_write_mask) ||
	    wc3d_put(writer, WC_CG_PACKET_HEADER(2)) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE_TOKEN))
		return -1;
	/*
	 * __TCDrawPixelsDepth: open, then CG_GCR (bit 0x40000 cleared, a no-op
	 * here), the raster position through CG_VPXOFF/CG_VPYOFF and the packed
	 * raster colour CG_PCI_FG_COLOR in one 0x61080007 load, then close.
	 */
	if (wc3d_put(writer, WC_CG_PACKET_HEADER(4)) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN_TOKEN) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN) ||
	    wc3d_put(writer, WC_CG_WAIT) ||
	    wc3d_put(writer, WC_CG_ROUTING_BROADCAST) ||
	    wc3d_put(writer, WC_CG_PACKET_HEADER(5)) ||
	    wc3d_put(writer, WC_CG_RASTER_POSITION_COLOR_GROUP) ||
	    wc3d_put(writer, stencil ? WC3D_ZS_WRITE_GCR_STENCIL :
				      WC3D_ZS_WRITE_GCR) ||
	    wc3d_put(writer, (wc3d_u32)((int)x * 2048 - 1024)) ||
	    wc3d_put(writer, (wc3d_u32)((int)gl_y * 2048 - 1024)) ||
	    wc3d_put(writer, raster_color) ||
	    wc3d_put(writer, WC_CG_PACKET_HEADER(2)) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE_TOKEN))
		return -1;
	/* Depth scale and bias as float bits, then the render command. */
	if (wc3d_put(writer, WC_TC_LOAD_PIXEL_CONVERSION) ||
	    wc3d_put(writer, WC_F32_ONE) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, stencil ? WC3D_ZS_WRITE_RENDER_STENCIL :
					WC3D_ZS_WRITE_RENDER_DEPTH))
		return -1;
	/*
	 * Packet A: the anchor (the raster position lives in the viewport
	 * origin), one row's extent as floats, row height 1 << 16 | width,
	 * layer 0, and the row count as a float.  Packet B: the request with
	 * the dwords per row, (rows - 1) << 16 | (chunks - 1), the payload.
	 */
	if (wc3d_put(writer, WC_TC_LOAD_PIXEL_TILE) ||
	    wc3d_put(writer, WC3D_ZS_WRITE_ANCHOR) ||
	    wc3d_put(writer, WC3D_ZS_WRITE_ANCHOR) ||
	    wc3d_put(writer, wc3d_f32_bits_uint(width)) ||
	    wc3d_put(writer, WC_F32_ONE) ||
	    wc3d_put(writer, (1u << 16) | width) ||
	    wc3d_put(writer, 0x00000000) ||
	    wc3d_put(writer, wc3d_f32_bits_uint(height)) ||
	    wc3d_put(writer, WC3D_ZS_WRITE_REQUEST_UINT | width) ||
	    wc3d_put(writer, (height - 1u) << 16))
		return -1;
	for (row = 0; row < height; row++) {
		const wc3d_u32 *src = depth + (height - 1u - row) * stride;

		for (column = 0; column < width; column++)
			if (wc3d_put(writer, src[column]))
				return -1;
	}
	/* The vendor's close: CG_GCR and the viewport origin back. */
	if (wc3d_put(writer, WC_CG_PACKET_HEADER(10)) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN_TOKEN) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN) ||
	    wc3d_put(writer, WC_CG_WAIT) ||
	    wc3d_put(writer, WC_CG_ROUTING_BROADCAST) ||
	    wc3d_put(writer, WC_CG_LOAD_RANGE(0x61, CG_GCR, CG_VPYOFF)) ||
	    wc3d_put(writer, WC3D_ZS_WRITE_GCR_RESTORE) ||
	    wc3d_put(writer, WC_CG_VIEWPORT_ORIGIN) ||
	    wc3d_put(writer, WC_CG_VIEWPORT_ORIGIN) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE_TOKEN))
		return -1;
	/* CG_IMGWRTMASK back to the preamble's value. */
	if (wc3d_put(writer, WC_CG_PACKET_HEADER(6)) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN_TOKEN) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_OPEN) ||
	    wc3d_put(writer, WC_CG_LOAD(0x63, CG_IMGWRTMASK)) ||
	    wc3d_put(writer, 0xffffffffu) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE) ||
	    wc3d_put(writer, WC_CG_ENVELOPE_CLOSE_TOKEN) ||
	    writer->count - start != (stencil ?
		wc3d_stencil_write_words(width, height) :
		wc3d_zs_write_words(width, height)))
		return -1;
	return 0;
}

static inline int
wc3d_build_zs_write(struct wc3d_writer *writer,
		    const struct wc3d_target *target,
		    wc3d_u32 x, wc3d_u32 y, wc3d_u32 width, wc3d_u32 height,
		    const wc3d_u32 *depth, wc3d_u32 stride,
		    wc3d_u32 color_write_mask, wc3d_u32 raster_color)
{
	return wc3d_build_zs_write_plane(writer, target, x, y, width, height,
					   depth, stride, color_write_mask,
					   raster_color, 0);
}

#endif
