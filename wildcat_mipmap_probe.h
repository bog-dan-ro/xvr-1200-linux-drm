/* SPDX-License-Identifier: GPL-2.0 */
#ifndef WILDCAT_MIPMAP_PROBE_H
#define WILDCAT_MIPMAP_PROBE_H

#include "wildcat_3d_bootstrap.h"

/* RHEL3 __CGGenerateMipmapImages@0012d452 and C3FillTextureFrame@00026220.
 * All maps are RGBA8, mirrored on both Cougars, and address[i] is owned by
 * the submitter.  The kernel validates those allocations before calling us.
 */
static inline int
wc3d_build_mipmap_probe(struct wc3d_writer *writer, wc3d_u32 width,
			wc3d_u32 height, wc3d_u32 levels,
			const wc3d_u32 *address)
{
	wc3d_u32 i, c, w, h, map_mask = 0;
	const wc3d_u32 setup[] = {
		0x00400005, 0x5b000002, 0x5a000000, 0x53000000,
		0x54ff01ff, 0x5c0000ff,
		0x00400008, 0x6d000007, 0x80000108, 0x00000081,
		0x00000081, 0x6d010001, 0, 0x6d020001, 0,
	};
	const wc3d_u32 frame_start[] = {
		0x54ff0003, 0x5c000003, 0x62380007, 0x000010f0,
	};
	const wc3d_u32 frame_end[] = {
		0x54ff00ff, 0x5c0000ff, 0x61000001, 0x00000010,
		0x54ff0003,
	};

	if (!address || levels < 2 || levels > 12 ||
	    !wc3d_tex_is_pot(width) || !wc3d_tex_is_pot(height) ||
	    width > 2048 || height > 2048)
		return -1;
	w = width;
	h = height;
	for (i = 1; i < levels; i++) {
		if (w == 1 && h == 1)
			return -1;
		w = w > 1 ? w >> 1 : 1;
		h = h > 1 ? h >> 1 : 1;
	}
	for (i = 0; i < levels; i++)
		map_mask |= 8u << i;
	for (i = 0; i < sizeof(setup) / sizeof(setup[0]); i++)
		if (wc3d_put(writer, setup[i]))
			return -1;
	if (wc3d_put(writer, 0x00400000u | (18u + 2u * levels)))
		return -1;
	for (i = 0; i < sizeof(frame_start) / sizeof(frame_start[0]); i++)
		if (wc3d_put(writer, frame_start[i]))
			return -1;
	if (wc3d_put(writer, wc3d_tex_configuration(width, height, 1)))
		return -1;
	for (i = 0; i < 4; i++)
		if (wc3d_put(writer, 0))
			return -1;
	for (c = 0; c < 2; c++) {
		if (wc3d_put(writer, 0x5c000000u | (1u << c)) ||
		    wc3d_put(writer, 0x62000000u | map_mask))
			return -1;
		for (i = 0; i < levels; i++)
			if (wc3d_put(writer, address[i]))
				return -1;
	}
	for (i = 0; i < sizeof(frame_end) / sizeof(frame_end[0]); i++)
		if (wc3d_put(writer, frame_end[i]))
			return -1;
	if (wc3d_put(writer, 0x00400000u | (4u * (levels - 1u) + 2u)))
		return -1;
	w = width;
	h = height;
	for (i = 1; i < levels; i++) {
		w = w > 1 ? w >> 1 : 1;
		h = h > 1 ? h >> 1 : 1;
		if (wc3d_put(writer, 0x57000000u | (i << 8)) ||
		    wc3d_put(writer, w << 16) || wc3d_put(writer, h << 16) ||
		    wc3d_put(writer, 1u << 16))
			return -1;
	}
	return wc3d_put(writer, 0x5a000001) ||
	       wc3d_put(writer, 0x5b000001) ? -1 : 0;
}

#endif
