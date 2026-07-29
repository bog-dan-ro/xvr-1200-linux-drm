/* SPDX-License-Identifier: MIT */
/*
 * Portable client-side Wildcat command-stream emitter.
 *
 * This is the userspace counterpart of wildcat_3d_bootstrap.h: the kernel owns
 * the privileged context/target prefix, and this builds the ordinary
 * state/primitive/trailer half that DRM_IOCTL_WILDCAT_SUBMIT accepts, together
 * with the typed drm_wildcat_cmd_entry table the validator requires.
 *
 * It is deliberately free of Mesa and kernel dependencies so the same producer
 * can be exercised by a host oracle.  Words are emitted in host order; the
 * caller performs the single little-endian store when filling the command BO.
 *
 * Every value here is the hardware-proved stream from
 * findings/phase7_dri/kernel_3d_completion_semantics_2026-07-26.md sections
 * 18-24: the RHEL3 producer ordering of __TC3ValidateSystem@0x001370a8, the
 * fresh-context raster defaults of __TC3ValidateRasterization@0x00138a5a, the
 * packed-vertex selector from __TC3FillVertexExecAddressTable@0x001399ba, and
 * the exact Solaris viewport transaction of
 * ogl_ifb_eval_vp_xform@0x00144120 plus its companion block, whose geometry
 * mode operand ogl_ifb_init_default_state@0x0016b0ac initializes to 0x80201000.
 *
 * NOTE: keep this file byte-identical to the copy vendored into Mesa at
 * mesa/src/gallium/drivers/wildcat/wildcat_3d_client.h; the host oracle
 * compares them.
 */
#ifndef _WILDCAT_3D_CLIENT_H_
#define _WILDCAT_3D_CLIENT_H_

#include <stdint.h>

/* Mirrors the DRM_WILDCAT_CMD_* classes without depending on the UAPI header. */
#define WC3C_CMD_STATE_TRANSFORM	1u
#define WC3C_CMD_STATE_VIEWPORT		2u
#define WC3C_CMD_STATE_CLIPCULL		3u
#define WC3C_CMD_STATE_RASTER		4u
#define WC3C_CMD_PRIM_TRIANGLES		5u
#define WC3C_CMD_FLUSH_TRAILER		6u
#define WC3C_CMD_STATE_VMODES		8u
#define WC3C_CMD_STATE_DEPTH		11u

#define WC3C_MAX_ENTRIES		64u
/* The kernel's default unlit/untextured primitive function is 0x10. */
#define WC3C_EXEC_FUNCTION		0x10u
/* One begin packet carries its vertex count in bits[8:0]. */
#define WC3C_MAX_PRIM_VERTICES		511u
/* Largest triangle-list chunk one begin packet can carry (170 triangles). */
#define WC3C_MAX_PRIM_TRI_VERTICES	510u
#define WC3C_FLOATS_PER_VERTEX		6u	/* r,g,b,x,y,z */

/*
 * Entries consumed by wc3c_emit_state_block() plus the trailer; the remainder
 * of the kernel's 64-entry budget is available to primitive packets.
 */
#define WC3C_STATE_ENTRIES		15u
#define WC3C_TRAILER_ENTRIES		1u
#define WC3C_MAX_PRIM_ENTRIES		(WC3C_MAX_ENTRIES - \
					 WC3C_STATE_ENTRIES - \
					 WC3C_TRAILER_ENTRIES)

struct wc3c_entry {
	uint32_t type;
	uint32_t offset_words;
	uint32_t words;
	uint32_t flags;
};

struct wc3c_stream {
	uint32_t *words;		/* caller-owned word buffer */
	uint32_t capacity;
	uint32_t count;
	struct wc3c_entry *entries;	/* caller-owned entry table */
	uint32_t entry_capacity;
	uint32_t entry_count;
	uint32_t entry_start;		/* word offset of the open entry */
	int failed;
};

static inline void wc3c_put(struct wc3c_stream *s, uint32_t word)
{
	if (s->count >= s->capacity) {
		s->failed = 1;
		return;
	}
	s->words[s->count++] = word;
}

static inline void wc3c_put_f(struct wc3c_stream *s, float value)
{
	union { float f; uint32_t u; } bits;

	bits.f = value;
	wc3c_put(s, bits.u);
}

static inline void wc3c_begin(struct wc3c_stream *s, uint32_t type)
{
	if (s->entry_count >= s->entry_capacity) {
		s->failed = 1;
		return;
	}
	s->entries[s->entry_count].type = type;
	s->entries[s->entry_count].offset_words = s->count;
	s->entries[s->entry_count].flags = 0;
	s->entry_start = s->count;
}

static inline void wc3c_end(struct wc3c_stream *s)
{
	if (s->failed || s->entry_count >= s->entry_capacity) {
		s->failed = 1;
		return;
	}
	s->entries[s->entry_count].words = s->count - s->entry_start;
	s->entry_count++;
}

/*
 * Identity model/view/projection.  The client submits clip-space positions, so
 * the combined transform stays identity and the hardware viewport below does
 * the whole clip-to-device mapping.
 */
static inline void wc3c_emit_transform_identity(struct wc3c_stream *s)
{
	unsigned i;

	wc3c_begin(s, WC3C_CMD_STATE_TRANSFORM);
	wc3c_put(s, 0x1d000010);
	for (i = 0; i < 16; i++)
		wc3c_put_f(s, (i % 5) == 0 ? 1.0f : 0.0f);
	wc3c_end(s);
}

/*
 * Exact Solaris ogl_ifb_eval_vp_xform transaction for a full-surface viewport
 * at (0,0) with depth range [0,1], followed by the companion block the same
 * validator always appends.  The vendor performs the centre addition in double
 * precision against the constant 4096.005 and derives the depth scale from the
 * double 2147483647.0; both are reproduced exactly here.
 *
 * The kernel validator accepts only these fixed companion words and checks the
 * window-extent operand against its own target, so `height` must be the live
 * surface height.
 */
static inline void wc3c_emit_viewport(struct wc3c_stream *s,
				      uint32_t width, uint32_t height)
{
	float xscale = (float)width * 0.5f;
	float yscale = (float)height * 0.5f;
	float zscale = (float)(0.5 * 2147483647.0);

	wc3c_begin(s, WC3C_CMD_STATE_VIEWPORT);
	wc3c_put(s, 0x10808006);
	wc3c_put_f(s, xscale);
	wc3c_put_f(s, (float)((double)xscale + 4096.005));
	wc3c_put_f(s, yscale);
	wc3c_put_f(s, (float)((double)yscale + 4096.005));
	wc3c_put_f(s, zscale);
	wc3c_put_f(s, zscale);
	wc3c_put(s, 0x0040000b);
	wc3c_put(s, 0x5b000002);
	wc3c_put(s, 0x5a000000);
	wc3c_put(s, 0x61000006);
	wc3c_put(s, 0xfffffc00);
	wc3c_put(s, 0xfffffc00);
	wc3c_put(s, 0x64000001);
	wc3c_put(s, (height - 1) << 16);
	wc3c_put(s, 0x61000001);
	wc3c_put(s, 0x80201000);
	wc3c_put(s, 0x5a000001);
	wc3c_put(s, 0x5b000001);
	wc3c_end(s);
}

/*
 * The ordinary dynamic state a fresh, unlit, untextured, single-sample context
 * needs, in the exact RHEL3 __TC3ValidateSystem producer order: geometry
 * (clip mode, cull control, triangle functions), then rasterization (polygon
 * offset, polygon mode, point state), then function dispatch (vertex modes,
 * vertex/raster/clip output, packed-vertex selector), then the caller's
 * front/back cull functions.  Reordering these is known to be accepted by the
 * validator but is not the producer order, so it is not done.
 */
static inline void wc3c_emit_default_state(struct wc3c_stream *s)
{
	wc3c_begin(s, WC3C_CMD_STATE_CLIPCULL);	/* clip mode disabled */
	wc3c_put(s, 0x1c010001);
	wc3c_put(s, 0x000000da);
	wc3c_end(s);

	wc3c_begin(s, WC3C_CMD_STATE_CLIPCULL);	/* cull control: none */
	wc3c_put(s, 0x1c012801);
	wc3c_put(s, 0x00000000);
	wc3c_end(s);

	wc3c_begin(s, WC3C_CMD_STATE_RASTER);	/* triangle functions (CCW) */
	wc3c_put(s, 0x1c811003);
	wc3c_put(s, 0x000000d0);
	wc3c_put(s, 0x000000d1);
	wc3c_put(s, 0x000000d1);
	wc3c_end(s);

	wc3c_begin(s, WC3C_CMD_STATE_CLIPCULL);	/* packed triangle func 0x48 */
	wc3c_put(s, 0x1c014001);
	wc3c_put(s, 0x00000048);
	wc3c_end(s);

	wc3c_begin(s, WC3C_CMD_STATE_CLIPCULL);	/* polygon offset factor */
	wc3c_put(s, 0x1c01d801);
	wc3c_put(s, 0x00000000);
	wc3c_end(s);

	wc3c_begin(s, WC3C_CMD_STATE_RASTER);	/* polygon mode */
	wc3c_put(s, 0x1c41c002);
	wc3c_put(s, 0x00000000);
	wc3c_put(s, 0x00000000);
	wc3c_end(s);

	wc3c_begin(s, WC3C_CMD_STATE_RASTER);	/* point size 1.0 * 0.5 */
	wc3c_put(s, 0x1c421002);
	wc3c_put(s, 0x3f000000);
	wc3c_put(s, 0x0000000c);
	wc3c_end(s);

	wc3c_begin(s, WC3C_CMD_STATE_VMODES);	/* vertex modes */
	wc3c_put(s, 0x1080b005);
	wc3c_put(s, 0x20004302);
	wc3c_put(s, 0x20004302);
	wc3c_put(s, 0x20004302);
	wc3c_put(s, 0x20004302);
	wc3c_put(s, 0x20004300);
	wc3c_end(s);

	wc3c_begin(s, WC3C_CMD_STATE_CLIPCULL);	/* vertex output fn */
	wc3c_put(s, 0x1c016801);
	wc3c_put(s, 0x000000bc);
	wc3c_end(s);

	wc3c_begin(s, WC3C_CMD_STATE_RASTER);	/* raster output fn */
	wc3c_put(s, 0x1c40e002);
	wc3c_put(s, 0x000000b4);
	wc3c_put(s, 0x000000b4);
	wc3c_end(s);

	wc3c_begin(s, WC3C_CMD_STATE_RASTER);	/* clip output fn (SMOOTH) */
	wc3c_put(s, 0x1c40f002);
	wc3c_put(s, 0x0000008f);
	wc3c_put(s, 0x0000008f);
	wc3c_end(s);

	wc3c_begin(s, WC3C_CMD_STATE_CLIPCULL);	/* packed-vertex selector */
	wc3c_put(s, 0x1c01d001);
	wc3c_put(s, 0x0000001a);
	wc3c_end(s);

	wc3c_begin(s, WC3C_CMD_STATE_RASTER);	/* front/back cull functions */
	wc3c_put(s, 0x1c413002);
	wc3c_put(s, 0x000000c4);
	wc3c_put(s, 0x000000c4);
	wc3c_end(s);
}

/*
 * Exact depth subset of RHEL3 __CGValidateFragmentRegisters followed by the
 * __TC3ValidateFunctions vertex-mode dependency.
 *
 * `function` is the low three bits shared by GL_NEVER..GL_ALWAYS and
 * PIPE_FUNC_NEVER..PIPE_FUNC_ALWAYS.  The fragment register carries the depth
 * write mask even while the test is disabled, but the geometry-mode enable
 * controls whether depth is effective.  The depth-output vertex mode is an
 * optimization only when the test can consume or write depth: NEVER and
 * read-only ALWAYS retain the default mode exactly as the vendor does.
 */
static inline void wc3c_emit_depth_state(struct wc3c_stream *s,
					 uint32_t function,
					 int depth_write,
					 int depth_test)
{
	uint32_t alpha_depth;
	uint32_t geometry_mode;
	uint32_t vertex_mode;
	int depth_output;

	if (function > 7) {
		s->failed = 1;
		return;
	}

	alpha_depth = depth_write ? 0x80000000 : 0;
	if (depth_test)
		alpha_depth |= function << 16;
	geometry_mode = 0x80201000 | (depth_test ? 0x02000000 : 0);
	depth_output = depth_test && function != 0 &&
		       (depth_write || function != 7);
	vertex_mode = 0x20004300 | (depth_output ? 0x00000800 : 0);

	wc3c_begin(s, WC3C_CMD_STATE_DEPTH);
	wc3c_put(s, 0x00400008);
	wc3c_put(s, 0x5b000002);
	wc3c_put(s, 0x5a000000);
	wc3c_put(s, 0x53000000);
	wc3c_put(s, 0x54ff00ff);
	wc3c_put(s, 0x63000080);
	wc3c_put(s, alpha_depth);
	wc3c_put(s, 0x61000001);
	wc3c_put(s, geometry_mode);
	wc3c_put(s, 0x00400002);
	wc3c_put(s, 0x5a000001);
	wc3c_put(s, 0x5b000001);
	wc3c_end(s);

	wc3c_begin(s, WC3C_CMD_STATE_VMODES);
	wc3c_put(s, 0x1080b005);
	wc3c_put(s, vertex_mode | 2);
	wc3c_put(s, vertex_mode | 2);
	wc3c_put(s, vertex_mode | 2);
	wc3c_put(s, vertex_mode | 2);
	wc3c_put(s, vertex_mode);
	wc3c_end(s);
}

/*
 * One packed RGB3+XYZ3 triangle-list primitive.  `vertices` holds
 * n_vertices * 6 floats in colour-first order (r,g,b,x,y,z) with clip-space
 * positions; n_vertices must be a positive multiple of three.
 *
 * The begin word combines the execution selector with the packed input-vertex
 * attribute bits and the vertex count, exactly as the RHEL3 producer does.
 */
static inline void wc3c_emit_triangles(struct wc3c_stream *s,
				       const float *vertices,
				       uint32_t n_vertices)
{
	uint32_t exec_word = (WC3C_EXEC_FUNCTION << 22) | 0x70000401;
	uint32_t iva = 0x70003400;	/* packed RGB3 + XYZ3 */
	uint32_t begin;
	uint32_t i;

	if (!n_vertices || n_vertices % 3 || n_vertices > WC3C_MAX_PRIM_VERTICES) {
		s->failed = 1;
		return;
	}
	begin = (exec_word & 0x8ffffbfe) | iva | n_vertices;

	wc3c_begin(s, WC3C_CMD_PRIM_TRIANGLES);
	wc3c_put(s, 0x6201433a);
	wc3c_put(s, begin);
	for (i = 0; i < n_vertices * WC3C_FLOATS_PER_VERTEX; i++)
		wc3c_put_f(s, vertices[i]);
	wc3c_put(s, 0x61c00000);
	wc3c_end(s);
}

/*
 * The shared Solaris/RHEL fragment flush-and-idle trailer.  The kernel
 * validator requires every DRAW to end here, and DRM_WILDCAT_SUBMIT_FINISH
 * pairs it with a fragment-dependent read to form the render-finished boundary.
 */
static inline void wc3c_emit_flush_trailer(struct wc3c_stream *s)
{
	wc3c_begin(s, WC3C_CMD_FLUSH_TRAILER);
	wc3c_put(s, 0x00400006);
	wc3c_put(s, 0x5b000002);
	wc3c_put(s, 0x5a000000);
	wc3c_put(s, 0x63800000);
	wc3c_put(s, 0x00000000);
	wc3c_put(s, 0x5a000001);
	wc3c_put(s, 0x5b000001);
	wc3c_end(s);
}

/*
 * Everything a DRAW needs before its first primitive: the identity combined
 * transform, the hardware viewport for the live target, and the fresh-context
 * dynamic state.  Exactly WC3C_STATE_ENTRIES entries.  Returns 0 on success.
 *
 * Split out of wc3c_build_draw so one state block can be shared by several
 * primitive packets in a single submission; the word sequence is unchanged.
 */
static inline int wc3c_emit_state_block(struct wc3c_stream *s,
					uint32_t width, uint32_t height)
{
	s->count = 0;
	s->entry_count = 0;
	s->failed = 0;
	if (!width || !height || width > 0x10000 || height > 0x10000)
		return -1;

	wc3c_emit_transform_identity(s);
	wc3c_emit_viewport(s, width, height);
	wc3c_emit_default_state(s);
	return s->failed ? -1 : 0;
}

/*
 * Complete single-primitive DRAW stream.  Returns 0 on success.  This is the
 * exact 101-word/17-entry stream proved on hardware for a three-vertex
 * primitive at 1280x1024.
 */
static inline int wc3c_build_draw(struct wc3c_stream *s,
				  uint32_t width, uint32_t height,
				  const float *vertices, uint32_t n_vertices)
{
	if (wc3c_emit_state_block(s, width, height))
		return -1;

	wc3c_emit_triangles(s, vertices, n_vertices);
	wc3c_emit_flush_trailer(s);
	return s->failed ? -1 : 0;
}

#endif /* _WILDCAT_3D_CLIENT_H_ */
