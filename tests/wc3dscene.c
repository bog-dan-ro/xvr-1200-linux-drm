// SPDX-License-Identifier: MIT
/*
 * wc3dscene -- how fast is the geometry engine, on a Quake-3-shaped workload?
 *
 * Goes straight to the DRM ABI: no Mesa, no X, no game.  So this measures the
 * HARDWARE, not our CPU path -- which matters, because the profile
 * (docs/15-testing-and-instruments.md section 15.11) showed 79.9% of an ioquake3 frame is
 * CPU work and told us almost nothing about what the GPU can do.
 *
 * The headline comparison, now that wc3dmvp proved execution function 0x10
 * applies the 0x1d000010 matrix and the hardware does the perspective divide:
 *
 *   -m pre    pre-transformed NDC vertices + identity matrix   (what we ship)
 *   -m hwtl   object-space vertices + the real MVP             (hardware T&L)
 *
 * Both modes transform by the SAME matrix -- `pre` just does it on the CPU
 * first -- so both rasterise identical pixels.  The difference is what moving
 * transform onto the geometry engine actually costs or saves.
 *
 * Also yields the two numbers the performance record lists as never
 * measured: fill rate (few large triangles) and triangle rate (many small
 * ones), against the Wildcat 4 spec of 400 MPixel/s and 35.1 Mtri/s.
 *
 * Needs DRM master: stop X.  Run it under benchlock.sh.
 *
 *   gcc -O2 -Wall -I/usr/include/libdrm -o wc3dscene wc3dscene.c -ldrm -lm
 *   ./wc3dscene [-t tris] [-s size] [-m pre|hwtl] [-a] [-A] [-R]
 *               [-Q depth] [-d /dev/dri/card0]
 */
#define _GNU_SOURCE
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <sys/mman.h>

#include <xf86drm.h>
#include <xf86drmMode.h>

#include "../wildcat_bar_guard.h"

#include "../wildcat_drm.h"

#define MAX_WORDS	(1u << 20)	/* 4 MB of command words */
#define VERTS_PER_PRIM	510u		/* WC3C_MAX_PRIM_TRI_VERTICES */
#define RGB_FLOATS_PER_VERT	6u	/* r,g,b,x,y,z (IVA 0x70003400) */
#define RGBA_FLOATS_PER_VERT	7u	/* r,g,b,a,x,y,z (IVA 0x70004400) */

static int fd;
static unsigned W, H;
/* -a adds an alpha float to every vertex without changing the triangle count.
 * This distinguishes a byte-rate limit from a fixed per-triangle cost. */
static int rgba;
/* -A uses SPARC's primary-little ASI on the destination store, fusing the
 * required byte reversal with the write instead of calling __bswapsi2. */
static int asi_swap;
/* -c: GL backface culling (cull BACK, front CCW), which is what the Mesa
 * driver now emits whenever the application enables GL_CULL_FACE.  It changes
 * three state words AND the vertex execution function -- 0x1a instead of 0x10,
 * __TC3VertexFunctionTable[8] -- so it is the one part of the shipped hardware
 * T&L configuration this benchmark could not otherwise reach. */
static int cull;
static uint32_t *cmd;
static uint32_t ncmd;
static struct drm_wildcat_cmd_entry ent[DRM_WILDCAT_SUBMIT_MAX_ENTRIES];
static uint32_t nent;

static void emit(uint32_t w) { if (ncmd < MAX_WORDS) cmd[ncmd++] = w; }
static void emit_f(float f) { union { float f; uint32_t u; } u; u.f = f; emit(u.u); }
static void begin_entry(uint32_t t)
{
	ent[nent].type = t; ent[nent].offset_words = ncmd; ent[nent].flags = 0;
}
static void end_entry(void) { ent[nent].words = ncmd - ent[nent].offset_words; nent++; }

static double now_s(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* ---- scene ---------------------------------------------------------------- */

struct tri { float v[3][6]; };		/* per vertex: r,g,b,x,y,z (object space) */
static struct tri *scene;
static unsigned ntris;
static unsigned long behind_total;	/* vertices not safely in front of the eye */
/* -F N: N viewport-filling quads instead of the random scene.  See build_fill_scene. */
static unsigned fill_quads;
/*
 * -X: sum the EXACT viewport-clipped area instead of raw triangle area.
 *
 * Off by default, and that default is not laziness.  The clip runs per triangle
 * inside the timed build, and it is far heavier than the one cross product it
 * replaces: turning it on at 3400 triangles took CPU build from 33% to 74.7% of
 * the frame and the reported rate from 0.899 to 0.372 Mtri/s -- the benchmark
 * was timing its own accounting.  So the cheap unclipped sum stays the default,
 * which also keeps every historical number comparable, and -X is for when an
 * honest pixel count from the random scene is what you actually want.
 *
 * The fill-rate figure does not need either: -F knows its area analytically.
 */
static int exact_area;
/*
 * -C: draw the -F scene once and verify the pixels, instead of timing anything.
 *
 * This is what makes the fill benchmark promotable to the regression suite: a
 * rate is only meaningful if the rasteriser really covered the viewport, and
 * "it ran without an error" does not show that.  Each quad gets a distinct
 * colour, so after N quads every pixel must be quad N-1's colour -- which is
 * checked straight out of the BAR0 aperture, needing no engine operation and no
 * readback ioctl.
 */
static int check_only;
/*
 * -S: present every frame -- enable double buffering, and end each frame with
 * SUBMIT_SWAP instead of stopping at the render-finished point.
 *
 * Without this the probe draws and drains but never presents, so it never
 * executes the kernel's swap path at all.  That path is where the vertical
 * blanking wait lives, and the Quake III profile put
 * wc_vblank_window_open() plus the udelay() it calls at 13.6% of a frame --
 * invisible here, because a non-presenting probe cannot reach it.
 *
 * Measuring it through Quake III means measuring it through Mesa, the DDX and
 * the game.  This flag gives the same path with none of them: the swap cost,
 * alone, straight through the DRM ABI.
 */
static int do_swap;
static double swap_ioctl_ns;

#define BAR0_RES "/sys/bus/pci/devices/0003:00:02.0/resource0"

/* Colour of quad q, exactly as build_fill_scene() generates it. */
static void fill_quad_rgb(unsigned q, uint8_t rgb[3])
{
	rgb[0] = (uint8_t)(((q * 7) % 16) / 15.0f * 255.0f + 0.5f);
	rgb[1] = (uint8_t)(((q * 5) % 16) / 15.0f * 255.0f + 0.5f);
	rgb[2] = (uint8_t)(((q * 3) % 16) / 15.0f * 255.0f + 0.5f);
}

static unsigned next_pow2(unsigned v)
{
	unsigned n = 1;

	while (n < v)
		n <<= 1;
	return n;
}

/* One aperture pixel as R,G,B (bytes ascending are R,G,B,X). */
static void read_px(const uint8_t *px, unsigned stride_px, unsigned x,
		    unsigned y, uint8_t out[3])
{
	wc_bar_check();
	const volatile uint8_t *p = px + ((size_t)y * stride_px + x) * 4;

	out[0] = p[0];
	out[1] = p[1];
	out[2] = p[2];
}

static int px_is(const uint8_t got[3], const uint8_t want[3])
{
	return got[0] == want[0] && got[1] == want[1] && got[2] == want[2];
}

/*
 * Explain the FIRST bad sample instead of just naming it.
 *
 * Three different faults look identical from a single read and have opposite
 * fixes, so the diagnosis has to be captured when it fires -- this failure has
 * historically been 2 runs in 12 and would not reproduce for a whole session
 * afterwards (docs/11-textures.md section 11.11 step 1).
 *
 *   RE-READ DIFFERS       the first read raced the write.  This host has shown
 *                         BAR0 read-coherency problems before; wc3dtexdraw
 *                         carries the same diagnostic.  Then the ordering bug
 *                         is in the TEST, not the driver.
 *   STABLE, == the clear  the rasteriser genuinely never wrote the pixel.  Its
 *                         position says where: x = 0 is the first column of
 *                         Cougar 0's half of the column-split target, and
 *                         x = W/2 the first column of Cougar 1's.
 *   STABLE, something else  somebody overwrote it after the draw.  A framebuffer
 *                         console flush used to do exactly this -- fbcon shares
 *                         IMAGE0 and its damage worker had no ownership test --
 *                         which is why wildcat_fb_dirty now drops console damage
 *                         while a DRM master owns the scanout.  Console pixels
 *                         here mean that guard is missing or bypassed.
 *
 * The sweeps say whether the miss is one pixel, a whole column (a per-Cougar
 * edge), or a whole row (a stride or scissor edge).
 */
static void explain_bad_pixel(const uint8_t *px, unsigned stride_px,
			      unsigned bx, unsigned by, const uint8_t want[3])
{
	uint8_t first[3], again[3], c[3];
	unsigned x, y, col_bad = 0, row_bad = 0, shown;

	read_px(px, stride_px, bx, by, first);
	read_px(px, stride_px, bx, by, again);
	printf("  DIAG (%u,%u): first read %u,%u,%u  re-read %u,%u,%u -- %s\n",
	       bx, by, first[0], first[1], first[2], again[0], again[1],
	       again[2],
	       !px_is(first, again) ? "UNSTABLE: the aperture read raced the "
				      "write, fix the test's ordering" :
	       px_is(again, want) ? "now CORRECT: the first read was early" :
	       (!again[0] && !again[1] && !again[2]) ?
			"STABLE and the CLEAR colour: the pixel was never "
			"written" :
			"STABLE and neither the clear nor the fill: something "
			"overwrote it after the draw");

	printf("  DIAG neighbourhood (x %u..%u, y %u..%u), '.' = correct:\n",
	       bx, bx + 7, by, by + 3);
	for (y = by; y < by + 4 && y < H; y++) {
		printf("    y=%-5u", y);
		for (x = bx; x < bx + 8 && x < W; x++) {
			read_px(px, stride_px, x, y, c);
			if (px_is(c, want))
				printf("  .        ");
			else
				printf("  %3u,%3u,%3u", c[0], c[1], c[2]);
		}
		printf("\n");
	}

	for (y = 0; y < H; y++) {
		read_px(px, stride_px, bx, y, c);
		col_bad += !px_is(c, want);
	}
	for (x = 0; x < W; x++) {
		read_px(px, stride_px, x, by, c);
		row_bad += !px_is(c, want);
	}
	printf("  DIAG column x=%u: %u/%u rows wrong;  row y=%u: %u/%u columns "
	       "wrong\n", bx, col_bad, H, by, row_bad, W);

	/* The other Cougar's first column, for the same row and for its own
	 * whole column: a column-split artefact is symmetric, a one-off is not. */
	shown = W / 2;
	read_px(px, stride_px, shown, by, c);
	col_bad = 0;
	for (y = 0; y < H; y++) {
		uint8_t v[3];

		read_px(px, stride_px, shown, y, v);
		col_bad += !px_is(v, want);
	}
	printf("  DIAG Cougar 1 first column x=%u: (%u,%u)=%u,%u,%u, %u/%u "
	       "rows wrong\n", shown, shown, by, c[0], c[1], c[2], col_bad, H);
}

/*
 * Verify every sampled pixel of IMAGE0 is the last quad's colour.  Returns 0 on
 * success.  Samples a lattice rather than the whole frame: a fill that missed
 * an edge, a corner or a scanline stride shows up immediately, and reading
 * 2 MB over an 11.7 MB/s aperture would otherwise dominate the test.
 */
static int check_fill_image(unsigned quads)
{
	unsigned stride_px = next_pow2(W);
	size_t span = (size_t)stride_px * H * 4;
	uint8_t want[3], *px;
	unsigned x, y, bad = 0;
	int rfd;

	fill_quad_rgb(quads - 1, want);
	rfd = open(BAR0_RES, O_RDONLY | O_CLOEXEC);
	if (rfd < 0) { perror(BAR0_RES); return 1; }
	px = mmap(NULL, span, PROT_READ, MAP_SHARED, rfd, 0);
	close(rfd);
	if (px == MAP_FAILED) { perror("mmap BAR0"); return 1; }

	for (y = 0; y < H; y += 97)
		for (x = 0; x < W; x += 89) {
			const uint8_t *p = px + ((size_t)y * stride_px + x) * 4;

			/* Bytes ascending in the aperture are R,G,B,X. */
			if (p[0] == want[0] && p[1] == want[1] &&
			    p[2] == want[2])
				continue;
			if (bad < 4)
				printf("  FAIL at (%u,%u): got %u,%u,%u "
				       "want %u,%u,%u\n", x, y, p[0], p[1],
				       p[2], want[0], want[1], want[2]);
			/* Diagnose the first one only: the sweeps it runs are
			 * a whole column and a whole row of aperture reads. */
			if (!bad)
				explain_bad_pixel(px, stride_px, x, y, want);
			bad++;
		}
	/* The four exact corners matter most -- they are where a viewport or
	 * scissor that is one pixel short shows up. */
	{
		const struct { unsigned x, y; } c[4] = {
			{ 0, 0 }, { W - 1, 0 }, { 0, H - 1 }, { W - 1, H - 1 }
		};
		unsigned i;

		for (i = 0; i < 4; i++) {
			const uint8_t *p = px + ((size_t)c[i].y * stride_px +
						 c[i].x) * 4;

			if (p[0] != want[0] || p[1] != want[1] ||
			    p[2] != want[2]) {
				printf("  FAIL at corner (%u,%u): got "
				       "%u,%u,%u want %u,%u,%u\n", c[i].x,
				       c[i].y, p[0], p[1], p[2], want[0],
				       want[1], want[2]);
				if (!bad)
					explain_bad_pixel(px, stride_px,
							  c[i].x, c[i].y,
							  want);
				bad++;
			}
		}
	}
	munmap(px, span);
	if (bad) {
		printf("FAIL: %u sampled pixels are not quad %u's colour "
		       "(%u,%u,%u)\n", bad, quads - 1, want[0], want[1],
		       want[2]);
		return 1;
	}
	printf("PASS: %ux%u fully covered by %u viewport quads; every sample "
	       "is quad %u's colour (%u,%u,%u)\n", W, H, quads, quads - 1,
	       want[0], want[1], want[2]);
	return 0;
}

static uint64_t rng_s = 0x2545f4914f6cdd1dull;
static double rnd(void)			/* deterministic, in [0,1) */
{
	rng_s ^= rng_s << 13; rng_s ^= rng_s >> 7; rng_s ^= rng_s << 17;
	return (double)((rng_s >> 11) & 0xffffffffu) / 4294967296.0;
}

/*
 * A Quake-3-shaped workload: many small independent triangles spread through a
 * view volume, not one big fan.  `size` is the triangle's extent in object
 * space; small values measure triangle rate, large values measure fill rate.
 */
static void build_scene(unsigned n, float size)
{
	unsigned i, v;

	scene = calloc(n, sizeof(*scene));
	ntris = n;
	for (i = 0; i < n; i++) {
		float cx = (float)(rnd() * 4.0 - 2.0);
		float cy = (float)(rnd() * 3.0 - 1.5);
		float cz = (float)(rnd() * 4.0 - 2.0);	/* -2 .. +2, centred */

		for (v = 0; v < 3; v++) {
			scene[i].v[v][0] = (float)rnd();
			scene[i].v[v][1] = (float)rnd();
			scene[i].v[v][2] = (float)rnd();
			scene[i].v[v][3] = cx + (float)((rnd() - 0.5) * 2.0) * size;
			scene[i].v[v][4] = cy + (float)((rnd() - 0.5) * 2.0) * size;
			scene[i].v[v][5] = cz;
		}
	}
}

/*
 * -F N: the fill-rate scene.  N quads, each two triangles, each covering the
 * WHOLE viewport exactly, in NDC with an identity transform.
 *
 * The random scene above cannot measure fill rate honestly: its triangles run
 * off the edges, so the summed screen-space area over-counts the pixels the
 * rasteriser actually writes, and the 341.6 MPixel/s of
 * docs/15-testing-and-instruments.md section 15.11 is explicitly only an upper bound.
 * Here every pixel of every triangle is on-screen, so the covered area is
 * exactly N * W * H with nothing to estimate -- the two triangles tile the
 * viewport across the shared diagonal, and a fill rule can disagree only along
 * that one line (about 1280 of 921600 pixels at 720p).
 *
 * N is the overdraw depth, and sweeping it is the point: the per-frame cost is
 * (fixed submit/wait/finish overhead) + N * (cost of one screenful), so the
 * SLOPE over N is the fill rate with the fixed overhead differentiated away.
 * A single N cannot separate the two and always under-reports.
 */
static void build_fill_scene(unsigned quads)
{
	/* CCW in NDC; z = 0 puts them mid-frustum, w = 1 under identity. */
	static const float corner[2][3][2] = {
		{ { -1.0f, -1.0f }, {  1.0f, -1.0f }, {  1.0f,  1.0f } },
		{ { -1.0f, -1.0f }, {  1.0f,  1.0f }, { -1.0f,  1.0f } },
	};
	unsigned q, t, v;

	ntris = quads * 2;
	scene = calloc(ntris, sizeof(*scene));
	for (q = 0; q < quads; q++)
		for (t = 0; t < 2; t++) {
			struct tri *tr = &scene[q * 2 + t];

			for (v = 0; v < 3; v++) {
				/* A distinct colour per layer, so a frame grab
				 * shows which quad landed on top. */
				tr->v[v][0] = (float)((q * 7) % 16) / 15.0f;
				tr->v[v][1] = (float)((q * 5) % 16) / 15.0f;
				tr->v[v][2] = (float)((q * 3) % 16) / 15.0f;
				tr->v[v][3] = corner[t][v][0];
				tr->v[v][4] = corner[t][v][1];
				tr->v[v][5] = 0.0f;
			}
		}
}

/* row-major, column-vector: v' = M * v, exactly the convention wc3dmvp proved */
static void mat_mul(float r[16], const float a[16], const float b[16])
{
	int i, j, k;

	for (i = 0; i < 4; i++)
		for (j = 0; j < 4; j++) {
			float s = 0;

			for (k = 0; k < 4; k++) s += a[i * 4 + k] * b[k * 4 + j];
			r[i * 4 + j] = s;
		}
}

static void mat_identity(float m[16])
{
	int i;

	for (i = 0; i < 16; i++) m[i] = (i % 5) == 0 ? 1.0f : 0.0f;
}

/* symmetric perspective frustum, row-major */
static void mat_perspective(float m[16], float fovy_deg, float aspect,
			    float zn, float zf)
{
	float f = 1.0f / tanf(fovy_deg * 3.14159265f / 360.0f);

	memset(m, 0, 16 * sizeof(float));
	m[0] = f / aspect;
	m[5] = f;
	m[10] = (zf + zn) / (zn - zf);
	m[11] = 2.0f * zf * zn / (zn - zf);
	m[14] = -1.0f;
}

static void mat_translate(float m[16], float x, float y, float z)
{
	mat_identity(m);
	m[3] = x; m[7] = y; m[11] = z;
}

static void mat_rotate_y(float m[16], float a)
{
	mat_identity(m);
	m[0] = cosf(a);  m[2] = sinf(a);
	m[8] = -sinf(a); m[10] = cosf(a);
}

/* ---- stream --------------------------------------------------------------- */

static void emit_state(const float mvp[16])
{
	float xscale = (float)W * 0.5f;
	float yscale = (float)H * 0.5f;
	float zscale = (float)(0.5 * 4294967040.0);	/* RHEL3 dwDepthMaxValue */
	int i;

	begin_entry(DRM_WILDCAT_CMD_STATE_TRANSFORM);
	emit(0x1d000010);
	for (i = 0; i < 16; i++) emit_f(mvp[i]);
	end_entry();

	begin_entry(DRM_WILDCAT_CMD_STATE_VIEWPORT);
	emit(0x10808006);
	emit_f(xscale); emit_f((float)((double)xscale + 4096.005));
	emit_f(yscale); emit_f((float)((double)yscale + 4096.005));
	emit_f(zscale); emit_f(zscale);
	emit(0x0040000b); emit(0x5b000002); emit(0x5a000000);
	emit(0x61000006); emit(0xfffffc00); emit(0xfffffc00);
	emit(0x64000001); emit((H - 1) << 16);
	emit(0x61000001); emit(0x80201000);
	emit(0x5a000001); emit(0x5b000001);
	end_entry();

	begin_entry(DRM_WILDCAT_CMD_STATE_CLIPCULL);
	emit(0x1c010001); emit(0x000000da); end_entry();
	begin_entry(DRM_WILDCAT_CMD_STATE_CLIPCULL);
	emit(0x1c012801); emit(cull ? 0x408150f8 : 0x00000000); end_entry();
	begin_entry(DRM_WILDCAT_CMD_STATE_RASTER);
	emit(0x1c811003); emit(0x000000d0);
	emit(cull ? 0x000000d3 : 0x000000d1);
	emit(cull ? 0x000000d3 : 0x000000d1);
	end_entry();
	begin_entry(DRM_WILDCAT_CMD_STATE_CLIPCULL);
	emit(0x1c014001); emit(cull ? 0x000000d8 : 0x00000048); end_entry();
	begin_entry(DRM_WILDCAT_CMD_STATE_CLIPCULL);
	emit(0x1c01d801); emit(0x00000000); end_entry();
	begin_entry(DRM_WILDCAT_CMD_STATE_RASTER);
	emit(0x1c41c002); emit(0x00000000); emit(0x00000000); end_entry();
	begin_entry(DRM_WILDCAT_CMD_STATE_RASTER);
	emit(0x1c421002); emit(0x3f000000); emit(0x0000000c); end_entry();
	begin_entry(DRM_WILDCAT_CMD_STATE_VMODES);
	emit(0x1080b005);
	emit(rgba ? 0x2000c302 : 0x20004302);
	emit(rgba ? 0x2000c302 : 0x20004302);
	emit(rgba ? 0x2000c302 : 0x20004302);
	emit(rgba ? 0x2000c302 : 0x20004302);
	emit(rgba ? 0x2000c300 : 0x20004300);
	end_entry();
	begin_entry(DRM_WILDCAT_CMD_STATE_CLIPCULL);
	emit(0x1c016801); emit(0x000000bc); end_entry();
	begin_entry(DRM_WILDCAT_CMD_STATE_RASTER);
	emit(0x1c40e002); emit(0x000000b4); emit(0x000000b4); end_entry();
	begin_entry(DRM_WILDCAT_CMD_STATE_RASTER);
	emit(0x1c40f002); emit(0x0000008f); emit(0x0000008f); end_entry();
	begin_entry(DRM_WILDCAT_CMD_STATE_CLIPCULL);
	emit(0x1c01d001); emit(0x0000001a); end_entry();
	begin_entry(DRM_WILDCAT_CMD_STATE_RASTER);
	emit(0x1c413002); emit(0x000000c4); emit(0x000000c4); end_entry();
}

static void emit_trailer(void)
{
	begin_entry(DRM_WILDCAT_CMD_FLUSH_TRAILER);
	emit(0x00400006); emit(0x5b000002); emit(0x5a000000); emit(0x63800000);
	emit(0x00000000); emit(0x5a000001); emit(0x5b000001);
	end_entry();
}

/*
 * The area of a screen-space triangle CLIPPED to the viewport, i.e. the pixels
 * the rasteriser actually writes.
 *
 * Summing raw triangle area over-counts every triangle that leaves the screen,
 * which is why the earlier fill-rate figure could only be quoted as an upper
 * bound.  Sutherland-Hodgman against the four edges of [0,W]x[0,H] keeps that
 * exact: the input is convex, so the clipped polygon is convex and at most 7
 * vertices, and the shoelace formula then gives its area with no estimate in
 * it.  Pixel centres versus geometric area still differ by roughly half the
 * perimeter, which matters for tiny triangles -- so this is used for the
 * fill-rate figure, where triangles are large, and -F removes even that.
 */
static double clipped_area(const float sx[3], const float sy[3])
{
	double px[8], py[8], qx[8], qy[8], a = 0;
	int n = 3, m, i, e;

	for (i = 0; i < 3; i++) { px[i] = sx[i]; py[i] = sy[i]; }

	for (e = 0; e < 4; e++) {
		double lim = (e == 0 || e == 2) ? 0.0 : (e == 1 ? W : H);
		int j;

		m = 0;
		for (i = 0; i < n; i++) {
			double cx = px[i], cy = py[i];
			double dx, dy, in_c, in_p, t;

			j = (i + n - 1) % n;
			dx = px[j]; dy = py[j];
			/* signed distance, positive = inside the half-plane */
			switch (e) {
			case 0:  in_c = cx - lim; in_p = dx - lim; break;
			case 1:  in_c = lim - cx; in_p = lim - dx; break;
			case 2:  in_c = cy - lim; in_p = dy - lim; break;
			default: in_c = lim - cy; in_p = lim - dy; break;
			}
			if ((in_c >= 0) != (in_p >= 0)) {
				t = in_p / (in_p - in_c);
				qx[m] = dx + t * (cx - dx);
				qy[m] = dy + t * (cy - dy);
				m++;
			}
			if (in_c >= 0) { qx[m] = cx; qy[m] = cy; m++; }
		}
		n = m;
		for (i = 0; i < n; i++) { px[i] = qx[i]; py[i] = qy[i]; }
		if (n < 3) return 0.0;
	}

	for (i = 0; i < n; i++) {
		int j = (i + 1) % n;

		a += px[i] * py[j] - px[j] * py[i];
	}
	return fabs(a) * 0.5;
}

/*
 * Emit `count` triangles starting at `first`, either object-space (hwtl) or
 * CPU-transformed to NDC (pre).  Returns the summed screen-space area, which is
 * the pixel count the rasteriser has to cover (overdraw included).
 */
static double emit_prim(unsigned first, unsigned count, int hwtl,
			const float mvp[16])
{
	uint32_t exec_word = ((cull ? 0x1au : 0x10u) << 22) | 0x70000401;
	uint32_t iva = rgba ? 0x70004400u : 0x70003400u;
	uint32_t begin1 = (exec_word & 0x8ffffbfe) | iva | (count * 3);
	double area = 0;
	unsigned i, v;
	unsigned behind_local = 0;

	begin_entry(DRM_WILDCAT_CMD_PRIM_TRIANGLES);
	emit(0x6201433a); emit(begin1);
	for (i = 0; i < count; i++) {
		float sx[3], sy[3];

		for (v = 0; v < 3; v++) {
			const float *p = scene[first + i].v[v];
			float x = p[3], y = p[4], z = p[5];
			float ox, oy, ow;

			ox = mvp[0] * x + mvp[1] * y + mvp[2] * z + mvp[3];
			oy = mvp[4] * x + mvp[5] * y + mvp[6] * z + mvp[7];
			ow = mvp[12] * x + mvp[13] * y + mvp[14] * z + mvp[15];
			if (ow < 1e-3f) { ow = 1e-3f; behind_local++; }
			sx[v] = (ox / ow + 1.0f) * 0.5f * (float)W;
			sy[v] = (oy / ow + 1.0f) * 0.5f * (float)H;

			emit_f(p[0]); emit_f(p[1]); emit_f(p[2]);
			if (rgba)
				emit_f(1.0f);
			if (hwtl) {
				emit_f(x); emit_f(y); emit_f(z);
			} else {
				float oz = mvp[8] * x + mvp[9] * y +
					   mvp[10] * z + mvp[11];

				emit_f(ox / ow); emit_f(oy / ow); emit_f(oz / ow);
			}
		}
		/* -F knows its coverage exactly (N*W*H) and adds it once per
		 * frame, so it must not pay any per-triangle accounting here. */
		if (fill_quads)
			continue;
		if (exact_area)
			area += clipped_area(sx, sy);
		else
			area += fabs((double)(sx[1] - sx[0]) * (sy[2] - sy[0]) -
				     (double)(sx[2] - sx[0]) * (sy[1] - sy[0])) * 0.5;
	}
	emit(0x61c00000);
	end_entry();
	behind_total += behind_local;
	return area;
}

/* ---- submission ----------------------------------------------------------- */

static uint32_t *bo_map;
static double swap_ns;

/*
 * Plain memory.  ABI 1.28 has the kernel copy the stream out of the client's own
 * address space, so the arena no longer has to be a GEM object that it can map;
 * this used to be CREATE_DUMB + MAP_DUMB + mmap for a buffer only we ever wrote.
 * The swap loop below is unchanged, and both allocations are ordinary cached
 * pages, so the timings stay comparable with earlier runs of this probe.
 */
/*
 * PAGE-ALIGN IT.  The stores below only need 4-byte alignment, and plain
 * malloc() (16-byte aligned) is CORRECT here -- but it is 15-19% slower, which
 * this probe exists to notice.  Interleaved medians, 4000 tris, 3 reps:
 *
 *   malloc, 16-byte aligned   4.797 / 4.552 ms/frame   swap-copy 39.5 / 38.5%
 *   posix_memalign, 8 KiB     4.300 / 4.066 ms/frame   swap-copy 29.3 / 29.7%
 *   the old dumb-BO mmap      4.235 / 4.167 ms/frame   swap-copy 27.9 / 29.4%
 *
 * So the arena does not need to be a GEM object (ABI 1.28 copies it out of our
 * memory wherever it lives) -- it needs to be page-aligned, which an mmap was
 * for free and which is the whole reason the BO looked faster.  perf says the
 * per-frame L1-D store misses, LLC misses and DTLB misses are IDENTICAL across
 * the two malloc arms, so the cost is stall cycles on the store stream and not
 * extra memory traffic; the exact microarchitectural cause is not proved here.
 */
static int make_bo(uint64_t words)
{
	void *p = NULL;

	if (posix_memalign(&p, 8192, words * sizeof(uint32_t)))
		return -1;
	bo_map = p;
	return 0;
}

static void copy_stream_to_bo(void)
{
	double t0 = now_s();
	unsigned i;

	/* Keep selection outside the hot loop: this probe also measures the
	 * original scalar path, which must not pay one diagnostic branch/word. */
#if defined(__sparc__) && defined(__arch64__)
	if (asi_swap) {
		for (i = 0; i < ncmd; i++)
			__asm__ volatile("stwa %0, [%1] 0x88" : : "r"(cmd[i]),
					 "r"(&bo_map[i]) : "memory");
		swap_ns += (now_s() - t0) * 1e9;
		return;
	}
#endif
	for (i = 0; i < ncmd; i++)
		bo_map[i] = htole32(cmd[i]);
	swap_ns += (now_s() - t0) * 1e9;
}

static int wait_draw(uint64_t sequence)
{
	struct drm_wildcat_wait w = { .size = sizeof(w),
		.sequence = sequence, .timeout_ns = 5000000000ULL };

	return sequence ? drmIoctl(fd, DRM_IOCTL_WILDCAT_WAIT, &w) : 0;
}

static int submit_draw(int refresh_bo, int wait, uint64_t *sequence)
{
	struct drm_wildcat_submit s = { .size = sizeof(s),
		.op = DRM_WILDCAT_SUBMIT_DRAW,
		.commands = (uint64_t)(uintptr_t)bo_map,
		.command_words = ncmd, .num_entries = nent,
		.entries = (uint64_t)(uintptr_t)ent };
	int r;

	if (refresh_bo)
		copy_stream_to_bo();
	r = drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &s);
	if (sequence)
		*sequence = r ? 0 : s.out_sequence;
	if (!r && wait)
		r = wait_draw(s.out_sequence);
	return r;
}

/*
 * Turn double buffering on or off.  The kernel allows one owner at a time, so
 * this must be undone before exit or the next client gets -EBUSY.
 */
static int set_double_buffer(int enable)
{
	struct drm_wildcat_submit s = { .size = sizeof(s),
		.op = DRM_WILDCAT_SUBMIT_DOUBLE_BUFFER,
		.flags = enable ? DRM_WILDCAT_DOUBLE_BUFFER_ENABLE : 0 };

	return drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &s);
}

/*
 * Present.  SWAP publishes the render-finished point, so the wait after it uses
 * WAIT_RENDER -- the source-consumed point would not be advanced by it.  The
 * ioctl is timed separately because the whole purpose of -S is to price it.
 */
static int swap_frame(void)
{
	struct drm_wildcat_submit s = { .size = sizeof(s),
		.op = DRM_WILDCAT_SUBMIT_SWAP };
	double t0 = now_s();
	int r;

	r = drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &s);
	if (!r && s.out_sequence) {
		struct drm_wildcat_wait w = { .size = sizeof(w),
			.flags = DRM_WILDCAT_WAIT_RENDER,
			.sequence = s.out_sequence,
			.timeout_ns = 5000000000ULL };

		r = drmIoctl(fd, DRM_IOCTL_WILDCAT_WAIT, &w);
	}
	swap_ioctl_ns += (now_s() - t0) * 1e9;
	return r;
}

static int finish_drain(void)
{
	struct drm_wildcat_submit s = { .size = sizeof(s),
		.op = DRM_WILDCAT_SUBMIT_FINISH };
	int r = drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &s);

	if (!r && s.out_sequence) {
		struct drm_wildcat_wait w = { .size = sizeof(w),
			.flags = DRM_WILDCAT_WAIT_RENDER, .sequence = s.out_sequence,
			.timeout_ns = 5000000000ULL };
		r = drmIoctl(fd, DRM_IOCTL_WILDCAT_WAIT, &w);
	}
	return r;
}

int main(int argc, char **argv)
{
	const char *node = "/dev/dri/card0";
	unsigned tris = 4000, i;
	double min_s = 10.0;
	int reps = 3, rep;
	double per_frame[16], tri_rate[16], px_rate[16];
	float size = 0.05f;
	int hwtl = 1;
	int resubmit = 0;
	unsigned queue_depth = 1;
	struct drm_wildcat_get_info info = { .size = sizeof(info) };
	drmModeRes *res;
	unsigned max_words, per_prim, prims_per_sub, tris_per_sub;
	double t0, build_ns = 0, area_total = 0, cached_area = 0;
	float proj[16], rot[16], mvp[16], view[16], vr[16];


	for (i = 1; i < (unsigned)argc; i++) {
		if (!strcmp(argv[i], "-t") && i + 1 < (unsigned)argc) tris = atoi(argv[++i]);
		else if (!strcmp(argv[i], "-T") && i + 1 < (unsigned)argc) min_s = atof(argv[++i]);
		else if (!strcmp(argv[i], "-r") && i + 1 < (unsigned)argc) reps = atoi(argv[++i]);
		else if (!strcmp(argv[i], "-s") && i + 1 < (unsigned)argc) size = atof(argv[++i]);
		else if (!strcmp(argv[i], "-d") && i + 1 < (unsigned)argc) node = argv[++i];
		else if (!strcmp(argv[i], "-m") && i + 1 < (unsigned)argc) hwtl = !strcmp(argv[++i], "hwtl");
		else if (!strcmp(argv[i], "-c")) cull = 1;
		else if (!strcmp(argv[i], "-a")) rgba = 1;
		else if (!strcmp(argv[i], "-A")) asi_swap = 1;
		else if (!strcmp(argv[i], "-R")) resubmit = 1;
		else if (!strcmp(argv[i], "-F") && i + 1 < (unsigned)argc)
			fill_quads = atoi(argv[++i]);
		else if (!strcmp(argv[i], "-X")) exact_area = 1;
		else if (!strcmp(argv[i], "-C")) check_only = 1;
		else if (!strcmp(argv[i], "-S")) do_swap = 1;
		else if (!strcmp(argv[i], "-Q") && i + 1 < (unsigned)argc)
			queue_depth = atoi(argv[++i]);
		else { fprintf(stderr, "usage: %s [-t tris] [-s size] "
				"[-m pre|hwtl] [-c] [-a] [-A] [-R] [-Q depth] [-d node]\n"
				"       -T min seconds per rep (default 10), "
				"-r reps (default 3)\n"
				"       -a emits RGBA4+XYZ3 instead of RGB3+XYZ3\n"
				"       -A uses a fused SPARC ASI little-endian store\n"
				"       -R builds/copies once, then resubmits the unchanged BO\n"
				"       -Q queues depth DRAWs before waiting (requires -R)\n"
				"       -F N fill-rate mode: N viewport-filling quads,\n"
				"            exactly N*W*H pixels; sweep N for the slope\n"
				"       -X exact viewport-clipped area (costs CPU in the\n"
				"          timed build -- never use it for a triangle rate)\n"
				"       -C with -F: draw one frame and CHECK the pixels\n"
				"          instead of timing (regression gate; exit 1 on fail)\n"
				"       -S present every frame (double buffer + SUBMIT_SWAP),\n"
				"          which is the only way to reach the kernel swap path\n",
				argv[0]); return 2; }
	}

	fd = open(node, O_RDWR | O_CLOEXEC);
	if (fd < 0) { perror(node); return 1; }
	if (drmSetMaster(fd) && errno != EINVAL && errno != EACCES) perror("drmSetMaster");
	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_GET_INFO, &info)) { perror("GET_INFO"); return 1; }
	res = drmModeGetResources(fd);
	if (res) {
		for (i = 0; i < (unsigned)res->count_crtcs && !W; i++) {
			drmModeCrtc *c = drmModeGetCrtc(fd, res->crtcs[i]);

			if (c && c->mode_valid) { W = c->mode.hdisplay; H = c->mode.vdisplay; }
			if (c) drmModeFreeCrtc(c);
		}
		drmModeFreeResources(res);
	}
	if (!W) { fprintf(stderr, "no active CRTC mode\n"); return 1; }

	/* One submission's capacity, bounded by BOTH the entry count and the
	 * kernel's command-byte limit -- never silently truncate the scene. */
	max_words = (unsigned)(info.max_command_bytes / 4);
	if (max_words > MAX_WORDS) max_words = MAX_WORDS;
	per_prim = 2 + VERTS_PER_PRIM *
		(rgba ? RGBA_FLOATS_PER_VERT : RGB_FLOATS_PER_VERT) + 1;
	prims_per_sub = DRM_WILDCAT_SUBMIT_MAX_ENTRIES - 16;	/* 15 state + trailer */
	while (prims_per_sub && 200 + prims_per_sub * per_prim > max_words)
		prims_per_sub--;
	if (!prims_per_sub) { fprintf(stderr, "command budget too small\n"); return 1; }
	tris_per_sub = prims_per_sub * (VERTS_PER_PRIM / 3);
	if (!queue_depth || queue_depth > 64 || (queue_depth > 1 && !resubmit)) {
		fprintf(stderr, "-Q depth must be 1..64 and is valid only with -R\n");
		return 1;
	}
	if (resubmit && tris > tris_per_sub) {
		fprintf(stderr, "-R needs one submission: %u triangles requested, "
			"limit is %u\n", tris, tris_per_sub);
		return 1;
	}

	cmd = malloc(MAX_WORDS * 4);
	if (!cmd || make_bo(max_words)) { fprintf(stderr, "alloc failed\n"); return 1; }
	if (fill_quads) {
		/* The quads are already in NDC, so the CPU applies nothing and
		 * the hardware is shipped identity -- that is the "pre" arm by
		 * construction, and it keeps the covered area exactly N*W*H. */
		build_fill_scene(fill_quads);
		tris = ntris;
		hwtl = 0;
	} else {
		build_scene(tris, size);
	}

	if (fill_quads)
		mat_identity(proj);		/* NDC in, NDC out */
	else
		mat_perspective(proj, 60.0f, (float)W / (float)H, 1.0f, 20.0f);

	if (reps > 16) reps = 16;
	if (fill_quads)
		printf("wc3dscene: FILL %u viewport quads (%u triangles)%s%s, "
		       "%ux%u = %.2f MPixel/frame\n", fill_quads, tris,
		       asi_swap ? " + ASI store" : "",
		       resubmit ? " + unchanged-BO resubmit" : "", W, H,
		       (double)fill_quads * W * H / 1e6);
	else
	printf("wc3dscene: %s%s%s%s%s, %u triangles/frame, size %.3f, %ux%u\n",
	       hwtl ? "hwtl (object space + real MVP)" :
		      "pre (CPU-transformed NDC + identity)",
	       cull ? " + cull BACK (exec 0x1a)" : "",
	       rgba ? " + RGBA4+XYZ3" : " + RGB3+XYZ3",
	       asi_swap ? " + ASI store" : "",
	       resubmit ? " + unchanged-BO resubmit" : "",
	       tris, size, W, H);
	if (check_only)
		printf("  pixel check only, one frame (no timing)\n");
	else
		printf("  %d reps of >=%.1f s each\n", reps, min_s);
	if (queue_depth > 1)
		printf("  queue depth %u (wait for the last DRAW, then one FINISH)\n",
		       queue_depth);
	printf("  max_command_bytes %llu -> %u prims/submit, %u tris/submit\n\n",
	       (unsigned long long)info.max_command_bytes, prims_per_sub,
	       tris_per_sub);

	/*
	 * Double buffering must be on before the first SWAP, and it must be
	 * turned back off before exit: the kernel tracks a single owner, so
	 * leaving it enabled makes the next client's enable fail with -EBUSY.
	 */
	if (do_swap && set_double_buffer(1)) {
		fprintf(stderr, "DOUBLE_BUFFER enable failed: %s\n",
			strerror(errno));
		return 1;
	}

	if (fill_quads)
		mat_identity(view);
	else
		mat_translate(view, 0.0f, 0.0f, -8.0f);
	if (resubmit) {
		float m_hw[16];
		unsigned k;

		mat_rotate_y(rot, 0.0f);
		mat_mul(vr, view, rot);
		mat_mul(mvp, proj, vr);
		if (hwtl)
			memcpy(m_hw, mvp, sizeof(m_hw));
		else
			mat_identity(m_hw);
		ncmd = nent = 0;
		emit_state(m_hw);
		for (k = 0; k < tris; k += VERTS_PER_PRIM / 3) {
			unsigned count = tris - k;

			if (count > VERTS_PER_PRIM / 3)
				count = VERTS_PER_PRIM / 3;
			cached_area += emit_prim(k, count, hwtl, mvp);
		}
		emit_trailer();
		copy_stream_to_bo();
		if (fill_quads)
			cached_area = (double)fill_quads * W * H;
		/* The preparation is deliberately outside every timed rep. */
		build_ns = swap_ns = 0;
	}

	/*
	 * -C: one frame, then verify the glass.  No timing, no reps -- this is
	 * the regression gate, and its answer is an exit code.
	 */
	if (check_only) {
		float m_hw[16];
		unsigned k;

		if (!fill_quads) {
			fprintf(stderr, "-C requires -F (it checks the fill "
				"scene's known colours)\n");
			return 2;
		}
		mat_identity(m_hw);
		ncmd = nent = 0;
		emit_state(m_hw);
		for (k = 0; k < tris; k += VERTS_PER_PRIM / 3) {
			unsigned c = tris - k;

			if (c > VERTS_PER_PRIM / 3)
				c = VERTS_PER_PRIM / 3;
			emit_prim(k, c, 0, m_hw);
		}
		emit_trailer();
		if (submit_draw(1, 1, NULL)) {
			fprintf(stderr, "DRAW failed: %s\n", strerror(errno));
			return 1;
		}
		if (finish_drain()) {
			fprintf(stderr, "FINISH failed\n");
			return 1;
		}
		return check_fill_image(fill_quads);
	}

	for (rep = 0; rep < reps; rep++) {
		double dt, cpu0 = build_ns, swap0 = swap_ns, area0 = area_total;
		double sw0 = swap_ioctl_ns;
		unsigned frames = 0;

		t0 = now_s();
		do {
			unsigned done = 0;
			unsigned frame_batch = 1;
			float m_hw[16];
			double b0;

			if (resubmit) {
				uint64_t sequence = 0;
				unsigned q;

				frame_batch = queue_depth;
				area_total += cached_area * queue_depth;
				for (q = 0; q < queue_depth; q++) {
					if (submit_draw(0, 0, &sequence)) {
						fprintf(stderr, "DRAW failed: %s\n",
							strerror(errno));
						return 1;
					}
				}
				if (wait_draw(sequence)) {
					fprintf(stderr, "DRAW wait failed: %s\n",
						strerror(errno));
					return 1;
				}
			} else {
				mat_rotate_y(rot, fill_quads ? 0.0f :
					     (float)frames * 0.05f);
				mat_mul(vr, view, rot);
				mat_mul(mvp, proj, vr);
				/* hwtl ships the real matrix; pre ships identity
				 * because the CPU already applied it.  Both rasterise
				 * the same pixels. */
				if (hwtl) memcpy(m_hw, mvp, sizeof(m_hw));
				else mat_identity(m_hw);
				while (done < tris) {
					unsigned batch = tris - done;
					unsigned k;

					if (batch > tris_per_sub)
						batch = tris_per_sub;
					b0 = now_s();
					ncmd = nent = 0;
					emit_state(m_hw);
					for (k = 0; k < batch;
					     k += VERTS_PER_PRIM / 3) {
						unsigned c = batch - k;

						if (c > VERTS_PER_PRIM / 3)
							c = VERTS_PER_PRIM / 3;
						area_total += emit_prim(done + k, c,
									hwtl, mvp);
					}
					emit_trailer();
					build_ns += (now_s() - b0) * 1e9;
					if (submit_draw(1, 1, NULL)) {
						fprintf(stderr, "DRAW failed: %s\n",
							strerror(errno));
						return 1;
					}
					done += batch;
				}
				if (fill_quads)
					area_total += (double)fill_quads * W * H;
			}
			if (do_swap) {
				/* SWAP publishes the render-finished point, so
				 * it replaces FINISH rather than following it. */
				if (swap_frame()) {
					fprintf(stderr, "SWAP failed: %s\n",
						strerror(errno));
					return 1;
				}
			} else if (finish_drain()) {
				fprintf(stderr, "FINISH failed\n"); return 1;
			}
			frames += frame_batch;
			dt = now_s() - t0;
		} while (dt < min_s);

		per_frame[rep] = dt / frames * 1000.0;
		tri_rate[rep] = (double)tris * frames / dt / 1e6;
		px_rate[rep] = (area_total - area0) / dt / 1e6;
		printf("  rep %d: %6u frames in %6.2f s  %7.3f ms/frame  "
		       "%7.3f Mtri/s  %9.1f MPixel/s  "
		       "(CPU build %.1f%%, swap-copy %.1f%%",
		       rep, frames, dt, per_frame[rep], tri_rate[rep],
		       px_rate[rep], 100.0 * (build_ns - cpu0) / 1e9 / dt,
		       100.0 * (swap_ns - swap0) / 1e9 / dt);
		if (do_swap)
			printf(", SWAP %.1f%% = %.3f ms/frame",
			       100.0 * (swap_ioctl_ns - sw0) / 1e9 / dt,
			       (swap_ioctl_ns - sw0) / 1e6 / frames);
		printf(")\n");
	}
	{
		double a, b, c;
		int j, k;

		for (j = 0; j < reps; j++)		/* insertion sort */
			for (k = j + 1; k < reps; k++)
				if (per_frame[k] < per_frame[j]) {
					a = per_frame[j]; per_frame[j] = per_frame[k]; per_frame[k] = a;
					b = tri_rate[j]; tri_rate[j] = tri_rate[k]; tri_rate[k] = b;
					c = px_rate[j]; px_rate[j] = px_rate[k]; px_rate[k] = c;
				}
		printf("\n  MEDIAN %7.3f ms/frame  %7.3f Mtri/s  %9.1f MPixel/s"
		       "   spread %.1f%%\n", per_frame[reps / 2],
		       tri_rate[reps / 2], px_rate[reps / 2],
		       100.0 * (per_frame[reps - 1] - per_frame[0]) /
		       per_frame[reps / 2]);
		if (behind_total)
			printf("  WARNING: %lu vertices at w<1e-3 -- area figure "
			       "is not trustworthy\n", behind_total);
	}
	if (do_swap && set_double_buffer(0))
		fprintf(stderr, "warning: DOUBLE_BUFFER disable failed: %s\n",
			strerror(errno));
	free(cmd);
	free(scene);
	close(fd);
	return 0;
}
