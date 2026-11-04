// SPDX-License-Identifier: MIT
/*
 * Where does the Wildcat sampler think the texture ends?
 *
 * piglit's `texwrap {1d,2d,3d} * bordercolor` all fail the same way: the
 * driver returns the border colour at a probe point where the test expects a
 * real texel (docs/15-testing-and-instruments.md section 15.9 section 3, which
 * also eliminates NPOT padding and GL texture borders as explanations).  So
 * CLAMP_TO_BORDER and wildcat_vbuf_border_color() both work; what is unknown
 * is *where the hardware's border region begins*.
 *
 * This measures that, and it measures it without trusting any assumption of
 * mine about the viewport, pixel centres or the t flip.  Each axis is swept
 * TWICE over the same geometry:
 *
 *   - a CLAMP_TO_EDGE control, which never shows the border colour, and whose
 *     visible texel-index transitions give the affine map from window pixel to
 *     texture coordinate u = coord * N *as the hardware computes it*;
 *   - a CLAMP_TO_BORDER run, whose outermost non-border pixel is converted to
 *     u through that same measured map.
 *
 * GL requires the border to begin exactly at u < 0 and u >= N: for NEAREST the
 * texel index is floor(u), and only -1 and N select the border.  Anything else
 * is the bug, and the measurement says which -- a half-texel offset (the
 * hardware clamping at texel centres) and a one-texel offset (an off-by-one in
 * the extent) are the two candidates, and they are 42 window pixels apart here,
 * so they cannot be confused.
 *
 * The texture encodes its own indices: texel (x,y) is red 16x+8, green 16y+8,
 * blue 0x40, so one sample names the texel it came from.  The border is
 * ff/00/ff, which no texel can produce (red maxes at 0x78).  Vertex colour is
 * white, so MODULATE passes texels through unchanged.
 *
 * Scaffolding (modeset, surfaceless EGL, FBO, double-read BAR0 verdict) is
 * glnativetexdraw's; the two hardware rules noted there apply here too.  Needs
 * the same module configuration: ucode=2 display_target=1 double_buffer=0
 * pbuffer_clear=0.
 *
 * Build and run on the blade:
 *   cc -O2 -Wall -Wextra -Werror -o glnativetexborder glnativetexborder.c \
 *      $(pkg-config --cflags --libs libdrm gbm egl gl)
 *   cd /root/mesa && meson devenv -C b-wildcat \
 *      env WILDCAT_NATIVE=2 /root/wildcat/glnativetexborder
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/mman.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <gbm.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include "../../wildcat_bar_guard.h"

#include "../../wildcat_drm.h"

#ifndef GL_CLAMP_TO_BORDER
#define GL_CLAMP_TO_BORDER 0x812D
#endif

#define W 1280
#define H 1024

#define FBO_W 1024
#define FBO_H 1024

/* texwrap's SIZE_POT, so the geometry of the bug is reproduced exactly. */
#define TEX_N 8

/* The sweep, in texture coordinates, across the full viewport width/height.
 * -0.25 .. 1.25 puts two texels of "outside" at each end -- the same overhang
 * texwrap uses -- and leaves the boundary ~170 pixels clear of the edge. */
#define SWEEP_LO (-0.25f)
#define SWEEP_HI (1.25f)

#define CLEAR_R 0.20f
#define CLEAR_G 0.10f
#define CLEAR_B 0.40f

static int fd;
static uint32_t fb_id, fb_handle;
static int failures;

static void check(int condition, const char *what)
{
	printf("  [%s] %s\n", condition ? "PASS" : "FAIL", what);
	if (!condition)
		failures++;
}

/* ---- module/feature preconditions (glnativetexdraw's) -------------------- */

static int param_is(const char *name, const char *want)
{
	char path[128], buf[32];
	FILE *f;

	snprintf(path, sizeof(path),
		 "/sys/module/wildcat_kms/parameters/%s", name);
	f = fopen(path, "r");
	if (!f)
		return 0;
	if (!fgets(buf, sizeof(buf), f)) {
		fclose(f);
		return 0;
	}
	fclose(f);
	buf[strcspn(buf, "\n")] = 0;
	if (!strcmp(buf, "Y"))
		strcpy(buf, "1");
	else if (!strcmp(buf, "N"))
		strcpy(buf, "0");
	return strcmp(buf, want) == 0;
}

static int require_configuration(void)
{
	struct drm_wildcat_get_info info = { .size = sizeof(info) };
	static const struct { const char *name, *want; } params[] = {
		{ "ucode", "2" }, { "display_target", "1" },
		{ "double_buffer", "0" }, { "pbuffer_clear", "0" },
	};
	unsigned i;
	int ok = 1;

	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_GET_INFO, &info)) {
		perror("GET_INFO");
		return 0;
	}
	printf("abi=%u.%u features=0x%llx\n", info.abi_major, info.abi_minor,
	       (unsigned long long)info.features);
	if (!(info.features & DRM_WILDCAT_FEATURE_TEXTURE_SAMPLE)) {
		fprintf(stderr, "kernel lacks FEATURE_TEXTURE_SAMPLE\n");
		ok = 0;
	}
	for (i = 0; i < sizeof(params) / sizeof(params[0]); i++) {
		if (param_is(params[i].name, params[i].want))
			continue;
		fprintf(stderr,
			"module parameter %s != %s; these are the defaults, so "
			"\"rmmod wildcat_kms; insmod wildcat_kms.ko\" should "
			"be enough\n",
			params[i].name, params[i].want);
		ok = 0;
	}
	return ok;
}

/* ---- FBO entry points ---------------------------------------------------- */

static void (*p_gen_framebuffers)(GLsizei, GLuint *);
static void (*p_bind_framebuffer)(GLenum, GLuint);
static void (*p_framebuffer_texture2d)(GLenum, GLenum, GLenum, GLuint, GLint);
static GLenum (*p_check_framebuffer_status)(GLenum);

#define GL_FRAMEBUFFER_TARGET 0x8D40
#define GL_COLOR_ATTACHMENT_0 0x8CE0
#define GL_FRAMEBUFFER_IS_COMPLETE 0x8CD5

static void *resolve(const char *core, const char *ext)
{
	void *fn = (void *)eglGetProcAddress(core);

	return fn ? fn : (void *)eglGetProcAddress(ext);
}

static int resolve_fbo_entry_points(void)
{
	p_gen_framebuffers = resolve("glGenFramebuffers", "glGenFramebuffersEXT");
	p_bind_framebuffer = resolve("glBindFramebuffer", "glBindFramebufferEXT");
	p_framebuffer_texture2d = resolve("glFramebufferTexture2D",
					  "glFramebufferTexture2DEXT");
	p_check_framebuffer_status = resolve("glCheckFramebufferStatus",
					     "glCheckFramebufferStatusEXT");
	return p_gen_framebuffers && p_bind_framebuffer &&
	       p_framebuffer_texture2d && p_check_framebuffer_status;
}

static int make_fbo(void)
{
	GLuint texture = 0, framebuffer = 0;
	GLenum status;

	glGenTextures(1, &texture);
	glBindTexture(GL_TEXTURE_2D, texture);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, FBO_W, FBO_H, 0, GL_RGBA,
		     GL_UNSIGNED_BYTE, NULL);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

	p_gen_framebuffers(1, &framebuffer);
	p_bind_framebuffer(GL_FRAMEBUFFER_TARGET, framebuffer);
	p_framebuffer_texture2d(GL_FRAMEBUFFER_TARGET, GL_COLOR_ATTACHMENT_0,
				GL_TEXTURE_2D, texture, 0);
	glBindTexture(GL_TEXTURE_2D, 0);

	status = p_check_framebuffer_status(GL_FRAMEBUFFER_TARGET);
	printf("fbo=%ux%u status=0x%x\n", FBO_W, FBO_H, status);
	return status == GL_FRAMEBUFFER_IS_COMPLETE;
}

static int egl_fail(const char *what)
{
	fprintf(stderr, "%s failed: EGL error 0x%x\n", what, eglGetError());
	return 1;
}

/* ---- modeset (glnativetriangle's) ---------------------------------------- */

static int do_modeset(void)
{
	struct drm_mode_create_dumb creq = { 0 };
	drmModeRes *res = drmModeGetResources(fd);
	drmModeConnector *conn = NULL;
	drmModeModeInfo mode;
	int i, index = -1, ret = 1;

	if (!res) { perror("GetResources"); return 1; }
	for (i = 0; i < res->count_connectors && !conn; i++) {
		drmModeConnector *c = drmModeGetConnector(fd, res->connectors[i]);

		if (c && c->connection == DRM_MODE_CONNECTED && c->count_modes)
			conn = c;
		else if (c)
			drmModeFreeConnector(c);
	}
	if (!conn || !res->count_crtcs) {
		fprintf(stderr, "no connected connector with a mode\n");
		goto out;
	}
	for (i = 0; i < conn->count_modes; i++)
		if (conn->modes[i].hdisplay == W &&
		    conn->modes[i].vdisplay == H) { index = i; break; }
	if (index < 0) {
		fprintf(stderr, "mode %ux%u is unavailable\n", W, H);
		goto out;
	}

	mode = conn->modes[index];
	creq.width = W; creq.height = H; creq.bpp = 32;
	if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq)) {
		perror("CREATE_DUMB"); goto out;
	}
	fb_handle = creq.handle;
	if (drmModeAddFB(fd, W, H, 24, 32, creq.pitch, fb_handle, &fb_id)) {
		perror("AddFB"); goto out;
	}
	if (drmModeSetCrtc(fd, res->crtcs[0], fb_id, 0, 0,
			   &conn->connector_id, 1, &mode)) {
		perror("SetCrtc"); goto out;
	}
	printf("modeset=%ux%u@%u\n", W, H, mode.vrefresh);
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
		struct drm_mode_destroy_dumb dreq = { .handle = fb_handle };

		drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
	}
}

/* ---- double-read BAR0 verdict (glnativetexdraw's) ------------------------ */

struct sample { unsigned x, y; uint8_t r, g, b; };

static unsigned next_pow2(unsigned v)
{
	unsigned r = 1;

	while (r < v) r <<= 1;
	return r;
}

static int read_samples(struct sample *s, unsigned n)
{
	wc_bar_check();
	const char *path = "/sys/class/drm/card0/device/resource0";
	unsigned stride = next_pow2(W);
	size_t map_size = (size_t)stride * H * 4;
	volatile const uint8_t *bar;
	int bar_fd = open(path, O_RDONLY);
	unsigned i, pass;

	if (bar_fd < 0) { perror(path); return 0; }
	bar = mmap(NULL, map_size, PROT_READ, MAP_SHARED, bar_fd, 0);
	close(bar_fd);
	if (bar == MAP_FAILED) { perror("mmap resource0"); return 0; }

	for (pass = 0; pass < 2; pass++)
		for (i = 0; i < n; i++) {
			size_t off = ((size_t)s[i].y * stride + s[i].x) * 4;

			s[i].r = bar[off];
			s[i].g = bar[off + 1];
			s[i].b = bar[off + 2];
		}
	munmap((void *)bar, map_size);
	return 1;
}

/* ---- the self-identifying texture ---------------------------------------- */

/* Texel (x,y) -> red 16x+8, green 16y+8, blue 0x40.  Red maxes at 0x78, so the
 * ff/00/ff border cannot be mistaken for a texel, and no index is 0 (a
 * constant-zero texcoord failure is visible rather than plausible). */
static void fill_indexed(uint8_t *t)
{
	unsigned x, y;

	for (y = 0; y < TEX_N; y++)
		for (x = 0; x < TEX_N; x++) {
			uint8_t *p = t + (y * TEX_N + x) * 4;

			p[0] = (uint8_t)(16u * x + 8u);
			p[1] = (uint8_t)(16u * y + 8u);
			p[2] = 0x40;
			p[3] = 0xff;
		}
}

#define IDX_BORDER (-1)
#define IDX_OTHER  (-2)
#define IDX_CLEAR  (-3)	/* the clear colour: outside the quad */

#define CLEAR8(f) ((int)((f) * 255.0f + 0.5f))

/* Decode one BAR0 sample back to the texel index on the swept axis. */
static int decode_index(const struct sample *s, int axis_is_t)
{
	uint8_t v = axis_is_t ? s->g : s->r;
	uint8_t other = axis_is_t ? s->r : s->g;

	if (s->r == 0xff && s->g == 0x00 && s->b == 0xff)
		return IDX_BORDER;
	if (abs((int)s->r - CLEAR8(CLEAR_R)) <= 2 &&
	    abs((int)s->g - CLEAR8(CLEAR_G)) <= 2 &&
	    abs((int)s->b - CLEAR8(CLEAR_B)) <= 2)
		return IDX_CLEAR;
	if (s->b != 0x40 || (v % 16u) != 8u || v > 16u * (TEX_N - 1u) + 8u ||
	    (other % 16u) != 8u)
		return IDX_OTHER;
	return (v - 8) / 16;
}

/* ---- geometry ------------------------------------------------------------ */

struct vertex {
	float x, y, z;
	float s, t;
	uint8_t r, g, b, a;
};

static const GLushort quad_indices[] = { 0, 1, 2, 0, 2, 3 };

/*
 * The quad covers clip +-0.5, NOT the whole viewport.
 *
 * That is deliberate and it was learned the hard way.  This FBO's colour
 * attachment is the single 1280x1024 hardware target, and a clip-space x of
 * +-1 lands on window x 0..1280 -- 1.25x the 1024-pixel viewport -- so a
 * full-viewport quad runs off the right edge of what the FBO can show and the
 * sweep never reaches its far end.  The first run of this probe measured
 * 0.009381 texels/pixel against an expected 0.011719, exactly the 0.8 that
 * ratio predicts, and reported the s sweep ending at u=7.604 instead of 8.
 *
 * Half the clip range fits inside the framebuffer under either mapping, and
 * the pixels outside the quad keep the clear colour, so the analysis finds the
 * covered span from the image instead of assuming it.  Nothing here depends on
 * knowing which width the viewport transform used.
 *
 * On the s pass the swept coordinate runs left to right and t is pinned
 * mid-texture; on the t pass they trade places.  Which screen direction rising
 * t takes is deliberately NOT assumed -- the control pass measures it.
 */
static void draw_sweep(int axis_is_t)
{
	/* 4.5/8: the middle of texel 4 on the other axis, not 0.5, which is the
	 * boundary between texels 3 and 4 and so decided by rounding. */
	const float lo = SWEEP_LO, hi = SWEEP_HI, mid = 0.5625f;
	const float e = 0.5f;
	const struct vertex v_s[4] = {
		{ -e,  e, 0.0f, lo, mid, 255, 255, 255, 255 },
		{  e,  e, 0.0f, hi, mid, 255, 255, 255, 255 },
		{  e, -e, 0.0f, hi, mid, 255, 255, 255, 255 },
		{ -e, -e, 0.0f, lo, mid, 255, 255, 255, 255 },
	};
	const struct vertex v_t[4] = {
		{ -e,  e, 0.0f, mid, hi, 255, 255, 255, 255 },
		{  e,  e, 0.0f, mid, hi, 255, 255, 255, 255 },
		{  e, -e, 0.0f, mid, lo, 255, 255, 255, 255 },
		{ -e, -e, 0.0f, mid, lo, 255, 255, 255, 255 },
	};
	const struct vertex *v = axis_is_t ? v_t : v_s;

	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_COLOR_ARRAY);
	glEnableClientState(GL_TEXTURE_COORD_ARRAY);
	glVertexPointer(3, GL_FLOAT, sizeof(*v), &v[0].x);
	glTexCoordPointer(2, GL_FLOAT, sizeof(*v), &v[0].s);
	glColorPointer(4, GL_UNSIGNED_BYTE, sizeof(*v), &v[0].r);
	glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, quad_indices);
	glDisableClientState(GL_TEXTURE_COORD_ARRAY);
	glDisableClientState(GL_COLOR_ARRAY);
	glDisableClientState(GL_VERTEX_ARRAY);
}

static void frame_begin(void)
{
	glViewport(0, 0, FBO_W, FBO_H);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_CULL_FACE);
	glDisable(GL_ALPHA_TEST);
	glDisable(GL_BLEND);
	glClearColor(CLEAR_R, CLEAR_G, CLEAR_B, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
}

/* ---- one sweep ----------------------------------------------------------- */

#define SWEEP_LEN 1024u

struct sweep {
	int idx[SWEEP_LEN];	/* decoded texel index per pixel along the axis */
	unsigned n;
	int q0, q1;		/* the span the quad covered, from the image */
};

/* Draw one sweep with the given wrap mode and read the line back. */
static int run_sweep(GLuint tex, int axis_is_t, GLint wrap, struct sweep *out)
{
	static struct sample line[SWEEP_LEN];
	unsigned i;

	glBindTexture(GL_TEXTURE_2D, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrap);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrap);
	glEnable(GL_TEXTURE_2D);
	frame_begin();
	draw_sweep(axis_is_t);
	glFinish();
	if (glGetError() != GL_NO_ERROR) {
		printf("  a GL error was raised during the sweep\n");
		return 0;
	}

	/* The line runs along the swept screen axis, through the middle of the
	 * other one.  For the t pass that is a column, so the t flip cannot
	 * change which pixels are sampled -- only their order, which the
	 * control pass then measures. */
	for (i = 0; i < SWEEP_LEN; i++) {
		line[i].x = axis_is_t ? FBO_W / 2 : i;
		line[i].y = axis_is_t ? i : FBO_H / 2;
	}
	if (!read_samples(line, SWEEP_LEN))
		return 0;
	out->n = SWEEP_LEN;
	for (i = 0; i < SWEEP_LEN; i++)
		out->idx[i] = decode_index(&line[i], axis_is_t);

	/* The quad covers less than the line; find how much of it from the
	 * image, so no assumption about the viewport transform is needed. */
	out->q0 = -1;
	out->q1 = -1;
	for (i = 0; i < SWEEP_LEN; i++)
		if (out->idx[i] != IDX_CLEAR) {
			if (out->q0 < 0)
				out->q0 = (int)i;
			out->q1 = (int)i;
		}
	return out->q0 >= 0;
}

static const char *idx_name(int v, char *buf, size_t n)
{
	if (v == IDX_BORDER)
		return "border";
	if (v == IDX_CLEAR)
		return "clear";
	if (v == IDX_OTHER)
		return "other";
	snprintf(buf, n, "%d", v);
	return buf;
}

static void print_runs(const struct sweep *s)
{
	unsigned i = 0;
	char a[16];

	printf("        runs:");
	while (i < s->n) {
		unsigned j = i;

		while (j < s->n && s->idx[j] == s->idx[i])
			j++;
		printf(" %s[%u..%u]", idx_name(s->idx[i], a, sizeof(a)), i,
		       j - 1);
		i = j;
	}
	printf("\n");
}

/* First pixel whose decoded index is `want`, or -1. */
/* All four searches are confined to the covered span. */
static int first_of(const struct sweep *s, int want)
{
	int i;

	for (i = s->q0; i <= s->q1; i++)
		if (s->idx[i] == want)
			return i;
	return -1;
}

static int last_of(const struct sweep *s, int want)
{
	int i;

	for (i = s->q1; i >= s->q0; i--)
		if (s->idx[i] == want)
			return i;
	return -1;
}

/* First/last pixel showing any real texel. */
static int first_texel(const struct sweep *s)
{
	int i;

	for (i = s->q0; i <= s->q1; i++)
		if (s->idx[i] >= 0)
			return i;
	return -1;
}

static int last_texel(const struct sweep *s)
{
	int i;

	for (i = s->q1; i >= s->q0; i--)
		if (s->idx[i] >= 0)
			return i;
	return -1;
}

static const char *classify_offset(double off)
{
	double a = fabs(off);

	if (a < 0.15)
		return "GL-correct";
	if (a > 0.35 && a < 0.65)
		return "half a texel";
	if (a > 0.85 && a < 1.15)
		return "one whole texel";
	return "neither a half nor a whole texel";
}

/*
 * Measure one axis: the control pass fixes the pixel->u map, the border pass is
 * read through it.
 */
static void measure_axis(GLuint tex, int axis_is_t)
{
	const char *axis = axis_is_t ? "t" : "s";
	struct sweep edge, border;
	int lo_pix, hi_pix, b_first, b_last;
	double u_per_pixel, u_at_pixel0, span_texels;
	int forward;

	printf("\n== axis %s ==\n", axis);
	printf("  control: GL_CLAMP_TO_EDGE\n");
	if (!run_sweep(tex, axis_is_t, GL_CLAMP_TO_EDGE, &edge)) {
		failures++;
		return;
	}
	print_runs(&edge);
	printf("        the quad covers pixels %d..%d of the line\n",
	       edge.q0, edge.q1);
	check(first_of(&edge, IDX_BORDER) < 0,
	      "the control shows no border colour anywhere");
	if (first_of(&edge, IDX_OTHER) >= 0 && first_texel(&edge) < 0) {
		/*
		 * Nothing decoded at all.  Before believing anything about the
		 * sampler, rule out this probe reading the wrong place: dump
		 * what is really there.  A wrong BAR0 stride, a target that is
		 * not at offset 0, or a draw that never landed all look like
		 * this, and none of them are a border-colour bug.
		 */
		struct sample raw[8];
		unsigned k;

		for (k = 0; k < 8; k++) {
			raw[k].x = axis_is_t ? FBO_W / 2 : 128 * k;
			raw[k].y = axis_is_t ? 128 * k : FBO_H / 2;
		}
		if (read_samples(raw, 8)) {
			printf("        raw BAR0 (stride %u):", next_pow2(W));
			for (k = 0; k < 8; k++)
				printf(" (%u,%u)=%02x%02x%02x", raw[k].x,
				       raw[k].y, raw[k].r, raw[k].g, raw[k].b);
			printf("\n        clear colour is %02x%02x%02x -- if "
			       "that is what appears, the draw did not land; "
			       "if it is noise, the probe is reading the wrong "
			       "address\n",
			       (int)(CLEAR_R * 255.0f + 0.5f),
			       (int)(CLEAR_G * 255.0f + 0.5f),
			       (int)(CLEAR_B * 255.0f + 0.5f));
		}
	}
	check(first_of(&edge, IDX_OTHER) < 0,
	      "every control pixel decodes to a texel of the probe texture");

	/*
	 * Two interior boundaries give the map.  Index 1 and N-2 are used, not
	 * 0 and N-1: those two are exactly the texels the bug is suspected of
	 * eating, and under CLAMP_TO_EDGE they also extend outward forever, so
	 * their run does not have a measurable outer end.
	 */
	lo_pix = first_of(&edge, 1);
	hi_pix = first_of(&edge, TEX_N - 2);
	forward = lo_pix >= 0 && hi_pix > lo_pix;
	if (!forward) {
		/* Rising u runs the other way down the line. */
		lo_pix = last_of(&edge, 1);
		hi_pix = last_of(&edge, TEX_N - 2);
	}
	if (lo_pix < 0 || hi_pix < 0 || lo_pix == hi_pix) {
		printf("  the control does not show texels 1 and %d as "
		       "separate runs; cannot build the map\n", TEX_N - 2);
		failures++;
		return;
	}
	printf("        rising %s runs %s along the line\n", axis,
	       forward ? "forward" : "backward");

	/*
	 * A run's first pixel sits just inside a boundary, so the boundary is
	 * half a pixel before it.  u == 1 at the near edge of texel 1 and
	 * u == N-2 at the near edge of texel N-2.
	 */
	{
		double x_lo = forward ? lo_pix - 0.5 : lo_pix + 0.5;
		double x_hi = forward ? hi_pix - 0.5 : hi_pix + 0.5;

		u_per_pixel = (double)(TEX_N - 3) / (x_hi - x_lo);
		u_at_pixel0 = 1.0 - x_lo * u_per_pixel;
	}
	/*
	 * The scale check compares texels across the COVERED SPAN against the
	 * span the vertices asked for, which is the same number whatever width
	 * the viewport transform used -- the quad's own corners carry SWEEP_LO
	 * and SWEEP_HI, so however many pixels it turned into, the coordinate
	 * still travels (SWEEP_HI - SWEEP_LO) * N texels from end to end.
	 */
	span_texels = fabs(u_per_pixel) * (edge.q1 - edge.q0 + 1);
	printf("        %.6f texels/pixel over %d pixels = %.3f texels across "
	       "the quad; the vertices asked for %.3f\n",
	       fabs(u_per_pixel), edge.q1 - edge.q0 + 1, span_texels,
	       (SWEEP_HI - SWEEP_LO) * TEX_N);
	check(fabs(span_texels - (SWEEP_HI - SWEEP_LO) * TEX_N) < 0.24,
	      "the coordinate scale the hardware uses matches the vertices "
	      "(so the sweep really spans the texture once)");

	printf("  measurement: GL_CLAMP_TO_BORDER\n");
	if (!run_sweep(tex, axis_is_t, GL_CLAMP_TO_BORDER, &border)) {
		failures++;
		return;
	}
	print_runs(&border);
	b_first = first_texel(&border);
	b_last = last_texel(&border);
	if (b_first < 0) {
		printf("  every pixel is border; nothing to measure\n");
		failures++;
		return;
	}
	check(b_first > border.q0 && b_last < border.q1,
	      "both border regions are visible inside the quad (the "
	      "measurement is not clipped by the framebuffer edge)");

	/*
	 * Convert the two outermost texel pixels to u.  The boundary is again
	 * half a pixel outside the run, and whichever end of the line carries
	 * low u depends on the direction the control measured.
	 */
	{
		double x_first = b_first - 0.5, x_last = b_last + 0.5;
		double u_first = u_at_pixel0 + x_first * u_per_pixel;
		double u_last = u_at_pixel0 + x_last * u_per_pixel;
		double u_start = forward ? u_first : u_last;
		double u_end = forward ? u_last : u_first;
		double off_start = u_start - 0.0;
		double off_end = u_end - (double)TEX_N;

		printf("        the sampler's texture spans u %.3f .. %.3f; "
		       "GL requires 0.000 .. %d.000\n",
		       u_start, u_end, TEX_N);
		printf("        low  edge is %+.3f texels off: %s\n",
		       off_start, classify_offset(off_start));
		printf("        high edge is %+.3f texels off: %s\n",
		       off_end, classify_offset(off_end));
		check(fabs(off_start) < 0.15,
		      "the border ends exactly where texel 0 begins");
		check(fabs(off_end) < 0.15,
		      "the border begins exactly where the last texel ends");
		printf("        outermost texels seen: low %s, high %s\n",
		       first_of(&border, 0) >= 0 ? "0 present" : "0 MISSING",
		       first_of(&border, TEX_N - 1) >= 0 ? "N-1 present"
							 : "N-1 MISSING");
	}
}

int main(int argc, char **argv)
{
	static const EGLint config_attribs[] = {
		EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
		EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
		EGL_ALPHA_SIZE, 0,
		EGL_NONE,
	};
	/* ff/00/ff: no texel of the probe texture can produce it. */
	static const GLfloat border[4] = { 1.0f, 0.0f, 1.0f, 1.0f };
	const char *path = argc > 1 ? argv[1] : "/dev/dri/card0";
	uint8_t texels[TEX_N * TEX_N * 4];
	struct gbm_device *gbm;
	EGLDisplay display;
	EGLConfig config;
	EGLContext context;
	EGLint major, minor, count;
	GLuint tex = 0;

	fd = open(path, O_RDWR | O_CLOEXEC);
	if (fd < 0) { perror(path); return 1; }
	if (drmSetMaster(fd) && errno != EINVAL && errno != EACCES)
		perror("drmSetMaster");

	if (!require_configuration())
		return 1;
	if (do_modeset())
		return 1;

	gbm = gbm_create_device(fd);
	if (!gbm) { fprintf(stderr, "gbm_create_device failed\n"); return 1; }
	display = eglGetPlatformDisplay(EGL_PLATFORM_GBM_KHR, gbm, NULL);
	if (display == EGL_NO_DISPLAY)
		return egl_fail("eglGetPlatformDisplay(GBM)");
	if (!eglInitialize(display, &major, &minor))
		return egl_fail("eglInitialize");
	if (!eglBindAPI(EGL_OPENGL_API))
		return egl_fail("eglBindAPI(OpenGL)");
	if (!eglChooseConfig(display, config_attribs, &config, 1, &count) ||
	    count != 1) {
		fprintf(stderr, "eglChooseConfig returned %d configs\n", count);
		return 1;
	}
	context = eglCreateContext(display, config, EGL_NO_CONTEXT, NULL);
	if (context == EGL_NO_CONTEXT)
		return egl_fail("eglCreateContext");
	if (!eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, context))
		return egl_fail("eglMakeCurrent(surfaceless)");

	printf("gl_renderer=%s version=%s\n", glGetString(GL_RENDERER),
	       glGetString(GL_VERSION));
	if (!resolve_fbo_entry_points()) {
		fprintf(stderr, "no framebuffer-object entry points\n");
		return 1;
	}
	if (!make_fbo())
		return 1;

	fill_indexed(texels);
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, TEX_N, TEX_N, 0, GL_RGBA,
		     GL_UNSIGNED_BYTE, texels);
	/* NEAREST both ways: the texel index must be floor(u), unblended, or
	 * the decode is meaningless.  (The GL default min filter would also
	 * leave the texture incomplete with only level 0.) */
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameterfv(GL_TEXTURE_2D, GL_TEXTURE_BORDER_COLOR, border);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
	check(glGetError() == GL_NO_ERROR,
	      "the probe texture, its border colour and MODULATE were accepted");

	printf("\n%ux%u texture, sweep %.2f .. %.2f, %u pixels\n",
	       TEX_N, TEX_N, SWEEP_LO, SWEEP_HI, SWEEP_LEN);

	measure_axis(tex, 0);
	measure_axis(tex, 1);

	glDisable(GL_TEXTURE_2D);
	glBindTexture(GL_TEXTURE_2D, 0);
	glDeleteTextures(1, &tex);
	eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglDestroyContext(display, context);
	eglTerminate(display);
	gbm_device_destroy(gbm);
	undo_modeset();
	close(fd);

	printf("\n%s (%d failure%s)\n", failures ? "FAILED" : "PASSED",
	       failures, failures == 1 ? "" : "s");
	return failures ? 1 : 0;
}
