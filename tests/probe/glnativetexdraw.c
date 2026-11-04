// SPDX-License-Identifier: MIT
/*
 * Real OpenGL texturing through the native Wildcat path.
 *
 * glnativetriangle proves the untextured Mesa draw path; wc3dtexdraw proves
 * the kernel-level textured draw.  This closes the gap between them: a real
 * GL client -- glTexImage2D, glTexParameteri, glEnable(GL_TEXTURE_2D),
 * glTexCoordPointer, glDrawElements -- through Mesa's state tracker and the
 * wildcat vbuf backend, onto the hardware sampler.
 *
 * Scaffolding (modeset, surfaceless EGL context, 1024x1024 FBO, BAR0
 * verdict) is glnativetriangle's; see the notes there for why GBM window
 * surfaces and glReadPixels are both unusable.  Two rules from the texture
 * hardware sessions apply to every verdict here:
 *   - the first BAR0 access after a draw can return a stale cache line, so
 *     every sample is read twice and the second read is trusted
 *     (findings docs/11-textures.md section 11.6 section 4b.1);
 *   - BAR0 is never touched between a frame's glClear and its final glFinish
 *     (section 4a: a mid-frame read can make the following draw not land).
 *
 * Frames and gates:
 *   1. 64x64 quadrant texture (TL red, TR green, BL blue, BR white),
 *      GL_NEAREST, white vertices: MODULATE passes texels through.  The four
 *      quarter samples must be the four quadrant colours -- each column of
 *      the quad shows its own s-half of the texture; the vertical (t)
 *      orientation is reported, not asserted.  The centre must be ONE
 *      saturated quadrant colour (GL_NEAREST does not blend).  If this gate
 *      fails, the same frame is drawn once more and re-checked: a pass only
 *      on the retry means the texture decision went back to being one draw
 *      late (the vertex layout must be fixed AFTER the texture sync).
 *   2. Same texture, 0x80 grey vertices: every quarter at half intensity.
 *   3. Teardown: an all-cyan texture is drawn (so a stale unit cannot hide
 *      behind white texels -- MODULATE times white is invisible), texturing
 *      is disabled, and a solid yellow triangle follows.  Its inside must be
 *      exactly ff/ff/00: a unit still sampling would give 00/ff/00 whatever
 *      texel it reads.  A point inside the old quad but outside the triangle
 *      separates "stale frame" from "stale texturing".
 *
 * Needs the same module configuration as wc3dtexdraw: ucode=2
 * display_target=1 double_buffer=0 pbuffer_clear=0.  Checked up front so a
 * configuration mistake fails with a message instead of imitating a bug.
 *
 * Build and run on the blade:
 *   cc -O2 -Wall -Wextra -Werror -Wno-unused-const-variable \
 *      -o glnativetexdraw glnativetexdraw.c \
 *      $(pkg-config --cflags --libs libdrm gbm egl gl)
 *   cd /root/mesa && meson devenv -C b-wildcat \
 *      env WILDCAT_NATIVE=2 /root/wildcat/glnativetexdraw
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

#include "../../wildcat_bar_guard.h"

#include "../../wildcat_drm.h"

#define W 1280
#define H 1024

#define FBO_W 1024
#define FBO_H 1024

#define TEX_W 64
#define TEX_H 64

/* Distinguishable from every texel colour and from black. */
#define CLEAR_R 0.20f
#define CLEAR_G 0.10f
#define CLEAR_B 0.40f
#define CLEAR8(f) ((int)((f) * 255.0f + 0.5f))

/*
 * The quad spans clip +-0.9 of the 1280x1024 target: window x 64..1216,
 * y 51..973.  Quarter centres and discriminators, from wc3dtexdraw.
 */
#define QX_LO 352u
#define QX_HI 928u
#define QY_LO 281u
#define QY_HI 742u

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
	/* Bool module parameters read back as Y/N, not 1/0. */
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
		/*
		 * All four are driver defaults, so the usual remedy is simply
		 * to reload with no parameters at all.  double_buffer is the
		 * one that cannot be relaxed: this probe samples IMAGE0
		 * directly, and under double buffering the 3D target is the
		 * hidden IMAGE1, so every verdict would read the wrong buffer.
		 */
		fprintf(stderr,
			"module parameter %s != %s; these are the defaults, so "
			"\"rmmod wildcat_kms; insmod wildcat_kms.ko\" should "
			"be enough\n",
			params[i].name, params[i].want);
		ok = 0;
	}
	return ok;
}

/* ---- FBO entry points (GL 1.5 context; see glnativetriangle) ------------- */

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
	/* Leave the attachment unbound from the sampler slot: GL_TEXTURE_2D is
	 * only ever enabled while one of the probe textures is bound. */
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

/* ---- double-read BAR0 verdict --------------------------------------------
 *
 * Every point is read twice in the same mapping; the second read wins and a
 * disagreement is reported.  A single BAR0 sample is untrustworthy on this
 * host (stale cache line after a draw).
 */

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

/* Texel (0,0) is deliberately saturated non-white RED: a constant-(0,0)
 * texcoord failure paints the whole quad red instead of silently passing. */
static void fill_quadrants(uint8_t *t)
{
	unsigned x, y;

	for (y = 0; y < TEX_H; y++)
		for (x = 0; x < TEX_W; x++) {
			uint8_t *p = t + (y * TEX_W + x) * 4;
			int right = x >= TEX_W / 2, bottom = y >= TEX_H / 2;

			p[0] = (!right && !bottom) ? 0xff : (right && bottom) ? 0xff : 0x00;
			p[1] = (right && !bottom) ? 0xff : (right && bottom) ? 0xff : 0x00;
			p[2] = (!right && bottom) ? 0xff : (right && bottom) ? 0xff : 0x00;
			p[3] = 0xff;
		}
}

static void fill_solid(uint8_t *t, uint8_t r, uint8_t g, uint8_t b)
{
	unsigned i;

	for (i = 0; i < TEX_W * TEX_H; i++) {
		t[i * 4 + 0] = r;
		t[i * 4 + 1] = g;
		t[i * 4 + 2] = b;
		t[i * 4 + 3] = 0xff;
	}
}

static GLuint make_texture(const uint8_t *texels)
{
	GLuint tex = 0;

	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, TEX_W, TEX_H, 0, GL_RGBA,
		     GL_UNSIGNED_BYTE, texels);
	/* Explicit: the GL default min filter is NEAREST_MIPMAP_LINEAR, which
	 * with only level 0 makes the texture INCOMPLETE -- st then binds no
	 * sampler view at all and the draw is untextured by GL semantics. */
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	return tex;
}

/* ---- geometry -------------------------------------------------------------
 *
 * AVP's shape: interleaved vertex arrays, indexed GL_TRIANGLES with
 * GL_UNSIGNED_SHORT indices.
 */

struct vertex {
	float x, y, z;
	float s, t;
	uint8_t r, g, b, a;
};

static const GLushort quad_indices[] = { 0, 1, 2, 0, 2, 3 };

static void draw_quad_alpha(uint8_t grey, uint8_t alpha)
{
	const struct vertex v[4] = {
		{ -0.9f,  0.9f, 0.0f, 0.0f, 0.0f, grey, grey, grey, alpha },
		{  0.9f,  0.9f, 0.0f, 1.0f, 0.0f, grey, grey, grey, alpha },
		{  0.9f, -0.9f, 0.0f, 1.0f, 1.0f, grey, grey, grey, alpha },
		{ -0.9f, -0.9f, 0.0f, 0.0f, 1.0f, grey, grey, grey, alpha },
	};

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

static void draw_quad(uint8_t grey)
{
	draw_quad_alpha(grey, 255);
}

/* Solid yellow, clip (0,0.5) (-0.5,-0.5) (0.5,-0.5): window x 320..960,
 * y 256..768.  (QX_LO,QY_LO) is outside it, (QX_HI,QY_HI) is inside. */
static void draw_teardown_triangle(void)
{
	static const struct vertex v[3] = {
		{  0.0f,  0.5f, 0.0f, 0.0f, 0.0f, 255, 255, 0, 255 },
		{ -0.5f, -0.5f, 0.0f, 0.0f, 0.0f, 255, 255, 0, 255 },
		{  0.5f, -0.5f, 0.0f, 0.0f, 0.0f, 255, 255, 0, 255 },
	};
	static const GLushort idx[] = { 0, 1, 2 };

	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_COLOR_ARRAY);
	glVertexPointer(3, GL_FLOAT, sizeof(*v), &v[0].x);
	glColorPointer(4, GL_UNSIGNED_BYTE, sizeof(*v), &v[0].r);
	glDrawElements(GL_TRIANGLES, 3, GL_UNSIGNED_SHORT, idx);
	glDisableClientState(GL_COLOR_ARRAY);
	glDisableClientState(GL_VERTEX_ARRAY);
}

/* ---- gates ---------------------------------------------------------------- */

static int is_colour(const struct sample *s, int r, int g, int b, int tol)
{
	return abs((int)s->r - r) <= tol && abs((int)s->g - g) <= tol &&
	       abs((int)s->b - b) <= tol;
}

static const char *classify(const struct sample *s, int scale)
{
	if (is_colour(s, scale, 0, 0, 2))
		return "red";
	if (is_colour(s, 0, scale, 0, 2))
		return "green";
	if (is_colour(s, 0, 0, scale, 2))
		return "blue";
	if (is_colour(s, scale, scale, scale, 2))
		return "white";
	return NULL;
}

/* Quadrant gate shared by frames 1 and 2; scale = 0xff or ~0x80. */
static int check_quadrants(int scale, const char *label)
{
	struct sample s[7] = {
		{ QX_LO, QY_LO, 0, 0, 0 }, { QX_HI, QY_LO, 0, 0, 0 },
		{ QX_LO, QY_HI, 0, 0, 0 }, { QX_HI, QY_HI, 0, 0, 0 },
		{ W / 2, H / 2, 0, 0, 0 },		/* NEAREST discriminator */
		{ 32, H / 2, 0, 0, 0 },			/* outside the quad */
		{ W / 2, 20, 0, 0, 0 },			/* outside the quad */
	};
	const char *c[4];
	unsigned i;
	int ok = 1, left_ok, right_ok, centre_ok, outside_ok = 1;

	if (!read_samples(s, 7)) { failures++; return 0; }
	for (i = 0; i < 7; i++)
		printf("  IMAGE0 (%4u,%4u) R=%02x G=%02x B=%02x\n",
		       s[i].x, s[i].y, s[i].r, s[i].g, s[i].b);
	for (i = 0; i < 4; i++)
		c[i] = classify(&s[i], scale);

	/* Left column carries the s<0.5 texels {red, blue}, right column the
	 * s>0.5 texels {green, white}, each exactly once per column.  Which of
	 * the pair is on top is the t orientation -- reported, not asserted. */
	left_ok = c[0] && c[2] && strcmp(c[0], c[2]) &&
		  (!strcmp(c[0], "red") || !strcmp(c[0], "blue")) &&
		  (!strcmp(c[2], "red") || !strcmp(c[2], "blue"));
	right_ok = c[1] && c[3] && strcmp(c[1], c[3]) &&
		   (!strcmp(c[1], "green") || !strcmp(c[1], "white")) &&
		   (!strcmp(c[3], "green") || !strcmp(c[3], "white"));
	centre_ok = classify(&s[4], scale) != NULL;
	for (i = 5; i < 7; i++)
		if (s[i].r != CLEAR8(CLEAR_R) || s[i].g != CLEAR8(CLEAR_G) ||
		    s[i].b != CLEAR8(CLEAR_B))
			outside_ok = 0;

	if (left_ok && right_ok)
		printf("  t orientation: top-left quarter samples the %s "
		       "texel row\n", c[0]);
	printf("  [%s] %s: left column {red,blue}\n",
	       left_ok ? "PASS" : "FAIL", label);
	printf("  [%s] %s: right column {green,white}\n",
	       right_ok ? "PASS" : "FAIL", label);
	printf("  [%s] %s: centre is one saturated quadrant colour "
	       "(GL_NEAREST does not blend)\n",
	       centre_ok ? "PASS" : "FAIL", label);
	printf("  [%s] %s: outside the quad is the glClear colour\n",
	       outside_ok ? "PASS" : "FAIL", label);
	if (!(left_ok && right_ok && centre_ok && outside_ok)) {
		ok = 0;
		failures++;
		if (c[0] && c[1] && c[2] && c[3] &&
		    !strcmp(c[0], "red") && !strcmp(c[1], "red") &&
		    !strcmp(c[2], "red") && !strcmp(c[3], "red"))
			printf("        every quarter is texel (0,0) RED: the "
			       "texcoords never made it into the vertex "
			       "layout\n");
	}
	return ok;
}

static void frame_begin_keep_blend(void)
{
	glViewport(0, 0, FBO_W, FBO_H);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_CULL_FACE);
	glDisable(GL_ALPHA_TEST);
	glClearColor(CLEAR_R, CLEAR_G, CLEAR_B, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
}

static void frame_begin(void)
{
	glDisable(GL_BLEND);
	frame_begin_keep_blend();
}

int main(int argc, char **argv)
{
	static const EGLint config_attribs[] = {
		EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
		EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
		EGL_ALPHA_SIZE, 0,
		EGL_NONE,
	};
	const char *path = argc > 1 ? argv[1] : "/dev/dri/card0";
	struct gbm_device *gbm;
	EGLDisplay display;
	EGLConfig config;
	EGLContext context;
	EGLint major, minor, count;
	uint8_t texels[TEX_W * TEX_H * 4];
	GLuint tex_quadrants, tex_cyan;
	struct sample td[3];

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

	fill_quadrants(texels);
	tex_quadrants = make_texture(texels);
	fill_solid(texels, 0x00, 0xff, 0xff);
	tex_cyan = make_texture(texels);

	/* == frame 1: MODULATE x white == */
	printf("\n== frame 1: quadrant texture, GL_NEAREST, white vertices ==\n");
	glBindTexture(GL_TEXTURE_2D, tex_quadrants);
	glEnable(GL_TEXTURE_2D);
	frame_begin();
	draw_quad(0xff);
	glFinish();
	check(glGetError() == GL_NO_ERROR, "frame 1 raised no GL error");
	if (!check_quadrants(0xff, "frame 1")) {
		printf("  retrying the identical frame once:\n");
		frame_begin();
		draw_quad(0xff);
		glFinish();
		if (check_quadrants(0xff, "frame 1 retry"))
			printf("        the retry passing means the texture "
			       "decision is one draw late again (layout "
			       "fixed before the texture sync)\n");
	}

	/* == frame 2: MODULATE x 0x80 grey == */
	printf("\n== frame 2: same texture, 0x80 grey vertices ==\n");
	frame_begin();
	draw_quad(0x80);
	glFinish();
	check(glGetError() == GL_NO_ERROR, "frame 2 raised no GL error");
	check_quadrants(0x80, "frame 2");

	/* == frame 3: teardown == */
	printf("\n== frame 3: cyan texture, then disable, then yellow ==\n");
	glBindTexture(GL_TEXTURE_2D, tex_cyan);
	frame_begin();
	draw_quad(0xff);
	glFinish();
	glDisable(GL_TEXTURE_2D);
	glBindTexture(GL_TEXTURE_2D, 0);
	frame_begin();
	draw_teardown_triangle();
	glFinish();
	check(glGetError() == GL_NO_ERROR, "frame 3 raised no GL error");

	td[0] = (struct sample){ W / 2, H / 2, 0, 0, 0 };
	td[1] = (struct sample){ QX_LO, QY_LO, 0, 0, 0 };
	td[2] = (struct sample){ QX_HI, QY_HI, 0, 0, 0 };
	if (read_samples(td, 3)) {
		unsigned i;

		for (i = 0; i < 3; i++)
			printf("  IMAGE0 (%4u,%4u) R=%02x G=%02x B=%02x\n",
			       td[i].x, td[i].y, td[i].r, td[i].g, td[i].b);
		check(td[0].r == 0xff && td[0].g == 0xff && td[0].b == 0x00,
		      "after disable the triangle is exactly yellow "
		      "(a stale MODULATE unit would give 00/ff/00)");
		check(td[1].r == CLEAR8(CLEAR_R) &&
		      td[1].g == CLEAR8(CLEAR_G) &&
		      td[1].b == CLEAR8(CLEAR_B),
		      "inside the old quad but outside the triangle is the "
		      "clear colour (the frame really was re-cleared)");
		check(td[2].r == 0xff && td[2].g == 0xff && td[2].b == 0x00,
		      "the triangle's lower-right discriminator is yellow");
	} else {
		failures++;
	}

	/* == frame 4: re-enable the SAME texture ==
	 * The disable transition zeroes the emitter's texture geometry; a
	 * re-enable that fails to restore it builds a configuration word of
	 * zeros -- a 1x1 texture, every fragment sampling texel (0,0).  With
	 * the all-cyan image that failure is invisible in colour, but a 64x64
	 * REPEATed sample of a 1x1 declaration corrupts nothing here -- the
	 * gate is that the re-enabled quad samples cyan at all four quarters
	 * and the frame raises no error (the kernel validator rejects a
	 * zero-extent configuration outright, which would drop the draw and
	 * leave the clear colour). */
	printf("\n== frame 4: re-enable the same cyan texture ==\n");
	glBindTexture(GL_TEXTURE_2D, tex_cyan);
	glEnable(GL_TEXTURE_2D);
	frame_begin();
	draw_quad(0xff);
	glFinish();
	check(glGetError() == GL_NO_ERROR, "frame 4 raised no GL error");
	td[0] = (struct sample){ QX_LO, QY_LO, 0, 0, 0 };
	td[1] = (struct sample){ QX_HI, QY_HI, 0, 0, 0 };
	td[2] = (struct sample){ 32, H / 2, 0, 0, 0 };
	if (read_samples(td, 3)) {
		unsigned i;

		for (i = 0; i < 3; i++)
			printf("  IMAGE0 (%4u,%4u) R=%02x G=%02x B=%02x\n",
			       td[i].x, td[i].y, td[i].r, td[i].g, td[i].b);
		check(td[0].r == 0x00 && td[0].g == 0xff && td[0].b == 0xff &&
		      td[1].r == 0x00 && td[1].g == 0xff && td[1].b == 0xff,
		      "the re-enabled quad samples cyan (extents survived "
		      "the disable/re-enable round trip)");
		check(td[2].r == CLEAR8(CLEAR_R) && td[2].g == CLEAR8(CLEAR_G) &&
		      td[2].b == CLEAR8(CLEAR_B),
		      "outside the re-enabled quad is the clear colour");
	} else {
		failures++;
	}

	/* == frame 5: rebind a DIFFERENT texture ==
	 * Exercises the kernel single-slot handover: TEX_FREE of the cyan
	 * allocation (which must echo the live extents or it is -EINVAL and
	 * the slot is stuck -EBUSY) followed by ALLOC+UPLOAD of the quadrant
	 * image. */
	printf("\n== frame 5: rebind the quadrant texture ==\n");
	glBindTexture(GL_TEXTURE_2D, tex_quadrants);
	frame_begin();
	draw_quad(0xff);
	glFinish();
	check(glGetError() == GL_NO_ERROR, "frame 5 raised no GL error");
	check_quadrants(0xff, "frame 5");

	/* == frame 6: textured + BLEND (the ST_RGBA vertex layout) ==
	 * First hardware run of the 9-float [s,t,r,g,b,a,x,y,z] vertex under
	 * IVA 0x70014400 (findings docs/08-command-stream.md section 8.10 -- the
	 * words are proven vendor code evaluations, but never observed on
	 * hardware before this gate).  White vertices with alpha 0x80 under
	 * GL_SRC_ALPHA/GL_ONE_MINUS_SRC_ALPHA: every quarter must be
	 * (128*texel + 127*clear)/255, so both the texcoord AND the vertex
	 * alpha must survive the 9-float packing to pass.  A stride slip
	 * paints garbage geometry; a dropped alpha gives the unblended texel.
	 */
	printf("\n== frame 6: quadrant texture + blend, alpha 0x80 ==\n");
	glEnable(GL_BLEND);
	glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	frame_begin_keep_blend();
	draw_quad_alpha(0xff, 0x80);
	glFinish();
	glDisable(GL_BLEND);
	check(glGetError() == GL_NO_ERROR, "frame 6 raised no GL error");
	{
		static const uint8_t texel[4][3] = {
			{ 0xff, 0x00, 0x00 }, { 0x00, 0xff, 0x00 },
			{ 0x00, 0x00, 0xff }, { 0xff, 0xff, 0xff },
		};
		struct sample s[5] = {
			{ QX_LO, QY_LO, 0, 0, 0 }, { QX_HI, QY_LO, 0, 0, 0 },
			{ QX_LO, QY_HI, 0, 0, 0 }, { QX_HI, QY_HI, 0, 0, 0 },
			{ 32, H / 2, 0, 0, 0 },
		};
		const uint8_t clear[3] =
			{ CLEAR8(CLEAR_R), CLEAR8(CLEAR_G), CLEAR8(CLEAR_B) };
		unsigned i, k;
		int blend_ok = 1, outside_ok;

		if (read_samples(s, 5)) {
			for (i = 0; i < 5; i++)
				printf("  IMAGE0 (%4u,%4u) R=%02x G=%02x B=%02x\n",
				       s[i].x, s[i].y, s[i].r, s[i].g, s[i].b);
			/* Column membership as in frames 1/2: left = {red,blue},
			 * right = {green,white}, orientation free.  Test each
			 * point against both candidates blended. */
			for (i = 0; i < 4; i++) {
				const uint8_t *obs = &s[i].r;
				int cand_ok = 0;

				for (k = 0; k < 4; k++) {
					int right = (i == 1 || i == 3);
					int is_right_texel = (k == 1 || k == 3);
					int match = 1;
					unsigned c;

					if (right != is_right_texel)
						continue;
					for (c = 0; c < 3; c++) {
						int want = (128 * texel[k][c] +
							    127 * clear[c]) / 255;

						if (abs((int)obs[c] - want) > 4)
							match = 0;
					}
					cand_ok |= match;
				}
				if (!cand_ok)
					blend_ok = 0;
			}
			check(blend_ok, "every quarter is (128*texel + "
			      "127*clear)/255: texcoord and vertex alpha both "
			      "survive the 9-float ST_RGBA vertex");
			outside_ok = s[4].r == clear[0] && s[4].g == clear[1] &&
				     s[4].b == clear[2];
			check(outside_ok,
			      "outside the blended quad is the clear colour");
		} else {
			failures++;
		}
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
