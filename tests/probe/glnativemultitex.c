// SPDX-License-Identifier: MIT
/*
 * Real OpenGL MULTITEXTURE through the native Wildcat path.
 *
 * wc3dmultitex proves the kernel-level two-unit draw: both sampler groups, the
 * per-attribute ABI 1.25 stream, two independent coordinate sets, all with
 * hand-built command words.  glnativetexdraw proves ONE unit through real GL.
 * This closes the remaining gap: a real GL client -- glActiveTexture,
 * glClientActiveTexture, two glTexCoordPointers, glTexEnvi(GL_MODULATE) on both
 * units -- through Mesa's state tracker, the fragment program it compiles, the
 * wildcat vbuf backend's shader recognizer, and onto both Cougars.
 *
 * It exists because Quake III is a poor instrument for this: it is the only
 * other two-sampler producer to hand, one run takes a minute, and a wrong
 * picture in a game frame does not say WHICH of the coordinate sets, the
 * environment or the teardown was wrong.
 *
 * THE COLOUR SCHEME IS THE WHOLE TEST.  Each unit varies ONE channel and leaves
 * the others saturated, so under MODULATE the product separates them:
 *
 *   unit 0's texture:  R = dark|bright along s0,  G = B = 0xff
 *   unit 1's texture:  B = dark|bright along s1,  R = G = 0xff
 *   product:           R says what unit 0 sampled, B says what unit 1 sampled,
 *                      G is 0xff unless a unit contributed nothing at all
 *
 * and the two coordinate sets are deliberately fed from DIFFERENT vertex
 * attributes on DIFFERENT axes -- unit 0's s from the horizontal, unit 1's s
 * from the vertical -- so a driver that hands both units one coordinate set
 * paints two columns instead of four quadrants.  That is the exact failure the
 * ABI 1.24 packed vertex really has (measured; see the multitexture findings),
 * so it is not a hypothetical.
 *
 * Scaffolding (modeset, surfaceless EGL, 1024x1024 FBO, double-read BAR0
 * verdict) is glnativetexdraw's; see the notes there, including the two texture rules
 * that apply to every verdict: read every sample twice, and never touch BAR0
 * between a frame's glClear and its glFinish.
 *
 * Frames and gates:
 *   1. Two units, two coordinate sets: four distinct quadrants, with a
 *      transition on EACH axis.  R must vary left-to-right only and B
 *      top-to-bottom only.  This is the gate the whole port exists for.
 *   2. Swap the two IMAGES between the units.  The picture must follow the
 *      swap, which is what proves each unit samples its OWN image rather than
 *      both reading whichever was uploaded last.
 *   3. Disable unit 1 and draw again: the picture must collapse to unit 0's
 *      alone -- R varying, B saturated.  A unit 1 that keeps sampling shows up
 *      as a B that still varies; this is the two-unit form of glnativetexdraw's
 *      teardown gate, and the ownership-latch trap makes it worth asserting.
 *   4. Re-enable unit 1: back to four quadrants.  A disable transition zeroes
 *      the emitter's per-unit geometry, and a re-enable that fails to restore
 *      it builds a configuration word of zeros -- a 1x1 declaration where every
 *      fragment samples texel (0,0).
 *   5. The RGBA arm of the same GL_MODULATE.
 *   6. ABI 1.68: unit 0 GL_MODULATE x unit 1 GL_ADD, the program Quake III
 *      builds for a collapsed additive stage.  A sum, not a product, with one
 *      channel whose clamp tells ADD from MODULATE (see check_add()).
 *   7. The same with unit 0's texture RGB, which the compiler fuses into one
 *      MAD -- a different program for the same two hardware units.
 *
 * `bench` MODE -- the timed half, and why it exists.
 *
 * Multitexture's cost on the Mesa path had only one instrument: Quake III, at
 * five minutes a run plus a three-minute cold load, with the game's own frontend
 * cost mixed into every number.  wc3dmultitex times the two-unit STREAM, but
 * nothing timed the driver.  So this mode runs the same two-unit draw as a
 * benchmark over a matrix of {1 unit, 2 units} x {cull off, cull on} and prints
 * ms/frame, Mtri/s and MPixel/s for each, in seconds rather than minutes.
 *
 * Three things about it are deliberate:
 *
 *   COVERAGE IS FIXED.  The scene is an N x N grid of disjoint cells over the
 *   viewport, so -t changes the triangle count and leaves the fill EXACTLY one
 *   viewport.  wc3dmultitex's `bench` mode is the cautionary tale: N viewport
 *   quads is only 6N vertices, so it never varies coverage and vertex count
 *   independently and it reported a per-pixel penalty that was really a
 *   pipeline stall.
 *
 *   EVERY TRIANGLE IS FRONT-FACING.  So glEnable(GL_CULL_FACE) culls nothing and
 *   the cull-on and cull-off cells rasterise the SAME pixels.  The difference
 *   between them is therefore the driver's code path, not the pixel count --
 *   which is the whole point, because two units plus culling cannot take the
 *   per-attribute stream's non-culling execution routine and falls back to the
 *   draw module's CPU vertex pipeline.  That fallback is what costs Quake III
 *   28.2 -> 23.0 fps, and this is where it can be measured without Quake III.
 *
 *   ONE CELL AT A TIME IS POSSIBLE.  `-c <indices>` runs only the listed cells,
 *   because a `perf record` over all six attributes nothing: they get equal wall
 *   time, so the profile is half one-unit work.  `-c 1` against `-c 0` is the
 *   second unit's cost and `-c 3` is the culling fallback alone.
 *
 *   AN EMPTY FRAME CANNOT LOOK FAST.  Each configuration draws and CHECKS one
 *   frame before it is timed, and a configuration whose centre pixel is still
 *   the clear colour is reported as BROKEN with no rate at all.  A benchmark
 *   that measures nothing is the easiest wrong number to publish.
 *
 * Needs the same module configuration as glnativetexdraw: ucode=2
 * display_target=1 double_buffer=0 pbuffer_clear=0.
 *
 * Build and run on the blade:
 *   cc -O2 -Wall -Wextra -o glnativemultitex glnativemultitex.c \
 *      $(pkg-config --cflags --libs libdrm gbm egl gl)
 *   cd /root/mesa && meson devenv -C b-wildcat \
 *      env WILDCAT_NATIVE=2 /root/wildcat/probe/glnativemultitex
 *   ... /root/wildcat/probe/glnativemultitex /dev/dri/card0 bench -t 32 -d 8
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/mman.h>
#include <time.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <gbm.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include "../../wildcat_bar_guard.h"

/*
 * Two levels: this probe is built by `make probe-deploy` in
 * /root/wildcat/tests/probe/, where this resolves to the header that target just
 * copied.  The older hand-built glnative* probes use one level because they are
 * built in /root/wildcat/probe/ instead -- and /root/wildcat/tests/ still holds a
 * stale copy of this header from an earlier ABI, so getting the depth wrong here
 * compiles silently against it and loses every feature bit added since.
 */
#include "../../wildcat_drm.h"

#define W 1280
#define H 1024

#define FBO_W 1024
#define FBO_H 1024

/* 2x2 is enough: only the s half matters, and a small image keeps the upload
 * out of the way of what is being measured. */
#define TEX_W 2
#define TEX_H 2

#define DARK   0x40
#define BRIGHT 0xff

#define CLEAR_R 0.20f
#define CLEAR_G 0.10f
#define CLEAR_B 0.40f
#define CLEAR8(f) ((int)((f) * 255.0f + 0.5f))

/* The quad spans clip +-0.9 of the 1280x1024 target: window x 64..1216,
 * y 51..973.  Quarter centres, as in glnativetexdraw. */
#define QX_LO 352u
#define QX_HI 928u
#define QY_LO 281u
#define QY_HI 742u

#ifndef GL_TEXTURE0
#define GL_TEXTURE0 0x84C0
#define GL_TEXTURE1 0x84C1
#endif

static int fd;
static uint32_t fb_id, fb_handle;
static int failures;
/* ABI 1.68: the kernel takes the GL_ADD environment, so frame 6 is native. */
static int texenv_add;

static void check(int condition, const char *what)
{
	printf("  [%s] %s\n", condition ? "PASS" : "FAIL", what);
	if (!condition)
		failures++;
}

/* ---- module/feature preconditions ---------------------------------------- */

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
	/* Both halves are needed: 1.24 binds two units, 1.25 feeds them their
	 * own coordinates.  With only 1.24 the driver deliberately refuses the
	 * two-unit path, so this probe would test the fallback instead. */
	if (!(info.features & DRM_WILDCAT_FEATURE_MULTITEXTURE)) {
		fprintf(stderr, "kernel lacks FEATURE_MULTITEXTURE (ABI 1.24)\n");
		ok = 0;
	}
	if (!(info.features & DRM_WILDCAT_FEATURE_MULTITEX_COORDS)) {
		fprintf(stderr,
			"kernel lacks FEATURE_MULTITEX_COORDS (ABI 1.25)\n");
		ok = 0;
	}
	texenv_add = !!(info.features & DRM_WILDCAT_FEATURE_TEXENV_ADD);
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

/* ---- FBO entry points (GL 1.5 context) ----------------------------------- */

static void (*p_gen_framebuffers)(GLsizei, GLuint *);
static void (*p_bind_framebuffer)(GLenum, GLuint);
static void (*p_framebuffer_texture2d)(GLenum, GLenum, GLenum, GLuint, GLint);
static GLenum (*p_check_framebuffer_status)(GLenum);
static void (*p_active_texture)(GLenum);
static void (*p_client_active_texture)(GLenum);

#define GL_FRAMEBUFFER_TARGET 0x8D40
#define GL_COLOR_ATTACHMENT_0 0x8CE0
#define GL_FRAMEBUFFER_IS_COMPLETE 0x8CD5

static void *resolve(const char *core, const char *ext)
{
	void *fn = (void *)eglGetProcAddress(core);

	return fn ? fn : (void *)eglGetProcAddress(ext);
}

static int resolve_entry_points(void)
{
	p_gen_framebuffers = resolve("glGenFramebuffers", "glGenFramebuffersEXT");
	p_bind_framebuffer = resolve("glBindFramebuffer", "glBindFramebufferEXT");
	p_framebuffer_texture2d = resolve("glFramebufferTexture2D",
					  "glFramebufferTexture2DEXT");
	p_check_framebuffer_status = resolve("glCheckFramebufferStatus",
					     "glCheckFramebufferStatusEXT");
	p_active_texture = resolve("glActiveTexture", "glActiveTextureARB");
	p_client_active_texture = resolve("glClientActiveTexture",
					  "glClientActiveTextureARB");
	return p_gen_framebuffers && p_bind_framebuffer &&
	       p_framebuffer_texture2d && p_check_framebuffer_status &&
	       p_active_texture && p_client_active_texture;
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

/* ---- modeset ------------------------------------------------------------- */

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

/* ---- double-read BAR0 verdict -------------------------------------------- */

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

	for (pass = 0; pass < 2; pass++) {
		for (i = 0; i < n; i++) {
			size_t off = ((size_t)s[i].y * stride + s[i].x) * 4;
			uint8_t r = bar[off], g = bar[off + 1], b = bar[off + 2];

			if (pass && (r != s[i].r || g != s[i].g || b != s[i].b))
				printf("  NOTE: (%u,%u) reread %02x%02x%02x -> "
				       "%02x%02x%02x (stale first read)\n",
				       s[i].x, s[i].y, s[i].r, s[i].g, s[i].b,
				       r, g, b);
			s[i].r = r; s[i].g = g; s[i].b = b;
		}
	}
	munmap((void *)bar, map_size);
	return 1;
}

/* ---- textures ------------------------------------------------------------ */

/*
 * `channel` is the byte index this image varies in (0 = R for unit 0, 2 = B for
 * unit 1); the other two are saturated so MODULATE leaves the partner's channel
 * untouched.  The left half of s is DARK and the right half BRIGHT, and both
 * texel rows are identical: t carries no information, so a t that goes astray
 * cannot be mistaken for an s that works.
 */
static void fill_ramp(uint8_t *t, unsigned channel)
{
	unsigned x, y, c;

	for (y = 0; y < TEX_H; y++)
		for (x = 0; x < TEX_W; x++) {
			uint8_t *p = t + (y * TEX_W + x) * 4;

			for (c = 0; c < 3; c++)
				p[c] = c == channel ?
					(x ? BRIGHT : DARK) : BRIGHT;
			p[3] = 0xff;
		}
}

/*
 * `internal` selects WHICH GL_MODULATE the state tracker compiles, and both are
 * worth running:
 *
 *   GL_RGB    the texture has no alpha, so the program passes the vertex alpha
 *             through and the hardware equation is MODULATE over base RGB
 *             (alpha_operand 0x81).  This is Quake III's form.
 *   GL_RGBA   the texture's alpha participates, giving MODULATE over base RGBA
 *             (0x21).
 *
 * The two differ by one instruction in the fragment program and by one word in
 * the texture-environment record, and the driver has to tell them apart from the
 * tokens alone -- nothing about the uploaded texels says which.
 */
static GLuint make_texture(const uint8_t *texels, GLint internal)
{
	GLuint tex = 0;

	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexImage2D(GL_TEXTURE_2D, 0, internal, TEX_W, TEX_H, 0, GL_RGBA,
		     GL_UNSIGNED_BYTE, texels);
	/* The GL default min filter is NEAREST_MIPMAP_LINEAR, which with only
	 * level 0 makes the texture INCOMPLETE: st then binds no sampler view
	 * and the draw is untextured by GL semantics. */
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	return tex;
}

static void bind_unit_env(unsigned unit, GLuint tex, GLint env)
{
	p_active_texture(unit ? GL_TEXTURE1 : GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, env);
	glEnable(GL_TEXTURE_2D);
	p_active_texture(GL_TEXTURE0);
}

/* Bind `tex` on unit `unit` with GL_MODULATE, the environment the recognized
 * two-unit fragment program corresponds to. */
static void bind_unit(unsigned unit, GLuint tex)
{
	bind_unit_env(unit, tex, GL_MODULATE);
}

static void disable_unit(unsigned unit)
{
	p_active_texture(unit ? GL_TEXTURE1 : GL_TEXTURE0);
	glDisable(GL_TEXTURE_2D);
	glBindTexture(GL_TEXTURE_2D, 0);
	p_active_texture(GL_TEXTURE0);
}

/* ---- geometry ------------------------------------------------------------ */

/*
 * TWO COORDINATE SETS ON DIFFERENT AXES.  s0 follows x, s1 follows y, and both
 * t coordinates are constant, so:
 *   R (unit 0) must change across the quad and not down it,
 *   B (unit 1) must change down the quad and not across it.
 * A driver that feeds one coordinate set to both units cannot produce that.
 */
struct vertex {
	float x, y, z;
	float s0, t0;
	float s1, t1;
	uint8_t r, g, b, a;
};

static const GLushort quad_indices[] = { 0, 1, 2, 0, 2, 3 };

static void draw_quad(void)
{
	static const struct vertex v[4] = {
		/*        x      y     z    s0    t0    s1    t1   rgba */
		{ -0.9f,  0.9f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 255, 255, 255, 255 },
		{  0.9f,  0.9f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 255, 255, 255, 255 },
		{  0.9f, -0.9f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f, 255, 255, 255, 255 },
		{ -0.9f, -0.9f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 255, 255, 255, 255 },
	};

	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_COLOR_ARRAY);
	glVertexPointer(3, GL_FLOAT, sizeof(*v), &v[0].x);
	glColorPointer(4, GL_UNSIGNED_BYTE, sizeof(*v), &v[0].r);

	p_client_active_texture(GL_TEXTURE0);
	glEnableClientState(GL_TEXTURE_COORD_ARRAY);
	glTexCoordPointer(2, GL_FLOAT, sizeof(*v), &v[0].s0);
	p_client_active_texture(GL_TEXTURE1);
	glEnableClientState(GL_TEXTURE_COORD_ARRAY);
	glTexCoordPointer(2, GL_FLOAT, sizeof(*v), &v[0].s1);
	p_client_active_texture(GL_TEXTURE0);

	glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, quad_indices);

	p_client_active_texture(GL_TEXTURE1);
	glDisableClientState(GL_TEXTURE_COORD_ARRAY);
	p_client_active_texture(GL_TEXTURE0);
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

/* ---- verdicts ------------------------------------------------------------ */

/* MODULATE is a multiply in [0,1], so a dark level survives as a product. */
static int level_of(uint8_t v)
{
	int dark = (DARK * BRIGHT + 127) / 255;

	if (abs((int)v - BRIGHT) <= 4)
		return 1;			/* bright */
	if (abs((int)v - dark) <= 6)
		return 0;			/* dark */
	return -1;				/* neither: not a texel product */
}

static void print_quad(const struct sample *s)
{
	unsigned i;

	for (i = 0; i < 4; i++)
		printf("  IMAGE0 (%4u,%4u) R=%02x G=%02x B=%02x   "
		       "unit0=%s unit1=%s\n", s[i].x, s[i].y, s[i].r, s[i].g,
		       s[i].b,
		       level_of(s[i].r) < 0 ? "??" :
			  level_of(s[i].r) ? "bright" : "dark",
		       level_of(s[i].b) < 0 ? "??" :
			  level_of(s[i].b) ? "bright" : "dark");
}

/*
 * Sample the four quarters plus one point outside the quad.  `expect_r` and
 * `expect_b` are the four quarters' expected levels in TL, TR, BL, BR order;
 * -1 means "do not care".
 */
static int check_quad(const char *label, const int expect_r[4],
		      const int expect_b[4])
{
	struct sample s[5] = {
		{ QX_LO, QY_LO, 0, 0, 0 }, { QX_HI, QY_LO, 0, 0, 0 },
		{ QX_LO, QY_HI, 0, 0, 0 }, { QX_HI, QY_HI, 0, 0, 0 },
		{ 32, H / 2, 0, 0, 0 },
	};
	unsigned i;
	int ok = 1, green_ok = 1, outside_ok;

	if (!read_samples(s, 5)) { failures++; return 0; }
	print_quad(s);
	for (i = 0; i < 4; i++) {
		if (expect_r[i] >= 0 && level_of(s[i].r) != expect_r[i])
			ok = 0;
		if (expect_b[i] >= 0 && level_of(s[i].b) != expect_b[i])
			ok = 0;
		/* Green is saturated in BOTH images, so its product is 0xff
		 * unless a unit contributed something that is not its texel --
		 * a zeroed combine equation, or a unit sampling the wrong
		 * image. */
		if (abs((int)s[i].g - BRIGHT) > 4)
			green_ok = 0;
	}
	outside_ok = s[4].r == CLEAR8(CLEAR_R) && s[4].g == CLEAR8(CLEAR_G) &&
		     s[4].b == CLEAR8(CLEAR_B);

	printf("  [%s] %s: the four quarters carry the expected levels\n",
	       ok ? "PASS" : "FAIL", label);
	printf("  [%s] %s: green stays saturated (both units contribute their "
	       "own texel)\n", green_ok ? "PASS" : "FAIL", label);
	printf("  [%s] %s: outside the quad is the clear colour\n",
	       outside_ok ? "PASS" : "FAIL", label);
	if (!ok || !green_ok || !outside_ok) {
		failures++;
		if (level_of(s[0].b) == level_of(s[2].b) &&
		    level_of(s[0].r) != level_of(s[1].r))
			printf("        B does not vary DOWN the quad while R "
			       "varies ACROSS it: both units were handed the "
			       "SAME coordinate set (the ABI 1.24 packed "
			       "vertex's known behaviour -- the per-attribute "
			       "stream is what separates them)\n");
		if (level_of(s[0].r) == 0 && level_of(s[1].r) == 0 &&
		    level_of(s[0].b) == 0 && level_of(s[2].b) == 0)
			printf("        every quarter is the DARK product: the "
			       "coordinates never reached the vertex layout "
			       "and both units sample texel (0,0)\n");
		return 0;
	}
	return 1;
}

/*
 * Frame 6, GL_MODULATE x GL_ADD.  Neither texture saturates anything, so the
 * picture is a SUM, not a product:
 *
 *   unit 0 (RGBA, MODULATE):  R = ADD_DARK|ADD_BRIGHT along s0, G = ADD_G, B = 0
 *   unit 1 (RGB, ADD):        B = ADD_DARK|ADD_BRIGHT along s1, G = ADD_G, R = 0
 *   white vertex colour:      R and B carry one unit's ramp each, and
 *                             G = ADD_G + ADD_G, clamped to 0xff
 *
 * G is the environment's witness: GL_ADD with the clamp gives 0xff, GL_MODULATE
 * would give ADD_G * ADD_G / 255 and a unit that replaced would give ADD_G.
 */
#define ADD_DARK	0x30
#define ADD_BRIGHT	0x90
#define ADD_G		0xc0

static void fill_add_ramp(uint8_t *t, unsigned channel)
{
	unsigned x, y;

	for (y = 0; y < TEX_H; y++)
		for (x = 0; x < TEX_W; x++) {
			uint8_t *p = t + (y * TEX_W + x) * 4;

			p[0] = channel == 0 ? (x ? ADD_BRIGHT : ADD_DARK) : 0;
			p[1] = ADD_G;
			p[2] = channel == 2 ? (x ? ADD_BRIGHT : ADD_DARK) : 0;
			p[3] = 0xff;
		}
}

static int add_level(uint8_t v)
{
	if (abs((int)v - ADD_BRIGHT) <= 4)
		return 1;
	if (abs((int)v - ADD_DARK) <= 4)
		return 0;
	return -1;
}

static int check_add(const char *label)
{
	struct sample s[5] = {
		{ QX_LO, QY_LO, 0, 0, 0 }, { QX_HI, QY_LO, 0, 0, 0 },
		{ QX_LO, QY_HI, 0, 0, 0 }, { QX_HI, QY_HI, 0, 0, 0 },
		{ 32, H / 2, 0, 0, 0 },
	};
	/* TL, TR, BL, BR: R follows x (unit 0's s), B follows y (unit 1's). */
	static const int r_across[4] = { 0, 1, 0, 1 };
	static const int b_down[4] = { 0, 0, 1, 1 };
	unsigned i;
	int ok = 1, sum_ok = 1, outside_ok;

	if (!read_samples(s, 5)) { failures++; return 0; }
	for (i = 0; i < 4; i++) {
		printf("  IMAGE0 (%4u,%4u) R=%02x G=%02x B=%02x\n", s[i].x,
		       s[i].y, s[i].r, s[i].g, s[i].b);
		if (add_level(s[i].r) != r_across[i] ||
		    add_level(s[i].b) != b_down[i])
			ok = 0;
		if (s[i].g < 0xfc)
			sum_ok = 0;
	}
	outside_ok = s[4].r == CLEAR8(CLEAR_R) && s[4].g == CLEAR8(CLEAR_G) &&
		     s[4].b == CLEAR8(CLEAR_B);
	printf("  [%s] %s: R ramps across and B down, one unit each\n",
	       ok ? "PASS" : "FAIL", label);
	printf("  [%s] %s: G is the clamped sum 0xff (MODULATE would be %02x, "
	       "a replacing unit %02x)\n", sum_ok ? "PASS" : "FAIL", label,
	       (ADD_G * ADD_G + 127) / 255, ADD_G);
	printf("  [%s] %s: outside the quad is the clear colour\n",
	       outside_ok ? "PASS" : "FAIL", label);
	if (!ok || !sum_ok || !outside_ok) {
		failures++;
		return 0;
	}
	return 1;
}

/* ---- bench mode ---------------------------------------------------------- */

/*
 * The grid.  Cell (i,j) of an N x N subdivision of clip [-0.9, 0.9], four
 * vertices and six indices, wound COUNTER-CLOCKWISE in the y-up clip space so
 * every triangle is front-facing under GL's default glFrontFace(GL_CCW) and
 * culling removes nothing (see the header).
 *
 * unit 0's coordinate follows x and unit 1's follows y, exactly as in the
 * correctness frames, so a bench frame is also still separable by eye.
 */
#define GRID_MAX 120u

static struct vertex *grid_v;
static GLushort *grid_i;
static unsigned grid_cells, grid_tris;

static int build_grid(unsigned n)
{
	unsigned i, j, c = 0;

	if (!n || n > GRID_MAX)
		return 0;
	grid_cells = n * n;
	grid_tris = grid_cells * 2u;
	grid_v = malloc(grid_cells * 4u * sizeof(*grid_v));
	grid_i = malloc(grid_cells * 6u * sizeof(*grid_i));
	if (!grid_v || !grid_i)
		return 0;

	for (j = 0; j < n; j++) {
		for (i = 0; i < n; i++, c++) {
			const float u0 = (float)i / (float)n;
			const float u1 = (float)(i + 1) / (float)n;
			const float v0 = (float)j / (float)n;
			const float v1 = (float)(j + 1) / (float)n;
			/* Clip x rises with i; clip y FALLS with j, so v0 is the
			 * top edge -- which is what makes unit 1's coordinate run
			 * down the screen. */
			const float x0 = -0.9f + 1.8f * u0;
			const float x1 = -0.9f + 1.8f * u1;
			const float y0 =  0.9f - 1.8f * v0;
			const float y1 =  0.9f - 1.8f * v1;
			struct vertex *q = &grid_v[c * 4u];
			GLushort *ix = &grid_i[c * 6u];
			const GLushort base = (GLushort)(c * 4u);

			/* 0 = top-left, 1 = bottom-left, 2 = bottom-right,
			 * 3 = top-right. */
			q[0] = (struct vertex){ x0, y0, 0.0f, u0, 0.0f, v0, 0.0f,
					        255, 255, 255, 255 };
			q[1] = (struct vertex){ x0, y1, 0.0f, u0, 0.0f, v1, 0.0f,
					        255, 255, 255, 255 };
			q[2] = (struct vertex){ x1, y1, 0.0f, u1, 0.0f, v1, 0.0f,
					        255, 255, 255, 255 };
			q[3] = (struct vertex){ x1, y0, 0.0f, u1, 0.0f, v0, 0.0f,
					        255, 255, 255, 255 };
			/* (0,1,2) and (0,2,3): counter-clockwise, so front. */
			ix[0] = base; ix[1] = base + 1; ix[2] = base + 2;
			ix[3] = base; ix[4] = base + 2; ix[5] = base + 3;
		}
	}
	return 1;
}

/*
 * One frame: `passes` sweeps of the whole grid, each sweep split into `draws`
 * glDrawElements calls.  `draws` exists because the per-draw cost is where a
 * fallback shows up -- Quake III submits about 125 draws a frame, and one giant
 * draw would hide exactly the overhead being measured.
 */
static void draw_grid(unsigned draws, unsigned passes)
{
	unsigned pass, d;

	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_COLOR_ARRAY);
	glVertexPointer(3, GL_FLOAT, sizeof(*grid_v), &grid_v[0].x);
	glColorPointer(4, GL_UNSIGNED_BYTE, sizeof(*grid_v), &grid_v[0].r);
	p_client_active_texture(GL_TEXTURE0);
	glEnableClientState(GL_TEXTURE_COORD_ARRAY);
	glTexCoordPointer(2, GL_FLOAT, sizeof(*grid_v), &grid_v[0].s0);
	p_client_active_texture(GL_TEXTURE1);
	glEnableClientState(GL_TEXTURE_COORD_ARRAY);
	glTexCoordPointer(2, GL_FLOAT, sizeof(*grid_v), &grid_v[0].s1);
	p_client_active_texture(GL_TEXTURE0);

	for (pass = 0; pass < passes; pass++) {
		for (d = 0; d < draws; d++) {
			/* Split on triangle boundaries; the last chunk takes the
			 * remainder so no triangle is dropped or drawn twice. */
			unsigned first = (unsigned)((uint64_t)grid_tris * d / draws);
			unsigned last = (unsigned)((uint64_t)grid_tris * (d + 1) / draws);

			if (last <= first)
				continue;
			glDrawElements(GL_TRIANGLES, (GLsizei)((last - first) * 3),
				       GL_UNSIGNED_SHORT,
				       &grid_i[(size_t)first * 3u]);
		}
	}

	p_client_active_texture(GL_TEXTURE1);
	glDisableClientState(GL_TEXTURE_COORD_ARRAY);
	p_client_active_texture(GL_TEXTURE0);
	glDisableClientState(GL_TEXTURE_COORD_ARRAY);
	glDisableClientState(GL_COLOR_ARRAY);
	glDisableClientState(GL_VERTEX_ARRAY);
}

static double now_s(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

struct bench_result {
	int drew;			/* the pixel check passed */
	double ms;			/* per frame */
	double mtris;
	double mpixels;
	unsigned frames;
};

/* Did this configuration actually paint the middle of the grid? */
static int frame_is_painted(void)
{
	struct sample s = { W / 2, H / 2, 0, 0, 0 };

	if (!read_samples(&s, 1))
		return 0;
	return !(s.r == CLEAR8(CLEAR_R) && s.g == CLEAR8(CLEAR_G) &&
		 s.b == CLEAR8(CLEAR_B));
}

static struct bench_result run_bench(unsigned units, int cull, unsigned draws,
				     unsigned passes, double min_s,
				     GLuint tex_r, GLuint tex_b)
{
	struct bench_result r = { 0, 0.0, 0.0, 0.0, 0 };
	double t0, dt;

	bind_unit(0, tex_r);
	if (units > 1)
		bind_unit(1, tex_b);
	else
		disable_unit(1);

	/* One checked frame before any timing.  frame_begin() clears, so a
	 * configuration that draws nothing leaves the clear colour behind and is
	 * caught here instead of producing a very good ms/frame. */
	frame_begin();
	if (cull)
		glEnable(GL_CULL_FACE);
	draw_grid(draws, passes);
	glFinish();
	r.drew = glGetError() == GL_NO_ERROR && frame_is_painted();
	if (!r.drew)
		return r;

	t0 = now_s();
	do {
		frame_begin();
		if (cull)
			glEnable(GL_CULL_FACE);
		draw_grid(draws, passes);
		glFinish();
		r.frames++;
		dt = now_s() - t0;
	} while (dt < min_s);

	r.ms = dt * 1e3 / r.frames;
	r.mtris = (double)grid_tris * passes * r.frames / dt / 1e6;
	/* The grid covers clip +-0.9 of the viewport, i.e. 0.9 of each axis. */
	r.mpixels = 0.81 * (double)FBO_W * FBO_H * passes * r.frames / dt / 1e6;
	return r;
}

static int bench_main(int argc, char **argv, GLuint tex_r, GLuint tex_b)
{
	/*
	 * THE MATRIX, AND WHY THE LAST TWO CELLS EXIST.
	 *
	 * Comparing one unit against two over the same coverage is not comparing
	 * the same PICTURE: single-texturing has to draw the surface twice --
	 * texture, then lightmap -- which is exactly what Quake III does with
	 * r_ext_multitexture 0.  So the cells that answer "is multitexture worth
	 * it" are `1 unit x 2 passes` against `2 units x 1 pass`, and the
	 * one-pass cells are there to explain the result rather than to be it.
	 *
	 * The two-pass cell is OPTIMISTIC for single-texturing: a real second
	 * pass also enables blending to combine with the first, and this one does
	 * not.  Say so with any number taken from here.
	 */
	static const struct { unsigned units; int cull; unsigned mul; }
	cfg[] = {
		{ 1u, 0, 1u }, { 2u, 0, 1u },
		{ 1u, 1, 1u }, { 2u, 1, 1u },
		{ 1u, 0, 2u }, { 1u, 1, 2u },
	};
	const unsigned ncfg = sizeof(cfg) / sizeof(cfg[0]);
	unsigned tess = 24, draws = 8, passes = 1;
	double min_s = 2.0;
	/*
	 * `-c` selects which cells of the matrix run, as a comma list of the
	 * indices printed in the table's leftmost column order (0..5).  It exists
	 * for `perf record`: with all six cells running for the same wall time,
	 * a profile is an even mix of one-unit and two-unit work and attributes
	 * nothing.  `-c 1` then `-c 0` gives the two profiles whose DIFFERENCE is
	 * the second unit's cost, and `-c 3` isolates the culling fallback.
	 * Default is every cell, so the table above and run-suite.sh are
	 * unchanged.
	 */
	unsigned sel = (1u << (sizeof(cfg) / sizeof(cfg[0]))) - 1u;
	struct bench_result res[6];
	unsigned k;
	int i;

	for (i = 0; i < argc; i++) {
		if (!strcmp(argv[i], "-t") && i + 1 < argc)
			tess = (unsigned)strtoul(argv[++i], NULL, 0);
		else if (!strcmp(argv[i], "-d") && i + 1 < argc)
			draws = (unsigned)strtoul(argv[++i], NULL, 0);
		else if (!strcmp(argv[i], "-p") && i + 1 < argc)
			passes = (unsigned)strtoul(argv[++i], NULL, 0);
		else if (!strcmp(argv[i], "-s") && i + 1 < argc)
			min_s = strtod(argv[++i], NULL);
		else if (!strcmp(argv[i], "-c") && i + 1 < argc) {
			const char *q = argv[++i];

			sel = 0;
			while (*q) {
				if (*q >= '0' && *q < '0' + (int)ncfg)
					sel |= 1u << (*q - '0');
				else if (*q != ',' && *q != ' ') {
					fprintf(stderr, "bench: -c takes a "
						"comma list of cell indices "
						"0..%u\n", ncfg - 1);
					return 1;
				}
				q++;
			}
			if (!sel) {
				fprintf(stderr, "bench: -c selected no "
					"cells\n");
				return 1;
			}
		} else {
			fprintf(stderr,
				"usage: glnativemultitex [node] bench "
				"[-t tess] [-d draws] [-p passes] [-s secs] "
				"[-c cells]\n");
			return 1;
		}
	}
	if (!draws)
		draws = 1;
	if (!passes)
		passes = 1;
	if (!build_grid(tess)) {
		fprintf(stderr, "tessellation must be 1..%u (index space is "
			"GL_UNSIGNED_SHORT)\n", GRID_MAX);
		return 1;
	}

	printf("\n== bench: %ux%u grid = %u triangles, %u draw(s)/pass, "
	       "%u base pass(es), >=%.1fs per cell ==\n",
	       tess, tess, grid_tris, draws, passes, min_s);
	printf("   one base pass covers %.2f MPixel; every triangle is "
	       "front-facing, so cull removes nothing\n",
	       0.81 * (double)FBO_W * FBO_H / 1e6);

	for (k = 0; k < ncfg; k++) {
		if (!(sel & (1u << k))) {
			res[k] = (struct bench_result){ 0, 0.0, 0.0, 0.0, 0 };
			continue;
		}
		res[k] = run_bench(cfg[k].units, cfg[k].cull, draws,
				   passes * cfg[k].mul, min_s, tex_r, tex_b);
	}

	printf("\n   units  passes  cull    ms/frame      Mtri/s   MPixel/s   "
	       "frames\n");
	for (k = 0; k < ncfg; k++) {
		if (!(sel & (1u << k))) {
			printf("   %5u  %6u  %s   -- not selected (-c) --\n",
			       cfg[k].units, passes * cfg[k].mul,
			       cfg[k].cull ? "on " : "off");
			continue;
		}
		if (!res[k].drew) {
			printf("   %5u  %6u  %s   BROKEN: the frame is still "
			       "the clear colour, so there is no rate to "
			       "report\n", cfg[k].units, passes * cfg[k].mul,
			       cfg[k].cull ? "on " : "off");
			failures++;
			continue;
		}
		printf("   %5u  %6u  %s  %10.3f  %10.2f %10.1f   %6u\n",
		       cfg[k].units, passes * cfg[k].mul,
		       cfg[k].cull ? "on " : "off",
		       res[k].ms, res[k].mtris, res[k].mpixels, res[k].frames);
	}

	/* res[]: 0 = 1u/1p off, 1 = 2u/1p off, 2 = 1u/1p on, 3 = 2u/1p on,
	 *        4 = 1u/2p off, 5 = 1u/2p on. */
	printf("\n   THE COMPARISON -- same picture, two units in one pass "
	       "against one unit in two:\n");
	if (res[4].drew && res[1].drew)
		printf("     cull off: %8.3f -> %8.3f ms  = %.2fx  (%s)\n",
		       res[4].ms, res[1].ms, res[1].ms / res[4].ms,
		       res[1].ms < res[4].ms ? "multitexture WINS" :
					       "multitexture LOSES");
	if (res[5].drew && res[3].drew)
		printf("     cull on : %8.3f -> %8.3f ms  = %.2fx  (%s)\n",
		       res[5].ms, res[3].ms, res[3].ms / res[5].ms,
		       res[3].ms < res[5].ms ? "multitexture WINS" :
					       "multitexture LOSES");

	printf("\n   what the one-pass cells explain:\n");
	if (res[0].drew && res[1].drew)
		printf("     two units cost %.2fx one unit over the SAME "
		       "coverage (not the same picture)\n",
		       res[1].ms / res[0].ms);
	if (res[1].drew && res[3].drew)
		printf("     two units, cull on/off %.2fx -- the hardware-T&L "
		       "fallback, on identical pixels\n",
		       res[3].ms / res[1].ms);
	if (res[0].drew && res[2].drew)
		printf("     one unit,  cull on/off %.2fx -- the control: one "
		       "unit keeps hardware T&L either way\n",
		       res[2].ms / res[0].ms);

	free(grid_v);
	free(grid_i);
	return 0;
}

int main(int argc, char **argv)
{
	static const EGLint config_attribs[] = {
		EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
		EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
		EGL_ALPHA_SIZE, 0,
		EGL_NONE,
	};
	/* s0 follows x, so R is dark on the left and bright on the right;
	 * s1 follows y, so B is dark on top and bright on the bottom. */
	static const int r_across[4] = { 0, 1, 0, 1 };
	static const int b_down[4]   = { 0, 0, 1, 1 };
	static const int b_bright[4] = { 1, 1, 1, 1 };
	/* argv[1] is the node, argv[2] the mode.  With no mode the five
	 * correctness frames run and nothing is timed, which is what
	 * run-suite.sh calls; `bench` times the matrix instead. */
	const char *path = argc > 1 ? argv[1] : "/dev/dri/card0";
	const int bench = argc > 2 && !strcmp(argv[2], "bench");
	struct gbm_device *gbm;
	EGLDisplay display;
	EGLConfig config;
	EGLContext context;
	EGLint major, minor, count;
	uint8_t texels[TEX_W * TEX_H * 4];
	GLuint tex_r, tex_b, tex_r_rgba, tex_b_rgba;
	GLint units = 0;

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

	if (!resolve_entry_points()) {
		fprintf(stderr, "no framebuffer-object or multitexture entry "
			"points\n");
		return 1;
	}
	glGetIntegerv(GL_MAX_TEXTURE_UNITS, &units);
	printf("gl_max_texture_units=%d\n", units);
	if (units < 2) {
		fprintf(stderr, "the GL implementation exposes %d texture "
			"unit(s)\n", units);
		return 1;
	}
	if (!make_fbo())
		return 1;

	fill_ramp(texels, 0);			/* varies R */
	tex_r = make_texture(texels, GL_RGB);
	tex_r_rgba = make_texture(texels, GL_RGBA);
	fill_ramp(texels, 2);			/* varies B */
	tex_b = make_texture(texels, GL_RGB);
	tex_b_rgba = make_texture(texels, GL_RGBA);

	if (bench) {
		int rc = bench_main(argc - 3, argv + 3, tex_r, tex_b);

		printf("\n== %s: %d failure(s) ==\n",
		       (failures || rc) ? "FAIL" : "PASS", failures);
		eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE,
			       EGL_NO_CONTEXT);
		eglDestroyContext(display, context);
		eglTerminate(display);
		gbm_device_destroy(gbm);
		undo_modeset();
		close(fd);
		return (failures || rc) ? 1 : 0;
	}

	/* == frame 1: two units, two coordinate sets == */
	printf("\n== frame 1: unit 0 = R ramp on s0(x), unit 1 = B ramp on "
	       "s1(y) ==\n");
	bind_unit(0, tex_r);
	bind_unit(1, tex_b);
	frame_begin();
	draw_quad();
	glFinish();
	check(glGetError() == GL_NO_ERROR, "frame 1 raised no GL error");
	check_quad("frame 1", r_across, b_down);

	/* == frame 2: swap the images between the units ==
	 * Unit 0 now carries the B-varying image and unit 1 the R-varying one,
	 * with the coordinate sets unchanged.  So the channel that varies
	 * ACROSS becomes B and the one that varies DOWN becomes R: the exact
	 * transpose of frame 1.  Both units reading one image cannot do that. */
	printf("\n== frame 2: the two images swapped between the units ==\n");
	bind_unit(0, tex_b);
	bind_unit(1, tex_r);
	frame_begin();
	draw_quad();
	glFinish();
	check(glGetError() == GL_NO_ERROR, "frame 2 raised no GL error");
	check_quad("frame 2 (swapped)", b_down, r_across);

	/* == frame 3: disable unit 1 ==
	 * One unit again: R must still vary across, and B must be saturated
	 * everywhere because nothing modulates it.  A unit 1 that keeps
	 * sampling shows up as a B that still varies -- the ownership-latch
	 * failure this gate exists for. */
	printf("\n== frame 3: unit 1 disabled, unit 0 alone ==\n");
	bind_unit(0, tex_r);
	disable_unit(1);
	frame_begin();
	draw_quad();
	glFinish();
	check(glGetError() == GL_NO_ERROR, "frame 3 raised no GL error");
	check_quad("frame 3 (one unit)", r_across, b_bright);

	/* == frame 4: re-enable unit 1 ==
	 * The disable transition zeroes the emitter's per-unit geometry; a
	 * re-enable that fails to restore it declares a 1x1 texture and every
	 * fragment samples texel (0,0), which here is the DARK product in both
	 * channels. */
	printf("\n== frame 4: unit 1 re-enabled ==\n");
	bind_unit(1, tex_b);
	frame_begin();
	draw_quad();
	glFinish();
	check(glGetError() == GL_NO_ERROR, "frame 4 raised no GL error");
	check_quad("frame 4 (re-enabled)", r_across, b_down);

	/* == frame 5: the RGBA arm ==
	 * Same geometry and the same two ramps, uploaded as GL_RGBA so the state
	 * tracker compiles the OTHER GL_MODULATE: one instruction shorter, the
	 * textures' alpha multiplied in, and a different hardware equation.  The
	 * picture is identical because both textures are opaque -- which is the
	 * point: the driver must reach it through a different environment. */
	printf("\n== frame 5: the same draw with RGBA textures (the other "
	       "MODULATE arm) ==\n");
	bind_unit(0, tex_r_rgba);
	bind_unit(1, tex_b_rgba);
	frame_begin();
	draw_quad();
	glFinish();
	check(glGetError() == GL_NO_ERROR, "frame 5 raised no GL error");
	check_quad("frame 5 (RGBA arm)", r_across, b_down);

	/* == frame 6: GL_MODULATE x GL_ADD (ABI 1.68) ==
	 * Quake III's collapsed additive stage: unit 0 MODULATE over an RGBA
	 * texture, unit 1 ADD over an RGB one -- the exact program the driver
	 * recognizes for it.  On a kernel without the feature the draw diverts
	 * to the CPU, which this BAR0 verdict cannot see, so it is skipped. */
	if (texenv_add) {
		GLuint tex_add0, tex_add1;

		printf("\n== frame 6: unit 0 MODULATE (RGBA) x unit 1 ADD (RGB) "
		       "==\n");
		fill_add_ramp(texels, 0);
		tex_add0 = make_texture(texels, GL_RGBA);
		fill_add_ramp(texels, 2);
		tex_add1 = make_texture(texels, GL_RGB);
		bind_unit_env(0, tex_add0, GL_MODULATE);
		bind_unit_env(1, tex_add1, GL_ADD);
		frame_begin();
		draw_quad();
		glFinish();
		check(glGetError() == GL_NO_ERROR,
		      "frame 6 raised no GL error");
		check_add("frame 6 (MODULATE x ADD)");

		/* == frame 7: unit 0 RGB ==
		 * The vertex alpha now passes through both units, and the
		 * state tracker fuses the product and the sum into one MAD:
		 * the other program Quake III emits for the same stage. */
		printf("\n== frame 7: unit 0 MODULATE (RGB) x unit 1 ADD (RGB), "
		       "the fused program ==\n");
		fill_add_ramp(texels, 0);
		tex_add0 = make_texture(texels, GL_RGB);
		bind_unit_env(0, tex_add0, GL_MODULATE);
		bind_unit_env(1, tex_add1, GL_ADD);
		frame_begin();
		draw_quad();
		glFinish();
		check(glGetError() == GL_NO_ERROR,
		      "frame 7 raised no GL error");
		check_add("frame 7 (fused MODULATE x ADD)");
	} else {
		printf("\n== frames 6-7: SKIP, the kernel lacks "
		       "FEATURE_TEXENV_ADD (ABI 1.68) ==\n");
	}

	printf("\n== %s: %d failure(s) ==\n", failures ? "FAIL" : "PASS",
	       failures);

	eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglDestroyContext(display, context);
	eglTerminate(display);
	gbm_device_destroy(gbm);
	undo_modeset();
	close(fd);
	return failures ? 1 : 0;
}
