/* SPDX-License-Identifier: MIT */
#ifndef _UAPI_WILDCAT_DRM_H_
#define _UAPI_WILDCAT_DRM_H_

#ifdef __KERNEL__
#include <drm/drm.h>
#else
#include "drm.h"
#endif

#define DRM_WILDCAT_ABI_MAJOR	1
#define DRM_WILDCAT_ABI_MINOR	120	/* ABI 1.120: DRM_WILDCAT_X11_QUERY
					 * reports a mode serial, bumped by
					 * every modeset, so a windowed
					 * client can drop a scanout size
					 * it cached.
					 * 1.119: registered X11 clients
					 * may bind independent targets, and
					 * a hidden-image request reports
					 * contention.
					 * 1.118: separate render-node targets.
					 * 1.117: a suspended X client
					 * can bind a colour-only target.
					 * 1.116: X master may suspend a
					 * client's display and hidden leases.
					 * 1.115: packed RGBA8 + XYZW triangle
					 * positions, unlit and unfogged, with
					 * zero or one 2D texture.
					 * 1.114: bounded snapshot damage and
					 * generation-checked preservation.
					 * 1.113: FEATURE2_DUAL_HEAD; private
					 * engine ioctls refused in dual mode.
					 * 1.112: the exclusive owner may
					 * draw into, and read back, the
					 * displayed image -- GL_FRONT --
					 * (TARGET_DISPLAY_IMAGE, READBACK_BACK,
					 * FEATURE2_FRONT_IMAGE).
					 * 1.111: a target bind keeps the
					 * display buffering of the exclusive
					 * owner and of a hidden-image holder
					 * (FEATURE2_KEEP_BUFFERING).
					 * 1.110: edge-flagged unfilled polygons
					 * (FEATURE2_POLYGON_EDGE).
					 * 1.109: native line strips and loops
					 * (FEATURE2_LINE_STRIP_LOOP).
					 * 1.108: native triangle strips and fans
					 * (FEATURE2_TRI_STRIP_FAN).
					 * 1.107: X-server fullscreen permission.
					 * 1.106: native-window MSAA with destination alpha.
					 * 1.105: native-window 16x MSAA.
					 * 1.104: native-window 8x MSAA.
					 * 1.103: polygon smooth in the
					 * polygon raster-mode frame.
					 * 1.102: measured negative COPY zoom.
					 * 1.101: host stencil write.
					 * 1.100: fullscreen front-image readback.
					 * 1.99: hardware RGBA8 mipmap generation.
					 * 1.98: full-size TEX_READBACK through
					 * chained receive buffers.
					 * 1.97: TEXCOPY from the caller's
					 * own target
					 * (FEATURE2_TEXCOPY_TARGET).
					 * 1.96: the LOD bias in the
					 * target-mode word
					 * (FEATURE2_LOD_BIAS).
					 * 1.95: a mip chain on a 3D
					 * texture (FEATURE2_MIPMAP_3D).
					 * 1.94: a mip chain on each of
					 * two texture units
					 * (FEATURE2_TWO_UNIT_MIPMAP).
					 * 1.93: GL_COMBINE texture
					 * environments (FEATURE2_TEXENV_COMBINE).
					 * 1.92: the native texel formats
					 * in TEX_ALLOC/UPLOAD/READBACK
					 * (FEATURE2_TEXEL_FORMATS).
					 * 1.91: texgen beside a second
					 * texture unit (FEATURE2_TWO_UNIT_TEXGEN).
					 * 1.90: two texture units on
					 * filled quads and quad strips
					 * (FEATURE2_TWO_UNIT_NGON).
					 * 1.89: differing polygon modes
					 * on quads, quad strips and polygons
					 * (FEATURE2_NGON_FACES).
					 * 1.88: user clip planes beside
					 * filled quads (FEATURE2_CLIP_NGON).
					 * 1.87: 4x multisampling beside
					 * filled quads (FEATURE2_MSAA_NGON).
					 * 1.86: a 3D/cube target beside
					 * filled quads (FEATURE2_TARGET_NGON).
					 * 1.85: texgen beside filled quads
					 * and quad strips (FEATURE2_TEXGEN_NGON).
					 * 1.84: lit filled quads and quad
					 * strips (FEATURE2_LIT_NGON).
					 * 1.83: user clip planes beside
					 * texgen (FEATURE2_TEXGEN_CLIP).
					 * 1.82: texgen beside 4x
					 * multisampling (FEATURE2_TEXGEN_MSAA).
					 * 1.81: GET_INFO's features2;
					 * texgen beside fog
					 * (FEATURE2_TEXGEN_FOG).
					 * 1.80: object-linear texgen planes
					 * and a live unit-0 texture matrix
					 * (FEATURE_LINEAR_TEXGEN).
					 * 1.79: one 2D unit may carry the
					 * projective (s,t,r,q) four-coordinate
					 * layout (FEATURE_PROJECTIVE_TEXCOORD).
					 * 1.78: point smoothing under a
					 * GL_POINT polygon face
					 * (FEATURE_SMOOTH_POINT_FACE).
					 * 1.77: lighting beside texgen
					 * (FEATURE_LIT_TEXGEN) -- a lit primitive
					 * may carry live texgen codes, with light
					 * function 0x81 or the eye-space 0x82.
					 * 1.76: up to 32 lights
					 * (FEATURE_LIGHTS_32) -- the light block
					 * and register 27's count field [16:11].
					 * 1.75: GL_FLAT on the Cougar
					 * (FEATURE_FLAT_SHADE) -- geometry-mode
					 * bit 0 in the texture and fragment frames.
					 * 1.74: fog beside lighting on the
					 * geometry engine (FEATURE_LIT_FOG) -- a
					 * lit primitive may carry the fog frame,
					 * the modelview and the lit light function.
					 * 1.73: PRESENT_COPY and SCANOUT_LEASE
					 * PRESENT answer "frame not ready" with
					 * ENODATA instead of EAGAIN, which libdrm's
					 * drmIoctl() retries for ever.
					 * 1.72: packed vertices -- a one-word
					 * RGBA8 colour and an xy position
					 * (FEATURE_PACKED_VERTEX).
					 * 1.71: the GL_DECAL texture environment.
					 * 1.70: TEX_UPLOAD of a rectangle of
					 * a 2D map, read with a row stride
					 * (FEATURE_TEX_RECT).
					 * 1.69: host depth words back into the
					 * depth plane (DRM_IOCTL_WILDCAT_ZS_WRITE).
					 * 1.68: the GL_ADD texture environment.
					 * 1.67: TEX_UPLOAD may load a band of
					 * rows of a 2D map (struct drm_wildcat_texture
					 * y/rows).  1.66: a texture may be a window-system
					 * buffer's snapshot (DRM_IOCTL_WILDCAT_SNAPSHOT),
					 * which a file holding that buffer may sample.
					 * (1.65 was a withdrawn experiment.)
					 * ABI 1.64: a cross-file target copy is accepted
					 * only from a completed render-node frame;
					 * ATTACH_GEM.copies now means the producer
					 * may omit its CPU-readable staging copy;
					 * PRESENT_COPY returns EAGAIN while that
					 * exact target is awaiting its FRAME token.
					 * ABI 1.63: explicit render-node frame boundary.
					 * ABI 1.62: exclusive full-screen scanout lease.
					 * ABI 1.61: opt-in master-only PRESENT_COPY.
					 * ABI 1.60: a render target can be named by a GEM
					 * object and copied into another file's texture
					 * by the engine (FEATURE_TEXCOPY).
					 * ABI 1.59: a render node's own target coexists
					 * with a display owner, and it may read that
					 * target back (FEATURE_RENDER_COEXIST).
					 * ABI 1.58: a render node may submit native
					 * DRAW and FINISH, and use WAIT and TEXTURE,
					 * bounded by the target it owns and bound
					 * (FEATURE_RENDER_SUBMIT).  SWAP, CLEAR and
					 * DOUBLE_BUFFER stay refused to it.
					 * ABI 1.57: file-owned serialized colour
					 * render-target objects (FEATURE_RENDER_TARGET).
					 * ABI 1.56: render-safe file-owned shmem
					 * GEM create/map-offset ioctls plus PRIME
					 * export/import (FEATURE_RENDER_GEM).
					 * ABI 1.55: DOUBLE_BUFFER HIDDEN -- a
					 * windowed client draws into the hidden
					 * IMAGE and never swaps; X keeps IMAGE0
					 * (DRM_WILDCAT_FEATURE_HIDDEN_DRAW).
					 * ABI 1.54: TEXTURE ALLOC takes the mip
					 * level and places consecutive levels in
					 * alternate texture banks
					 * (DRM_WILDCAT_FEATURE_TEX_LEVEL_BANK).
					 * ABI 1.53: fog with TWO texture units
					 * (DRM_WILDCAT_FEATURE_TWO_UNIT_FOG). */
					/* ABI 1.52: GL_SEPARATE_SPECULAR_COLOR --
					 * the four vendor words, admitted only
					 * together (DRM_WILDCAT_FEATURE_SEPARATE_SPECULAR). */
					/* ABI 1.51: native quads, quad strips
					 * and GL_POLYGON -- the vendor begin
					 * words -- with routine 0x25 for the
					 * non-FILL polygon
					 * (DRM_WILDCAT_FEATURE_NGON). */
					/* ABI 1.50: sphere/normal/reflection
					 * texture-coordinate generation on the
					 * geometry engine
					 * (DRM_WILDCAT_FEATURE_TEXGEN). */
					/* ABI 1.49: the zoomed engine copy
					 * (DRM_WILDCAT_FEATURE_ASYNC_SWAP);
					 * out_sequence publishes at the
					 * present, not at ioctl return. */
					/* ABI 1.46: 2D writes leave the alpha
					 * plane alone -- the KMS damage flush,
					 * the 2D upload and the 2D fill/copy
					 * write RGB only; alpha belongs to GL
					 * (depth-24 server; the glass alpha is
					 * GL-readable state).  No struct or
					 * flag changed. */

#define DRM_WILDCAT_UCODE_NONE		0
#define DRM_WILDCAT_UCODE_PASSTHROUGH	1
#define DRM_WILDCAT_UCODE_GEOMETRY	2

#define DRM_WILDCAT_FEATURE_DMA		(1ULL << 0)
#define DRM_WILDCAT_FEATURE_GEOMETRY_UCODE	(1ULL << 1)
#define DRM_WILDCAT_FEATURE_SUBMIT	(1ULL << 2)
#define DRM_WILDCAT_FEATURE_ACCEL_2D	(1ULL << 3)	/* DRM_IOCTL_WILDCAT_2D */
#define DRM_WILDCAT_FEATURE_DEPTH	(1ULL << 4)	/* depth state + CLEAR_DEPTH */
#define DRM_WILDCAT_FEATURE_BLEND	(1ULL << 5)	/* blend/alpha state + RGBA vertices */
#define DRM_WILDCAT_FEATURE_TEXTURE	(1ULL << 6)	/* DRM_IOCTL_WILDCAT_TEXTURE */
#define DRM_WILDCAT_FEATURE_TEXTURE_SAMPLE	(1ULL << 7)	/* CMD_STATE_TEXTURE + ST vertices */
#define DRM_WILDCAT_FEATURE_POLYGON_OFFSET	(1ULL << 8)	/* CMD_STATE_POLYOFFSET */
#define DRM_WILDCAT_FEATURE_READBACK	(1ULL << 9)	/* DRM_IOCTL_WILDCAT_READBACK */
#define DRM_WILDCAT_FEATURE_SCISSOR	(1ULL << 10)	/* CMD_STATE_FRAGMENT scissor triple */
/*
 * ABI 1.16.  The geometry engine's own transform and backface cull.
 *
 * Nothing new is transported: the combined-transform packet (CMD_STATE_TRANSFORM)
 * and the cull packets (0x1c012801 / 0x1c811003 / 0x1c014001, ordinary CLIPCULL
 * and RASTER entries) have always been part of the accepted stream.  What this
 * bit says is that CMD_PRIM_TRIANGLES also accepts the two CULL-enabled vertex
 * execution functions the vendor selects for that state -- 0x1a untextured and
 * 0x1b textured -- so a client may hand the hardware object-space vertices plus
 * a real matrix instead of pre-transformed ones plus identity.
 */
#define DRM_WILDCAT_FEATURE_HW_TNL	(1ULL << 11)
/* Master-only diagnostic transfer through jfb's framebuffer PM engine path. */
#define DRM_WILDCAT_FEATURE_FB_TRANSFER	(1ULL << 12)
/* Native GL_POINTS/GL_LINES packets and their bounded Cougar raster state. */
#define DRM_WILDCAT_FEATURE_POINTS_LINES	(1ULL << 13)
/* Per-format alpha/no-alpha mode plus RGBA draw/clear write masks. */
#define DRM_WILDCAT_FEATURE_DEST_ALPHA	(1ULL << 14)
/* Depth-aware texture transfer plus 3D/cube sampler frames and STR vertices. */
#define DRM_WILDCAT_FEATURE_TEXTURE_TARGETS	(1ULL << 15)
/*
 * ABI 1.24.  Both fixed-function texture units in one pass.
 *
 * CMD_STATE_TEXTURE gains a two-unit form, CMD_STATE_TEXCOORD carries the four
 * register blocks the vendor emits unconditionally once unit 1 is enabled, and
 * CMD_PRIM_* accepts a packed vertex declaring FOUR texture-coordinate floats.
 *
 * The unit index is the Cougar index -- C3TexSetMasks@00025f23 gives
 * allocMask = loadType & 0xff = 1 << unit on the multitexture arm, and
 * __CGLoadTextureFrames@0010218e routes unit 1's sampler registers with
 * 0x5c000002.  This driver keeps its mirrored texture residency, so each
 * Cougar holds both images and only the sampler routing is per unit; that
 * costs texture memory the vendor saves and buys a change this driver does
 * not have to make to the allocator.
 *
 * Whether the hardware then feeds packed coordinate floats [0..1] to unit 0 and
 * [2..3] to unit 1 is EXACTLY what the four-component layout is here to test:
 * see docs/11-textures.md section 11.11.
 */
#define DRM_WILDCAT_FEATURE_MULTITEXTURE	(1ULL << 16)
/*
 * ABI 1.25.  CMD_PRIM_TRIANGLES_ATTR: the per-attribute vertex stream, which is
 * what actually delivers a second texture coordinate set.  Separate from
 * FEATURE_MULTITEXTURE because 1.24 can bind both units and still only feed one
 * coordinate set to them.
 */
#define DRM_WILDCAT_FEATURE_MULTITEX_COORDS	(1ULL << 17)
/*
 * ABI 1.31.  Hardware fog for triangles.
 *
 * Fog has two producers in the vendor driver, which is why it looked
 * unimplementable while only one had been read.  The fragment validator
 * __CGValidateFragmentRegisters@00100c52 emits the colour {0x63000004, packed}
 * and, when the mode changes, a 32-entry ramp {0x68000000, 32 words}, and sets
 * geometry-mode bit 0x00080000.  The scale and bias it computes are emitted by
 * the GEOMETRY validator __TC3ValidateFragment@00139894 as
 * {0x1c41a002, scale, derivedBias} and {0x1c41b002, offset, bias} -- those two
 * already pass CMD_STATE_RASTER unchanged, so they need no new class.
 *
 * A ramp entry is `level | (level_n - level_{n+1}) << 16` with a 10-bit level
 * (0x3ff = fog factor 1.0), proven three ways in
 * See docs/09-geometry-engine.md section 9.15.
 *
 * FEATURE_FOG by itself retains ABI 1.31's untextured contract.  Pass R1 later
 * closed the exact pre-lit state this driver produces: no texture uses 0xbd,
 * and one ordinary 2D texture uses 0xbf.  ABI 1.37 advertises that wider state
 * separately with FEATURE_TEXTURED_FOG.  Multitexture and 3D/cube texture
 * combinations remain outside that proof and stay refused.
 */
#define DRM_WILDCAT_FEATURE_FOG		(1ULL << 18)
/*
 * ABI 1.33.  Hardware polygon stipple -- CMD_STATE_POLYSTIPPLE below.
 *
 * The 32x32 mask travels in the fixed-length bulk opcode 0x67
 * LoadPolygonStipple (header + 32 words) into CG_PLGNSTPINDX/DATA, and the
 * Cougar polygon raster-mode register CG_PLYGNCTRL (7) carries the enable and
 * the two index masks.  Both vendor drivers copy the mask into the frame
 * VERBATIM -- __CGValidateRasterizationRegisters@000fe83c and
 * __C3ValidateRasterizationRegisters@001035d3 on RHEL3, and
 * ogl_ifb_eval_polygon_stipple@001352f0 in Solaris 9's oglSUNWjfb.so.7 -- so
 * the wire word is fully pinned by what each of them stores:
 *
 *   bit b of word r = the mask pixel at x = b, row r; bit 0 is the LEFTMOST
 *   pixel of the row.  A set bit DRAWS the fragment.
 *
 * The two hosts are opposite-endian and agree, which is what proves the word is
 * a value and not a byte string: RHEL3 stores the client bitmap bit-reversed
 * per byte (__glUnpackImage@0009055c runs every byte of a GL_BITMAP through
 * __glMsbToLsbTable@00227ce0 unless UNPACK_LSB_FIRST is set) and copies the
 * result out little-endian; Solaris keeps the bitmap MSB-first and reverses the
 * whole 32-bit word on the way out (ogl_ifb_reverse_bits@0016e868, table at
 * 002b46dc).  Both land on x = bit index.
 *
 * See docs/10-fragment-pipeline.md section 10.12.
 */
#define DRM_WILDCAT_FEATURE_POLY_STIPPLE	(1ULL << 19)
/*
 * Colour logic operations (ABI 1.34).
 *
 * CG_DLCTRL (0x20be, packet 0x63004000) carries two 4-bit ternary-ROP selectors
 * at bits 19:16 and 23:20, and __CGValidateFragmentRegisters@00100c52 writes the
 * SAME code to both.  The code is `dwLogicOp & 0xf`, and that is the X11 GX ROP
 * code: GL numbers GL_CLEAR..GL_SET as 0x1500..0x150f precisely so the low
 * nibble is GXclear(0)..GXset(0xf), which is why all 16 GL logic operations map
 * with no table.  Disabled is 0x00330000 -- GXcopy in both fields, and the value
 * our bootstrap, our 2D machine-state restore and the vendor's own clear packet
 * all already write.
 *
 * Nothing else lives in the word on a draw.  dwTcStateWord64 (+0x13788) has
 * exactly three references in the whole DRI -- initialised to 0, the byte read,
 * the store -- so the emitted word is exactly sel<<16 | sel<<20.  Bit 0 is the
 * kernel clear producer's "packed colour" flag and is always 0 here.
 *
 * BLENDING AND LOGIC OP ARE MUTUALLY EXCLUSIVE, which is both what GL requires
 * and what the vendor does: its blend arm is
 * `if (!bBlendEnabled || bColorLogicOpEnabled) dwTcGeometryMode &= 0xf3ffffff`,
 * emitting no blend word at all.  The validator refuses the combination.
 *
 * GL_DITHER is deliberately NOT part of this.  It is geometry-mode bit 28, not a
 * CG_DLCTRL field, and its gate drawFramebufferState.bClearRequestFlag4 has
 * exactly one writer in the vendor binary -- a store of 0 -- so the arm that
 * would set bit 28 is dead code and the bit is unproven.  On an RGBA8 target not
 * dithering is conformant GL anyway.
 *
 * See docs/10-fragment-pipeline.md section 10.10.
 */
#define DRM_WILDCAT_FEATURE_LOGICOP	(1ULL << 20)
/*
 * The stencil test, its write mask, its clear and its readback (ABI 1.34).
 *
 * CG_STENCTRL (0x20b8, packet 0x63000100), composed by the same producer:
 *
 *	 7:0	reference
 *	15:8	value / compare mask
 *	18:16	fail op		21:19  zfail op		24:22  zpass op
 *	27:25	compare function (GL 0x200..0x207 -> 0..7, as depth)
 *	28/29/30 wrap bit for fail / zfail / zpass
 *	31	never written by anything; we send 0
 *
 * op codes KEEP 0, ZERO 1, REPLACE 2, INCR 3, DECR 4, INVERT 5, and
 * INCR_WRAP / DECR_WRAP are 3 / 4 plus that stage's wrap bit.  Geometry-mode bit
 * 24 is the enable; there is no vertex-mode term.  Our own bootstrap capture
 * 0x0e00ff00 decodes through this map as exactly the GL default state, which is
 * the cross-check that the field widths are right.
 *
 * CG_STEN (0x20b9, packet 0x63000200) is TWO fields, proved by the kernel's
 * CGClear@00011d6a / CGClearPbuffer@00012291 (`(byte)dwClearStencil |
 * dwStencilWriteMask`) and ICDClear@00010dd4 (`(byte)mask << 8`):
 *
 *	15:8	write-enable mask
 *	 7:0	clear / fill value
 *
 * so a DRAW sends the mask alone and only a CLEAR sets the low byte.  That is
 * also why a colour-or-depth clear write-PROTECTS the stencil planes.
 *
 * ONE FACE ONLY.  This is GL 1.3 state: one comparison, one reference, one mask,
 * one op triple.  The hardware has one control register and the vendor has one
 * state tuple, so two-sided stencil is not expressible and must not be faked.
 *
 * See docs/10-fragment-pipeline.md section 10.7.
 */
#define DRM_WILDCAT_FEATURE_STENCIL	(1ULL << 21)
/*
 * ABI 1.35.  GL_TEXTURE_ENV_COLOR, and with it the GL_BLEND texture
 * environment -- CMD_STATE_TEXTURE's existing frame, no new command class.
 *
 * The transport was always there.  Each texture stage is loaded by opcode 0x6d
 * LoadTexStageRegisters, named on a third binary (the Solaris DDX tracer's
 * string table at /solaris9/ddxSUNWjfb.so.1 0x69ffc, decoded by
 * process_cougar@00051930, which is also where the header's shape comes from:
 * unlike the 0x61-0x64 bank loads it masks the register set with 0xffff, so
 * bits [23:16] are the STAGE index -- 0xff broadcast, as the RHEL3 kernel's own
 * 0x6dff0001 teardown uses).  The stage window's four registers are
 *
 *	0  combine equation	2  alpha source/operand control
 *	1  RGB source/operand	3  PACKED ENVIRONMENT COLOUR
 *
 * and this driver has been sending register 3 as a hardcoded zero since the
 * first textured draw.  __C3ValidateTexturing@001037d6 fills it from
 * `__glColorToULONG(pGC->aTextureUnits[unit].aEnvColor)` under dirty bit 0x80
 * and stores it into aC3TextureUnitPackets[unit].dwEnvironmentColorPacked,
 * which its tail copies to words 4 and 9 of the 0x6d pair.
 *
 * __glColorToULONG@00105b14 packs R into bits 7:0, G into 15:8, B into 23:16
 * and A into 31:24, each clamped to [0,1] and rounded as x*255 + 0.5 -- the
 * identical routine the blend and fog colours use, so wc3c_pack_blend_color
 * already produces the wire word.
 *
 * NOT CG_TXTENVBLNDCLR.  0x20b1 exists and is a real texture-environment blend
 * colour, but it belongs to the OTHER pipeline: the single-unit CG path's
 * __CGValidateTexturing@000ffa20 emits {0x63000003, mode, colour} into
 * CG_TXTENV/CG_TXTENVBLNDCLR, while __C3ValidateTexturing -- the two-unit C3
 * path this driver transcribes -- emits no bank-0x63 word at all.  A scan of
 * every 0x63xxxxxx immediate in both RHEL3 binaries finds bank bit 1 set in
 * exactly two places, both of them the CG path (__CGValidateTexturing and
 * WCRendInitializeContext's 0x6301cf9f context init); the kernel module never
 * sets it, and our own transcribed bootstrap's 0x6301fffc deliberately skips
 * bits 0 and 1.
 *
 * GL_BLEND adds four combine triples to the existing vendor matrix, all from
 * __C3ValidateTexturing's env-mode 0xbe2 arm:
 *
 *	ALPHA			the GL_MODULATE alpha arm, unchanged
 *	RGB / LUMINANCE		0x80081000  0x00183221  0x00000081
 *	RGBA / LUM_ALPHA	0x800a1000  0x00183221  0x00000021
 *	INTENSITY		0x810a1000  0x00183221  0x00183221
 *
 * (unit 1 adds 0x200 and 0x4000, the same two source-selector terms as every
 * other arm.)  Nothing else moves: __C3ValidateTexturing's texture-control
 * cascade -- the run of `combine & 0xf / 0x1e0 / 0x1e00 / 0x3c000 / 0x3c0000 /
 * 0x7800000` tests it runs on the finished equation, whose 0/0x20000/0x40000
 * answer becomes dwTextureControl0/1 -- gives every GL_BLEND arm the SAME
 * answer it gives the GL_MODULATE arm of the same base format (0 on unit 0,
 * 0x40000 on unit 1), so no other register changes.
 *
 * See docs/11-textures.md section 11.10.
 */
#define DRM_WILDCAT_FEATURE_TEXENV_COLOR	(1ULL << 22)
/* Runtime bind of the kernel-owned explicit-base offscreen reservation. */
#define DRM_WILDCAT_FEATURE_OFFSCREEN_TARGET	(1ULL << 23)
/*
 * ABI 1.37.  Fog plus exactly one ordinary 2D texture.  No new register or
 * command is transported: this bit says the kernel validator accepts the
 * Pass-R1-closed vertex-output pair 0xbf/0x1b.  FEATURE_FOG is also required;
 * without this bit a client must retain ABI 1.31's untextured-only boundary.
 */
#define DRM_WILDCAT_FEATURE_TEXTURED_FOG	(1ULL << 24)
/*
 * ABI 1.38.  Kernel-constructed 0x31701080 host-image upload into the active
 * 32-bpp scanout.  The source is copied into page-aligned kernel storage and
 * every strip stays below the vendor's 0x17f3c-word command-buffer threshold.
 */
#define DRM_WILDCAT_FEATURE_2D_UPLOAD		(1ULL << 25)
/*
 * ABI 1.39.  Four-sample multisampling for the native display drawable.
 *
 * The fixed multisample store is allocated by the kernel from the high tail of
 * BAR0 and is never named by userspace.  DRM_IOCTL_WILDCAT_MSAA owns the
 * device-global store/resolver lifetime; CMD_STATE_MULTISAMPLE carries only
 * the RHEL3 producer's bounded live GL state.  Exactly four samples, two
 * Cougars, XRGB8888 and no stencil are exposed.  The feature bit describes
 * the proved 1024x768 configuration independently of Xorg's transient firmware
 * console mode; the enable ioctl replans against the live mode and insufficient
 * non-overlapping BAR0 space fails closed.
 */
#define DRM_WILDCAT_FEATURE_MSAA4		(1ULL << 26)
/*
 * ABI 1.40.  Hardware accumulation operations against the accumulation half
 * of the current kernel-owned target.  Userspace names an operation, rectangle
 * and typed scalar data; it never supplies an address or command word.
 */
#define DRM_WILDCAT_FEATURE_ACCUM		(1ULL << 27)
/*
 * ABI 1.41.  Fog plus exactly one 3D or cube-map texture, on top of
 * FEATURE_TEXTURED_FOG's single 2D texture.  No new register or command is
 * transported: this bit says the validator accepts the fog frame beside a
 * texture block whose vertex-mode target field is 0x70000 (3D) or 0x30000
 * (cube).  The vertex output stays 0xbf -- RHEL3 __TC3ValidateFunctions@00139acc
 * selects 0xbf for every textured, fogged, pre-lit state regardless of target,
 * and the two Solaris device libraries encode the same rule
 * (0xbc + 2*textured + (lit||fog); docs/09-geometry-engine.md section 9.10).
 * Two units stay refused
 * with fog: the vendor forces the vertex-mode target to 0x70000 for a
 * depth-tested two-unit fogged draw whose unit-0 texture is single-level with
 * equal min/mag filters (the common case here), and what the firmware makes of
 * a two-unit stream in that mode has not been measured.
 */
#define DRM_WILDCAT_FEATURE_FOG_TEXTURE_TARGETS	(1ULL << 28)
/*
 * ABI 1.42.  User clip planes on the geometry engine: CMD_STATE_CLIPPLANES
 * (state-frame registers 168..191, the vendor's aEyeClipPlanes[6]), clip mode
 * register 32 = 0xe4 with the plane count in register 33, the per-class routine
 * ids in register 41, and execution routine 0x24 for every primitive of a
 * clipped draw -- exactly what __TC3ValidateGeometry/__TC3ValidateFunctions
 * emit for dwClipPlaneEnableMask != 0.  Triangles only, no multisampling, no
 * point/line smoothing in the displaced ids.  Routine 0x24 dots the planes
 * with the RAW VERTEX and ignores the modelview register (measured with
 * glwcclip: identity modelview + object-space planes cut at the
 * exact eye-space column; the real modelview + eye-space planes cut where those
 * numbers read as an object plane), so a client sends object-space planes,
 * MVP^T * clip_plane, whatever else the frame carries.
 */
#define DRM_WILDCAT_FEATURE_USER_CLIP		(1ULL << 29)
/*
 * ABI 1.43.  glPolygonMode GL_LINE / GL_POINT on the geometry engine.  The
 * vendor never leaves Tomcat for it: the five CMD_STATE_VMODES words carry a
 * per-face term (__TC3ValidateFunctions@00139acc: FILL 0x2, LINE 0x800001,
 * POINT 0x800000 in words 1/2, word 3/4 = word 1/2 & ~0x800000, word 5 = word
 * 1 & 0xff7ffffc), differing faces select the culling routine class
 * (__TC3VertexFunctionTable rows 0x20..0x3f equal the cull rows) and send the
 * facing form of the cull-control register even with GL_CULL_FACE off, and
 * the generated edges rasterize with the ordinary Cougar line/point state --
 * so a triangle draw with a LINE face must carry CMD_STATE_PRIM_RASTER's line
 * block and a POINT face the point block plus the Tomcat point state.
 * Triangle lists only (quads and polygons keep the draw module; the vendor's
 * GL_POLYGON routine 0x25 and native quad begin words are not in this ABI),
 * not beside two units, a 3D/cube target, multisampling or user clipping.
 * See docs/09-geometry-engine.md section 9.8.
 */
#define DRM_WILDCAT_FEATURE_POLYGON_MODE	(1ULL << 30)
/*
 * ABI 1.44.  Fixed-function lighting on the geometry engine, the vendor's
 * object-space form: directional lights only, no GL_NORMALIZE, no local
 * viewer, no two-sided lighting, no separate specular, no spot or
 * attenuation (docs/09-geometry-engine.md section 9.11).
 * The stream carries the normal in the packed vertex (IVA bit 0x800, three
 * floats between the colour and the position), the light parameters as a
 * CMD_STATE_LIGHTS load of state-frame registers 192.. (22 words a light:
 * the object-space unit direction, its half vector, exponent 0, raw ambient,
 * cutoff cos -2, raw diffuse, pad, raw specular, attenuation 1/0/0), the
 * model and scene ambient in registers 42..44 / 46..48, the light count in
 * register 27 bits [15:11], the light function 0x81 in register 50, the
 * material as the vendor's current-attribute commands in CMD_STATE_MATERIAL
 * (the 0x51000000 | mask colour-material control, then ambient 0x30005603,
 * diffuse 0x30006604, specular 0x30007603, emission 0x30008603 and
 * shininess 0x30009601 -- ids 7 and 8 are GL_SPECULAR 0x1202 and
 * GL_EMISSION 0x1600, in that order, and the hardware scales id 7 by the
 * light's specular words and (N.H)^shininess and adds id 8), vertex output
 * 0xbd (0xbf textured), packed selector 0x1c (0x1d) and routine 0x12 / 0x13
 * (0x18 / 0x1d with culling).  Triangle lists only, at most one ordinary 2D
 * unit, no fog, multisampling or user clipping in this ABI.
 */
#define DRM_WILDCAT_FEATURE_LIGHTING		(1ULL << 31)
/*
 * ABI 1.45: DRM_IOCTL_WILDCAT_COPY -- the vendor's native in-framebuffer
 * rectangle copy, glCopyPixels' unzoomed untransferred colour arm.  One
 * ICDCopyPixels frame through the ordered engine FIFO: header 0x64080a00 =
 * the READ frame's colour-mode/source-base pair plus the destination base
 * CG_PIXELBUFWRTBASE 0x20d3, render 0x33f01300 with kernel-chosen
 * overlap-safe direction bits, the 2048-anchored float destination and the
 * fixed-point raster position (destination - 0.5) * 4096.
 * See docs/12-buffers-and-presentation.md section 12.8.
 */
#define DRM_WILDCAT_FEATURE_COPYPIXELS		(1ULL << 32)
/*
 * ABI 1.47: SUBMIT_SWAP is fully asynchronous on the double-buffered path.
 * The ioctl queues the fragment flush, an ordered drain-read and the
 * display-select FILL as ring jobs -- the FILL as a held boundary the VRT
 * interrupt starts inside vertical blanking once everything before it has
 * retired -- and returns without draining.  out_sequence therefore publishes
 * when the FILL is issued (the present), not when the ioctl returns: a client
 * that WAITs it blocks until the flip lands, and a client that skips the wait
 * gets the frame's tail time back (~3.2 ms/frame measured on Quake III).
 * The synchronous poll arm (swap_async=0, or no armed VRT) is unchanged.
 */
#define DRM_WILDCAT_FEATURE_ASYNC_SWAP		(1ULL << 33)
/*
 * ABI 1.48: the vendor's COMPLEX lit routine class (0x20), which reads the
 * whole light table -- two to eight lights, positional lights and attenuated
 * lights, exact against GL on glwclight's twolights / positional /
 * attenuated / rotated arms.  The complex form is:
 *
 *  - packed layout 0x7001bc00 (RGB) / 0x7001cc00 (RGBA): STR3 + colour + N3
 *    + XYZ3.  The three texcoord words are what the routine class requires
 *    in the vertex (docs/09-geometry-engine.md section 9.4): all dummies untextured, real (s,t)
 *    plus a dummy r for the one permitted 2D unit.
 *  - routine 0x20 in the vertex headers AND as the execute-table image;
 *    0x22, its culled twin, under face culling -- like the two-unit 0x22
 *    it culls only via registers 38/39's per-face discard codes (0xc6), so
 *    the client emits that pair last beside it.
 *  - the light function word is DERIVED: 0x85 when any light attenuates
 *    (table words 19..21 live, __TC3ValidateLightParameters' dwFlags-bit-2
 *    form), else 0x83 when any light is positional (table w word -1.0,
 *    direction words the negated spot direction), else the 1.44 form 0x81
 *    with light_count > 1.
 *  - register 27 carries bit 0 (the engine's normalize) beside the count:
 *    exact for unit normals (the rsqrt table is exact on powers of two),
 *    and the guard that keeps GL_NORMALIZE beside a positional form from
 *    mis-lighting.
 *  - GL attenuates by the EYE distance: under an isotropic modelview the
 *    client transforms lights into object space and rescales the linear /
 *    quadratic words by s / s^2 (docs/09-geometry-engine.md section 9.12); anisotropic modelviews
 *    stay on the CPU.
 */
#define DRM_WILDCAT_FEATURE_LIGHTING_COMPLEX	(1ULL << 34)
/*
 * ABI 1.49: DRM_IOCTL_WILDCAT_COPY takes signed-12.19 zoom factors
 * (glPixelZoom in hardware, CG_ZOOMX/CG_ZOOMY 0x208a/0x208b).  The vendor's
 * recipe, straight from __CGSetupZoomRegisters@000f870c: the pair loads as
 * {0x00400003, 0x61000c00, x, y} with 1.0 = 0x00080000, the pixel frame's
 * geometry-control word gains bit 0x800, and negative factors set render
 * direction bits 1/2.  This ABI ships POSITIVE zoom only, source and
 * destination rectangles disjoint, the scaled destination in bounds; the
 * frame restores 1.0 after the copy so the operation stays self-contained.
 */
#define DRM_WILDCAT_FEATURE_COPY_ZOOM		(1ULL << 35)
/*
 * ABI 1.50: sphere / normal / reflection texture-coordinate generation on the
 * geometry engine (glTexGen's non-linear modes; the linear modes were already
 * an affine map the HWTL reader keeps native, docs/09-geometry-engine.md section 9.16).
 *
 * The vendor's transports, all from __TC3ValidateTexturing@00138dc4 and
 * __TC3ValidateGeometry@001375b6 (docs/09-geometry-engine.md section 9.16):
 *
 *  - CMD_STATE_TEXCOORD gains a 22-word ONE-UNIT form: {0x1d02f010, identity
 *    16} (unit 0 texture matrix, registers 94..109) then {0x10837004, s t r q}
 *    (function codes, registers 110..113) with each coordinate 0xa8 "take it
 *    from the vertex", 0xab GL_SPHERE_MAP (S and T only -- GL refuses sphere
 *    on R, and Q generation is refused for all three modes), 0xac
 *    GL_NORMAL_MAP or 0xad GL_REFLECTION_MAP.  At least one coordinate must
 *    generate; the plane registers 114..129 are not sent (no linear
 *    coordinate, so the vendor's plane count n is zero).
 *  - register 51 (0x1c019801): 0xa4 for the S,T sphere pair (the vendor's
 *    fast path), 0xa5 otherwise (the general form that consults 110..113).
 *  - the REAL modelview {0x1d022010} (the engine's per-vertex eye position
 *    feeds u = normalize(eye)) and the REAL normal matrix {0x1082a009} in the
 *    vendor word order [IT00 IT01 IT02 IT12 IT10 IT11 IT20 IT21 IT22]
 *    (docs/09-geometry-engine.md section 9.16, two vendors) are required
 *    before a texgen primitive.
 *  - the vertex carries the NORMAL: the ABI 1.48 STR3+colour+N3+XYZ layout,
 *    now accepted UNLIT (generated coordinate words are dummies, pass-through
 *    coordinates are real); vertex-state mask bit 0x80 selects routine 0x20
 *    (0x22 culled, with the register-122 discard pair) and packed-vertex
 *    selector 0x21, exactly the 3D/cube-target values.
 *
 * Triangle lists only, one 2D or cube unit, unlit and unfogged; texgen with
 * lighting, fog, user clipping, multisampling or a non-FILL polygon mode is
 * refused (unmeasured streams).
 */
#define DRM_WILDCAT_FEATURE_TEXGEN		(1ULL << 36)
/*
 * ABI 1.51: quads, quad strips and GL_POLYGON as NATIVE primitives -- the
 * vendor's own begin headers (__TCBeginHeaders@00233a1c, read from the
 * binary):
 *
 *   QUADS       {0x6201736f, (exec & 0x8ffffbfe) | iva | 4n, verts, 0x61c00000}
 *   QUAD_STRIP  {0x61818377, ... | 2n (n >= 2), ...}
 *   POLYGON     {0x62019252, ... | n (n >= 3), ...}
 *
 * exactly the triangle-list framing with a different header word: the engine
 * reads the primitive type from the header, so a LINE/POINT polygon mode
 * draws a quad's four edges with no diagonal and an n-gon's perimeter only.
 * __TC3FillVertexExecAddressTable@001399ba assigns quads and quad strips THE
 * SAME execution word as triangles in every state, and the polygon slot too
 * while both faces are FILL; a non-FILL polygon runs routine 0x25
 * (0x79400401), which this ABI installs as the whole-submission table image
 * exactly like the clip routine 0x24 -- legitimate because such a submission
 * carries only polygon primitives (the client cuts the batch).
 *
 * Held to the glwcpoly-measured class: unlit, untextured or one ordinary 2D
 * unit, no texgen, fog beside the ordinary rules, no multisampling, no user
 * clipping, and the ABI 1.43 polygon-mode requirements (line/point raster
 * state in the stream) apply unchanged.  Batch-split polygons would need the
 * vendor's edge flags (dwFormatMask 0x100); refused instead -- a polygon must
 * fit one primitive packet, and the client keeps bigger ones on the CPU.
 */
#define DRM_WILDCAT_FEATURE_NGON		(1ULL << 37)
/*
 * ABI 1.52: GL_SEPARATE_SPECULAR_COLOR on the engine.
 *
 * The vendor drives it with FOUR words, and the hardware needs all four
 * (tests/wc3dspec; docs/09-geometry-engine.md section 9.14): on the Tomcat side VERTEX MODE bit
 * 0x100000 and CLIP OUTPUT row 0x94 (__TC3ClipOutputFunctionsTable[7], the
 * lit textured smooth row with the specular term), on the Cougar side
 * GEOMETRY MODE bit 0x40000 and the lighting stage's D0 = 0x80000600.  The
 * stage word alone changes nothing (64/64/64); the Tomcat pair alone makes
 * the engine EMIT the specular separately and nobody adds it back (32/32/32,
 * the specular lost); all four give the highlight on top of the texture
 * (255/255/255).  So the kernel takes the four together or none of them,
 * and only in the measured envelope: one 2D unit, lit, FILL faces, smooth,
 * no fog, multisampling, user clip or two-sided lighting.
 *
 * (Lighting beside TEXGEN is still a measured NEGATIVE -- the engine draws
 * black with a stream verified register by register -- and
 * the light-function selector has no unexplored rows: its three writers are
 * enumerated in docs/09-geometry-engine.md section 9.13.)
 */
#define DRM_WILDCAT_FEATURE_SEPARATE_SPECULAR	(1ULL << 38)
/*
 * ABI 1.53: fog with TWO texture units.
 *
 * This was kept closed because the vendor rewrites the vertex-mode
 * target field to 0x70000 for exactly this driver's two-unit state, and that
 * stream was unmeasured.  Measured (tests/wc3dfog twounit): the
 * rewrite changes NOTHING -- target 0x60000|0x20 and 0x70000|0x20 draw
 * identically with the proven 2+2 layout -- and the one thing a fogged
 * two-unit draw needs is register 50 = 0x88, the complex routines' fog
 * function (without it the draw fogs at a constant: the texel untouched).
 * So the stream keeps its known target and stride, and the kernel requires
 * the light function to have been sent and to be 0x88 at the primitive.
 */
#define DRM_WILDCAT_FEATURE_TWO_UNIT_FOG		(1ULL << 39)
/*
 * ABI 1.54.  DRM_WILDCAT_TEX_ALLOC honours `level`: the allocation is carved
 * from texture bank (level & 1) when that bank has room, so a mip chain
 * alternates banks level by level.  That is the vendor's rule
 * (C3TexAllocateBlock@00027094 hands the previous level's address to its
 * free-list search, which PREFERS a block whose masked address differs), and
 * it is what a trilinear fetch needs: the two levels it samples come from two
 * banks.  Measured with every level in one bank: trilinear
 * minification filled at 67 Mpixel/s against 236+ for bilinear.
 */
#define DRM_WILDCAT_FEATURE_TEX_LEVEL_BANK		(1ULL << 40)
/*
 * ABI 1.55: DRM_WILDCAT_DOUBLE_BUFFER_HIDDEN is accepted (see the SUBMIT
 * DOUBLE_BUFFER notes).  Measured before it existed: a windowed
 * glxgears painted its gears twice on the glass, once in its window and once
 * as a ghost at (0,0), on every frame.
 */
#define DRM_WILDCAT_FEATURE_HIDDEN_DRAW		(1ULL << 41)
/*
 * ABI 1.56: an unprivileged render-node file can allocate and CPU-map a
 * bounded, file-owned shmem GEM object, then use DRM PRIME to export/import
 * it.  This bit grants no KMS, dumb-buffer, target-selection or submit access.
 */
#define DRM_WILDCAT_FEATURE_RENDER_GEM		(1ULL << 42)
/*
 * ABI 1.57: render-node files can create logical, file-owned colour targets
 * and bind one at a time to the device's bounded private VRAM reservation.
 * The object carries no userspace-selected address and grants no display/KMS
 * access.  Colour CLEAR is render-safe only while such an object is bound;
 * WAIT and native DRAW remain unavailable to render nodes in this increment.
 */
#define DRM_WILDCAT_FEATURE_RENDER_TARGET	(1ULL << 43)
/*
 * ABI 1.58.  A render-node file may issue DRM_IOCTL_WILDCAT_SUBMIT with
 * DRM_WILDCAT_SUBMIT_DRAW or _FINISH, and may use WAIT and TEXTURE.
 *
 * DRAW is bounded by the same gate CLEAR uses: wc_3d_display_write_allowed()
 * gives a render file no destination but an explicit private target that the
 * same drm_file bound through the ABI 1.57 object interface, and the command
 * validator resolves every sampler address through the caller's own texture
 * allocations.  FINISH has no destination at all -- it drains and publishes a
 * sequence.
 *
 * SWAP, CLEAR and DOUBLE_BUFFER remain refused to a render node, and that is
 * not conservatism: SUBMIT_CLEAR falls through to the 2D engine, which has no
 * ownership gate and would clear the whole screen; DOUBLE_BUFFER changes
 * scanout buffering; SWAP can present.  A render client clears through
 * DRM_IOCTL_WILDCAT_CLEAR, which is gated.
 */
#define DRM_WILDCAT_FEATURE_RENDER_SUBMIT	(1ULL << 44)
/*
 * ABI 1.59.  Two destinations can be live at once.  A render node binds its own
 * target while another file holds the display -- the two live in disjoint
 * memory, the private pbuffer reservation being planned after every display
 * span -- and each operation selects the submitting file's own descriptor
 * before its commands are built.  Until this bit, binding a target was refused
 * outright for as long as any file was double buffered, which is to say for as
 * long as a compositor was running, and a Wayland client could only render in
 * software.
 *
 * DRM_IOCTL_WILDCAT_READBACK follows: a render node may read back the target it
 * bound itself, and only that one.  The shared target is the screen, so it
 * stays refused -- reading it from an unauthenticated client is screen capture.
 */
#define DRM_WILDCAT_FEATURE_RENDER_COEXIST	(1ULL << 45)
/*
 * ABI 1.60.  DRM_IOCTL_WILDCAT_TEXCOPY, and RENDER_TARGET_ATTACH_GEM to name
 * the source across processes.  Composition without a RAM round trip.
 */
#define DRM_WILDCAT_FEATURE_TEXCOPY		(1ULL << 46)
/* ABI 1.61; advertised only while the present_copy experiment is enabled. */
#define DRM_WILDCAT_FEATURE_PRESENT_COPY		(1ULL << 47)
/* ABI 1.62: master-granted direct rendering into the hidden display image. */
#define DRM_WILDCAT_FEATURE_SCANOUT_LEASE		(1ULL << 48)
/* ABI 1.66: DRM_IOCTL_WILDCAT_SNAPSHOT. */
#define DRM_WILDCAT_FEATURE_SNAPSHOT			(1ULL << 49)
/* ABI 1.67: struct drm_wildcat_texture y/rows on TEX_UPLOAD. */
#define DRM_WILDCAT_FEATURE_TEX_ROWS			(1ULL << 50)
/*
 * ABI 1.68: the texture validator accepts the GL_ADD environment triples on
 * either unit -- the GL_MODULATE combine equation for each base format with
 * the ADD operand word 0x00008281 (RGB always; alpha too over INTENSITY).  No
 * new command or register.  See docs/11-textures.md section 11.10.2.
 */
#define DRM_WILDCAT_FEATURE_TEXENV_ADD			(1ULL << 51)
/*
 * ABI 1.69: DRM_IOCTL_WILDCAT_ZS_WRITE.  Advertised only while the kernel can
 * make the image-conversion microcode resident (docs/10-fragment-pipeline.md
 * section 10.5.4).
 */
#define DRM_WILDCAT_FEATURE_ZS_WRITE			(1ULL << 52)
/* ABI 1.70: struct drm_wildcat_texture x/cols/stride on TEX_UPLOAD. */
#define DRM_WILDCAT_FEATURE_TEX_RECT			(1ULL << 53)
/*
 * ABI 1.71: the texture validator accepts the GL_DECAL environment's RGBA
 * triple on either unit -- combine 0x80601000 (unit 1: 0x80641200), RGB
 * operand 0x00183231, alpha operand 0x00000081.  GL_DECAL over RGB is the
 * GL_REPLACE RGB triple, accepted since the start.  No new command or
 * register.  See docs/11-textures.md section 11.10.2.
 */
#define DRM_WILDCAT_FEATURE_TEXENV_DECAL		(1ULL << 54)
/*
 * ABI 1.72: a triangle list may carry packed vertices -- the colour as ONE
 * word, four GL_UNSIGNED_BYTE components in memory order, and the position as
 * xy or xyz -- in the four layouts of wildcat_cougar_regs.h WC_TC_IVA_C_XY,
 * WC_TC_IVA_C_XYZ, WC_TC_IVA_ST_C_XYZ and WC_TC_IVA_ST_C_XY.  Unlit, untextured
 * or one 2D unit.  The vertex-mode state is unchanged: the geometry engine
 * expands the packed colour to what VMODES says the rasterizer gets.  See
 * docs/09-geometry-engine.md section 9.4.6.
 */
#define DRM_WILDCAT_FEATURE_PACKED_VERTEX		(1ULL << 55)
/*
 * ABI 1.74: a LIT primitive may be fogged.  The vendor's light-function table
 * (__TC3LightFunctionsTable, docs/09-geometry-engine.md section 9.13.1) has
 * the same byte in its fog half for every lit selector -- 0x81, 0x83 and 0x85
 * stay what the light table demands -- so a lit fogged frame carries the lit
 * light function, the fog registers 52..55, the vertex-mode fog bit and the
 * modelview (__TC3ValidateGeometry sends the modelview whenever fog is on, in
 * every lighting class).  What fog changes on the lit rows is the vertex-state
 * mask bit 0x04, "texture OR fog": an UNTEXTURED lit fogged draw takes the
 * textured lit routine (0x13, 0x1d culled) and packed selector 0x1d, exactly
 * as an untextured unlit fogged draw takes 0x1b (section 9.3.1).  Measured by
 * tests/probe/glwcfog's lit arms.  Separate specular, two units, a 3D/cube
 * target, user clipping and multisampling stay refused beside lighting.
 */
#define DRM_WILDCAT_FEATURE_LIT_FOG			(1ULL << 56)
/*
 * ABI 1.75: geometry-mode bit 0 (WC_CG_GEOMETRY_MODE_FLAT) may be set in the
 * texture and fragment frames.  It is the vendor's GL_FLAT:
 * __C3ValidateSystem@00102964 ORs it into dwTcGeometryMode when the shade
 * model is GL_FLAT and clears it otherwise, and the frame it sends is the
 * 0x61000001 record both frames carry.  The bit only chooses which corner's
 * colour the Cougar spreads over a primitive; it cannot move a pixel outside
 * the rectangle the rest of the frame already confines it to.  The depth-only
 * frame keeps it closed (no client sends that frame with a shade model).
 * docs/09-geometry-engine.md section 9.10.7.
 */
#define DRM_WILDCAT_FEATURE_FLAT_SHADE			(1ULL << 57)
/*
 * ABI 1.76: a lit primitive may carry up to 32 lights (was 8).  The vendor's
 * light block is `0x10860000 | 22 n` with n rounded up to even, 704 words for
 * 32 lights (__TC3ValidateLightParameters@0013843c), and it composes register
 * 27 as `(glc & 0xfffe07ff) | count << 11` -- a six-bit count field [16:11],
 * so 32 sets bit 16.  The validator takes 1..32 lights and that field.
 * docs/09-geometry-engine.md sections 9.11.1 and 9.11.3.
 */
#define DRM_WILDCAT_FEATURE_LIGHTS_32			(1ULL << 58)
/*
 * ABI 1.77: a lit primitive may carry live texgen codes (sphere, normal or
 * reflection map, one 2D unit), on the complex routine 0x20 / 0x22 with
 * directional lights and the lit packed selector 0x1d.  The light function
 * may be 0x81 or __TC3LightFunctionsTable[4] = 0x82, the eye-space row the
 * vendor's texgen states select (__C3ValidateSystem@00102964 sets
 * dwEnableFlags 0x200000 when a texgen coordinate consumes the normal); 0x82
 * is accepted only beside texgen.  docs/09-geometry-engine.md section 9.16.6.
 */
#define DRM_WILDCAT_FEATURE_LIT_TEXGEN			(1ULL << 59)
/*
 * ABI 1.78: a triangle with a GL_POINT polygon face may run under point
 * smoothing: raster output 0xb5 in both words, clip output word 1 0x9c, the
 * Cougar smooth point mode and the smooth diameter cap, on the cull-class
 * routine 0x1a / 0x1b (__TC3ValidateFunctions@00139acc: vertex-state mask
 * bit 0x40).  docs/09-geometry-engine.md section 9.8.6.
 */
#define DRM_WILDCAT_FEATURE_SMOOTH_POINT_FACE		(1ULL << 60)
/*
 * ABI 1.79: with one 2D unit a triangle list may carry the four-coordinate
 * packed layout (IVA 0x70023400 / 0x70024400, s t r q before the colour) on
 * the ordinary routine 0x10 / 0x1b and selector 0x1b -- the vendor's
 * glTexCoord4 vertex.  The rasterizer divides by q per fragment (GL's
 * projective rule), measured with q varying across a quad.  Unlit, unfogged,
 * no user clipping or multisampling.  docs/08-command-stream.md section 8.10.4.
 */
#define DRM_WILDCAT_FEATURE_PROJECTIVE_TEXCOORD		(1ULL << 61)
/*
 * ABI 1.80: CMD_STATE_TEXCOORD's one-unit form carries the rest of
 * __TC3ValidateTexturing@00138dc4's unit-0 blocks, in its order -- the texture
 * matrix with any values (registers 94..109, row-major), the GL_OBJECT_LINEAR
 * planes {0x10839000 | n, n floats} (registers 114..129, rows S,T,R,Q, n = 4 *
 * (highest linear coordinate + 1)) when a coordinate's code is 0xa9, then the
 * codes, 0xa9 now accepted on any coordinate.  Register 51 is 0xa1 for a live
 * matrix without generation and 0xa2 for an S,T object-linear pair.  Either
 * state is a texgen state to the primitive arm: the complex routine and the
 * normal-carrying layout (the normal words unread).  docs/09-geometry-engine.md
 * section 9.16.
 */
#define DRM_WILDCAT_FEATURE_LINEAR_TEXGEN		(1ULL << 62)

/* Per-file: this primary-node fd was registered by the current X server. */
#define DRM_WILDCAT_FEATURE_X11_CLIENT		(1ULL << 63)
/*
 * ABI 1.81: the second feature word, drm_wildcat_get_info.features2 (the first
 * is full).  Its bits are DRM_WILDCAT_FEATURE2_*.
 *
 * TEXGEN_FOG: an unlit texgen primitive (any ABI 1.50/1.80 code or a live
 * texture matrix) may be fogged.  The complex routine fogs through register
 * 50, so the light function must have been sent, and the usual pin holds it to
 * 0x88; the fog frame's modelview is the transform block's second matrix, the
 * same one texgen's eye vector reads.  docs/09-geometry-engine.md section 9.16.
 */
#define DRM_WILDCAT_FEATURE2_TEXGEN_FOG			(1ULL << 0)
/*
 * ABI 1.82: a texgen primitive (any code or a live texture matrix) may be drawn
 * under 4x multisampling.  Multisampling sets vertex-state mask bit 0x40 beside
 * texgen's 0x80, and __TC3VertexFunctionTable@0022fb60[0xc0..0xff] is 0x21 --
 * the routine and packed-vertex selector a 3D/cube target already takes under
 * multisampling -- so that is the triangle routine, culled or not.
 */
#define DRM_WILDCAT_FEATURE2_TEXGEN_MSAA		(1ULL << 1)
/*
 * ABI 1.83: an unlit texgen primitive (any code or a live texture matrix) may
 * be clipped by user planes: routine 0x24 displacing texgen's own routines --
 * 0x20 for points and lines (the complex bit), 0x20/0x22 for triangles.  Not
 * beside multisampling, which a clip plane is refused beside in any state.
 */
#define DRM_WILDCAT_FEATURE2_TEXGEN_CLIP		(1ULL << 2)
/*
 * ABI 1.84: a filled quad list or quad strip may be lit.  The vendor gives the
 * quad classes the triangles' execution word in every state
 * (__TC3FillVertexExecAddressTable@001399ba), so a lit quad runs the lit row a
 * lit triangle list of the same state runs, on the normal-carrying layout,
 * under the class's own begin header.
 */
#define DRM_WILDCAT_FEATURE2_LIT_NGON			(1ULL << 3)
/*
 * ABI 1.85: a filled quad list or quad strip may carry texgen (any code or a
 * live texture matrix): the triangles' complex routine 0x20 / 0x22 and the
 * normal-carrying layout under the class's own begin header.
 */
#define DRM_WILDCAT_FEATURE2_TEXGEN_NGON		(1ULL << 4)
/*
 * ABI 1.86: a filled quad list or quad strip may sample a 3D or cube target:
 * the triangles' STR routine 0x20 / 0x22 and the STR layout under the class's
 * own begin header.
 */
#define DRM_WILDCAT_FEATURE2_TARGET_NGON		(1ULL << 5)
/*
 * ABI 1.87: a filled quad list or quad strip may be drawn under 4x
 * multisampling: the msaa routine a triangle list of the same state runs
 * (the quad slots take the triangles' word, __TC3FillVertexExecAddressTable
 * @001399ba), under the class's own begin header.
 */
#define DRM_WILDCAT_FEATURE2_MSAA_NGON			(1ULL << 6)
/*
 * ABI 1.88: a filled quad list or quad strip may be clipped by user planes:
 * routine 0x24 under the class's own begin header, displacing the quads' id
 * through register 41 -- the triangles' id, as the vendor fills it.
 */
#define DRM_WILDCAT_FEATURE2_CLIP_NGON			(1ULL << 7)
/*
 * ABI 1.89: a quad list, quad strip or polygon may take different polygon
 * modes on its two faces.  Quads and quad strips keep the triangles' word
 * (the two-sided cull-class routine); the polygon runs routine 0x25
 * whenever either face is not FILL, as the vendor's polygon slot does.
 */
#define DRM_WILDCAT_FEATURE2_NGON_FACES			(1ULL << 8)
/*
 * ABI 1.90: a filled quad list or quad strip may carry two texture units: the
 * per-attribute stream (DRM_WILDCAT_CMD_PRIM_QUADS_ATTR / _QUAD_STRIP_ATTR)
 * under the class's own begin header.  __TCDrawArraysGeneric@0016e992 takes
 * the header from __TCBeginHeaders[mode] and every position word from
 * aSegmentIds[mode + 0xc], which for quads is the triangles' word.
 */
#define DRM_WILDCAT_FEATURE2_TWO_UNIT_NGON		(1ULL << 9)
/*
 * ABI 1.91: texture-coordinate generation on either unit of a two-unit
 * draw.  The 44-word two-unit CMD_STATE_TEXCOORD block may carry each
 * unit's codes and, for GL_OBJECT_LINEAR, its plane block (unit 1:
 * 0x1084b000 | n, registers 150..165), in __TC3ValidateTexturing's order;
 * register 51 stays 0xa6.  The per-attribute vertex then opens with the
 * normal command {0x30001003, nx, ny, nz}, as __TCDrawArraysGeneric emits
 * it.  Unlit, unfogged, no user clipping or multisampling, identity
 * texture matrices.
 */
#define DRM_WILDCAT_FEATURE2_TWO_UNIT_TEXGEN		(1ULL << 10)
/*
 * ABI 1.92: DRM_WILDCAT_TEX_FORMAT_RGB5_A1 .. _I8 in TEX_ALLOC, UPLOAD and
 * READBACK, and the matching textureMemoryFormat in a CMD_STATE_TEXTURE
 * configuration word.  See struct drm_wildcat_texture.
 */
#define DRM_WILDCAT_FEATURE2_TEXEL_FORMATS		(1ULL << 11)
/*
 * ABI 1.93: a CMD_STATE_TEXTURE unit may carry the stage words of the vendor's
 * GL_COMBINE arm (__C3ValidateTexturing@001037d6, envMode 0x8570): every
 * ARB_texture_env_combine and _dot3 function, source and operand, scales 1, 2
 * and 4.  docs/11-textures.md section 11.10.7.
 */
#define DRM_WILDCAT_FEATURE2_TEXENV_COMBINE		(1ULL << 12)
/*
 * ABI 1.94: a two-unit CMD_STATE_TEXTURE entry may name a mip chain on either
 * unit or both -- unit 1's sampler group follows unit 0's last address and
 * carries its own header, top level, LOD clamp and one address per level, as
 * the vendor's per-unit texture frames do (C3FillTextureFrame@00026220).
 * docs/11-textures.md section 11.11.5.
 */
#define DRM_WILDCAT_FEATURE2_TWO_UNIT_MIPMAP		(1ULL << 13)
/*
 * ABI 1.95: a 3D CMD_STATE_TEXTURE unit may name a mip chain, each level a 3D
 * allocation half its predecessor in all three extents, floored at one --
 * the vendor's own completeness rule (__CGValidateTexture@001005f8).
 * docs/11-textures.md section 11.8.2.
 */
#define DRM_WILDCAT_FEATURE2_MIPMAP_3D			(1ULL << 14)
/*
 * ABI 1.96: a CMD_STATE_TEXTURE unit's target-mode word may carry the LOD bias
 * in bits [23:15], a signed S4.4 (GL_TEXTURE_LOD_BIAS_EXT clamped to
 * +-15.9375 and truncated toward zero, __CG3ComputeLODBias@000f7082).
 * docs/11-textures.md section 11.8.5.
 */
#define DRM_WILDCAT_FEATURE2_LOD_BIAS			(1ULL << 15)
/*
 * ABI 1.97: DRM_WILDCAT_TEXCOPY_FROM_TARGET -- copy a rectangle of the
 * caller's own current target into one of its textures (glCopyTexSubImage on
 * the engine).  See struct drm_wildcat_texcopy.
 */
#define DRM_WILDCAT_FEATURE2_TEXCOPY_TARGET		(1ULL << 16)
/* ABI 1.104: 8x native-window MSAA, bounded by the live BAR0 planner. */
#define DRM_WILDCAT_FEATURE2_MSAA8			(1ULL << 17)
/* ABI 1.105: 16x native-window MSAA, bounded by the live BAR0 planner. */
#define DRM_WILDCAT_FEATURE2_MSAA16			(1ULL << 18)
/* ABI 1.106: 4x native-window MSAA with an RGBA8 destination. */
#define DRM_WILDCAT_FEATURE2_MSAA_ALPHA		(1ULL << 19)
/*
 * ABI 1.108: DRM_WILDCAT_CMD_PRIM_TRIANGLE_STRIP and _TRIANGLE_FAN on the
 * packed vertex layouts: filled faces, unlit, no texgen, user clipping or
 * multisampling, untextured or one 2D unit.  The routine is the one a
 * triangle list of the same state runs.
 */
#define DRM_WILDCAT_FEATURE2_TRI_STRIP_FAN		(1ULL << 20)
/*
 * ABI 1.109: DRM_WILDCAT_CMD_PRIM_LINE_STRIP and _LINE_LOOP on the float
 * vertex layouts, under the routine an independent line list of the same
 * state runs: unlit, no texgen, user clipping or multisampling, untextured
 * or one unit.
 */
#define DRM_WILDCAT_FEATURE2_LINE_STRIP_LOOP		(1ULL << 21)
/*
 * ABI 1.110: DRM_WILDCAT_CMD_PRIM_POLYGON_EDGE, a non-FILL GL_POLYGON on
 * routine 0x25 whose vertices each carry an edge flag: untextured, unlit,
 * unfogged, no texgen, user clipping or multisampling.  It is what lets a
 * client honour glEdgeFlag and split a polygon longer than one packet.
 */
#define DRM_WILDCAT_FEATURE2_POLYGON_EDGE		(1ULL << 22)
/*
 * ABI 1.111: DRM_IOCTL_WILDCAT_TARGET never changes the display buffering of
 * the file that holds it.  The exclusive double-buffer owner and a
 * hidden-image (DOUBLE_BUFFER HIDDEN) holder may bind an OFFSCREEN target
 * without first giving up their buffering, and the DISPLAY bind that ends the
 * excursion returns them to the image they were drawing into: the displayed
 * image, the drawn image and the record of which image was drawn since the
 * last swap all survive.  Unbinding one's own offscreen target never resets
 * the buffering of anybody.  A swap presents an image only when something
 * was drawn into that image since it became the drawn one.
 * docs/12-buffers-and-presentation.md section 12.3.8.
 */
#define DRM_WILDCAT_FEATURE2_KEEP_BUFFERING		(1ULL << 23)
/*
 * ABI 1.112: DRM_WILDCAT_TARGET_DISPLAY_IMAGE and DRM_WILDCAT_READBACK_BACK.
 * The exclusive double-buffer owner's two window buffers are the two IMAGEs:
 * GL_BACK is the drawn image and GL_FRONT the displayed one, so a front draw
 * shows at once and a front read returns what is on the glass.
 * docs/12-buffers-and-presentation.md section 12.3.9.
 */
#define DRM_WILDCAT_FEATURE2_FRONT_IMAGE		(1ULL << 24)
/* Two independent KMS heads, one Cougar each. 2D scanout only: all private
 * ioctls except GET_INFO, GEM_CREATE and GEM_MMAP_OFFSET return EOPNOTSUPP.
 * KMS dumb buffers, PRIME, damage, per-head colour and cursor remain usable.
 * Vblank events are software paced, not synchronized to the raster.
 */
#define DRM_WILDCAT_FEATURE2_DUAL_HEAD		(1ULL << 25)
/*
 * ABI 1.26 carries no new feature bit: it FIXES the two above.
 *
 * The vertex-mode validator learned bit 0x20 (unit 1 bound) in 1.24 but the
 * expected-mode composition behind wc_cmd_require_vertex_mode did not, so any
 * two-unit stream containing depth or fragment state armed an expectation that
 * no VMODES packet could satisfy and the whole submission was refused.  The
 * probe streams that proved 1.24 and 1.25 carry no fragment state, which is why
 * the hardware results stand and why nothing noticed until a real GL client
 * emitted the first one.
 *
 * So the two feature bits mean "usable" only from 1.26 up; a client that wants
 * two units through anything resembling GL must check the minor as well.
 *
 * ABI 1.27 carries no new feature bit either: it widens the per-attribute
 * primitive's accepted position word to the CULLING execution routine.
 *
 * 1.25 and 1.26 pinned the routine field to 0x20, the non-culling two-unit
 * routine, because that is what a capture contained.  The vendor selects it from
 * __TC3VertexFunctionTable[vertex-state mask] and culling is mask bit 8, so the
 * culling two-unit routine is [0x8c] = 0x22 -- and the per-attribute producer
 * takes the word from the same table every other producer does (the chain is
 * cited above wc3c_emit_triangles_attr_exec in wildcat_3d_client.h).  Without
 * this, a GL client had to keep every two-unit draw with GL_CULL_FACE enabled off
 * the hardware path entirely.
 *
 * A client that wants to emit routine 0x22 must therefore require minor >= 27;
 * against 1.26 the submission is refused, not silently drawn uncalled.
 *
 * ABI 1.29 carries no new feature bit: TEX_UPLOAD's size ceiling moves from the
 * driver's 2 MiB DMA bounce buffer to what the sampler can actually describe,
 * 2048 x 2048 x 4 bytes, and get_info.max_texture_bytes reports it.  A map that
 * does not fit one bounce is streamed as several PassThrough segments, which is
 * the vendor's own split (C3RestoreMap@0002699f, quoted in
 * wc3d_build_texture_upload); the header and address are sent once and further
 * segments carry only an envelope word and more texels.  TEX_READBACK keeps the
 * bounce-sized ceiling until ABI 1.98.  C3SaveMap@000266db emits a single
 * whole-map command; 1.98 receives it through chained device-to-host DMA
 * descriptors, up to the sampler's 2048x2048 RGBA8 size.
 *
 * A client needs no new check: it already sizes its uploads from
 * max_texture_bytes.  On an older kernel it simply sees the smaller number.
 */

/*
 * Read-only device/firmware discovery.  flags and pad0 must be zero.
 * A general command-buffer submit ioctl is deliberately not part of ABI 1.0
 * (FEATURE_SUBMIT stays clear); max_command_bytes is 0 because the 2D ABI below
 * accepts no client-supplied command words — only whitelisted op + rectangle.
 */
struct drm_wildcat_get_info {
	__u32 size;
	__u32 flags;
	__u32 abi_major;
	__u32 abi_minor;

	__u32 pci_device_id;
	__u32 pci_subsystem_vendor;
	__u32 pci_subsystem_device;
	__u32 num_cougars;

	__u32 firmware_mode;
	__u32 firmware_version;
	__u32 resident_group_a;
	__u32 resident_group_b;

	__u32 max_command_bytes;
	/*
	 * Largest TEX_UPLOAD texel payload, in bytes.  TEX_READBACK shares this
	 * limit from ABI 1.98; before that it was bounce-sized.  Userspace must
	 * check the ABI minor too.  Zero from a pre-1.13
	 * kernel, where the effective limit was 1 MiB minus 0x300.
	 */
	__u32 max_texture_bytes;
	__u64 features;
	__u64 vram_bytes;
	/*
	 * ABI 1.15: bytes of the card's separate texture address space this
	 * driver will hand out through DRM_WILDCAT_TEX_ALLOC.
	 *
	 * NOT the size of texture memory.  The board strap says how much each
	 * Cougar has (16/32/64/128/256 MB, decoded exactly as the vendor DDX
	 * does), and in the mirrored allocation mode this driver uses, the two
	 * Cougars hold the SAME texels at the SAME address -- so an XVR-1200's
	 * specified 256 MB is 2 x 128 MB and the addressable space is 128 MB.
	 * Both 64 MB banks are usable: address bit 31 selects bank 1 and the
	 * remaining bits are a bank-local dword offset, as proved by Solaris jfb's
	 * texture allocation/free producer-consumer chain.  tex_upper_half=0 can
	 * still restrict the pool to bank 0 as a recovery option.
	 *
	 * Zero when texturing is unavailable, or from a pre-1.15 kernel, where
	 * exactly one texture could be live at address 0.
	 */
	__u64 tex_pool_bytes;
	/*
	 * ABI 1.81: DRM_WILDCAT_FEATURE2_* bits.  `size` may also be the 1.80
	 * size, offsetof(struct drm_wildcat_get_info, features2): the kernel
	 * then answers without this word, so a client built before it keeps
	 * working, and a newer client can retry with that size against an
	 * older kernel (which refuses any size but its own).
	 */
	__u64 features2;
};

#define DRM_WILDCAT_GET_INFO	0x00
#define DRM_IOCTL_WILDCAT_GET_INFO \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_WILDCAT_GET_INFO, \
		 struct drm_wildcat_get_info)

/*
 * Render-node-safe system-memory buffer allocation (ABI 1.56).
 *
 * The object is ordinary shmem GEM, owned by the calling drm_file and usable
 * with the DRM PRIME handle/fd ioctls.  It does not identify a Wildcat VRAM or
 * tiled render target and cannot be submitted to the hardware.  `size` is
 * rounded up to a page and returned as the actual size.  flags and handle must
 * be zero on entry.  Allocation is capped so a malformed client cannot create
 * an unbounded single object; 64 MiB covers several 4K XR24 client buffers.
 */
#define DRM_WILDCAT_RENDER_GEM_MAX_BYTES	(64ULL * 1024ULL * 1024ULL)

struct drm_wildcat_gem_create {
	__u64 size;		/* in: requested bytes; out: page-aligned bytes */
	__u32 flags;		/* must be 0 */
	__u32 handle;		/* out: file-owned GEM handle; must be 0 on entry */
};

#define DRM_WILDCAT_GEM_CREATE	0x0d
#define DRM_IOCTL_WILDCAT_GEM_CREATE \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_WILDCAT_GEM_CREATE, \
		 struct drm_wildcat_gem_create)

struct drm_wildcat_gem_mmap_offset {
	__u32 handle;		/* file-owned GEM handle */
	__u32 flags;		/* must be 0 */
	__u64 offset;		/* out: fake offset for mmap; must be 0 on entry */
};

#define DRM_WILDCAT_GEM_MMAP_OFFSET	0x0e
#define DRM_IOCTL_WILDCAT_GEM_MMAP_OFFSET \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_WILDCAT_GEM_MMAP_OFFSET, \
		 struct drm_wildcat_gem_mmap_offset)

/*
 * ABI 1.57 render-target object lifetime.
 *
 * CREATE takes width/height and returns a non-zero opaque cookie.  BIND,
 * UNBIND and DESTROY take only that cookie.  The cookie is scoped to its
 * drm_file: another file receives EACCES, and a destroyed cookie receives
 * ENOENT.  DESTROY of the bound object returns EBUSY.  File close unbinds and
 * destroys all of that file's objects. On ABI 1.118 a render-node BIND with
 * DRM_WILDCAT_RENDER_TARGET_SHARED lets other render files using the same
 * flag bind concurrently. On ABI 1.119 a primary-node file registered by the
 * X master (DRM_WILDCAT_FEATURE_X11_CLIENT) may pass the flag too and takes
 * part in the same allocator. Its depth and stencil are then its own, unless
 * the X master has suspended it: a suspended file keeps the colour-only rule. Its userspace must re-emit any persistent engine
 * state a different context may have changed. An unflagged BIND keeps the
 * original exclusive render-node behavior. New backing starts cleared and
 * BIND returns ENOSPC when the extent cannot fit. UNBIND releases the backing
 * and leaves the cookie valid.
 */
#define DRM_WILDCAT_RENDER_TARGET_CREATE	1
#define DRM_WILDCAT_RENDER_TARGET_BIND		2
#define DRM_WILDCAT_RENDER_TARGET_UNBIND	3
#define DRM_WILDCAT_RENDER_TARGET_DESTROY	4
/*
 * ABI 1.60.  Name this target by a GEM object, so that a process holding the
 * object's PRIME fd can ask for DRM_IOCTL_WILDCAT_TEXCOPY out of it.  The
 * object's own pages are untouched and stay meaningless: what is shared is a
 * reference, not the pixels, because the pixels never leave VRAM.
 */
#define DRM_WILDCAT_RENDER_TARGET_ATTACH_GEM	5
#define DRM_WILDCAT_RENDER_TARGET_SHARED	(1u << 0)

struct drm_wildcat_render_target {
	__u32 size;		/* = sizeof(struct drm_wildcat_render_target) */
	__u32 op;		/* DRM_WILDCAT_RENDER_TARGET_* */
	__u32 flags;		/* RENDER_TARGET_SHARED on BIND from a render node or X11 client, else 0 */
	__u32 cookie;		/* out for CREATE; in for other operations */
	__u32 width;		/* CREATE only */
	__u32 height;		/* CREATE only */
	__u32 gem_handle;	/* ATTACH_GEM only; 0 detaches */
	/*
	 * ATTACH_GEM: out, non-zero only while a scanout lease makes the
	 * producer's completed frame independently persistent.  The producer may
	 * then omit its CPU-readable staging copy.  A merely attempted TEXCOPY is
	 * not enough: without a lease the one private target can already contain
	 * the next frame when the consumer gets around to sampling this object.
	 */
	__u32 copies;		/* ATTACH_GEM: out; must be 0 on entry */
	__u32 reserved[2];	/* must be 0 */
};

#define DRM_WILDCAT_RENDER_TARGET	0x0f
#define DRM_IOCTL_WILDCAT_RENDER_TARGET \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_WILDCAT_RENDER_TARGET, \
		 struct drm_wildcat_render_target)

/*
 * ABI 1.60.  Copy another process's render target into one of THIS file's
 * textures, with the engine (the vendor's ICDCopyTexels shape).
 *
 * This is the accelerated composition transport.  ABI 1.64 accepts the live
 * private target only between the producer's SUBMIT_FRAME and its next write
 * or attachment change.  If the consumer loses that race it gets EBUSY and
 * must sample the CPU-readable buffer staged at SUBMIT_FRAME instead.  A
 * scanout-lease frame (including the retained first fallback image) is already
 * independently persistent and remains copyable through its lease object.
 *
 * A texture wider than the engine_copy_max_width parameter (default 2048) is
 * E2BIG (docs/11-textures.md section 11.14.6).  It is returned only once the
 * source is known to be a render target, so the consumer treats it like
 * EBUSY: the staged buffer is the frame.
 *
 * `src_gem_handle` is a handle in the CALLER's table, naming a GEM object the
 * producer attached its target to; possession of it is the grant, exactly as
 * for a dma-buf.  `dst_address` must be a texture this file allocated -- a file
 * can only ever sample its own -- so the copy always lands in the consumer's
 * own allocation and never exposes one client's texture to another.
 */
/*
 * ABI 1.97, DRM_WILDCAT_TEXCOPY_FROM_TARGET: the source is the caller's own
 * current target -- the one its DRAWs go to -- and src_gem_handle must be 0.
 * It runs behind everything the caller queued.  src_y is the TOP-ORIGIN row
 * of the rectangle's top edge, and texture row dst_y + k receives source row
 * src_y + height - 1 - k, i.e. the rectangle lands bottom row first, as
 * glCopyTexSubImage wants it.  A render node may copy only an explicit target
 * it bound itself.
 */
#define DRM_WILDCAT_TEXCOPY_FROM_TARGET		(1u << 0)

struct drm_wildcat_texcopy {
	__u32 size;		/* = sizeof(struct drm_wildcat_texcopy) */
	__u32 flags;		/* 0, or DRM_WILDCAT_TEXCOPY_FROM_TARGET */
	__u32 src_gem_handle;	/* names the producer's render target */
	__u32 dst_address;	/* a texture allocation owned by this file */
	__u32 tex_width;	/* the destination texture's dimensions */
	__u32 tex_height;
	__u32 src_x, src_y;	/* rectangle in the source target */
	__u32 dst_x, dst_y;	/* its destination texel */
	__u32 width, height;
	__u32 reserved[4];	/* must be 0 */
};

#define DRM_WILDCAT_TEXCOPY	0x10
#define DRM_IOCTL_WILDCAT_TEXCOPY \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_WILDCAT_TEXCOPY, \
		 struct drm_wildcat_texcopy)

/*
 * ABI 1.61. Master-only, opt-in full-frame engine copy from an imported
 * render-target GEM handle into the current hidden display image. This does
 * NOT swap: the double-buffer owner uses the ordinary SWAP afterwards.
 *
 * The handle must name the currently bound target (not just the same owner),
 * and both its dimensions and the display must exactly equal width/height.
 * There are no user-supplied addresses, image selectors, scaling or offsets.
 * Completion is synchronous; success consumes the source before returning.
 * It returns ENODATA without engine work when the named live target has not
 * established its completed-frame token yet (EAGAIN before ABI 1.73).  The
 * caller may retain the current scanout and retry; a stale object is reported
 * separately as ESTALE.
 */
struct drm_wildcat_present_copy {
	__u32 size;
	__u32 flags;		/* must be 0 */
	__u32 src_gem_handle;
	__u32 width;
	__u32 height;
	__u32 reserved[3];	/* must be 0 */
};

#define DRM_WILDCAT_PRESENT_COPY	0x11
#define DRM_IOCTL_WILDCAT_PRESENT_COPY \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_WILDCAT_PRESENT_COPY, \
		 struct drm_wildcat_present_copy)

/*
 * ABI 1.62.  An exclusive, master-owned lease which lets one render-node
 * producer draw directly into the hidden physical display image.
 *
 * ACQUIRE follows one successful PRESENT_COPY + SWAP bootstrap.  Possession
 * of src_gem_handle is the grant to the target named by that object; the
 * kernel additionally requires that target to be the sole bound render-node
 * target, that the caller own the display double buffer, and that its extent
 * exactly match the live XRGB8888 mode.  The kernel clears the hidden image
 * before exposing it, so the producer cannot read pixels left by the desktop.
 *
 * FINISH turns the producer's current image into a ready frame.  PRESENT only
 * accepts the object belonging to that ready frame, selects it at vblank, and
 * returns the ordinary swap sequence; before the producer's FRAME it returns
 * ENODATA (EAGAIN before ABI 1.73), and for a newer frame than the object
 * named, ESTALE.  Further producer drawing is held until
 * PRESENT consumes the ready frame; once it does, commands for the next frame
 * are ordered behind the held display-select packet and cannot overwrite the
 * scanned image.
 *
 * REVOKE is idempotent.  When src_gem_handle is non-zero and names a ready
 * frame, that frame is selected before the lease is dropped.  The selected
 * image remains associated with the object long enough for TEXCOPY to move it
 * into the compositor's texture during the first fallback frame.  A zero
 * handle retains the last presented image.  Modeset, file close and DRM-master
 * loss revoke automatically.
 */
#define DRM_WILDCAT_SCANOUT_LEASE_ACQUIRE	1
#define DRM_WILDCAT_SCANOUT_LEASE_PRESENT	2
#define DRM_WILDCAT_SCANOUT_LEASE_REVOKE	3

/* Fixed value of DRM_FORMAT_XRGB8888 without adding a drm_fourcc dependency. */
#define DRM_WILDCAT_FORMAT_XRGB8888		0x34325258u

struct drm_wildcat_scanout_lease {
	__u32 size;
	__u32 op;		/* DRM_WILDCAT_SCANOUT_LEASE_* */
	__u32 flags;		/* must be 0 */
	__u32 src_gem_handle;	/* ACQUIRE/PRESENT; optional for REVOKE */
	__u32 width;		/* ACQUIRE/PRESENT; 0 for REVOKE */
	__u32 height;
	__u32 format;		/* DRM_WILDCAT_FORMAT_XRGB8888, or 0 for REVOKE */
	__u32 reserved;		/* must be 0 */
	__u64 out_sequence;	/* PRESENT/REVOKE; must be 0 on entry */
};

#define DRM_WILDCAT_SCANOUT_LEASE	0x12
#define DRM_IOCTL_WILDCAT_SCANOUT_LEASE \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_WILDCAT_SCANOUT_LEASE, \
		 struct drm_wildcat_scanout_lease)

/*
 * ABI 1.66.  A texture that holds a window-system buffer's pixels.
 *
 * A file may sample only textures it allocated, so a compositor cannot use a
 * client's.  A snapshot is the exception, granted the dma-buf way: whoever
 * holds a handle to the buffer may sample the texture attached to it.
 *
 *   ATTACH  the caller's own 2D texture `tex_address` becomes the snapshot of
 *           the caller's GEM object `gem_handle`, replacing any previous one.
 *   BIND    `gem_handle` names an object in the caller's table; the caller is
 *           granted sampling of its snapshot and receives `tex_address`,
 *           `width` and `height`.  ENOENT when the object has no snapshot,
 *           ENODATA while the snapshot holds no frame (below), ENOSPC when it
 *           already has DRM_WILDCAT_SNAPSHOT_MAX_GRANTS files.  (Not EAGAIN:
 *           libdrm's drmIoctl() retries that for ever.)
 *   COPY    the caller's bound render target is copied, by the engine, into the
 *           snapshot of the caller's `gem_handle`: rows and columns from the
 *           origin up to the smaller of the two extents, in the orientation
 *           TEXCOPY produces.  Synchronous: complete when the ioctl returns.
 *           Returns in `grants` how many other files may sample the snapshot.
 *           ENOENT without a snapshot, EACCES when the caller does not own it,
 *           EBUSY when the caller's target is not the bound one, E2BIG when
 *           the snapshot is wider than the TEXCOPY limit above.  Neither
 *           sets nor consumes the FRAME token.
 *   INVALIDATE  the owner declares that its snapshot of `gem_handle` does not
 *           hold the buffer's current frame.
 *
 * A snapshot HOLDS A FRAME only after its owner filled it for this buffer: a
 * successful COPY, or a TEX_UPLOAD after the ATTACH.  ATTACH to a new buffer,
 * INVALIDATE and a failed COPY all clear that, and BIND refuses until it is
 * true again -- so a consumer is never handed a texture whose content is not the
 * buffer's.  Its fallback is whatever it did before snapshots.
 *
 * A grant ends with the granted file, or when the snapshot is freed or
 * attached elsewhere.  The owner decides what the texture contains.
 *
 * A snapshot lives as long as its owner keeps it OR the buffer is alive.  When
 * the owner frees it or closes while any file still holds the buffer, it stays:
 * granted files go on sampling the last frame and BIND still finds it, but
 * nobody can upload to, copy into or free it; it is freed with the buffer.
 */
#define DRM_WILDCAT_SNAPSHOT_ATTACH	1
#define DRM_WILDCAT_SNAPSHOT_BIND	2
#define DRM_WILDCAT_SNAPSHOT_COPY	3
#define DRM_WILDCAT_SNAPSHOT_INVALIDATE	4
/* ABI 1.114, same request size. COPY_DAMAGE: width/height are the drawable
 * extent; tex_address is the expected previous serial (0 forces a full copy),
 * reserved[] is one top-origin x,y,width,height box, already coalesced/clipped.
 * A mismatched serial, source generation or extent takes a full-copy fallback.
 * Success returns the new serial in tex_address, the previous serial in flags,
 * and the actual copied box. Empty damage is allowed only with valid lineage.
 * BIND_DAMAGE grants exactly as BIND, additionally returning current serial in
 * flags, previous serial in grants and the last copied box in reserved[].
 * Consumers must fall back to full composition unless their preserved pixels
 * are at that previous serial (or already at the current serial).
 * All other operations retain their ABI 1.66 zero-field requirements. */
#define DRM_WILDCAT_SNAPSHOT_COPY_DAMAGE 5
#define DRM_WILDCAT_SNAPSHOT_BIND_DAMAGE 6
#define DRM_WILDCAT_SNAPSHOT_MAX_GRANTS	4

struct drm_wildcat_snapshot {
	__u32 size;		/* = sizeof(struct drm_wildcat_snapshot) */
	__u32 op;		/* DRM_WILDCAT_SNAPSHOT_* */
	__u32 flags;		/* must be 0 */
	__u32 gem_handle;	/* in: the buffer, in the caller's table */
	__u32 tex_address;	/* ATTACH: in; BIND: out; COPY: 0 */
	__u32 width;		/* BIND: out -- the texture's extent */
	__u32 height;		/* BIND: out */
	__u32 grants;		/* COPY: out (0 on entry) */
	__u32 reserved[4];	/* must be 0 */
};

#define DRM_WILDCAT_SNAPSHOT	0x13
#define DRM_IOCTL_WILDCAT_SNAPSHOT \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_WILDCAT_SNAPSHOT, \
		 struct drm_wildcat_snapshot)

/*
 * ABI 1.107. REGISTER/GRANT/REVOKE are current-master-only. REGISTER names
 * an open primary-node fd in the server's own fd table before DRI3 hands it
 * to the client, and returns a non-reused cookie. GRANT authorizes that file
 * to request exclusive double buffering; it does not enable buffering.
 * REVOKE stops an existing exclusive owner synchronously. The X server must
 * retain the displayed frame in its shadow before revoking, and revoke before
 * drawing an overlapping X window. QUERY reports only the calling file.
 * Master loss/close and client close revoke permission. No process id, raw
 * kernel pointer, framebuffer address or foreign-process fd is accepted.
 */
#define DRM_WILDCAT_X11_REGISTER	1
#define DRM_WILDCAT_X11_GRANT	2
#define DRM_WILDCAT_X11_REVOKE	3
#define DRM_WILDCAT_X11_QUERY	4
#define DRM_WILDCAT_X11_SUSPEND	5
#define DRM_WILDCAT_X11_RESUME	6
#define DRM_WILDCAT_X11_REGISTERED	(1u << 0)
#define DRM_WILDCAT_X11_GRANTED	(1u << 1)
#define DRM_WILDCAT_X11_EXCLUSIVE	(1u << 2)
#define DRM_WILDCAT_X11_SUSPENDED	(1u << 3)

struct drm_wildcat_x11 {
	__u32 size;
	__u32 op;
	__u32 client_fd;	/* REGISTER only, in the server's fd table */
	__u32 cookie;		/* REGISTER: out; master operations: in */
	__u32 flags;		/* QUERY: out; zero on entry */
	__u32 gem_handle;	/* master QUERY: owner of this snapshot */
	__u32 mode_serial;	/* QUERY: out; zero on entry (ABI 1.120) */
	__u32 reserved;
};

#define DRM_WILDCAT_X11	0x17
#define DRM_IOCTL_WILDCAT_X11 \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_WILDCAT_X11, struct drm_wildcat_x11)

/* DRAW only, current master only: draw to IMAGE0 while X clients use IMAGE1.
 * Refused during exclusive ownership, native MSAA or a primary private target.
 * The ordinary typed stream and texture-grant validation still apply. */
#define DRM_WILDCAT_SUBMIT_X11_FRONT	(1u << 0)

/*
 * Hardware 2D acceleration on the active scanout (Cougar 2D engine).
 *
 * Exposes exactly two whitelisted, kernel-constructed primitives — a solid
 * colour FILL and an overlap-safe screen->screen COPY — that draw directly into
 * the currently scanned-out framebuffer (the 32bpp IMAGE plane). The op targets
 * that live scanout surface; `handle` must be the file-owned GEM handle of the
 * framebuffer currently bound to the CRTC (the kernel verifies this), so a
 * caller can only drive the engine over a buffer it owns and is displaying.
 *
 * The kernel owns all MMIO, routing, serialization (shared with scanout DMA),
 * drain and timeout: it NEVER accepts raw FIFO words, pointers or physical
 * addresses. All rectangles are validated against the live mode and rejected on
 * any overflow/out-of-bounds. DRM_MASTER only; no render node (DRIVER_RENDER off)
 * and FEATURE_SUBMIT stays reserved. Truecolor scanout only.
 *
 * FILL:  fills the (dst_x,dst_y,w,h) rect with `color` (canonical XRGB8888
 *        0x00RRGGBB; the kernel converts to the hardware pixel order).
 *        src_x/src_y must be 0.
 * COPY:  copies the (src_x,src_y,w,h) rect to (dst_x,dst_y); overlap-safe (the
 *        kernel picks the scan direction). `color` must be 0.
 * All coordinates are in pixels; every field not used by the op must be 0.
 */
#define DRM_WILDCAT_2D_FILL	1
#define DRM_WILDCAT_2D_COPY	2

struct drm_wildcat_2d {
	__u32 op;		/* DRM_WILDCAT_2D_FILL | DRM_WILDCAT_2D_COPY */
	__u32 handle;		/* GEM handle of the active scanout framebuffer */
	__u32 flags;		/* must be 0 */
	__u32 color;		/* FILL: XRGB8888; COPY: must be 0 */
	__u32 dst_x;
	__u32 dst_y;
	__u32 w;
	__u32 h;
	__u32 src_x;		/* COPY source; FILL: must be 0 */
	__u32 src_y;
	__u32 pad;		/* must be 0 */
};

#define DRM_WILDCAT_2D		0x01
#define DRM_IOCTL_WILDCAT_2D \
	DRM_IOW(DRM_COMMAND_BASE + DRM_WILDCAT_2D, struct drm_wildcat_2d)

/*
 * Typed host-to-scanout image upload (ABI 1.38).
 *
 * This is deliberately separate from struct drm_wildcat_2d: adding a pointer
 * to that fixed 44-byte request would change its ioctl number.  The destination
 * is subject to the same ownership rule as FILL/COPY: `handle` must name the
 * file-owned framebuffer currently bound to the active primary plane.
 *
 * `pixels` points to native-endian XRGB8888 rows.  `src_pitch` may include
 * padding but must cover at least w*4 bytes.  The kernel copies all requested
 * rows into page-aligned private storage before it submits anything, converts
 * them to the Wildcat red-low wire order, splits only at whole-row boundaries,
 * and constructs every FIFO word.  Return 0 means the final 2D primitive has
 * retired; userspace may immediately reuse or free the source.  No raw command,
 * MMIO address or target address crosses this ABI.  flags and pad must be 0.
 */
struct drm_wildcat_2d_upload {
	__u32 handle;		/* GEM handle of the active scanout framebuffer */
	__u32 flags;		/* must be 0 */
	__u32 dst_x;
	__u32 dst_y;
	__u32 w;
	__u32 h;
	__u32 src_pitch;	/* bytes between source rows; >= w * 4 */
	__u32 pad;		/* must be 0 */
	__u64 pixels;		/* userspace pointer to native XRGB8888 */
};

#define DRM_WILDCAT_2D_UPLOAD	0x09
#define DRM_IOCTL_WILDCAT_2D_UPLOAD \
	DRM_IOW(DRM_COMMAND_BASE + DRM_WILDCAT_2D_UPLOAD, \
		struct drm_wildcat_2d_upload)

/*
 * Native 3D command submission (ABI 1.2, DRM_WILDCAT_FEATURE_SUBMIT).
 *
 * A narrow, evidence-backed extension of the 2D "kernel owns everything
 * dangerous" model for the native Wildcat Gallium driver's first vertical
 * slice: an untextured, flat-shaded RGB triangle into a kernel-owned tiled
 * pbuffer, plus a solid clear of the live scanout.  Presentation/copy-out of
 * that private pbuffer is deliberately not claimed by ABI 1.2.
 *
 *  - DRAW submits typed ordinary geometry/state/primitive words and the exact
 *    7-word flush trailer from client memory (`commands`).  The kernel copies
 *    them in, validates the copy, and prepends its trusted first-use context,
 *    clip, color-mode and tiled-target frames in coherent DMA memory. Client
 *    RC-select, BDU, SYSTEM and target words are rejected. No physical
 *    addresses, firmware locations or arbitrary FIFO words cross the boundary.
 *    (Through 1.27 the words arrived in a file-owned GEM object instead; the
 *    handle proved ownership of a buffer, which was never a property the
 *    contents depended on.  See struct drm_wildcat_submit.)
 *  - CLEAR fills the whole current draw image with `clear_color` (canonical
 *    XRGB8888).  A single-buffer target uses the whitelisted 2D solid fill; a
 *    double-buffer target uses the vendor fragment-clear packet so the hidden
 *    physical IMAGE buffer, not the displayed front buffer, is changed.
 *  - SWAP presents the frame.  A double-buffered display target drains
 *    fragments, selects the completed physical IMAGE buffer through the
 *    vendor control-plane packet, and routes the next DRAW into the newly
 *    hidden image.  A single-buffered display target needs only the same
 *    render-finished drain.  For the private pbuffer target SWAP queues no
 *    packet and presents nothing; it only snapshots the latest sequence so
 *    WAIT can order prior work.
 *  - FINISH (ABI 1.3) drains the fragment pipeline and publishes a
 *    render-finished sequence for all work submitted so far.  It emits the
 *    vendor's one-pixel broadcast flush request followed by one ordered
 *    device-to-host read: the engine can only return that word after the
 *    preceding fragment work has drained (Solaris ogl_ifb_flush_cache_sync
 *    trailer-then-dependent-read shape; command side jfb_flush_one_screen).
 *    This is a fragment-pipeline drain, NOT a promise that display scanout has
 *    shown the result.
 *
 * The kernel DMA-submits the stream to the command FIFO through the same
 * serialized ring/lock as scanout and 2D. DRAW must end in the exact shared
 * seven-word Solaris/RHEL flush trailer. `out_sequence` is an IRQ-first,
 * monotonic source-consumed fence: for DRAW, WAIT completes after hardware has
 * consumed the terminal DMA control block and the coherent source slot is
 * reusable; CLEAR publishes after its synchronous kernel-built 2D operation;
 * SWAP returns the latest prior point.  Display-target SWAP drains fragment
 * resolution before changing the control planes; it is still not a promise
 * that a later display scanout has shown the new buffer.
 *
 * SUBMIT is open to an authenticated primary file and to a render-node file;
 * a render node may issue only DRAW, FINISH and FRAME, into a target it bound
 * itself (docs/12-buffers-and-presentation.md section 12.12.1).  Requires the
 * geometry firmware (ucode=2) resident.
 *
 * All records are fixed-width, explicitly padded, __u64 8-aligned and
 * byte-identical on i386 and sparc64 (no compat translation). flags/reserved
 * fields and every field not used by `op` must be zero.
 */
#define DRM_WILDCAT_SUBMIT_DRAW		1
#define DRM_WILDCAT_SUBMIT_CLEAR	2
#define DRM_WILDCAT_SUBMIT_SWAP		3
#define DRM_WILDCAT_SUBMIT_FINISH	4	/* ABI 1.3: fragment-pipeline drain */
#define DRM_WILDCAT_SUBMIT_FRAME	6	/* ABI 1.63: render-node end of frame */
/*
 * ABI 1.14: ask for double buffering, per client, at runtime.
 *
 * It used to be the double_buffer module parameter, read once at modeset, so
 * the choice was global -- and the two users want opposite things.  A
 * fullscreen GL client needs it (single-buffered, you watch each frame being
 * drawn into the live scanout), while the 2D/EXA path and the FBO probes need
 * it off, because they address IMAGE0 directly and double buffering makes the
 * live image alternate.
 *
 * `flags` carries DRM_WILDCAT_DOUBLE_BUFFER_ENABLE.  The request is owned by
 * the calling file: a second client asking gets -EBUSY, and the mode reverts
 * to the module-parameter default when the owner closes the device, so a
 * crashed game cannot leave the display double-buffered under the 2D path.
 * Meaningful only for a display target under the geometry microcode.
 */
#define DRM_WILDCAT_SUBMIT_DOUBLE_BUFFER 5
#define DRM_WILDCAT_DOUBLE_BUFFER_ENABLE (1u << 0)
/*
 * ABI 1.55: ENABLE | HIDDEN -- draw into the hidden image, never present.
 *
 * A WINDOWED GL client has no image of its own: the kernel binds the live
 * scanout as the one render target, so its draws land on a band at the top
 * left of whatever image is being drawn into, and the window itself is
 * painted by X from the client's buffer (freshened from that band by the
 * driver's readback).  Single-buffered, the band is on the DISPLAYED image:
 * every windowed GL app shows a ghost copy of its frame in the corner of the
 * desktop.  HIDDEN puts the band on the other image instead: the device goes
 * double-buffered with IMAGE0 displayed and IMAGE1 drawn, the readback follows
 * the draw image as it already does, and X's 2D writes keep going to IMAGE0.
 *
 * Unlike the fullscreen request it takes no ownership of the display: any
 * number of files may hold it (up to a small fixed table), it never suppresses
 * the 2D scanout path, and a SWAP from such a file is only the render-finished
 * boundary -- the display image is never changed by it.  A file may move
 * between the two forms (a window resized to the screen and back); the kernel
 * selects IMAGE0 for display before any hidden drawing starts.  Released by a
 * plain disable (flags 0) or on close; the device reverts to single buffering
 * when neither an owner nor a hidden file remains.
 */
#define DRM_WILDCAT_DOUBLE_BUFFER_HIDDEN (1u << 1)
/*
 * ABI 1.119, returned in `flags` by a successful ENABLE | HIDDEN request: some
 * other file already held the hidden image when this one joined, so the band
 * at the top-left of IMAGE1 is not this file's alone.  Two files drawing there
 * overwrite each other's colour, depth and stencil between swaps.  A registered
 * X11 client that sees it binds an independent target with RENDER_TARGET BIND
 * (SHARED) and draws there instead.  Membership, and everything else about the
 * request, is as before. The first holder never sees the bit.
 */
#define DRM_WILDCAT_DOUBLE_BUFFER_CONTENDED (1u << 2)

/* Typed command-entry classes: the validation descriptor for each contiguous
 * word range of a DRAW command stream. The kernel checks the range's leading
 * opcode against the class and rejects anything else. */
#define DRM_WILDCAT_CMD_STATE_TRANSFORM	1	/* 0x1d000010 + 16 words */
#define DRM_WILDCAT_CMD_STATE_VIEWPORT	2	/* 7-word viewport + 12-word Solaris companion */
#define DRM_WILDCAT_CMD_STATE_CLIPCULL	3	/* 0x1c01xxxx family */
#define DRM_WILDCAT_CMD_STATE_RASTER	4	/* 0x1c40/0x1c41/0x1c81xxxx family */
#define DRM_WILDCAT_CMD_PRIM_TRIANGLES	5	/* begin framing + vertices + 0x61c00000 end */
#define DRM_WILDCAT_CMD_FLUSH_TRAILER	6	/* 0x400006 7-word PassThrough trailer */
/* ABI 1.2 keeps 7/9/10 reserved so old bring-up clients fail closed. */
#define DRM_WILDCAT_CMD_SYSTEM_BLOCK	7	/* reserved: always rejected */
#define DRM_WILDCAT_CMD_STATE_VMODES	8	/* 0x1080xxxx family (vertex modes/state frame) */
#define DRM_WILDCAT_CMD_RC_SELECT	9	/* reserved: always rejected */
#define DRM_WILDCAT_CMD_BDU_LOAD	10	/* reserved: always rejected */
#define DRM_WILDCAT_CMD_STATE_DEPTH	11	/* framed depth control + geometry-mode enable */
#define DRM_WILDCAT_CMD_STATE_FRAGMENT	12	/* depth/alpha/blend plus optional RGBA mask/mode */
#define DRM_WILDCAT_CMD_STATE_TEXTURE	13	/* ABI 1.8: sampler bind / unbind (ABI 1.24: both units) */
#define DRM_WILDCAT_CMD_STATE_POLYOFFSET 14	/* ABI 1.10: Cougar polygon offset registers */
#define DRM_WILDCAT_CMD_STATE_PRIM_RASTER 15	/* ABI 1.19: complete framed point/line state */
#define DRM_WILDCAT_CMD_PRIM_POINTS	16	/* ABI 1.18: native point list */
#define DRM_WILDCAT_CMD_PRIM_LINES	17	/* ABI 1.18: native independent line list */
/*
 * ABI 1.24: the per-unit texture matrix and texgen function selectors.
 *
 * __TC3ValidateTexturing@00138dc4 sets local_30 = 0x80000000 the moment
 * dwTextureControl1 & 0x300 is non-zero, and that flag makes BOTH units'
 * matrix and texgen blocks unconditional -- so a two-unit stream always carries
 *
 *   {0x1d02f010, 16 floats}  registers 94..109   unit 0 texture matrix
 *   {0x10837004, 0xa8 x 4}   registers 110..113  unit 0, no texgen
 *   {0x1d041010, 16 floats}  registers 130..145  unit 1 texture matrix
 *   {0x10849004, 0xa8 x 4}   registers 146..149  unit 1, no texgen
 *
 * 44 words, one entry.  A single-unit stream still omits them: a hardware
 * bisect proved they are not required under dwTexCoordFunction 0xa0
 * (docs/11-textures.md section 11.13).  0xa6 is a
 * different microcode selector and no bisect covers it, so the two-unit stream
 * follows the vendor rather than the bisect.
 *
 * Only the identity matrix and the no-texgen selector are accepted: the
 * hardware meaning of 0xa9..0xad is not established, and glMatrixMode(GL_TEXTURE)
 * is not implemented anywhere above this.
 *
 * ABI 1.50 adds a 22-word ONE-UNIT form for texture-coordinate generation:
 * {0x1d02f010, identity 16} + {0x10837004, s t r q function codes} -- see
 * DRM_WILDCAT_FEATURE_TEXGEN below for the accepted codes.  The two-unit
 * 44-word form is unchanged (still 0xa8 everywhere).
 */
#define DRM_WILDCAT_CMD_STATE_TEXCOORD	18
/*
 * ABI 1.25: a triangle list built from PER-ATTRIBUTE commands instead of packed
 * vertices -- the only way to carry two texture coordinate sets.
 *
 * The packed interleaved vertex has exactly one texcoord field, and its
 * four-component code is one PROJECTIVE (s,t,r,q): hardware-measured, one
 * half-texture transition across a quad at q=1 and three at q=0.5, with unit 1
 * receiving no per-vertex coordinate at all
 * (docs/11-textures.md section 11.11).  The
 * vendor's own two-unit producer __TCDrawArraysGeneric@0016e992 therefore emits
 * one command per attribute per vertex, and this class transcribes it:
 *
 *   0x6201433a                          begin GL_TRIANGLES, one word
 *   per vertex, in the vendor's order:
 *     0x30002002  s0 t0                 unit 0 coordinate
 *     0x3000f002  s1 t1                 unit 1 coordinate
 *     0x30004003  r g b                 colour, or 0x30004004 + r g b a
 *     0x78000401  x y z                 position, vertex count 1 in bit 0
 *   0x61c00000                          end
 *
 * The attribute field is bits [15:12] of the 0x3 class: 0x2 is coordinate set 0
 * and 0xf is set 1 (__TCTexCoordCmds@00233c40, confirmed against the two literal
 * stores in __TCMultiTexCoord2f@0021b174/0021b17c), 0x4 is colour
 * (__TCVertexCmds@00233c2c indexed by component count).  The position word is
 * (exec & 0x8ffffbfe) | 0x70000401 | 1, which for two units' execution routine
 * 0x20 is exactly the execution address itself.
 *
 * 14 words per vertex, or 15 with vertex alpha, against the 9 a packed
 * single-texture vertex costs -- but half as many vertices, draws and state
 * blocks, which is the point.
 */
#define DRM_WILDCAT_CMD_PRIM_TRIANGLES_ATTR	19
/*
 * ABI 1.32: the modelview matrix on its own, {0x1d022010, 16 floats}.
 *
 * __TC3ValidateModelView@0013a628 emits the combined MVP as
 * {0x1d000010, 16 floats} -- CMD_STATE_TRANSFORM above -- and then, if and only
 * if (pGC->enableState).bFogEnabled, a SECOND matrix taken from
 * pGC->pModelViewMatrix rather than from the product.  Nothing else in that
 * function is conditional on fog.
 *
 * So the geometry engine derives the fog coordinate in EYE space and needs the
 * modelview separately to get there.  A stream that carries fog without this
 * matrix gets a fog coordinate computed from a transformed z: it fogs, and it
 * fogs wrong (docs/09-geometry-engine.md section 9.13).
 *
 * The requirement is enforced at PRIMITIVE time rather than here, because the
 * matrix comes FIRST in the vendor's frame order and STATE_FRAGMENT -- the entry
 * that arms fog -- has not been seen yet when this one is validated.  It is
 * one-directional: a fogged primitive must have a matrix, but a matrix with no
 * fog is only stale state that nothing reads, and a submission mixing fogged and
 * unfogged draws produces exactly that.
 */
#define DRM_WILDCAT_CMD_STATE_MODELVIEW	20	/* 0x1d022010 + 16 words */
/*
 * ABI 1.33: the polygon stipple -- the Cougar polygon raster-mode register and
 * the 32-word mask, in one PassThrough-bracketed frame.
 *
 * The producer is __C3ValidateRasterizationRegisters@001032c4: it composes
 * register 7 from the polygon state and emits {0x61000080, mode}, then, when
 * the stipple is live, {0x67000000, 32 words}.  Both records travel inside the
 * dynamically sized envelope __C3ValidateSystem builds, which is why this class
 * is framed like CMD_STATE_POLYOFFSET rather than being a bare pair.
 *
 * mode's stipple field is 0x400ffc00: bit 30 enables the unit, bits [14:10] are
 * the X index mask and bits [19:15] the Y index mask, both `size - 1`.  That
 * split is read off the DDX, which drives the SAME register for X's 8x8
 * monochrome pattern fill and writes 0x40039c00 -- masks of 7 and 7
 * (wcSetPolygonStippling@00017fc3) -- while GL writes 31 and 31.  The DDX also
 * pins bits [4:0] / [9:5] as the X / Y pattern phase
 * (WCSubsequentMono8x8PatternFillRect@0001612a ORs `paty << 5 | patx`); GL
 * leaves both zero and so does this class.
 *
 * The geometry side needs the same word: __TC3ValidateRasterization@00138ccf
 * emits {0x1c41c002, 0, dwPolygonRasterMode} whenever the derived
 * "stipple live" flag changes, and that record travels as an ordinary
 * CMD_STATE_RASTER entry.
 *
 * 43 words with a mask, 10 without (the disable form, which must be sent on the
 * live -> dead transition because register 7 persists across submissions).
 */
#define DRM_WILDCAT_CMD_STATE_POLYSTIPPLE	21
/*
 * ABI 1.39: exact 43-word __C3ValidateRasterizationRegisters multisample
 * frame: PassThrough setup, CG_MSCTRL, 32 dither words and close.  The kernel
 * accepts only the closed four-sample/no-stencil control-word family and
 * validates its live enable against the primitive selector/output functions.
 */
#define DRM_WILDCAT_CMD_STATE_MULTISAMPLE	22
/*
 * ABI 1.42: {0x10854018, 24 floats} -- six user clip planes into state-frame
 * registers 168..191.  Free-valued floats; the clip mode/count/packed-id
 * registers that make them live travel in the CLIPCULL class and are pinned
 * at primitive time.
 */
#define DRM_WILDCAT_CMD_STATE_CLIPPLANES	23
/*
 * ABI 1.44.  {0x10860000 | n, n words}: n = 22 * lights, rounded up to an
 * even multiple of 22 with the padding light all zero, 1..8 lights.  Per
 * light the fixed words are pinned (w = 0, exponent 0, cutoff cos -2.0, pad
 * 0, attenuation 1/0/0); the direction, half vector and colours are free.
 */
#define DRM_WILDCAT_CMD_STATE_LIGHTS		24
/*
 * ABI 1.44.  Exactly 21 words: {0x51000000 | mask, 0} (mask a vendor-
 * producible colour-material selection: ambient 0x01, diffuse 0x04, both
 * 0x05, specular 0x10, emission 0x40, << 1 for the back face), then the
 * five current-attribute material commands for both faces, in the vendor's
 * id order: 0x30005603 rgb (ambient), 0x30006604 rgba (diffuse), 0x30007603
 * rgb (specular -- GL_SPECULAR is 0x1202), 0x30008603 rgb (emission --
 * GL_EMISSION is 0x1600), 0x30009601 f (shininess).
 */
#define DRM_WILDCAT_CMD_STATE_MATERIAL		25
/*
 * ABI 1.44.  {0x1082a009, 9 floats}: the normal matrix, state-frame registers
 * 84..92 (__TC3ValidateGeometry's inverse-transpose 3x3, transposed).  The
 * vendor's frame image DMA-loads it (identity by default) for every lit or
 * texgen frame; a lit draw sends it explicitly here.
 */
#define DRM_WILDCAT_CMD_STATE_NORMALMATRIX	26
/*
 * ABI 1.44.  The Cougar lighting stage: __C3ValidateSystem@00102964 emits
 * {0x6d02000f, dwTcStateWordD0, D4, D8, DC} inside its PassThrough frame on
 * its lighting-enabled arm and never otherwise, so a driver that never lit
 * left the stage unconfigured -- every lit routine then read as white.
 * Exactly 13 words: the PassThrough envelope with the live routing word,
 * the five-word block (D0 = 0x600, or 0x80000600 for separate specular
 * under texturing; D4 = 0x8281; D8 = 0x81; DC = 0), and the close.
 */
#define DRM_WILDCAT_CMD_STATE_LIGHTSTAGE	27
/*
 * ABI 1.51.  The three n-gon primitive classes -- triangle-list framing with
 * the vendor's own begin header per class; see DRM_WILDCAT_FEATURE_NGON.
 */
#define DRM_WILDCAT_CMD_PRIM_QUADS		28
#define DRM_WILDCAT_CMD_PRIM_QUAD_STRIP		29
#define DRM_WILDCAT_CMD_PRIM_POLYGON		30
/*
 * ABI 1.90.  The per-attribute stream of DRM_WILDCAT_CMD_PRIM_TRIANGLES_ATTR
 * under the quads' and the quad strip's begin headers (0x6201736f,
 * 0x61818377): the same four commands a vertex, a multiple of four vertices
 * (at most 508) or an even count of at least four (at most 510).  Filled
 * faces, no user clipping or multisampling; see
 * DRM_WILDCAT_FEATURE2_TWO_UNIT_NGON.
 */
#define DRM_WILDCAT_CMD_PRIM_QUADS_ATTR		31
#define DRM_WILDCAT_CMD_PRIM_QUAD_STRIP_ATTR	32
/*
 * ABI 1.108.  Triangle strips and fans under the vendor's own begin headers
 * (__TCBeginHeaders@00233a1c entries 5 and 6: 0x61815342, 0x61816252),
 * framed exactly like a triangle list: at least three and at most 511
 * vertices.  __TC3FillVertexExecAddressTable@001399ba gives strips and fans
 * the triangles' execution word in every state.  Held to the envelope the
 * hardware step measured; see DRM_WILDCAT_FEATURE2_TRI_STRIP_FAN.
 */
#define DRM_WILDCAT_CMD_PRIM_TRIANGLE_STRIP	33
#define DRM_WILDCAT_CMD_PRIM_TRIANGLE_FAN	34
/*
 * ABI 1.109.  Line strips and line loops under the vendor's own begin headers
 * (__TCBeginHeaders@00233a1c entries 3 and 2: 0x62813321, 0x62812321),
 * framed like a line list: at least two and at most 511 vertices.
 * __TC3FillVertexExecAddressTable@001399ba stores the lines' execution word
 * into all three slots, so the routine is the one GL_LINES takes.  A loop
 * longer than one packet is the client's to send as strips:
 * __glim_DrawArrays@000a1422 sends every batch of a split loop as a strip and
 * appends the first vertex to the last.  See DRM_WILDCAT_FEATURE2_LINE_STRIP_LOOP.
 */
#define DRM_WILDCAT_CMD_PRIM_LINE_STRIP		35
#define DRM_WILDCAT_CMD_PRIM_LINE_LOOP		36
/*
 * ABI 1.110.  A non-FILL GL_POLYGON as a per-attribute stream with an edge
 * flag in every vertex, transcribed from the vendor's per-attribute producer
 * __TCDrawArraysGeneric@0016e992 (edge flag, then colour, then position):
 *
 *   0x62019252                      begin GL_POLYGON
 *     per vertex:
 *       0x30003001  flag            edge flag, 0 or 1
 *       0x30004003  r g b           colour, or 0x30004004 + r g b a
 *       0x79400401  x y z           position on routine 0x25
 *   0x61c00000                      end
 *   0x30003001  1                   the engine's current edge flag back to 1
 *
 * 3..511 vertices, all of one colour width.  The edge flag is current-attribute
 * state that outlives the primitive (__TCSetCurrentInVertex@001b8fbc sends it
 * between primitives), so the entry must hand it back as GL's default.  GL's
 * rule is that the flag of vertex i governs the edge from vertex i to the next
 * (tests/probe/wc3dedge.c measures the engine against it).  A polygon
 * longer than one packet is the client's to split the way
 * __glim_DrawArrays@000a1422 does: each later packet repeats the first vertex,
 * and the repeated vertex and every packet's closing vertex carry flag 0.
 * See DRM_WILDCAT_FEATURE2_POLYGON_EDGE.
 */
#define DRM_WILDCAT_CMD_PRIM_POLYGON_EDGE	37

/*
 * Typed entries one DRAW may carry.
 *
 * ABI 1.23 raised this from 64.  It is a validation budget, not a hardware
 * limit: the entries only describe how the command stream is tiled, and the
 * handler copies them into a kmalloc_array sized by num_entries, so the cost of
 * a larger ceiling is paid only by a client that actually uses it (1024 entries
 * = 16 KiB).  64 allowed exactly ONE state block plus its primitives per
 * submission, which forced a client to issue one SUBMIT plus one WAIT per GL
 * draw -- measured at 308 ioctls per Quake III frame, ~21% of the frame.  With
 * this ceiling the binding constraint becomes max_command_bytes, which is what
 * it should be.
 *
 * A client must not assume the larger budget: check abi_minor >= 23 first.
 * The kernel accepts, and has always accepted, any count up to this value.
 */
#define DRM_WILDCAT_SUBMIT_MAX_ENTRIES	1024

struct drm_wildcat_cmd_entry {
	__u32 type;		/* DRM_WILDCAT_CMD_* */
	__u32 offset_words;	/* word offset within the command stream */
	__u32 words;		/* word count of this entry */
	__u32 flags;		/* must be 0 */
};

/*
 * A DRAW's command stream crosses as a plain user pointer, like everything else
 * in this ioctl.
 *
 * The kernel copies `command_words` words from `commands`, validates the COPY,
 * and hands that copy to wc_3d_submit(), which wraps it with a kernel-built
 * prefix in a DMA ring slot -- so the engine reads the kernel's ring and never
 * the client's memory.  Nothing needs the words to live in a GEM object, and
 * they used to: the stream was passed as a BO handle plus an offset and read
 * through drm_gem_vmap.  On sparc64 that was a second virtual address for the
 * same physical pages, a different D-cache colour, and it intermittently
 * returned a word the client never wrote there:
 *
 *   DRAW rejected: entry 0/27 type 1 ... hdr 0x3f782b46
 *
 * where the header should be 0x1d000010 and 0x3f782b46 was a vertex float from
 * an earlier submission -- 4 refusals in 40 runs of piglit
 * copypixels-draw-sync.  Reading the client's own address instead is coherent by
 * construction, because it is the very alias whose stores we are trying to
 * observe.  (Flushing was the other option and both forms of it are dead ends:
 * flush_dcache_page() defers on a folio whose mapping is not mapping_mapped(),
 * which a GEM shmem folio's never is, so it did nothing at all; and
 * __flush_dcache_range() works but costs a stxa plus membar #Sync per 32-byte
 * line, which timed every GL client out at Quake III submission rates.)
 *
 * This is not a weaker trust boundary than the BO was.  copy_from_user() bounds-
 * checks the address, the validator checks the copy, and the engine executes
 * that same copy, so a thread rewriting the buffer after validation cannot
 * change what the hardware runs.  The BO handle never conferred more than that:
 * it proved the client owned *a* buffer, which is not a property the stream's
 * contents depend on.
 */
struct drm_wildcat_submit {
	__u32 size;		/* = sizeof(struct drm_wildcat_submit) */
	__u32 flags;		/* DOUBLE_BUFFER: DRM_WILDCAT_DOUBLE_BUFFER_*; else 0 */
	__u32 op;		/* DRM_WILDCAT_SUBMIT_* */
	__u32 command_words;	/* DRAW: 32-bit word count, <= max_command_bytes/4; else 0 */
	__u32 num_entries;	/* DRAW: <= DRM_WILDCAT_SUBMIT_MAX_ENTRIES; else 0 */
	__u32 clear_color;	/* CLEAR: canonical XRGB8888; else 0 */
	__u64 commands;		/* DRAW: user ptr to command_words LE words, 4-aligned; else 0 */
	__u64 entries;		/* DRAW: user ptr to drm_wildcat_cmd_entry[num_entries]; else 0 */
	__u64 out_sequence;	/* out: monotonic source-consumed sequence */
};

/*
 * WAIT flags.  By default WAIT completes at the source-consumed point.  With
 * DRM_WILDCAT_WAIT_RENDER it instead completes only once a FINISH has published
 * the render-finished point at or past `sequence`; it never submits work itself,
 * so a client that wants the stronger boundary issues FINISH and waits on the
 * sequence FINISH returned.
 */
#define DRM_WILDCAT_WAIT_RENDER		(1u << 0)

struct drm_wildcat_wait {
	__u32 size;		/* = sizeof(struct drm_wildcat_wait) */
	__u32 flags;		/* 0 or DRM_WILDCAT_WAIT_RENDER */
	__u64 sequence;		/* source-consumed point from out_sequence */
	__u64 timeout_ns;	/* bounded wait; 0 = poll once */
};

#define DRM_WILDCAT_SUBMIT	0x02
#define DRM_IOCTL_WILDCAT_SUBMIT \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_WILDCAT_SUBMIT, struct drm_wildcat_submit)

#define DRM_WILDCAT_WAIT	0x03
#define DRM_IOCTL_WILDCAT_WAIT \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_WILDCAT_WAIT, struct drm_wildcat_wait)

/*
 * ABI 1.36: bind either the display target or a bounded view of the one
 * kernel-owned offscreen reservation.  No address, handle or command word
 * crosses this interface: OFFSCREEN chooses width/height, the kernel derives
 * pitch and the proved non-zero DRAW/READ base from its reserved VRAM range.
 *
 * Target selection is file-owned.  Closing the owner or binding DISPLAY
 * returns it to the display target.  Before ABI 1.111 a client had to disable
 * double buffering before selecting OFFSCREEN, and the bind reset the display
 * to single buffering; since then the exclusive owner and a hidden-image
 * holder keep their buffering across the excursion (FEATURE2_KEEP_BUFFERING).
 *
 * ABI 1.112 DISPLAY_IMAGE (width, height 0): which display image this file's
 * draws, clears, copies and plain readbacks go to while it is the exclusive
 * double-buffer owner -- the displayed one with DRM_WILDCAT_TARGET_FRONT
 * (GL_FRONT), otherwise the drawn one (GL_BACK, the default).  It changes no
 * binding and no buffering, and it is applied by the file's next operation.
 * Any other file draws into the drawn image whatever it asked: a single
 * buffered display has one image, and a hidden-image window's front is X's.
 */
#define DRM_WILDCAT_TARGET_DISPLAY	0
#define DRM_WILDCAT_TARGET_OFFSCREEN	1
#define DRM_WILDCAT_TARGET_DISPLAY_IMAGE	2

#define DRM_WILDCAT_TARGET_FRONT	(1u << 0)	/* DISPLAY_IMAGE */

struct drm_wildcat_target {
	__u32 size;		/* = sizeof(struct drm_wildcat_target) */
	__u32 op;		/* DRM_WILDCAT_TARGET_* */
	__u32 flags;		/* DISPLAY_IMAGE: 0 or TARGET_FRONT; else 0 */
	__u32 width;		/* OFFSCREEN: 1..current display width; DISPLAY: 0 */
	__u32 height;		/* OFFSCREEN: 1..current display height; DISPLAY: 0 */
	__u32 reserved[3];	/* must be 0 */
};

#define DRM_WILDCAT_TARGET	0x08
#define DRM_IOCTL_WILDCAT_TARGET \
	DRM_IOW(DRM_COMMAND_BASE + DRM_WILDCAT_TARGET, struct drm_wildcat_target)

/*
 * Own or release the native-window four-sample store/resolver (ABI 1.39).
 * samples is 4 to enable and 0 to disable.  All other fields are fixed-zero;
 * the kernel derives every address and restores all saved routing on release
 * or file close.
 */
#define DRM_WILDCAT_MSAA_SAMPLES_NONE	0
#define DRM_WILDCAT_MSAA_SAMPLES_4	4
#define DRM_WILDCAT_MSAA_SAMPLES_8	8
#define DRM_WILDCAT_MSAA_SAMPLES_16	16

struct drm_wildcat_msaa {
	__u32 size;		/* = sizeof(struct drm_wildcat_msaa) */
	__u32 samples;		/* DRM_WILDCAT_MSAA_SAMPLES_* */
	__u32 flags;		/* must be 0 */
	__u32 reserved;		/* must be 0 */
};

#define DRM_WILDCAT_MSAA	0x0a
#define DRM_IOCTL_WILDCAT_MSAA \
	DRM_IOW(DRM_COMMAND_BASE + DRM_WILDCAT_MSAA, struct drm_wildcat_msaa)

/*
 * Typed hardware accumulation-buffer operation (ABI 1.40).
 *
 * The kernel derives the accumulation, DRAW and READ pitch/base words from the
 * selected target.  x/y are bottom-origin target coordinates and the rectangle
 * must fit wholly inside it.  `factor_bits` is one already-translated IEEE-754
 * binary32 operand: value*0.50194544 for LOAD/ACCUM, value*1.9922483 for
 * RETURN, value for MULT and value*127.99609 for ADD.  It is zero for CLEAR.
 * These are pixel values, not command words, and arbitrary finite/NaN payloads
 * cannot alter routing or addressing.
 *
 * CLEAR carries four signed-16 words produced by round(clamp(c,-1,1)*32767).
 * Other operations require those fields to be zero.  RETURN alone carries the
 * canonical AARRGGBB byte write mask.  ALPHA_BUFFER selects the real-alpha
 * framebuffer mode; without it the destination alpha lane is forced writable,
 * matching an X8 drawable.  Return 0 is a render-finished boundary.
 *
 * `context_cookie` distinguishes live GL contexts that share one DRI file.
 * CLEAR/LOAD may replace another cookie's complete store; incremental ops may
 * consume only their own cookie.  RELEASE drops that cookie's ownership with
 * a zeroed request and does not issue a hardware command.
 */
#define DRM_WILDCAT_ACCUM_CLEAR		0
#define DRM_WILDCAT_ACCUM_LOAD		1
#define DRM_WILDCAT_ACCUM_ACCUM		2
#define DRM_WILDCAT_ACCUM_RETURN	3
#define DRM_WILDCAT_ACCUM_MULT		4
#define DRM_WILDCAT_ACCUM_ADD		5

#define DRM_WILDCAT_ACCUM_ALPHA_BUFFER	(1u << 0)
/*
 * Drop this context's persistent-store ownership without touching hardware.
 * op and every operation operand must be zero.
 */
#define DRM_WILDCAT_ACCUM_RELEASE	(1u << 1)

struct drm_wildcat_accum {
	__u32 size;		/* = sizeof(struct drm_wildcat_accum) */
	__u32 op;		/* DRM_WILDCAT_ACCUM_* */
	__u32 flags;		/* DRM_WILDCAT_ACCUM_ALPHA_BUFFER */
	__u32 x;
	__u32 y;
	__u32 width;
	__u32 height;
	__u32 factor_bits;	/* translated IEEE-754 binary32 operand */
	__s32 clear_red;	/* CLEAR only, -32767..32767 */
	__s32 clear_green;
	__s32 clear_blue;
	__s32 clear_alpha;
	__u32 color_mask;	/* RETURN only, canonical AARRGGBB byte mask */
	__u32 context_cookie;	/* nonzero, stable for this live GL context */
	__u64 out_sequence;	/* render-finished sequence */
};

#define DRM_WILDCAT_ACCUM	0x0b
#define DRM_IOCTL_WILDCAT_ACCUM \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_WILDCAT_ACCUM, struct drm_wildcat_accum)

/*
 * Kernel-built full-drawable fragment clear (ABI 1.5).
 *
 * Unlike legacy SUBMIT_CLEAR, this operation can clear color, depth, or both
 * and follows the current 3D draw target, including hidden IMAGE1 in a
 * double-buffered window.  No command words or target addresses cross UAPI.
 *
 * `color` is legacy XRGB8888, or canonical ARGB8888 when
 * FEATURE_DEST_ALPHA is advertised.  `depth` is unsigned normalized [0, 1]:
 * 0 maps to the native 0x00000000 depth word and UINT32_MAX maps exactly to
 * the vendor's 0xffffff00 maximum.  A value whose buffer bit is absent must
 * be zero.  The operation covers the complete drawable; scissored clears
 * remain a userspace fallback.
 *
 * ABI 1.20 reuses the formerly reserved word as a canonical AARRGGBB byte
 * mask.  COLOR_MASK_VALID distinguishes a real all-zero mask from the legacy
 * full-mask request.  ALPHA_BUFFER selects the vendor's real-alpha framebuffer
 * mode; without it the top byte is forced writable and opaque, matching an X8
 * drawable whose destination alpha is always one.
 */
/*
 * ABI 1.34 adds STENCIL, and with it two words at the end of the struct.
 *
 * The vendor's own clear packet already carries the register: the 0x6300c280
 * group's second payload word is CG_STEN, and CGClear@00011d6a /
 * CGClearPbuffer@00012291 fill it with
 * `(byte)dwClearStencil | (dwStencilWriteMask << 8)` -- value in bits 7:0,
 * write-enable mask in 15:8.  We were already emitting that word as a hardcoded
 * zero, which is exactly ICDClear's no-stencil arm, so this is the value going
 * where it always belonged rather than a new packet.
 *
 * A pre-1.34 caller passes the smaller `size` and DRM zero-fills the tail, so
 * the two new words read as 0 and the STENCIL bit is absent.  Both sizes are
 * accepted; see wildcat_clear_ioctl.
 */
#define DRM_WILDCAT_CLEAR_COLOR		(1u << 0)
#define DRM_WILDCAT_CLEAR_DEPTH		(1u << 1)
#define DRM_WILDCAT_CLEAR_STENCIL	(1u << 2)
#define DRM_WILDCAT_CLEAR_COLOR_MASK_VALID	(1u << 0)
#define DRM_WILDCAT_CLEAR_ALPHA_BUFFER		(1u << 1)

struct drm_wildcat_clear {
	__u32 size;		/* = sizeof(struct drm_wildcat_clear) */
	__u32 flags;		/* DRM_WILDCAT_CLEAR_* flags above */
	__u32 buffers;		/* DRM_WILDCAT_CLEAR_{COLOR,DEPTH,STENCIL} */
	__u32 color;		/* COLOR: canonical XRGB/ARGB8888; else 0 */
	__u32 depth;		/* DEPTH: UNORM32; else 0 */
	__u32 color_mask;	/* valid flag: canonical AARRGGBB byte mask */
	__u64 out_sequence;	/* out: monotonic source-consumed sequence */
	/* ABI 1.34, STENCIL only; both must be zero without the bit. */
	__u32 stencil;		/* clear value, 0..255 */
	__u32 stencil_mask;	/* write-enable mask, 0..255 */
};

/* The pre-1.34 struct, still accepted verbatim. */
#define DRM_WILDCAT_CLEAR_SIZE_ABI_1_33 \
	((__u32)__builtin_offsetof(struct drm_wildcat_clear, stencil))

#define DRM_WILDCAT_CLEAR	0x04
#define DRM_IOCTL_WILDCAT_CLEAR \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_WILDCAT_CLEAR, struct drm_wildcat_clear)

/*
 * Texture memory, gate 1 (ABI 1.7, DRM_WILDCAT_FEATURE_TEXTURE).
 *
 * Deliberately minimal: allocate a level in the card's separate texture
 * address space, push texels into it, and read them back out.  There is no
 * sampling, no binding to a draw and no vertex-format change -- this exists
 * to validate addressing, the 0x62 register map, the upload packet and the
 * host byte order in isolation before any of that is attempted.
 *
 * Bounded case only: 2D, RGBA8, level 0, no border, power-of-two extents.
 * `data` points at width*height*4 bytes of canonical R,G,B,A byte sequence in
 * ascending address order, rows top-first -- the same convention the 2D path
 * already uses, and endian-neutral by construction.
 *
 * ALLOC fills in `address` and `blocks`; UPLOAD, READBACK and FREE take the
 * `address` a previous ALLOC returned.
 *
 * ABI 1.15: SEVERAL textures may be live at once.  ALLOC is a real block
 * allocator over `drm_wildcat_get_info.tex_pool_bytes` -- best fit, split from
 * the low end, coalescing on free -- so a client can keep its working set
 * resident and stop re-uploading the same image for every draw.  It returns
 * -ENOSPC when the pool is full; freeing something is the caller's move, since
 * only the caller knows which texture it will need next.  (Pre-1.15 there was
 * one slot at address 0 and a second ALLOC returned -EBUSY.)
 *
 * Allocations are owned by the file that made them and released on close.
 */
#define DRM_WILDCAT_TEX_ALLOC		1
#define DRM_WILDCAT_TEX_UPLOAD		2
#define DRM_WILDCAT_TEX_READBACK	3
#define DRM_WILDCAT_TEX_FREE		4

#define DRM_WILDCAT_TEX_FORMAT_RGBA8	0
/*
 * ABI 1.92 (FEATURE2_TEXEL_FORMATS): the vendor's other seven native texel
 * formats.  The value is the vendor's systemMemoryFormat, the index into the
 * RHEL3 kernel's __CGTexelFormatTable@00048c60.  `format` names the HOST layout
 * of the texels at `data`, one row after another with no padding:
 *
 *   RGB5_A1  2 bytes, a little-endian 16-bit word: R [4:0], G [9:5], B [14:10],
 *            A [15] (GL_UNSIGNED_SHORT_1_5_5_5_REV)
 *   RGBA4    2 bytes, a little-endian 16-bit word: R [3:0], G [7:4], B [11:8],
 *            A [15:12] (GL_UNSIGNED_SHORT_4_4_4_4_REV)
 *   LA8      2 bytes, L then A
 *   RGB8     3 bytes, R, G, B
 *   A8, L8, I8  1 byte
 *
 * and ALLOC's `format` the storage: RGBA8 and RGB8 store four bytes a texel in
 * texture memory, every other class two (docs/11-textures.md section 11.4).
 * UPLOAD and FREE may name any format that stores the same texture memory as
 * the allocation's -- RGBA8 or RGB8; LA8, A8 or L8; or the format itself.
 * READBACK may name any format at all: the engine converts the map to it, as
 * the vendor's glGetTexImage does.  data_size is width * height * depth * the
 * request's bytes per texel.
 */
#define DRM_WILDCAT_TEX_FORMAT_RGB5_A1	1
#define DRM_WILDCAT_TEX_FORMAT_RGBA4	2
#define DRM_WILDCAT_TEX_FORMAT_LA8	3
#define DRM_WILDCAT_TEX_FORMAT_RGB8	4
#define DRM_WILDCAT_TEX_FORMAT_A8	5
#define DRM_WILDCAT_TEX_FORMAT_L8	6
#define DRM_WILDCAT_TEX_FORMAT_I8	7

/* ABI 1.21.  1D is deliberately lowered to a height-one 2D map in userspace;
 * cube faces are six independent 2D allocations and become a cube only in the
 * typed sampler frame. */
#define DRM_WILDCAT_TEX_TARGET_2D	2
#define DRM_WILDCAT_TEX_TARGET_3D	3

struct drm_wildcat_texture {
	__u32 size;		/* = sizeof(struct drm_wildcat_texture) */
	__u32 op;		/* DRM_WILDCAT_TEX_* */
	__u32 format;		/* DRM_WILDCAT_TEX_FORMAT_* */
	__u32 width;		/* power of two, <= 2048 */
	__u32 height;		/* power of two, <= 2048 */
	__u32 level;		/* ALLOC: mip level (ABI 1.54, bank = level & 1);
				 * else must be 0 */
	__u32 address;		/* bank bit 31 + local dword offset */
	__u32 blocks;		/* ALLOC: out, 2048-byte allocator blocks */
	__u64 data;		/* UPLOAD: in.  READBACK: out.  else 0 */
	__u64 data_size;	/* bytes at `data`; must be width*height*depth*
				 * the format's bytes per texel */
	__u32 target;		/* DRM_WILDCAT_TEX_TARGET_* */
	__u32 depth;		/* power of two; 2D requires 1 */
	/*
	 * ABI 1.67, UPLOAD of a 2D map: rows != 0 loads only rows [y, y + rows)
	 * and data_size is then width * rows * bytes per texel.  0 = the whole
	 * map.  A client built before these fields declares the shorter size
	 * (up to `depth`) and gets 0 for both.  The engine takes the band as the load command's
	 * height word, rows << 16 | y (tests/wc3dtexsub.c).
	 */
	__u32 y;
	__u32 rows;
	/*
	 * ABI 1.70 (FEATURE_TEX_RECT), UPLOAD of a 2D map: cols != 0 narrows the
	 * band to columns [x, x + cols), so rows must be set too; and stride is
	 * the byte distance between rows at `data` (0 = packed), for a band or a
	 * rectangle.  data_size must then be exactly (rows - 1) * stride + one
	 * row's bytes.  The engine takes the columns as the load command's width
	 * word, cols << 16 | x.  A client built before these fields declares the
	 * shorter size and gets 0 for all three.
	 */
	__u32 x;
	__u32 cols;
	__u32 stride;
	__u32 pad0;		/* must be 0 */
};

#define DRM_WILDCAT_TEXTURE	0x05
#define DRM_IOCTL_WILDCAT_TEXTURE \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_WILDCAT_TEXTURE, \
		 struct drm_wildcat_texture)

/* ABI 1.99: generate a complete 2D RGBA8 chain from level 0 on the card.
 * Every address must name the caller's own map with the expected extent.
 * An unsupported shape returns EINVAL before any engine submission. */
#define DRM_WILDCAT_MIPMAP_MAX_LEVELS 12
struct drm_wildcat_mipmap {
	__u32 size;
	__u32 width;
	__u32 height;
	__u32 levels;
	__u32 address[DRM_WILDCAT_MIPMAP_MAX_LEVELS];
	__u32 reserved[4];
};

#define DRM_WILDCAT_MIPMAP 0x15
#define DRM_IOCTL_WILDCAT_MIPMAP \
	DRM_IOW(DRM_COMMAND_BASE + DRM_WILDCAT_MIPMAP, \
		struct drm_wildcat_mipmap)

/*
 * ABI 1.17: master-only framebuffer-memory PM-engine transfer.
 *
 * Solaris jfb suspend/resume splits each nonzero fbmem allocation over four
 * engine regions on every Cougar.  CPU BAR0 is not a byte-stable linear view
 * of that state, so this bounded ioctl is the capacity/benchmark path for the
 * vendor's own engine representation.  QUERY returns one complete, rotated,
 * alias-free physical address period in every region; `data_size` is therefore
 * the fitted framebuffer byte count.  `data` is an array of native __u32
 * values; the kernel performs command-stream endian handling.
 *
 * This is intentionally not a general VRAM allocator or rendering ABI.  The
 * caller must be DRM master and selects one Cougar/region segment.  Transfers
 * retain jfb's exact 8 KiB allocation-derived alignment, 512-word minimum and
 * 8192-word maximum rather than exposing arbitrary state-store commands.  A
 * single packet must not cross a 65536-word address window; hardware testing
 * proved that the same transfer succeeds on both sides but not across it.
 */
#define DRM_WILDCAT_FB_QUERY		0
#define DRM_WILDCAT_FB_UPLOAD		1
#define DRM_WILDCAT_FB_READBACK		2

struct drm_wildcat_fb_transfer {
	__u32 size;		/* = sizeof(struct drm_wildcat_fb_transfer) */
	__u32 op;		/* DRM_WILDCAT_FB_{QUERY,UPLOAD,READBACK} */
	__u32 cougar;		/* 0..num_cougars-1 */
	__u32 region;		/* 0..3; engine address bits 28..31 */
	__u32 word_offset;	/* QUERY: first producer-valid low address */
	__u32 word_count;	/* QUERY: words per Cougar/region */
	__u64 data;		/* native __u32[word_count] */
	__u64 data_size;	/* xfer: count*4; QUERY: complete state bytes */
};

#define DRM_WILDCAT_FB_TRANSFER	0x07
#define DRM_IOCTL_WILDCAT_FB_TRANSFER \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_WILDCAT_FB_TRANSFER, \
		 struct drm_wildcat_fb_transfer)

/*
 * Read a rectangle of the 3D render target back to host memory
 * (ABI 1.11, DRM_WILDCAT_FEATURE_READBACK).  This is what makes
 * glReadPixels return rendered pixels rather than whatever the software
 * rasterizer last put in its own copy of the buffer.
 *
 * Flag zero serves the selected colour target.  A display target is the live
 * scanout and may use its CPU aperture; ABI 1.36 also serves the authenticated
 * file's bound OFFSCREEN target through the ordered vendor engine readback.
 * The latter is the safe staged render-to-texture path: no tiled framebuffer
 * address crosses the ABI.  DRM_WILDCAT_READBACK_DEPTH/STENCIL still select
 * only the display target's separately bounded allocations.
 *
 * The caller is responsible for having drained its own rendering first
 * (SUBMIT_FINISH + WAIT_RENDER); this drains the ring and waits for the
 * engine to go idle, but it cannot know which draws the caller cared about.
 *
 * `data` receives height rows of width pixels, packed at `stride` bytes per
 * row (0 = width*4).  Rows are top-first.  Flag zero returns canonical
 * XRGB8888, or ARGB8888 when destination alpha was stored.  DEPTH returns one
 * native-endian __u32 per sample: the raw 24-significant-bit hardware depth
 * word (the proved maximum is 0xffffff00).
 *
 * ABI 1.34 adds STENCIL, which returns one native-endian __u32 per sample
 * holding the 8-bit stencil value.  It is the SAME operation as DEPTH with one
 * word changed: __TCReadPixels@0013cf4c composes the read render command as
 * 0x4B......02 where B selects the buffer, and its four-byte-per-pixel forms are
 * 0x43001002 for GL_DEPTH_COMPONENT and 0x44001002 for GL_STENCIL_INDEX --
 * identical but for that nibble.  Since the depth command is already proven on
 * silicon here (ABI 1.22), the stencil one is a transcription rather than a
 * guess.  See docs/10-fragment-pipeline.md section 10.7.
 *
 * This is what makes hardware stencil correct rather than half-correct: without
 * it, a software draw consuming stencil after native stencil writes would read a
 * stale shadow with no way to refresh it.
 *
 * DEPTH and STENCIL are separate reads; the flags are mutually exclusive.
 */
#define DRM_WILDCAT_READBACK_DEPTH	(1u << 0)
#define DRM_WILDCAT_READBACK_STENCIL	(1u << 1)
/*
 * FRONT reads the displayed image and (ABI 1.112) BACK the drawn image,
 * whichever image the file's draws are routed to: colour only, for the
 * fullscreen double-buffer owner.  Before ABI 1.112 FRONT meant "the image
 * the draws do not go to", which was the same thing while draws could only
 * go to the drawn image.
 */
#define DRM_WILDCAT_READBACK_FRONT	(1u << 2) /* colour, fullscreen owner only */
#define DRM_WILDCAT_READBACK_BACK	(1u << 3) /* colour, fullscreen owner only */

struct drm_wildcat_readback {
	__u32 size;		/* = sizeof(struct drm_wildcat_readback) */
	__u32 flags;		/* DRM_WILDCAT_READBACK_* */
	__u32 x;		/* source rectangle, in pixels */
	__u32 y;
	__u32 width;
	__u32 height;
	__u32 stride;		/* destination bytes per row; 0 = width*4 */
	__u32 pad0;		/* must be 0 */
	__u64 data;		/* out: height*stride bytes */
	__u64 data_size;	/* bytes available at `data` */
};

#define DRM_WILDCAT_READBACK	0x06
#define DRM_IOCTL_WILDCAT_READBACK \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_WILDCAT_READBACK, \
		 struct drm_wildcat_readback)

/*
 * Write host depth words into the selected render target's depth plane
 * (ABI 1.69, DRM_WILDCAT_FEATURE_ZS_WRITE): the inverse of
 * DRM_IOCTL_WILDCAT_READBACK with DRM_WILDCAT_READBACK_DEPTH, in the same
 * encoding, so a readback handed straight back writes the plane unchanged.
 *
 * This is how a client hands depth back to the engine after drawing in
 * software: nothing else writes host depth.  The kernel builds every word --
 * the vendor's glDrawPixels(GL_DEPTH_COMPONENT, GL_UNSIGNED_INT) at unit zoom,
 * depth test ALWAYS with writes on, colour planes masked -- and swaps the
 * image-conversion microcode in and back out around it.
 *
 * `data` holds height rows of width native-endian __u32 samples, packed at
 * `stride` bytes per row (0 = width*4), top row first; each sample is the raw
 * 24-significant-bit depth word (the maximum is 0xffffff00; the low byte is
 * ignored by the plane).  ABI 1.101 also accepts STENCIL: each native-endian
 * word holds one 8-bit stencil value in its low byte, and depth is untouched.
 * x/y is the rectangle's top-left corner in the same top-origin coordinates
 * READBACK takes.  Ordered strictly behind every queued draw, and complete
 * when the ioctl returns.  Exactly one plane flag is required.
 */
#define DRM_WILDCAT_ZS_WRITE_DEPTH	(1u << 0)
#define DRM_WILDCAT_ZS_WRITE_STENCIL	(1u << 1)

struct drm_wildcat_zs_write {
	__u32 size;		/* = sizeof(struct drm_wildcat_zs_write) */
	__u32 flags;		/* DEPTH or STENCIL, exactly one */
	__u32 x;		/* destination rectangle, in pixels */
	__u32 y;
	__u32 width;
	__u32 height;
	__u32 stride;		/* source bytes per row; 0 = width*4 */
	__u32 pad0;		/* must be 0 */
	__u64 data;		/* in: height*stride bytes */
	__u64 data_size;	/* bytes available at `data` */
};

#define DRM_WILDCAT_ZS_WRITE	0x14
#define DRM_IOCTL_WILDCAT_ZS_WRITE \
	DRM_IOW(DRM_COMMAND_BASE + DRM_WILDCAT_ZS_WRITE, \
		struct drm_wildcat_zs_write)

/*
 * Copy a rectangle of the bound 3D colour target onto itself through the
 * vendor's native engine copy (ABI 1.45, DRM_WILDCAT_FEATURE_COPYPIXELS).
 * Source and destination are the SAME drawable and image -- the frame the
 * hardware takes carries one base pair, and the kernel picks the walk
 * direction so an overlapping copy never reads a pixel it has already
 * written.  Coordinates are top-origin device rows of each rectangle's
 * top-left corner, exactly like DRM_IOCTL_WILDCAT_READBACK's; both
 * rectangles must lie inside the target.  Ordered strictly behind every
 * queued draw (the ring is drained first), and an armed fast-clear tag is
 * materialized before the copy reads or writes the colour planes.
 */
struct drm_wildcat_copy {
	__u32 size;		/* = sizeof(struct drm_wildcat_copy) */
	__u32 flags;		/* must be 0 */
	__u32 src_x;
	__u32 src_y;
	__u32 dst_x;
	__u32 dst_y;
	__u32 width;
	__u32 height;
	/*
	 * ABI 1.49 (DRM_WILDCAT_FEATURE_COPY_ZOOM): signed 12.19 fixed-point
	 * zoom factors, 1.0 = 0x00080000; 0 means 1.0 so an older client's
	 * zero-filled tail keeps the old behaviour.  ABI 1.102 accepts the
	 * measured negative X=-2/Y=1 and X=-2/Y=-2 disjoint shapes.  The
	 * scaled destination must be inside the target.  Scaled overlap is
	 * supported only for 2x X, unit Y, same-row rightward copies; every
	 * other overlap is rejected.
	 */
	__u32 zoom_x;
	__u32 zoom_y;
};

#define DRM_WILDCAT_COPY	0x0c
#define DRM_IOCTL_WILDCAT_COPY \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_WILDCAT_COPY, struct drm_wildcat_copy)

#endif
