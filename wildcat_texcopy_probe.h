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
		WC_CG_PACKET_HEADER(4), WC_CG_ENVELOPE_OPEN_TOKEN, WC_CG_ENVELOPE_OPEN, WC_CG_WAIT, WC_CG_ROUTING_BROADCAST,
		/* __CGSetupPipeLine: identity RGBA conversion and rounding bias. */
		WC_CG_PACKET_HEADER(21), WC_CG_LOAD_COLOR_MATRIX_BIAS,
		WC_F32_ONE, 0, 0, 0,
		0, WC_F32_ONE, 0, 0,
		0, 0, WC_F32_ONE, 0,
		0, 0, 0, WC_F32_ONE,
		WC_F32_TEXCOPY_ROUNDING_BIAS, WC_F32_TEXCOPY_ROUNDING_BIAS, WC_F32_TEXCOPY_ROUNDING_BIAS, WC_F32_TEXCOPY_ROUNDING_BIAS,
		/* C3FillTextureFrame: loadMask=allocMask=drawMask=3, level 0. */
		WC_CG_PACKET_HEADER(20), WC_CG_SET_PIPELINE_ROUTING(0xff0003u), WC_CG_SET_PIPELINE_LOAD_ROUTING(3), WC_CG_TEX_SAMPLER_GROUP,
		WC_CG_TEXCOPY_SETUP, 0, 0, 0, 0, 0,
		WC_CG_LOAD_ROUTING_COUGAR(0), WC_CG_LOAD(0x62, CG_TXTMAP0BASEADD), address,
		WC_CG_LOAD_ROUTING_COUGAR(1), WC_CG_LOAD(0x62, CG_TXTMAP0BASEADD), address,
		WC_CG_ROUTING_BROADCAST, WC_CG_LOAD_ROUTING_ALL, WC_CG_LOAD(0x61, CG_GCR), WC_CG_GEOMETRY_MODE_COLOR_MATRIX, WC_CG_SET_PIPELINE_ROUTING(0xff0003u),
		WC_CG_PACKET_HEADER(2), WC_CG_ENVELOPE_CLOSE, WC_CG_ENVELOPE_CLOSE_TOKEN,
		/* ICDCopyTexels: all pixels move on the card. */
		WC_CG_PACKET_HEADER(2), WC_CG_ENVELOPE_OPEN_TOKEN, WC_CG_ENVELOPE_OPEN,
		WC_CG_PACKET_HEADER(10), 0, WC_CG_SET_PIPELINE_LOAD_ROUTING(3), WC_CG_PLSCTRL_PIXELBUFRDBASE_GROUP, 0, 0,
		WC_CG_COPY_TEXELS, 0, 0, 0x00010000, 0,
		WC_CG_PACKET_HEADER(2), WC_CG_ENVELOPE_CLOSE, WC_CG_ENVELOPE_CLOSE_TOKEN,
	};

	if ((gcr != 0 && gcr != WC_CG_GEOMETRY_MODE_COLOR_MATRIX) || emit_matrix > 1 ||
	    !target->valid || target->num_cougars != 2 ||
	    !wc3d_tex_is_pot(tex_width) || !wc3d_tex_is_pot(tex_height) ||
	    tex_width > 2048 || tex_height > 2048 || !width || !height ||
	    src_x >= target->width || src_y >= target->height ||
	    width > target->width - src_x || height > target->height - src_y ||
	    dst_x >= tex_width || dst_y >= tex_height ||
	    width > tex_width - dst_x || height > tex_height - dst_y)
		return -1;
	route = target->route | (target->explicit_base ? WC_CG_ROUTING_READ_ALL : 0);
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
