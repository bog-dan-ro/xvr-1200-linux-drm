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
 * verdict) is glnativetexdraw's; see the notes there, including the two P3 rules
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
 *
 * Needs the same module configuration as glnativetexdraw: ucode=2
 * display_target=1 double_buffer=0 pbuffer_clear=0.
 *
 * Build and run on the blade:
 *   cc -O2 -Wall -Wextra -o glnativemultitex glnativemultitex.c \
 *      $(pkg-config --cflags --libs libdrm gbm egl gl)
 *   cd /root/mesa && meson devenv -C b-wildcat \
 *      env WILDCAT_NATIVE=2 /root/wildcat/probe/glnativemultitex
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

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <gbm.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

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

/* Bind `tex` on unit `unit` with GL_MODULATE, the environment the recognized
 * two-unit fragment program corresponds to. */
static void bind_unit(unsigned unit, GLuint tex)
{
	p_active_texture(unit ? GL_TEXTURE1 : GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
	glEnable(GL_TEXTURE_2D);
	p_active_texture(GL_TEXTURE0);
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
	const char *path = argc > 1 ? argv[1] : "/dev/dri/card0";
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
