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
 * docs/08-command-stream.md section 8.15 covers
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
#include <string.h>		/* memcpy, for the vertex payload */

/* The Cougar register map and the bank-load formula (WC_CG_LOAD & friends).
 * Same dependency rule as this file: no Mesa, no kernel. */
#include "wildcat_cougar_regs.h"

/* Mirrors the DRM_WILDCAT_CMD_* classes without depending on the UAPI header. */
#define WC3C_CMD_STATE_TRANSFORM	1u
#define WC3C_CMD_STATE_VIEWPORT		2u
#define WC3C_CMD_STATE_CLIPCULL		3u
#define WC3C_CMD_STATE_RASTER		4u
#define WC3C_CMD_PRIM_TRIANGLES		5u
#define WC3C_CMD_FLUSH_TRAILER		6u
#define WC3C_CMD_STATE_VMODES		8u
#define WC3C_CMD_STATE_DEPTH		11u
#define WC3C_CMD_STATE_FRAGMENT		12u
#define WC3C_CMD_STATE_TEXTURE		13u
#define WC3C_CMD_STATE_POLYOFFSET	14u
#define WC3C_CMD_STATE_PRIM_RASTER	15u
#define WC3C_CMD_PRIM_POINTS		16u
#define WC3C_CMD_PRIM_LINES		17u
#define WC3C_CMD_STATE_TEXCOORD		18u
#define WC3C_CMD_STATE_MODELVIEW	20u
#define WC3C_CMD_PRIM_TRIANGLES_ATTR	19u
#define WC3C_CMD_STATE_POLYSTIPPLE	21u
#define WC3C_CMD_STATE_MULTISAMPLE	22u
#define WC3C_CMD_STATE_CLIPPLANES	23u	/* ABI 1.42: 0x10854018 + 24 floats */
#define WC3C_CMD_STATE_LIGHTS		24u	/* ABI 1.44: 0x10860000|n + n words */
#define WC3C_CMD_STATE_MATERIAL		25u	/* ABI 1.44: colour-material + 4 commands */
#define WC3C_CMD_STATE_NORMALMATRIX	26u	/* ABI 1.44: 0x1082a009 + 9 floats */
#define WC3C_CMD_STATE_LIGHTSTAGE	27u	/* ABI 1.44: the Cougar lighting stage */
#define WC3C_CMD_PRIM_QUADS		28u	/* ABI 1.51: native n-gons */
#define WC3C_CMD_PRIM_QUAD_STRIP	29u
#define WC3C_CMD_PRIM_POLYGON		30u
#define WC3C_CMD_PRIM_QUADS_ATTR	31u	/* ABI 1.90: two units on quads */
#define WC3C_CMD_PRIM_QUAD_STRIP_ATTR	32u
#define WC3C_CMD_PRIM_TRIANGLE_STRIP	33u	/* ABI 1.108: native strips */
#define WC3C_CMD_PRIM_TRIANGLE_FAN	34u	/* and fans */
#define WC3C_CMD_PRIM_LINE_STRIP	35u	/* ABI 1.109: native line strips */
#define WC3C_CMD_PRIM_LINE_LOOP		36u	/* and loops */
#define WC3C_CMD_PRIM_POLYGON_EDGE	37u	/* ABI 1.110: edge-flagged polygon */

#define WC3C_PRIMITIVE_TRIANGLES	0u
#define WC3C_PRIMITIVE_POINTS		1u
#define WC3C_PRIMITIVE_LINES		2u

/*
 * Entry-table capacity an emitter may allocate.  This is the ABI 1.23 ceiling
 * (DRM_WILDCAT_SUBMIT_MAX_ENTRIES); a pre-1.23 kernel accepts only 64, so a
 * client that has not checked abi_minor must clamp wc3c_stream::entry_capacity
 * to WC3C_MAX_ENTRIES_ABI_1_22 rather than assume the whole table is usable.
 * The capacity is a runtime field precisely so that clamp costs nothing.
 */
#define WC3C_MAX_ENTRIES		1024u
/* A target wider or taller than this is a corrupt argument, not a surface. */
#define WC3C_MAX_TARGET_EXTENT		0x10000u
#define WC3C_MAX_ENTRIES_ABI_1_22	64u
/*
 * Vertex execution functions, i.e. the geometry-program entry point the begin
 * word selects in bits[27:22].
 *
 * The vendor reads these out of __TC3VertexFunctionTable@0022fb60, indexed by
 * the vertex state mask __TC3ValidateFunctions@00139acc builds
 * (__TC3FillVertexExecAddressTable@001399ba stores the result in
 * aSegmentIds[mode + 0xc], and every __TCDrawArrays* emitter ORs it into the
 * begin word).  For the unlit, un-fogged, single-polygon-mode state this client
 * produces, the ordinary mask bits are 4 (texture or fog) and 8
 * (GL_CULL_FACE).  A native 3D/cube target also sets the complex-texture bit
 * 0x80, so the complete target-relevant subset is:
 *
 *	table[0] = table[4] = 0x10	no culling, either vertex layout
 *	table[8]             = 0x1a	culling, untextured
 *	table[0xc]           = 0x1b	culling, textured
 *	table[0x84]          = 0x20	3D/cube
 *	table[0x8c]          = 0x22	3D/cube plus culling
 *
 * The packed-vertex selector uses table[mask | 0x40], which is 0x1a for
 * untextured, 0x1b for 2D, and 0x21 for native 3D/cube.
 */
#define WC3C_EXEC_FUNCTION		WC_TC_EXEC_TRI		/* 0x10 */
#define WC3C_EXEC_FUNCTION_CULL		WC_TC_EXEC_CULL		/* 0x1a */
#define WC3C_EXEC_FUNCTION_CULL_TEX	WC_TC_EXEC_CULL_TEX	/* 0x1b */
#define WC3C_EXEC_FUNCTION_STR		WC_TC_EXEC_STR		/* 0x20 */
#define WC3C_EXEC_FUNCTION_STR_POINT	WC_TC_EXEC_STR_PACKED	/* 0x21 */
#define WC3C_EXEC_FUNCTION_CULL_STR	WC_TC_EXEC_STR_CULL	/* 0x22 */
/* ABI 1.42: every primitive class while a user clip plane is enabled
 * (__TC3ValidateFunctions@00139acc overwrites all five exec addresses with
 * 0x79000401 = 0x24 << 22 | 0x70000401 and publishes the per-class ids it
 * displaced through register 41, 0x1c014801). */
#define WC3C_EXEC_FUNCTION_CLIP		WC_TC_EXEC_CLIP		/* 0x24 */

/* RHEL3 WCRendInitializeContext + __C3ValidateRasterizationRegisters. */
#define WC3C_MSAA_MODE_DISABLED		0x800021edu
#define WC3C_MSAA_MODE_4X		0x800021efu
#define WC3C_MSAA_MODE_8X_DISABLED	0x000011ddu
#define WC3C_MSAA_MODE_8X		0x000011dfu
#define WC3C_MSAA_MODE_16X_DISABLED	0x000001cdu
#define WC3C_MSAA_MODE_16X		0x000001cfu
#define WC3C_MSAA_ENABLE		0x00000002u
#define WC3C_MSAA_COVERAGE_ENABLE	0x01000000u
#define WC3C_MSAA_COVERAGE_INVERT	0x02000000u
#define WC3C_MSAA_ALPHA_TO_COVERAGE	0x04000000u
#define WC3C_MSAA_ALPHA_TO_ONE		0x40000000u
#define WC3C_MSAA_COVERAGE_SHIFT	16u
#define WC3C_MSAA_COVERAGE_MASK		0x00ff0000u
/* One begin packet carries its vertex count in bits[8:0]. */
#define WC3C_MAX_PRIM_VERTICES		511u
/* Largest triangle-list chunk one begin packet can carry (170 triangles). */
#define WC3C_MAX_PRIM_TRI_VERTICES	510u
#define WC3C_FLOATS_PER_VERTEX		6u	/* r,g,b,x,y,z */
#define WC3C_RGBA_FLOATS_PER_VERTEX	7u	/* r,g,b,a,x,y,z */
/*
 * Textured layouts.  The IVA packer places attributes texcoord -> colour ->
 * normal -> position, so a 2-component texcoord occupies the two LEADING floats
 * (__TCBeginTests@00218748 and __TCCheckForIVAModeTransition@001b71ac build the
 * identical layout; the decoder __TCDetermineIVAStateFromTomcatHeader@001b70b2
 * reads the same fields back).
 */
#define WC3C_ST_FLOATS_PER_VERTEX	8u	/* s,t,r,g,b,x,y,z */
#define WC3C_ST_RGBA_FLOATS_PER_VERTEX	9u	/* s,t,r,g,b,a,x,y,z */
#define WC3C_STR_FLOATS_PER_VERTEX	9u	/* s,t,p,R,G,B,x,y,z */
#define WC3C_STR_RGBA_FLOATS_PER_VERTEX	10u	/* s,t,p,R,G,B,A,x,y,z */
/*
 * ABI 1.24, the two-unit candidate layout, and the one thing about multitexture
 * this driver is guessing at.
 *
 * The vendor never packs two coordinate sets: its interleaved vertex carries
 * exactly one, proven exhaustively in
 * docs/11-textures.md section 11.11 --
 * two IVA header producers program-wide, no writer of WCGLContext+0x44 anywhere,
 * and __TCMultiTexCoord2f's unit-1 packed guard testing bits 32..35 of a 32-bit
 * word.  Its two-unit producer __TCDrawArraysGeneric@0016e992 emits one command
 * per attribute per vertex instead, at 15 words per vertex against these 11.
 *
 * The four-component texcoord code (0x20000) is nevertheless a proven, decoded
 * part of the header format, and the vertex-state mask bit that two units set
 * (0x80) selects microcode routine 0x20 -- the SAME routine the hardware-proven
 * three-component STR path uses, i.e. the routine that consumes more than two
 * coordinate floats.  So [s0,t0,s1,t1] MAY be what the two units read.
 *
 * That is a hypothesis under test, not a derivation.  If the hardware feeds both
 * units the same coordinate, or unit 1 samples texel (0,0), this layout is wrong
 * and the answer is the vendor's command-per-attribute stream.
 */
#define WC3C_ST2_FLOATS_PER_VERTEX	10u	/* s0,t0,s1,t1,r,g,b,x,y,z */
#define WC3C_ST2_RGBA_FLOATS_PER_VERTEX	11u	/* s0,t0,s1,t1,r,g,b,a,x,y,z */
/* ABI 1.44 lit layouts: the normal sits between the colour and the position. */
#define WC3C_N_FLOATS_PER_VERTEX	9u	/* r,g,b,nx,ny,nz,x,y,z */
#define WC3C_RGBA_N_FLOATS_PER_VERTEX	10u	/* r,g,b,a,nx,ny,nz,x,y,z */
#define WC3C_ST_N_FLOATS_PER_VERTEX	11u	/* s,t,r,g,b,nx,ny,nz,x,y,z */
#define WC3C_ST_RGBA_N_FLOATS_PER_VERTEX 12u	/* s,t,r,g,b,a,nx,ny,nz,x,y,z */
#define WC3C_MAX_FLOATS_PER_VERTEX	WC3C_ST_RGBA_N_FLOATS_PER_VERTEX

/* __CGBlendFactorTable hardware selectors.  Constant factors (10-13) need
 * the separate blend-colour register and are intentionally not exposed yet. */
#define WC3C_BLEND_ZERO			0u
#define WC3C_BLEND_ONE			1u
#define WC3C_BLEND_SRC_COLOR		2u
#define WC3C_BLEND_INV_SRC_COLOR	3u
#define WC3C_BLEND_DST_COLOR		4u
#define WC3C_BLEND_INV_DST_COLOR	5u
#define WC3C_BLEND_SRC_ALPHA		6u
#define WC3C_BLEND_INV_SRC_ALPHA	7u
#define WC3C_BLEND_DST_ALPHA		8u
#define WC3C_BLEND_INV_DST_ALPHA	9u
/*
 * Constant colour and alpha, table entries 10..13.  The whole selector table is
 * __CGBlendFactorTable@0022deec in the RHEL3 DRI, indexed by GL enum:
 * (factor - 0x300) for GL_SRC_COLOR..GL_SRC_ALPHA_SATURATE, then
 * (factor - 0x8001) + 9 for the four constant ones, with ZERO and ONE at the
 * end.  Read out, it is
 *   2 3 6 7 8 9 4 5 14 | 10 11 12 13 | 0 1
 * which matches every WC3C_BLEND_* value above and leaves exactly this gap.
 * Using any of these four also requires the blend colour register (below).
 */
#define WC3C_BLEND_CONSTANT_COLOR	10u
#define WC3C_BLEND_INV_CONSTANT_COLOR	11u
#define WC3C_BLEND_CONSTANT_ALPHA	12u
#define WC3C_BLEND_INV_CONSTANT_ALPHA	13u
#define WC3C_BLEND_SRC_ALPHA_SATURATE	14u

/*
 * The 16 ternary ROP codes CG_DLCTRL selects (ABI 1.34).
 *
 * These are the X11 GX codes, and that is not a coincidence to be re-derived:
 * __CGValidateFragmentRegisters@00100c52 computes the selector as
 * `pGC->dwLogicOp & 0xf` over the range __glim_LogicOp@0007dd58 accepts, which
 * is exactly GL_CLEAR..GL_SET = 0x1500..0x150f.  So the GL enum's low nibble IS
 * the hardware code, for all 16, with no table.
 *
 * `dst := ` describes the result; s is the source (fragment) colour and d the
 * destination (framebuffer) colour.
 */
#define WC3C_ROP_CLEAR		0x0u	/* dst := 0 */
#define WC3C_ROP_AND		0x1u	/* dst := s & d */
#define WC3C_ROP_AND_REVERSE	0x2u	/* dst := s & ~d */
#define WC3C_ROP_COPY		0x3u	/* dst := s -- and the DISABLED value */
#define WC3C_ROP_AND_INVERTED	0x4u	/* dst := ~s & d */
#define WC3C_ROP_NOOP		0x5u	/* dst := d */
#define WC3C_ROP_XOR		0x6u	/* dst := s ^ d */
#define WC3C_ROP_OR		0x7u	/* dst := s | d */
#define WC3C_ROP_NOR		0x8u	/* dst := ~(s | d) */
#define WC3C_ROP_EQUIV		0x9u	/* dst := ~(s ^ d) */
#define WC3C_ROP_INVERT		0xau	/* dst := ~d */
#define WC3C_ROP_OR_REVERSE	0xbu	/* dst := s | ~d */
#define WC3C_ROP_COPY_INVERTED	0xcu	/* dst := ~s */
#define WC3C_ROP_OR_INVERTED	0xdu	/* dst := ~s | d */
#define WC3C_ROP_NAND		0xeu	/* dst := ~(s & d) */
#define WC3C_ROP_SET		0xfu	/* dst := 1 */

/* GL_CLEAR..GL_SET -> the code above; anything else is refused with 0x10. */
static inline uint32_t wc3c_logicop_from_gl(uint32_t gl_enum)
{
	return (gl_enum >= 0x1500u && gl_enum <= 0x150fu) ? (gl_enum & 0xfu)
							  : 0x10u;
}

/*
 * The three-bit stencil operation codes CG_STENCTRL carries, read out of
 * __CGValidateFragmentRegisters' three arms (fail base 0x00010000, zfail
 * 0x00080000, zpass 0x00400000).  GL_KEEP contributes nothing, GL_ZERO and
 * GL_INVERT have explicit arms for 1 and 5, and the generic arm
 * `((gl_enum & 3) + 1) * base` supplies REPLACE 2 / INCR 3 / DECR 4.
 *
 * INCR_WRAP and DECR_WRAP are the plain INCR/DECR code plus that stage's wrap
 * bit, which is why they are expressed as an OR here rather than as codes 6 and
 * 7: the vendor's 0x10030000 / 0x10040000 (fail), 0x20180000 / 0x20200000
 * (zfail) and 0x40c00000 / 0x41000000 (zpass) are code 3/4 with bit 28/29/30.
 */
#define WC3C_STENCIL_KEEP	0u
#define WC3C_STENCIL_ZERO	1u
#define WC3C_STENCIL_REPLACE	2u
#define WC3C_STENCIL_INCR	3u
#define WC3C_STENCIL_DECR	4u
#define WC3C_STENCIL_INVERT	5u
#define WC3C_STENCIL_WRAP	8u	/* OR with INCR or DECR */
#define WC3C_STENCIL_INCR_WRAP	(WC3C_STENCIL_INCR | WC3C_STENCIL_WRAP)
#define WC3C_STENCIL_DECR_WRAP	(WC3C_STENCIL_DECR | WC3C_STENCIL_WRAP)

static inline int wc3c_stencil_op_valid(uint32_t op)
{
	return (op & ~WC3C_STENCIL_WRAP) <= WC3C_STENCIL_INVERT &&
	       (!(op & WC3C_STENCIL_WRAP) ||
		(op & ~WC3C_STENCIL_WRAP) == WC3C_STENCIL_INCR ||
		(op & ~WC3C_STENCIL_WRAP) == WC3C_STENCIL_DECR);
}

/*
 * CG_STENCTRL, composed exactly as __CGValidateFragmentRegisters does:
 *
 *	 7:0	reference		15:8	value / compare mask
 *	18:16	fail			21:19	zfail			24:22	zpass
 *	27:25	compare function	28/29/30 wrap for fail/zfail/zpass
 *	31	never set by any producer in either binary
 *
 * Cross-checked against our own bootstrap capture: 0x0e00ff00 is
 * (ALWAYS, ref 0, mask 0xff, KEEP/KEEP/KEEP), the OpenGL default.
 */
static inline uint32_t wc3c_stencil_control(uint32_t func, uint32_t ref,
					    uint32_t value_mask,
					    uint32_t fail, uint32_t zfail,
					    uint32_t zpass)
{
	return (ref & 0xffu) | ((value_mask & 0xffu) << 8) |
	       ((fail & 7u) << 16) | ((zfail & 7u) << 19) |
	       ((zpass & 7u) << 22) | ((func & 7u) << 25) |
	       ((fail & WC3C_STENCIL_WRAP) ? WC_CG_STENCIL_WRAP_FAIL : 0u) |
	       ((zfail & WC3C_STENCIL_WRAP) ? WC_CG_STENCIL_WRAP_ZFAIL : 0u) |
	       ((zpass & WC3C_STENCIL_WRAP) ? WC_CG_STENCIL_WRAP_ZPASS : 0u);
}

/*
 * CG_STEN.  Bits 15:8 are the write-enable mask and bits 7:0 the clear/fill
 * value -- so a DRAW sends the mask alone, and only a CLEAR sets the low byte.
 * Proved by the kernel's CGClear@00011d6a / CGClearPbuffer@00012291, whose
 * payload word is `(byte)dwClearStencil | (dwStencilWriteMask << 8)`, and by
 * ICDClear@00010dd4, which builds that mask as `(byte)mask << 8` and leaves it
 * zero for a colour-or-depth clear.  The DRI's fragment arm rebuilds only
 * bits 15:8 and preserves the rest, which agrees.
 */
static inline uint32_t wc3c_stencil_write_word(uint32_t write_mask)
{
	return (write_mask & 0xffu) << 8;
}

static inline uint32_t wc3c_stencil_clear_word(uint32_t value,
					      uint32_t write_mask)
{
	return (value & 0xffu) | wc3c_stencil_write_word(write_mask);
}

/*
 * CG_DLCTRL.  The same code goes in both selector fields, and 0x00330000 --
 * COPY twice -- is what the producer writes when logic op is disabled.
 */
static inline uint32_t wc3c_logicop_control(int enabled, uint32_t rop)
{
	uint32_t code = enabled ? (rop & 0xfu) : WC3C_ROP_COPY;

	return code << 16 | code << 20;
}

/* These deliberately match PIPE_BLEND_* and the vendor equation switch. */
#define WC3C_BLEND_ADD			0u
#define WC3C_BLEND_SUBTRACT		1u
#define WC3C_BLEND_REVERSE_SUBTRACT	2u
#define WC3C_BLEND_MIN			3u
#define WC3C_BLEND_MAX			4u

/*
 * Entries consumed by wc3c_emit_state_block() plus the trailer; the remainder
 * of the kernel's entry budget is available to primitive packets.
 */
#define WC3C_STATE_ENTRIES		15u
#define WC3C_PRIM_RASTER_STATE_ENTRIES	1u
#define WC3C_MAX_STATE_ENTRIES		(WC3C_STATE_ENTRIES + \
					 WC3C_PRIM_RASTER_STATE_ENTRIES)
/*
 * ABI 1.32's modelview: one entry, and only a fogged frame carries it.
 *
 * Deliberately NOT part of WC3C_STATE_ENTRIES or WC3C_MAX_STATE_ENTRIES: both
 * of those are EXACT lengths that check_wc3d_client.c asserts an emitted stream
 * against, and this is an upper bound on something optional.  It belongs only in
 * the two budgets that are upper bounds themselves.
 */
#define WC3C_MODELVIEW_STATE_ENTRIES	1u
/*
 * ABI 1.31: the fragment frame, its vertex modes, the two geometry-side fog
 * register pairs and the fog vertex output function and packed selector.
 */
#define WC3C_FRAGMENT_STATE_ENTRIES	7u
/*
 * The EXACT count with fog off: the fragment frame and its vertex modes, which
 * is every stream this driver emitted before ABI 1.31.  The constant above
 * became an upper bound when fog was added, so a test asserting an emitted
 * length has to use this one -- check_wc3d_client.c compares the proved AVP
 * fragment state against it.
 */
#define WC3C_FRAGMENT_STATE_ENTRIES_BASE 2u
/* Maximum, reached only by an off->on transition; see wc3c_emit_texture_state. */
#define WC3C_TEXTURE_STATE_ENTRIES	9u
/* Maximum, reached only by the armed form; see wc3c_emit_polygon_offset_state. */
#define WC3C_POLYOFFSET_STATE_ENTRIES	4u
/*
 * ABI 1.33: the Cougar stipple frame and the geometry-side polygon-mode pair.
 * Both forms -- live and the disable transition -- emit exactly these two.
 */
#define WC3C_POLYSTIPPLE_STATE_ENTRIES	2u
/* ABI 1.39: final raster/clip/vertex selectors plus the exact MSCTRL frame. */
#define WC3C_MULTISAMPLE_STATE_ENTRIES	4u
#define WC3C_MULTISAMPLE_STATE_WORDS	51u
/* ABI 1.42: the 24-float plane load plus clip mode, count and packed ids; the
 * disabled form is the mode entry alone. */
#define WC3C_CLIP_STATE_ENTRIES		4u
#define WC3C_CLIP_STATE_WORDS		31u
/* ABI 1.44: model ambient, scene ambient, lights, register 27, light function,
 * vertex output, packed selector, material; the disabled form is register 27
 * alone.  Words are the 32-light maximum (ABI 1.76): 1 + 22 x 32 for the
 * light block.  A kernel older than 1.76 takes 8 (DRM_WILDCAT_FEATURE_LIGHTS_32);
 * the caller holds the count to that. */
#define WC3C_LIGHTING_STATE_ENTRIES	11u
#define WC3C_LIGHTING_STATE_WORDS	(4u + 4u + 705u + 2u + 2u + 2u + 2u + 17u + \
					 17u + 10u + 13u + 21u)
#define WC3C_MAX_LIGHTS			32u
#define WC3C_MAX_LIGHTS_ABI_1_75	8u
#define WC3C_TRAILER_ENTRIES		1u
#define WC3C_MAX_PRIM_ENTRIES		(WC3C_MAX_ENTRIES_ABI_1_22 - \
					 WC3C_MAX_STATE_ENTRIES - \
					 WC3C_MODELVIEW_STATE_ENTRIES - \
					 WC3C_FRAGMENT_STATE_ENTRIES - \
					 WC3C_TEXTURE_STATE_ENTRIES - \
					 WC3C_TRAILER_ENTRIES)

/*
 * Upper bounds on ONE complete state block -- the state block proper, the
 * texture bind, the polygon offset and the fragment registers -- so a caller
 * that concatenates several draws into one submission can ask "does another
 * one still fit?" before it starts emitting, instead of discovering an
 * overflow half way through and having to unwind.
 *
 * Words, summed from the emitters below at their largest form:
 *   transform 17, ABI 1.32 modelview 17, viewport 19, primitive raster 13,
 *   default state 37,
 *   texture 66 (a 13-level mip bind: header + 13 addresses, which is 7 words
 *   more than the 6-address cube bind it replaced as the worst case),
 *   polygon offset 21, polygon stipple 46 (the 43-word Cougar frame and the
 *   3-word geometry polygon-mode pair), fragment 80 (blend + blend colour
 *   + scissor + destination alpha, plus its vertex modes, plus ABI 1.31's
 *   fog colour 2, 32-word ramp 33, two geometry register pairs 6 and the
 *   fog output-function and selector packets 4, plus ABI 1.34's stencil
 *   control and write-mask pairs 4 and the logic-op pair 2, plus ABI 1.41's
 *   light-function pair 2)  = 318, ABI 1.42 clip 31  = 349 (plus the 51-word
 *   multisample block the macro below already carried: 408)
 * Entries: 1 + 1 (modelview) + 1 + 1 + 13 + 9 + 4 + 2 + 7 + 4 = 43
 *
 * ABI 1.34 adds no ENTRY: its three register pairs go inside the existing
 * fragment frame, so only the word count moves.  That is the distinction
 * WC3C_FRAGMENT_STATE_ENTRIES_BASE exists to protect -- see its comment.
 */
#define WC3C_MAX_STATE_BLOCK_WORDS	(408u + WC3C_LIGHTING_STATE_WORDS)
#define WC3C_MAX_STATE_BLOCK_ENTRIES	(WC3C_MAX_STATE_ENTRIES + \
					 WC3C_MODELVIEW_STATE_ENTRIES + \
					 WC3C_TEXTURE_STATE_ENTRIES + \
					 WC3C_POLYOFFSET_STATE_ENTRIES + \
					 WC3C_POLYSTIPPLE_STATE_ENTRIES + \
					 WC3C_FRAGMENT_STATE_ENTRIES + \
					 WC3C_MULTISAMPLE_STATE_ENTRIES + \
					 WC3C_CLIP_STATE_ENTRIES + \
					 WC3C_LIGHTING_STATE_ENTRIES)
#define WC3C_TRAILER_WORDS		7u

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

/*
 * Effective GL fragment state.  Function values are the common low three bits
 * of GL_NEVER..GL_ALWAYS and PIPE_FUNC_NEVER..PIPE_FUNC_ALWAYS.  alpha_ref is
 * the already-rounded UNORM8 reference.  Blend factors are WC3C_BLEND_* table
 * selectors, not GL or Gallium enums.
 */
struct wc3c_fragment_state {
	/*
	 * ABI 1.52: GL_SEPARATE_SPECULAR_COLOR.  Set only for a lit, single
	 * 2D-unit draw; the fragment and texture emitters then add geometry
	 * mode bit 0x40000 and vertex mode bit 0x100000 (__C3ValidateSystem /
	 * __TC3ValidateFunctions), the texture emitter sends clip output 0x94,
	 * and the lighting emitter's stage word carries bit 31.  The kernel
	 * refuses any subset of the four.
	 */
	int separate_specular;
	/*
	 * ABI 1.75: GL_FLAT on the Cougar.  Both emitters OR geometry-mode bit 0
	 * into the word they send, as __C3ValidateSystem does for shade model
	 * GL_FLAT; the clip-output row is the raster state's business
	 * (wc3c_clip_output_function_units).  The Cougar then colours each
	 * triangle from one fixed corner (docs/09-geometry-engine.md section
	 * 9.10.7), so the caller orders the corners.
	 */
	int flat_shade;
	uint32_t depth_func;
	uint32_t alpha_func;
	uint32_t alpha_ref;
	uint32_t blend_func;
	uint32_t src_rgb;
	uint32_t dst_rgb;
	uint32_t src_alpha;
	uint32_t dst_alpha;
	/*
	 * Blend colour, already packed by wc3c_pack_blend_color().  Emitted only
	 * when one of the four constant selectors is in use, which keeps the
	 * stream byte-identical for every blend that does not read it.
	 */
	uint32_t blend_color;
	/*
	 * ABI 1.20 destination-alpha form.  `color_write_mask` is the vendor's
	 * byte-lane mask (R in bits 7:0 through A in bits 31:24).  When
	 * `destination_alpha` is zero the emitter retains the legacy frame exactly;
	 * otherwise `alpha_buffer` selects the abstract 0/bit31 framebuffer mode
	 * that the kernel completes with its trusted target bits.
	 */
	uint32_t color_write_mask;
	int depth_write;
	int depth_test;
	int alpha_test;
	int blend;
	/*
	 * A live multisample alpha-to-coverage operation consumes source alpha
	 * even when blend and alpha test do not.  RHEL3 carries the operation in
	 * MSCTRL bit 26 but omits it from dwEnableFlags bit 0, so its vertex mode
	 * can incorrectly remain RGB.  The bounded client sets this only when
	 * MSCTRL enable and alpha-to-coverage are both live; the kernel couples
	 * the resulting RGBA vertex mode back to those trusted state bits.
	 */
	int sample_alpha_to_coverage;
	int destination_alpha;
	int alpha_buffer;
	/*
	 * ABI 1.31 fog.  The closed pre-lit path accepts no texture or exactly one
	 * texture -- 2D, or 3D/cube since ABI 1.41; its vertex output is 0xbd or
	 * 0xbf respectively.  Two-unit fog remains refused.
	 * `fog_ramp_reload` asks for the 32-word ramp to go out with this frame;
	 * the vendor sends it only when the mode changes, and the register keeps
	 * its contents otherwise.
	 * `fog_color` is already packed by wc3c_pack_fog_color().
	 */
	int fog;
	int fog_ramp_reload;
	uint32_t fog_mode;		/* WC3C_FOG_*, selects the ramp */
	uint32_t fog_color;
	/*
	 * The 16.16 coordinate scale and bias the GEOMETRY producer sends.
	 * Callers holding GL parameters get them from wc3c_fog_scale_bias();
	 * a caller that already has them in normalised form (Mesa reads them
	 * out of the lowered fragment program's constants) passes them
	 * straight through, so there is one emitter path either way.
	 */
	float fog_scale, fog_bias;
	/*
	 * ABI 1.41: emit register 50, the geometry LIGHT FUNCTION, as
	 * {0x1c019001, fog ? 0x88 : 0}.  __TC3ValidateSystem@001370a8 loads it
	 * from __TC3LightFunctionsTable[bLightFunctionSelector], and
	 * __TC3ValidateFragment@00139894 sets selector bit 0x10 while fog is on
	 * -- table[0x10] = 0x88, table[0] = 0 (bytes at 002339d0).  The simple
	 * routine (exec 0x10) computes fog without it, which is why ABI 1.31/1.37
	 * never needed it; the complex routines a 3D or cube target selects
	 * (exec 0x20/0x22) take their fog coordinate through this function and
	 * fog at a constant without it (measured: every distance
	 * read 0.76 x base).  Mesa sets this on every frame; the self-test's
	 * hardware-proved streams leave it clear so their word counts hold.
	 */
	int light_function_emit;
	/*
	 * ABI 1.43: the per-face polygon modes (WC3C_POLYGON_*), the same values
	 * the wc3c_cull_state of the frame carries.  They only shape the five
	 * vertex-mode words this block emits (wc3c_put_vertex_modes); zero is
	 * FILL, so an unaware caller keeps the pre-1.43 words.
	 */
	uint32_t polygon_front;
	uint32_t polygon_back;
	/*
	 * ABI 1.34 colour logic operations.  `logicop_rop` is the 4-bit X11 GX ROP
	 * code, which is also the low nibble of the GL enum -- use
	 * wc3c_logicop_from_gl() or the WC3C_ROP_* names below.
	 *
	 * `prev_logicop` exists for the same reason polygon stipple's does: there
	 * is no enable bit for this register, so the ROP stays live until something
	 * overwrites it, and a frame that simply stops emitting it would inherit
	 * the previous frame's operation.  The pair `logicop || prev_logicop` emits
	 * the register while it is live AND once more on the transition back off,
	 * which is what keeps every unrelated stream byte-identical.
	 *
	 * Blending is refused alongside it: the vendor emits no blend word at all
	 * while logic op is enabled, and GL says logic op wins.  A caller with both
	 * set must clear `blend`.
	 */
	int logicop;
	int prev_logicop;
	uint32_t logicop_rop;
	/*
	 * ABI 1.34 stencil test, ONE FACE (GL 1.3).  Codes are WC3C_STENCIL_*;
	 * `stencil_ref` and `stencil_value_mask` are 0..255, and the write mask is
	 * emitted as its own register so a caller may leave the planes read-only
	 * with `stencil_write_mask` 0.
	 *
	 * Unlike logic op this needs no transition form: geometry-mode bit 24 gates
	 * the whole unit and goes out in every frame, so the two registers are
	 * emitted only while the test is on -- exactly as the vendor does.
	 */
	int stencil;
	uint32_t stencil_func;		/* 0..7, same encoding as depth_func */
	uint32_t stencil_ref;
	uint32_t stencil_value_mask;
	uint32_t stencil_write_mask;
	uint32_t stencil_fail;
	uint32_t stencil_zfail;
	uint32_t stencil_zpass;
	/*
	 * Texturing is not fragment state, but the geometry-mode and vertex-mode
	 * registers are shared: every validator ORs its own target contribution
	 * into the same word.  This is zero while disabled or one of the exact
	 * WC3C texture vertex-mode values (0x60000 2D, 0x70000 3D, 0x30000 cube).
	 * The historical boolean value 1 remains an alias for 2D so existing
	 * portable probes keep producing their byte-identical stream.
	 * Carrying it here lets wc3c_emit_fragment_state and
	 * wc3c_emit_texture_state compose identical values, so the two blocks are
	 * order-independent and idempotent, exactly as the vendor's are.
	 */
	uint32_t texture;
	/*
	 * How many texture units are enabled: 0, 1 or 2.  Zero means "derive it
	 * from `texture`", which is what every pre-1.24 caller gets and is why
	 * their stream stays byte-identical.
	 *
	 * The vendor composes ONE vertex mode from every contribution and writes it
	 * in ONE place -- __TC3ValidateFunctions@00139acc, whose gates include the
	 * fragment validator's own dirty bit (`dwFragmentDirtyMask & 0x2000`), and
	 * whose two-unit term is `if (ef & 0x200) uVar6 |= 0x20`.  This emitter
	 * splits that word across the texture and fragment blocks, so BOTH must
	 * recompose the same value or whichever goes out last wins: a fragment
	 * block that omitted 0x20 would drop the two-unit routine on the floor, and
	 * the kernel refuses it outright (`!!(vertex_mode & 0x20) !=
	 * (validation->texture_units == 2)` in wc_check_cmd_entry).
	 */
	uint32_t texture_units;
	/*
	 * GL_SCISSOR_TEST.  `scissor_min`/`scissor_max` are the two packed
	 * hardware words for bank-0x63 registers 3 and 4, already in TARGET
	 * device coordinates with INCLUSIVE bounds:
	 *
	 *	min = (y0 << 16) | (x0 & 0xffff)
	 *	max = (y1 << 16) | (x1 & 0xffff)
	 *
	 * Device y is bottom-origin, the same space the hardware viewport maps
	 * NDC into; the caller owns the framebuffer->target transform because
	 * only it knows the client's y orientation.  Producer for the encoding
	 * and for geometry-mode bit 0x00100000 is the vendor's
	 * __CGValidateFragmentRegisters@00100fb3; see
	 * See docs/10-fragment-pipeline.md section 10.11.
	 */
	int scissor;
	uint32_t scissor_min;
	uint32_t scissor_max;
	/*
	 * ABI 1.81: one unit with texgen or a live texture matrix -- the
	 * vertex-state mask's complex bit 0x80, so the packed-vertex selector
	 * is table[mask | 0x40] = 0x21 whatever the target.  Only the fog block
	 * reads it (it re-emits the selector the texture block chose).
	 */
	int complex_texcoord;
};

/*
 * Backface culling and the front-face winding (ABI 1.16).
 *
 * Transcribed from __TC3ValidateGeometry@001375b6, which is the only producer of
 * the three packets involved:
 *
 *	0x1c012801  dwCullControl
 *	0x1c811003  dwTriangleVertex{0,1,2}Function
 *	0x1c014001  dwPackedTriangleFunctions
 *
 * `front_ccw` is the winding in the HARDWARE's device space, whose y axis is
 * bottom-origin -- the same space glFrontFace is defined in -- NOT Gallium's
 * y-down framebuffer space.  The caller owns that conversion because only it
 * knows the render target's orientation.
 *
 * GL_FRONT_AND_BACK is deliberately not expressible: the vendor's triangle
 * functions special-case only GL_FRONT (0x404) and GL_BACK (0x405), and what
 * it does for GL_FRONT_AND_BACK was not traced.  A caller that means "cull
 * everything" must drop the draw itself.
 */
/*
 * ABI 1.43: glPolygonMode per face.  The same facing convention as culling
 * (front_ccw above), because the hardware classifies the face once for both.
 * Zero is FILL so a zero-initialised state is the pre-1.43 stream.
 */
#define WC3C_POLYGON_FILL		0u
#define WC3C_POLYGON_LINE		1u
#define WC3C_POLYGON_POINT		2u

struct wc3c_cull_state {
	int enabled;		/* GL_CULL_FACE */
	int cull_front;		/* glCullFace(GL_FRONT); otherwise GL_BACK */
	int front_ccw;		/* glFrontFace(GL_CCW) in hardware device space */
	uint32_t polygon_front;	/* WC3C_POLYGON_* for front-facing polygons */
	uint32_t polygon_back;	/* WC3C_POLYGON_* for back-facing polygons */
	int two_sided_light;	/* ABI 1.48: GL_LIGHT_MODEL_TWO_SIDE */
	/*
	 * ABI 1.78: point smoothing under a GL_POINT face selects
	 * vertex-state mask bit 0x40 (__TC3ValidateFunctions@00139acc), whose
	 * rows 0x40..0x47 are the cull octet -- the smooth point geometry comes
	 * from that routine class.  On the ordinary routine the face draws
	 * one-pixel points (measured, glwcpoly pointsmooth).
	 */
	int smooth_point_class;
};

static inline int wc3c_polygon_two_sided(const struct wc3c_cull_state *cull)
{
	return cull && cull->polygon_front != cull->polygon_back;
}

/* Either face draws edges / vertices instead of filling. */
static inline int wc3c_polygon_has(const struct wc3c_cull_state *cull,
				   uint32_t mode)
{
	return cull && (cull->polygon_front == mode ||
			cull->polygon_back == mode);
}

/*
 * The per-face vertex-mode term, __TC3ValidateFunctions@00139acc after the
 * texture/fog terms: GL_FILL 0x1b02 ORs 2, GL_LINE 0x1b01 ORs 0x800001,
 * GL_POINT 0x1b00 ORs 0x800000.
 */
static inline uint32_t wc3c_polygon_term(uint32_t mode)
{
	return mode == WC3C_POLYGON_LINE ? WC_TC_VERTEX_MODE_LINE :
	       mode == WC3C_POLYGON_POINT ? WC_TC_VERTEX_MODE_POINT : WC_TC_VERTEX_MODE_FILL;
}

static inline uint32_t wc3c_cull_control(const struct wc3c_cull_state *cull)
{
	uint32_t base;

	/*
	 * __TC3ValidateGeometry@001375b6 (00137de4..): dwCullControl is 0 only
	 * with culling off, no two-sided lighting AND equal polygon modes.
	 * Otherwise the front-face base, then the cull selector, or 0x100 when
	 * culling is off (0x300 with two-sided lighting, which this client has
	 * not) -- differing polygon modes need the facing computed even though
	 * nothing is culled.
	 */
	if (!cull || (!cull->enabled && !wc3c_polygon_two_sided(cull) &&
		      !cull->two_sided_light))
		return 0;
	base = cull->front_ccw ? WC_TC_CULL_CCW : WC_TC_CULL_CW;
	if (cull->two_sided_light)
		base |= WC_TC_CULL_TWO_SIDED_LIGHT;		/* ABI 1.48: two-sided lighting */
	if (!cull->enabled)
		return base | WC_TC_CULL_DISABLED;
	return base | (cull->cull_front ? WC_TC_CULL_FRONT : WC_TC_CULL_BACK);
}

/* The three per-vertex triangle assembly functions, in stream order. */
static inline void wc3c_cull_triangle_functions(
	const struct wc3c_cull_state *cull, uint32_t fn[3])
{
	const int on = cull && cull->enabled;
	const int ccw = !cull || cull->front_ccw;
	const int cull_front = on && cull->cull_front;
	const int cull_back = on && !cull->cull_front;

	if (ccw) {
		fn[0] = cull_front ? 0xd2u : 0xd0u;
		fn[1] = fn[2] = cull_back ? 0xd3u : 0xd1u;
	} else {
		fn[0] = fn[2] = cull_back ? 0xd3u : 0xd1u;
		fn[1] = cull_front ? 0xd2u : 0xd0u;
	}
}

/* Vertex 0 at bit 0, vertex 2 at bit 3, vertex 1 at bit 6 -- the vendor's own
 * packing, and the reason the no-cull CCW default reads 0x48. */
static inline uint32_t wc3c_cull_packed_functions(const uint32_t fn[3])
{
	return (fn[0] & 3u) | ((fn[2] & 3u) << 3) | ((fn[1] & 3u) << 6);
}

/*
 * THE PER-FACE CULL FUNCTIONS, registers 38/39 (`0x1c413002`), and the third cull
 * mechanism this hardware has.
 *
 * __TC3ValidateSystem@0013738c composes them:
 *
 *     base = (dwVertexOutputFunction == 0xbe) ? 0xc5 : 0xc4;   textured : not
 *     glimFrontFace == GL_CW:  front = (cull && mode == GL_FRONT) ? 0xc6 : base;
 *                              back  = (cull && mode == GL_BACK)  ? 0xc6 : base;
 *     glimFrontFace == GL_CCW: back  = (cull && mode == GL_FRONT) ? 0xc6 : base;
 *                              front = (cull && mode == GL_BACK)  ? 0xc6 : base;
 *     emit { 0x1c413002, front, back }
 *
 * 0xc6 is DISCARD THIS FACE, measured: with 0xc6 in both slots a two-unit draw
 * paints nothing at all, and with it in one slot exactly that winding vanishes
 * (wc3dmultitex `cull`).
 *
 * WHY THIS EXISTS AS A SEPARATE HELPER, and why the single-unit stream does not
 * use it.  Measured on hardware, same geometry and same state block:
 *
 *   one unit,  routine 0x1b   culls, and the 0xc6 packet makes NO difference
 *   two units, routine 0x22   does NOT cull on its own; 0xc6 is what culls
 *   two units, routine 0x20   does not cull even WITH 0xc6
 *
 * So the one-unit cull routines carry the test inside the microcode, the two-unit
 * one consults this register, and both the routine and the register are required.
 * Emitting 0xc6 on the single-unit path would be harmless but would change every
 * byte-identical stream this driver has proved, so it is deliberately not done.
 *
 * `front_ccw` is this client's device-space flag, which is the INVERSE of the
 * vendor's glimFrontFace (see wc3c_cull_control, where front_ccw picks the
 * vendor's GL_CW word).  Substituting it into the rule above collapses to: the
 * front slot takes 0xc6 when front_ccw and cull_front agree, the back slot when
 * they differ -- and that is the assignment the hardware run confirmed, the other
 * one culling the wrong face.
 */
/*
 * The per-face cull functions, registers 38/39 (docs/09-geometry-engine.md
 * section 9.6.4).  __TC3ValidateSystem@001370a8's base is literally
 * `dwVertexOutputFunction == 0xbe ? 0xc5 : 0xc4`, and 0xbe is the textured,
 * UNLIT, UNFOGGED output function (0xbc + 2*textured + (lit || fog)), so a
 * lit or fogged textured face takes 0xc4.  `lit_or_fog` carries that term.
 */
static inline void wc3c_cull_functions_out(const struct wc3c_cull_state *cull,
					   int textured, int lit_or_fog,
					   uint32_t fn[2])
{
	uint32_t base = textured && !lit_or_fog ? 0xc5u : 0xc4u;

	fn[0] = fn[1] = base;
	if (!cull || !cull->enabled)
		return;
	if (!cull->front_ccw == !cull->cull_front)
		fn[0] = WC_TC_CULL_FN_DISCARD;		/* front */
	else
		fn[1] = WC_TC_CULL_FN_DISCARD;		/* back */
}

/* The unlit, unfogged form: the base the texture term alone selects. */
static inline void wc3c_cull_functions(const struct wc3c_cull_state *cull,
				       int textured, uint32_t fn[2])
{
	wc3c_cull_functions_out(cull, textured, 0, fn);
}

/*
 * The execution function this cull/texture combination selects.
 *
 * `textured` is really vertex-state mask bit VALUE 4, which
 * __TC3ValidateFunctions sets for `(ef & 0x300) || bFogEnabled` -- so a caller
 * with fog enabled must pass true here even with no texture, or it selects the
 * unfogged routine and the fog output never happens.
 */
static inline uint32_t wc3c_cull_exec_function(const struct wc3c_cull_state *c,
					       int textured)
{
	/*
	 * ABI 1.43: differing polygon modes set vertex-state mask bit 0x20,
	 * and __TC3VertexFunctionTable's rows 0x20..0x3f are its cull rows
	 * (bytes read: 1a 1a 1c 1e 1b 1b 1d 1f) -- the routine that classifies
	 * the face is the one that can apply a per-face mode.
	 */
	if (!c || (!c->enabled && !wc3c_polygon_two_sided(c) &&
		   !c->smooth_point_class))
		return WC3C_EXEC_FUNCTION;
	return textured ? WC3C_EXEC_FUNCTION_CULL_TEX : WC3C_EXEC_FUNCTION_CULL;
}

/*
 * Fixed-function primitive raster state recovered from the RHEL3 producer.
 * `primitive` is one WC3C_PRIMITIVE_* value and `flatshade` applies to every
 * primitive.  Triangle streams ignore the remaining point/line fields.
 */
struct wc3c_primitive_raster_state {
	uint32_t primitive;
	float point_size;
	float line_width;
	uint32_t line_stipple_factor;
	uint32_t line_stipple_pattern;
	int flatshade;
	int point_smooth;
	int line_smooth;
	int line_stipple;
	/*
	 * ABI 1.78: a triangle draw with a GL_POINT polygon face under
	 * GL_POINT_SMOOTH.  __TC3ValidateFunctions@00139acc moves the raster
	 * output base to 0xb5 for it (0xb6 is smooth GL_POINTS) and clip output
	 * word 1 to 0x9c, keeping word 2 the table row; the point packet takes
	 * the smooth diameter cap (__TC3ValidateRasterization@00138a5a).  Set by
	 * the client, read by both emitters below.
	 */
	int smooth_point_face;
};

#define WC3C_RASTER_OUTPUT_SMOOTH_POINT_FACE	0xb5u
#define WC3C_CLIP_OUTPUT_SMOOTH_POINT_FACE	0x9cu

/*
 * __TC3ClipOutputFunctionsTable selectors for the bounded texture states.
 *
 * The table is uchar[64], not the 16 bytes an earlier transcription recorded.
 * __TC3ValidateFunctions@00139acc assembles the index as base 1, | 4 when any
 * unit is enabled, | 0x20 when unit 1 is enabled, | 8 for GL_FLAT:
 *
 *   index 1    -> 0x8f   untextured smooth      index 9    -> 0x92  flat
 *   index 5    -> 0x91   one unit  smooth       index 13   -> 0x93  flat
 *   index 0x25 -> 0x96   two units smooth       index 0x2d -> 0x97  flat
 */
static inline uint32_t wc3c_clip_output_function_units(
	const struct wc3c_primitive_raster_state *raster, int textured,
	uint32_t units)
{
	if (units > 1u)
		return raster && raster->flatshade ? WC_TC_CLIP_OUTPUT_FN_TWO_UNITS_FLAT :
						     WC_TC_CLIP_OUTPUT_FN_TWO_UNITS;
	if (raster && raster->flatshade)
		return textured ? WC_TC_CLIP_OUTPUT_FN_TEXTURED_FLAT : WC_TC_CLIP_OUTPUT_FN_FLAT;
	return textured ? WC_TC_CLIP_OUTPUT_FN_TEXTURED : WC_TC_CLIP_OUTPUT_FN;
}

static inline uint32_t wc3c_clip_output_function(
	const struct wc3c_primitive_raster_state *raster, int textured)
{
	return wc3c_clip_output_function_units(raster, textured,
					       textured ? 1u : 0u);
}

static inline float wc3c_point_size(
	const struct wc3c_primitive_raster_state *raster)
{
	float size = raster ? raster->point_size : 1.0f;

	/* Also catches NaN: it is not greater than zero. */
	return size > 0.0f ? size : 1.0f;
}

/* Cougar encodes an integer diameter/width minus one in the low byte. */
static inline uint32_t wc3c_point_integer(float size)
{
	if (!(size > 0.0f) || size < 1.0f)
		return 1;
	if (size >= 255.5f)
		return 256;
	return (uint32_t)(size + 0.5f);
}

static inline uint32_t wc3c_line_integer(float width)
{
	uint32_t hundredths;
	float quantized;

	if (!(width > 0.0f))
		return 1;
	if (width >= 255.5f)
		return 256;
	hundredths = (uint32_t)(width * 100.0f);
	quantized = (float)hundredths * 0.01f;
	if (quantized < 1.0f)
		return 1;
	return (uint32_t)(quantized + 0.5f);
}

static inline uint32_t wc3c_point_exec_function(
	const struct wc3c_primitive_raster_state *raster, uint32_t texcoords)
{
	/* Historical callers used true for the original ST2 layout. */
	if (texcoords == 1)
		texcoords = 2;
	if (!raster || !raster->point_smooth)
		return texcoords == 3 ? WC3C_EXEC_FUNCTION_STR :
			WC3C_EXEC_FUNCTION;
	if (texcoords == 3)
		return WC3C_EXEC_FUNCTION_STR_POINT;
	return texcoords ? WC3C_EXEC_FUNCTION_CULL_TEX :
		WC3C_EXEC_FUNCTION_CULL;
}

/*
 * Polygon offset (GL_POLYGON_OFFSET_FILL + glPolygonOffset), the AVP decal
 * bracket.  Semantics from docs/10-fragment-pipeline.md section 10.13:
 *  - the state is ARMED only when fill-offset is enabled AND the parameters
 *    are not both zero (__C3ValidateRasterizationRegisters@001032c4..e5);
 *  - the 0xb9/0x9b output routines are selected by armed AND factor != 1.0
 *    (the vendor's derived dwEnableFlags bit 0x80);
 *  - `prev_armed` tracks the Cougar polygon raster-mode register (7), which
 *    persists across submissions: the zeroed form must be sent on the
 *    armed -> disarmed transition or the hardware keeps offsetting.
 */
struct wc3c_polygon_offset_state {
	int fill_enabled;
	float factor;
	float units;		/* GL units; hardware word is trunc(units*256) */
	int prev_armed;
};

static inline int wc3c_polygon_offset_armed(
	const struct wc3c_polygon_offset_state *po)
{
	return po->fill_enabled && (po->factor != 0.0f || po->units != 0.0f);
}

/*
 * ABI 1.33: the polygon stipple.
 *
 * `mask` is already in WIRE form -- bit b of word r is the pixel at x = b of
 * pattern row r, and a set bit draws.  The caller does the conversion from
 * whatever its own API hands it, because only the caller knows the row order
 * and the bit order of its source; wc3c_polygon_stipple_wire_word below does
 * the bit half for a caller whose rows are MSB-first, which is what both GL's
 * unpacked bitmap and Gallium's pipe_poly_stipple are.
 *
 * `prev_enabled` tracks the persistent Cougar register, exactly like
 * wc3c_polygon_offset_state::prev_armed: register 7 survives a submission, so
 * the live -> dead transition has to be sent.
 */
struct wc3c_polygon_stipple_state {
	int enabled;
	int prev_enabled;
	int smooth;
	int prev_smooth;
	uint32_t mask[32];
};

/*
 * One row of an MSB-first 32-bit stipple row (bit 31 = x 0) turned into the
 * wire word (bit 0 = x 0).  This is exactly ogl_ifb_reverse_bits@0016e868 in
 * Solaris 9's oglSUNWjfb.so.7, which reverses the bits of each of the four
 * bytes through a table and reassembles them least-significant byte first --
 * a full 32-bit reversal -- and it is also what RHEL3 arrives at by the other
 * route, bit-reversing each byte on unpack (__glUnpackImage@0009055c) and
 * reading the little-endian word back.
 */
static inline uint32_t wc3c_polygon_stipple_wire_word(uint32_t msb_first_row)
{
	uint32_t v = msb_first_row;

	v = ((v & 0x55555555u) << 1) | ((v >> 1) & 0x55555555u);
	v = ((v & 0x33333333u) << 2) | ((v >> 2) & 0x33333333u);
	v = ((v & 0x0f0f0f0fu) << 4) | ((v >> 4) & 0x0f0f0f0fu);
	v = ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu);
	return (v << 16) | (v >> 16);
}

/*
 * An all-ones mask draws every fragment, so it is not a stipple at all.  Both
 * vendor validators test all 32 words against 0xffffffff and take the disabled
 * arm when they match, which is why the kernel's bootstrap frame ships 32 words
 * of 0xffffffff as its "no stipple" default.
 */
static inline int wc3c_polygon_stipple_live(
	const struct wc3c_polygon_stipple_state *stip)
{
	unsigned i;

	if (!stip || !stip->enabled)
		return 0;
	for (i = 0; i < 32; i++)
		if (stip->mask[i] != 0xffffffffu)
			return 1;
	return 0;
}

/*
 * The Cougar polygon raster-mode register (7, CG_PLYGNCTRL), composed the way
 * __C3ValidateRasterizationRegisters@001032c4 composes it: the stipple field
 * and the polygon-offset armed bit are fields of ONE word. RHEL3 and Solaris
 * both compose polygon smoothing as 0x90000000 into the same register.
 */
static inline uint32_t wc3c_polygon_raster_mode(int stipple_live,
						int offset_armed,
						int smooth)
{
	return (stipple_live ? WC_CG_PLYGNCTRL_STIPPLE : 0u) |
	       (offset_armed ? WC_CG_PLYGNCTRL_POLYGON_OFFSET : 0u) |
	       (smooth ? WC_CG_PLYGNCTRL_POLYGON_SMOOTH : 0u);
}

/* Zero remains the historical 2D target so old zero-initialised state is safe. */
#define WC3C_TEX_TARGET_2D		0u
#define WC3C_TEX_TARGET_3D		1u
#define WC3C_TEX_TARGET_CUBE		2u

/*
 * Effective texture state for one canonical RGBA8 level on unit 0.  1D images
 * are lowered by userspace to a 2D image of height one.  3D uses one native
 * volume map; cube maps use six ordinary 2D maps in +X,-X,+Y,-Y,+Z,-Z order.
 *
 * `address` and `cube_address[]` are texture-memory addresses returned by
 * DRM_WILDCAT_TEX_ALLOC.  The kernel validates every address and extent against
 * its own live allocations before the frame is allowed onto the ring.
 */
/* Level slots the address header can name: bit 3 is slot 0, so 29 fit.  Capped
 * at 13, which covers a 4096-wide base level -- past what this hardware can
 * hold anyway. */
#define WC3C_TEX_MAX_LEVELS		13u

/*
 * GL_COMBINE (ARB_texture_env_combine) and its DOT3 functions
 * (ARB_texture_env_dot3), transcribed from __C3ValidateTexturing@001037d6's
 * envMode == 0x8570 arm (RHEL3 DRI); the unit's state is WCGLTextureUnitState
 * combineRgb +0xc0, aSourceRgb +0xc4, aOperandRgb +0xd0, flRgbScale +0xdc,
 * combineAlpha +0xe0, aSourceAlpha +0xe4, aOperandAlpha +0xf0, flAlphaScale
 * +0xfc.  docs/11-textures.md section 11.10.7.
 *
 * Each of the three arguments is a 9-bit control: its RGB source in [3:0], bit
 * 4 when the RGB operand reads the source's alpha, its alpha source in [8:5].
 * The combine word is 0x80000000 | arg0 | arg1 << 9 | arg2 << 18 -- the fixed
 * environments' words (wc3c_tex_env_words_unit) are the same layout.  The RGB and alpha words hold the function,
 * the scale and which operands are inverted (GL_ONE_MINUS_*); those come from a
 * decision tree per function, wc3c_tex_combine_operand_word(), not from
 * independent fields.
 */
#define WC3C_TEXENV_COMBINE		5u

#define WC3C_COMBINE_REPLACE		0u
#define WC3C_COMBINE_MODULATE		1u
#define WC3C_COMBINE_ADD		2u
#define WC3C_COMBINE_ADD_SIGNED		3u
#define WC3C_COMBINE_INTERPOLATE	4u
#define WC3C_COMBINE_SUBTRACT		5u
#define WC3C_COMBINE_DOT3_RGB		6u
#define WC3C_COMBINE_DOT3_RGBA		7u

/* The vendor's source selectors: GL_PREVIOUS 0, GL_PRIMARY_COLOR 0x8577 -> 1,
 * GL_CONSTANT 0x8576 -> 2, GL_TEXTURE 0x1702 -> 8 | unit, GL_TEXTUREn 8 | n. */
#define WC3C_COMBINE_SRC_PREVIOUS	0u
#define WC3C_COMBINE_SRC_PRIMARY	1u
#define WC3C_COMBINE_SRC_CONSTANT	2u
#define WC3C_COMBINE_SRC_TEXTURE0	8u
#define WC3C_COMBINE_SRC_TEXTURE1	9u

/* Operands.  RGB takes all four; alpha takes the two alpha ones. */
#define WC3C_COMBINE_OP_COLOR			0u
#define WC3C_COMBINE_OP_ONE_MINUS_COLOR		1u
#define WC3C_COMBINE_OP_ALPHA			2u
#define WC3C_COMBINE_OP_ONE_MINUS_ALPHA		3u

struct wc3c_tex_combine {
	uint8_t rgb_func;		/* WC3C_COMBINE_* */
	uint8_t alpha_func;		/* REPLACE .. SUBTRACT */
	uint8_t rgb_source[3];		/* WC3C_COMBINE_SRC_* */
	uint8_t alpha_source[3];
	uint8_t rgb_operand[3];		/* WC3C_COMBINE_OP_* */
	uint8_t alpha_operand[3];	/* _ALPHA or _ONE_MINUS_ALPHA */
	uint8_t rgb_scale;		/* 1, 2 or 4 */
	uint8_t alpha_scale;
};

struct wc3c_texture_state {
	uint32_t width;
	uint32_t height;
	uint32_t address;
	uint32_t depth;
	uint32_t cube_address[5];
	uint32_t target;
	int enabled;
	/*
	 * Whether texturing was effectively enabled in the state this stream is
	 * transitioning FROM.  It is not bookkeeping for its own sake: three of
	 * the geometry-side packets are emitted by the vendor only on a real
	 * transition, and sending them when nothing changed is what broke the
	 * first hardware attempt.  See wc3c_emit_texture_state.
	 */
	int prev_enabled;
	/* Previous register-166/GLC repeat mask.  Unlike the texcoord-function
	 * packets, the GLC packet also changes when an enabled sampler switches
	 * between REPEAT and a clamp mode. */
	uint32_t prev_wrap;
	/* WC3C_TEXFILTER_*, WC3C_TEXWRAP_*, WC3C_TEXENV_* and
	 * WC3C_TEX_BASE_* -- all zero means the original hardware-proved
	 * NEAREST/NEAREST, REPEAT/REPEAT, MODULATE over RGBA. */
	uint32_t min_filter;
	uint32_t mag_filter;
	uint32_t wrap_s;
	uint32_t wrap_t;
	uint32_t wrap_r;
	uint32_t border_color;
	uint32_t env_mode;
	uint32_t base_format;
	/*
	 * ABI 1.35.  GL_TEXTURE_ENV_COLOR, already packed by
	 * wc3c_pack_blend_color() -- __glColorToULONG@00105b14, which the vendor
	 * uses for this word, the blend colour and the border colour alike, is
	 * the same clamp-and-round with R in the low byte.
	 *
	 * Zero is what every stream sent before this field existed, and only
	 * WC3C_TEXENV_BLEND consumes it, so leaving it zero keeps a
	 * MODULATE/REPLACE stream byte-identical.
	 */
	uint32_t env_color;
	/* GL_COMBINE: the unit's combiner state, read when env_mode is
	 * WC3C_TEXENV_COMBINE (wc3c_tex_combine_words). */
	struct wc3c_tex_combine combine;
	/*
	 * ABI 1.92.  The map's textureMemoryFormat, the configuration word's
	 * bits [30:28] (WC3C_TEX_MEMORY_*): what the map was allocated as, from
	 * the DRI's __CGTextureInternalFormatTable@0022cac0 dwHardwareFormat.
	 * Zero is RGBA8 and RGB8, so every stream from before the field stays
	 * byte-identical.  The kernel requires it to match the allocation.
	 */
	uint32_t memory_format;
	/*
	 * The mip chain.  `levels` counts resident levels starting at level 0, so
	 * 0 and 1 both mean "base level only" and the pre-mipmap behaviour is the
	 * zero-initialised one.  `level_address[0]` is unused -- level 0's address
	 * is `address`, which every existing caller already sets -- and entry i
	 * carries level i for i >= 1.
	 *
	 * `min_lod`/`max_lod` are GL_TEXTURE_MIN_LOD/MAX_LOD already offset by the
	 * base level, the sum __CGValidateTexture forms before converting.  Equal
	 * values mean "no clamp" only because wc3c_tex_lod_clamp writes the open
	 * word for an inverted pair; an explicit fully-open request is
	 * min_lod = -31, max_lod = 31.
	 */
	uint32_t levels;
	uint32_t level_address[WC3C_TEX_MAX_LEVELS];
	float min_lod;
	float max_lod;
	/*
	 * ABI 1.96: GL_TEXTURE_LOD_BIAS_EXT (the unit's and the object's, as
	 * the state tracker sums them), packed by wc3c_tex_lod_bias_bits into
	 * the target-mode word.  Zero adds no bits.
	 */
	float lod_bias;
	/*
	 * ABI 1.50: texture-coordinate generation on the geometry engine, unit 0
	 * only.  `texgen_codes` packs the four per-coordinate function codes for
	 * registers 110..113 (S in bits [7:0] .. Q in bits [31:24]), each
	 * WC3C_TEXGEN_OFF / _OBJECT / _SPHERE / _NORMAL / _REFLECT; zero means texgen off
	 * (the field never carries four literal 0xa8s -- a fully pass-through
	 * draw is simply not a texgen draw).  `prev_texgen_codes` is what the
	 * previous state carried, so the off-transition can restore the
	 * no-texgen selectors once (the code registers themselves are inert
	 * under dwTexCoordFunction 0xa0, per the hardware bisect, but a stale
	 * register with no enable bit is exactly the class the logic-op leak
	 * came from, so they are restored anyway).
	 */
	uint32_t texgen_codes;
	uint32_t prev_texgen_codes;
	/*
	 * ABI 1.80: the GL_OBJECT_LINEAR planes (rows S, T, R, Q; read for the
	 * coordinates whose code is WC3C_TEXGEN_OBJECT) and the unit-0 texture
	 * matrix (row-major, as registers 94..109 take it), live when
	 * `texture_matrix_live` -- otherwise the identity goes out.  A live
	 * matrix is texgen state on its own: the vendor's complex class.
	 * `prev_texture_matrix_live` keys the restore exactly as
	 * `prev_texgen_codes` does.
	 */
	float texgen_planes[4][4];
	float texture_matrix[16];
	uint32_t texture_matrix_live;
	uint32_t prev_texture_matrix_live;
};

/* ABI 1.50 texgen function codes, __TC3ValidateTexturing@00138dc4's own values
 * for registers 110..113 (docs/09-geometry-engine.md section 9.16).  ABI 1.80
 * adds GL_OBJECT_LINEAR; an eye-linear plane is sent as an object plane with the
 * modelview folded in, so 0xaa is never emitted. */
#define WC3C_TEXGEN_OFF		0xa8u
#define WC3C_TEXGEN_OBJECT	0xa9u
#define WC3C_TEXGEN_SPHERE	0xabu
#define WC3C_TEXGEN_NORMAL	0xacu
#define WC3C_TEXGEN_REFLECT	0xadu

/*
 * Sampler selectors.  Like WC3C_BLEND_*, these are the HARDWARE codes, not GL
 * enums, so a zero-initialised wc3c_texture_state is NEAREST/NEAREST, REPEAT and
 * MODULATE -- exactly the bounded case that was hardware-proved first.
 *
 * Filters, from __CGValidateTexture@001007e0..0010080a: dwTargetModeWord bits
 * [10:8] are the min-filter code and bit [11] the mag-filter code.
 *   minFilter <  0x2700 -> __CGTextureMinFilterTable[minFilter & 1]
 *   minFilter >= 0x2700 -> __CGTextureMinFilterTable[2 + (minFilter & 3)]
 * with the table (read from 0x22df20) = {0, 0x100, 0x400, 0x500, 0x600, 0x700},
 * and __CGTextureMagFilterTable (0x22df38) = {0, 0x800} applied by
 * __C3ValidateTexturing under mask 0xfffff7ff.
 *
 * The four mipmap min-filters (0x400..0x700) are deliberately NOT exposed: this
 * driver has no mipmap upload path, so selecting one would sample levels that
 * were never loaded.
 */
#define WC3C_TEXFILTER_NEAREST		0u
#define WC3C_TEXFILTER_LINEAR		1u
/*
 * The four mipmap min-filters, in the vendor table's own order.  These indices
 * ARE __CGTextureMinFilterTable's, so the table below is a transcription rather
 * than a mapping of our own invention: GL's NEAREST_MIPMAP_NEAREST..
 * LINEAR_MIPMAP_LINEAR are 0x2700..0x2703, and __CGValidateTexture selects
 * table[2 + (minFilter & 3)] for them.
 */
#define WC3C_TEXFILTER_NEAREST_MIPMAP_NEAREST	2u
#define WC3C_TEXFILTER_LINEAR_MIPMAP_NEAREST	3u
#define WC3C_TEXFILTER_NEAREST_MIPMAP_LINEAR	4u
#define WC3C_TEXFILTER_LINEAR_MIPMAP_LINEAR	5u
#define WC3C_TEXFILTER_LAST			5u

/* dwTargetModeWord bits [10:8] for the min filter, [11] for the mag filter,
 * read from 0x22df20 / 0x22df38 (see the filter note above). */
static inline uint32_t wc3c_tex_min_filter_bits(uint32_t code)
{
	static const uint32_t table[6] = {
		0u, 0x100u, 0x400u, 0x500u, 0x600u, 0x700u,
	};

	return code <= WC3C_TEXFILTER_LAST ? table[code] : 0u;
}

/*
 * The LOD clamp register, exactly as __CGValidateTexture builds it.
 *
 * Each half is a signed 16-bit fixed-point LOD with 10 fractional bits,
 * saturating at +/-31.0: the constants at 0x0022c890 are 0.5 (the round-to-
 * nearest term), 31.0 and -31.0 (the limits) and 1024.0 (the scale), so 0x7c00
 * is +31.0 and 0x8400 is -31.0.  The maximum goes in the high half, the minimum
 * in the low half, and an inverted pair is written as the fully-open
 * 0x7c008400 -- which is also the value this driver emitted unconditionally
 * before mipmapping existed.
 */
#define WC3C_TEX_LOD_OPEN		WC_CG_TEX_LOD_OPEN

static inline uint32_t wc3c_tex_lod_fixed(float lod)
{
	if (lod < -31.0f)
		return WC_CG_TEX_LOD_MIN;		/* sign-extended -31.0 */
	if (lod > 31.0f)
		return WC_CG_TEX_LOD_MAX;
	return (uint32_t)(int32_t)(lod * 1024.0f + (lod < 0.0f ? -0.5f : 0.5f));
}

/*
 * The LOD bias field of the target-mode word, exactly as __CG3ComputeLODBias
 * @000f7082 builds dwLodBiasControlBits: the bias clamped to +-15.9375, times
 * 16 truncated toward zero, as a signed nine-bit S4.4 in bits [23:15].
 * __CGAddUsingTextureFrame@00101da6 ORs it into setupControl beside
 * dwTargetModeWord.  NaN contributes nothing.
 */
static inline uint32_t wc3c_tex_lod_bias_bits(float bias)
{
	int sixteenths;

	if (!(bias == bias))
		return 0;
	if (bias > 15.9375f)
		bias = 15.9375f;
	if (bias < -15.9375f)
		bias = -15.9375f;
	sixteenths = (int)(bias * 16.0f);	/* C truncates toward zero */
	return ((uint32_t)sixteenths & WC_CG_TEX_LOD_BIAS_MASK) << 15;
}

static inline uint32_t wc3c_tex_lod_clamp(float min_lod, float max_lod)
{
	uint32_t lo = wc3c_tex_lod_fixed(min_lod);
	uint32_t hi = wc3c_tex_lod_fixed(max_lod);

	if ((int32_t)(int16_t)(uint16_t)hi < (int32_t)(int16_t)(uint16_t)lo)
		return WC3C_TEX_LOD_OPEN;
	return (hi << 16) | (lo & 0xffffu);
}

/*
 * Wrap codes are __CGTextureWrapTable[wrap & 0xf] verbatim (read from 0x22ca80):
 * GL_CLAMP->1, GL_REPEAT->0, GL_CLAMP_TO_EDGE->2, GL_CLAMP_TO_BORDER->3.
 * __C3ValidateTexturing places them in the configuration word at shifts 16 (S),
 * 19 (T), 22 (R) and 25 (Q).  `border_color` carries the packed R-low-byte,
 * G<<8, B<<16, A<<24 value consumed when code 3 is selected.
 */
#define WC3C_TEXWRAP_REPEAT		0u
#define WC3C_TEXWRAP_CLAMP		1u
#define WC3C_TEXWRAP_CLAMP_TO_EDGE	2u
#define WC3C_TEXWRAP_CLAMP_TO_BORDER	3u

/*
 * Texture environment.  These base-format classes and exact triples come from
 * __C3ValidateTexturing's GL_MODULATE/GL_REPLACE switch.  The texture upload is
 * canonical RGBA8, but GL's fixed-function equation still depends on the
 * original A/RGB/L/LA/I base format; treating every decoded view as RGBA makes
 * an alpha-only texture multiply incoming RGB by zero.
 */
#define WC3C_TEXENV_MODULATE		0u
#define WC3C_TEXENV_REPLACE		1u
/*
 * ABI 1.35.  GL_BLEND -- env mode 0xbe2 in __C3ValidateTexturing's switch.
 * It is the first mode that reads `env_color`; the other two ignore it.
 */
#define WC3C_TEXENV_BLEND		2u
/*
 * ABI 1.68.  GL_ADD -- env mode 0x104 in the same switch.  The combine
 * equation is GL_MODULATE's for every base format; only the operand words
 * differ: 0x8281, the ADD operation, where GL_MODULATE has 0x21 -- in the RGB
 * word always, and in the alpha word over INTENSITY, the one base format whose
 * alpha GL adds.  Over GL_ALPHA it is the GL_MODULATE triple unchanged
 * (docs/11-textures.md section 11.10.2).
 */
#define WC3C_TEXENV_ADD			3u
/*
 * ABI 1.71.  GL_DECAL -- env mode 0x2101.  The vendor has arms for RGB and
 * RGBA only, the two base formats GL defines it for: over RGB it is the
 * GL_REPLACE RGB triple, over RGBA an equation of its own that interpolates
 * between the fragment and texel colours by the texel's alpha.
 */
#define WC3C_TEXENV_DECAL		4u

#define WC3C_TEX_BASE_RGBA		0u
#define WC3C_TEX_BASE_ALPHA		1u
#define WC3C_TEX_BASE_RGB		2u
#define WC3C_TEX_BASE_LUMINANCE		3u
#define WC3C_TEX_BASE_LUMINANCE_ALPHA	4u
#define WC3C_TEX_BASE_INTENSITY		5u

/*
 * ABI 1.24, per unit.  __C3ValidateTexturing builds each combine equation from
 * two truncating `<< 9` shifts whose pre-shift operands carry the unit index:
 *
 *   (unit | 0xffc00008) << 9              contributes unit << 9   and 0x1000
 *   (unit * 0x20 | 0xff800100) << 9       contributes unit << 14  and 0x20000
 *
 * so each 4-bit source selector holds the unit in its low two bits and bit 3
 * marks "the source is a texture".  Unit 1 therefore reads its OWN texture, and
 * the operand-control words carry no unit term at all.
 *
 * The one exception is the GL_REPLACE RGBA/LA/I arm, which the vendor writes
 * UNSHIFTED (`unit | 0x80000008 | unit*0x20 | 0x100`), putting the same two
 * fields at bits [1:0] and [5].  Transcribed, not rationalised.
 */
static inline int
wc3c_tex_env_words_unit(uint32_t env_mode, uint32_t base_format, uint32_t unit,
			uint32_t *combine, uint32_t *rgb_operand,
			uint32_t *alpha_operand)
{
	if (!combine || !rgb_operand || !alpha_operand ||
	    env_mode > WC3C_TEXENV_DECAL || unit > 1u)
		return 0;

	/*
	 * ABI 1.71, GL_DECAL: __C3ValidateTexturing's `envMode == 0x2101` arm.
	 * Over RGB it writes the GL_REPLACE RGB triple, which the shared arm
	 * below produces; over RGBA its own equation.  No other base format has
	 * an arm (GL leaves GL_DECAL undefined for them).
	 */
	if (env_mode == WC3C_TEXENV_DECAL) {
		switch (base_format) {
		case WC3C_TEX_BASE_RGB:
			env_mode = WC3C_TEXENV_REPLACE;
			break;
		case WC3C_TEX_BASE_RGBA:
			*combine = unit ? WC_CG_TEXCTRL_DECAL1 : WC_CG_TEXCTRL_DECAL0;
			*rgb_operand = WC_CG_TEXOP_ENV_DECAL;
			*alpha_operand = WC_CG_TEXOP_SOURCE0;
			return 1;
		default:
			return 0;
		}
	}

	/*
	 * ABI 1.68, GL_ADD: GL_MODULATE's equation for the base format with the
	 * ADD operand word.  GL_ADD over GL_ALPHA falls through to the shared
	 * GL_MODULATE arm below, as the vendor writes it.
	 */
	if (env_mode == WC3C_TEXENV_ADD) {
		switch (base_format) {
		case WC3C_TEX_BASE_RGB:
		case WC3C_TEX_BASE_LUMINANCE:
			*combine = unit ? WC_CG_TEXCTRL_RGB1 : WC_CG_TEXCTRL_RGB0;
			*rgb_operand = WC_CG_TEXOP_ADD;
			*alpha_operand = WC_CG_TEXOP_SOURCE0;
			return 1;
		case WC3C_TEX_BASE_RGBA:
		case WC3C_TEX_BASE_LUMINANCE_ALPHA:
			*combine = unit ? WC_CG_TEXCTRL_MODULATE1 : WC_CG_TEXCTRL_MODULATE0;
			*rgb_operand = WC_CG_TEXOP_ADD;
			*alpha_operand = WC_CG_TEXOP_MODULATE;
			return 1;
		case WC3C_TEX_BASE_INTENSITY:
			*combine = unit ? WC_CG_TEXCTRL_MODULATE1 : WC_CG_TEXCTRL_MODULATE0;
			*rgb_operand = WC_CG_TEXOP_ADD;
			*alpha_operand = WC_CG_TEXOP_ADD;
			return 1;
		case WC3C_TEX_BASE_ALPHA:
			break;		/* identical to GL_MODULATE */
		default:
			return 0;
		}
	}

	/*
	 * ABI 1.35, GL_BLEND: __C3ValidateTexturing's `envMode == 0xbe2` arm.
	 * Its ALPHA case is byte-for-byte the GL_MODULATE ALPHA case -- GL says
	 * so too, since GL_BLEND over a base format with no colour leaves RGB at
	 * the fragment colour and multiplies the alphas -- so it falls through
	 * to the shared arms below and only the three colour-bearing cases are
	 * special.  0x80000 is the extra term the vendor ORs in for LUMINANCE /
	 * RGB / LUMINANCE_ALPHA / RGBA and 0x1080000 for INTENSITY, on top of
	 * exactly the GL_MODULATE equation for the same format.
	 */
	if (env_mode == WC3C_TEXENV_BLEND) {
		switch (base_format) {
		case WC3C_TEX_BASE_RGB:
		case WC3C_TEX_BASE_LUMINANCE:
			*combine = unit ? WC_CG_TEXCTRL_BLEND_RGB1 : WC_CG_TEXCTRL_BLEND_RGB0;
			*rgb_operand = WC_CG_TEXOP_ENV_BLEND;
			*alpha_operand = WC_CG_TEXOP_SOURCE0;
			return 1;
		case WC3C_TEX_BASE_RGBA:
		case WC3C_TEX_BASE_LUMINANCE_ALPHA:
			*combine = unit ? WC_CG_TEXCTRL_BLEND_RGBA1 : WC_CG_TEXCTRL_BLEND_RGBA0;
			*rgb_operand = WC_CG_TEXOP_ENV_BLEND;
			*alpha_operand = WC_CG_TEXOP_MODULATE;
			return 1;
		case WC3C_TEX_BASE_INTENSITY:
			*combine = unit ? WC_CG_TEXCTRL_BLEND_INTENSITY1 : WC_CG_TEXCTRL_BLEND_INTENSITY0;
			*rgb_operand = WC_CG_TEXOP_ENV_BLEND;
			*alpha_operand = WC_CG_TEXOP_ENV_BLEND;
			return 1;
		case WC3C_TEX_BASE_ALPHA:
			break;		/* identical to GL_MODULATE */
		default:
			return 0;
		}
	}

	switch (base_format) {
	case WC3C_TEX_BASE_ALPHA:
		*combine = unit ? WC_CG_TEXCTRL_ALPHA1 : WC_CG_TEXCTRL_ALPHA0;
		*rgb_operand = WC_CG_TEXOP_SOURCE0;
		*alpha_operand = env_mode == WC3C_TEXENV_REPLACE ?
			WC_CG_TEXOP_SOURCE1 : WC_CG_TEXOP_MODULATE;
		break;
	case WC3C_TEX_BASE_RGB:
	case WC3C_TEX_BASE_LUMINANCE:
		*combine = unit ? WC_CG_TEXCTRL_RGB1 : WC_CG_TEXCTRL_RGB0;
		*rgb_operand = env_mode == WC3C_TEXENV_REPLACE ?
			WC_CG_TEXOP_SOURCE1 : WC_CG_TEXOP_MODULATE;
		*alpha_operand = WC_CG_TEXOP_SOURCE0;
		break;
	case WC3C_TEX_BASE_RGBA:
	case WC3C_TEX_BASE_LUMINANCE_ALPHA:
	case WC3C_TEX_BASE_INTENSITY:
		if (env_mode == WC3C_TEXENV_REPLACE) {
			*combine = unit ? WC_CG_TEXCTRL_REPLACE1 : WC_CG_TEXCTRL_REPLACE0;
			*rgb_operand = WC_CG_TEXOP_SOURCE0;
			*alpha_operand = WC_CG_TEXOP_SOURCE0;
		} else {
			*combine = unit ? WC_CG_TEXCTRL_MODULATE1 : WC_CG_TEXCTRL_MODULATE0;
			*rgb_operand = WC_CG_TEXOP_MODULATE;
			*alpha_operand = WC_CG_TEXOP_MODULATE;
		}
		break;
	default:
		return 0;
	}
	return 1;
}

static inline int
wc3c_tex_env_words(uint32_t env_mode, uint32_t base_format,
		   uint32_t *combine, uint32_t *rgb_operand,
		   uint32_t *alpha_operand)
{
	return wc3c_tex_env_words_unit(env_mode, base_format, 0, combine,
				       rgb_operand, alpha_operand);
}

static inline int
wc3c_tex_env_words_valid_unit(uint32_t combine, uint32_t rgb_operand,
			      uint32_t alpha_operand, uint32_t unit)
{
	uint32_t alpha_only = unit ? WC_CG_TEXCTRL_ALPHA1 : WC_CG_TEXCTRL_ALPHA0;
	uint32_t rgb_only = unit ? WC_CG_TEXCTRL_RGB1 : WC_CG_TEXCTRL_RGB0;
	uint32_t modulate = unit ? WC_CG_TEXCTRL_MODULATE1 : WC_CG_TEXCTRL_MODULATE0;
	uint32_t replace = unit ? WC_CG_TEXCTRL_REPLACE1 : WC_CG_TEXCTRL_REPLACE0;
	/* ABI 1.35, the GL_BLEND arms; GL_BLEND over GL_ALPHA is `alpha_only`
	 * with the modulate operands and is already covered above. */
	uint32_t blend_rgb = unit ? WC_CG_TEXCTRL_BLEND_RGB1 : WC_CG_TEXCTRL_BLEND_RGB0;
	uint32_t blend_rgba = unit ? WC_CG_TEXCTRL_BLEND_RGBA1 : WC_CG_TEXCTRL_BLEND_RGBA0;
	uint32_t blend_intensity = unit ? WC_CG_TEXCTRL_BLEND_INTENSITY1 : WC_CG_TEXCTRL_BLEND_INTENSITY0;

	/* ABI 1.68, the GL_ADD arms: GL_MODULATE's equations with the ADD
	 * operand word 0x8281.  GL_ADD over GL_ALPHA is `alpha_only` with the
	 * modulate operands, already covered. */
	if (rgb_operand == WC_CG_TEXOP_ADD)
		return (combine == rgb_only && alpha_operand == WC_CG_TEXOP_SOURCE0) ||
		       (combine == modulate &&
			(alpha_operand == WC_CG_TEXOP_MODULATE ||
			 alpha_operand == WC_CG_TEXOP_ADD));

	/* ABI 1.71, the GL_DECAL RGBA arm; over RGB it is GL_REPLACE's. */
	if (rgb_operand == WC_CG_TEXOP_ENV_DECAL)
		return combine == (unit ? WC_CG_TEXCTRL_DECAL1 : WC_CG_TEXCTRL_DECAL0) &&
		       alpha_operand == WC_CG_TEXOP_SOURCE0;

	return (combine == alpha_only && rgb_operand == WC_CG_TEXOP_SOURCE0 &&
		(alpha_operand == WC_CG_TEXOP_MODULATE ||
		 alpha_operand == WC_CG_TEXOP_SOURCE1)) ||
	       (combine == rgb_only && alpha_operand == WC_CG_TEXOP_SOURCE0 &&
		(rgb_operand == WC_CG_TEXOP_MODULATE || rgb_operand == WC_CG_TEXOP_SOURCE1)) ||
	       (combine == modulate && rgb_operand == WC_CG_TEXOP_MODULATE &&
		alpha_operand == WC_CG_TEXOP_MODULATE) ||
	       (combine == replace && rgb_operand == WC_CG_TEXOP_SOURCE0 &&
		alpha_operand == WC_CG_TEXOP_SOURCE0) ||
	       (combine == blend_rgb && rgb_operand == WC_CG_TEXOP_ENV_BLEND &&
		alpha_operand == WC_CG_TEXOP_SOURCE0) ||
	       (combine == blend_rgba && rgb_operand == WC_CG_TEXOP_ENV_BLEND &&
		alpha_operand == WC_CG_TEXOP_MODULATE) ||
	       (combine == blend_intensity && rgb_operand == WC_CG_TEXOP_ENV_BLEND &&
		alpha_operand == WC_CG_TEXOP_ENV_BLEND);
}

static inline int
wc3c_tex_env_words_valid(uint32_t combine, uint32_t rgb_operand,
			 uint32_t alpha_operand)
{
	return wc3c_tex_env_words_valid_unit(combine, rgb_operand,
					     alpha_operand, 0);
}

static inline int wc3c_tex_combine_source_valid(uint32_t source)
{
	return source == WC3C_COMBINE_SRC_PREVIOUS ||
	       source == WC3C_COMBINE_SRC_PRIMARY ||
	       source == WC3C_COMBINE_SRC_CONSTANT ||
	       source == WC3C_COMBINE_SRC_TEXTURE0 ||
	       source == WC3C_COMBINE_SRC_TEXTURE1;
}

/*
 * The RGB or alpha word of one function: `scale` is 1, 2 or 4 and `inverted`
 * has bit i set when argument i's operand is a GL_ONE_MINUS_* one.  Verbatim
 * from the arm's per-function branches, which compare the scale against the
 * doubles 1.0, 2.0 and 4.0 (_2il0floatpacket.15, .13 and .17).  The DOT3
 * functions ignore both: the vendor writes 0x302d0021 whatever they are.
 * 0 for a function the arm has no branch for.
 */
static inline uint32_t wc3c_tex_combine_operand_word(uint32_t func,
						     uint32_t scale,
						     uint32_t inverted)
{
	const int inv0 = (inverted & 1u) != 0;
	const int inv1 = (inverted & 2u) != 0;
	const int inv2 = (inverted & 4u) != 0;
	uint32_t w, base;

	if (scale != 1u && scale != 2u && scale != 4u)
		return 0;
	switch (func) {
	case WC3C_COMBINE_REPLACE:
		if (scale == 1u)
			return inv0 ? WC_CG_TEXOP_REPLACE_INV0 : WC_CG_TEXOP_SOURCE0;
		if (scale == 2u)
			return inv0 ? WC_CG_TEXOP_REPLACE_SCALE2_INV0 : WC_CG_TEXOP_REPLACE_SCALE2;
		return inv0 ? WC_CG_TEXOP_REPLACE_SCALE4_INV0 : WC_CG_TEXOP_REPLACE_SCALE4;
	case WC3C_COMBINE_MODULATE:
		if (scale == 1u)
			return (inv0 ? WC_CG_TEXOP_MODULATE_INV0 : WC_CG_TEXOP_MODULATE) |
			       (inv1 ? WC_CG_TEXOP_MODULATE_INV1 : 0u);
		base = scale == 2u ? (inv0 ? WC_CG_TEXOP_MODULATE_INV0 : WC_CG_TEXOP_MODULATE) :
				     (inv0 ? WC_CG_TEXOP_MODULATE_SCALE4_INV0 : WC_CG_TEXOP_MODULATE_SCALE4);
		return base | (inv1 ? WC_CG_TEXOP_MODULATE_SCALED_INV1 : WC_CG_TEXOP_MODULATE_SCALED);
	case WC3C_COMBINE_ADD:
	case WC3C_COMBINE_SUBTRACT: {
		/* GL_SUBTRACT is GL_ADD's tree with 0x9281 for 0x8281. */
		const uint32_t sub = func == WC3C_COMBINE_SUBTRACT ? WC_CG_TEXOP_SUBTRACT_TERM : 0u;

		if (scale > 2u) {
			base = (inv0 ? WC_CG_TEXOP_ADD_SCALE4_INV0 : WC_CG_TEXOP_ADD_SCALE4) | sub;
			w = base | (inv1 ? WC_CG_TEXOP_ADD_SCALE4_INV1 : WC_CG_TEXOP_ADD_SCALE4_TERM);
		} else {
			base = (inv0 ? WC_CG_TEXOP_ADD_INV0 : WC_CG_TEXOP_ADD) | sub;
			w = inv1 ? base | WC_CG_TEXOP_ADD_INV1 : base;
		}
		return scale >= 2u ? w | WC_CG_TEXOP_ADD_SCALED : w;
	}
	case WC3C_COMBINE_ADD_SIGNED:
		w = !inv1 ? WC_CG_TEXOP_ADD : inv0 ? WC_CG_TEXOP_SIGNED_INV01 : WC_CG_TEXOP_SIGNED_INV1;
		w |= !inv0 ? WC_CG_TEXOP_SIGNED_TERM : inv1 ? WC_CG_TEXOP_SIGNED_INV01_TERM : WC_CG_TEXOP_SIGNED_INV0_TERM;
		if (scale == 1u)
			w |= WC_CG_TEXOP_SIGNED_SCALE1;
		else if (scale == 4u)
			w |= WC_CG_TEXOP_ADD_SCALED;
		return w;
	case WC3C_COMBINE_INTERPOLATE:
		if (scale == 1u)
			w = (inv0 ? WC_CG_TEXOP_INTERPOLATE_INV0 : WC_CG_TEXOP_INTERPOLATE) |
			    (inv1 ? WC_CG_TEXOP_INTERPOLATE_INV1 : 0u);
		else
			w = (inv0 ? WC_CG_TEXOP_INTERPOLATE_SCALED_INV0 : WC_CG_TEXOP_INTERPOLATE_SCALED) |
			    (inv1 ? WC_CG_TEXOP_INTERPOLATE_SCALED_INV1 : WC_CG_TEXOP_INTERPOLATE_SCALED_TERM);
		if (scale > 2u)
			return w | (inv2 ? WC_CG_TEXOP_INTERPOLATE_SCALE4_INV2 : WC_CG_TEXOP_INTERPOLATE_SCALE4);
		return w | (inv2 ? WC_CG_TEXOP_INTERPOLATE_INV2 : WC_CG_TEXOP_INTERPOLATE_TERM);
	case WC3C_COMBINE_DOT3_RGB:
	case WC3C_COMBINE_DOT3_RGBA:
		return WC_CG_TEXOP_DOT3;
	default:
		return 0;
	}
}

/* Is `word` an RGB or alpha word the arm can write -- for some function, scale
 * and operand inversion?  What the kernel validator accepts. */
static inline int wc3c_tex_combine_operand_word_valid(uint32_t word)
{
	static const uint32_t scales[3] = { 1u, 2u, 4u };
	uint32_t func, s, inv;

	for (func = WC3C_COMBINE_REPLACE; func <= WC3C_COMBINE_DOT3_RGBA; func++)
		for (s = 0; s < 3u; s++)
			for (inv = 0; inv < 8u; inv++)
				if (word && word ==
				    wc3c_tex_combine_operand_word(func, scales[s], inv))
					return 1;
	return 0;
}

/*
 * The three stage words of a GL_COMBINE unit.  0 if the state is not one the
 * arm writes.  Arguments a function does not read are still encoded, as the
 * vendor encodes all three from the GL state; a caller that knows only the
 * arguments a function reads gives the others GL's defaults (sources TEXTURE,
 * PREVIOUS, CONSTANT; RGB operands COLOR, COLOR, ALPHA; alpha operands ALPHA).
 */
static inline int wc3c_tex_combine_words(const struct wc3c_tex_combine *c,
					 uint32_t *combine,
					 uint32_t *rgb_word,
					 uint32_t *alpha_word)
{
	uint32_t ctrl[3], rgb_inv = 0, alpha_inv = 0, i;

	if (!c || !combine || !rgb_word || !alpha_word ||
	    c->rgb_func > WC3C_COMBINE_DOT3_RGBA ||
	    c->alpha_func > WC3C_COMBINE_SUBTRACT)
		return 0;
	for (i = 0; i < 3u; i++) {
		if (!wc3c_tex_combine_source_valid(c->rgb_source[i]) ||
		    !wc3c_tex_combine_source_valid(c->alpha_source[i]) ||
		    c->rgb_operand[i] > WC3C_COMBINE_OP_ONE_MINUS_ALPHA ||
		    (c->alpha_operand[i] != WC3C_COMBINE_OP_ALPHA &&
		     c->alpha_operand[i] != WC3C_COMBINE_OP_ONE_MINUS_ALPHA))
			return 0;
		ctrl[i] = c->rgb_source[i] |
			  (c->rgb_operand[i] >= WC3C_COMBINE_OP_ALPHA ? 0x10u : 0u) |
			  (uint32_t)c->alpha_source[i] << 5;
		if (c->rgb_operand[i] == WC3C_COMBINE_OP_ONE_MINUS_COLOR ||
		    c->rgb_operand[i] == WC3C_COMBINE_OP_ONE_MINUS_ALPHA)
			rgb_inv |= 1u << i;
		if (c->alpha_operand[i] == WC3C_COMBINE_OP_ONE_MINUS_ALPHA)
			alpha_inv |= 1u << i;
	}
	*combine = WC_CG_TEX_COMBINE_ENABLE | ctrl[0] | ctrl[1] << 9 | ctrl[2] << 18;
	*rgb_word = wc3c_tex_combine_operand_word(c->rgb_func, c->rgb_scale,
						  rgb_inv);
	/* GL_DOT3_RGBA: the arm copies the RGB word into the alpha one and
	 * never reads GL_COMBINE_ALPHA. */
	*alpha_word = c->rgb_func == WC3C_COMBINE_DOT3_RGBA ? *rgb_word :
		      wc3c_tex_combine_operand_word(c->alpha_func,
						    c->alpha_scale, alpha_inv);
	return *rgb_word && *alpha_word;
}

/* Can a combine word come out of wc3c_tex_combine_words() for a draw with
 * `units` texture units bound?  A texture source names a bound unit. */
static inline int wc3c_tex_combine_word_valid(uint32_t combine, uint32_t units)
{
	uint32_t i;

	if ((combine & WC_CG_TEX_COMBINE_HEADER_MASK) != WC_CG_TEX_COMBINE_ENABLE)
		return 0;
	for (i = 0; i < 3u; i++) {
		const uint32_t ctrl = (combine >> (9u * i)) & WC_CG_TEX_COMBINE_SOURCE_MASK;
		const uint32_t rgb = ctrl & 0xfu, alpha = ctrl >> 5;

		if (!wc3c_tex_combine_source_valid(rgb) ||
		    !wc3c_tex_combine_source_valid(alpha) ||
		    ((rgb == WC3C_COMBINE_SRC_TEXTURE1 ||
		      alpha == WC3C_COMBINE_SRC_TEXTURE1) && units < 2u))
			return 0;
	}
	return 1;
}

/* The three stage words for texture unit `unit` of a draw with `units` units
 * bound: a fixed environment's vendor triple, or GL_COMBINE's. */
static inline int wc3c_tex_unit_env_words(const struct wc3c_texture_state *tex,
					  uint32_t unit, uint32_t units,
					  uint32_t *combine,
					  uint32_t *rgb_operand,
					  uint32_t *alpha_operand)
{
	if (tex->env_mode != WC3C_TEXENV_COMBINE)
		return wc3c_tex_env_words_unit(tex->env_mode, tex->base_format,
					       unit, combine, rgb_operand,
					       alpha_operand);
	return wc3c_tex_combine_words(&tex->combine, combine, rgb_operand,
				      alpha_operand) &&
	       wc3c_tex_combine_word_valid(*combine, units);
}

/* The configuration register carries log2 of each extent, so only powers of two
 * up to the 2048 the format table's fields can express are representable. */
static inline int wc3c_tex_extent_valid(uint32_t v)
{
	return v && v <= 2048u && !(v & (v - 1u));
}

static inline uint32_t wc3c_log2(uint32_t v)
{
	uint32_t n = 0;

	while (v > 1u) {
		v >>= 1;
		n++;
	}
	return n;
}

static inline int wc3c_tex_target_valid(uint32_t target)
{
	return target <= WC3C_TEX_TARGET_CUBE;
}

static inline uint32_t wc3c_tex_target_mode(uint32_t target)
{
	switch (target) {
	case WC3C_TEX_TARGET_2D:
		return WC_CG_TEX_TARGET_2D;
	case WC3C_TEX_TARGET_3D:
		return WC_CG_TEX_TARGET_3D;
	case WC3C_TEX_TARGET_CUBE:
		/* Cube faces occupy the vendor object's map slots 0..5.  The
		 * target word carries base map 0 in bits [3:0] and last map 5 in
		 * bits [7:4], as __CGValidateTexture writes after validating all
		 * six faces.  Leaving this nibble zero exposes only +X. */
		return WC_CG_TEX_TARGET_CUBE;
	default:
		return 0;
	}
}

static inline uint32_t wc3c_tex_vertex_bits(uint32_t target)
{
	switch (target) {
	case WC3C_TEX_TARGET_2D:
		return WC_TC_VERTEX_MODE_TARGET_2D;
	case WC3C_TEX_TARGET_3D:
		return WC_TC_VERTEX_MODE_TARGET_3D;
	case WC3C_TEX_TARGET_CUBE:
		return WC_TC_VERTEX_MODE_TARGET_CUBE;
	default:
		return 0;
	}
}

static inline uint32_t wc3c_tex_coord_components(uint32_t target)
{
	return target == WC3C_TEX_TARGET_2D ? 2u :
	       (wc3c_tex_target_valid(target) ? 3u : 0u);
}

static inline uint32_t wc3c_target_exec_function(
	const struct wc3c_cull_state *cull, int textured, uint32_t target)
{
	if (textured && target != WC3C_TEX_TARGET_2D)
		return cull && cull->enabled ? WC3C_EXEC_FUNCTION_CULL_STR :
			WC3C_EXEC_FUNCTION_STR;
	return wc3c_cull_exec_function(cull, textured);
}

static inline uint32_t wc3c_tex_map_count(uint32_t target)
{
	return target == WC3C_TEX_TARGET_CUBE ? 6u :
	       (wc3c_tex_target_valid(target) ? 1u : 0u);
}

/*
 * The 0x62 unit's register 1, `configuration` in ICDTextureLoad.  THE SAMPLER
 * LEARNS THE TEXTURE'S DIMENSIONS ONLY FROM THIS WORD -- leaving it zero
 * declares a 1x1 texture, and every fragment then samples texel (0,0) whatever
 * coordinate it is handed.  That was the long-standing "the texcoord never
 * reaches the unit" symptom.
 *
 *   border<<31 | log2(depth)<<8 | log2(height)<<4 | log2(width)
 *              | textureMemoryFormat | wrapS<<16 | wrapT<<19 | wrapR<<22 | wrapQ<<25
 *
 * Three independent producers compose it identically:
 *   KERN C3RestoreMap@0002699f          C3RestoreDmaImmWords[8]
 *   KERN C3FillTextureFrame@00026220    pLoad->configuration, the 0x62380007 group
 *   DRI  __TCImageCreateTextureMemory   001479f7..00147a20, three log2 calls then
 *                                       SHL 8 / SHL 4 / OR into +0x484
 *
 * __C3ValidateTexturing@00104bec then read-modify-writes only the wrap fields
 * (AND 0xf924ffff, which preserves bits [15:0] and [31:28]), so the dimensions
 * and format survive into the bind frame.  An earlier note read that bind-frame
 * word as "address mode, 0 for GL_REPEAT" -- 0 is only the *wrap* contribution;
 * the dimension bits still have to be there.
 *
 * No border.  The textureMemoryFormat term is OR'd in by the caller from
 * wc3c_texture_state::memory_format (ABI 1.92; zero for RGBA8).
 */
static inline uint32_t wc3c_tex_configuration(uint32_t width, uint32_t height,
					      uint32_t depth, uint32_t wrap_s,
					      uint32_t wrap_t, uint32_t wrap_r)
{
	return wc3c_log2(width) | (wc3c_log2(height) << 4) |
	       (wc3c_log2(depth) << 8) | (wrap_s << 16) |
	       (wrap_t << 19) | (wrap_r << 22);
}

/*
 * ABI 1.92: the textureMemoryFormat term, DRI __CGTextureInternalFormatTable
 * @0022cac0 dwHardwareFormat -- 0x10000000 for the 5/5/5/1 class, 0x20000000
 * for the 4/4/4/4 class, 0x30000000 for luminance, alpha and luminance-alpha,
 * 0x40000000 for intensity, 0 for RGB and RGBA.  Every class but 0 stores two
 * bytes a texel (docs/11-textures.md section 11.4).
 */
#define WC3C_TEX_MEMORY_RGBA8		0x00000000u
#define WC3C_TEX_MEMORY_RGB5_A1		0x10000000u
#define WC3C_TEX_MEMORY_RGBA4		0x20000000u
#define WC3C_TEX_MEMORY_LA8		0x30000000u
#define WC3C_TEX_MEMORY_I8		0x40000000u

static inline int wc3c_tex_memory_format_valid(uint32_t memory_format)
{
	return !(memory_format & ~WC_CG_TEX_MEMORY_FORMAT_MASK) &&
	       memory_format <= WC3C_TEX_MEMORY_I8;
}

/*
 * Register 166 (packet B, 0x1c453002) and the geometry-lighting-control nibble
 * (packet C, register 27 bits [7:4]) are NOT the sampler's wrap code: they are a
 * per-axis "this axis is GL_REPEAT" mask.  __TC3ValidateTexturing compares
 * wrapS/wrapT against GL_REPEAT (0x2901) and sets 0x10/0x20 (0x40 is 3D's R,
 * 0x80 is 4D), shifted by 4 per unit.  So CLAMP on an axis clears its bit here
 * while setting a non-zero code in the configuration word -- the two encodings
 * are independent and must not be conflated.
 */
static inline uint32_t wc3c_tex_repeat_mask(uint32_t target, uint32_t wrap_s,
					    uint32_t wrap_t, uint32_t wrap_r)
{
	if (target == WC3C_TEX_TARGET_CUBE)
		return 0;
	return (wrap_s == WC3C_TEXWRAP_REPEAT ? 0x10u : 0u) |
	       (wrap_t == WC3C_TEXWRAP_REPEAT ? 0x20u : 0u) |
	       (target == WC3C_TEX_TARGET_3D &&
		wrap_r == WC3C_TEXWRAP_REPEAT ? 0x40u : 0u);
}

/*
 * The three shared registers, composed in one place.
 *
 * Vertex mode (frame registers 22..26, packet 0x1080b005), from
 * __TC3ValidateFunctions@00139acc: base 0x20000300, | 0x4000 for the ordinary
 * fresh-context term, | 0x800 depth output, | 0x8000 alpha output, and
 * | 0x60000 for a GL_TEXTURE_2D unit (0x50000 1D, 0x70000 3D/4D, 0x30000 cube --
 * the OR at 00139bd1).  Polygon mode FILL adds 2 except in the ...Fill copy.
 *
 * Geometry mode (frame register for packet 0x61000001): proved base 0x80201000,
 * | 0x02000000 depth test, | 0x00800000 alpha test, | 0x0c000000 blend, and
 * | 0x00020000 texturing -- __C3ValidateTexturing@001037d6 sets that bit on its
 * enabled path and clears it (& 0xfffdffff) when no unit is active, so it needs
 * the same explicit restore discipline as depth and blend.
 */
/*
 * `units` is how many texture units are enabled.  Two units add bit 0x20 and
 * nothing else: __TC3ValidateFunctions ORs the SAME target term for each enabled
 * unit (idempotent when both are 2D) and then `if (ef & 0x200) uVar6 |= 0x20`.
 */
static inline uint32_t wc3c_vertex_mode_units(int depth_output, int alpha_output,
					      uint32_t texture_bits,
					      uint32_t units)
{
	uint32_t mode = WC_TC_VERTEX_MODE_BASE;

	if (texture_bits == 1u)
		texture_bits = WC_TC_VERTEX_MODE_TARGET_2D;

	if (depth_output)
		mode |= WC_TC_VERTEX_MODE_DEPTH_OUTPUT;
	if (alpha_output)
		mode |= WC_TC_VERTEX_MODE_ALPHA_OUTPUT;
	mode |= texture_bits;
	if (units > 1u)
		mode |= WC_TC_VERTEX_MODE_TWO_UNITS;
	return mode;
}

static inline uint32_t wc3c_vertex_mode(int depth_output, int alpha_output,
				       uint32_t texture_bits)
{
	return wc3c_vertex_mode_units(depth_output, alpha_output, texture_bits,
				      texture_bits ? 1u : 0u);
}

/*
 * dwTcStateWord00, the routing/mode word every state envelope carries.  Bits
 * [23:16] are the route code: 0xff broadcast, 0x08 multitexture.
 *
 * IT IS SHARED STATE, exactly like the geometry and vertex modes, so every block
 * emitted while unit 1 is live must carry the same value: a later envelope that
 * re-broadcasts undoes the routing an earlier one established.  Measured on
 * hardware -- appending a fragment block with the broadcast word to an otherwise
 * proven two-unit per-attribute draw leaves unit 0 sampling correctly and unit 1
 * contributing NOTHING (tests/probe/wc3dmultitex attrfrag).
 *
 * `units` is the count of enabled texture units; anything below two keeps the
 * broadcast word, which is what makes every pre-1.24 stream byte-identical.
 */
static inline uint32_t wc3c_route_word(uint32_t units)
{
	return units > 1u ? WC_CG_ROUTING_TWO_UNITS : WC_CG_ROUTING_BROADCAST;
}

static inline uint32_t wc3c_geometry_mode_stencil(int depth_test, int alpha_test,
						 int blend, int texture,
						 int scissor, int stencil)
{
	uint32_t mode = WC_CG_GEOMETRY_MODE_BASE;

	if (depth_test)
		mode |= WC_CG_GEOMETRY_MODE_DEPTH_TEST;
	if (alpha_test)
		mode |= WC_CG_GEOMETRY_MODE_ALPHA_TEST;
	if (blend)
		mode |= WC_CG_GEOMETRY_MODE_BLEND;
	if (texture)
		mode |= WC_CG_GEOMETRY_MODE_TEXTURING;
	if (scissor)
		mode |= WC_CG_GEOMETRY_MODE_SCISSOR;
	/*
	 * ABI 1.34: bit 24 is the stencil-test enable, and it is the ONLY thing
	 * that gates the unit -- __CGValidateFragmentRegisters' disabled arm does
	 * nothing but clear it (`dwTcGeometryMode &= 0xfeffffff`), leaving
	 * CG_STENCTRL and CG_STEN untouched.  That is why the two stencil
	 * registers need no disable transition of their own.
	 *
	 * Bit 28 is GL_DITHER and is deliberately absent: see
	 * DRM_WILDCAT_FEATURE_LOGICOP.  Its vendor producer is dead code, so the
	 * bit is unproven and must not be written.
	 */
	if (stencil)
		mode |= WC_CG_GEOMETRY_MODE_STENCIL;
	return mode;
}

static inline uint32_t wc3c_geometry_mode(int depth_test, int alpha_test,
					  int blend, int texture, int scissor)
{
	return wc3c_geometry_mode_stencil(depth_test, alpha_test, blend, texture,
					  scissor, 0);
}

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

/* The host-order word bits of one float, for a caller writing words itself. */
static inline uint32_t wc3c_float_bits(float value)
{
	union { float f; uint32_t u; } bits;

	bits.f = value;
	return bits.u;
}

/*
 * Reserve `words` words at the write cursor and return a plain pointer to them,
 * or NULL (with `failed` set) when they do not fit.
 *
 * Why this exists: wc3c_put checks capacity and updates s->count on EVERY word,
 * and the compiler cannot keep either in a register across the store into
 * s->words[] -- the store may alias the struct as far as it knows.  That is six
 * memory operations per word instead of one, and it is measurable: profiling
 * `glnativemultitex bench -c 1` (two units, the per-attribute stream, 15 words a
 * vertex) put wc3c_emit_triangles_attr at 21.9% of the frame with 51% of that
 * inside the capacity check alone -- ~11 cycles per word to decide the word
 * fits.  A producer that knows its exact word count up front should check once.
 *
 * The caller MUST write exactly `words` words and then call wc3c_commit(); a
 * reserve that fails leaves the stream untouched apart from `failed`, which the
 * submit path already treats as fatal.
 */
static inline uint32_t *wc3c_reserve(struct wc3c_stream *s, uint32_t words)
{
	if (s->failed || words > s->capacity - s->count) {
		s->failed = 1;
		return NULL;
	}
	return s->words + s->count;
}

static inline void wc3c_commit(struct wc3c_stream *s, uint32_t words)
{
	s->count += words;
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
 * The five-word vertex-mode packet, frame registers 22..26, exactly the five
 * stores of __TC3ValidateFunctions@00139acc (ABI 1.43 names the polygon terms
 * that were always in it):
 *
 *   dwFrontVertexMode       = base | term(front)
 *   dwBackVertexMode        = base | term(back)
 *   dwFrontVertexModeNoLine = front & 0xff7fffff
 *   dwBackVertexModeNoLine  = back  & 0xff7fffff
 *   dwFrontVertexModeFill   = front & 0xff7ffffc     (= base)
 *
 * With FILL on both faces this is the historical `base | 2` x4, `base`.
 */
static inline void wc3c_put_vertex_modes(struct wc3c_stream *s, uint32_t base,
					 uint32_t polygon_front,
					 uint32_t polygon_back)
{
	uint32_t front = base | wc3c_polygon_term(polygon_front);
	uint32_t back = base | wc3c_polygon_term(polygon_back);

	wc3c_begin(s, WC3C_CMD_STATE_VMODES);
	wc3c_put(s, WC_TC_LOAD_VERTEX_MODES);
	wc3c_put(s, front);
	wc3c_put(s, back);
	wc3c_put(s, front & ~(unsigned int)WC_TC_VERTEX_MODE_POINT);
	wc3c_put(s, back & ~(unsigned int)WC_TC_VERTEX_MODE_POINT);
	wc3c_put(s, front & ~(unsigned int)(WC_TC_VERTEX_MODE_LINE | WC_TC_VERTEX_MODE_FILL));
	wc3c_end(s);
}

/*
 * Exact RHEL3 multisample-control frame.  The visual's store and resolver are
 * owned by DRM_IOCTL_WILDCAT_MSAA; this entry carries only live GL sample
 * state.  The transparency-dither image is fixed to zero for the bounded 4x
 * RGBA8 path, matching the producer's default 32-word table.
 */
static inline void wc3c_emit_multisample_control(struct wc3c_stream *s,
						 uint32_t units,
						 uint32_t msctrl)
{
	uint32_t i;

	wc3c_begin(s, WC3C_CMD_STATE_MULTISAMPLE);
	wc3c_put(s, WC_CG_PACKET_HEADER(39));
	wc3c_put(s, WC_CG_ENVELOPE_OPEN_TOKEN);
	wc3c_put(s, WC_CG_ENVELOPE_OPEN);
	wc3c_put(s, WC_CG_WAIT);
	wc3c_put(s, wc3c_route_word(units));
	wc3c_put(s, WC_CG_LOAD(0x63, CG_MSCTRL));
	wc3c_put(s, msctrl);
	wc3c_put(s, 0x6c000000);
	for (i = 0; i < 32u; i++)
		wc3c_put(s, 0x00000000);
	wc3c_put(s, WC_CG_PACKET_HEADER(2));
	wc3c_put(s, WC_CG_ENVELOPE_CLOSE);
	wc3c_put(s, WC_CG_ENVELOPE_CLOSE_TOKEN);
	wc3c_end(s);
}

/*
 * __TC3ValidateFunctions with the multisample vertex-state bit forced.
 * These selectors are emitted last because ordinary texture, fragment and
 * polygon-offset frames write the same Tomcat registers.  `offset_routines`
 * is the producer's derived polygon-offset flag (armed and factor != 1.0).
 */
/*
 * ABI 1.42: user clip planes on the geometry engine.
 *
 * GL semantics live in the CALLER: `planes` are the planes Tomcat dots the RAW
 * VERTEX with -- object space, MVP^T * clip_plane -- because routine 0x24
 * ignores the modelview register (measured with glwcclip; see
 * docs/09-geometry-engine.md section 9.7).
 * The words are the vendor's: __TC3ValidateGeometry@001375b6 loads state-frame
 * registers 168..191 (`aEyeClipPlanes[6]`, 0x10854000 | 4n) and sets register 32,
 * dwClipModeFunction, to 0xe4 (0xda when the enable mask is zero) with register
 * 33 carrying the plane count; __TC3ValidateFunctions@00139acc then publishes
 * the per-class routine ids the 0x24 override displaced through register 41
 * (0x1c014801: points | lines << 6 | triangles << 12 | quads << 18 |
 * polygon << 24).  The flat 24-float load is Solaris' form
 * (ogl_ifb_eval_clip_planes: enabled planes first, the rest zero, count = the
 * number enabled); a zero plane keeps every vertex, so it is a no-op either way.
 */
struct wc3c_clip_state {
	int enabled;
	uint32_t enable_mask;	/* bit i = GL_CLIP_PLANEi, six planes */
	float planes[6][4];	/* x, y, z, w per plane, indexed by GL plane */
};

static inline uint32_t wc3c_clip_packed_ids(uint32_t points, uint32_t lines,
					    uint32_t triangles)
{
	return (points & 0x3fu) | (lines & 0x3fu) << 6 |
	       (triangles & 0x3fu) << 12 | (triangles & 0x3fu) << 18 |
	       (triangles & 0x3fu) << 24;
}

static inline void wc3c_emit_clip_state(struct wc3c_stream *s,
					const struct wc3c_clip_state *clip,
					uint32_t packed_ids)
{
	uint32_t i, n = 0;

	if (!clip || !clip->enabled || !(clip->enable_mask & 0x3fu)) {
		wc3c_begin(s, WC3C_CMD_STATE_CLIPCULL);	/* clip mode: off */
		wc3c_put(s, WC_TC_LOAD_CLIP_MODE);
		wc3c_put(s, WC_TC_CLIP_MODE_DISABLED);
		wc3c_end(s);
		return;
	}
	wc3c_begin(s, WC3C_CMD_STATE_CLIPPLANES);	/* registers 168..191 */
	wc3c_put(s, WC_TC_LOAD_CLIP_PLANES);
	for (i = 0; i < 6; i++) {
		if (!(clip->enable_mask & (1u << i)))
			continue;
		wc3c_put_f(s, clip->planes[i][0]);
		wc3c_put_f(s, clip->planes[i][1]);
		wc3c_put_f(s, clip->planes[i][2]);
		wc3c_put_f(s, clip->planes[i][3]);
		n++;
	}
	for (i = n; i < 6; i++) {
		wc3c_put_f(s, 0.0f);
		wc3c_put_f(s, 0.0f);
		wc3c_put_f(s, 0.0f);
		wc3c_put_f(s, 0.0f);
	}
	wc3c_end(s);

	wc3c_begin(s, WC3C_CMD_STATE_CLIPCULL);	/* clip mode: user planes */
	wc3c_put(s, WC_TC_LOAD_CLIP_MODE);
	wc3c_put(s, WC_TC_CLIP_MODE_PLANES);
	wc3c_end(s);

	wc3c_begin(s, WC3C_CMD_STATE_CLIPCULL);	/* plane count */
	wc3c_put(s, WC_TC_LOAD_CLIP_PLANE_ENABLE);
	wc3c_put(s, n);
	wc3c_end(s);

	wc3c_begin(s, WC3C_CMD_STATE_CLIPCULL);	/* displaced per-class ids */
	wc3c_put(s, WC_TC_LOAD_CLIP_VERTEX_FUNCTION);
	wc3c_put(s, packed_ids);
	wc3c_end(s);
}

static inline void wc3c_emit_multisample_functions(
	struct wc3c_stream *s,
	const struct wc3c_primitive_raster_state *raster,
	int offset_routines, uint32_t exec_function)
{
	uint32_t raster_output;
	uint32_t clip_output;

	if (exec_function != WC3C_EXEC_FUNCTION_CULL &&
	    exec_function != WC3C_EXEC_FUNCTION_CULL_TEX &&
	    exec_function != WC3C_EXEC_FUNCTION_STR_POINT) {
		s->failed = 1;
		return;
	}
	raster_output = offset_routines ? WC_TC_RASTER_OUTPUT_FN_MSAA_OFFSET :
		(raster && raster->flatshade ? WC_TC_RASTER_OUTPUT_FN_MSAA_FLAT : WC_TC_RASTER_OUTPUT_FN_MSAA);
	clip_output = offset_routines ? WC_TC_CLIP_OUTPUT_FN_MSAA_OFFSET : WC_TC_CLIP_OUTPUT_FN_MSAA;

	wc3c_begin(s, WC3C_CMD_STATE_RASTER);
	wc3c_put(s, WC_TC_LOAD_RASTER_OUTPUT_FUNCTIONS);
	wc3c_put(s, raster_output);
	wc3c_put(s, raster_output);
	wc3c_end(s);

	wc3c_begin(s, WC3C_CMD_STATE_RASTER);
	wc3c_put(s, WC_TC_LOAD_CLIP_OUTPUT_FUNCTIONS);
	wc3c_put(s, clip_output);
	wc3c_put(s, clip_output);
	wc3c_end(s);

	wc3c_begin(s, WC3C_CMD_STATE_CLIPCULL);
	wc3c_put(s, WC_TC_LOAD_EXEC_FUNCTION);
	wc3c_put(s, exec_function);
	wc3c_end(s);
}

/*
 * The combined model/view/projection matrix the geometry engine applies.
 *
 * `m` is 16 floats in stream order, which is ROW-MAJOR for a COLUMN VECTOR:
 *
 *	clip.x = m[0]x + m[1]y + m[2]z + m[3]w
 *	clip.w = m[12]x + m[13]y + m[14]z + m[15]w
 *
 * i.e. the transpose of GL's column-major glLoadMatrixf order, which is exactly
 * what __TC3ValidateGeometry@001375b6 writes: it copies pGC->modelViewProjection
 * transposed into the state frame and then emits the frame in row order.  Proved
 * on hardware by tests/probe/wc3dmvp.c -- m[3] moved the triangle in x by
 * precisely 0.25 * 1920 px, and m[12] produced a real perspective divide.
 *
 * Execution function 0x10 (and the cull variants 0x1a/0x1b) applies this matrix,
 * so a client may submit either object-space vertices with a real matrix or
 * clip-space vertices with the identity.
 */
static inline void wc3c_emit_transform(struct wc3c_stream *s, const float *m)
{
	unsigned i;

	wc3c_begin(s, WC3C_CMD_STATE_TRANSFORM);
	wc3c_put(s, WC_TC_LOAD_TRANSFORM_MATRIX);
	for (i = 0; i < 16; i++)
		wc3c_put_f(s, m[i]);
	wc3c_end(s);
}

/*
 * The MODELVIEW alone, which fog needs (ABI 1.32).
 *
 * __TC3ValidateModelView@0013a628 emits the combined MVP and then, iff
 * (pGC->enableState).bFogEnabled, a second matrix from pGC->pModelViewMatrix --
 * transposed into the state frame exactly as the MVP is, so `m` is in the same
 * ROW-MAJOR-for-a-column-vector stream order wc3c_emit_transform documents.
 *
 * The engine derives the fog coordinate in EYE space, i.e. from
 * `|row 2 of this matrix . vertex|`, so this is not redundant with the MVP: the
 * product cannot be taken apart, and a fogged stream without this matrix fogs
 * against a transformed z.  See docs/09-geometry-engine.md section 9.13.
 */
static inline void wc3c_emit_modelview(struct wc3c_stream *s, const float *m)
{
	unsigned i;

	wc3c_begin(s, WC3C_CMD_STATE_MODELVIEW);
	wc3c_put(s, WC_TC_LOAD_MODELVIEW_MATRIX);
	for (i = 0; i < 16; i++)
		wc3c_put_f(s, m[i]);
	wc3c_end(s);
}

/*
 * ABI 1.50: the NORMAL MATRIX with real values, registers 84..92.
 *
 * `it` is the modelview inverse-transpose 3x3 in ROW-MAJOR order (it[3*i+j] =
 * IT(i,j)), the matrix GL applies to the normal.  The packet's word order is
 * the vendors' scrambled one -- row 0 straight, row 1 rotated (z, x, y), row 2
 * straight:
 *
 *	[IT00 IT01 IT02  IT12 IT10 IT11  IT20 IT21 IT22]
 *
 * proved twice (RHEL3 __TC3ValidateGeometry's aAfInverseTranspose3 copy, and
 * Solaris 10 ogl_ifb_eval_modelview_inv_transpose's [N0 N4 N8 N9 N1 N5 N2 N6
 * N10] over a column-major N) -- docs/09-geometry-engine.md section 9.16.  The lit paths send the
 * IDENTITY through CMD_STATE_NORMALMATRIX in plain row-major order, which the
 * object-space routines demonstrably never read; texgen is the first consumer
 * with a live matrix, so the order matters here and a rotation shows it (the
 * glwctexgen rotated arms).
 */
static inline void wc3c_emit_normal_matrix(struct wc3c_stream *s,
					   const float *it)
{
	static const uint8_t order[9] = { 0, 1, 2, 5, 3, 4, 6, 7, 8 };
	unsigned i;

	wc3c_begin(s, WC3C_CMD_STATE_NORMALMATRIX);
	wc3c_put(s, WC_TC_LOAD_NORMAL_MATRIX);
	for (i = 0; i < 9; i++)
		wc3c_put_f(s, it[order[i]]);
	wc3c_end(s);
}

/* The Cougar point raster block (CG_PTCTRL) for points or a POINT face. */
static inline void wc3c_emit_point_raster_block(
	struct wc3c_stream *s, const struct wc3c_primitive_raster_state *raster)
{
	uint32_t mode = raster->point_smooth ? 0u :
		wc3c_point_integer(wc3c_point_size(raster)) - 1u;

	wc3c_begin(s, WC3C_CMD_STATE_PRIM_RASTER);
	wc3c_put(s, WC_CG_PACKET_HEADER(6));
	wc3c_put(s, WC_CG_ENVELOPE_OPEN_TOKEN);
	wc3c_put(s, WC_CG_ENVELOPE_OPEN);
	wc3c_put(s, WC_CG_WAIT);
	wc3c_put(s, WC_CG_ROUTING_BROADCAST);
	wc3c_put(s, WC_CG_LOAD(0x61, CG_PTCTRL));
	wc3c_put(s, mode);
	wc3c_put(s, WC_CG_PACKET_HEADER(2));
	wc3c_put(s, WC_CG_ENVELOPE_CLOSE);
	wc3c_put(s, WC_CG_ENVELOPE_CLOSE_TOKEN);
	wc3c_end(s);
}

/* The Cougar line raster block (CG_LNCTRL..CG_LNSTPAT, CG_LNSMTHFILTER) for
 * lines or a LINE face. */
static inline void wc3c_emit_line_raster_block(
	struct wc3c_stream *s, const struct wc3c_primitive_raster_state *raster)
{
	uint32_t mode;

	mode = raster->line_smooth ? WC_CG_LINE_SMOOTH :
		wc3c_line_integer(raster->line_width) - 1u;
	if (raster->line_stipple &&
	    (raster->line_stipple_pattern & 0xffffu) != 0xffffu) {
		uint32_t factor = raster->line_stipple_factor;

		if (factor < 1u)
			factor = 1u;
		else if (factor > 255u)
			factor = 255u;
		mode |= (factor - 1u) * WC_CG_LINE_STIPPLE_FACTOR | WC_CG_LINE_STIPPLE;
	}
	wc3c_begin(s, WC3C_CMD_STATE_PRIM_RASTER);
	wc3c_put(s, WC_CG_PACKET_HEADER(9));
	wc3c_put(s, WC_CG_ENVELOPE_OPEN_TOKEN);
	wc3c_put(s, WC_CG_ENVELOPE_OPEN);
	wc3c_put(s, WC_CG_WAIT);
	wc3c_put(s, WC_CG_ROUTING_BROADCAST);
	wc3c_put(s, WC_CG_LOAD_RANGE(0x61, CG_LNCTRL, CG_LNSTPAT));
	wc3c_put(s, mode);
	wc3c_put(s, raster->line_stipple_pattern & 0xffffu);
	/*
	 * WCRendInitializeContext@0004ef2e puts the persistent Tomcat line
	 * mode between the line-stipple and polygon fields of 0x610460ff;
	 * __TCResetRequestBuffer copies it on every vendor request.  Mask bit 6
	 * is therefore the isolated 0x61000040 record.
	 *
	 * ZERO, always -- the vendor default.  WCPreInit@00018f23 initialises
	 * SysConfig.AALineQuality to zero and WCRendInitializeContext selects
	 * 0x8991 only when an xorg.conf AALineQuality option asked for it, so
	 * zero is what an unconfigured RHEL3 machine ran.
	 *
	 * This driver once sent 0x8991 for every smooth line, adopted because
	 * it made line-aa-width pass.  Measured
	 * side by side with wc-line-smooth-profile, the two modes distribute an
	 * antialiased line's coverage differently and neither takes a width:
	 *
	 *   0x8991   0.19 / 0.62 / 0.19 across three rows, total 1.0
	 *   0        1.00 on the centre row, total 1.0
	 *
	 * GL wants the pixels under the line's rectangle covered, and the vendor
	 * takes no width for a smooth line either (__C3ValidateRasterizationRegisters
	 * at 00102f30 ORs the width into dwLineRasterMode only in the
	 * bLineSmoothEnabled == 0 arm), so a width-3 smooth line is one pixel of
	 * coverage on this hardware whichever mode is chosen.  Concentrating it
	 * on the centre row is what line-smooth-coverage and line-smooth-stipple
	 * ask for, and line-aa-width passes either way -- so the vendor default
	 * costs nothing and is what we send.  param_line_aa_quality=1 in the
	 * kernel forces 0x8991 back for a comparison.
	 */
	wc3c_put(s, WC_CG_LOAD(0x61, CG_LNSMTHFILTER));
	wc3c_put(s, 0x00000000);
	wc3c_put(s, WC_CG_PACKET_HEADER(2));
	wc3c_put(s, WC_CG_ENVELOPE_CLOSE);
	wc3c_put(s, WC_CG_ENVELOPE_CLOSE_TOKEN);
	wc3c_end(s);
}

/*
 * The common-C3 raster transition which __TC3ValidateSystem emits before its
 * Tomcat state.  The 0x61 records travel inside the exact dynamically sized
 * PassThrough/routing envelope built by __C3ValidateSystem@00102964.
 */
static inline void wc3c_emit_primitive_raster_state_cull(
	struct wc3c_stream *s, const struct wc3c_primitive_raster_state *raster,
	const struct wc3c_cull_state *cull)
{
	if (!raster)
		return;
	/*
	 * ABI 1.43: a triangle draw whose polygon mode draws edges or vertices
	 * rasterizes them with the very same Cougar line / point registers, which
	 * persist across submissions -- so it carries the block a lines / points
	 * draw would.  A two-sided LINE/POINT draw carries both (the kernel
	 * requires each face's block; with only the line block it refused the
	 * submission).
	 */
	if (raster->primitive == WC3C_PRIMITIVE_TRIANGLES) {
		if (wc3c_polygon_has(cull, WC3C_POLYGON_LINE))
			wc3c_emit_line_raster_block(s, raster);
		if (wc3c_polygon_has(cull, WC3C_POLYGON_POINT))
			wc3c_emit_point_raster_block(s, raster);
		return;
	}
	if (raster->primitive == WC3C_PRIMITIVE_POINTS)
		wc3c_emit_point_raster_block(s, raster);
	else if (raster->primitive == WC3C_PRIMITIVE_LINES)
		wc3c_emit_line_raster_block(s, raster);
	else
		s->failed = 1;
}

/* The pre-1.43 form: no polygon mode, so nothing for a triangle stream. */
static inline void wc3c_emit_primitive_raster_state(
	struct wc3c_stream *s, const struct wc3c_primitive_raster_state *raster)
{
	wc3c_emit_primitive_raster_state_cull(
		s, raster, (const struct wc3c_cull_state *)0);
}

/*
 * Identity model/view/projection, for a client that submits clip-space
 * positions: the combined transform stays identity and the hardware viewport
 * below does the whole clip-to-device mapping.
 */
static inline void wc3c_emit_transform_identity(struct wc3c_stream *s)
{
	unsigned i;

	wc3c_begin(s, WC3C_CMD_STATE_TRANSFORM);
	wc3c_put(s, WC_TC_LOAD_TRANSFORM_MATRIX);
	for (i = 0; i < 16; i++)
		wc3c_put_f(s, (i % 5) == 0 ? 1.0f : 0.0f);
	wc3c_end(s);
}

/*
 * The full-surface viewport at (0,0) with depth range [0,1], followed by the
 * companion block the vendor validator always appends.  The x/y operands are
 * the Solaris ogl_ifb_eval_vp_xform transaction: the centre addition is done in
 * double precision against the constant 4096.005, reproduced exactly here.
 *
 * THE Z OPERANDS ARE RHEL3'S, NOT SOLARIS'S, AND THEY DIFFER BY A FACTOR OF TWO.
 * RHEL3 __CGValidateGeometry@000fc134 (/clean/rhel3_wildcat_dri) computes
 *
 *   half    = (double)(unsigned)dwDepthMaxValue * 0.5   ; 0.5 is [0x0022c808]
 *   ZScale  = (glimDepthFar - glimDepthNear) * half
 *   ZCenter = (glimDepthNear + glimDepthFar) * half
 *
 * and WCRendInitializeContext@0004f042 sets dwDepthMaxValue = 0xffffff00, so a
 * [0,1] range gives ZScale = ZCenter = 0.5 * 0xffffff00 = 2147483520.0.  That
 * maps normalized device z [-1,1] onto [0, 0xffffff00] -- exactly the range the
 * CLEAR ioctl converts a UNORM32 clear value into (wc_depth_unorm_to_native(),
 * the same 0xffffff00), and exactly what RHEL3's own
 * flReadPixelsDepthNormalizationScale = 2^-32 reads back.
 *
 * Solaris arrives at half that: diDrdSetDepthRange@0x001778a0 halves the range
 * itself and ogl_ifb_eval_vp_xform then scales by 2147483647.0, giving
 * 1073741823.5 (0x4e800000).  This emitter used that value, so every fragment
 * landed at half the depth the CLEAR wrote -- invisible while a frame clears
 * depth to 1.0 (everything passes either way, which is every game frame) and
 * wrong the moment anything clears depth to a middle value or reads a rendered
 * depth back.  Measured before the fix with piglit `readpix-z`: a fragment at
 * window z 1.0 read back 0.4987 and one at 0.5 read back 0.2512.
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
	float zscale = (float)(0.5 * 4294967040.0);

	wc3c_begin(s, WC3C_CMD_STATE_VIEWPORT);
	wc3c_put(s, WC_TC_LOAD_VIEWPORT);
	wc3c_put_f(s, xscale);
	wc3c_put_f(s, (float)((double)xscale + 4096.005));
	wc3c_put_f(s, yscale);
	wc3c_put_f(s, (float)((double)yscale + 4096.005));
	wc3c_put_f(s, zscale);
	wc3c_put_f(s, zscale);
	wc3c_put(s, WC_CG_PACKET_HEADER(11));
	wc3c_put(s, WC_CG_ENVELOPE_OPEN_TOKEN);
	wc3c_put(s, WC_CG_ENVELOPE_OPEN);
	wc3c_put(s, WC_CG_LOAD_RANGE(0x61, CG_VPXOFF, CG_VPYOFF));
	wc3c_put(s, WC_CG_VIEWPORT_ORIGIN);
	wc3c_put(s, WC_CG_VIEWPORT_ORIGIN);
	wc3c_put(s, WC_CG_LOAD(0x64, CG_WNDORG));
	wc3c_put(s, (height - 1) << 16);
	wc3c_put(s, WC_CG_LOAD(0x61, CG_GCR));
	wc3c_put(s, WC_CG_GEOMETRY_MODE_BASE);
	wc3c_put(s, WC_CG_ENVELOPE_CLOSE);
	wc3c_put(s, WC_CG_ENVELOPE_CLOSE_TOKEN);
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
static inline void wc3c_emit_default_state_cull_live(
	struct wc3c_stream *s, const struct wc3c_cull_state *cull,
	const struct wc3c_primitive_raster_state *raster,
	uint32_t live_texture_bits)
{
	uint32_t default_vertex_mode = WC_TC_VERTEX_MODE_BASE | live_texture_bits;
	uint32_t trifn[3];
	uint32_t raster_output = WC_TC_RASTER_OUTPUT_FN;
	uint32_t clip_output = wc3c_clip_output_function(raster, 0);
	float point_diameter = 0.5f;

	wc3c_cull_triangle_functions(cull, trifn);
	if (raster && raster->primitive == WC3C_PRIMITIVE_POINTS) {
		float size = wc3c_point_size(raster);
		float limit = raster->point_smooth ? 3.0f : 256.0f;

		if (size > limit)
			size = limit;
		point_diameter = size * 0.5f;
		if (raster->point_smooth)
			raster_output = WC_TC_RASTER_OUTPUT_FN_SMOOTH_POINTS;
	} else if (raster && raster->primitive == WC3C_PRIMITIVE_TRIANGLES &&
		   wc3c_polygon_has(cull, WC3C_POLYGON_POINT)) {
		/*
		 * ABI 1.43: a POINT face draws the vertices at the Tomcat
		 * point diameter (__TC3ValidateRasterization's non-smooth
		 * arm, mode 0xc).  ABI 1.78: under point smoothing the
		 * diameter takes the smooth cap and the raster output moves
		 * to 0xb5.
		 */
		float size = wc3c_point_size(raster);
		float limit = raster->smooth_point_face ? 3.0f : 256.0f;

		if (size > limit)
			size = limit;
		point_diameter = size * 0.5f;
		if (raster->smooth_point_face)
			raster_output = WC3C_RASTER_OUTPUT_SMOOTH_POINT_FACE;
	}

	wc3c_begin(s, WC3C_CMD_STATE_CLIPCULL);	/* clip mode disabled */
	wc3c_put(s, WC_TC_LOAD_CLIP_MODE);
	wc3c_put(s, WC_TC_CLIP_MODE_DISABLED);
	wc3c_end(s);

	wc3c_begin(s, WC3C_CMD_STATE_CLIPCULL);	/* cull control */
	wc3c_put(s, WC_TC_LOAD_CULL_MODE);
	wc3c_put(s, wc3c_cull_control(cull));
	wc3c_end(s);

	wc3c_begin(s, WC3C_CMD_STATE_RASTER);	/* triangle functions */
	wc3c_put(s, WC_TC_LOAD_TRI_FUNCTIONS);
	wc3c_put(s, trifn[0]);
	wc3c_put(s, trifn[1]);
	wc3c_put(s, trifn[2]);
	wc3c_end(s);

	wc3c_begin(s, WC3C_CMD_STATE_CLIPCULL);	/* packed triangle functions */
	wc3c_put(s, WC_TC_LOAD_PACKED_TRI_FUNCTIONS);
	wc3c_put(s, wc3c_cull_packed_functions(trifn));
	wc3c_end(s);

	wc3c_begin(s, WC3C_CMD_STATE_CLIPCULL);	/* polygon offset factor */
	wc3c_put(s, WC_TC_LOAD_POLYGON_OFFSET_FACTOR);
	wc3c_put(s, 0x00000000);
	wc3c_end(s);

	wc3c_begin(s, WC3C_CMD_STATE_RASTER);	/* polygon mode */
	wc3c_put(s, WC_TC_LOAD_POLYGON_RASTER_MODE);
	wc3c_put(s, 0x00000000);
	wc3c_put(s, 0x00000000);
	wc3c_end(s);

	wc3c_begin(s, WC3C_CMD_STATE_RASTER);	/* point half-diameter + mode */
	wc3c_put(s, WC_TC_LOAD_POINT);
	wc3c_put_f(s, point_diameter);
	wc3c_put(s, WC_TC_POINT_MODE_NON_SMOOTH);
	wc3c_end(s);

	/* vertex modes */
	wc3c_put_vertex_modes(s, default_vertex_mode,
			      cull ? cull->polygon_front : 0u,
			      cull ? cull->polygon_back : 0u);

	wc3c_begin(s, WC3C_CMD_STATE_CLIPCULL);	/* vertex output fn */
	wc3c_put(s, WC_TC_LOAD_VERTEX_OUTPUT_FUNCTION);
	wc3c_put(s, WC_TC_VERTEX_OUTPUT_FN_PLAIN);
	wc3c_end(s);

	wc3c_begin(s, WC3C_CMD_STATE_RASTER);	/* raster output fn */
	wc3c_put(s, WC_TC_LOAD_RASTER_OUTPUT_FUNCTIONS);
	wc3c_put(s, raster_output);
	wc3c_put(s, raster_output);
	wc3c_end(s);

	wc3c_begin(s, WC3C_CMD_STATE_RASTER);	/* clip output function + base */
	wc3c_put(s, WC_TC_LOAD_CLIP_OUTPUT_FUNCTIONS);
	wc3c_put(s, raster_output == WC3C_RASTER_OUTPUT_SMOOTH_POINT_FACE ?
		    WC3C_CLIP_OUTPUT_SMOOTH_POINT_FACE : clip_output);
	wc3c_put(s, clip_output);
	wc3c_end(s);

	wc3c_begin(s, WC3C_CMD_STATE_CLIPCULL);	/* packed-vertex selector */
	wc3c_put(s, WC_TC_LOAD_EXEC_FUNCTION);
	wc3c_put(s, WC_TC_EXEC_CULL);
	wc3c_end(s);

	wc3c_begin(s, WC3C_CMD_STATE_RASTER);	/* front/back cull functions */
	wc3c_put(s, WC_TC_LOAD_CULL_FUNCTIONS);
	wc3c_put(s, WC_TC_CULL_FN_UNTEXTURED);
	wc3c_put(s, WC_TC_CULL_FN_UNTEXTURED);
	wc3c_end(s);
}

/*
 * The fresh-context form.  `live_texture_bits` is zero because nothing has been
 * bound yet: this block's vertex-mode packet is the FIRST in its submission, so
 * the texture field it declares is necessarily "no texture".
 *
 * That is only true at the head of a submission.  A stream that concatenates
 * several draws re-sends this block after a texture is already bound, and the
 * kernel checks every vertex-mode packet's texture field against the binding
 * the stream has established so far (wc_check_cmd_entry, CMD_STATE_VMODES:
 * `top != validation->texture_vertex_mode`).  Declaring "no texture" there is
 * -EINVAL and the WHOLE submission is refused -- every draw in it, silently,
 * because SUBMIT/DRAW reports one error for the batch.  Hence the _live form
 * above, and hence wc3c_append_state_block_hw_primitive_live.
 */
static inline void wc3c_emit_default_state_cull(struct wc3c_stream *s,
						const struct wc3c_cull_state *cull,
						const struct wc3c_primitive_raster_state *raster)
{
	wc3c_emit_default_state_cull_live(s, cull, raster, 0u);
}

static inline void wc3c_emit_default_state(struct wc3c_stream *s)
{
	wc3c_emit_default_state_cull(s, (const struct wc3c_cull_state *)0,
				     (const struct wc3c_primitive_raster_state *)0);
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
/*
 * NOT USABLE WITH TWO TEXTURE UNITS, and the kernel enforces that rather than
 * letting it pass quietly.  This block carries the broadcast routing word with
 * no way to compose the live one (it has no unit count to compose it from), and
 * since ABI 1.26 the validator expects the live word in every block that follows
 * the texture block -- so a two-unit stream containing this one is refused.
 *
 * That combination cannot arise: this is the pre-1.6 depth-only path, taken only
 * when the kernel lacks FEATURE_BLEND, and a kernel old enough for that has no
 * FEATURE_MULTITEXTURE either.  The refusal exists so a future caller that does
 * reach it fails loudly instead of drawing with unit 1 silently switched off --
 * which is exactly what the broadcast word does (see wc3c_route_word).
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

	alpha_depth = depth_write ? WC_CG_ADTST_DEPTH_WRITE : 0;
	if (depth_test)
		alpha_depth |= function << 16;
	geometry_mode = WC_CG_GEOMETRY_MODE_BASE | (depth_test ? WC_CG_GEOMETRY_MODE_DEPTH_TEST : 0);
	depth_output = depth_test && function != 0 &&
		       (depth_write || function != 7);
	vertex_mode = WC_TC_VERTEX_MODE_BASE | (depth_output ? WC_TC_VERTEX_MODE_DEPTH_OUTPUT : 0);

	wc3c_begin(s, WC3C_CMD_STATE_DEPTH);
	wc3c_put(s, WC_CG_PACKET_HEADER(8));
	wc3c_put(s, WC_CG_ENVELOPE_OPEN_TOKEN);
	wc3c_put(s, WC_CG_ENVELOPE_OPEN);
	wc3c_put(s, WC_CG_WAIT);
	wc3c_put(s, WC_CG_ROUTING_BROADCAST);
	wc3c_put(s, WC_CG_LOAD(0x63, CG_ADTSTCTRL));
	wc3c_put(s, alpha_depth);
	wc3c_put(s, WC_CG_LOAD(0x61, CG_GCR));
	wc3c_put(s, geometry_mode);
	wc3c_put(s, WC_CG_PACKET_HEADER(2));
	wc3c_put(s, WC_CG_ENVELOPE_CLOSE);
	wc3c_put(s, WC_CG_ENVELOPE_CLOSE_TOKEN);
	wc3c_end(s);

	/* The pre-1.6 depth-only path: polygon mode needs FEATURE_BLEND anyway. */
	wc3c_put_vertex_modes(s, vertex_mode, WC3C_POLYGON_FILL,
			      WC3C_POLYGON_FILL);
}

static inline int wc3c_blend_factor_valid(uint32_t factor)
{
	return factor <= WC3C_BLEND_INV_CONSTANT_ALPHA ||
	       factor == WC3C_BLEND_SRC_ALPHA_SATURATE;
}

/* Does this selector read the blend colour register? */
static inline int wc3c_blend_factor_is_constant(uint32_t factor)
{
	return factor >= WC3C_BLEND_CONSTANT_COLOR &&
	       factor <= WC3C_BLEND_INV_CONSTANT_ALPHA;
}

/*
 * Pack a GL blend colour the way __CGValidateFragmentRegisters does at
 * 001015e0..001016be: each channel clamped to [0,1], rounded to UNORM8 with
 * round(c * 255.0 + 0.5), and placed RED LOW --
 * alpha<<24 | blue<<16 | green<<8 | red.  A channel at or above 1.0 keeps 0xff
 * and one at or below 0.0 keeps 0, without going through the arithmetic.
 */
static inline uint32_t wc3c_pack_blend_color(const float rgba[4])
{
	uint32_t out = 0;
	unsigned i;

	for (i = 0; i < 4; i++) {
		uint32_t byte;

		if (!(rgba[i] > 0.0f))		/* also catches NaN */
			byte = 0;
		else if (rgba[i] >= 1.0f)
			byte = 0xff;
		else
			byte = (uint32_t)(rgba[i] * 255.0f + 0.5f);
		out |= byte << (i * 8);
	}
	return out;
}

/*
 * RHEL3 asks the vertex path to output alpha when fragments consume it:
 * blending always does, GL_NEVER and GL_ALWAYS alpha tests do not, and ABI
 * 1.20 adds the vendor's third arm -- an enabled alpha write into a real alpha
 * buffer.
 */
static inline int
wc3c_fragment_needs_alpha(const struct wc3c_fragment_state *state)
{
	/*
	 * Logic op cancels blend's contribution, exactly as the vendor's
	 * dwEnableFlags bit 0 does: its gate is
	 * `(bBlendEnabled && !bColorLogicOpEnabled)`.  The emitter refuses the
	 * pair outright anyway, so this is belt and braces -- but it is the term
	 * that would silently arm an unsatisfiable vertex mode if the refusal were
	 * ever relaxed.
	 */
	return state && (state->sample_alpha_to_coverage ||
		       (state->blend && !state->logicop) ||
		       (state->alpha_test && state->alpha_func != 0 &&
			state->alpha_func != 7) ||
		       (state->destination_alpha && state->alpha_buffer &&
			(state->color_write_mask & WC_RGBA8_A_MASK)));
}

static inline int wc3c_color_write_mask_valid(uint32_t mask)
{
	uint32_t shift;

	for (shift = 0; shift < 32; shift += 8) {
		uint32_t lane = (mask >> shift) & 0xffu;

		if (lane != 0 && lane != 0xffu)
			return 0;
	}
	return 1;
}

/*
 * The matching depth predicate: RHEL3 only asks for depth vertex output when the
 * test can consume or write depth, so GL_NEVER and read-only GL_ALWAYS keep the
 * default mode.
 */
static inline int
wc3c_fragment_needs_depth(const struct wc3c_fragment_state *state)
{
	return state && state->depth_test && state->depth_func != 0 &&
	       (state->depth_write || state->depth_func != 7);
}


/*
 * ABI 1.31 fog.  Everything here is the vendor's, from
 * See docs/09-geometry-engine.md section 9.15.
 *
 * A ramp entry is `level | (level_n - level_{n+1}) << 16`: a 10-bit fog factor
 * (0x3ff = 1.0) with the delta to the next entry in the high half, so the
 * hardware interpolates 32 linear segments.  The invariant
 * `slope[i] == level[i] - level[i+1]` holds for every i < 31 in all three
 * tables below, which is what proves the packing rather than assuming it.
 *
 * The 32 entries sample the fog function uniformly across the ramp domain (the
 * 1/32 step constant at 0022e188), and every mode's scale maps its domain onto
 * [0, 65536] -- the fog coordinate is 16.16 fixed point.
 */
#define WC3C_FOG_LINEAR			0u
#define WC3C_FOG_EXP			1u
#define WC3C_FOG_EXP2			2u

/*
 * wc3c_fog_ramp_linear, transcribed from __CGFogTableLinear@0022e2a0 (128 bytes = 32 words).
 * Exactly 1023 - 32i: the identity ramp for a coordinate already
 * normalised by scale = 65536/(end-start).
 */
static const uint32_t wc3c_fog_ramp_linear[32] = {
	0x002003ff, 0x002003df, 0x002003bf, 0x0020039f,
	0x0020037f, 0x0020035f, 0x0020033f, 0x0020031f,
	0x002002ff, 0x002002df, 0x002002bf, 0x0020029f,
	0x0020027f, 0x0020025f, 0x0020023f, 0x0020021f,
	0x002001ff, 0x002001df, 0x002001bf, 0x0020019f,
	0x0020017f, 0x0020015f, 0x0020013f, 0x0020011f,
	0x002000ff, 0x002000df, 0x002000bf, 0x0020009f,
	0x0020007f, 0x0020005f, 0x0020003f, 0x001f001f,
};

/*
 * wc3c_fog_ramp_exp, transcribed from __CGFogTableExp@0022e220 (128 bytes = 32 words).
 * 1023 * e^(-6i/32) -- the domain is density*z in [0,6], which is
 * where the 65536/6 = 10922.667 scale constant comes from.
 */
static const uint32_t wc3c_fog_ramp_exp[32] = {
	0x00ae03ff, 0x00910351, 0x007902c0, 0x00630247,
	0x005301e4, 0x00450191, 0x0038014c, 0x00300114,
	0x002700e4, 0x002000bd, 0x001b009d, 0x00160082,
	0x0013006c, 0x000f0059, 0x000d004a, 0x000a003d,
	0x00090033, 0x0007002a, 0x00060023, 0x0005001d,
	0x00040018, 0x00030014, 0x00030011, 0x0003000e,
	0x0002000b, 0x00010009, 0x00020008, 0x00010006,
	0x00010005, 0x00000004, 0x00010004, 0x00000003,
};

/*
 * wc3c_fog_ramp_exp2, transcribed from __CGFogTableExp2@0022e1a0 (128 bytes = 32 words).
 * 1023 * e^(-(2.5i/32)^2) -- the domain is density*z in [0,2.5],
 * matching the 65536/2.5 = 26214.4 scale constant.
 */
static const uint32_t wc3c_fog_ramp_exp2[32] = {
	0x000503ff, 0x001303fa, 0x001e03e7, 0x002803c9,
	0x003203a1, 0x0039036f, 0x003f0336, 0x004202f7,
	0x004402b5, 0x00450271, 0x0043022c, 0x004001e9,
	0x003c01a9, 0x0037016d, 0x00330136, 0x002c0103,
	0x002800d7, 0x002100af, 0x001d008e, 0x00180071,
	0x00140059, 0x00100045, 0x000c0035, 0x000b0029,
	0x0007001e, 0x00060017, 0x00050011, 0x0003000c,
	0x00030009, 0x00020006, 0x00010004, 0x00010003,
};

static inline const uint32_t *wc3c_fog_ramp(uint32_t mode)
{
	switch (mode) {
	case WC3C_FOG_LINEAR:	return wc3c_fog_ramp_linear;
	case WC3C_FOG_EXP:	return wc3c_fog_ramp_exp;
	case WC3C_FOG_EXP2:	return wc3c_fog_ramp_exp2;
	default:		return (const uint32_t *)0;
	}
}

/*
 * The scale and bias __CGValidateFragmentRegisters computes, byte for byte.
 * These are NOT emitted by the fragment producer -- the geometry producer
 * __TC3ValidateFragment@00139894 sends them -- which is the whole reason the
 * encoding looked absent while only the fragment side had been read.
 *
 * LINEAR:  scale = 65536/(end-start), clamped to <= 65536, and 65536 outright
 *          when end == start; bias = -(scale * start).  The vendor's clamp
 *          keeps the pre-clamp value for the bias only when it was accepted,
 *          which is why `scale` is what multiplies `start` in both arms.
 * EXP:     scale = 10922.667 * density (65536/6),   bias = 0.
 * EXP2:    scale = 26214.4  * density (65536/2.5),  bias = 0.
 */
static inline int wc3c_fog_scale_bias(uint32_t mode, float start, float end,
				      float density, float *scale, float *bias)
{
	float s;

	switch (mode) {
	case WC3C_FOG_LINEAR:
		if (end == start) {
			s = 65536.0f;
		} else {
			s = 65536.0f * (1.0f / (end - start));
			if (!(s <= 65536.0f))
				s = 65536.0f;
		}
		*scale = s;
		*bias = -(s * start);
		return 0;
	case WC3C_FOG_EXP:
		*scale = 10922.667f * density;
		*bias = 0.0f;
		return 0;
	case WC3C_FOG_EXP2:
		*scale = 26214.4f * density;
		*bias = 0.0f;
		return 0;
	default:
		return -1;
	}
}

/*
 * The fog colour, packed by the same clamp-and-round the blend colour uses
 * (__CGValidateFragmentRegisters at 00100c8d..00100d9a): red low, and the alpha
 * byte forced to zero by the producer's closing `& 0xffffff`.  Passing alpha 0
 * here makes that structural rather than a masking step.
 */
static inline uint32_t wc3c_pack_fog_color(const float rgb[3])
{
	float rgba[4];

	rgba[0] = rgb[0];
	rgba[1] = rgb[1];
	rgba[2] = rgb[2];
	rgba[3] = 0.0f;
	return wc3c_pack_blend_color(rgba);
}

/*
 * Exact combined RHEL3 __CGValidateFragmentRegisters transaction followed by
 * the dependent __TC3ValidateFunctions vertex modes.
 *
 * Alpha test GL_ALWAYS is optimized away.  GL_NEVER keeps the alpha-test
 * geometry enable but needs no alpha vertex output.  Blend MIN/MAX use the
 * producer's fixed factor word; ADD/SUBTRACT/REVERSE_SUBTRACT carry the four
 * hardware factor selectors in their low nibbles.
 */
static inline void
wc3c_emit_light_function(struct wc3c_stream *s,
			 const struct wc3c_fragment_state *state,
			 uint32_t function)
{
	if (!state->light_function_emit)
		return;
	wc3c_begin(s, WC3C_CMD_STATE_CLIPCULL);	/* register 50: light function */
	wc3c_put(s, WC_TC_LOAD_LIGHT_FUNCTION);
	wc3c_put(s, function);
	wc3c_end(s);
}

static inline void
wc3c_emit_fragment_state(struct wc3c_stream *s,
			 const struct wc3c_fragment_state *state)
{
	uint32_t alpha_depth;
	uint32_t blend_control = 0;
	uint32_t geometry_mode;
	uint32_t vertex_mode;
	int alpha_effective;
	int alpha_output;
	int depth_output;
	int blend_constant = 0;
	int logicop_word;

	if (!state || state->depth_func > 7 || state->alpha_func > 7 ||
	    state->alpha_ref > 255 || state->blend_func > WC3C_BLEND_MAX ||
	    state->texture_units > 2u ||
	    /*
	     * ABI 1.34.  Logic op and blending are mutually exclusive in the
	     * vendor -- its blend arm emits no word at all while logic op is on --
	     * and GL agrees that logic op wins.  Refuse rather than pick one.
	     */
	    (state->logicop && (state->blend || state->logicop_rop > 0xfu)) ||
	    (state->stencil &&
	     (state->stencil_func > 7 || state->stencil_ref > 255 ||
	      state->stencil_value_mask > 255 ||
	      state->stencil_write_mask > 255 ||
	      !wc3c_stencil_op_valid(state->stencil_fail) ||
	      !wc3c_stencil_op_valid(state->stencil_zfail) ||
	      !wc3c_stencil_op_valid(state->stencil_zpass))) ||
	    /* Stencil state with the test off is dead words; the vendor's
	     * disabled arm emits nothing but the cleared geometry bit. */
	    (!state->stencil &&
	     (state->stencil_func || state->stencil_ref ||
	      state->stencil_value_mask || state->stencil_write_mask ||
	      state->stencil_fail || state->stencil_zfail ||
	      state->stencil_zpass)) ||
	    /*
	     * Fog with ONE texture of any target (2D since Pass R1; 3D and cube
	     * since ABI 1.41 -- __TC3ValidateFunctions@00139acc's fog arms do
	     * not read the target, and the Solaris device libraries encode the
	     * same 0xbc + 2*textured + (lit||fog) rule).  ABI 1.53: two units
	     * too, once register 50 goes out -- the complex routine they run
	     * fogs at a constant without its 0x88 (measured: the texel
	     * untouched), so a two-unit fogged frame without the light
	     * function is refused here as it is by the kernel.
	     */
	    (state->fog &&
	     (!wc3c_fog_ramp(state->fog_mode) ||
	      (state->texture && state->texture_units > 1u &&
	       !state->light_function_emit))) ||
	    (state->fog_ramp_reload && !state->fog) ||
	    /* Two units are 2D-only: the vertex mode's target term is idempotent
	     * only for equal targets, and wc_vertex_mode_stride returns 0 -- an
	     * outright refusal -- for 0x20 with any other target. */
	    (state->texture_units == 2u &&
	     (state->texture == 1u ? WC_TC_VERTEX_MODE_TARGET_2D : state->texture) !=
		     WC_TC_VERTEX_MODE_TARGET_2D) ||
	    (state->texture_units && !state->texture) ||
	    (state->destination_alpha &&
	     (!wc3c_color_write_mask_valid(state->color_write_mask) ||
	      (!state->alpha_buffer &&
	       (state->color_write_mask & WC_RGBA8_A_MASK) != WC_RGBA8_A_MASK)))) {
		s->failed = 1;
		return;
	}

	if (state->blend) {
		switch (state->blend_func) {
		case WC3C_BLEND_ADD:
			break;
		case WC3C_BLEND_SUBTRACT:
			blend_control = WC_CG_BLEND_EQUATION_SUBTRACT;
			break;
		case WC3C_BLEND_REVERSE_SUBTRACT:
			blend_control = WC_CG_BLEND_EQUATION_REVERSE_SUBTRACT;
			break;
		case WC3C_BLEND_MIN:
			blend_control = WC_CG_BLEND_EQUATION_MIN;
			break;
		case WC3C_BLEND_MAX:
			blend_control = WC_CG_BLEND_EQUATION_MAX;
			break;
		}
		if (state->blend_func <= WC3C_BLEND_REVERSE_SUBTRACT) {
			if (!wc3c_blend_factor_valid(state->src_rgb) ||
			    !wc3c_blend_factor_valid(state->dst_rgb) ||
			    !wc3c_blend_factor_valid(state->src_alpha) ||
			    !wc3c_blend_factor_valid(state->dst_alpha)) {
				s->failed = 1;
				return;
			}
			blend_control |= state->src_rgb |
					 state->src_alpha << 4 |
					 state->dst_rgb << 8 |
					 state->dst_alpha << 12;
			blend_constant =
				wc3c_blend_factor_is_constant(state->src_rgb) ||
				wc3c_blend_factor_is_constant(state->dst_rgb) ||
				wc3c_blend_factor_is_constant(state->src_alpha) ||
				wc3c_blend_factor_is_constant(state->dst_alpha);
		}
		/*
		 * MIN and MAX force every factor field to ONE, so they never read
		 * the blend colour however the caller filled the selectors in.
		 */
	}

	alpha_effective = state->alpha_test && state->alpha_func != 7;
	alpha_output = wc3c_fragment_needs_alpha(state);
	depth_output = wc3c_fragment_needs_depth(state);

	/*
	 * The depth-write bit comes from the write mask ALONE, independent of the
	 * depth test -- which looks like a GL violation (GL writes no depth when
	 * the test is disabled) but is exactly what the vendor does.
	 * __CGValidateFragmentRegisters@00100c52, depth block:
	 *
	 *   if (bDepthTestEnabled == 0)
	 *           dwTcGeometryMode &= 0xfdffffff;      // clear the depth bit
	 *   else {
	 *           word |= (dwDepthFunc & 7) << 0x10;
	 *           dwTcGeometryMode |= 0x2000000;
	 *   }
	 *   if (bDepthWriteMask != 0)
	 *           word |= 0x80000000;                  // <- mask alone
	 *
	 * so gating the depth unit is the geometry-mode bit's job, not this
	 * word's, and that reliance is the vendor's design rather than an
	 * assumption of ours.  Faithful transcription: do not "correct" it.
	 *
	 * It is unreachable from our own stack in any case -- Mesa's state tracker
	 * only assigns depth_writemask inside the ctx->Depth.Test guard
	 * (st_atom_depth.c:87-92), so depth_write=1 with depth_test=0 never
	 * arrives.
	 */
	alpha_depth = state->depth_write ? WC_CG_ADTST_DEPTH_WRITE : 0;
	if (state->depth_test)
		alpha_depth |= state->depth_func << 16;
	if (alpha_effective)
		alpha_depth |= state->alpha_ref | state->alpha_func << 8;

	/*
	 * The register is live whenever it is emitted, so it goes out while logic
	 * op is on AND once more on the transition back off -- the polygon-stipple
	 * pattern.  Without the second form the previous frame's ROP would stay
	 * latched, because CG_DLCTRL has no enable bit of its own.
	 */
	logicop_word = state->logicop || state->prev_logicop;
	geometry_mode = wc3c_geometry_mode_stencil(state->depth_test,
						  alpha_effective, state->blend,
						  state->texture, state->scissor,
						  state->stencil);
	vertex_mode = wc3c_vertex_mode_units(depth_output, alpha_output,
					     state->texture,
					     state->texture_units ?
						state->texture_units :
						(state->texture ? 1u : 0u));
	if (state->flat_shade)
		geometry_mode |= WC_CG_GEOMETRY_MODE_FLAT;
	if (state->separate_specular && state->texture) {
		/* ABI 1.52: the Cougar and Tomcat halves of separate specular,
		 * both shared registers, both OR'd the way fog's are. */
		geometry_mode |= WC_CG_GEOMETRY_MODE_SEPARATE_SPECULAR;
		vertex_mode |= WC_TC_VERTEX_MODE_SEPARATE_SPECULAR;
	}
	if (state->fog) {
		/*
		 * Both registers are shared, and both producers OR their own
		 * term into them: geometry-mode bit 19 is the fragment fog
		 * enable, vertex-mode bit 0x400000 is what
		 * __TC3ValidateFunctions sets from the same bFogEnabled.
		 */
		geometry_mode |= WC_CG_GEOMETRY_MODE_FOG;
		vertex_mode |= WC_TC_VERTEX_MODE_FOG;
	}

	/*
	 * The frame's low header bits are the payload word count: 8 for the
	 * legacy base form, +2 for blend, +3 for scissor, and +4 for ABI 1.20's
	 * framebuffer write-mask and abstract framebuffer-mode pairs.
	 */
	wc3c_begin(s, WC3C_CMD_STATE_FRAGMENT);
	wc3c_put(s, WC_CG_PACKET_HEADER(8) + (state->blend ? 2u : 0u) +
		    (blend_constant ? 2u : 0u) +
		    (state->scissor ? 3u : 0u) +
		    (state->destination_alpha ? 4u : 0u) +
		    (state->fog ? 2u : 0u) +
		    (state->fog_ramp_reload ? 33u : 0u) +
		    (state->stencil ? 4u : 0u) +
		    (logicop_word ? 2u : 0u));
	wc3c_put(s, WC_CG_ENVELOPE_OPEN_TOKEN);
	wc3c_put(s, WC_CG_ENVELOPE_OPEN);
	wc3c_put(s, WC_CG_WAIT);
	wc3c_put(s, wc3c_route_word(state->texture_units));
	/*
	 * Fog leads, because the producer's 0x1000 (colour) and 0x3e000 (ramp)
	 * dirty branches both run before its 0x600000 scissor branch and its
	 * 0x3c7 alpha/depth branch.
	 */
	if (state->fog) {
		wc3c_put(s, WC_CG_LOAD(0x63, CG_FOGCTRL));
		wc3c_put(s, state->fog_color);
	}
	if (state->fog_ramp_reload) {
		const uint32_t *ramp = wc3c_fog_ramp(state->fog_mode);
		uint32_t i;

		if (!ramp) {
			s->failed = 1;
			return;
		}
		wc3c_put(s, WC_CG_OPCODE(WC_CG_OP_LOAD_FOG_TABLE));
		for (i = 0; i < 32; i++)
			wc3c_put(s, ramp[i]);
	}
	/* The enhanced form follows __CGValidateFragmentRegisters' producer order. */
	if (state->destination_alpha && state->scissor) {
		wc3c_put(s, WC_CG_LOAD_RANGE(0x63, CG_SCISSORLOW, CG_SCISSORHIGH));
		wc3c_put(s, state->scissor_min);
		wc3c_put(s, state->scissor_max);
	}
	wc3c_put(s, WC_CG_LOAD(0x63, CG_ADTSTCTRL));
	wc3c_put(s, alpha_depth);
	/*
	 * ABI 1.34 stencil, in the vendor's own position: its 0x05800000 arm runs
	 * immediately after the 0x3c7 alpha/depth arm and immediately before the
	 * 0x40034 blend arm, which is also ascending register order
	 * (0x20b7 -> 0x20b8 -> 0x20b9 -> 0x20ba).
	 */
	if (state->stencil) {
		wc3c_put(s, WC_CG_LOAD(0x63, CG_STENCTRL));
		wc3c_put(s, wc3c_stencil_control(state->stencil_func,
						 state->stencil_ref,
						 state->stencil_value_mask,
						 state->stencil_fail,
						 state->stencil_zfail,
						 state->stencil_zpass));
		wc3c_put(s, WC_CG_LOAD(0x63, CG_STEN));
		wc3c_put(s, wc3c_stencil_write_word(state->stencil_write_mask));
	}
	if (state->blend) {
		wc3c_put(s, WC_CG_LOAD(0x63, CG_BLNDCTRL));
		wc3c_put(s, blend_control);
	}
	/*
	 * The blend colour sits between the blend control and the write mask, in
	 * both register order and the vendor's code order:
	 * __CGValidateFragmentRegisters writes 0x63000400 at 00101569,
	 * 0x63000800 at 001016be and 0x63008000 at 00101831.
	 */
	if (blend_constant) {
		wc3c_put(s, WC_CG_LOAD(0x63, CG_BLNDCNSTCLR));
		wc3c_put(s, state->blend_color);
	}
	/*
	 * ABI 1.34 logic op.  0x20be follows the blend colour's 0x20bb, which is
	 * both the vendor's code order (its 0xc0400 arm runs after the 0x8 blend
	 * colour arm) and ascending register order.  It sits BEFORE the legacy
	 * scissor position below, which has been out of register order since ABI
	 * 1.12 and is why ABI 1.20 moved scissor to the front of the frame.
	 */
	if (logicop_word) {
		wc3c_put(s, WC_CG_LOAD(0x63, CG_DLCTRL));
		wc3c_put(s, wc3c_logicop_control(state->logicop,
						state->logicop_rop));
	}
	/*
	 * Bank 0x63 registers 3 and 4, in ascending register order, exactly as
	 * __CGValidateFragmentRegisters emits them.
	 */
	if (!state->destination_alpha && state->scissor) {
		wc3c_put(s, WC_CG_LOAD_RANGE(0x63, CG_SCISSORLOW, CG_SCISSORHIGH));
		wc3c_put(s, state->scissor_min);
		wc3c_put(s, state->scissor_max);
	}
	if (state->destination_alpha) {
		wc3c_put(s, WC_CG_LOAD(0x63, CG_IMGWRTMASK));
		wc3c_put(s, state->color_write_mask);
		wc3c_put(s, WC_CG_LOAD(0x64, CG_PLSCTRL));
		/* The kernel replaces this abstract bit with target->color_mode | bit. */
		wc3c_put(s, state->alpha_buffer ? 0 : WC_CG_PLSCTRL_NO_ALPHA);
	}
	wc3c_put(s, WC_CG_LOAD(0x61, CG_GCR));
	wc3c_put(s, geometry_mode);
	wc3c_put(s, WC_CG_PACKET_HEADER(2));
	wc3c_put(s, WC_CG_ENVELOPE_CLOSE);
	wc3c_put(s, WC_CG_ENVELOPE_CLOSE_TOKEN);
	wc3c_end(s);

	wc3c_put_vertex_modes(s, vertex_mode, state->polygon_front,
			      state->polygon_back);
	if (!state->fog) {
		wc3c_emit_light_function(s, state, 0u);
		return;
	}

	/*
	 * The geometry-side producer, __TC3ValidateFragment@00139894.  This is
	 * what actually feeds the ramp: the fragment registers above carry the
	 * colour and the curve, but the coordinate is computed in the geometry
	 * engine from eye distance using this scale and bias.
	 *
	 * Word order is the state frame's, not a guess -- the vendor emits
	 * `flFogScale` then `(&flFogScale)[1]`, and WCTC3StateFrame lays out
	 * flFogScale, flFogDerivedBias, flFogOffset, flFogBias at slots 53..56.
	 *
	 * GL_FOG_OFFSET_SGIX is not exposed, so the offset is zero and the
	 * derived bias collapses to the bias -- exactly the vendor's disabled
	 * arm (`flFogOffset = 0; flFogDerivedBias = flFogBias`).
	 */
	wc3c_begin(s, WC3C_CMD_STATE_RASTER);	/* fog scale + derived bias */
	wc3c_put(s, WC_TC_LOAD_FOG_SCALE);
	wc3c_put_f(s, state->fog_scale);
	wc3c_put_f(s, state->fog_bias);
	wc3c_end(s);

	wc3c_begin(s, WC3C_CMD_STATE_RASTER);	/* fog offset + bias */
	wc3c_put(s, WC_TC_LOAD_FOG_OFFSET);
	wc3c_put_f(s, 0.0f);
	wc3c_put_f(s, state->fog_bias);
	wc3c_end(s);

	/*
	 * __TC3ValidateFunctions' fog arms, and they have to come after the
	 * default state block and any texture block, both of which emit the
	 * unfogged 0xbc/0x1a every draw -- which is also what disarms fog for
	 * free on the next unfogged draw, with nothing to emit here.
	 *
	 * 0xbd is the untextured fog vertex output function.  Pass R1 closes 0xbf
	 * for this driver's pre-lit, one-2D-texture state: unit 0 is enabled, unit
	 * 1 is disabled, dwTexCoordFunction is 0xa0, no complex-light flag is set,
	 * and the lighting-selector low nibble is zero.  ABI 1.41 extends 0xbf to
	 * one 3D or cube texture on the same producer: its arm tests only
	 * (ef & 0x300) and, for the 0xbd exception, unit 1, the texcoord function
	 * and a lighting-selector nibble above 5 -- never the target.  0x1b remains
	 * __TC3VertexFunctionTable[0x44]: selector bit value 4 is "texture OR
	 * fog", so either fog form asks for the same packed-vertex selector.
	 */
	wc3c_begin(s, WC3C_CMD_STATE_CLIPCULL);	/* vertex output function */
	wc3c_put(s, WC_TC_LOAD_VERTEX_OUTPUT_FUNCTION);
	wc3c_put(s, state->texture ? WC_TC_VERTEX_OUTPUT_FN(1, 1) : WC_TC_VERTEX_OUTPUT_FN(0, 1));
	wc3c_end(s);

	/*
	 * Register 58 again: the same value the texture block chose.  Fog adds
	 * nothing to the vertex-state mask a texture already set (bit 4 is
	 * "texture OR fog"), so a 3D/cube target keeps table[mask|0x40] = 0x21
	 * and a 2D one (or no texture) 0x1b.  Re-emitting 0x1b over a 3D/cube
	 * state was the one thing the ABI 1.41 hardware run caught: the kernel's
	 * selector pin rejected the draw.
	 */
	wc3c_begin(s, WC3C_CMD_STATE_CLIPCULL);	/* packed-vertex selector */
	wc3c_put(s, WC_TC_LOAD_EXEC_FUNCTION);
	/* Two units set vertex-state mask bit 0x80 exactly as a 3D/cube
	 * target does (__TC3ValidateFunctions: `(ef & 0x300) && (ef &
	 * 0x80600)`), so their row is 0x21 too. */
	wc3c_put(s, (state->texture == WC_TC_VERTEX_MODE_TARGET_3D ||
		     state->texture == WC_TC_VERTEX_MODE_TARGET_CUBE ||
		     state->texture_units == 2u ||
		     /* ABI 1.81: texgen / a live matrix beside fog */
		     (state->texture && state->complex_texcoord)) ?
		    WC_TC_EXEC_STR_PACKED : WC_TC_EXEC_CULL_TEX);
	wc3c_end(s);

	wc3c_emit_light_function(s, state, 0x88u);
}

/*
 * Texture unit 0: the sampler/target bind block, the coordinate-routing block,
 * and the geometry-side registers a textured draw changes.  Emitted in the
 * RHEL3 producer order -- sampler (__C3ValidateTexturing, reached through
 * __C3ValidateSystem), then __TC3ValidateTexturing's texture matrix, texgen
 * selectors, wrap and texcoord function, then __TC3ValidateFunctions' vertex
 * modes and output-function selectors, then __TC3ValidateSystem's own tail.
 *
 * MUST BE EMITTED BEFORE wc3c_emit_fragment_state.  The kernel arms a "next
 * entry must be VMODES" requirement when a fragment transition implies a new
 * vertex mode, so the fragment block has to be the last thing that moves the
 * mode.  Emitting texturing first also matches the vendor, whose sampler
 * validator runs before the fragment registers are published.
 *
 * `frag` may be NULL (no depth/alpha/blend); when non-NULL its `texture` flag
 * must agree with `tex->enabled` so both blocks compose the same geometry and
 * vertex modes.
 *
 * THREE OF THE PACKETS ARE TRANSITION-GATED.  `tex->prev_enabled` and
 * `tex->prev_wrap` say what the previous state was, and the gates below
 * reproduce the vendor's exactly
 * (docs/11-textures.md section 11.6, the "exact live
 * gate" table and the transition ledger):
 *
 *   B  0x1c453002 wrap control  only while a unit is effectively enabled
 *   A  0x1c019801 texcoord fn   only on a real on/off transition
 *   C  0x1c00d801 lighting ctl  only when register 27 actually changes
 *
 * These reproduce the vendor and are correct, but note that the reason
 * originally recorded here -- that emitting them unconditionally broke an
 * otherwise-proven untextured triangle -- was RETRACTED by
 * docs/11-textures.md section 11.6: that symptom was a
 * probe waiting on the DRAW's source-consumed fence instead of pairing
 * SUBMIT_FINISH with WAIT_RENDER, so it was reading BAR0 mid-render.  The
 * gating stands on the RHEL3 producer evidence alone.
 *
 * The remaining packets carry values the hardware-proven untextured path
 * already emits every draw, so they stay unconditional.
 *
 * Word-level evidence for every value:
 * docs/11-textures.md section 11.6 covers
 * 5a-5i and 8, and the load/use frame of p3_texture_word_level_spec section 7.
 */
static inline void
wc3c_emit_texture_state_units(
	struct wc3c_stream *s, const struct wc3c_texture_state *tex,
	const struct wc3c_texture_state *tex1,
	const struct wc3c_fragment_state *frag,
	const struct wc3c_primitive_raster_state *raster)
{
	uint32_t geometry_mode;
	uint32_t vertex_mode;
	uint32_t texture_bits;
	uint32_t clip_output;
	uint32_t wrap;
	uint32_t target_mode;
	uint32_t combine, rgb_operand, alpha_operand;
	uint32_t combine1 = 0, rgb_operand1 = 0, alpha_operand1 = 0;
	uint32_t target_mode1 = 0, levels1 = 0;
	uint32_t depth;
	uint32_t map_count;
	uint32_t units;
	uint32_t i;
	int enabled;

	if (!tex) {
		s->failed = 1;
		return;
	}
	if (tex1 && !tex1->enabled)
		tex1 = (const struct wc3c_texture_state *)0;
	/*
	 * Unit 1 without unit 0 is not a state this driver builds.  The vendor
	 * does reach it -- __C3ValidateTexturing keeps the two units independent
	 * and only kills a unit whose combiner names an unbound texture -- but
	 * every value below assumes both units carry the same 2D target, which is
	 * what makes the vertex mode's target term idempotent and the packed
	 * layout exactly four coordinate floats.  A lone unit 1 is lowered onto
	 * unit 0 in Mesa (commit eff8587a608) and never reaches here.
	 */
	if (tex1 && (!tex->enabled ||
		     tex->target != WC3C_TEX_TARGET_2D ||
		     tex1->target != WC3C_TEX_TARGET_2D)) {
		s->failed = 1;
		return;
	}
	units = tex1 ? 2u : (tex->enabled ? 1u : 0u);
	enabled = tex->enabled ? 1 : 0;
	texture_bits = enabled ? wc3c_tex_vertex_bits(tex->target) : 0;
	if (!wc3c_tex_target_valid(tex->target) ||
	    (frag && (frag->texture == 1u ? WC_TC_VERTEX_MODE_TARGET_2D : frag->texture) !=
	     texture_bits) ||
	    /*
	     * The unit COUNT has to agree as well, for the same reason the target
	     * bits do: both blocks recompose one vertex-mode register, and the
	     * fragment block goes out last.  A two-unit texture block against a
	     * fragment state that still says one unit would emit 0x20 here and
	     * clear it there, which the kernel refuses for the whole submission.
	     * Zero keeps meaning "derive", so it is only wrong when it would
	     * derive 1 against a real second unit.
	     */
	    (frag && units == 2u && frag->texture_units != 2u)) {
		s->failed = 1;
		return;
	}
	if (tex->min_filter > WC3C_TEXFILTER_LAST ||
	    tex->mag_filter > WC3C_TEXFILTER_LINEAR ||
	    tex->levels > WC3C_TEX_MAX_LEVELS ||
	    /*
	     * A mip chain is only meaningful on a target whose slots are levels.
	     * Cube maps spend their slots on the six faces (see the [face][level]
	     * note in docs/11-textures.md section 11.8), so refuse the
	     * combination outright rather than emit a header whose bits mean two
	     * different things at once.
	     */
	    (tex->levels > 1u && tex->target == WC3C_TEX_TARGET_CUBE) ||
	    tex->wrap_s > WC3C_TEXWRAP_CLAMP_TO_BORDER ||
	    tex->wrap_t > WC3C_TEXWRAP_CLAMP_TO_BORDER ||
	    tex->wrap_r > WC3C_TEXWRAP_CLAMP_TO_BORDER ||
	    tex->env_mode > WC3C_TEXENV_COMBINE ||
	    tex->base_format > WC3C_TEX_BASE_INTENSITY ||
	    !wc3c_tex_memory_format_valid(tex->memory_format)) {
		s->failed = 1;
		return;
	}
	depth = tex->depth ? tex->depth : 1u;
	map_count = wc3c_tex_map_count(tex->target);
	if (enabled) {
		if (!wc3c_tex_extent_valid(tex->width) ||
		    !wc3c_tex_extent_valid(tex->height) ||
		    !wc3c_tex_extent_valid(depth) ||
		    (tex->target != WC3C_TEX_TARGET_3D && depth != 1u) ||
		    (tex->target == WC3C_TEX_TARGET_CUBE &&
		     tex->width != tex->height)) {
			s->failed = 1;
			return;
		}
		for (i = 0; i < 5; i++) {
			if (tex->target != WC3C_TEX_TARGET_CUBE &&
			    tex->cube_address[i]) {
				s->failed = 1;
				return;
			}
		}
		/*
		 * No level PAST the count may carry an address -- a stale one left
		 * in the array would otherwise be bound silently.
		 *
		 * Deliberately not the converse: presence cannot be inferred from
		 * a non-zero address, because **0 is a legitimate texture
		 * address**.  It is the first allocation the pool hands out, and
		 * level 0 routinely gets it.  Requiring `level_address[i] != 0`
		 * for every named level therefore rejected any chain whose level
		 * landed at the bottom of the pool.  The count is authoritative;
		 * wildcat_cs_bind_texture_levels fills every entry below it and
		 * zeroes the rest, so the tail check below is the only one that
		 * can catch a real inconsistency.
		 */
		for (i = tex->levels > 1u ? tex->levels : 1u;
		     i < WC3C_TEX_MAX_LEVELS; i++) {
			if (tex->level_address[i]) {
				s->failed = 1;
				return;
			}
		}
	} else if (tex->width || tex->height || tex->depth || tex->address ||
		   tex->cube_address[0] || tex->cube_address[1] ||
		   tex->cube_address[2] || tex->cube_address[3] ||
		   tex->cube_address[4]) {
		s->failed = 1;
		return;
	}

	/*
	 * Filters live in dwTargetModeWord bits [11:8]; every target base has them
	 * clear, which is NEAREST/NEAREST.  Bits [7:4] are the TOP level and [3:0]
	 * the base level, from __CGValidateTexture:
	 *
	 *   dwTargetModeWord = (word & 0xfffff000) | base | last << 4
	 *                    | minFilterBits | magFilterBits;
	 *
	 * The base level is always 0 here -- GL_TEXTURE_BASE_LEVEL is not exposed,
	 * and a non-zero base would also have to be added to each log2 extent in
	 * the configuration word, which wc3c_tex_configuration does not do.
	 */
	target_mode = wc3c_tex_target_mode(tex->target) |
		      wc3c_tex_min_filter_bits(tex->min_filter) |
		      (tex->mag_filter == WC3C_TEXFILTER_LINEAR ? WC_CG_TEX_MAG_LINEAR : 0u) |
		      ((tex->levels > 1u ? tex->levels - 1u : 0u) << 4) |
		      wc3c_tex_lod_bias_bits(tex->lod_bias);
	if (!wc3c_tex_unit_env_words(tex, 0, units, &combine, &rgb_operand,
				     &alpha_operand)) {
		s->failed = 1;
		return;
	}
	if (tex1) {
		/* ABI 1.94: unit 1 carries a mip chain of its own, built the
		 * way unit 0's is. */
		if (tex1->min_filter > WC3C_TEXFILTER_LAST ||
		    tex1->mag_filter > WC3C_TEXFILTER_LINEAR ||
		    tex1->levels > WC3C_TEX_MAX_LEVELS ||
		    tex1->wrap_s > WC3C_TEXWRAP_CLAMP_TO_BORDER ||
		    tex1->wrap_t > WC3C_TEXWRAP_CLAMP_TO_BORDER ||
		    tex1->wrap_r != WC3C_TEXWRAP_REPEAT ||
		    tex1->env_mode > WC3C_TEXENV_COMBINE ||
		    tex1->base_format > WC3C_TEX_BASE_INTENSITY ||
		    !wc3c_tex_memory_format_valid(tex1->memory_format) ||
		    !wc3c_tex_extent_valid(tex1->width) ||
		    !wc3c_tex_extent_valid(tex1->height) ||
		    (tex1->depth && tex1->depth != 1u) ||
		    tex1->cube_address[0] || tex1->cube_address[1] ||
		    tex1->cube_address[2] || tex1->cube_address[3] ||
		    tex1->cube_address[4] ||
		    !wc3c_tex_unit_env_words(tex1, 1, units, &combine1,
					     &rgb_operand1, &alpha_operand1)) {
			s->failed = 1;
			return;
		}
		/* No address past unit 1's count either (see unit 0's). */
		for (i = tex1->levels > 1u ? tex1->levels : 1u;
		     i < WC3C_TEX_MAX_LEVELS; i++) {
			if (tex1->level_address[i]) {
				s->failed = 1;
				return;
			}
		}
		levels1 = tex1->levels > 1u ? tex1->levels : 1u;
		target_mode1 = wc3c_tex_target_mode(WC3C_TEX_TARGET_2D) |
			wc3c_tex_min_filter_bits(tex1->min_filter) |
			(tex1->mag_filter == WC3C_TEXFILTER_LINEAR ? WC_CG_TEX_MAG_LINEAR : 0u) |
			((levels1 - 1u) << 4) |
			wc3c_tex_lod_bias_bits(tex1->lod_bias);
	}

	geometry_mode = wc3c_geometry_mode(frag && frag->depth_test,
					  frag && frag->alpha_test &&
					  frag->alpha_func != 7,
					  frag && frag->blend, enabled,
					  frag && frag->scissor);
	vertex_mode = wc3c_vertex_mode_units(wc3c_fragment_needs_depth(frag),
					     wc3c_fragment_needs_alpha(frag),
					     texture_bits, units);
	clip_output = wc3c_clip_output_function_units(raster, enabled, units);
	/* ABI 1.75: the same GL_FLAT bit the fragment block sends -- one
	 * register, written by both. */
	if (frag && frag->flat_shade)
		geometry_mode |= WC_CG_GEOMETRY_MODE_FLAT;
	if (frag && frag->separate_specular && enabled && units == 1u) {
		/* ABI 1.52: separate specular -- geometry mode bit 0x40000,
		 * vertex mode bit 0x100000, and the clip-output row with the
		 * specular term (__TC3ClipOutputFunctionsTable[5 | 2]). */
		geometry_mode |= WC_CG_GEOMETRY_MODE_SEPARATE_SPECULAR;
		vertex_mode |= WC_TC_VERTEX_MODE_SEPARATE_SPECULAR;
		clip_output = WC_TC_CLIP_OUTPUT_FN_SPECULAR;
	}
	/*
	 * Register 166.  Unit 1's nibble is the same three tests shifted four
	 * bits (0x10 << unit*4), and bit 31 is the `local_30 = 0x80000000` that
	 * unit 1's own enable set in __TC3ValidateTexturing -- the vendor writes
	 * that flag straight into the register, so it goes out here too.  Only
	 * unit 0's nibble reaches the geometry lighting control (packet C), which
	 * masks with 0xf0.
	 */
	wrap = enabled ? wc3c_tex_repeat_mask(tex->target, tex->wrap_s,
					     tex->wrap_t, tex->wrap_r) : 0;
	if (tex1)
		wrap |= WC_TC_WRAP_TWO_UNITS |
			(wc3c_tex_repeat_mask(WC3C_TEX_TARGET_2D, tex1->wrap_s,
					      tex1->wrap_t, tex1->wrap_r) << 4);

	wc3c_begin(s, WC3C_CMD_STATE_TEXTURE);
	if (enabled) {
		/*
		 * The entry header carries its own length: the low bits are the
		 * word count minus four, which is what the five transcribed
		 * constants all are (10->0x06, 20->0x10, 31->0x1b, 36->0x20,
		 * 41->0x25).  A mip chain lengthens the entry by one word per
		 * extra level, so the count has to be computed rather than
		 * chosen from a table -- emitting the 31-word constant for a
		 * 38-word entry is exactly how this first failed, and the
		 * kernel rejected the whole submission for it.
		 */
		wc3c_put(s, WC_CG_PACKET_HEADER(26u + (map_count == 6 ? 6u :
					       (tex->levels > 1u ?
						tex->levels : 1u)) +
					 (tex1 ? 9u + levels1 : 0u)));
		wc3c_put(s, WC_CG_ENVELOPE_OPEN_TOKEN);
		wc3c_put(s, WC_CG_ENVELOPE_OPEN);
		wc3c_put(s, WC_CG_WAIT);
		/*
		 * Word 4 is dwTcStateWord00, whose bits [23:16] are a route/mode
		 * code: 0xff broadcast, 0x08 multitexture.  __C3ValidateTexturing
		 * rewrites the context's copy as `(old & 0xff00ffff) | 0x00080000`
		 * exactly when unit 1's texture is consumed, and the kernel's
		 * C3FillTextureFrame@00026220 independently picks 0x54080000 on its
		 * loadType & 0x1000 arm.  Two witnesses, one substitution.
		 */
		wc3c_put(s, tex1 ? WC_CG_ROUTING_TWO_UNITS : WC_CG_ROUTING_BROADCAST);
		/*
		 * The two five-word texture-environment records.
		 * __C3ValidateTexturing emits BOTH unconditionally, ahead of the
		 * frames, and this is the packet that actually applies the texture:
		 * without the combine equation the unit contributes nothing and a
		 * textured draw comes out as pure vertex colour.
		 *
		 * Each unit's combine/RGB/alpha triple comes from the exact vendor
		 * base-format matrix, with unit 1's two 4-bit source selectors
		 * carrying 1 instead of 0 so it reads its own texture.
		 *
		 * The fifth word of each record is stage register 3, the PACKED
		 * ENVIRONMENT COLOUR (ABI 1.35).  Only GL_BLEND reads it, and
		 * `env_color` is zero for every other mode, so a MODULATE or
		 * REPLACE stream is byte-identical to what pre-1.35 emitted.  The
		 * vendor keeps it in the context and re-sends it with every
		 * validation regardless of mode (__C3ValidateTexturing's tail
		 * copies aC3TextureUnitPackets[unit].dwEnvironmentColorPacked
		 * unconditionally), which is exactly what this does.
		 *
		 * With no bound unit-1 texture the vendor explicitly zeroes its
		 * combine equation and leaves the other three words at their zero
		 * initialisation, which is what tears the unit down.
		 */
		wc3c_put(s, WC_CG_LOAD_TEX_STAGE(0, 0xf));
		wc3c_put(s, combine);
		wc3c_put(s, rgb_operand);
		wc3c_put(s, alpha_operand);
		wc3c_put(s, tex->env_color);
		wc3c_put(s, WC_CG_LOAD_TEX_STAGE(1, 0xf));
		wc3c_put(s, combine1);
		wc3c_put(s, rgb_operand1);
		wc3c_put(s, alpha_operand1);
		wc3c_put(s, tex1 ? tex1->env_color : 0u);
		/*
		 * The sampler group.  With one unit it is broadcast to both
		 * Cougars, which is what makes a single texture usable by either.
		 * With two units the unit index IS the Cougar index -- C3TexSetMasks
		 * takes allocMask = 1 << unit and __CGLoadTextureFrames routes
		 * unit 0 with 0x5c000001 and unit 1 with 0x5c000002 -- so each
		 * unit's six registers and its level-0 address go to its own
		 * Cougar.  The texels stay mirrored on both (this driver's
		 * allocator has one address space), so each Cougar can serve
		 * whichever image its unit names.
		 */
		wc3c_put(s, tex1 ? WC_CG_LOAD_ROUTING_COUGAR(0) : WC_CG_SET_PIPELINE_LOAD_ROUTING(3));
		wc3c_put(s, WC_CG_TEX_SAMPLER_GROUP);		/* 6 sampler registers */
		wc3c_put(s, target_mode);		/* target + min/mag filter */
		/* configuration: log2 extents + format + wrap.  See
		 * wc3c_tex_configuration -- zero here means a 1x1 texture. */
		wc3c_put(s, wc3c_tex_configuration(tex->width, tex->height,
						   depth, tex->wrap_s,
						   tex->wrap_t,
						   tex->target == WC3C_TEX_TARGET_3D ?
							tex->wrap_r : 0) |
			    tex->memory_format);
		/* LOD clamp.  A single-level texture wants it fully open, which
		 * is the word this driver always used to send. */
		wc3c_put(s, tex->levels > 1u ?
			 wc3c_tex_lod_clamp(tex->min_lod, tex->max_lod) :
			 WC3C_TEX_LOD_OPEN);
		wc3c_put(s, 0x00000000);		/* colour key (the vendor leaves this stale) */
		wc3c_put(s, 0x00000000);		/* misc control: SGIS colour mask */
		wc3c_put(s, tex->border_color);		/* packed RGBA8 border colour */
		/*
		 * The address header names one slot per bound map, bit 3 being
		 * slot 0 (C3FillTextureFrame: `*hdr |= 8 << lod` per required
		 * level, then one address word per set bit, ascending) -- bank
		 * 0x62 bit 3 is CG_TXTMAP0BASEADD, so `8 << lod` is exactly
		 * WC_CG_LOAD(0x62, CG_TXTMAP0BASEADD + lod).
		 *
		 *   single level      0x62000008          slot 0
		 *   N levels          0x62000000 | sum(8 << lod)
		 *   cube, 6 faces     0x620001f8          slots 0..5
		 *
		 * The cube header is the vendors' consecutive layout (RHEL3
		 * frame mask 0x3f -> 0x620001f8; Solaris 0x622001ff), faces in
		 * +X,-X,+Y,-Y,+Z,-Z order, one per slot.  An earlier version
		 * was 0x62888888 -- our own dump misread as a Solaris capture --
		 * whose bits 19/23 sent faces 4 and 5 to the colour key and
		 * CG_TXTSETUPCTRL; the fix was hardware-gated
		 * (docs/11-textures.md section 11.7).  Cubes are single-level on
		 * this silicon -- Solaris forces the cube's max-level field to 0
		 * and allocates texel*W*H*6 -- so the slots carry faces, never a
		 * chain, and Mesa diverts mipmapped-cube draws.
		 */
		if (map_count == 6) {
			wc3c_put(s, WC_CG_TEX_CUBE_ADDR_HEADER);
			wc3c_put(s, tex->address);
			for (i = 0; i + 1 < map_count; i++)
				wc3c_put(s, tex->cube_address[i]);
		} else {
			uint32_t levels = tex->levels > 1u ? tex->levels : 1u;
			uint32_t header = WC_CG_OPCODE(0x62);

			for (i = 0; i < levels; i++)
				header |= WC_CG_LOAD(0x62,
						     CG_TXTMAP0BASEADD + i);
			wc3c_put(s, header);
			wc3c_put(s, tex->address);
			for (i = 1; i < levels; i++)
				wc3c_put(s, tex->level_address[i]);
		}
		if (tex1) {
			wc3c_put(s, WC_CG_LOAD_ROUTING_COUGAR(1));		/* unit 1 == Cougar 1 */
			wc3c_put(s, WC_CG_TEX_SAMPLER_GROUP);
			wc3c_put(s, target_mode1);
			wc3c_put(s, wc3c_tex_configuration(tex1->width,
							   tex1->height, 1u,
							   tex1->wrap_s,
							   tex1->wrap_t, 0) |
				    tex1->memory_format);
			wc3c_put(s, levels1 > 1u ?
				 wc3c_tex_lod_clamp(tex1->min_lod,
						    tex1->max_lod) :
				 WC3C_TEX_LOD_OPEN);
			wc3c_put(s, 0x00000000);
			wc3c_put(s, 0x00000000);
			wc3c_put(s, tex1->border_color);
			{
				uint32_t header = WC_CG_OPCODE(0x62);

				for (i = 0; i < levels1; i++)
					header |= WC_CG_LOAD(0x62,
							     CG_TXTMAP0BASEADD + i);
				wc3c_put(s, header);
			}
			wc3c_put(s, tex1->address);
			for (i = 1; i < levels1; i++)
				wc3c_put(s, tex1->level_address[i]);
		}
		wc3c_put(s, WC_CG_LOAD_ROUTING_ALL);
		wc3c_put(s, WC_CG_LOAD(0x61, CG_GCR));
		wc3c_put(s, geometry_mode);
	} else if (tex->prev_enabled) {
		/*
		 * REAL DISABLE TRANSITION.  __C3ValidateTexturing writes its
		 * ten-word 0x6d block unconditionally (the `pCommandCursor += 10`
		 * at its tail is outside the enabled arm) and explicitly zeroes
		 * dwCombineEquation for a unit with no bound texture.  Re-sending
		 * both records zeroed is what actually tears the unit down.
		 *
		 * Without it the unit keeps sampling on a draw that carries no
		 * texcoord at all: an untextured triangle came out in texture
		 * colours, varying per pixel.  Invisible under GL_MODULATE against
		 * a white texel, immediate under GL_REPLACE.
		 *
		 * This arm is reached ONLY on a genuine enabled->disabled
		 * transition.  Emitting it in a never-textured context is a
		 * different thing entirely -- the vendor's gate never opens there,
		 * and doing it anyway stopped the triangle painting at all.
		 */
		wc3c_put(s, WC_CG_PACKET_HEADER(16));
		wc3c_put(s, WC_CG_ENVELOPE_OPEN_TOKEN);
		wc3c_put(s, WC_CG_ENVELOPE_OPEN);
		wc3c_put(s, WC_CG_WAIT);
		wc3c_put(s, WC_CG_ROUTING_BROADCAST);
		wc3c_put(s, WC_CG_LOAD_TEX_STAGE(0, 0xf));
		wc3c_put(s, 0x00000000);
		wc3c_put(s, 0x00000000);
		wc3c_put(s, 0x00000000);
		wc3c_put(s, 0x00000000);
		wc3c_put(s, WC_CG_LOAD_TEX_STAGE(1, 0xf));
		wc3c_put(s, 0x00000000);
		wc3c_put(s, 0x00000000);
		wc3c_put(s, 0x00000000);
		wc3c_put(s, 0x00000000);
		wc3c_put(s, WC_CG_LOAD(0x61, CG_GCR));
		wc3c_put(s, geometry_mode);
	} else {
		/*
		 * Never textured: the vendor's gate never opens, so
		 * __C3ValidateTexturing does not run and no 0x6d record is sent.
		 * Hardware-proved untextured stream; keep it byte-identical.
		 */
		wc3c_put(s, WC_CG_PACKET_HEADER(6));
		wc3c_put(s, WC_CG_ENVELOPE_OPEN_TOKEN);
		wc3c_put(s, WC_CG_ENVELOPE_OPEN);
		wc3c_put(s, WC_CG_WAIT);
		wc3c_put(s, WC_CG_ROUTING_BROADCAST);
		wc3c_put(s, WC_CG_LOAD(0x61, CG_GCR));
		wc3c_put(s, geometry_mode);
	}

	wc3c_put(s, WC_CG_PACKET_HEADER(2));
	wc3c_put(s, WC_CG_ENVELOPE_CLOSE);
	wc3c_put(s, WC_CG_ENVELOPE_CLOSE_TOKEN);
	wc3c_end(s);

	/*
	 * NOT EMITTED FOR ONE UNIT: the unit-0 texture matrix (registers 94..109,
	 * packet 0x1d02f010) and the four texgen function selectors (registers
	 * 110..113, packet 0x10837004 with 0xa8 = "no texgen, take this
	 * coordinate from the vertex").
	 *
	 * __TC3ValidateTexturing@00138dc4 does emit both for unit 0, ahead of the
	 * wrap packet, whenever dwTextureControl0ChangedMask opens its gates
	 * (00138e48 `& 0x80300`, 00138f84 `& 0x1f300`) -- and the no-texgen arm at
	 * 00139325 is the arm a plain textured draw takes, so they are genuinely
	 * on the vendor's path and this driver has never written those registers.
	 *
	 * They were implemented and then removed: a hardware bisect
	 * showed the textured quad samples every texel correctly WITHOUT them once
	 * the sampler's `configuration` word carries the real extents, so they are
	 * not required for the bounded 2D/RGBA8/no-texgen/identity-matrix case.
	 * dwTexCoordFunction 0xa0 means "no texgen, identity matrix", and the
	 * hardware evidently consults neither register block under it.
	 *
	 * TWO UNITS ARE DIFFERENT.  `local_30 = 0x80000000` the moment unit 1 is
	 * enabled makes both units' matrix and texgen blocks unconditional, and
	 * dwTexCoordFunction becomes 0xa6 -- a different microcode selector that no
	 * bisect covers.  So the two-unit stream follows the vendor and sends all
	 * four blocks, as CMD_STATE_TEXCOORD, with the identity matrices (a
	 * two-unit texture matrix is folded into the coordinates).  ABI 1.91:
	 * each unit's own codes, and its GL_OBJECT_LINEAR planes between its
	 * matrix and codes exactly as the one-unit form below (unit 1's rows are
	 * registers 150..165); 0xa8 throughout without texgen.
	 */
	if (tex1) {
		const struct wc3c_texture_state *unit_tex[2] = { tex, tex1 };
		static const uint32_t hdr_matrix[2] = {
			WC_TC_LOAD_TEXTURE_MATRIX,		/* registers 94..109 */
			WC_TC_LOAD_TEXTURE_MATRIX_UNIT1		/* registers 130..145 */
		};
		static const uint32_t hdr_codes[2] = {
			WC_TC_LOAD_TEXGEN_FUNCTIONS,		/* registers 110..113 */
			WC_TC_LOAD_TEXGEN_FUNCTIONS_UNIT1	/* registers 146..149 */
		};
		unsigned int unit;

		wc3c_begin(s, WC3C_CMD_STATE_TEXCOORD);
		for (unit = 0; unit < 2; unit++) {
			const uint32_t codes = unit_tex[unit]->texgen_codes;
			unsigned int rows = 0;

			for (i = 0; i < 4; i++)
				if (((codes >> (8u * i)) & 0xffu) ==
				    WC3C_TEXGEN_OBJECT)
					rows = i + 1;
			wc3c_put(s, hdr_matrix[unit]);
			for (i = 0; i < 16; i++)
				wc3c_put(s, (i % 5u) ? 0x00000000u : WC_F32_ONE);
			if (rows) {
				wc3c_put(s, unit ?
					 WC_TC_LOAD_TEXGEN_PLANES_UNIT1(4u * rows) :
					 WC_TC_LOAD_TEXGEN_PLANES(4u * rows));
				for (i = 0; i < 4u * rows; i++)
					wc3c_put_f(s, unit_tex[unit]->
						   texgen_planes[i / 4u][i % 4u]);
			}
			wc3c_put(s, hdr_codes[unit]);
			for (i = 0; i < 4; i++)
				wc3c_put(s, codes ? (codes >> (8u * i)) & 0xffu :
						    WC_TC_TEXGEN_OFF);
		}
		wc3c_end(s);
	} else if (enabled && (tex->texgen_codes || tex->texture_matrix_live)) {
		/*
		 * ABI 1.50: the one-unit texgen form -- __TC3ValidateTexturing's
		 * unit-0 matrix and function-code blocks, which its changed-mask
		 * gates (& 0x80300 / & 0x1f300) open whenever texgen state is
		 * dirty.  ABI 1.80: the matrix is the live one when there is one,
		 * and the GL_OBJECT_LINEAR planes go between the two blocks, as
		 * many rows as reach the highest linear coordinate (the vendor's
		 * n; zero rows, no block, without one).
		 */
		unsigned int rows = 0;

		for (i = 0; i < 4; i++)
			if (((tex->texgen_codes >> (8u * i)) & 0xffu) ==
			    WC3C_TEXGEN_OBJECT)
				rows = i + 1;
		wc3c_begin(s, WC3C_CMD_STATE_TEXCOORD);
		wc3c_put(s, WC_TC_LOAD_TEXTURE_MATRIX);		/* registers 94..109 */
		for (i = 0; i < 16; i++) {
			if (tex->texture_matrix_live)
				wc3c_put_f(s, tex->texture_matrix[i]);
			else
				wc3c_put(s, (i % 5u) ? 0x00000000u : WC_F32_ONE);
		}
		if (rows) {
			wc3c_put(s, WC_TC_LOAD_TEXGEN_PLANES(4u * rows));	/* registers 114..129 */
			for (i = 0; i < 4u * rows; i++)
				wc3c_put_f(s, tex->texgen_planes[i / 4u][i % 4u]);
		}
		wc3c_put(s, WC_TC_LOAD_TEXGEN_FUNCTIONS);		/* registers 110..113 */
		for (i = 0; i < 4; i++)
			wc3c_put(s, tex->texgen_codes ?
				 (tex->texgen_codes >> (8u * i)) & 0xffu :
				 WC_TC_TEXGEN_OFF);
		wc3c_end(s);
	} else if (enabled &&
		   (tex->prev_texgen_codes || tex->prev_texture_matrix_live)) {
		/*
		 * The off-transition, texture still on: restore the no-texgen
		 * codes once.  Register 51 below already returns to 0xa0, under
		 * which the hardware consults neither block (the
		 * bisect), but a stale register with no enable bit is the
		 * logic-op leak's class, so the codes are put back explicitly.
		 */
		wc3c_begin(s, WC3C_CMD_STATE_TEXCOORD);
		wc3c_put(s, WC_TC_LOAD_TEXTURE_MATRIX);
		for (i = 0; i < 16; i++)
			wc3c_put(s, (i % 5u) ? 0x00000000u : WC_F32_ONE);
		wc3c_put(s, WC_TC_LOAD_TEXGEN_FUNCTIONS);
		for (i = 0; i < 4; i++)
			wc3c_put(s, WC_TC_TEXGEN_OFF);
		wc3c_end(s);
	}

	/*
	 * B: wrap control.  The vendor gates this on "at least one unit is
	 * effectively enabled", so it is NEVER emitted with texturing off, under
	 * any transition -- not even to restore the zero.  Emitting it anyway is
	 * what broke an otherwise-proven untextured triangle on the first
	 * hardware attempt.
	 */
	if (enabled) {
		wc3c_begin(s, WC3C_CMD_STATE_RASTER);
		wc3c_put(s, WC_TC_LOAD_TEXTURE_WRAP_CONTROL);
		wc3c_put(s, wrap);
		wc3c_put(s, WC_TC_TEXTURE_WRAP_DEFAULT);
		wc3c_end(s);
	}

	/*
	 * A: texcoord function.  Gated on the texture-control changed mask
	 * (& 0x9f300), which is only non-zero on a real transition -- so the
	 * zero-restore goes out when disabling something that WAS enabled, and
	 * nothing goes out in a context that never had texturing.
	 */
	if (enabled || tex->prev_enabled) {
		wc3c_begin(s, WC3C_CMD_STATE_CLIPCULL);
		wc3c_put(s, WC_TC_LOAD_TEXCOORD_FUNCTION);
		/*
		 * 0xa6 for two units, from __TC3ValidateTexturing's own `else`:
		 * once dwTextureControl1 & 0x300 is set it writes 0xa6 with no
		 * texgen or matrix sub-case at all.
		 *
		 * ABI 1.50: under texgen the vendor's register-51 selection is
		 * "S and T generated, same mode, identity matrix" -- 0xa2 for
		 * the object-linear pair (ABI 1.80), 0xa4 for the sphere pair --
		 * and 0xa5, the general form that consults registers 110..113,
		 * for every other combination (docs/09-geometry-engine.md
		 * section 9.16).  ABI 1.80: a live matrix without generation is
		 * 0xa1.
		 */
		wc3c_put(s, tex1 ? WC_TC_TEXCOORD_FN_TWO_UNITS :
			 !enabled ? 0x00000000u :
			 !tex->texgen_codes ?
			 (tex->texture_matrix_live ? WC_TC_TEXCOORD_FN_MATRIX : WC_TC_TEXCOORD_FN_PASSTHROUGH) :
			 tex->texture_matrix_live ? WC_TC_TEXCOORD_FN_GENERAL :
			 tex->texgen_codes == (WC3C_TEXGEN_OFF << 24 |
					       WC3C_TEXGEN_OFF << 16 |
					       WC3C_TEXGEN_SPHERE << 8 |
					       WC3C_TEXGEN_SPHERE) ? WC_TC_TEXCOORD_FN_SPHERE_MAP :
			 tex->texgen_codes == (WC3C_TEXGEN_OFF << 24 |
					       WC3C_TEXGEN_OFF << 16 |
					       WC3C_TEXGEN_OBJECT << 8 |
					       WC3C_TEXGEN_OBJECT) ? WC_TC_TEXCOORD_FN_OBJECT_LINEAR :
			 WC_TC_TEXCOORD_FN_GENERAL);
		wc3c_end(s);
	}

	wc3c_put_vertex_modes(s, vertex_mode, frag ? frag->polygon_front : 0u,
			      frag ? frag->polygon_back : 0u);

	wc3c_begin(s, WC3C_CMD_STATE_CLIPCULL);	/* vertex output function */
	wc3c_put(s, WC_TC_LOAD_VERTEX_OUTPUT_FUNCTION);
	wc3c_put(s, enabled ? WC_TC_VERTEX_OUTPUT_FN_TEX : WC_TC_VERTEX_OUTPUT_FN_PLAIN);
	wc3c_end(s);

	wc3c_begin(s, WC3C_CMD_STATE_RASTER);	/* clip output function + base */
	wc3c_put(s, WC_TC_LOAD_CLIP_OUTPUT_FUNCTIONS);
	wc3c_put(s, raster && raster->smooth_point_face ?
		    WC3C_CLIP_OUTPUT_SMOOTH_POINT_FACE : clip_output);
	wc3c_put(s, clip_output);
	wc3c_end(s);

	/*
	 * Register 58.  Vertex-state mask bit 0x80 -- set by a 3D/cube target OR
	 * by unit 1 (`(ef & 0x300) && (ef & 0x80600)`) -- selects
	 * __TC3VertexFunctionTable[mask | 0x40] = 0x21 either way.
	 *
	 * ABI 1.50: one unit with any texgen sets the same bit
	 * (`(ef & 0x300) == 0x100 && (ef & 0x1f000)`, docs/09-geometry-engine.md
	 * section 9.16), so a
	 * texgen draw takes 0x21 whatever the target.
	 */
	wc3c_begin(s, WC3C_CMD_STATE_CLIPCULL);	/* packed-vertex selector */
	wc3c_put(s, WC_TC_LOAD_EXEC_FUNCTION);
	wc3c_put(s, !enabled ? WC_TC_EXEC_CULL :
		 (!tex1 && !tex->texgen_codes && !tex->texture_matrix_live &&
		  tex->target == WC3C_TEX_TARGET_2D) ? WC_TC_EXEC_CULL_TEX :
		 WC_TC_EXEC_STR_PACKED);
	wc3c_end(s);

	/*
	 * C: geometry lighting control, whose bits [7:4] are unit 0's wrap
	 * nibble.  The vendor emits it only when the post-validator value
	 * differs from the pre-validation snapshot: on/off transitions and an
	 * enabled sampler changing between REPEAT and a clamp mode.
	 *
	 * Only unit 0's nibble reaches this register: the producer is
	 * `glc = (glc & 0xffffff0f) | (local_30 & 0xf0)`, so unit 1's bits
	 * 0x100..0x800 and the 0x80000000 flag are masked off here even though
	 * they DO go out in register 166 above.
	 */
	if (enabled != !!tex->prev_enabled ||
	    (enabled && wrap != tex->prev_wrap)) {
		wc3c_begin(s, WC3C_CMD_STATE_CLIPCULL);
		wc3c_put(s, WC_TC_LOAD_GEOMETRY_LIGHTING_CONTROL);
		wc3c_put(s, wrap & 0xf0u);
		wc3c_end(s);
	}

	/* Cull functions follow the vertex output function: 0xc5 when it is 0xbe.
	 * A two-unit stream that culls REPLACES this pair afterwards -- see
	 * wc3c_emit_cull_functions, which is why this one stays unconditional and
	 * every single-unit stream is byte-identical. */
	wc3c_begin(s, WC3C_CMD_STATE_RASTER);
	wc3c_put(s, WC_TC_LOAD_CULL_FUNCTIONS);
	wc3c_put(s, enabled ? WC_TC_CULL_FN_TEXTURED : WC_TC_CULL_FN_UNTEXTURED);
	wc3c_put(s, enabled ? WC_TC_CULL_FN_TEXTURED : WC_TC_CULL_FN_UNTEXTURED);
	wc3c_end(s);
}

/*
 * The per-face cull functions again, for a TWO-UNIT stream that culls.
 *
 * Emit this AFTER the texture block (which writes the pass-through pair) and
 * after any fragment block, i.e. last among the state entries -- that is the
 * position the hardware run used.  Nothing else needs it: with one unit the cull
 * routines do their own test and this register is inert.
 */
static inline void wc3c_emit_cull_functions_out(struct wc3c_stream *s,
					       const struct wc3c_cull_state *cull,
					       int textured, int lit_or_fog)
{
	uint32_t fn[2];

	wc3c_cull_functions_out(cull, textured, lit_or_fog, fn);
	wc3c_begin(s, WC3C_CMD_STATE_RASTER);
	wc3c_put(s, WC_TC_LOAD_CULL_FUNCTIONS);
	wc3c_put(s, fn[0]);
	wc3c_put(s, fn[1]);
	wc3c_end(s);
}

static inline void wc3c_emit_cull_functions(struct wc3c_stream *s,
					   const struct wc3c_cull_state *cull,
					   int textured)
{
	wc3c_emit_cull_functions_out(s, cull, textured, 0);
}

/* One texture unit: the byte-identical pre-1.24 form. */
static inline void
wc3c_emit_texture_state_raster(
	struct wc3c_stream *s, const struct wc3c_texture_state *tex,
	const struct wc3c_fragment_state *frag,
	const struct wc3c_primitive_raster_state *raster)
{
	wc3c_emit_texture_state_units(s, tex,
		(const struct wc3c_texture_state *)0, frag, raster);
}

/* Compatibility form for callers whose draw state is known to be smooth. */
static inline void
wc3c_emit_texture_state(struct wc3c_stream *s,
			const struct wc3c_texture_state *tex,
			const struct wc3c_fragment_state *frag)
{
	wc3c_emit_texture_state_raster(s, tex, frag,
		(const struct wc3c_primitive_raster_state *)0);
}

/*
 * Polygon offset, the exact __C3ValidateRasterizationRegisters /
 * __TC3ValidateRasterization / __TC3ValidateFunctions production
 * (docs/10-fragment-pipeline.md section 10.13):
 *
 *   {0x61000080, mode}          Cougar register 7, polygon raster mode; bit
 *                               0x800000 = offset armed (smooth/stipple off,
 *                               so the word is exactly the bit or zero)
 *   {0x61006000, factor, units} Cougar registers 13/14: raw float factor and
 *                               trunc(units * 256) -- the 24-bit-depth
 *                               drawable multiplier, which is what this
 *                               hardware's plane is (dwDepthMaxValue
 *                               0xffffff00)
 *   {0x1c01d801, factor}        Tomcat register 59, raw float factor
 *   {0x1c40e002, w, 0xb4}       raster-output pair, w = 0xb9 iff armed and
 *                               factor != 1.0 (the vendor's derived flag)
 *   {0x1c40f002, w, B}          clip-output pair, w = 0x9b iff the same;
 *                               B is 0x8f/0x91 for smooth or 0x92/0x93 for
 *                               flat untextured/textured state
 *
 * Must be emitted AFTER the texture block: it overrides the clip-output pair
 * the texture arm writes.  On the armed -> disarmed transition only the
 * zeroed register-7 form is needed -- the Tomcat records are re-established
 * by every submission's default state block, and the vendor's own disable
 * leaves registers 13/14 stale too.
 */
static inline void wc3c_emit_polygon_offset_state_units(
	struct wc3c_stream *s, const struct wc3c_polygon_offset_state *po,
	int textured, const struct wc3c_primitive_raster_state *raster,
	uint32_t units)
{
	int armed = wc3c_polygon_offset_armed(po);
	int routines = armed && po->factor != 1.0f;
	uint32_t base = wc3c_clip_output_function(raster, textured);

	/*
	 * The Cougar records travel PassThrough-bracketed with routing, the
	 * same envelope wc3c_emit_fragment_state uses: under geometry
	 * microcode a naked Cougar register load is parsed by Tomcat as its
	 * own command and stalls the FIFO -- hardware-observed as a FINISH
	 * timeout and a wedged engine on this emitter's first (unframed)
	 * version.  The same trap is documented for every vendor kernel
	 * block (C3RestoreMap / C3FillTextureFrame).
	 */
	if (!armed) {
		if (!po->prev_armed)
			return;
		wc3c_begin(s, WC3C_CMD_STATE_POLYOFFSET);
		wc3c_put(s, WC_CG_PACKET_HEADER(6));
		wc3c_put(s, WC_CG_ENVELOPE_OPEN_TOKEN);
		wc3c_put(s, WC_CG_ENVELOPE_OPEN);
		wc3c_put(s, WC_CG_WAIT);
		wc3c_put(s, wc3c_route_word(units));
		wc3c_put(s, WC_CG_LOAD(0x61, CG_PLYGNCTRL));
		wc3c_put(s, 0x00000000);
		wc3c_put(s, WC_CG_PACKET_HEADER(2));
		wc3c_put(s, WC_CG_ENVELOPE_CLOSE);
		wc3c_put(s, WC_CG_ENVELOPE_CLOSE_TOKEN);
		wc3c_end(s);
		return;
	}

	wc3c_begin(s, WC3C_CMD_STATE_POLYOFFSET);
	wc3c_put(s, WC_CG_PACKET_HEADER(9));
	wc3c_put(s, WC_CG_ENVELOPE_OPEN_TOKEN);
	wc3c_put(s, WC_CG_ENVELOPE_OPEN);
	wc3c_put(s, WC_CG_WAIT);
	wc3c_put(s, wc3c_route_word(units));
	wc3c_put(s, WC_CG_LOAD(0x61, CG_PLYGNCTRL));
	wc3c_put(s, WC_CG_PLYGNCTRL_POLYGON_OFFSET);
	wc3c_put(s, WC_CG_LOAD_RANGE(0x61, CG_DEPTHFACTOR, CG_208E));
	wc3c_put_f(s, po->factor);
	wc3c_put(s, (uint32_t)(int32_t)((double)po->units * 256.0));
	wc3c_put(s, WC_CG_PACKET_HEADER(2));
	wc3c_put(s, WC_CG_ENVELOPE_CLOSE);
	wc3c_put(s, WC_CG_ENVELOPE_CLOSE_TOKEN);
	wc3c_end(s);

	wc3c_begin(s, WC3C_CMD_STATE_CLIPCULL);
	wc3c_put(s, WC_TC_LOAD_POLYGON_OFFSET_FACTOR);
	wc3c_put_f(s, po->factor);
	wc3c_end(s);

	wc3c_begin(s, WC3C_CMD_STATE_RASTER);
	wc3c_put(s, WC_TC_LOAD_RASTER_OUTPUT_FUNCTIONS);
	wc3c_put(s, routines ? WC_TC_RASTER_OUTPUT_FN_MSAA_OFFSET : WC_TC_RASTER_OUTPUT_FN);
	wc3c_put(s, WC_TC_RASTER_OUTPUT_FN);
	wc3c_end(s);

	wc3c_begin(s, WC3C_CMD_STATE_RASTER);
	wc3c_put(s, WC_TC_LOAD_CLIP_OUTPUT_FUNCTIONS);
	wc3c_put(s, routines ? WC_TC_CLIP_OUTPUT_FN_OFFSET : base);
	wc3c_put(s, base);
	wc3c_end(s);
}

/* Compatibility form for callers whose draw state is known to be smooth. */
/* One unit or none: the byte-identical pre-1.26 form. */
static inline void wc3c_emit_polygon_offset_state_raster(
	struct wc3c_stream *s, const struct wc3c_polygon_offset_state *po,
	int textured, const struct wc3c_primitive_raster_state *raster)
{
	wc3c_emit_polygon_offset_state_units(s, po, textured, raster, 0u);
}

static inline void wc3c_emit_polygon_offset_state(
	struct wc3c_stream *s, const struct wc3c_polygon_offset_state *po,
	int textured)
{
	wc3c_emit_polygon_offset_state_raster(s, po, textured,
		(const struct wc3c_primitive_raster_state *)0);
}

/*
 * ABI 1.33: the polygon stipple, the exact
 * __C3ValidateRasterizationRegisters@001032c4 / __TC3ValidateRasterization@00138ccf
 * production (docs/10-fragment-pipeline.md section 10.12):
 *
 *   {0x61000080, mode}            Cougar register 7; the stipple field is
 *                                 0x400ffc00 -- bit 30 enable, bits [14:10] and
 *                                 [19:15] the X and Y index masks, both 31.
 *   {0x67000000, 32 words}        the mask, copied verbatim, only when live.
 *   {0x1c41c002, 0, mode}         the geometry side's copy of the same word,
 *                                 emitted whenever the derived flag changes.
 *
 * ORDERING: this must come AFTER wc3c_emit_polygon_offset_state_units, because
 * both write register 7 and that one composes only its own field.  Emitting
 * offset first and this state leaves the composed word in the register --
 * `po` is read here for exactly that reason.  With stipple and smoothing both
 * dead and never live the block emits nothing at all.
 *
 * The Cougar records travel PassThrough-bracketed with routing, like every
 * other Cougar block: under geometry microcode a naked 0x61/0x67 load is
 * parsed by Tomcat as its own command and stalls the FIFO.
 */
static inline void wc3c_emit_polygon_stipple_state_units(
	struct wc3c_stream *s, const struct wc3c_polygon_stipple_state *stip,
	const struct wc3c_polygon_offset_state *po, uint32_t units)
{
	int live = wc3c_polygon_stipple_live(stip);
	int armed = po ? wc3c_polygon_offset_armed(po) : 0;
	int smooth = stip && stip->smooth;
	uint32_t mode = wc3c_polygon_raster_mode(live, armed, smooth);
	unsigned i;

	if (!live && !smooth &&
	    !(stip && (stip->prev_enabled || stip->prev_smooth)))
		return;

	wc3c_begin(s, WC3C_CMD_STATE_POLYSTIPPLE);
	wc3c_put(s, live ? WC_CG_PACKET_HEADER(39) : WC_CG_PACKET_HEADER(6));
	wc3c_put(s, WC_CG_ENVELOPE_OPEN_TOKEN);
	wc3c_put(s, WC_CG_ENVELOPE_OPEN);
	wc3c_put(s, WC_CG_WAIT);
	wc3c_put(s, wc3c_route_word(units));
	wc3c_put(s, WC_CG_LOAD(0x61, CG_PLYGNCTRL));
	wc3c_put(s, mode);
	if (live) {
		wc3c_put(s, WC_CG_OP_LOAD_POLYGON_STIPPLE << 24);
		for (i = 0; i < 32; i++)
			wc3c_put(s, stip->mask[i]);
	}
	wc3c_put(s, WC_CG_PACKET_HEADER(2));
	wc3c_put(s, WC_CG_ENVELOPE_CLOSE);
	wc3c_put(s, WC_CG_ENVELOPE_CLOSE_TOKEN);
	wc3c_end(s);

	wc3c_begin(s, WC3C_CMD_STATE_RASTER);	/* polygon mode */
	wc3c_put(s, WC_TC_LOAD_POLYGON_RASTER_MODE);
	wc3c_put(s, 0x00000000);
	wc3c_put(s, mode);
	wc3c_end(s);
}

/* One unit or none. */
static inline void wc3c_emit_polygon_stipple_state(
	struct wc3c_stream *s, const struct wc3c_polygon_stipple_state *stip,
	const struct wc3c_polygon_offset_state *po)
{
	wc3c_emit_polygon_stipple_state_units(s, stip, po, 0u);
}

/*
 * One packed ST2+RGB3+XYZ3 triangle-list primitive.  `vertices` holds
 * n_vertices * 8 floats as s,t,r,g,b,x,y,z with clip-space positions.
 *
 * The only framing difference from the untextured path is the texcoord field of
 * the IVA word: 2 components encode 0x10000, so the packed attribute word is
 * 0x70013400 rather than 0x70003400.  The execution selector is unchanged --
 * a textured triangle's vertex state mask is 4 and
 * __TC3VertexFunctionTable[4] == __TC3VertexFunctionTable[0] == 0x10.
 */
static inline void wc3c_emit_primitive_iva(struct wc3c_stream *s,
					   const float *vertices,
					   uint32_t n_vertices,
					   uint32_t floats_per_vertex,
					   uint32_t iva, uint32_t exec_function,
					   uint32_t type, uint32_t header,
					   uint32_t quantum, uint32_t maximum)
{
	uint32_t exec_word = WC_TC_VERTEX_EXEC_WORD(exec_function);
	uint32_t begin;
	uint32_t i;

	if (!n_vertices || n_vertices % quantum || n_vertices > maximum) {
		s->failed = 1;
		return;
	}
	begin = (exec_word & WC_TC_VERTEX_EXEC_KEEP_MASK) | iva | n_vertices;
	i = n_vertices * floats_per_vertex;

	wc3c_begin(s, type);
	wc3c_put(s, header);
	wc3c_put(s, begin);
	/*
	 * The vertex payload is the hot loop of the whole emitter -- profiling
	 * glwcscene put this function at 17.1% of a frame, entirely in the
	 * per-float bounds check and store.  A float and a uint32_t are the same
	 * four bytes in the stream, so one bounds check and one memcpy say
	 * exactly what the loop said.
	 */
	if (s->failed || i > s->capacity - s->count) {
		s->failed = 1;
		return;
	}
	/* A caller may pack directly into the future payload returned by its
	 * stream wrapper.  In that case the bytes are already at the destination;
	 * skipping memcpy also avoids its overlapping-object precondition. */
	if ((const void *)&s->words[s->count] != (const void *)vertices)
		memcpy(&s->words[s->count], vertices,
		       (size_t)i * sizeof(uint32_t));
	s->count += i;
	wc3c_put(s, WC_TC_PRIMITIVE_TERMINATOR);
	wc3c_end(s);
}

static inline void wc3c_emit_triangles_iva(struct wc3c_stream *s,
					   const float *vertices,
					   uint32_t n_vertices,
					   uint32_t floats_per_vertex,
					   uint32_t iva, uint32_t exec_function)
{
	wc3c_emit_primitive_iva(s, vertices, n_vertices, floats_per_vertex,
		iva, exec_function, WC3C_CMD_PRIM_TRIANGLES, WC_TC_BEGIN_TRIANGLES,
		3u, WC3C_MAX_PRIM_TRI_VERTICES);
}

/*
 * ABI 1.51: the n-gon classes -- identical framing, the vendor's own begin
 * header per class (__TCBeginHeaders@00233a1c), each class's vertex quantum.
 * A quad strip needs at least four vertices and a polygon at least three;
 * the shared emitter's quantum test covers the rest.
 */
static inline void wc3c_emit_quads_iva(struct wc3c_stream *s,
				       const float *vertices,
				       uint32_t n_vertices,
				       uint32_t floats_per_vertex,
				       uint32_t iva, uint32_t exec_function)
{
	wc3c_emit_primitive_iva(s, vertices, n_vertices, floats_per_vertex,
		iva, exec_function, WC3C_CMD_PRIM_QUADS, WC_TC_BEGIN_QUADS,
		4u, 508u);
}

static inline void wc3c_emit_quad_strip_iva(struct wc3c_stream *s,
					    const float *vertices,
					    uint32_t n_vertices,
					    uint32_t floats_per_vertex,
					    uint32_t iva, uint32_t exec_function)
{
	if (n_vertices < 4) {
		s->failed = 1;
		return;
	}
	wc3c_emit_primitive_iva(s, vertices, n_vertices, floats_per_vertex,
		iva, exec_function, WC3C_CMD_PRIM_QUAD_STRIP, WC_TC_BEGIN_QUAD_STRIP,
		2u, WC3C_MAX_PRIM_TRI_VERTICES);
}

static inline void wc3c_emit_polygon_iva(struct wc3c_stream *s,
					 const float *vertices,
					 uint32_t n_vertices,
					 uint32_t floats_per_vertex,
					 uint32_t iva, uint32_t exec_function)
{
	if (n_vertices < 3) {
		s->failed = 1;
		return;
	}
	wc3c_emit_primitive_iva(s, vertices, n_vertices, floats_per_vertex,
		iva, exec_function, WC3C_CMD_PRIM_POLYGON, WC_TC_BEGIN_POLYGON,
		1u, 511u);
}

/*
 * ABI 1.110: the edge-flagged non-FILL polygon (DRM_WILDCAT_CMD_PRIM_POLYGON_EDGE)
 * -- GL_POLYGON as the vendor's per-attribute stream
 * (__TCDrawArraysGeneric@0016e992: edge flag, colour, position), on routine
 * 0x25, then the engine's current edge flag back to 1.  `vertices` is the
 * untextured float layout (r g b [a] x y z, host order) and `flags` one byte a
 * vertex, any non-zero value a boundary edge.  One packet, 3..511 vertices;
 * splitting a longer polygon is the caller's (wc3c_polygon_edge_split).
 */
static inline uint32_t wc3c_polygon_edge_words(uint32_t n_vertices, int rgba)
{
	return 1u + n_vertices * (2u + 1u + (rgba ? 4u : 3u) + 4u) + 3u;
}

static inline void wc3c_emit_polygon_edge(struct wc3c_stream *s,
					  const float *vertices,
					  const uint8_t *flags,
					  uint32_t n_vertices, int rgba)
{
	const uint32_t color_n = rgba ? 4u : 3u;
	const uint32_t stride = color_n + 3u;
	const uint32_t need = wc3c_polygon_edge_words(n_vertices, rgba);
	uint32_t *w;
	uint32_t v, i;

	if (n_vertices < 3u || n_vertices > WC3C_MAX_PRIM_VERTICES) {
		s->failed = 1;
		return;
	}
	wc3c_begin(s, WC3C_CMD_PRIM_POLYGON_EDGE);
	w = wc3c_reserve(s, need);
	if (!w)
		return;
	*w++ = WC_TC_BEGIN_POLYGON;
	for (v = 0; v < n_vertices; v++) {
		const float *p = vertices + (size_t)v * stride;

		*w++ = WC_TC_ATTRIBUTE_EDGE_FLAG;
		*w++ = flags[v] ? 1u : 0u;
		*w++ = rgba ? WC_TC_ATTRIBUTE_RGBA : WC_TC_ATTRIBUTE_RGB;
		for (i = 0; i < color_n; i++)
			*w++ = wc3c_float_bits(p[i]);
		*w++ = WC_TC_VERTEX_EXEC_WORD(WC_TC_EXEC_POLYGON);
		for (i = 0; i < 3u; i++)
			*w++ = wc3c_float_bits(p[color_n + i]);
	}
	*w++ = WC_TC_PRIMITIVE_TERMINATOR;
	*w++ = WC_TC_ATTRIBUTE_EDGE_FLAG;
	*w++ = 1u;
	wc3c_commit(s, need);
	wc3c_end(s);
}

/*
 * The vendor's split of a polygon longer than one packet
 * (__glim_DrawArrays@000a1422, mode 9 under a non-FILL face): packet 0 is
 * vertices [0, m); every later packet repeats vertex 0 and continues from the
 * previous packet's LAST vertex.  The repeated vertex and each packet's closing
 * vertex carry flag 0, because their edges (to the next packet's start, and
 * back to vertex 0) are interior; every other vertex keeps its own flag, and
 * the polygon's very last vertex keeps its own for the real closing edge.  So
 * each original edge is drawn exactly once, and under a POINT face (where GL
 * draws only flagged vertices) each vertex once too.
 *
 * Fills `index`/`flag` for packet `k` of an n-vertex polygon (`in_flags` NULL
 * meaning every edge a boundary) and returns its vertex count, 0 past the
 * last packet.  `max` is the packet limit (511; smaller in the probes).
 */
static inline uint32_t wc3c_polygon_edge_split(uint32_t n, uint32_t max,
					       uint32_t k,
					       const uint8_t *in_flags,
					       uint32_t *index, uint8_t *flag)
{
	uint32_t first, last, m = 0, i;

	if (n < 3u || max < 3u)
		return 0;
	/* packet 0 covers [0, max); packet k >= 1 starts at
	 * (max - 1) + (k - 1) * (max - 2) and adds up to max - 1 vertices */
	if (k == 0) {
		first = 0;
		last = n < max ? n - 1u : max - 1u;
	} else {
		first = (max - 1u) + (k - 1u) * (max - 2u);
		if (first >= n - 1u)
			return 0;
		last = first + (max - 2u);
		if (last > n - 1u)
			last = n - 1u;
		index[m] = 0;
		flag[m++] = 0;
	}
	for (i = first; i <= last; i++) {
		index[m] = i;
		flag[m++] = (i == last && last != n - 1u) ? 0 :
			    in_flags ? (in_flags[i] ? 1 : 0) : 1;
	}
	return m;
}

/*
 * ABI 1.108: triangle strips and fans -- triangle-list framing under
 * __TCBeginHeaders@00233a1c entries 5 and 6, at least three vertices and at
 * most the 9-bit count field's 511.  Where a long strip or fan is cut into
 * packets is the caller's choice (see the restart rules beside the Mesa
 * packer); the emitter only frames one packet.
 */
static inline void wc3c_emit_triangle_strip_iva(struct wc3c_stream *s,
						const float *vertices,
						uint32_t n_vertices,
						uint32_t floats_per_vertex,
						uint32_t iva,
						uint32_t exec_function)
{
	if (n_vertices < 3) {
		s->failed = 1;
		return;
	}
	wc3c_emit_primitive_iva(s, vertices, n_vertices, floats_per_vertex,
		iva, exec_function, WC3C_CMD_PRIM_TRIANGLE_STRIP,
		WC_TC_BEGIN_TRIANGLE_STRIP, 1u, 511u);
}

static inline void wc3c_emit_triangle_fan_iva(struct wc3c_stream *s,
					      const float *vertices,
					      uint32_t n_vertices,
					      uint32_t floats_per_vertex,
					      uint32_t iva,
					      uint32_t exec_function)
{
	if (n_vertices < 3) {
		s->failed = 1;
		return;
	}
	wc3c_emit_primitive_iva(s, vertices, n_vertices, floats_per_vertex,
		iva, exec_function, WC3C_CMD_PRIM_TRIANGLE_FAN,
		WC_TC_BEGIN_TRIANGLE_FAN, 1u, 511u);
}

/*
 * Resolve the packed IVA word and stride.  `texcoords` is zero, two, or three;
 * 3D and cube targets both consume STR3 while 2D consumes ST2.
 */
/*
 * ABI 1.44: the lit layouts add the IVA normal bit (0x800) and three floats
 * between the colour and the position -- __TCCheckForIVAModeTransition
 * @001b71ac's packed order texcoord, colour, normal, position.  Lit triangle
 * lists only; ABI 1.48 adds the texcoords == 3 complex form below; the
 * 3D/cube and two-unit layouts have no lit form.
 */
static inline int wc3c_vertex_layout_normal(uint32_t texcoords, int rgba,
					    uint32_t *floats, uint32_t *iva)
{
	if (texcoords == 1)
		texcoords = 2;
	if (texcoords == 0) {
		*floats = rgba ? WC3C_RGBA_N_FLOATS_PER_VERTEX :
				 WC3C_N_FLOATS_PER_VERTEX;
		*iva = rgba ? (WC_TC_IVA_RGBA_XYZ | WC_TC_IVA_NORMAL) : (WC_TC_IVA_XYZ | WC_TC_IVA_NORMAL);
		return 1;
	}
	if (texcoords == 2) {
		*floats = rgba ? WC3C_ST_RGBA_N_FLOATS_PER_VERTEX :
				 WC3C_ST_N_FLOATS_PER_VERTEX;
		*iva = rgba ? (WC_TC_IVA_ST_RGBA_XYZ | WC_TC_IVA_NORMAL) : (WC_TC_IVA_ST_XYZ | WC_TC_IVA_NORMAL);
		return 1;
	}
	if (texcoords == 3) {
		/* ABI 1.48: the complex lit layout, STR3 + colour + N3 +
		 * XYZ3 -- the texcoord words routine 0x20 requires in the
		 * vertex (dummies untextured, (s,t,0) for one 2D unit). */
		*floats = rgba ? 13u : 12u;
		*iva = rgba ? (WC_TC_IVA_STR_RGBA_XYZ | WC_TC_IVA_NORMAL) : (WC_TC_IVA_STR_XYZ | WC_TC_IVA_NORMAL);
		return 1;
	}
	return 0;
}

static inline int wc3c_vertex_layout(uint32_t texcoords, int rgba,
				     uint32_t *floats, uint32_t *iva)
{
	/* Historical callers passed a boolean; true means the original ST2 form. */
	if (texcoords == 1)
		texcoords = 2;
	if (texcoords == 0) {
		*floats = rgba ? WC3C_RGBA_FLOATS_PER_VERTEX :
				 WC3C_FLOATS_PER_VERTEX;
		*iva = rgba ? WC_TC_IVA_RGBA_XYZ : WC_TC_IVA_XYZ;
		return 1;
	}
	if (texcoords == 2) {
		*floats = rgba ? WC3C_ST_RGBA_FLOATS_PER_VERTEX :
				 WC3C_ST_FLOATS_PER_VERTEX;
		*iva = rgba ? WC_TC_IVA_ST_RGBA_XYZ : WC_TC_IVA_ST_XYZ;
		return 1;
	}
	if (texcoords == 3) {
		*floats = rgba ? WC3C_STR_RGBA_FLOATS_PER_VERTEX :
				 WC3C_STR_FLOATS_PER_VERTEX;
		*iva = rgba ? WC_TC_IVA_STR_RGBA_XYZ : WC_TC_IVA_STR_XYZ;
		return 1;
	}
	if (texcoords == 4) {		/* ABI 1.24: two units, [s0,t0,s1,t1] */
		*floats = rgba ? WC3C_ST2_RGBA_FLOATS_PER_VERTEX :
				 WC3C_ST2_FLOATS_PER_VERTEX;
		*iva = rgba ? WC_TC_IVA_ST2_RGBA_XYZ : WC_TC_IVA_ST2_XYZ;
		return 1;
	}
	return 0;
}

/*
 * ABI 1.72: the packed layouts, [s,t,] rgba8, x,y[,z] -- the colour as ONE word
 * holding four GL_UNSIGNED_BYTE components in memory order, the position as xy
 * (`xy`) or xyz (wildcat_cougar_regs.h WC_TC_IVA_COLOR_PACKED).  `texcoords` is
 * zero or two; `*words` is the stride in words.
 */
static inline int wc3c_vertex_layout_packed(uint32_t texcoords, int xy,
					    uint32_t *words, uint32_t *iva)
{
	if (texcoords == 0) {
		*words = xy ? 3u : 4u;
		*iva = xy ? WC_TC_IVA_C_XY : WC_TC_IVA_C_XYZ;
		return 1;
	}
	if (texcoords == 2) {
		*words = xy ? 5u : 6u;
		*iva = xy ? WC_TC_IVA_ST_C_XY : WC_TC_IVA_ST_C_XYZ;
		return 1;
	}
	return 0;
}

/* ABI 1.115: the vendor's [s,t,] RGBA8 + XYZW layout. */
static inline int wc3c_vertex_layout_packed4(uint32_t texcoords,
                                          uint32_t *words, uint32_t *iva)
{
	if (texcoords == 0) {
		*words = 5u;
		*iva = WC_TC_IVA_C_XYZW;
		return 1;
	}
	if (texcoords == 2) {
		*words = 7u;
		*iva = WC_TC_IVA_ST_C_XYZW;
		return 1;
	}
	return 0;
}

/*
 * One triangle-list packet in whichever packed layout the active target and
 * alpha state select, with the execution function the cull state selects.
 */
static inline void wc3c_emit_triangles_layout(struct wc3c_stream *s,
					      const float *vertices,
					      uint32_t n_vertices,
					      uint32_t texcoords, int rgba,
					      uint32_t exec_function)
{
	uint32_t iva, floats;

	if (!wc3c_vertex_layout(texcoords, rgba, &floats, &iva)) {
		s->failed = 1;
		return;
	}

	wc3c_emit_triangles_iva(s, vertices, n_vertices, floats, iva,
				exec_function);
}

/* ABI 1.44: the lit form, vertices carrying [.., r,g,b(,a), nx,ny,nz, x,y,z]. */
static inline void wc3c_emit_triangles_layout_normal(struct wc3c_stream *s,
						     const float *vertices,
						     uint32_t n_vertices,
						     uint32_t texcoords, int rgba,
						     uint32_t exec_function)
{
	uint32_t iva, floats;

	if (!wc3c_vertex_layout_normal(texcoords, rgba, &floats, &iva)) {
		s->failed = 1;
		return;
	}

	wc3c_emit_triangles_iva(s, vertices, n_vertices, floats, iva,
				exec_function);
}

static inline void wc3c_emit_points_layout_exec(
	struct wc3c_stream *s, const float *vertices, uint32_t n_vertices,
	uint32_t texcoords, int rgba, uint32_t exec_function)
{
	uint32_t iva, floats;

	if (!wc3c_vertex_layout(texcoords, rgba, &floats, &iva)) {
		s->failed = 1;
		return;
	}

	wc3c_emit_primitive_iva(s, vertices, n_vertices, floats, iva,
		exec_function,
		WC3C_CMD_PRIM_POINTS,
		WC_TC_BEGIN_POINTS, 1u, WC3C_MAX_PRIM_VERTICES);
}

static inline void wc3c_emit_points_layout(
	struct wc3c_stream *s, const float *vertices, uint32_t n_vertices,
	uint32_t texcoords, int rgba,
	const struct wc3c_primitive_raster_state *raster)
{
	wc3c_emit_points_layout_exec(s, vertices, n_vertices, texcoords, rgba,
		wc3c_point_exec_function(raster, texcoords));
}

static inline void wc3c_emit_lines_layout_exec(struct wc3c_stream *s,
					       const float *vertices,
					       uint32_t n_vertices,
					       uint32_t texcoords, int rgba,
					       uint32_t exec_function)
{
	uint32_t iva, floats;

	if (!wc3c_vertex_layout(texcoords, rgba, &floats, &iva)) {
		s->failed = 1;
		return;
	}

	wc3c_emit_primitive_iva(s, vertices, n_vertices, floats, iva,
		exec_function,
		WC3C_CMD_PRIM_LINES, WC_TC_BEGIN_LINES,
		2u, WC3C_MAX_PRIM_TRI_VERTICES);
}

static inline void wc3c_emit_lines_layout(struct wc3c_stream *s,
					  const float *vertices,
					  uint32_t n_vertices,
					  uint32_t texcoords, int rgba)
{
	wc3c_emit_lines_layout_exec(s, vertices, n_vertices, texcoords, rgba,
		texcoords == 3 ? WC3C_EXEC_FUNCTION_STR : WC3C_EXEC_FUNCTION);
}

/*
 * ABI 1.109: a line strip or line loop -- the line list's framing under
 * __TCBeginHeaders@00233a1c entries 3 and 2 (0x62813321, 0x62812321), at
 * least two and at most the count field's 511 vertices, with the lines'
 * routine (__TC3FillVertexExecAddressTable@001399ba stores one word into all
 * three line slots).  The engine closes a loop itself; a loop longer than one
 * packet goes out as strips, the last carrying the first vertex again, which
 * is how __glim_DrawArrays@000a1422 splits one.
 */
static inline void wc3c_emit_line_strip_layout_exec(struct wc3c_stream *s,
						    const float *vertices,
						    uint32_t n_vertices,
						    uint32_t texcoords,
						    int rgba, int loop,
						    uint32_t exec_function)
{
	uint32_t iva, floats;

	if (n_vertices < 2 ||
	    !wc3c_vertex_layout(texcoords, rgba, &floats, &iva)) {
		s->failed = 1;
		return;
	}
	wc3c_emit_primitive_iva(s, vertices, n_vertices, floats, iva,
		exec_function,
		loop ? WC3C_CMD_PRIM_LINE_LOOP : WC3C_CMD_PRIM_LINE_STRIP,
		loop ? WC_TC_BEGIN_LINE_LOOP : WC_TC_BEGIN_LINE_STRIP,
		1u, WC3C_MAX_PRIM_VERTICES);
}

static inline void wc3c_emit_triangles_st(struct wc3c_stream *s,
					  const float *vertices,
					  uint32_t n_vertices)
{
	wc3c_emit_triangles_iva(s, vertices, n_vertices,
				WC3C_ST_FLOATS_PER_VERTEX, WC_TC_IVA_ST_XYZ,
				WC3C_EXEC_FUNCTION);
}

/*
 * Textured triangles that also carry vertex alpha: 9 floats per vertex,
 * [s,t,r,g,b,a,x,y,z].  The IVA word is 0x70014400 -- texcoord 2f (0x10000),
 * colour 4f (0x4000), position 3f (0x400) -- a literal in the vendor's own
 * V3fC4fT2f array path (__TCDrawArraysV3fC4fT2f@0017fa7e) and the value both
 * of its format encoders compose (__TCBeginTests@00218748,
 * __TCCheckForIVAModeTransition@001b74eb).  The float order and 36-byte
 * stride are the vendor's layout calculators' (texcoord at 0, colour at +8,
 * position last).  Execution selector and packed-vertex selector are
 * unchanged from the ST case: alpha enters neither the vertex-state mask nor
 * any function selector (docs/08-command-stream.md section 8.10).
 */
static inline void wc3c_emit_triangles_st_rgba(struct wc3c_stream *s,
					       const float *vertices,
					       uint32_t n_vertices)
{
	wc3c_emit_triangles_iva(s, vertices, n_vertices,
				WC3C_ST_RGBA_FLOATS_PER_VERTEX, WC_TC_IVA_ST_RGBA_XYZ,
				WC3C_EXEC_FUNCTION);
}

/*
 * ABI 1.24.  Two texture units: 10 floats per vertex, [s0,t0,s1,t1,r,g,b,x,y,z],
 * or 11 with vertex alpha.  Execution function 0x20 -- the vertex-state mask bit
 * 0x80 that two units set is the same bit a 3D/cube target sets, and
 * __TC3VertexFunctionTable[0x84] is 0x20 just as [0x8?] is for STR.
 *
 * That the hardware then hands floats [0..1] to unit 0 and [2..3] to unit 1 is
 * the hypothesis this layout exists to test; see WC3C_ST2_FLOATS_PER_VERTEX.
 */
static inline void wc3c_emit_triangles_st2(struct wc3c_stream *s,
					   const float *vertices,
					   uint32_t n_vertices)
{
	wc3c_emit_triangles_iva(s, vertices, n_vertices,
				WC3C_ST2_FLOATS_PER_VERTEX, WC_TC_IVA_ST2_XYZ,
				WC3C_EXEC_FUNCTION_STR);
}

static inline void wc3c_emit_triangles_st2_rgba(struct wc3c_stream *s,
						const float *vertices,
						uint32_t n_vertices)
{
	wc3c_emit_triangles_iva(s, vertices, n_vertices,
				WC3C_ST2_RGBA_FLOATS_PER_VERTEX, WC_TC_IVA_ST2_RGBA_XYZ,
				WC3C_EXEC_FUNCTION_STR);
}

/* Words one per-attribute vertex occupies: four command words plus its floats
 * (ABI 1.91: a fifth command and three floats with the normal). */
static inline uint32_t wc3c_attr_words(uint32_t n_vertices, int rgba,
				       int normals)
{
	return 2u + n_vertices * (4u + (4u + (rgba ? 4u : 3u) + 3u) +
				  (normals ? 4u : 0u));
}

static inline uint32_t wc3c_triangles_attr_words(uint32_t n_vertices, int rgba)
{
	return wc3c_attr_words(n_vertices, rgba, 0);
}

/*
 * ABI 1.25 -- the per-attribute triangle list, and the only stream that carries
 * TWO texture coordinate sets.
 *
 * The packed vertex cannot: its four-component texcoord code is one PROJECTIVE
 * (s,t,r,q), measured on hardware as one half-texture transition across a quad
 * at q=1 and three at q=0.5, with unit 1 getting no per-vertex coordinate at all
 * (docs/11-textures.md section 11.11).  So
 * this transcribes what the vendor's own two-unit producer
 * __TCDrawArraysGeneric@0016e992 emits, in its order: unit 0's coordinate, unit
 * 1's coordinate, colour, position -- one command each, every vertex.
 *
 * `vertices` is the SAME layout the packed two-unit form takes,
 * [s0,t0,s1,t1,r,g,b,x,y,z] or [s0,t0,s1,t1,r,g,b,a,x,y,z], so a caller can
 * switch emitters without repacking.
 *
 * Command words, all from tables read out of the vendor image:
 *   0x30002002 / 0x3000f002  __TCTexCoordCmds@00233c40, attribute field
 *                            bits [15:12] = 0x2 for coordinate set 0 and 0xf for
 *                            set 1, low byte the component count.  Confirmed
 *                            against the two literal stores in
 *                            __TCMultiTexCoord2f@0021b174 / 0021b17c.
 *   0x30004003 / 0x30004004  __TCVertexCmds@00233c2c indexed by colour component
 *                            count (the label sits three words earlier; the
 *                            compiler indexes one contiguous region).
 *   (exec & 0x8ffffbfe) | 0x70000401 | 1   position, from
 *                            __TCCacheDrawArraysV4CITable[vertexComponents + 4].
 *                            For two units' routine 0x20 that is 0x78000401 --
 *                            the execution address itself, because bit 0 is the
 *                            per-command vertex count of one.
 *
 * There is no total vertex count anywhere: the primitive ends at 0x61c00000, and
 * the vendor's producer supplies no count either.
 *
 * `exec_function` IS A REAL PARAMETER IN THE VENDOR, and the whole culling
 * question turns on it.  The chain, all of it read out of /clean/rhel3_wildcat_dri:
 *
 *   1. __TC3ValidateFunctions@00139acc builds the vertex-state mask:
 *        uVar5 = polygonModeFront != Back ? 0x20 : 0;
 *        uVar5 |= bCullFaceEnabled ? 8 : 0;          <-- CULL IS BIT 3
 *        mask |= 0x80 when ((ef & 0x300) && (ef & 0x80600))   <-- two units
 *        mask |= 4    when ((ef & 0x300) || fog)              <-- textured
 *   2. __TC3FillVertexExecAddressTable@001399ba then sets
 *        dwTrianglesExecAddress = __TC3VertexFunctionTable[mask] << 22 | 0x70000401
 *   3. __TC3VertexFunctionTable@0022fb60, bytes read directly: indices 0x80..0x87
 *      are all 0x20 and 0x88..0x9f are all 0x22.  So two units select 0x20, and
 *      two units with ANY cull bit select 0x22.
 *   4. __TCDrawArraysGeneric@0016e992 -- the per-attribute producer itself --
 *      builds the position word from `aSegmentIds[mode + 0xc]`, and the
 *      WCGLContext layout makes that identity exact: aSegmentIds is at 82812 and
 *      activeVertexExecAddresses at 82860 = 82812 + 4 * 0xc, so
 *      aSegmentIds[mode + 0xc] IS activeVertexExecAddresses[mode].  For
 *      GL_TRIANGLES that is dwTrianglesExecAddress from step 2.
 *
 * Two units + culling + XYZ3 therefore emits 0x78800401.  These are the two
 * ordinary routines; the user-clip override below is the third accepted state.
 *
 * One boundary the same functions draw, worth knowing before widening this:
 * with user clip planes enabled the vendor overwrites the whole exec table with
 * 0x79000401 (routine 0x24), and (mask & 0x18) == 0x18 with
 * glimCullFaceMode == GL_FRONT_AND_BACK clears mask bit 0x10.  This client emits
 * the 0x24 override when clip state is active, but never GL_FRONT_AND_BACK
 * culling (see wc3c_cull_state).
 */
/*
 * ABI 1.90: `type` is the class -- WC3C_CMD_PRIM_TRIANGLES_ATTR, or
 * WC3C_CMD_PRIM_QUADS_ATTR / WC3C_CMD_PRIM_QUAD_STRIP_ATTR for a filled quad
 * list or quad strip.  The vendor's producer frames those with
 * __TCBeginHeaders[mode] and the same per-mode position word, which for a quad
 * is the triangles' word; only the header and the vertex quantum change.
 */
/*
 * ABI 1.91: `normals` -- a texgen draw beside the second unit.  The payload
 * then carries the normal between the colour and the position (the packed
 * layouts' order), and every vertex opens with {0x30001003, nx, ny, nz}, which
 * __TCDrawArraysGeneric@0016e992 writes before the coordinates.
 */
static inline void wc3c_emit_attr_class_n(struct wc3c_stream *s,
					  const float *vertices,
					  uint32_t n_vertices, int rgba,
					  uint32_t exec_function, uint32_t type,
					  int normals)
{
	uint32_t exec_word = WC_TC_VERTEX_EXEC_WORD(exec_function);
	uint32_t vertex_cmd = (exec_word & WC_TC_VERTEX_EXEC_KEEP_MASK) | WC_TC_VERTEX_EXEC_TEMPLATE | 1;
	uint32_t color_cmd = rgba ? WC_TC_ATTRIBUTE_RGBA : WC_TC_ATTRIBUTE_RGB;
	uint32_t color_n = rgba ? 4u : 3u;
	uint32_t normal_n = normals ? 3u : 0u;
	uint32_t stride = 4u + color_n + normal_n + 3u;
	uint32_t need = wc3c_attr_words(n_vertices, rgba, normals);
	uint32_t *w;
	uint32_t v;

	if ((type == WC3C_CMD_PRIM_QUADS_ATTR ?
	     (!n_vertices || n_vertices % 4u || n_vertices > 508u) :
	     type == WC3C_CMD_PRIM_QUAD_STRIP_ATTR ?
	     (n_vertices < 4u || n_vertices % 2u || n_vertices > 510u) :
	     (type != WC3C_CMD_PRIM_TRIANGLES_ATTR || !n_vertices ||
	      n_vertices % 3u || n_vertices > WC3C_MAX_PRIM_TRI_VERTICES)) ||
	    (exec_function != WC3C_EXEC_FUNCTION_STR &&
	     exec_function != WC3C_EXEC_FUNCTION_CULL_STR &&
	     exec_function != WC3C_EXEC_FUNCTION_STR_POINT &&
	     exec_function != WC3C_EXEC_FUNCTION_CLIP)) {
		s->failed = 1;
		return;
	}
	wc3c_begin(s, type);
	/*
	 * This is the one emitter whose payload is INTERLEAVED with command
	 * words, so it cannot hand its floats to wc3c_emit_primitive_iva's
	 * memcpy.  It writes the most words per vertex of any path (15 with
	 * alpha), which made wc3c_put's per-word capacity check the single
	 * largest item in a two-unit frame -- see wc3c_reserve.  The word count
	 * is exact and comes from the same helper the oracle checks the entry
	 * length against, so one reserve replaces all of them.
	 */
	w = wc3c_reserve(s, need);
	if (!w)
		return;
	*w++ = type == WC3C_CMD_PRIM_QUADS_ATTR ? WC_TC_BEGIN_QUADS :
	       type == WC3C_CMD_PRIM_QUAD_STRIP_ATTR ? WC_TC_BEGIN_QUAD_STRIP :
	       WC_TC_BEGIN_TRIANGLES;
	for (v = 0; v < n_vertices; v++) {
		const float *p = vertices + (size_t)v * stride;
		uint32_t i;

		if (normals) {
			*w++ = WC_TC_ATTRIBUTE_NORMAL;
			for (i = 0; i < 3u; i++)
				*w++ = wc3c_float_bits(p[4 + color_n + i]);
		}
		*w++ = WC_TC_ATTRIBUTE_TEXCOORD0;
		*w++ = wc3c_float_bits(p[0]);
		*w++ = wc3c_float_bits(p[1]);
		*w++ = WC_TC_ATTRIBUTE_TEXCOORD1;
		*w++ = wc3c_float_bits(p[2]);
		*w++ = wc3c_float_bits(p[3]);
		*w++ = color_cmd;
		for (i = 0; i < color_n; i++)
			*w++ = wc3c_float_bits(p[4 + i]);
		*w++ = vertex_cmd;
		for (i = 0; i < 3u; i++)
			*w++ = wc3c_float_bits(p[4 + color_n + normal_n + i]);
	}
	*w++ = WC_TC_PRIMITIVE_TERMINATOR;
	wc3c_commit(s, need);
	wc3c_end(s);
}

static inline void wc3c_emit_attr_class(struct wc3c_stream *s,
					const float *vertices,
					uint32_t n_vertices, int rgba,
					uint32_t exec_function, uint32_t type)
{
	wc3c_emit_attr_class_n(s, vertices, n_vertices, rgba, exec_function,
			       type, 0);
}

static inline void wc3c_emit_triangles_attr_exec(struct wc3c_stream *s,
						const float *vertices,
						uint32_t n_vertices, int rgba,
						uint32_t exec_function)
{
	wc3c_emit_attr_class(s, vertices, n_vertices, rgba, exec_function,
			     WC3C_CMD_PRIM_TRIANGLES_ATTR);
}

/*
 * The non-culling form, kept so every existing caller and the oracle see an
 * unchanged word sequence.
 */
static inline void wc3c_emit_triangles_attr(struct wc3c_stream *s,
					    const float *vertices,
					    uint32_t n_vertices, int rgba)
{
	wc3c_emit_triangles_attr_exec(s, vertices, n_vertices, rgba,
				      WC3C_EXEC_FUNCTION_STR);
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
	wc3c_emit_triangles_iva(s, vertices, n_vertices,
				WC3C_FLOATS_PER_VERTEX, WC_TC_IVA_XYZ,
				WC3C_EXEC_FUNCTION);
}

/*
 * Alpha-consuming fragment state uses the RHEL3 RGBA4+XYZ3 packed layout:
 * r,g,b,a,x,y,z.  Its begin selector is the only framing difference from the
 * RGB path; the execution function and triangle-list limits are unchanged.
 */
static inline void wc3c_emit_triangles_rgba(struct wc3c_stream *s,
					    const float *vertices,
					    uint32_t n_vertices)
{
	wc3c_emit_triangles_iva(s, vertices, n_vertices,
				WC3C_RGBA_FLOATS_PER_VERTEX, WC_TC_IVA_RGBA_XYZ,
				WC3C_EXEC_FUNCTION);
}

/*
 * The shared Solaris/RHEL fragment flush-and-idle trailer.  The kernel
 * validator requires every DRAW to end here, and DRM_WILDCAT_SUBMIT_FINISH
 * pairs it with a fragment-dependent read to form the render-finished boundary.
 */
static inline void wc3c_emit_flush_trailer(struct wc3c_stream *s)
{
	wc3c_begin(s, WC3C_CMD_FLUSH_TRAILER);
	wc3c_put(s, WC_CG_PACKET_HEADER(6));
	wc3c_put(s, WC_CG_ENVELOPE_OPEN_TOKEN);
	wc3c_put(s, WC_CG_ENVELOPE_OPEN);
	wc3c_put(s, WC_CG_LOAD(0x63, CG_20C7));
	wc3c_put(s, 0x00000000);
	wc3c_put(s, WC_CG_ENVELOPE_CLOSE);
	wc3c_put(s, WC_CG_ENVELOPE_CLOSE_TOKEN);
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
/*
 * ABI 1.44: fixed-function lighting, the vendor's object-space directional
 * form (docs/09-geometry-engine.md section 9.11).
 *
 * `dir` is the unit vector TOWARDS the light and `half` the unit half vector
 * normalize(dir + (0,0,1)), both in OBJECT space -- what __CGValidateLighting
 * derives (aUnitPositionEye / aHalfVectorEye) when GL_NORMALIZE is off, and
 * what Mesa's own object-space path (`_VP_inf_norm`, `_h_inf_norm` under the
 * inverse modelview) computes.  Colours are the RAW GL light colours; the
 * engine forms the products with the material, which travels as the
 * current-attribute commands below.  `color_material_mask` is
 * __TCColorMaterial's mask: ambient 1, diffuse 4, emission 0x10, specular
 * 0x40, ambient-and-diffuse 5, << 1 for the back face, both for
 * GL_FRONT_AND_BACK.
 */
struct wc3c_light {
	float dir[3];
	float half[3];
	float ambient[3];
	float diffuse[3];
	float specular[3];
	/*
	 * ABI 1.48: a positional light.  `dir` then carries the light's
	 * OBJECT-space position (the client transforms the eye-space value
	 * under an isotropic modelview), the table's w word is -1.0 instead
	 * of 0 and `half` is the negated spot direction ((0,0,1) for the GL
	 * default) -- __TC3ValidateLightParameters' positional form exactly.
	 * `attenuated` puts the real (c, l, q) factors in table words 19..21
	 * (the vendor's dwFlags bit 2 form) and moves the light function to
	 * 0x85; GL attenuates by the EYE distance, so under a scaled
	 * modelview the linear/quadratic factors arrive pre-scaled by s/s^2.
	 */
	int positional;
	int attenuated;
	float atten[3];
	/*
	 * ABI 1.48: a spot light.  `half` carries the NEGATED normalized spot
	 * direction, word 7 the exponent, word 11 the cos of the cutoff
	 * (-2.0 = no spot); a live word 7 or 11 selects the 0x85 row.
	 */
	int spot;
	float spot_exponent;
	float spot_cutoff_cos;
};

struct wc3c_lighting_state {
	int enabled;
	int prev_enabled;		/* register 27's count must be zeroed once */
	uint32_t count;			/* 1..WC3C_MAX_LIGHTS */
	struct wc3c_light lights[WC3C_MAX_LIGHTS];
	float model_ambient[3];		/* GL_LIGHT_MODEL_AMBIENT rgb */
	/*
	 * __TCColorMaterial@002211f4's mask: ambient 0x01, diffuse 0x04,
	 * ambient-and-diffuse 0x05, specular (GL_SPECULAR, 0x1202) 0x10,
	 * emission (GL_EMISSION, 0x1600) 0x40; << 1 for the back face, both
	 * bits for GL_FRONT_AND_BACK.  A tracked component comes from the
	 * vertex colour and its material register is ignored.
	 */
	/* ABI 1.48: register 27 bit 0, the engine's own normalize -- exact
	 * for unit normals (the rsqrt table is exact on powers of two), sent
	 * with every positional/attenuated form as the GL_NORMALIZE guard. */
	int normalize;
	/* ABI 1.48: register 27 bit 2 + the 0x85 row -- the engine computes
	 * the per-vertex half vector with the viewer at the OBJECT-space
	 * origin, so the client sends it only for translation-free
	 * modelviews; the half words then carry the infinite-viewer value as
	 * the placeholder. */
	int local_viewer;
	/*
	 * ABI 1.48: GL_LIGHT_MODEL_TWO_SIDE -- register 27 bit 8, cull
	 * control 0x200 (the facing is computed by the cull-class routine
	 * 0x22 whether or not culling is on), the both-faces material set
	 * followed by the BACK overrides (__TCSetCurrentInVertex's nibble-4
	 * ids) into the BDU back pairs.
	 */
	int two_sided;
	/*
	 * GL_SEPARATE_SPECULAR_COLOR (docs/09-geometry-engine.md section 9.14).  The Cougar
	 * lighting stage's D0 word is 0x600 normally and 0x80000600 when the
	 * specular is kept separate under texturing -- RE'd long ago, never
	 * sent.  Setting it asks the engine to add its own specular AFTER the
	 * texture instead of folding it into the primary colour.
	 */
	int separate_specular;
	float back_ambient[3];
	float back_diffuse[4];
	float back_specular[3];
	float back_emission[3];
	float back_shininess;
	/*
	 * ABI 1.77: lighting beside texgen.  The texgen frame's real modelview
	 * -- the engine's eye vector -- must survive this block, so it is not
	 * reloaded with the identity.  `texgen_function`, when non-zero,
	 * replaces the derived light function: 0x82 is
	 * __TC3LightFunctionsTable[4], the vendor's eye-space directional row,
	 * which its texgen states select.
	 */
	int texgen;
	uint32_t texgen_function;
	uint32_t color_material_mask;
	float ambient[3];		/* material, both faces */
	float diffuse[4];
	float specular[3];
	float emission[3];
	float shininess;
};

/* Routine ids of the lit rows of __TC3VertexFunctionTable
 * (docs/09-geometry-engine.md section 9.3). */
#define WC3C_EXEC_FUNCTION_LIT		0x12u
#define WC3C_EXEC_FUNCTION_LIT_TEX	0x13u
#define WC3C_EXEC_FUNCTION_LIT_CULL	0x18u
#define WC3C_EXEC_FUNCTION_LIT_CULL_TEX	0x1du

/*
 * The lit rows of __TC3VertexFunctionTable.  `textured` is vertex-state mask
 * bit 0x04 -- "a texture unit is enabled OR fog is enabled" -- exactly as it is
 * for wc3c_cull_exec_function below, so a fogged untextured lit draw passes 1
 * and runs 0x13 / 0x1d (ABI 1.74, docs/09-geometry-engine.md section 9.3.1).
 */
static inline uint32_t wc3c_lit_exec_function(const struct wc3c_cull_state *cull,
					      int textured)
{
	const int culling = cull && (cull->enabled || wc3c_polygon_two_sided(cull));

	if (culling)
		return textured ? WC3C_EXEC_FUNCTION_LIT_CULL_TEX :
				  WC3C_EXEC_FUNCTION_LIT_CULL;
	return textured ? WC3C_EXEC_FUNCTION_LIT_TEX : WC3C_EXEC_FUNCTION_LIT;
}

static inline int wc3c_color_material_mask_valid(uint32_t mask)
{
	static const uint32_t modes[5] = { 0x01u, 0x04u, 0x05u, 0x10u, 0x40u };
	unsigned i;

	if (!mask)
		return 1;
	for (i = 0; i < 5; i++)
		if (mask == modes[i] || mask == modes[i] << 1 ||
		    mask == (modes[i] | modes[i] << 1))
			return 1;
	return 0;
}

/*
 * The lighting block, after the fragment block (which re-arms register 50 to
 * 0 or 0x88 every frame and would otherwise undo this) and before the clip
 * block.  `wrap_nibble` is unit 0's REPEAT nibble the texture block put in
 * register 27 (bits [7:4]); this register is composed here in full because the
 * light count shares it.  Disabled: register 27 with count 0, once.
 */
/*
 * The material entry: __TCColorMaterial's control word, then the five
 * GL_FRONT_AND_BACK current-attribute commands of __TCMaterialCmds@00233180
 * column 2 -- ambient (id 5, rgb), diffuse (6, rgba), specular (7, rgb),
 * emission (8, rgb), shininess (9) -- the ids GL_SPECULAR (0x1202) and
 * GL_EMISSION (0x1600) select in __glMaterialfv_Current@000830ef and Solaris'
 * ogl_ifb_eval_materialfv.  Measured on hardware
 * (docs/09-geometry-engine.md section 9.12): the
 * ambient register multiplies the scene ambient, the diffuse the N.L term,
 * the specular the light's specular words scaled by (N.H)^shininess and
 * gated on N.L, and the emission is added as it is.
 */
static inline void wc3c_emit_material_state(struct wc3c_stream *s,
					    const struct wc3c_lighting_state *light)
{
	unsigned i;

	wc3c_begin(s, WC3C_CMD_STATE_MATERIAL);
	wc3c_put(s, WC_TC_COLOR_MATERIAL | light->color_material_mask);
	wc3c_put(s, 0);
	/* The BOTH-faces set (nibble 6, the ABI 1.44 block) loads front and
	 * back alike; the two-sided form then overrides the BACK pairs with
	 * the nibble-4 set (__TCSetCurrentInVertex's back ids). */
	wc3c_put(s, WC_TC_MATERIAL_BOTH_AMBIENT);
	for (i = 0; i < 3; i++)
		wc3c_put_f(s, light->ambient[i]);
	wc3c_put(s, WC_TC_MATERIAL_BOTH_DIFFUSE);
	for (i = 0; i < 4; i++)
		wc3c_put_f(s, light->diffuse[i]);
	wc3c_put(s, WC_TC_MATERIAL_BOTH_SPECULAR);
	for (i = 0; i < 3; i++)
		wc3c_put_f(s, light->specular[i]);
	wc3c_put(s, WC_TC_MATERIAL_BOTH_EMISSION);
	for (i = 0; i < 3; i++)
		wc3c_put_f(s, light->emission[i]);
	wc3c_put(s, WC_TC_MATERIAL_BOTH_SHININESS);
	wc3c_put_f(s, light->shininess);
	if (light->two_sided) {
		wc3c_put(s, WC_TC_MATERIAL_BACK_AMBIENT);
		for (i = 0; i < 3; i++)
			wc3c_put_f(s, light->back_ambient[i]);
		wc3c_put(s, WC_TC_MATERIAL_BACK_DIFFUSE);
		for (i = 0; i < 4; i++)
			wc3c_put_f(s, light->back_diffuse[i]);
		wc3c_put(s, WC_TC_MATERIAL_BACK_SPECULAR);
		for (i = 0; i < 3; i++)
			wc3c_put_f(s, light->back_specular[i]);
		wc3c_put(s, WC_TC_MATERIAL_BACK_EMISSION);
		for (i = 0; i < 3; i++)
			wc3c_put_f(s, light->back_emission[i]);
		wc3c_put(s, WC_TC_MATERIAL_BACK_SHININESS);
		wc3c_put_f(s, light->back_shininess);
	}
	wc3c_end(s);
}

static inline void wc3c_emit_light_stage(struct wc3c_stream *s, uint32_t units,
					 int separate_specular)
{
	wc3c_begin(s, WC3C_CMD_STATE_LIGHTSTAGE);
	wc3c_put(s, WC_CG_PACKET_HEADER(9));
	wc3c_put(s, WC_CG_ENVELOPE_OPEN_TOKEN);
	wc3c_put(s, WC_CG_ENVELOPE_OPEN);
	wc3c_put(s, WC_CG_WAIT);
	wc3c_put(s, wc3c_route_word(units));
	wc3c_put(s, WC_CG_LOAD_TEX_STAGE(2, 0xf));
	wc3c_put(s, separate_specular ? WC_CG_LIGHT_STAGE_SPECULAR : WC_CG_LIGHT_STAGE);
	wc3c_put(s, WC_CG_TEXOP_ADD);
	wc3c_put(s, WC_CG_TEXOP_SOURCE0);
	wc3c_put(s, 0x00000000u);
	wc3c_put(s, WC_CG_PACKET_HEADER(2));
	wc3c_put(s, WC_CG_ENVELOPE_CLOSE);
	wc3c_put(s, WC_CG_ENVELOPE_CLOSE_TOKEN);
	wc3c_end(s);
}

static inline void wc3c_emit_lighting_state_fogged(struct wc3c_stream *s,
						   struct wc3c_lighting_state *light,
						   uint32_t wrap_nibble, int textured,
						   int fogged, int with_material);

static inline void wc3c_emit_lighting_state(struct wc3c_stream *s,
					    struct wc3c_lighting_state *light,
					    uint32_t wrap_nibble, int textured,
					    int with_material)
{
	wc3c_emit_lighting_state_fogged(s, light, wrap_nibble, textured, 0,
					with_material);
}

/*
 * ABI 1.74: the same block for a FOGGED lit draw.  Register 45 keeps the
 * texture rule (0xbd untextured, 0xbf textured: __TC3ValidateFunctions tests
 * `ef & 0x300` on its lit-or-fog arm), register 50 keeps the lit function (the
 * table's fog half repeats the lit bytes), and only register 58 follows the
 * vertex-state mask's "texture OR fog" bit -- table[0x46] = 0x1d for an
 * untextured fogged lit draw.  The fog registers themselves travel in the
 * fragment block, which precedes this one.
 */
static inline void wc3c_emit_lighting_state_fogged(struct wc3c_stream *s,
						   struct wc3c_lighting_state *light,
						   uint32_t wrap_nibble, int textured,
						   int fogged, int with_material)
{
	unsigned i, l;
	float scene[3];
	uint32_t n;

	if (!light->enabled) {
		if (light->prev_enabled) {
			wc3c_begin(s, WC3C_CMD_STATE_CLIPCULL);
			wc3c_put(s, WC_TC_LOAD_GEOMETRY_LIGHTING_CONTROL);
			wc3c_put(s, wrap_nibble & 0xf0u);
			wc3c_end(s);
		}
		light->prev_enabled = 0;
		return;
	}
	if (!light->count || light->count > WC3C_MAX_LIGHTS ||
	    !wc3c_color_material_mask_valid(light->color_material_mask)) {
		s->failed = 1;
		return;
	}

	wc3c_emit_light_stage(s, textured ? 1u : 0u,
			      textured && light->separate_specular);

	/* Registers 42..44: the model ambient; 46..48: model + sum of the
	 * active lights' ambient (__TC3ValidateLighting@0013814c). */
	wc3c_begin(s, WC3C_CMD_STATE_RASTER);
	wc3c_put(s, WC_TC_LOAD_MODEL_AMBIENT);
	for (i = 0; i < 3; i++)
		wc3c_put_f(s, light->model_ambient[i]);
	wc3c_end(s);
	for (i = 0; i < 3; i++) {
		scene[i] = light->model_ambient[i];
		for (l = 0; l < light->count; l++)
			scene[i] += light->lights[l].ambient[i];
	}
	wc3c_begin(s, WC3C_CMD_STATE_RASTER);
	wc3c_put(s, WC_TC_LOAD_SCENE_AMBIENT);
	for (i = 0; i < 3; i++)
		wc3c_put_f(s, scene[i]);
	wc3c_end(s);

	/* Registers 192..: __TC3ValidateLightParameters@0013843c, 22 words a
	 * light, the count rounded up to even with a zero light. */
	n = light->count * 22u;
	if (light->count & 1u)
		n += 22u;
	wc3c_begin(s, WC3C_CMD_STATE_LIGHTS);
	wc3c_put(s, WC_TC_LOAD_LIGHTS(n));
	for (l = 0; l < light->count; l++) {
		const struct wc3c_light *lt = &light->lights[l];

		for (i = 0; i < 3; i++)
			wc3c_put_f(s, lt->dir[i]);
		/* w: 0 directional, -1.0 positional (ABI 1.48). */
		wc3c_put(s, lt->positional ? WC_F32_NEG_ONE : 0u);
		for (i = 0; i < 3; i++)
			wc3c_put_f(s, lt->half[i]);
		if (lt->spot)				/* spot exponent */
			wc3c_put_f(s, lt->spot_exponent);
		else
			wc3c_put(s, 0);
		for (i = 0; i < 3; i++)
			wc3c_put_f(s, lt->ambient[i]);
		if (lt->spot)				/* cos cutoff */
			wc3c_put_f(s, lt->spot_cutoff_cos);
		else
			wc3c_put(s, WC_F32_NEG_TWO);	/* -2.0: no spot */
		for (i = 0; i < 3; i++)
			wc3c_put_f(s, lt->diffuse[i]);
		wc3c_put(s, 0);				/* pad */
		for (i = 0; i < 3; i++)
			wc3c_put_f(s, lt->specular[i]);
		if (lt->attenuated) {
			/* ABI 1.48: the vendor's dwFlags-bit-2 form. */
			for (i = 0; i < 3; i++)
				wc3c_put_f(s, lt->atten[i]);
		} else {
			wc3c_put(s, WC_F32_ONE);	/* constant attenuation 1 */
			wc3c_put(s, 0);
			wc3c_put(s, 0);
		}
	}
	if (light->count & 1u)
		for (i = 0; i < 22; i++)
			wc3c_put(s, 0);
	wc3c_end(s);

	/*
	 * Registers 68..83 and 84..92: the modelview and the normal matrix.  The
	 * vendor never writes them for object-space lighting -- its frame image
	 * DMA-loads them (identity by default) whenever lighting is on
	 * (wStateFrameModeFlags bit 2 -> the 0x1080005e frame header), so the
	 * lit routines may read them; this client has no frame image and sends
	 * the identities explicitly.
	 *
	 * ABI 1.74, FOGGED: the modelview register is the engine's fog
	 * distance (eye z = (modelview x vertex).z), and the state block has
	 * already loaded the real matrix for it -- __TC3ValidateGeometry@001375b6
	 * writes the real modelview into the vendor's frame whenever fog is on,
	 * in every lighting class, so that is what its lit frame image carries.
	 * Reloading the identity here is what made the first lit fogged draw
	 * come out unfogged at every distance (glwcfog lit, 153/76/38 at d=5
	 * and d=80 alike: eye z read as the object z, 0).  Leave the state
	 * block's matrix standing; the normal matrix is unrelated to fog.
	 */
	if (!fogged && !light->texgen) {
		wc3c_begin(s, WC3C_CMD_STATE_MODELVIEW);
		wc3c_put(s, WC_TC_LOAD_MODELVIEW_MATRIX);
		for (i = 0; i < 16; i++)
			wc3c_put_f(s, (i % 5u) ? 0.0f : 1.0f);
		wc3c_end(s);
	}
	wc3c_begin(s, WC3C_CMD_STATE_NORMALMATRIX);
	wc3c_put(s, WC_TC_LOAD_NORMAL_MATRIX);
	for (i = 0; i < 9; i++)
		wc3c_put_f(s, (i % 4u) ? 0.0f : 1.0f);
	wc3c_end(s);

	/* Register 27: the count in bits [15:11] beside the wrap nibble;
	 * bit 0 is the engine's normalize (ABI 1.48). */
	wc3c_begin(s, WC3C_CMD_STATE_CLIPCULL);
	wc3c_put(s, WC_TC_LOAD_GEOMETRY_LIGHTING_CONTROL);
	wc3c_put(s, (wrap_nibble & 0xf0u) | (light->count << 11) |
		    (light->normalize ? 1u : 0u) |
		    (light->local_viewer ? 4u : 0u) |
		    (light->two_sided ? WC_TC_LIGHT_TWO_SIDED : 0u));
	wc3c_end(s);

	/* Register 50: __TC3LightFunctionsTable[3] = 0x81, infinite lights;
	 * ABI 1.48 rows: 0x85 attenuated, 0x83 positional.  The kernel
	 * derives the same value from the table, so a mismatch rejects. */
	for (l = 0, i = 0; l < light->count; l++)
		i |= ((light->lights[l].attenuated ||
		       light->lights[l].spot) ? 2u : 0u) |
		     (light->lights[l].positional ? 1u : 0u);
	wc3c_begin(s, WC3C_CMD_STATE_CLIPCULL);
	wc3c_put(s, WC_TC_LOAD_LIGHT_FUNCTION);
	wc3c_put(s, light->texgen && light->texgen_function ?
		    light->texgen_function :
		    ((i & 2u) || light->local_viewer) ? WC_TC_LIGHT_FN_ATTENUATED :
		    (i & 1u) ? WC_TC_LIGHT_FN_POSITIONAL : WC_TC_LIGHT_FN_DIRECTIONAL);
	wc3c_end(s);

	/* Register 45: lit is 0xbd, textured lit 0xbf (the vertex-output rule,
	 * docs/09-geometry-engine.md section 9.10, lit term). */
	wc3c_begin(s, WC3C_CMD_STATE_CLIPCULL);
	wc3c_put(s, WC_TC_LOAD_VERTEX_OUTPUT_FUNCTION);
	wc3c_put(s, textured ? WC_TC_VERTEX_OUTPUT_FN(1, 1) : WC_TC_VERTEX_OUTPUT_FN(0, 1));
	wc3c_end(s);

	/* Register 58: __TC3VertexFunctionTable[mask | 0x40], lit rows --
	 * mask bit 0x04 is texture OR fog (ABI 1.74). */
	wc3c_begin(s, WC3C_CMD_STATE_CLIPCULL);
	wc3c_put(s, WC_TC_LOAD_EXEC_FUNCTION);
	wc3c_put(s, (textured || fogged) ? WC_TC_EXEC_LIT_CULL_TEX : WC_TC_EXEC_LIT_PACKED);
	wc3c_end(s);

	/* The material: __TCColorMaterial's control then the both-face
	 * current-attribute commands of __TCSetCurrentInVertex. */
	if (with_material)
		wc3c_emit_material_state(s, light);
	light->prev_enabled = 1;
}

static inline int wc3c_append_state_block_hw_primitive_live_mv(
	struct wc3c_stream *s, uint32_t width, uint32_t height,
	const float *mvp, const float *modelview,
	const struct wc3c_cull_state *cull,
	const struct wc3c_primitive_raster_state *raster,
	uint32_t live_texture_bits)
{
	if (!width || !height || width > WC3C_MAX_TARGET_EXTENT || height > WC3C_MAX_TARGET_EXTENT)
		return -1;

	if (mvp)
		wc3c_emit_transform(s, mvp);
	else
		wc3c_emit_transform_identity(s);
	/*
	 * Immediately after the MVP, which is where __TC3ValidateModelView puts
	 * it: the two matrices are written by one producer, in that order.  Only
	 * a fogged frame carries it, and the kernel enforces the pairing.
	 */
	if (modelview)
		wc3c_emit_modelview(s, modelview);
	wc3c_emit_viewport(s, width, height);
	wc3c_emit_primitive_raster_state_cull(s, raster, cull);
	wc3c_emit_default_state_cull_live(s, cull, raster, live_texture_bits);
	return s->failed ? -1 : 0;
}

/* The form without a modelview, i.e. without fog. */
static inline int wc3c_append_state_block_hw_primitive_live(
	struct wc3c_stream *s, uint32_t width, uint32_t height,
	const float *mvp, const struct wc3c_cull_state *cull,
	const struct wc3c_primitive_raster_state *raster,
	uint32_t live_texture_bits)
{
	return wc3c_append_state_block_hw_primitive_live_mv(
		s, width, height, mvp, NULL, cull, raster, live_texture_bits);
}

/* Append form for a stream with nothing bound yet. */
static inline int wc3c_append_state_block_hw_primitive(
	struct wc3c_stream *s, uint32_t width, uint32_t height,
	const float *mvp, const struct wc3c_cull_state *cull,
	const struct wc3c_primitive_raster_state *raster)
{
	return wc3c_append_state_block_hw_primitive_live(s, width, height, mvp,
							 cull, raster, 0u);
}

/*
 * The same block at the START of a stream, which is what a client that submits
 * one draw per submission wants.  Kept as the primary entry point so every
 * existing caller and the hardware oracle see an unchanged word sequence; the
 * append form above is the identical body without the reset, for a client that
 * concatenates several draws into one submission.
 */
static inline int wc3c_emit_state_block_hw_primitive(
	struct wc3c_stream *s, uint32_t width, uint32_t height,
	const float *mvp, const struct wc3c_cull_state *cull,
	const struct wc3c_primitive_raster_state *raster)
{
	s->count = 0;
	s->entry_count = 0;
	s->failed = 0;
	return wc3c_append_state_block_hw_primitive(s, width, height, mvp, cull,
						   raster);
}

static inline int wc3c_emit_state_block_hw(struct wc3c_stream *s,
					   uint32_t width, uint32_t height,
					   const float *mvp,
					   const struct wc3c_cull_state *cull)
{
	return wc3c_emit_state_block_hw_primitive(s, width, height, mvp, cull,
		(const struct wc3c_primitive_raster_state *)0);
}

static inline int wc3c_emit_state_block(struct wc3c_stream *s,
					uint32_t width, uint32_t height)
{
	return wc3c_emit_state_block_hw(s, width, height, (const float *)0,
					(const struct wc3c_cull_state *)0);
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

/*
 * Complete single-primitive textured DRAW stream: state block, texture unit 0,
 * optional fragment state, one target-sized texcoord+RGB3+XYZ3 triangle list,
 * trailer.
 *
 * `vertices` has an ST2 prefix for 2D or STR3 prefix for 3D/cube.  `frag` may
 * be NULL; when non-NULL the caller must have set frag->texture to the target's
 * exact vertex-mode contribution, since the geometry and vertex modes are
 * shared registers.  Texture state precedes fragment state for the reason
 * documented on wc3c_emit_texture_state.
 */
static inline int wc3c_build_draw_textured(struct wc3c_stream *s,
					   uint32_t width, uint32_t height,
					   const struct wc3c_texture_state *tex,
					   const struct wc3c_fragment_state *frag,
					   const float *vertices,
					   uint32_t n_vertices)
{
	if (wc3c_emit_state_block(s, width, height))
		return -1;

	wc3c_emit_texture_state(s, tex, frag);
	if (frag)
		wc3c_emit_fragment_state(s, frag);
	wc3c_emit_triangles_layout(s, vertices, n_vertices,
		wc3c_tex_coord_components(tex->target), 0,
		tex->target == WC3C_TEX_TARGET_2D ? WC3C_EXEC_FUNCTION :
			WC3C_EXEC_FUNCTION_STR);
	wc3c_emit_flush_trailer(s);
	return s->failed ? -1 : 0;
}

#endif /* _WILDCAT_3D_CLIENT_H_ */
