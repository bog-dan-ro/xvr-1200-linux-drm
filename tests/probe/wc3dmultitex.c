// SPDX-License-Identifier: MIT
/*
 * Multitexture on hardware: does either vertex stream deliver TWO texture
 * coordinate sets?
 *
 * Everything but the vertex stream is proven RE, enumerated word by word in
 * docs/11-textures.md section 11.11: the two 0x6d
 * environment records with unit 1's own combine equation, the 0x54ff00ff ->
 * 0x540800ff route/mode word, one 0x62380007 sampler group per unit routed with
 * 0x5c000001 / 0x5c000002 because the unit index IS the Cougar index, both
 * units' identity texture matrix and no-texgen selectors, texcoord function
 * 0xa6, vertex mode bit 0x20, clip output 0x96, packed-vertex selector 0x21 and
 * execution routine 0x20.
 *
 * TWO STREAMS, one question:
 *
 *   q1 / split (ABI 1.24, packed)  a vertex declaring four coordinate floats.
 *       ANSWERED: they are ONE PROJECTIVE (s,t,r,q), not two (s,t) pairs.  With
 *       float 3 = 1.0 the half-texture boundary crosses the quad once; with 0.5
 *       it crosses three times, because s/q then covers 0..2 and wraps.  Unit 1
 *       gets no per-vertex coordinate at all.
 *
 *   attr (ABI 1.25, per attribute)  one 0x3000200N / 0x3000f00N command per unit
 *       per vertex, which is what the vendor's own __TCDrawArraysGeneric emits.
 *       This is the stream that must separate the units.
 *
 *   cull (ABI 1.27)  the same stream with execution routine 0x22 and the cull
 *       packets armed.  Two windings of the same quad in two screen halves, so
 *       the gate says which survived rather than assuming which is front, plus a
 *       glCullFace flip and a routine-0x20 control.  The one question multitexture
 *       performance turns on; see run_cull().
 *
 * THE TEST.  Two textures that vary along the SAME texture axis, driven by
 * DIFFERENT vertex floats, so the two units' contributions land on different
 * SCREEN axes and every failure mode is a different picture:
 *
 *   unit 0 texture: s < 0.5 -> 25% grey      s >= 0.5 -> white
 *   unit 1 texture: s < 0.5 -> red           s >= 0.5 -> blue
 *
 * float 0 is the horizontal position and float 2 the vertical, both units
 * GL_MODULATE over a white vertex colour, so a correct two-set stream paints:
 *
 *                 left (float0<0.5)   right (float0>0.5)
 *   top  (f2<0.5) dark red 40/0/0     bright red ff/0/0
 *   bot  (f2>0.5) dark blue 0/0/40    bright blue 0/0/ff
 *
 * Two sample points cannot tell a constant texel from a scaled or wrapped
 * coordinate, so the verdict is taken from PROFILES -- twelve samples across the
 * middle row and twelve down the middle column -- and from the transition count
 * on each axis.  `swap` exchanges the two images: if the contributions exchange,
 * each unit really is sampling its own texture through its own routed sampler
 * group, which is how that was established rather than assumed.
 *
 * Run only with:
 *   display_target=1 double_buffer=0 pbuffer_clear=0
 * Requires DRM master, so no X server or other master may hold the device.
 */
#define _GNU_SOURCE
#include <endian.h>
#include <time.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/ioctl.h>
#include <sys/mman.h>

#include <xf86drm.h>
#include <xf86drmMode.h>

#include "../../wildcat_bar_guard.h"

#include "../../wildcat_drm.h"
#include "../../wildcat_3d_client.h"

#define W 1280
#define H 1024
#define COMMAND_WORDS 16384
#define TEX_W 64
#define TEX_H 64

/* The textured quad's clip-space extent; both coordinate sets run 0..1. */
#define QUAD 0.9f

static int fd;
static uint32_t fb_id;
static uint32_t fb_handle;
static unsigned stride_px;
static volatile const uint8_t *bar0;
static size_t bar0_size;
static int failures;
static uint32_t address0, address1;

static uint32_t command[COMMAND_WORDS];
static struct wc3c_entry entries[WC3C_MAX_ENTRIES];
static struct wc3c_stream stream = {
	.words = command,
	.capacity = COMMAND_WORDS,
	.entries = entries,
	.entry_capacity = WC3C_MAX_ENTRIES,
};

struct rgb {
	uint8_t r, g, b;
};

static const struct rgb dark_red    = { 0x40, 0x00, 0x00 };
static const struct rgb dark_blue   = { 0x00, 0x00, 0x40 };
static const struct rgb bright_red  = { 0xff, 0x00, 0x00 };
static const struct rgb bright_blue = { 0x00, 0x00, 0xff };

static void check(int condition, const char *what)
{
	printf("  [%s] %s\n", condition ? "PASS" : "FAIL", what);
	if (!condition)
		failures++;
}

static unsigned next_pow2(unsigned value)
{
	unsigned result = 1;

	while (result < value)
		result <<= 1;
	return result;
}

static int require_parameter(const char *name, const char *expected)
{
	char path[160];
	char value[32] = { 0 };
	FILE *file;

	snprintf(path, sizeof(path), "/sys/module/wildcat_kms/parameters/%s",
		 name);
	file = fopen(path, "r");
	if (!file) {
		perror(path);
		return 0;
	}
	if (!fgets(value, sizeof(value), file)) {
		perror(path);
		fclose(file);
		return 0;
	}
	fclose(file);
	value[strcspn(value, "\n")] = '\0';
	if (strcmp(value, expected)) {
		fprintf(stderr, "%s=%s, required %s\n", name, value, expected);
		return 0;
	}
	return 1;
}

static int do_modeset(void)
{
	struct drm_mode_create_dumb creq = { 0 };
	drmModeRes *res = drmModeGetResources(fd);
	drmModeConnector *conn = NULL;
	drmModeModeInfo mode;
	int i;
	int index = -1;
	int ret = 1;

	if (!res) {
		perror("GetResources");
		return 1;
	}
	for (i = 0; i < res->count_connectors && !conn; i++) {
		drmModeConnector *candidate =
			drmModeGetConnector(fd, res->connectors[i]);

		if (candidate &&
		    candidate->connection == DRM_MODE_CONNECTED &&
		    candidate->count_modes)
			conn = candidate;
		else if (candidate)
			drmModeFreeConnector(candidate);
	}
	if (!conn || !res->count_crtcs) {
		fprintf(stderr, "no connected connector with a mode\n");
		goto out;
	}
	for (i = 0; i < conn->count_modes; i++)
		if (conn->modes[i].hdisplay == W &&
		    conn->modes[i].vdisplay == H) {
			index = i;
			break;
		}
	if (index < 0) {
		fprintf(stderr, "required mode %ux%u is unavailable\n", W, H);
		goto out;
	}

	mode = conn->modes[index];
	creq.width = W;
	creq.height = H;
	creq.bpp = 32;
	if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq)) {
		perror("CREATE_DUMB");
		goto out;
	}
	fb_handle = creq.handle;
	if (drmModeAddFB(fd, W, H, 24, 32, creq.pitch, fb_handle, &fb_id)) {
		perror("AddFB");
		goto out;
	}
	if (drmModeSetCrtc(fd, res->crtcs[0], fb_id, 0, 0,
			   &conn->connector_id, 1, &mode)) {
		perror("SetCrtc");
		goto out;
	}
	printf("modeset=%ux%u@%u crtc=%u connector=%u\n",
	       W, H, mode.vrefresh, res->crtcs[0], conn->connector_id);
	ret = 0;
out:
	if (conn)
		drmModeFreeConnector(conn);
	drmModeFreeResources(res);
	return ret;
}

static void undo_modeset(void)
{
	if (fb_id)
		drmModeRmFB(fd, fb_id);
	if (fb_handle) {
		struct drm_mode_destroy_dumb dreq = {
			.handle = fb_handle,
		};

		drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
	}
}

static int map_bar0(void)
{
	const char *path = "/sys/class/drm/card0/device/resource0";
	int bar_fd = open(path, O_RDONLY);

	if (bar_fd < 0) {
		perror(path);
		return 1;
	}
	stride_px = next_pow2(W);
	bar0_size = (size_t)stride_px * H * 4;
	bar0 = mmap(NULL, bar0_size, PROT_READ, MAP_SHARED, bar_fd, 0);
	close(bar_fd);
	if (bar0 == MAP_FAILED) {
		bar0 = NULL;
		perror("mmap resource0");
		return 1;
	}
	return 0;
}

static struct rgb read_rgb(unsigned x, unsigned y)
{
	wc_bar_check();
	size_t offset = ((size_t)y * stride_px + x) * 4;
	struct rgb value;

	value.r = bar0[offset];
	value.g = bar0[offset + 1];
	value.b = bar0[offset + 2];
	return value;
}

static int rgb_equal(struct rgb a, struct rgb b)
{
	return a.r == b.r && a.g == b.g && a.b == b.b;
}

static const char *classify(struct rgb value)
{
	if (rgb_equal(value, dark_red))
		return "dkRED";
	if (rgb_equal(value, dark_blue))
		return "dkBLU";
	if (rgb_equal(value, bright_red))
		return "RED";
	if (rgb_equal(value, bright_blue))
		return "BLUE";
	if (!value.r && !value.g && !value.b)
		return "black";
	if (value.r == value.g && value.g == value.b)
		return "grey";
	return "other";
}

/* Left half 25% grey, right half white: varies with s only. */
static void fill_unit0(uint8_t *texels)
{
	unsigned x, y;

	for (y = 0; y < TEX_H; y++)
		for (x = 0; x < TEX_W; x++) {
			uint8_t *p = texels + ((size_t)y * TEX_W + x) * 4;
			uint8_t v = x < TEX_W / 2 ? 0x40 : 0xff;

			p[0] = v;
			p[1] = v;
			p[2] = v;
			p[3] = 0xff;
		}
}

/* Left half red, right half blue: also varies with s only. */
static void fill_unit1(uint8_t *texels)
{
	unsigned x, y;

	for (y = 0; y < TEX_H; y++)
		for (x = 0; x < TEX_W; x++) {
			uint8_t *p = texels + ((size_t)y * TEX_W + x) * 4;
			int left = x < TEX_W / 2;

			p[0] = left ? 0xff : 0x00;
			p[1] = 0x00;
			p[2] = left ? 0x00 : 0xff;
			p[3] = 0xff;
		}
}

static int tex_ioctl(struct drm_wildcat_texture *a)
{
	int ret;

	do {
		ret = ioctl(fd, DRM_IOCTL_WILDCAT_TEXTURE, a);
	} while (ret == -1 && (errno == EINTR || errno == EAGAIN));
	return ret;
}

static int wait_sequence(uint64_t sequence, uint32_t flags)
{
	struct drm_wildcat_wait wait = {
		.size = sizeof(wait),
		.flags = flags,
		.sequence = sequence,
		.timeout_ns = 1000000000ULL,
	};

	return drmIoctl(fd, DRM_IOCTL_WILDCAT_WAIT, &wait);
}

/*
 * A DRAW's own sequence is the SOURCE-CONSUMED fence: it says the command
 * stream was read out of the BO, not that fragments have landed.  Only
 * SUBMIT_FINISH advances the render-finished fence, and reading BAR0 after the
 * draw fence alone samples a framebuffer still being written.
 */
static int finish_render(uint64_t draw_sequence)
{
	struct drm_wildcat_submit submit = {
		.size = sizeof(submit),
		.op = DRM_WILDCAT_SUBMIT_FINISH,
	};

	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &submit))
		return -1;
	if (submit.out_sequence < draw_sequence) {
		errno = EIO;
		return -1;
	}
	return wait_sequence(submit.out_sequence, DRM_WILDCAT_WAIT_RENDER);
}

static int clear_color(uint32_t color)
{
	struct drm_wildcat_clear clear = {
		.size = sizeof(clear),
		.buffers = DRM_WILDCAT_CLEAR_COLOR,
		.color = color,
	};

	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_CLEAR, &clear))
		return -1;
	return wait_sequence(clear.out_sequence, 0);
}

/*
 * The kernel copies the stream out of our own memory (ABI 1.28), so it only has
 * to be contiguous and little-endian -- no GEM object and no mapping.  This used
 * to create a dumb BO, map it, write the words, unmap it and pass the handle,
 * which on a big-endian host was thirty lines to say htole32().
 */
static uint32_t command_le[COMMAND_WORDS];

static const void *pack_command_le(void)
{
	unsigned i;

	for (i = 0; i < stream.count; i++)
		command_le[i] = htole32(command[i]);
	return command_le;
}

static int submit_draw(void)
{
	struct drm_wildcat_submit submit = {
		.size = sizeof(submit),
		.op = DRM_WILDCAT_SUBMIT_DRAW,
		.command_words = stream.count,
		.num_entries = stream.entry_count,
		.entries = (uintptr_t)entries,
		.commands = (uintptr_t)pack_command_le(),
	};
	int ret;

	ret = drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &submit);
	if (ret) {
		fprintf(stderr, "SUBMIT/DRAW: %s\n", strerror(errno));
		return -1;
	}
	ret = wait_sequence(submit.out_sequence, 0);
	if (!ret)
		ret = finish_render(submit.out_sequence);
	return ret;
}

/*
 * One quad as two triangles.  s0 is the horizontal position and s1 the
 * vertical, which is what makes the two units' contributions separable in the
 * picture.  Both t coordinates sit at 0.5, in the middle of a texture that does
 * not vary in t, so a t that failed to arrive cannot be mistaken for success.
 *
 * `same_coords` overrides s1,t1 with s0,t0 -- the control that says what "both
 * units read the same coordinate" actually looks like, rather than inferring it.
 */
static int quad_same_coords;
/*
 * The two constant floats.  They start at 0.5 -- the middle of textures that do
 * not vary along t -- but if the hardware consumes the four floats as ONE
 * (s,t,r,q) coordinate rather than two (s,t) pairs, float 3 is a PROJECTIVE q
 * and 0.5 doubles every s.  So they are settable: `q1` runs with float 3 = 1.0,
 * which is the only value that leaves a projective divide invisible.
 */
static float coord_t0 = 0.5f, coord_t1 = 0.5f;
/*
 * `qvary` (handoff 05 task 2): q = 1 + 2u PER VERTEX -- 1 on the left edge, 3
 * on the right -- with s = u q and t = 0.5 q, so every vertex's own s/q is u
 * and t/q is 0.5.  Where the rasterizer divides decides where the half-texture
 * boundary lands: per vertex (interpolate s/q) puts it at the quad's middle;
 * per fragment (interpolate s and q, divide each pixel, GL's projective rule)
 * puts it where 3f / (1 + 2f) = 0.5, a quarter of the way across.
 */
static int quad_qvary;
/*
 * `qvary1` (ABI 1.79): the same varying-q quad with ONE unit bound -- the
 * vendor's own state for glTexCoord4 on one 2D unit
 * (__TCCheckForIVAModeTransition@001b71ac sets the four-component texcoord
 * field; the routine stays the state's).  WC3D_QEXEC picks the routine: 0x10
 * (default) or the culling 0x1b; the packed selector is 0x1b either way.
 * Measured per fragment on both 0x10 and the complex 0x20 before the ABI took
 * the ordinary routines only.
 */
static int quad_one_unit_q;
static uint32_t one_unit_q_exec = 0x10u;

static void put_vertex(float *v, float u, float t, float x, float y)
{
	const float q = quad_qvary ? 1.0f + 2.0f * u : coord_t1;

	v[0] = quad_qvary ? u * q : u;	/* s0: horizontal */
	v[1] = quad_qvary ? 0.5f * q : coord_t0;	/* t0 */
	v[2] = quad_same_coords ? u : t;	/* s1: vertical */
	v[3] = q;			/* t1 */
	v[4] = 1.0f;			/* r */
	v[5] = 1.0f;			/* g */
	v[6] = 1.0f;			/* b */
	v[7] = x;
	v[8] = y;
	v[9] = 0.0f;
}

/*
 * `attr_stream` picks the per-attribute primitive (ABI 1.25) over the packed one.
 * Same vertex array either way -- that is the whole point of matching the
 * layouts -- so this is a clean A/B on the ONE thing that differs.
 */
static int attr_stream;

static void emit_quad(void)
{
	float v[6 * WC3C_ST2_FLOATS_PER_VERTEX];
	float *p = v;
	const unsigned n = WC3C_ST2_FLOATS_PER_VERTEX;

	put_vertex(p, 0.0f, 0.0f, -QUAD, -QUAD); p += n;
	put_vertex(p, 1.0f, 0.0f,  QUAD, -QUAD); p += n;
	put_vertex(p, 1.0f, 1.0f,  QUAD,  QUAD); p += n;

	put_vertex(p, 0.0f, 0.0f, -QUAD, -QUAD); p += n;
	put_vertex(p, 1.0f, 1.0f,  QUAD,  QUAD); p += n;
	put_vertex(p, 0.0f, 1.0f, -QUAD,  QUAD);

	if (attr_stream)
		wc3c_emit_triangles_attr(&stream, v, 6, 0);
	else if (quad_one_unit_q)
		wc3c_emit_triangles_iva(&stream, v, 6, WC3C_ST2_FLOATS_PER_VERTEX,
					WC_TC_IVA_ST2_XYZ, one_unit_q_exec);
	else
		wc3c_emit_triangles_st2(&stream, v, 6);
}

/*
 * THE MEASUREMENT MULTITEXTURE IS FOR.
 *
 * Draw the same covered pixels two ways and time both:
 *
 *   1 pass   one two-unit per-attribute primitive, 14 words per vertex
 *   2 passes what the driver does today -- two single-texture packed passes,
 *            8 words per vertex each, so 16 for the pair, plus a second state
 *            block and a second submission
 *
 * Both draw `quads` viewport-filling quads, so the covered-pixel count is
 * identical and the difference is exactly what multitexture buys: half the
 * vertices, half the draws, half the state -- against more words per vertex and
 * whatever the 0x5408 two-unit mode does to a pair of Cougars that otherwise
 * split the framebuffer by column.  That last part cannot be derived from either
 * driver binary, which is why it has to be measured rather than argued.
 *
 * ⚠ THIS SWEEP IS THE PATHOLOGICAL CORNER, AND IT MISLEADS ON ITS OWN.  N
 * viewport quads is 6N vertices, so 1..16 quads is 6..96 vertices covering
 * 1.3..21 MPixel -- two screen-sized triangles per quad.  It reports the
 * per-attribute stream at 1.3x the packed one at EVERY coverage, which reads
 * like a per-pixel penalty and is not: `tess` holds the coverage at one screen
 * and varies the tessellation, and the same penalty falls to 1.00x by 216
 * vertices.  It is a pipeline stall that only two enormous triangles can expose,
 * and it is fully amortised at any realistic triangle size.  Read `tess` before
 * drawing a conclusion from `bench`.
 */
static double now_s(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec * 1e-9;
}

/* One viewport-filling quad as two triangles, at depth `z`. */
static void fill_quad(float *v, unsigned stride, int two_unit, float z)
{
	static const float corner[6][2] = {
		{ -1.0f, -1.0f }, { 1.0f, -1.0f }, { 1.0f, 1.0f },
		{ -1.0f, -1.0f }, { 1.0f,  1.0f }, { -1.0f, 1.0f },
	};
	unsigned i;

	for (i = 0; i < 6; i++) {
		float *p = v + (size_t)i * stride;
		float u = (corner[i][0] + 1.0f) * 0.5f;
		float w = (corner[i][1] + 1.0f) * 0.5f;

		if (two_unit) {
			p[0] = u; p[1] = 0.5f;	/* unit 0 coordinate */
			p[2] = w; p[3] = 0.5f;	/* unit 1 coordinate */
			p[4] = 1.0f; p[5] = 1.0f; p[6] = 1.0f;
			p[7] = corner[i][0]; p[8] = corner[i][1]; p[9] = z;
		} else {
			p[0] = u; p[1] = 0.5f;
			p[2] = 1.0f; p[3] = 1.0f; p[4] = 1.0f;
			p[5] = corner[i][0]; p[6] = corner[i][1]; p[7] = z;
		}
	}
}

/*
 * `variant`: 0 = two passes, one unit each, packed (what the driver does today)
 *            1 = one pass, two units, per-attribute (ABI 1.25)
 *            2 = one pass, two units, PACKED four-float coordinate (ABI 1.24)
 *
 * Variant 2 exists to separate the two costs.  It has the two-unit fragment mode
 * but the packed vertex stream, so if it is as slow as variant 1 the cost is the
 * hardware's two-unit mode, and if it is as fast as variant 0 the cost is the
 * per-attribute stream.  Its picture is wrong -- unit 1 gets no coordinate -- but
 * it covers the same pixels, which is all a fill measurement needs.
 */
static int bench_pass(unsigned quads, int variant, double *out_ms)
{
	const struct wc3c_texture_state tex0 = {
		.width = TEX_W, .height = TEX_H, .address = address0,
		.enabled = 1,
	};
	const struct wc3c_texture_state tex1 = {
		.width = TEX_W, .height = TEX_H, .address = address1,
		.enabled = 1,
	};
	int two_unit = variant != 0;
	unsigned stride = two_unit ? WC3C_ST2_FLOATS_PER_VERTEX :
				     WC3C_ST_FLOATS_PER_VERTEX;
	static float v[6 * 64 * WC3C_ST2_FLOATS_PER_VERTEX];
	unsigned passes = two_unit ? 1u : 2u;
	unsigned q, pass;
	double t0;

	if (quads > 64)
		return -1;
	for (q = 0; q < quads; q++)
		fill_quad(v + (size_t)q * 6 * stride, stride, two_unit,
			  0.5f - (float)q * 0.001f);

	t0 = now_s();
	for (pass = 0; pass < passes; pass++) {
		stream.count = 0;
		stream.entry_count = 0;
		stream.failed = 0;
		if (wc3c_emit_state_block(&stream, W, H))
			return -1;
		if (two_unit)
			wc3c_emit_texture_state_units(&stream, &tex0, &tex1,
						      NULL, NULL);
		else
			wc3c_emit_texture_state_units(&stream,
				pass ? &tex1 : &tex0,
				(const struct wc3c_texture_state *)0,
				NULL, NULL);
		if (variant == 1)
			wc3c_emit_triangles_attr(&stream, v, quads * 6, 0);
		else if (variant == 2)
			wc3c_emit_triangles_st2(&stream, v, quads * 6);
		else
			wc3c_emit_triangles_st(&stream, v, quads * 6);
		wc3c_emit_flush_trailer(&stream);
		if (stream.failed) {
			fprintf(stderr, "stream build failed (%u words)\n",
				stream.count);
			return -1;
		}
		if (submit_draw())
			return -1;
	}
	*out_ms = (now_s() - t0) * 1000.0;
	return 0;
}

/*
 * FIXED COVERAGE, VARYING VERTEX COUNT.
 *
 * The quad sweep above cannot tell a per-pixel penalty from a per-vertex one:
 * doubling the quads doubles both, so both interpretations fit it exactly.  This
 * covers the screen ONCE with a tess x tess grid of sub-quads, so the fragment
 * count is constant at W*H while the vertex count is 6*tess*tess.  If the
 * per-attribute penalty is flat across the sweep it is per pixel; if it grows
 * with tess it is per vertex, and a real scene's thousands of triangles would
 * make the stream unusable.
 */
static unsigned grid_quads(float *v, unsigned stride, int two_unit,
			   unsigned tess)
{
	unsigned gx, gy, n = 0;

	for (gy = 0; gy < tess; gy++)
		for (gx = 0; gx < tess; gx++) {
			float x0 = -1.0f + 2.0f * (float)gx / (float)tess;
			float x1 = -1.0f + 2.0f * (float)(gx + 1) / (float)tess;
			float y0 = -1.0f + 2.0f * (float)gy / (float)tess;
			float y1 = -1.0f + 2.0f * (float)(gy + 1) / (float)tess;
			const float c[6][2] = {
				{ x0, y0 }, { x1, y0 }, { x1, y1 },
				{ x0, y0 }, { x1, y1 }, { x0, y1 },
			};
			unsigned i;

			for (i = 0; i < 6; i++, n++) {
				float *p = v + (size_t)n * stride;
				float u = (c[i][0] + 1.0f) * 0.5f;
				float w = (c[i][1] + 1.0f) * 0.5f;

				if (two_unit) {
					p[0] = u; p[1] = 0.5f;
					p[2] = w; p[3] = 0.5f;
					p[4] = 1.0f; p[5] = 1.0f; p[6] = 1.0f;
					p[7] = c[i][0]; p[8] = c[i][1];
					p[9] = 0.5f;
				} else {
					p[0] = u; p[1] = 0.5f;
					p[2] = 1.0f; p[3] = 1.0f; p[4] = 1.0f;
					p[5] = c[i][0]; p[6] = c[i][1];
					p[7] = 0.5f;
				}
			}
		}
	return n;
}

static int tess_pass(unsigned tess, int variant, double *out_ms)
{
	const struct wc3c_texture_state tex0 = {
		.width = TEX_W, .height = TEX_H, .address = address0,
		.enabled = 1,
	};
	const struct wc3c_texture_state tex1 = {
		.width = TEX_W, .height = TEX_H, .address = address1,
		.enabled = 1,
	};
	int two_unit = variant != 0;
	unsigned stride = two_unit ? WC3C_ST2_FLOATS_PER_VERTEX :
				     WC3C_ST_FLOATS_PER_VERTEX;
	static float v[6 * 81 * WC3C_ST2_FLOATS_PER_VERTEX];
	unsigned passes = two_unit ? 1u : 2u;
	unsigned nverts, pass;
	double t0;

	if (tess * tess > 81)
		return -1;
	nverts = grid_quads(v, stride, two_unit, tess);

	t0 = now_s();
	for (pass = 0; pass < passes; pass++) {
		stream.count = 0;
		stream.entry_count = 0;
		stream.failed = 0;
		if (wc3c_emit_state_block(&stream, W, H))
			return -1;
		if (two_unit)
			wc3c_emit_texture_state_units(&stream, &tex0, &tex1,
						      NULL, NULL);
		else
			wc3c_emit_texture_state_units(&stream,
				pass ? &tex1 : &tex0,
				(const struct wc3c_texture_state *)0,
				NULL, NULL);
		if (variant == 1)
			wc3c_emit_triangles_attr(&stream, v, nverts, 0);
		else if (variant == 2)
			wc3c_emit_triangles_st2(&stream, v, nverts);
		else
			wc3c_emit_triangles_st(&stream, v, nverts);
		wc3c_emit_flush_trailer(&stream);
		if (stream.failed)
			return -1;
		if (submit_draw())
			return -1;
	}
	*out_ms = (now_s() - t0) * 1000.0;
	return 0;
}

static int run_tess(unsigned reps)
{
	double mpx = (double)W * H / 1e6;
	unsigned tess, r;

	printf("\n== fixed coverage (%.2f MPixel), varying tessellation ==\n",
	       mpx);
	printf("  tess  verts     2pass     attr    packed2u   attr/packed2u\n");
	if (clear_color(0x00000000))
		return 1;
	for (tess = 1; tess <= 9; tess += tess < 3 ? 1 : 3) {
		double best[3] = { 1e9, 1e9, 1e9 };
		int variant;

		for (variant = 0; variant < 3; variant++) {
			double ms;

			if (tess_pass(tess, variant, &ms))
				return 1;	/* warm */
			for (r = 0; r < reps; r++) {
				if (tess_pass(tess, variant, &ms))
					return 1;
				if (ms < best[variant])
					best[variant] = ms;
			}
		}
		printf("  %4u  %5u  %8.3f %8.3f %8.3f      %6.3fx\n",
		       tess, 6 * tess * tess, best[0], best[1], best[2],
		       best[1] / best[2]);
	}
	check(1, "the tessellation sweep completed");
	return 0;
}

static int run_bench(unsigned quads, unsigned reps)
{
	double one = 0.0, two = 0.0, pk = 0.0;
	double best_one = 1e9, best_two = 1e9, best_pk = 1e9;
	double mpx = (double)quads * W * H / 1e6;
	unsigned r;

	printf("\n== benchmark: %u viewport quad(s) = %.2f MPixel of covered "
	       "fragments ==\n", quads, mpx);
	if (clear_color(0x00000000))
		return 1;
	/* One untimed warm pass each: the first submission of a shape pays for
	 * state the rest reuse, and a benchmark that includes it is measuring
	 * the wrong thing. */
	if (bench_pass(quads, 1, &one) || bench_pass(quads, 0, &two) ||
	    bench_pass(quads, 2, &pk))
		return 1;
	for (r = 0; r < reps; r++) {
		if (bench_pass(quads, 1, &one) || bench_pass(quads, 0, &two) ||
		    bench_pass(quads, 2, &pk))
			return 1;
		if (one < best_one)
			best_one = one;
		if (two < best_two)
			best_two = two;
		if (pk < best_pk)
			best_pk = pk;
	}
	printf("  1 pass,  two units, per-attribute : %8.3f ms  %7.1f MPixel/s\n",
	       best_one, mpx / (best_one / 1000.0));
	printf("  2 passes, one unit, packed        : %8.3f ms  %7.1f MPixel/s\n",
	       best_two, mpx * 2.0 / (best_two / 1000.0));
	printf("  1 pass,  two units, PACKED coords  : %8.3f ms  %7.1f MPixel/s"
	       "  (wrong picture; isolates the mode)\n",
	       best_pk, mpx / (best_pk / 1000.0));
	printf("  ==> multitexture is %.2fx the wall time of two passes for the "
	       "same image\n", best_one / best_two);
	printf("  ==> per-attribute stream costs %.2fx the packed one at the same "
	       "coverage\n", best_one / best_pk);
	check(best_one > 0.0 && best_two > 0.0, "both variants completed");
	return 0;
}

static unsigned quad_coord(unsigned span, int upper)
{
	float lo = (1.0f - QUAD) * 0.5f * (float)span;
	float hi = (1.0f + QUAD) * 0.5f * (float)span;

	return (unsigned)(lo + (hi - lo) * (upper ? 0.75f : 0.25f));
}

static unsigned quad_at(unsigned span, float frac)
{
	float lo = (1.0f - QUAD) * 0.5f * (float)span;
	float hi = (1.0f + QUAD) * 0.5f * (float)span;

	return (unsigned)(lo + (hi - lo) * frac);
}

/*
 * Two sample points cannot tell a constant texel from a coordinate that has
 * been scaled or wrapped: with a projective q of 0.5 the quarter and
 * three-quarter points BOTH land on s = 0.5, which reads exactly like "the
 * coordinate never arrived".  So print the whole profile and let the pattern
 * speak -- 12 samples across the middle row and 12 down the middle column, one
 * character each.
 */
static char profile_char(struct rgb v)
{
	if (rgb_equal(v, dark_red))
		return 'r';
	if (rgb_equal(v, bright_red))
		return 'R';
	if (rgb_equal(v, dark_blue))
		return 'b';
	if (rgb_equal(v, bright_blue))
		return 'B';
	if (!v.r && !v.g && !v.b)
		return '.';
	if (v.r == v.g && v.g == v.b)
		return v.r > 0x80 ? 'W' : 'w';
	return '?';
}

#define PROFILE_N 12

static char profile_row[PROFILE_N + 1], profile_col[PROFILE_N + 1];

static unsigned transitions(const char *p)
{
	unsigned i, n = 0;

	for (i = 1; i < PROFILE_N; i++)
		if (p[i] != p[i - 1])
			n++;
	return n;
}

static void print_profiles(void)
{
	unsigned i;

	for (i = 0; i < PROFILE_N; i++) {
		float frac = (i + 0.5f) / (float)PROFILE_N;

		profile_row[i] = profile_char(read_rgb(quad_at(W, frac), H / 2));
		profile_col[i] = profile_char(read_rgb(W / 2, quad_at(H, frac)));
	}
	profile_row[PROFILE_N] = profile_col[PROFILE_N] = '\0';
	printf("  across (s0 0->1): %s   (%u transition(s))\n", profile_row,
	       transitions(profile_row));
	printf("  down   (s1 0->1): %s   (%u transition(s))\n", profile_col,
	       transitions(profile_col));
	printf("  legend: r/R = dark/bright red, b/B = dark/bright blue,"
	       " w/W = grey/white only, . = clear\n");
}

/*
 * PROBE-ONLY overrides, never driver defaults.
 *
 * `texcoord_fn_override` retargets register 51, the microcode
 * coordinate-generation selector.  The emitter ships 0xa6 because that is what
 * __TC3ValidateTexturing writes the moment unit 1 is enabled, but 0xa6 is a
 * selector whose hardware behaviour nobody has observed -- if the per-vertex
 * coordinate only reaches the units under a different code, this is how we find
 * out without guessing in the emitter.  Same instrument wc3dtexdraw used to
 * settle the single-unit case.
 *
 * `swap_textures` exchanges the two images.  If the picture follows the swap the
 * output is unit 0's texture; if it does not, the two units are sampling the
 * same one and the second sampler group overwrote the first.
 */
static uint32_t texcoord_fn_override;
static int swap_textures;
/*
 * `frag_block` appends the CMD_STATE_FRAGMENT block, which is the ONE structural
 * thing a real GL client's two-unit stream has and these gates do not: Mesa emits
 * it on every draw (wildcat_cs_begin), the probe never did, and a Mesa two-unit
 * draw comes out invisible while the same stream without the block draws.  So it
 * is the suspect, and this is the A/B that says whether the hardware cares --
 * with no depth, alpha, blend or scissor, so the block carries only the shared
 * geometry and vertex modes the texture block already established.
 */
static int frag_block;

/*
 * THE CULL GATE -- does execution routine 0x22 cull in the per-attribute stream?
 *
 * This is the one question standing between multitexture and being worth
 * enabling.  Two texture units and backface culling cannot be combined today:
 * the per-attribute position command carried routine 0x20, the non-culling one,
 * so Mesa refuses the hardware path for any two-unit draw with GL_CULL_FACE on
 * and a quarter of Quake III's draws fall onto softpipe's CPU vertex pipeline.
 *
 * The vendor's answer is routine 0x22 (__TC3VertexFunctionTable[0x8c], the
 * two-unit mask 0x84 plus the cull bit 8; the whole chain is cited above
 * wc3c_emit_triangles_attr_exec).  What the vendor image CANNOT say is whether
 * that routine actually culls when it is reached through this stream rather than
 * the packed one.  Only hardware can, and this is the instrument.
 *
 * SELF-CALIBRATING, deliberately.  Whether a given winding is front or back in
 * hardware device space is exactly what a y-flip argument gets wrong, so the
 * gate does not assume it: it draws the SAME quad twice, once in each winding,
 * in two separate screen regions, and reports which survived.
 *
 *   left  half   vertices in the order given          ("winding A")
 *   right half   the same triangles with two corners swapped ("winding B")
 *
 * Three outcomes are possible and all three are distinguished:
 *
 *   exactly one half painted  CULLED -- and the pass says which winding lived
 *   both halves painted       NOT CULLED (the routine draws, it just does not cull)
 *   neither half painted      NOTHING DRAWN (0x22 is wrong for this stream)
 *
 * Then it flips glCullFace between BACK and FRONT and requires the OTHER half to
 * survive.  Without that second run, a quad that vanished for any other reason
 * (a degenerate winding, a clip, a coordinate mistake) would read as a cull.
 */
enum cull_kind {
	CULL_ATTR2,	/* per-attribute, two units -- the subject */
	CULL_PACKED2,	/* packed ST2, two units -- same state, other stream */
	CULL_PACKED1,	/* packed ST, one unit -- the proven-culling control */
};

/*
 * Two triangles of a quad confined to one half of the viewport, in `stride`-float
 * vertices.  `winding_b` swaps the second and third corner of each triangle:
 * the same pixels, the opposite winding.
 */
static unsigned cull_quad_half(float *v, unsigned stride, int one_unit,
			       int right_half, int winding_b)
{
	static const unsigned order_a[6] = { 0, 1, 2, 0, 2, 3 };
	static const unsigned order_b[6] = { 0, 2, 1, 0, 3, 2 };
	const unsigned *order = winding_b ? order_b : order_a;
	const float x0 = right_half ?  0.05f : -QUAD;
	const float x1 = right_half ?  QUAD  : -0.05f;
	const float corner[4][2] = {
		{ x0, -QUAD }, { x1, -QUAD }, { x1, QUAD }, { x0, QUAD },
	};
	const float uv[4][2] = {
		{ 0.0f, 0.0f }, { 1.0f, 0.0f }, { 1.0f, 1.0f }, { 0.0f, 1.0f },
	};
	unsigned i;

	for (i = 0; i < 6; i++) {
		float *p = v + (size_t)i * stride;
		unsigned c = order[i];

		if (one_unit) {
			/* [s,t,r,g,b,x,y,z] */
			p[0] = uv[c][0];
			p[1] = coord_t0;
			p[2] = p[3] = p[4] = 1.0f;
			p[5] = corner[c][0];
			p[6] = corner[c][1];
			p[7] = 0.0f;
		} else {
			put_vertex(p, uv[c][0], uv[c][1], corner[c][0],
				   corner[c][1]);
		}
	}
	return 6;
}

/* Is the centre of one half painted at all? */
static int half_painted(int right_half)
{
	unsigned x = right_half ? quad_at(W, 0.75f) : quad_at(W, 0.25f);
	unsigned y = quad_at(H, 0.5f);
	struct rgb v = read_rgb(x, y);

	return !(v.r == 0 && v.g == 0 && v.b == 0);
}

/*
 * PROBE-ONLY: the vendor's THIRD cull mechanism, which this driver never emits.
 *
 * __TC3ValidateSystem@0013738c writes the per-face cull functions as
 *
 *     base = (dwVertexOutputFunction == 0xbe) ? 0xc5 : 0xc4;
 *     front face CCW:  back  = (cull && mode == GL_FRONT) ? 0xc6 : base;
 *                      front = (cull && mode == GL_BACK)  ? 0xc6 : base;
 *     emit {0x1c413002, front, back}
 *
 * so 0xc6 IS the discard function and 0xc4/0xc5 are the pass-through pair for the
 * untextured and textured vertex output functions.  wc3c_emit_default_state_cull
 * and wc3c_emit_texture_state_units both write only the pass-through pair, and
 * the single-unit path still culls -- routine 0x1b does it on its own.  Whether
 * the two-unit routine 0x22 needs the 0xc6 packet is exactly what this override
 * answers, and it needs no kernel change: the STATE_RASTER class validates the
 * header and the length of 0x1c413002 and not its payload.
 */
static int cull_fn_packet;	/* 1 = vendor slots, 2 = swapped, 3 = both 0xc6 */

static const char *cull_kind_name(enum cull_kind kind)
{
	return kind == CULL_ATTR2 ? "per-attribute, two units" :
	       kind == CULL_PACKED2 ? "packed ST2, two units" :
	       "packed ST, one unit";
}

static int run_cull_gate(enum cull_kind kind, int cull_front,
			 uint32_t exec_function, int *out_a, int *out_b)
{
	const int one_unit = kind == CULL_PACKED1;
	const unsigned stride = one_unit ? WC3C_ST_FLOATS_PER_VERTEX :
					   WC3C_ST2_FLOATS_PER_VERTEX;
	const struct wc3c_texture_state tex0 = {
		.width = TEX_W, .height = TEX_H, .address = address0, .enabled = 1,
	};
	const struct wc3c_texture_state tex1 = {
		.width = TEX_W, .height = TEX_H, .address = address1, .enabled = 1,
	};
	const struct wc3c_cull_state cull = {
		.enabled = 1, .cull_front = cull_front, .front_ccw = 1,
	};
	const struct wc3c_fragment_state frag = {
		.texture = 0x00060000u,
		.texture_units = one_unit ? 1u : 2u,
	};
	float v[12 * WC3C_ST2_FLOATS_PER_VERTEX];
	unsigned nv;

	*out_a = *out_b = 0;
	if (clear_color(0x00000000)) {
		fprintf(stderr, "CLEAR failed: %s\n", strerror(errno));
		return 1;
	}
	if (wc3c_emit_state_block_hw(&stream, W, H, (const float *)0, &cull)) {
		check(0, "state block with culling builds");
		return 1;
	}
	wc3c_emit_texture_state_units(&stream, &tex0,
				      one_unit ? (const struct wc3c_texture_state *)0 :
						 &tex1, &frag, NULL);
	wc3c_emit_fragment_state(&stream, &frag);
	if (cull_fn_packet == 1) {
		/* What the driver now ships: the emitter's own composition. */
		wc3c_emit_cull_functions(&stream, &cull, 1);
	} else if (cull_fn_packet) {
		/*
		 * The two alternatives the first hardware run had to distinguish,
		 * kept because they are what PROVED the rule: mode 2 is the
		 * emitter's pair swapped -- the assignment a literal reading of
		 * the vendor's field names gives -- and mode 3 sets both, which is
		 * what showed 0xc6 to be "discard this face".
		 */
		uint32_t fn[2];

		wc3c_cull_functions(&cull, 1, fn);
		if (cull_fn_packet == 3)
			fn[0] = fn[1] = 0xc6u;
		wc3c_begin(&stream, WC3C_CMD_STATE_RASTER);
		wc3c_put(&stream, 0x1c413002);
		wc3c_put(&stream, cull_fn_packet == 3 ? fn[0] : fn[1]);
		wc3c_put(&stream, cull_fn_packet == 3 ? fn[1] : fn[0]);
		wc3c_end(&stream);
	}
	/* Winding A on the left, winding B on the right, in ONE primitive, so
	 * the only difference between the halves is the vertex order. */
	nv = cull_quad_half(v, stride, one_unit, 0, 0);
	nv += cull_quad_half(v + (size_t)nv * stride, stride, one_unit, 1, 1);
	switch (kind) {
	case CULL_ATTR2:
		wc3c_emit_triangles_attr_exec(&stream, v, nv, 0, exec_function);
		break;
	case CULL_PACKED2:
		wc3c_emit_triangles_iva(&stream, v, nv, stride, 0x70023400,
					exec_function);
		break;
	case CULL_PACKED1:
		wc3c_emit_triangles_iva(&stream, v, nv, stride, 0x70013400,
					exec_function);
		break;
	}
	wc3c_emit_flush_trailer(&stream);
	if (stream.failed) {
		check(0, "culling draw stream builds");
		return 1;
	}
	printf("  %s, routine %#x, cull %s%s: %u words, %u entries\n",
	       cull_kind_name(kind), exec_function,
	       cull_front ? "FRONT" : "BACK",
	       cull_fn_packet == 1 ? ", + 0xc6 cull fn" :
	       cull_fn_packet == 2 ? ", + 0xc6 cull fn (slots swapped)" :
	       cull_fn_packet == 3 ? ", + 0xc6 in BOTH slots" : "",
	       stream.count, stream.entry_count);
	if (getenv("WC3D_DUMP_STREAM")) {
		unsigned k;

		printf("stream dump %u words\n", stream.count);
		for (k = 0; k < stream.count; k++)
			printf(" %08x%s", command[k], (k % 8) == 7 ? "\n" : "");
		if (stream.count % 8)
			printf("\n");
	}
	if (submit_draw()) {
		/* A REJECTED submission is a result, not an error: the kernel
		 * validator may not accept this routine.  Say which. */
		printf("  ==> REFUSED (kernel validator or unfinished DRAW)\n");
		return 1;
	}
	*out_a = half_painted(0);
	*out_b = half_painted(1);
	printf("    winding A (left) %s, winding B (right) %s\n",
	       *out_a ? "PAINTED" : "absent", *out_b ? "PAINTED" : "absent");
	return 0;
}

/*
 * Report one configuration's verdict without asserting it, so the three
 * configurations can be compared afterwards.
 */
static const char *cull_verdict(int a, int b)
{
	if (a && b)
		return "BOTH DREW -- no culling";
	if (!a && !b)
		return "NEITHER DREW -- the routine is wrong for this stream";
	return a ? "CULLED, winding A survived" : "CULLED, winding B survived";
}

static int run_cull(void)
{
	int ref_a, ref_b, a, b, ok;

	printf("\n== two units and backface culling ==\n");
	/*
	 * THE REFERENCE.  One textured unit with routine 0x1b is the path Quake III
	 * runs on today, so it defines which winding is supposed to survive.  If
	 * this does not cull, nothing below means anything and the fault is in the
	 * probe's own state rather than in the two-unit path.
	 */
	if (run_cull_gate(CULL_PACKED1, 0, WC3C_EXEC_FUNCTION_CULL_TEX,
			  &ref_a, &ref_b))
		return 1;
	printf("    => %s\n", cull_verdict(ref_a, ref_b));
	check(ref_a != ref_b,
	      "REFERENCE: one unit, routine 0x1b, culls one winding");
	if (ref_a == ref_b)
		return 1;

	/* THE SUBJECT: what the driver now emits for two units with culling --
	 * the per-attribute stream, routine 0x22, and the 0xc6 cull function. */
	cull_fn_packet = 1;
	if (run_cull_gate(CULL_ATTR2, 0, WC3C_EXEC_FUNCTION_CULL_STR, &a, &b)) {
		cull_fn_packet = 0;
		return 1;
	}
	printf("    => %s\n", cull_verdict(a, b));
	ok = (a == ref_a && b == ref_b);
	check(ok, "two units cull the SAME winding as the one-unit reference");

	/* The direction has to be ours to choose. */
	if (!run_cull_gate(CULL_ATTR2, 1, WC3C_EXEC_FUNCTION_CULL_STR, &a, &b)) {
		printf("    => %s\n", cull_verdict(a, b));
		check(a == ref_b && b == ref_a,
		      "glCullFace(GL_FRONT) culls the other winding");
	} else {
		ok = 0;
	}

	/* The same state through the packed two-unit stream: the mechanism is the
	 * routine and the register, not the primitive form. */
	if (!run_cull_gate(CULL_PACKED2, 0, WC3C_EXEC_FUNCTION_CULL_STR, &a, &b)) {
		printf("    => %s\n", cull_verdict(a, b));
		check(a == ref_a && b == ref_b,
		      "the packed two-unit stream culls the same winding");
	} else {
		ok = 0;
	}

	/*
	 * BOTH HALVES OF THE MECHANISM ARE NECESSARY, and these two runs are what
	 * say so: the routine without the register, and the register without the
	 * routine.  Each must draw BOTH windings.
	 */
	if (!run_cull_gate(CULL_ATTR2, 0, WC3C_EXEC_FUNCTION_STR, &a, &b)) {
		printf("    => %s\n", cull_verdict(a, b));
		check(a && b, "routine 0x20 with the 0xc6 register draws both -- "
		      "the routine is necessary");
	} else {
		ok = 0;
	}
	cull_fn_packet = 0;
	if (!run_cull_gate(CULL_ATTR2, 0, WC3C_EXEC_FUNCTION_CULL_STR, &a, &b)) {
		printf("    => %s\n", cull_verdict(a, b));
		check(a && b, "routine 0x22 without the 0xc6 register draws both "
		      "-- the register is necessary");
	} else {
		ok = 0;
	}

	/*
	 * The two readings the first hardware run had to separate, kept as a
	 * regression on the polarity: the swapped pair culls the WRONG winding and
	 * 0xc6 in both slots draws nothing.  If either of these ever changes, the
	 * rule in wc3c_cull_functions is wrong for the new firmware.
	 */
	cull_fn_packet = 2;
	if (!run_cull_gate(CULL_ATTR2, 0, WC3C_EXEC_FUNCTION_CULL_STR, &a, &b)) {
		printf("    => %s\n", cull_verdict(a, b));
		check(a == ref_b && b == ref_a,
		      "the swapped pair culls the OTHER winding -- the slot order "
		      "is what the hardware run pinned");
	} else {
		ok = 0;
	}
	cull_fn_packet = 3;
	if (!run_cull_gate(CULL_ATTR2, 0, WC3C_EXEC_FUNCTION_CULL_STR, &a, &b)) {
		printf("    => %s\n", cull_verdict(a, b));
		check(!a && !b, "0xc6 in both slots draws nothing -- 0xc6 is "
		      "discard this face");
	} else {
		ok = 0;
	}
	cull_fn_packet = 0;
	return ok ? 0 : 1;
}

static int run_gate(const char *title)
{
	const struct wc3c_texture_state tex0 = {
		.width = TEX_W, .height = TEX_H,
		.address = swap_textures ? address1 : address0,
		.enabled = 1,
	};
	const struct wc3c_texture_state tex1 = {
		.width = TEX_W, .height = TEX_H,
		.address = swap_textures ? address0 : address1,
		.enabled = 1,
	};
	unsigned left = quad_coord(W, 0), right = quad_coord(W, 1);
	unsigned top = quad_coord(H, 0), bottom = quad_coord(H, 1);
	struct rgb tl, tr, bl, br;
	int left_ok, right_ok, flipped;

	printf("\n== %s ==\n", title);
	if (clear_color(0x00000000)) {
		fprintf(stderr, "CLEAR failed: %s\n", strerror(errno));
		return 1;
	}
	stream.count = 0;
	stream.entry_count = 0;
	stream.failed = 0;
	if (wc3c_emit_state_block(&stream, W, H)) {
		check(0, "two-unit state block builds");
		return 1;
	}
	{
		const struct wc3c_fragment_state frag = {
			.texture = 0x00060000u,
			.texture_units = quad_one_unit_q ? 1u : 2u,
		};

		wc3c_emit_texture_state_units(&stream, &tex0,
					      quad_one_unit_q ? NULL : &tex1,
					      frag_block ? &frag : NULL, NULL);
		/* LAST among the state blocks, as wildcat_cs_begin emits it and
		 * as the kernel's "next entry must be VMODES" arming requires. */
		if (frag_block)
			wc3c_emit_fragment_state(&stream, &frag);
		emit_quad();
	}
	wc3c_emit_flush_trailer(&stream);
	if (stream.failed) {
		check(0, "two-unit draw stream builds");
		return 1;
	}
	if (texcoord_fn_override) {
		unsigned k;

		for (k = 0; k + 1 < stream.count; k++)
			if (command[k] == 0x1c019801) {
				printf("  override: texcoord function %#x -> %#x\n",
				       command[k + 1], texcoord_fn_override);
				command[k + 1] = texcoord_fn_override;
			}
	}
	printf("  stream: %u words, %u entries%s\n", stream.count,
	       stream.entry_count, swap_textures ? " (textures swapped)" : "");
	/*
	 * WC3D_DUMP_STREAM prints the built stream in the same host word order
	 * Mesa's WILDCAT_DUMP_STREAM uses, so a stream that draws here and one
	 * that does not draw there can be diffed word for word.  That comparison
	 * is what found the shared routing word; without it the only handle on a
	 * Mesa-only failure is guesswork about which of ~30 packets differs.
	 */
	if (getenv("WC3D_DUMP_STREAM")) {
		unsigned k;

		printf("stream dump %u words\n", stream.count);
		for (k = 0; k < stream.count; k++)
			printf(" %08x%s", command[k],
			       (k % 8) == 7 ? "\n" : "");
		if (stream.count % 8)
			printf("\n");
	}
	if (submit_draw()) {
		check(0, "two-unit DRAW completes");
		return 1;
	}
	check(1, "two-unit DRAW completes");

	tl = read_rgb(left, top);
	tr = read_rgb(right, top);
	bl = read_rgb(left, bottom);
	br = read_rgb(right, bottom);
	printf("  (%4u,%4u)=%-6s  (%4u,%4u)=%-6s\n", left, top, classify(tl),
	       right, top, classify(tr));
	printf("  (%4u,%4u)=%-6s  (%4u,%4u)=%-6s\n", left, bottom,
	       classify(bl), right, bottom, classify(br));
	print_profiles();

	if (quad_same_coords) {
		/*
		 * The control: both units handed the same coordinate pair, so
		 * the two textures agree on which half they are in and the
		 * picture must be two COLUMNS -- dark red on the left, bright
		 * blue on the right -- with no vertical variation at all.
		 */
		int columns = rgb_equal(tl, bl) && rgb_equal(tr, br) &&
			      !rgb_equal(tl, tr);

		check(columns,
		      "the same-coordinate control paints two columns");
		if (columns)
			printf("  control: unit 0 %s, unit 1 %s\n",
			       tl.r == 0x40 || tl.b == 0x40 ? "modulates" :
							      "saturates",
			       tl.r != tl.b ? "contributes colour" :
					      "CONTRIBUTES NOTHING");
		return columns ? 0 : 1;
	}

	/*
	 * WHAT THE HARDWARE ACTUALLY DOES, settled  and asserted here
	 * so it stays settled.  The four packed floats are ONE PROJECTIVE
	 * (s,t,r,q) coordinate -- which is exactly what the header's
	 * four-component code says -- and both units sample from it:
	 *
	 *   float 3 = 0.5 -> the profile shows the texture TWICE across the quad
	 *                    (s/q = 2u, wrapped): "rrrRRRrrrRRR"
	 *   float 3 = 1.0 -> one clean transition at the middle: "rrrrrrRRRRRR"
	 *
	 * so float 3 is q, not a second t.  Unit 1 gets no per-vertex coordinate
	 * at all: its sample is constant down the whole column, and which
	 * constant depends on register 51 (0xa6 samples the s<0.5 half, 0xa0 the
	 * s>0.5 half).
	 *
	 * The three things that ARE right are worth holding onto, because they
	 * are the whole two-unit state bar the coordinate: both units sample,
	 * each from its own texture (the `swap` control exchanges the
	 * contributions), and both GL_MODULATE equations multiply.
	 */
	/*
	 * The assertions are on the PROFILES, not the corner samples, and they
	 * are orientation-agnostic -- swapping which image sits on which unit
	 * changes every colour and none of these facts.
	 *
	 * `expect` is the projective proof: the number of half-texture
	 * transitions across a quad whose s runs 0..1 is one for q = 1 and three
	 * for q = 0.5, because s/q then covers 0..2 and wraps.  Predicting three
	 * BEFORE looking is what turns "float 3 behaves oddly" into "float 3 is
	 * q".
	 */
	if (attr_stream) {
		/*
		 * THE PER-ATTRIBUTE STREAM.  Each unit now gets its own
		 * 0x3000200N / 0x3000f00N command every vertex, so float 0 must
		 * move unit 0's sample across the quad and float 2 must move
		 * unit 1's down it -- one transition on EACH axis, independently.
		 * That is the thing the packed vertex could not do.
		 */
		left_ok = transitions(profile_row) == 1;
		right_ok = transitions(profile_col) == 1;
		check(left_ok,
		      "unit 0's coordinate varies across: one transition");
		check(right_ok,
		      "unit 1's OWN coordinate varies down: one transition");
		check(left_ok && right_ok &&
		      (profile_row[0] != profile_col[PROFILE_N - 1]),
		      "the two units sample independently, on different axes");
		if (left_ok && right_ok)
			printf("  ==> 0x3000f002 delivers a SECOND per-vertex "
			       "coordinate set to unit 1\n");
		else
			printf("  ==> the per-attribute stream did not separate "
			       "the two units\n");
		return left_ok && right_ok ? 0 : 1;
	}

	if (quad_qvary) {
		unsigned k = 0, i;

		for (i = 1; i < PROFILE_N; i++)
			if (profile_row[i] != profile_row[i - 1]) {
				k = i;
				break;
			}
		left_ok = transitions(profile_row) == 1;
		check(left_ok, "q varying 1 -> 3: one half-texture transition");
		/* sample i sits at (i + 0.5) / 12: a boundary at 1/4 (or 3/4
		 * mirrored) falls between samples 2 and 3 (8 and 9), the middle
		 * between 5 and 6. */
		printf("  transition before sample %u of %u: %s\n", k, PROFILE_N,
		       k == 3 || k == 9 ? "PER FRAGMENT (GL's projective rule)" :
		       k == 6 ? "PER VERTEX (s/q interpolated)" : "neither");
		check(left_ok && (k == 3 || k == 9),
		      "the divide by q is per fragment");
		return left_ok && (k == 3 || k == 9) ? 0 : 1;
	}
	{
		unsigned expect = coord_t1 == 1.0f ? 1u : 3u;

		left_ok = transitions(profile_row) == expect;
		right_ok = transitions(profile_col) == 0;
		flipped = 0;
		check(left_ok,
		      coord_t1 == 1.0f ?
		      "q = 1: unit 0's coordinate arrives with one transition" :
		      "q = 0.5: unit 0's s is halved into three transitions");
		check(right_ok,
		      "unit 1 gets NO per-vertex coordinate: constant down the column");
		check(profile_col[0] != '.' &&
		      profile_col[0] != 'w' && profile_col[0] != 'W',
		      "unit 1 still contributes its own texture's colour");
		printf("  ==> four packed floats are ONE projective (s,t,r,q) "
		       "set, not two (s,t) pairs\n");
		printf("  ==> a second coordinate set needs the vendor's "
		       "per-attribute 0x3000f00N command\n");
		(void)flipped;
		return left_ok && right_ok ? 0 : 1;
	}
}

int main(int argc, char **argv)
{
	const char *node = argc > 1 ? argv[1] : "/dev/dri/card0";
	const char *which = argc > 2 ? argv[2] : NULL;
	struct drm_wildcat_get_info info = { .size = sizeof(info) };
	struct drm_wildcat_texture t0, t1;
	uint8_t *texels0 = NULL, *texels1 = NULL;
	int have0 = 0, have1 = 0;
	int ret = 1;

	fd = open(node, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		perror(node);
		return 1;
	}
	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_GET_INFO, &info)) {
		perror("GET_INFO");
		goto close_fd;
	}
	printf("ABI %u.%u features %#llx\n", info.abi_major, info.abi_minor,
	       (unsigned long long)info.features);
	check(info.features & DRM_WILDCAT_FEATURE_MULTITEXTURE,
	      "FEATURE_MULTITEXTURE advertised");
	if (!(info.features & DRM_WILDCAT_FEATURE_MULTITEXTURE))
		goto close_fd;

	/* double_buffer is a bool parameter, so the module reports it as N. */
	if (!require_parameter("display_target", "1") ||
	    !require_parameter("double_buffer", "N") ||
	    !require_parameter("pbuffer_clear", "0"))
		goto close_fd;
	if (do_modeset() || map_bar0())
		goto undo;

	texels0 = malloc((size_t)TEX_W * TEX_H * 4);
	texels1 = malloc((size_t)TEX_W * TEX_H * 4);
	if (!texels0 || !texels1)
		goto undo;
	fill_unit0(texels0);
	fill_unit1(texels1);

	memset(&t0, 0, sizeof(t0));
	t0.size = sizeof(t0);
	t0.op = DRM_WILDCAT_TEX_ALLOC;
	t0.format = DRM_WILDCAT_TEX_FORMAT_RGBA8;
	t0.width = TEX_W;
	t0.height = TEX_H;
	t0.target = DRM_WILDCAT_TEX_TARGET_2D;
	t0.depth = 1;
	t1 = t0;
	if (tex_ioctl(&t0)) {
		perror("TEX_ALLOC unit 0");
		goto free_texels;
	}
	have0 = 1;
	if (tex_ioctl(&t1)) {
		perror("TEX_ALLOC unit 1");
		goto free_tex;
	}
	have1 = 1;
	address0 = t0.address;
	address1 = t1.address;
	printf("TEX_ALLOC unit0 -> %u, unit1 -> %u (%u blocks each)\n",
	       address0, address1, t0.blocks);
	if (address0 == address1) {
		check(0, "the two allocations must not share an address");
		goto free_tex;
	}

	t0.op = DRM_WILDCAT_TEX_UPLOAD;
	t0.data = (uintptr_t)texels0;
	t0.data_size = (size_t)TEX_W * TEX_H * 4;
	t1.op = DRM_WILDCAT_TEX_UPLOAD;
	t1.data = (uintptr_t)texels1;
	t1.data_size = (size_t)TEX_W * TEX_H * 4;
	if (tex_ioctl(&t0) || tex_ioctl(&t1)) {
		perror("TEX_UPLOAD");
		goto free_tex;
	}
	check(1, "both textures upload");

	ret = 0;
	/*
	 * The default run is the one that settled the question: float 3 = 1.0, so
	 * a projective divide is invisible and unit 0's coordinate arrives
	 * exactly.  Compare it with `split` (float 3 = 0.5), whose profile shows
	 * the texture twice across the quad -- that pair is the proof that float
	 * 3 is q.
	 */
	if (!which || !strcmp(which, "q1")) {
		coord_t1 = 1.0f;
		ret |= run_gate("two units, four packed floats, q = 1.0");
		coord_t1 = 0.5f;
	}
	if (which && !strcmp(which, "qvary")) {
		quad_qvary = 1;
		ret |= run_gate("projective q varying across the quad");
		quad_qvary = 0;
	}
	if (which && !strcmp(which, "qvary1")) {
		const char *e = getenv("WC3D_QEXEC");

		if (e)
			one_unit_q_exec = (uint32_t)strtoul(e, NULL, 0);
		quad_qvary = 1;
		quad_one_unit_q = 1;
		ret |= run_gate("projective q varying, ONE unit");
		quad_one_unit_q = 0;
		quad_qvary = 0;
	}
	if (which && !strcmp(which, "same")) {
		quad_same_coords = 1;
		ret |= run_gate("control: both units, one coordinate pair");
		quad_same_coords = 0;
	}
	if (which && !strcmp(which, "swap")) {
		swap_textures = 1;
		ret |= run_gate("control: the two images exchanged");
		swap_textures = 0;
	}
	/*
	 * If the four floats are one projective (s,t,r,q), float 3 = 1.0 is the
	 * only value that leaves the divide invisible -- and float 1 = 0 puts t
	 * at the bottom edge instead of the middle, so a set that arrives as
	 * (s,t) still samples the same row of a texture that does not vary in t.
	 */
	if (which && !strncmp(which, "bench", 5)) {
		unsigned quads = (unsigned)strtoul(which + 5, NULL, 10);

		if (!quads)
			quads = 4;
		ret |= run_bench(quads, 5);
	}
	if (which && !strcmp(which, "tess"))
		ret |= run_tess(3);
	if (which && !strcmp(which, "q1t0")) {
		coord_t0 = 0.0f;
		coord_t1 = 1.0f;
		ret |= run_gate("probe: float 1 = 0.0, float 3 = 1.0");
		coord_t0 = 0.5f;
		coord_t1 = 0.5f;
	}
	if (which && !strncmp(which, "fn", 2)) {
		texcoord_fn_override = (uint32_t)strtoul(which + 2, NULL, 16);
		ret |= run_gate("probe: texcoord function override");
		texcoord_fn_override = 0;
	}
	if (!which || !strcmp(which, "split"))
		ret |= run_gate("comparison: the same run with q = 0.5");
	/* ABI 1.25: the same quad through the per-attribute stream. */
	if (!which || !strcmp(which, "attr")) {
		if (!(info.features & DRM_WILDCAT_FEATURE_MULTITEX_COORDS)) {
			check(0, "FEATURE_MULTITEX_COORDS advertised");
			ret |= 1;
		} else {
			attr_stream = 1;
			coord_t1 = 1.0f;
			ret |= run_gate("per-attribute stream: two coordinate sets");
			coord_t1 = 0.5f;
			attr_stream = 0;
		}
	}
	/*
	 * The same per-attribute gate with a CMD_STATE_FRAGMENT block appended --
	 * the one thing a real GL client's stream adds and these gates never did.
	 * If the picture survives, the block is innocent and a Mesa two-unit draw
	 * that comes out invisible is failing on something else; if it does not,
	 * this is where two units and fragment state disagree.
	 */
	/*
	 * ABI 1.27: culling through the per-attribute stream.  Needs the widened
	 * validator; against an older kernel the DRAW is rejected and the gate
	 * says so instead of reporting a verdict.
	 */
	if (which && !strcmp(which, "cull")) {
		if (!(info.features & DRM_WILDCAT_FEATURE_MULTITEX_COORDS)) {
			check(0, "FEATURE_MULTITEX_COORDS advertised");
			ret |= 1;
		} else {
			coord_t1 = 1.0f;
			ret |= run_cull();
			coord_t1 = 0.5f;
		}
	}
	if (which && !strcmp(which, "attrfrag")) {
		if (!(info.features & DRM_WILDCAT_FEATURE_MULTITEX_COORDS)) {
			check(0, "FEATURE_MULTITEX_COORDS advertised");
			ret |= 1;
		} else {
			attr_stream = 1;
			frag_block = 1;
			coord_t1 = 1.0f;
			ret |= run_gate("per-attribute stream + fragment state "
					"block");
			coord_t1 = 0.5f;
			frag_block = 0;
			attr_stream = 0;
		}
	}

free_tex:
	t0.op = DRM_WILDCAT_TEX_FREE;
	t0.data = 0;
	t0.data_size = 0;
	t1.op = DRM_WILDCAT_TEX_FREE;
	t1.data = 0;
	t1.data_size = 0;
	if (have1 && tex_ioctl(&t1))
		perror("TEX_FREE unit 1");
	if (have0 && tex_ioctl(&t0))
		perror("TEX_FREE unit 0");
free_texels:
	free(texels0);
	free(texels1);
undo:
	if (bar0)
		munmap((void *)bar0, bar0_size);
	undo_modeset();
close_fd:
	close(fd);
	printf("\n%s: %d failure(s)\n", failures ? "FAIL" : "PASS", failures);
	return failures || ret ? 1 : 0;
}
