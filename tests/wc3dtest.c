// SPDX-License-Identifier: MIT
/*
 * wc3dtest — privileged diagnostic/negative-validation harness for the native
 * 3D submit ABI (DRM_IOCTL_WILDCAT_SUBMIT / WAIT, ABI 1.2). It exercises
 * validate -> kernel ring queue -> IRQ/poll DMA-consumed fence before the Mesa
 * Gallium driver exists. WAIT proves only that the source slot is reusable;
 * the opt-in kernel readback_probe provides separate pbuffer-pixel evidence.
 * It builds the Tomcat command stream by hand from
 * docs/08-command-stream.md section 8.13
 *
 * Requires the geometry firmware resident: load the module with ucode=2.
 * Build on the target:
 *   gcc -O2 -I/usr/include/libdrm -o wc3dtest wc3dtest.c -ldrm
 * Run as root on a free CRTC:
 *   ./wc3dtest [/dev/dri/card0] [0003:00:02.0]
 *
 * The command stream is stored LITTLE-ENDIAN (the DMA/device word order),
 * built with htole32() so it is correct on the big-endian Blade too — this is
 * the userspace side of the one documented endian boundary.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <endian.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include "../wildcat_bar_guard.h"

#include "../wildcat_drm.h"

static int fd;
static volatile uint8_t *bar0;
static volatile uint8_t *bar2;		/* resource2 (32 MB) — possible 3D target aperture */
static size_t map2;
static uint32_t fb_handle;
static unsigned W, H, STRIDE_PX;
static int pass_count, fail_count;

#define THRASH_BYTES (4u << 20)
static volatile long *thrash;
static void cache_init(void) { thrash = malloc(THRASH_BYTES); if (thrash) memset((void *)thrash, 1, THRASH_BYTES); }
static void cache_flush(void) { volatile long s = 0; unsigned i; if (!thrash) return;
	for (i = 0; i < THRASH_BYTES / sizeof(long); i++)
		s += thrash[i];
	(void)s;
}
static uint32_t next_pow2(uint32_t v) { uint32_t p = 1; while (p < v) p <<= 1; return p; }
static void bar_rgb(unsigned x, unsigned y, uint8_t *r, uint8_t *g, uint8_t *b)
{
	wc_bar_check();
	size_t off = ((size_t)y * STRIDE_PX + x) * 4;

	/* As with every promoted BAR0 oracle, discard the stale first aperture
	 * access after an engine write and trust the immediate second read. */
	*r = bar0[off]; *g = bar0[off + 1]; *b = bar0[off + 2];
	*r = bar0[off]; *g = bar0[off + 1]; *b = bar0[off + 2];
}
static void check(int cond, const char *what)
{ printf("  [%s] %s\n", cond ? "PASS" : "FAIL", what); if (cond) pass_count++; else fail_count++; }

/* Sample every `step` bytes of [base, base+nbytes) into snap (3 bytes/sample). */
static void bar_snapshot(const volatile uint8_t *base, size_t nbytes, size_t step, uint8_t *snap)
{
	wc_bar_check();
	size_t n = nbytes / step, i;
	for (i = 0; i < n; i++) {
		const volatile uint8_t *q = base + i * step;
		snap[i*3] = q[0]; snap[i*3+1] = q[1]; snap[i*3+2] = q[2];
	}
}
/* Diff current sampled bytes vs snap; print a summary; return changed count. */
static size_t bar_diff(const volatile uint8_t *base, size_t nbytes, size_t step,
		       const uint8_t *snap, const char *label)
{
	wc_bar_check();
	size_t n = nbytes / step, i, changed = 0, lo = (size_t)-1, hi = 0;
	int shown = 0;
	for (i = 0; i < n; i++) {
		size_t b = i * step;
		const volatile uint8_t *q = base + b;
		uint8_t q0, q1, q2;

		/* The first BAR0 access after an engine write can return one stale
		 * prefetched line on this host.  Every promoted BAR0 oracle elsewhere
		 * in this tree reads twice; use the same rule for the private-target
		 * aperture scan instead of silently comparing the stale first copy. */
		q0 = q[0]; q1 = q[1]; q2 = q[2];
		q0 = q[0]; q1 = q[1]; q2 = q[2];
		if (q0 == snap[i*3] && q1 == snap[i*3+1] &&
		    q2 == snap[i*3+2])
			continue;
		changed++;
		if (b < lo) lo = b;
		if (b > hi) hi = b;
		if (shown < 6) { printf("    [%s] changed @0x%zx: %02x%02x%02x -> %02x%02x%02x\n",
			label, b, snap[i*3], snap[i*3+1], snap[i*3+2],
			q0, q1, q2); shown++; }
	}
	printf("  DIFF[%s] (step %zu, %zu samples): %zu changed, byte range 0x%zx..0x%zx\n",
	       label, step, n, changed, lo==(size_t)-1?0:lo, hi);
	return changed;
}

#define LAYOUT_X 640
#define LAYOUT_Y 512
#define LAYOUT_DIM 32

struct layout_marker {
	unsigned x, y;
	uint8_t r, g, b;
};

static const struct layout_marker layout_markers[] = {
	{   0,   0, 0xc0, 0x20, 0x60 },
	{  32,   0, 0xc1, 0x21, 0x61 },
	{   0,  32, 0xc2, 0x22, 0x62 },
	{  32,  32, 0xc3, 0x23, 0x63 },
	{ 672, 512, 0xc4, 0x24, 0x64 },
	{ 640, 544, 0xc5, 0x25, 0x65 },
	{ 672, 544, 0xc6, 0x26, 0x66 },
	{1248, 992, 0xc7, 0x27, 0x67 },
};

struct layout_hit {
	size_t offset;
	uint8_t r_slot, g_slot, b_slot;
};

static int bar_layout_report(size_t bar0_size)
{
	wc_bar_check();
	struct layout_hit hits[LAYOUT_DIM][LAYOUT_DIM];
	struct {
		size_t first, last;
		unsigned count;
		uint8_t r_slot, g_slot, b_slot;
	} markers[sizeof(layout_markers) / sizeof(layout_markers[0])];
	size_t scan = bar0_size < 0x02000000 ? bar0_size : 0x02000000;
	unsigned found = 0, consistent = 0, marker_tiles = 0;
	unsigned x, y, marker;
	size_t off;

	memset(hits, 0xff, sizeof(hits));
	memset(markers, 0, sizeof(markers));
	for (marker = 0; marker < sizeof(markers) / sizeof(markers[0]); marker++)
		markers[marker].first = SIZE_MAX;

	for (off = 0; off + 4 <= scan; off += 4) {
		const volatile uint8_t *q = bar0 + off;
		uint8_t value[4];
		int r_slot = -1, g_slot = -1, b_slot = -1;
		unsigned slot;

		/* First access may be stale after the engine write. */
		for (slot = 0; slot < 4; slot++)
			value[slot] = q[slot];
		for (slot = 0; slot < 4; slot++)
			value[slot] = q[slot];

		for (slot = 0; slot < 4; slot++) {
			if (value[slot] >= 0x20 && value[slot] <= 0x3f)
				r_slot = slot;
			if (value[slot] >= 0x80 && value[slot] <= 0x9f)
				g_slot = slot;
			if (value[slot] >= 0x40 && value[slot] <= 0x5f)
				b_slot = slot;
		}
		if (r_slot >= 0 && g_slot >= 0 && b_slot >= 0 &&
		    r_slot != g_slot && r_slot != b_slot && g_slot != b_slot) {
			x = value[r_slot] - 0x20;
			y = value[g_slot] - 0x80;
			if (value[b_slot] == 0x40 + (x ^ y) &&
			    hits[y][x].offset == SIZE_MAX) {
				hits[y][x].offset = off;
				hits[y][x].r_slot = r_slot;
				hits[y][x].g_slot = g_slot;
				hits[y][x].b_slot = b_slot;
				found++;
			}
		}

		for (marker = 0;
		     marker < sizeof(markers) / sizeof(markers[0]); marker++) {
			const struct layout_marker *expected =
				&layout_markers[marker];

			r_slot = g_slot = b_slot = -1;
			for (slot = 0; slot < 4; slot++) {
				if (value[slot] == expected->r)
					r_slot = slot;
				if (value[slot] == expected->g)
					g_slot = slot;
				if (value[slot] == expected->b)
					b_slot = slot;
			}
			if (r_slot < 0 || g_slot < 0 || b_slot < 0 ||
			    r_slot == g_slot || r_slot == b_slot ||
			    g_slot == b_slot)
				continue;
			if (!markers[marker].count) {
				markers[marker].first = off;
				markers[marker].r_slot = r_slot;
				markers[marker].g_slot = g_slot;
				markers[marker].b_slot = b_slot;
			}
			markers[marker].last = off;
			markers[marker].count++;
		}
	}

	if (found) {
		uint8_t r_slot = 0xff, g_slot = 0xff, b_slot = 0xff;

		for (y = 0; y < LAYOUT_DIM; y++)
			for (x = 0; x < LAYOUT_DIM; x++) {
				if (hits[y][x].offset == SIZE_MAX)
					continue;
				if (r_slot == 0xff) {
					r_slot = hits[y][x].r_slot;
					g_slot = hits[y][x].g_slot;
					b_slot = hits[y][x].b_slot;
				}
				if (hits[y][x].r_slot == r_slot &&
				    hits[y][x].g_slot == g_slot &&
				    hits[y][x].b_slot == b_slot)
					consistent++;
			}
		printf("  LAYOUT coded pixels %u/%u; byte slots R=%u G=%u B=%u; consistent %u/%u\n",
		       found, LAYOUT_DIM * LAYOUT_DIM, r_slot, g_slot, b_slot,
		       consistent, found);
	}
	for (y = 0; y < LAYOUT_DIM; y++) {
		printf("  LAYOUT_MAP y=%02u", y);
		for (x = 0; x < LAYOUT_DIM; x++) {
			if (hits[y][x].offset == SIZE_MAX)
				printf(" -");
			else
				printf(" %08zx", hits[y][x].offset);
		}
		printf("\n");
	}
	for (marker = 0; marker < sizeof(markers) / sizeof(markers[0]); marker++) {
		printf("  TILE_MARKER %u GL(%u,%u) rgb=%02x%02x%02x count=%u range=%08zx..%08zx slots=%u/%u/%u\n",
		       marker, layout_markers[marker].x,
		       layout_markers[marker].y, layout_markers[marker].r,
		       layout_markers[marker].g, layout_markers[marker].b,
		       markers[marker].count,
		       markers[marker].first == SIZE_MAX ? 0 :
			markers[marker].first,
		       markers[marker].last, markers[marker].r_slot,
		       markers[marker].g_slot, markers[marker].b_slot);
		if (markers[marker].count)
			marker_tiles++;
	}
	return found == LAYOUT_DIM * LAYOUT_DIM && consistent == found &&
	       marker_tiles >= 2 ? 0 : -1;
}

/* --- command-stream builder (words stored LE) --- */
static uint32_t cmd[65536];		/* host-order scratch */
static uint32_t ncmd;
static struct drm_wildcat_cmd_entry ent[64];
static uint32_t nent;
static void emit(uint32_t w) { cmd[ncmd++] = w; }
static void emit_f(float f) { union { float f; uint32_t u; } u; u.f = f; emit(u.u); }
static void begin_entry(uint32_t type) { ent[nent].type = type; ent[nent].offset_words = ncmd; ent[nent].flags = 0; }
static void end_entry(void) { ent[nent].words = ncmd - ent[nent].offset_words; nent++; }

static float layout_ndc(unsigned coordinate, unsigned extent)
{
	return 2.0f * (float)coordinate / (float)extent - 1.0f;
}

static void layout_emit_vertex(unsigned x, unsigned y,
			       uint8_t r, uint8_t g, uint8_t b)
{
	emit_f((float)r / 255.0f);
	emit_f((float)g / 255.0f);
	emit_f((float)b / 255.0f);
	emit_f(layout_ndc(x, W));
	emit_f(layout_ndc(y, H));
	emit_f(0.0f);
}

static void layout_emit_rect(unsigned x, unsigned y,
			     unsigned width, unsigned height,
			     uint8_t r, uint8_t g, uint8_t b)
{
	unsigned x1 = x + width, y1 = y + height;

	layout_emit_vertex(x,  y,  r, g, b);
	layout_emit_vertex(x1, y,  r, g, b);
	layout_emit_vertex(x1, y1, r, g, b);
	layout_emit_vertex(x,  y,  r, g, b);
	layout_emit_vertex(x1, y1, r, g, b);
	layout_emit_vertex(x,  y1, r, g, b);
}

/* One exact tile carries a coordinate code in every pixel: R=0x20+x,
 * G=0x80+y, B=0x40+(x XOR y).  The three disjoint ranges identify component
 * byte slots without assuming endian or packing.  Eight solid neighboring and
 * corner tiles identify tile order.  Primitive entries stay below the 9-bit
 * vertex-count limit and the whole stream remains below the ABI byte cap. */
static void build_layout_primitives(uint32_t exec_word, uint32_t iva)
{
	const unsigned coded = LAYOUT_DIM * LAYOUT_DIM;
	const unsigned total = coded + sizeof(layout_markers) /
					       sizeof(layout_markers[0]);
	unsigned first;

	for (first = 0; first < total; first += 85) {
		unsigned count = total - first;
		unsigned item;

		if (count > 85)
			count = 85;
		begin_entry(DRM_WILDCAT_CMD_PRIM_TRIANGLES);
		emit(0x6201433a);
		emit((exec_word & 0x8ffffbfe) | iva | (count * 6));
		for (item = first; item < first + count; item++) {
			if (item < coded) {
				unsigned x = item % LAYOUT_DIM;
				unsigned y = item / LAYOUT_DIM;

				layout_emit_rect(LAYOUT_X + x, LAYOUT_Y + y,
						 1, 1, 0x20 + x, 0x80 + y,
						 0x40 + (x ^ y));
			} else {
				const struct layout_marker *marker =
					&layout_markers[item - coded];

				layout_emit_rect(marker->x, marker->y,
						 LAYOUT_DIM, LAYOUT_DIM,
						 marker->r, marker->g,
						 marker->b);
			}
		}
		emit(0x61c00000);
		end_entry();
	}
}

/* __TCDefaultBDUState @ DRI 0x233420 (203 words) — the render-context default
 * fragment/material image the vendor DMAs once per context. ABI 1.2 moved this
 * image into the kernel. It remains here only as the independent source parsed
 * by tests/check_wc3d_bootstrap.py; build_triangle() never emits it. */
static const uint32_t bdu_state[203] = {
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x3f800000, 0x3f800000, 0x3f800000, 0x3f800000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x3f800000, 0x3f800000, 0x3f800000, 0x3f800000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x3f800000, 0x3f800000, 0x3f800000, 0x3f800000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x3f800000, 0x3f800000, 0x3f800000, 0x3f800000,
	0x00000000, 0x00000000, 0x3f800000, 0x00000001, 0x00000000, 0x00000000, 0x00000000, 0x3f800000,
	0x00000000, 0x00000000, 0x3f800000, 0x00000001, 0x00000000, 0x00000000, 0x00000000, 0x3f800000,
	0x00000000, 0x00000000, 0x3f800000, 0x00000001, 0x00000000, 0x00000000, 0x00000000, 0x3f800000,
	0x00000000, 0x00000000, 0x3f800000, 0x00000001, 0x00000000, 0x00000000, 0x00000000, 0x3f800000,
	0x3e4ccccd, 0x3e4ccccd, 0x3e4ccccd, 0x00000000, 0x3f4ccccd, 0x3f4ccccd, 0x3f4ccccd, 0x3f800000,
	0x3e4ccccd, 0x3e4ccccd, 0x3e4ccccd, 0x00000000, 0x3f4ccccd, 0x3f4ccccd, 0x3f4ccccd, 0x3f800000,
	0x3e4ccccd, 0x3e4ccccd, 0x3e4ccccd, 0x00000000, 0x3f4ccccd, 0x3f4ccccd, 0x3f4ccccd, 0x3f800000,
	0x3e4ccccd, 0x3e4ccccd, 0x3e4ccccd, 0x00000000, 0x3f4ccccd, 0x3f4ccccd, 0x3f4ccccd, 0x3f800000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x3e4ccccd, 0x3e4ccccd, 0x3e4ccccd, 0x00000000, 0x3f4ccccd, 0x3f4ccccd, 0x3f4ccccd, 0x3f800000,
	0x3e4ccccd, 0x3e4ccccd, 0x3e4ccccd, 0x00000000, 0x3f4ccccd, 0x3f4ccccd, 0x3f4ccccd, 0x3f800000,
	0x3e4ccccd, 0x3e4ccccd, 0x3e4ccccd, 0x00000000, 0x3f4ccccd, 0x3f4ccccd, 0x3f4ccccd, 0x3f800000,
	0x3e4ccccd, 0x3e4ccccd, 0x3e4ccccd, 0x00000000, 0x3f4ccccd, 0x3f4ccccd, 0x3f4ccccd, 0x3f800000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x3f800000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x3f800000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x3f800000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x3f800000,
	0x00001030, 0xffffffff, 0x01ffff81, 0xffffffff, 0x01ffff81, 0xffffffff, 0x01ffff81, 0xffffffff,
	0x01ffff81, 0x0fffffff, 0x03f00000,
};

/* Build only the ABI 1.2 client-owned half: ordinary function-dispatch and
 * geometry state, a centred untextured/flat RGB triangle, and the exact finish
 * trailer. The kernel prepends context, BDU, SYSTEM, clip, colour and pbuffer
 * target state; the validator now rejects those historical client classes. */
static void build_triangle(uint32_t exec_fn, int order)
{
	uint32_t exec_word = (exec_fn << 22) | 0x70000401;	/* fn=0x10 -> 0x74000401 */
	uint32_t iva = 0x70003400;				/* RGB3+XYZ3 format bits */
	uint32_t begin1 = (exec_word & 0x8ffffbfe) | iva | 3;	/* count=3 in bits[8:0] */
	float xscale = (float)W * 0.5f;
	float yscale = (float)H * 0.5f;
	float zscale = (float)(0.5 * 4294967040.0);	/* RHEL3 dwDepthMaxValue */
	/* 3 verts: RGB colour + NDC position. order 0 = colour-first [r,g,b,x,y,z]
	 * (docs/08-command-stream.md section 8.10); order 1 = position-first
	 * [x,y,z,r,g,b] (tests the IVA layout). */
	static const float V[3][6] = {
		{ 1,0,0,  0.0f,  0.8f, 0 },	/* red   top    */
		{ 0,1,0, -0.8f, -0.8f, 0 },	/* green bottom-left  */
		{ 0,0,1,  0.8f, -0.8f, 0 },	/* blue  bottom-right */
	};
	int i, v;

	ncmd = nent = 0;

	/* --- ordinary geometry, raster and function-dispatch packets --- */
	/* combined MVP transform = identity (transpose of identity = identity) */
	begin_entry(DRM_WILDCAT_CMD_STATE_TRANSFORM);
	emit(0x1d000010);
	for (i = 0; i < 16; i++) emit_f((i % 5) == 0 ? 1.0f : 0.0f);
	end_entry();

	/* Exact Solaris ogl_ifb_eval_vp_xform hardware viewport at (0,0), depth
	 * range [0,1]: positive Y, 4096.005 XY center bias, and a 0x7fffffff
	 * fixed-depth scale.  The vendor performs the center add in double. */
	begin_entry(DRM_WILDCAT_CMD_STATE_VIEWPORT);
	emit(0x10808006);
	emit_f(xscale); emit_f((float)((double)xscale + 4096.005));
	emit_f(yscale); emit_f((float)((double)yscale + 4096.005));
	emit_f(zscale); emit_f(zscale);
	/* The same Solaris validator appends this exact PassThrough block:
	 * fixed viewport origin, drawable extent, and live geometry mode. */
	emit(0x0040000b); emit(0x5b000002); emit(0x5a000000);
	emit(0x61000006); emit(0xfffffc00); emit(0xfffffc00);
	emit(0x64000001); emit((H - 1) << 16);
	emit(0x61000001); emit(0x80201000);
	emit(0x5a000001); emit(0x5b000001);
	end_entry();

	/* clip mode disabled */
	begin_entry(DRM_WILDCAT_CMD_STATE_CLIPCULL);
	emit(0x1c010001); emit(0x000000da);
	end_entry();

	/* cull: none */
	begin_entry(DRM_WILDCAT_CMD_STATE_CLIPCULL);
	emit(0x1c012801); emit(0x00000000);
	end_entry();

	/* triangle vertex functions (CCW, no cull) + packed (0x48, NOT 0x69) */
	begin_entry(DRM_WILDCAT_CMD_STATE_RASTER);
	emit(0x1c811003); emit(0x000000d0); emit(0x000000d1); emit(0x000000d1);
	end_entry();
	begin_entry(DRM_WILDCAT_CMD_STATE_CLIPCULL);
	emit(0x1c014001); emit(0x00000048);
	end_entry();

	/* fresh-context raster state: polygon offset, mode and point defaults */
	begin_entry(DRM_WILDCAT_CMD_STATE_CLIPCULL);
	emit(0x1c01d801); emit(0x00000000);
	end_entry();
	begin_entry(DRM_WILDCAT_CMD_STATE_RASTER);
	emit(0x1c41c002); emit(0x00000000); emit(0x00000000);
	end_entry();
	begin_entry(DRM_WILDCAT_CMD_STATE_RASTER);
	emit(0x1c421002); emit(0x3f000000); emit(0x0000000c);
	end_entry();

	/* vertex modes (front/back/frontNoLine/backNoLine/frontFill) */
	begin_entry(DRM_WILDCAT_CMD_STATE_VMODES);
	emit(0x1080b005);
	emit(0x20004302); emit(0x20004302); emit(0x20004302);
	emit(0x20004302); emit(0x20004300);
	end_entry();
	/* vertex output fn = 0xbc */
	begin_entry(DRM_WILDCAT_CMD_STATE_CLIPCULL);
	emit(0x1c016801); emit(0x000000bc);
	end_entry();
	/* raster output fn = 0xb4 */
	begin_entry(DRM_WILDCAT_CMD_STATE_RASTER);
	emit(0x1c40e002); emit(0x000000b4); emit(0x000000b4);
	end_entry();
	/* clip output fn = 0x8f (SMOOTH default) */
	begin_entry(DRM_WILDCAT_CMD_STATE_RASTER);
	emit(0x1c40f002); emit(0x0000008f); emit(0x0000008f);
	end_entry();
	/* packed-vertex selector = __TC3VertexFunctionTable[0x40] */
	begin_entry(DRM_WILDCAT_CMD_STATE_CLIPCULL);
	emit(0x1c01d001); emit(0x0000001a);
	end_entry();

	/* cull functions (front/back), default 0xc4 (no cull) */
	begin_entry(DRM_WILDCAT_CMD_STATE_RASTER);
	emit(0x1c413002); emit(0x000000c4); emit(0x000000c4);
	end_entry();

	/* --- C. GL_TRIANGLES primitives --- */
	if (order == 3) {
		build_layout_primitives(exec_word, iva);
	} else {
		begin_entry(DRM_WILDCAT_CMD_PRIM_TRIANGLES);
		emit(0x6201433a); emit(begin1);
		for (v = 0; v < 3; v++) {
			if (order == 2) {	/* DEGENERATE: zero coverage */
				emit_f(1); emit_f(0); emit_f(0);
				emit_f(0.0f); emit_f(0.0f); emit_f(0.0f);
			} else if (order == 0) {
				for (i = 0; i < 6; i++) emit_f(V[v][i]);
			} else {
				emit_f(V[v][3]); emit_f(V[v][4]); emit_f(V[v][5]);
				emit_f(V[v][0]); emit_f(V[v][1]); emit_f(V[v][2]);
			}
		}
		emit(0x61c00000);
		end_entry();
	}

	/* --- D. 7-word PassThrough flush trailer --- */
	begin_entry(DRM_WILDCAT_CMD_FLUSH_TRAILER);
	emit(0x00400006); emit(0x5b000002); emit(0x5a000000); emit(0x63800000);
	emit(0x00000000); emit(0x5a000001); emit(0x5b000001);
	end_entry();
}

/* Create a dumb BO, write the LE command stream into it, return its handle. */
/*
 * ABI 1.28: the kernel copies the stream out of our own memory, so this is just
 * a little-endian image of cmd[].  It used to be a dumb BO -- created, mapped,
 * written, unmapped, passed by handle.
 */
static uint32_t cmd_le[65536];

static const void *pack_cmd_le(void)
{
	unsigned i;

	for (i = 0; i < ncmd; i++)
		cmd_le[i] = htole32(cmd[i]);	/* store LE */
	return cmd_le;
}

static void dump_stream(void)
{
	unsigned i;
	printf("  command stream (%u words, %u entries, host-order):\n   ", ncmd, nent);
	for (i = 0; i < ncmd; i++) { printf(" %08x", cmd[i]); if ((i % 8) == 7) printf("\n   "); }
	printf("\n");
}

static int submit_wait(struct drm_wildcat_submit *s)
{
	int r = drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, s);
	if (!r && s->out_sequence) {
		struct drm_wildcat_wait w = { .size = sizeof(w),
			.sequence = s->out_sequence, .timeout_ns = 1000000000ULL };
		r = drmIoctl(fd, DRM_IOCTL_WILDCAT_WAIT, &w);
	}
	return r;
}

static int clear(uint32_t color)
{
	struct drm_wildcat_submit s = { .size = sizeof(s),
		.op = DRM_WILDCAT_SUBMIT_CLEAR, .clear_color = color };
	return submit_wait(&s);
}

static int bind_target(uint32_t op, uint32_t width, uint32_t height)
{
	struct drm_wildcat_target target = {
		.size = sizeof(target),
		.op = op,
		.width = width,
		.height = height,
	};

	return drmIoctl(fd, DRM_IOCTL_WILDCAT_TARGET, &target);
}

static int clear_target(uint32_t color, uint64_t *sequence)
{
	struct drm_wildcat_clear clear = {
		.size = sizeof(clear),
		.buffers = DRM_WILDCAT_CLEAR_COLOR,
		.color = color,
	};
	int ret = drmIoctl(fd, DRM_IOCTL_WILDCAT_CLEAR, &clear);

	*sequence = ret ? 0 : clear.out_sequence;
	return ret;
}

static int readback_target(uint32_t x, uint32_t y,
			   uint32_t width, uint32_t height,
			   uint32_t flags, uint32_t *pixels)
{
	struct drm_wildcat_readback readback = {
		.size = sizeof(readback),
		.flags = flags,
		.x = x,
		.y = y,
		.width = width,
		.height = height,
		.stride = width * sizeof(*pixels),
		.data = (uintptr_t)pixels,
		.data_size = (uint64_t)width * height * sizeof(*pixels),
	};

	return drmIoctl(fd, DRM_IOCTL_WILDCAT_READBACK, &readback);
}

/* Wait on the separate render-finished fence (never advanced by the DMA IRQ). */
static int wait_render(uint64_t seq, uint64_t timeout_ns)
{
	struct drm_wildcat_wait w = { .size = sizeof(w),
		.flags = DRM_WILDCAT_WAIT_RENDER, .sequence = seq,
		.timeout_ns = timeout_ns };
	return drmIoctl(fd, DRM_IOCTL_WILDCAT_WAIT, &w);
}

/* ABI 1.3 FINISH: drain the fragment pipeline, return the render-finished
 * sequence.  Zero on success means nothing had been submitted yet. */
static int finish(uint64_t *seq)
{
	struct drm_wildcat_submit s = { .size = sizeof(s),
		.op = DRM_WILDCAT_SUBMIT_FINISH };
	int r = drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &s);

	*seq = r ? 0 : s.out_sequence;
	return r;
}

int main(int argc, char **argv)
{
	const char *card = argc > 1 ? argv[1] : "/dev/dri/card0";
	const char *pci = argc > 2 ? argv[2] : "0003:00:02.0";
	char path[256];
	drmModeRes *res;
	drmModeConnector *conn = NULL;
	drmModeModeInfo mode;
	struct drm_mode_create_dumb creq = { 0 };
	struct drm_wildcat_get_info info = { .size = sizeof(info) };
	uint32_t crtc_id;
	unsigned display_w, display_h;
	int i, bar_fd;
	size_t map;
	uint8_t r, g, b;

	fd = open(card, O_RDWR | O_CLOEXEC);
	if (fd < 0) { perror("open card"); return 1; }
	drmSetMaster(fd);

	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_GET_INFO, &info)) { perror("GET_INFO"); return 1; }
	printf("pre-modeset ABI %u.%u  features %#llx  max_command_bytes %u  firmware_mode %u\n",
	       info.abi_major, info.abi_minor, (unsigned long long)info.features,
	       info.max_command_bytes, info.firmware_mode);

	res = drmModeGetResources(fd);
	if (!res) { perror("GetResources"); return 1; }
	for (i = 0; i < res->count_connectors; i++) {
		conn = drmModeGetConnector(fd, res->connectors[i]);
		if (conn && conn->connection == DRM_MODE_CONNECTED && conn->count_modes) break;
		drmModeFreeConnector(conn); conn = NULL;
	}
	if (!conn) { fprintf(stderr, "no connected connector\n"); return 1; }
	/* First hardware proof uses the exact geometry covered by the independent
	 * kernel-bootstrap oracle. Do not silently test a different target. */
	for (i = 0; i < conn->count_modes; i++)
		if (conn->modes[i].hdisplay == 1280 &&
		    conn->modes[i].vdisplay == 1024)
			break;
	if (i == conn->count_modes) {
		fprintf(stderr, "oracle mode 1280x1024 is unavailable\n");
		return 1;
	}
	mode = conn->modes[i];
	W = mode.hdisplay; H = mode.vdisplay; STRIDE_PX = next_pow2(W);
	display_w = W; display_h = H;
	crtc_id = res->crtcs[0];
	printf("mode %ux%u, hw stride %u px\n", W, H, STRIDE_PX);

	creq.width = W; creq.height = H; creq.bpp = 32;
	if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq)) { perror("CREATE_DUMB"); return 1; }
	fb_handle = creq.handle;
	{ uint32_t fb_id;
	  if (drmModeAddFB(fd, W, H, 24, 32, creq.pitch, fb_handle, &fb_id)) { perror("AddFB"); return 1; }
	  if (drmModeSetCrtc(fd, crtc_id, fb_id, 0, 0, &conn->connector_id, 1, &mode)) { perror("SetCrtc"); return 1; } }

	info = (struct drm_wildcat_get_info){ .size = sizeof(info) };
	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_GET_INFO, &info)) { perror("GET_INFO after modeset"); return 1; }
	printf("post-modeset ABI %u.%u  features %#llx  max_command_bytes %u  firmware_mode %u\n",
	       info.abi_major, info.abi_minor, (unsigned long long)info.features,
	       info.max_command_bytes, info.firmware_mode);
	check(info.features & DRM_WILDCAT_FEATURE_SUBMIT,
	      "FEATURE_SUBMIT advertised after kernel target planning");
	if (!(info.features & DRM_WILDCAT_FEATURE_SUBMIT))
		printf("  (kernel target/geometry/DMA gate remains closed)\n");

	snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/resource0", pci);
	bar_fd = open(path, O_RDONLY);
	if (bar_fd < 0) { perror(path); return 1; }
	{ off_t bsz = lseek(bar_fd, 0, SEEK_END); lseek(bar_fd, 0, SEEK_SET);
	  map = (bsz > 0) ? (size_t)bsz : (size_t)STRIDE_PX * H * 4; }
	if (map > 0x08000000) map = 0x08000000;	/* cap 128 MB (full BAR0) */
	bar0 = mmap(NULL, map, PROT_READ, MAP_SHARED, bar_fd, 0);
	if (bar0 == MAP_FAILED) { perror("mmap resource0"); return 1; }
	/* Also map BAR2 (resource2, 32 MB) — a candidate 3D render aperture the
	 * driver does not use; scanned in the triangle diff to catch a 3D target
	 * that isn't the BAR0 IMAGE0 scanout. Best-effort (skip if absent). */
	{ char p2[256]; int f2;
	  snprintf(p2, sizeof(p2), "/sys/bus/pci/devices/%s/resource2", pci);
	  f2 = open(p2, O_RDONLY);
	  if (f2 >= 0) { off_t s2 = lseek(f2, 0, SEEK_END); lseek(f2, 0, SEEK_SET);
	    map2 = (s2 > 0) ? (size_t)s2 : 0;
	    if (map2) { bar2 = mmap(NULL, map2, PROT_READ, MAP_SHARED, f2, 0);
	      if (bar2 == MAP_FAILED) { bar2 = NULL; map2 = 0; } }
	    close(f2); }
	  printf("mapped BAR0 %zu MB, BAR2 %zu MB\n", map>>20, map2>>20); }
	cache_init();

	/* 1. native CLEAR through SUBMIT: fill red, read back centre */
	printf("\n== native clear (SUBMIT/CLEAR) ==\n");
	{
		int ret = clear(0x00ff0000);
		cache_flush(); bar_rgb(W/2, H/2, &r, &g, &b);
		printf("  clear red ret %d, centre %02x%02x%02x\n", ret, r, g, b);
		check(ret == 0 && r == 0xff && g == 0 && b == 0, "clear fills red");
	}
	{
		int ret = clear(0x00003f7f);
		cache_flush(); bar_rgb(W/4, H/4, &r, &g, &b);
		printf("  clear teal ret %d, sample %02x%02x%02x\n", ret, r, g, b);
		check(ret == 0 && r == 0x00 && g == 0x3f && b == 0x7f, "clear fills teal");
	}

	/* 1b. ABI 1.3 render-finished boundary with NO 3D target ever bound.
	 * OPT-IN ("./wc3dtest card pci finish"): the fragment flush/read chain is
	 * only hardware-proved after a DRAW has bound the pbuffer target, so a
	 * cold FINISH is a separate experiment and is kept out of the safe gate. */
	printf("\n== cold render finish (SUBMIT/FINISH + WAIT|RENDER) %s ==\n",
	       (argc > 3 && !strcmp(argv[3], "finish")) ? "" :
	       "[skipped — pass 'finish' to opt in]");
	if (argc > 3 && !strcmp(argv[3], "finish")) {
		uint64_t fin_seq = 0;
		int ret = finish(&fin_seq);
		int wret = ret ? -1 : wait_render(fin_seq, 1000000000ULL);

		printf("  FINISH ret %d seq %llu, WAIT|RENDER ret %d\n",
		       ret, (unsigned long long)fin_seq, wret);
		check(ret == 0 && fin_seq != 0 && wret == 0,
		      "cold FINISH drains fragments and publishes the render fence");
		if (ret) {
			fprintf(stderr, "  *** cold FINISH failed (%s): possible engine fault — sync and REBOOT before further engine ops ***\n",
				strerror(errno));
			exit(2);
		}
	}

	/* 2. native triangle through SUBMIT/DRAW.
	 * OPT-IN only ("./wc3dtest card pci triangle"). Userspace emits ordinary
	 * state/primitive/trailer words only; ABI 1.2 prepends the oracle-verified
	 * privileged bootstrap and private pbuffer target in the kernel. Run only
	 * with nofbdev=1 so a wedge reboots instead of cascading through fbdev. */
	int layout_tri = argc > 3 && !strcmp(argv[3], "layout");
	int bind_small = argc > 3 && !strcmp(argv[3], "bindsmall");
	int try_tri = (argc > 3 &&
		       (!strcmp(argv[3], "triangle") ||
			!strcmp(argv[3], "triangle2") || layout_tri ||
			bind_small));
	int repeat_tri = (argc > 3 && !strcmp(argv[3], "triangle2"));
	printf("\n== native triangle (SUBMIT/DRAW) %s ==\n",
	       try_tri ? "" : "[skipped — pass 'triangle' to opt in; CAN PANIC]");
	if (try_tri && (info.features & DRM_WILDCAT_FEATURE_SUBMIT)) {
		uint32_t sweep_fn = (argc > 4) ? (uint32_t)strtoul(argv[4], NULL, 0) : 0x10;
		int sweep_order = layout_tri ? 3 :
			(argc > 5) ? atoi(argv[5]) : 0;

		if (bind_small) {
			struct drm_wildcat_submit double_buffer = {
				.size = sizeof(double_buffer),
				.op = DRM_WILDCAT_SUBMIT_DOUBLE_BUFFER,
				.flags = DRM_WILDCAT_DOUBLE_BUFFER_ENABLE,
			};
			struct drm_wildcat_target contender_target = {
				.size = sizeof(contender_target),
				.op = DRM_WILDCAT_TARGET_DISPLAY,
			};
			uint64_t clear_seq;
			int bret, contender, cret, dbret;

			check(info.features & DRM_WILDCAT_FEATURE_OFFSCREEN_TARGET,
			      "FEATURE_OFFSCREEN_TARGET advertised");
			bret = bind_target(DRM_WILDCAT_TARGET_OFFSCREEN,
					   256, 128);
			printf("  TARGET OFFSCREEN 256x128 ret %d (errno %d %s)\n",
			       bret, bret ? errno : 0,
			       bret ? strerror(errno) : "-");
			check(bret == 0,
			      "bind a bounded smaller kernel-owned explicit target");
			if (bret)
				exit(3);

			contender = open(card, O_RDWR | O_CLOEXEC);
			errno = 0;
			if (contender >= 0)
				bret = drmIoctl(contender, DRM_IOCTL_WILDCAT_TARGET,
						 &contender_target);
			else
				bret = 0;
			check(contender >= 0 && bret != 0 && errno == EBUSY,
			      "a second file cannot replace the owned target");
			if (contender >= 0)
				close(contender);

			errno = 0;
			dbret = drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT,
					 &double_buffer);
			check(dbret != 0 && errno == EOPNOTSUPP,
			      "double buffering stays isolated from an offscreen target");

			cret = clear_target(0x00202020, &clear_seq);
			printf("  TARGET CLEAR 202020 ret %d seq %llu (errno %d %s)\n",
			       cret, (unsigned long long)clear_seq,
			       cret ? errno : 0, cret ? strerror(errno) : "-");
			check(cret == 0 && clear_seq != 0,
			      "typed 3D CLEAR follows the bounded offscreen target");
			if (cret)
				exit(3);
			W = 256;
			H = 128;
		}
		if (!bind_small)
			clear(0x00202020);		/* dark background */
		printf("  config: exec_fn=0x%x vertex_order=%d\n", sweep_fn, sweep_order);
		build_triangle(sweep_fn, sweep_order);
		if (layout_tri)
			printf("  layout stream: %u words, %u entries\n", ncmd,
			       nent);
		else
			dump_stream();
		{
			struct drm_wildcat_submit s = { .size = sizeof(s),
				.op = DRM_WILDCAT_SUBMIT_DRAW,
				.commands = (uintptr_t)pack_cmd_le(),
				.command_words = ncmd,
				.num_entries = nent, .entries = (uintptr_t)ent };
			/* The ABI 1.2 DRAW target is a private tiled pbuffer and may not
			 * decode through either CPU aperture. These scans are observations,
			 * not the rendering verdict; use kernel readback_probe=1 for an
			 * actual pbuffer pixel. */
			const size_t STEP = 8 * 4;		/* sample every 8 px */
			uint8_t *snap0 = malloc(map / STEP * 3);
			uint8_t *snap2 = (bar2 && map2) ? malloc(map2 / STEP * 3) : NULL;
			size_t ch0 = 0, ch2 = 0;
			int ret, draw_errno;
			cache_flush();
			if (snap0) bar_snapshot(bar0, map, STEP, snap0);
			if (snap2) bar_snapshot(bar2, map2, STEP, snap2);
			ret = submit_wait(&s);
			draw_errno = ret ? errno : 0;
			printf("  DRAW ret %d (errno %d %s) seq %llu\n", ret, draw_errno,
			       draw_errno ? strerror(draw_errno) : "-",
			       (unsigned long long)s.out_sequence);
			cache_flush();
			if (snap0) ch0 = bar_diff(bar0, map, STEP, snap0, "BAR0");
			if (snap2) ch2 = bar_diff(bar2, map2, STEP, snap2, "BAR2");
			free(snap0); free(snap2);
			printf("  CPU-visible aperture changes: %zu%s\n", ch0 + ch2,
			       ch0 + ch2 ? "" :
			       " (expected to be inconclusive for the private pbuffer)");
			check(ret == 0, "DRAW accepted + source DMA consumed");
			/* WEDGE GUARD: a non-zero DRAW means the engine timed out /
			 * wedged. Do NOT issue any further engine op (a CLEAR/modeset
			 * into a wedged engine is the fatal Cheetah-bus-error cascade).
			 * Bail immediately with a distinct code so the caller reboots. */
			/* A validator/argument rejection (EINVAL/EPERM/ENOENT) never
			 * reaches the engine — safe to retry in the same boot. Only a
			 * timeout means the engine actually wedged. */
			if (ret && (draw_errno == EINVAL || draw_errno == EPERM ||
				    draw_errno == ENOENT || draw_errno == EOPNOTSUPP)) {
				fprintf(stderr, "  *** REJECTED by the kernel validator (%s) — engine untouched, safe to retry ***\n",
					strerror(draw_errno));
				exit(3);
			}
			if (ret) {
				fprintf(stderr, "  *** WEDGE (DRAW ret %d, %s): engine dead — REBOOT before any further engine op ***\n",
					ret, strerror(draw_errno));
				exit(2);
			}
			/* The two fences must be distinct: source-DMA consumption
			 * (already proved by submit_wait above) must NOT advance the
			 * render-finished point; only FINISH may. */
			{
				uint64_t draw_seq = s.out_sequence, fin_seq = 0;
				int early = wait_render(draw_seq, 0);
				int fret, wret;

				printf("  WAIT|RENDER before FINISH: ret %d (errno %d %s)\n",
				       early, early ? errno : 0,
				       early ? strerror(errno) : "-");
				check(early != 0,
				      "DMA consumption does not advance the render fence");
				fret = finish(&fin_seq);
				wret = fret ? -1 :
				       wait_render(fin_seq, 1000000000ULL);
				printf("  FINISH ret %d seq %llu (draw seq %llu), WAIT|RENDER ret %d\n",
				       fret, (unsigned long long)fin_seq,
				       (unsigned long long)draw_seq, wret);
				check(fret == 0 && fin_seq >= draw_seq && wret == 0,
				      "FINISH drains the triangle and publishes its render fence");
				if (fret) {
					fprintf(stderr, "  *** post-DRAW FINISH failed (%s): sync and REBOOT before further engine ops ***\n",
						strerror(errno));
					exit(2);
				}
				if (bind_small) {
					uint32_t pixels[16 * 8];
					unsigned mismatch = 0, p;
					int rbret;

					errno = 0;
					rbret = readback_target(0, 0, 16, 8, 0,
								 pixels);
					printf("  TARGET READBACK 16x8@0,0 ret %d "
					       "(errno %d %s) first %08x\n",
					       rbret, rbret ? errno : 0,
					       rbret ? strerror(errno) : "-",
					       rbret ? 0 : pixels[0]);
					check(rbret == 0,
					      "ordered color READBACK serves the owned explicit target");
					if (!rbret) {
						for (p = 0; p < 16 * 8; p++)
							if ((pixels[p] & 0x00ffffff) !=
							    0x00202020)
								mismatch++;
					}
					check(!rbret && mismatch == 0,
					      "off-triangle pixels retain the typed clear color");

					errno = 0;
					rbret = readback_target(0, 0, 1, 1,
								 DRM_WILDCAT_READBACK_DEPTH,
								 pixels);
					check(rbret != 0 && errno == EOPNOTSUPP,
					      "depth readback stays isolated from an explicit color target");
				}
				if (layout_tri)
					check(bar_layout_report(map) == 0,
					      "non-zero target tile/row/component layout is fully decoded");
				/* Present the frame.  On a display target this is
				 * the drain; nothing is copied or flipped. */
				{
					struct drm_wildcat_submit sw = {
						.size = sizeof(sw),
						.op = DRM_WILDCAT_SUBMIT_SWAP };
					int sret = drmIoctl(fd,
						DRM_IOCTL_WILDCAT_SUBMIT, &sw);
					int swret = sret ? -1 :
						wait_render(sw.out_sequence,
							    1000000000ULL);

					printf("  SWAP ret %d seq %llu, WAIT|RENDER ret %d\n",
					       sret,
					       (unsigned long long)sw.out_sequence,
					       swret);
					check(sret == 0 &&
					      sw.out_sequence >= draw_seq,
					      "SWAP presents and orders the frame");
				}
			}
			if (repeat_tri) {
				/*
				 * Same userspace object and context, no intervening
				 * modeset: this must take the kernel's 46-word
				 * later-submit prefix rather than the 1871-word virgin
				 * bootstrap.
				 */
				s.out_sequence = 0;
				ret = submit_wait(&s);
				draw_errno = ret ? errno : 0;
				printf("  DRAW2 ret %d (errno %d %s) seq %llu\n",
				       ret, draw_errno,
				       draw_errno ? strerror(draw_errno) : "-",
				       (unsigned long long)s.out_sequence);
				check(ret == 0,
				      "DRAW2 accepted + later-prefix DMA consumed");
				if (ret && (draw_errno == EINVAL ||
					    draw_errno == EPERM ||
					    draw_errno == ENOENT ||
					    draw_errno == EOPNOTSUPP)) {
					fprintf(stderr, "  *** DRAW2 REJECTED by the kernel validator (%s) — engine untouched, safe to retry ***\n",
						strerror(draw_errno));
					exit(3);
				}
				if (ret) {
					fprintf(stderr, "  *** DRAW2 WEDGE (ret %d, %s): engine dead — REBOOT before any further engine op ***\n",
						ret, strerror(draw_errno));
					exit(2);
				}
			}
		}
		if (bind_small) {
			int bret = bind_target(DRM_WILDCAT_TARGET_DISPLAY, 0, 0);

			printf("  TARGET DISPLAY ret %d (errno %d %s)\n", bret,
			       bret ? errno : 0, bret ? strerror(errno) : "-");
			check(bret == 0, "restore the display target");
			W = display_w;
			H = display_h;
		}
	} else {
		printf("  skipped (FEATURE_SUBMIT not set)\n");
	}

	/* 3. negative validation */
	printf("\n== negative validation (all must be rejected) ==\n");
	{
		struct drm_wildcat_submit s;
		int ret;

		s = (struct drm_wildcat_submit){ .size = 4, .op = DRM_WILDCAT_SUBMIT_CLEAR };
		check(drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &s) != 0, "reject bad size");
		s = (struct drm_wildcat_submit){ .size = sizeof(s), .op = DRM_WILDCAT_SUBMIT_CLEAR, .flags = 1 };
		check(drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &s) != 0, "reject nonzero flags");
		s = (struct drm_wildcat_submit){ .size = sizeof(s), .op = 99 };
		check(drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &s) != 0, "reject bad op");
		s = (struct drm_wildcat_submit){ .size = sizeof(s), .op = DRM_WILDCAT_SUBMIT_CLEAR,
			.commands = (uintptr_t)cmd_le };
		check(drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &s) != 0, "reject commands set on CLEAR");
		s = (struct drm_wildcat_submit){ .size = sizeof(s), .op = DRM_WILDCAT_SUBMIT_DRAW,
			.commands = (uintptr_t)cmd_le, .command_words = 0xffffff, .num_entries = 1,
			.entries = (uintptr_t)ent };
		check(drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &s) != 0, "reject oversized command_words");
		/*
		 * ABI 1.28 replaced the command BO with a pointer, so the three
		 * things that can be wrong with it are: absent, not word-aligned,
		 * and not readable.  The last one must come back EFAULT from
		 * copy_from_user rather than crashing the kernel, which is the
		 * property that makes a user pointer safe to accept here.
		 */
		s = (struct drm_wildcat_submit){ .size = sizeof(s), .op = DRM_WILDCAT_SUBMIT_DRAW,
			.command_words = 8, .num_entries = 1, .entries = (uintptr_t)ent };
		check(drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &s) != 0, "reject null commands pointer");
		s = (struct drm_wildcat_submit){ .size = sizeof(s), .op = DRM_WILDCAT_SUBMIT_DRAW,
			.commands = (uintptr_t)cmd_le + 1, .command_words = 8, .num_entries = 1,
			.entries = (uintptr_t)ent };
		check(drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &s) != 0, "reject misaligned commands pointer");
		s = (struct drm_wildcat_submit){ .size = sizeof(s), .op = DRM_WILDCAT_SUBMIT_DRAW,
			.commands = 0x1000, .command_words = 8, .num_entries = 1,
			.entries = (uintptr_t)ent };
		errno = 0;
		ret = drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &s);
		check(ret != 0 && errno == EFAULT, "reject unreadable commands pointer with EFAULT");
		/* ABI 1.3 surface */
		s = (struct drm_wildcat_submit){ .size = sizeof(s),
			.op = DRM_WILDCAT_SUBMIT_FINISH, .clear_color = 1 };
		check(drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &s) != 0,
		      "reject clear_color set on FINISH");
		s = (struct drm_wildcat_submit){ .size = sizeof(s),
			.op = DRM_WILDCAT_SUBMIT_FINISH, .commands = (uintptr_t)cmd_le };
		check(drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &s) != 0,
		      "reject commands set on FINISH");
		{
			struct drm_wildcat_wait w = { .size = sizeof(w),
				.flags = ~DRM_WILDCAT_WAIT_RENDER, .sequence = 0 };
			check(drmIoctl(fd, DRM_IOCTL_WILDCAT_WAIT, &w) != 0,
			      "reject unknown WAIT flags");
		}
		if (info.abi_minor >= 36) {
			struct drm_wildcat_target target;

			target = (struct drm_wildcat_target) {
				.size = 4, .op = DRM_WILDCAT_TARGET_DISPLAY };
			check(drmIoctl(fd, DRM_IOCTL_WILDCAT_TARGET, &target) != 0,
			      "reject bad TARGET size");
			target = (struct drm_wildcat_target) {
				.size = sizeof(target),
				.op = DRM_WILDCAT_TARGET_DISPLAY, .width = 1 };
			check(drmIoctl(fd, DRM_IOCTL_WILDCAT_TARGET, &target) != 0,
			      "reject dimensions on DISPLAY target");
			target = (struct drm_wildcat_target) {
				.size = sizeof(target),
				.op = DRM_WILDCAT_TARGET_OFFSCREEN };
			check(drmIoctl(fd, DRM_IOCTL_WILDCAT_TARGET, &target) != 0,
			      "reject zero-sized OFFSCREEN target");
			target = (struct drm_wildcat_target) {
				.size = sizeof(target),
				.op = DRM_WILDCAT_TARGET_OFFSCREEN,
				.width = display_w + 1, .height = display_h };
			check(drmIoctl(fd, DRM_IOCTL_WILDCAT_TARGET, &target) != 0,
			      "reject OFFSCREEN target beyond display bounds");
			target = (struct drm_wildcat_target) {
				.size = sizeof(target), .op = 99 };
			check(drmIoctl(fd, DRM_IOCTL_WILDCAT_TARGET, &target) != 0,
			      "reject unknown TARGET op");
		}
	}

	printf("\n== summary: %d passed, %d failed ==\n", pass_count, fail_count);
	munmap((void *)bar0, map);
	drmModeFreeConnector(conn);
	drmModeFreeResources(res);
	close(fd);
	return fail_count ? 1 : 0;
}
