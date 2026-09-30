/* SPDX-License-Identifier: GPL-2.0 */
#ifndef WILDCAT_TEXCOPY_PROBE_H
#define WILDCAT_TEXCOPY_PROBE_H

#include "wildcat_3d_bootstrap.h"

/*
 * The engine's framebuffer-to-texture copy packet: TEXCOPY and SNAPSHOT COPY
 * run it, and so does the texcopy_probe instrument.  Not a userspace ABI --
 * userspace names only a source target and a destination texture
 * (docs/11-textures.md section 11.14.6).  Restricted to one mirrored RGBA8
 * level, two Cougars, no pixel-transfer/imaging/interlace state.
 *
 * Canonical RHEL3 producers:
 *   DRI __TCCopyTexels@0016cc1a, __CGSetupPipeLine@000f7fa8,
 *       __CGAddLoadingTextureFrame@00101b8a;
 *   kernel C3FillTextureFrame@00026220, ICDCopyTexels@0001ee41.
 * The texture-load frame programs BOTH replicas before the copy packet.
 * Source rows are top-origin; texture destination rows grow from GL y=0.
 */
static inline int
wc3d_build_texcopy_probe(struct wc3d_writer *writer,
			const struct wc3d_target *target,
			wc3d_u32 address, wc3d_u32 tex_width,
			wc3d_u32 tex_height, wc3d_u32 src_x, wc3d_u32 src_y,
			wc3d_u32 dst_x, wc3d_u32 dst_y,
			wc3d_u32 width, wc3d_u32 height, wc3d_u32 gcr,
			wc3d_u32 emit_matrix)
{
	wc3d_u32 route, base, i;
	wc3d_u32 words[] = {
		/* __TCCopyTexels: open, select the pixel pipeline. */
		0x00400004, 0x5b000002, 0x5a000000, 0x53000000, 0x54ff00ff,
		/* __CGSetupPipeLine: identity RGBA conversion and rounding bias. */
		0x00400015, 0x66000001,
		0x3f800000, 0, 0, 0,
		0, 0x3f800000, 0, 0,
		0, 0, 0x3f800000, 0,
		0, 0, 0, 0x3f800000,
		0x3efff000, 0x3efff000, 0x3efff000, 0x3efff000,
		/* C3FillTextureFrame: loadMask=allocMask=drawMask=3, level 0. */
		0x00400014, 0x54ff0003, 0x5c000003, 0x62380007,
		0x000010f0, 0, 0, 0, 0, 0,
		0x5c000001, 0x62000008, address,
		0x5c000002, 0x62000008, address,
		0x54ff00ff, 0x5c0000ff, 0x61000001, 0x00000010, 0x54ff0003,
		0x00400002, 0x5a000001, 0x5b000001,
		/* ICDCopyTexels: all pixels move on the card. */
		0x00400002, 0x5b000002, 0x5a000000,
		0x0040000a, 0, 0x5c000003, 0x64080200, 0, 0,
		0x37000008, 0, 0, 0x00010000, 0,
		0x00400002, 0x5a000001, 0x5b000001,
	};

	if ((gcr != 0 && gcr != 0x10) || emit_matrix > 1 ||
	    !target->valid || target->num_cougars != 2 ||
	    !wc3d_tex_is_pot(tex_width) || !wc3d_tex_is_pot(tex_height) ||
	    tex_width > 2048 || tex_height > 2048 || !width || !height ||
	    src_x >= target->width || src_y >= target->height ||
	    width > target->width - src_x || height > target->height - src_y ||
	    dst_x >= tex_width || dst_y >= tex_height ||
	    width > tex_width - dst_x || height > tex_height - dst_y)
		return -1;
	route = target->route | (target->explicit_base ? 0x0000ff00u : 0);
	base = target->explicit_base ? target->pixel_pitch_base : 0;
	words[32] = wc3d_tex_configuration(tex_width, tex_height, 1);
	words[46] = gcr;
	words[55] = route;
	words[58] = target->color_mode;
	words[59] = base;
	words[61] = (width << 16) | dst_x;
	words[62] = (height << 16) | dst_y;
	words[64] = src_x | ((src_y + height - 1u) << 16);
	for (i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
		/* Words 5..26 form a complete optional 0x66 packet.  The
		 * vendor default RGBA8 copy emits no matrix load. */
		if (!emit_matrix && i >= 5 && i < 27)
			continue;
		if (wc3d_put(writer, words[i]))
			return -1;
	}
	return 0;
}

#endif
