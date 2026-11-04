// SPDX-License-Identifier: MIT
/*
 * Real OpenGL through the native Wildcat path.
 *
 * Unlike wildcat-triangle-probe, which drives Gallium directly, this goes in at
 * the top: glViewport, glClear, glEnableClientState, glVertexPointer,
 * glColorPointer and glDrawElements, through Mesa's state tracker, the vbo
 * module and draw_vbo, into the Wildcat draw-module backend.  It draws indexed
 * GL_TRIANGLES with GL_UNSIGNED_SHORT indices and unsigned-byte colours, which
 * is the shape the target application actually uses.
 *
 * EGL/GBM rather than GLX, because DRM_IOCTL_WILDCAT_SUBMIT is master-only: the
 * process that draws has to be the process that set the mode, and under Xorg the
 * X server would hold master.  So this program opens the card, does its own
 * 1280x1024 modeset, and only then builds a GL context on it.
 *
 * It renders into a framebuffer object, with a surfaceless context, rather than
 * into a GBM window surface.  Not for convenience: on this big-endian host
 * EGL/GBM cannot currently produce a window surface at all.  GBM allocates only
 * XRGB8888 (BGRX8888 and BGRA8888 fail), while the EGL configs the screen
 * advertises carry native visuals BX24/BA24/XR30/AR30 and *no* config matches
 * XR24, so dri2_drm_config_is_compatible() rejects every pairing.  That is a
 * format-mapping mismatch inside Mesa's GBM visual table, independent of the
 * Wildcat draw path, and it is the next thing to fix for a windowed client.
 *
 * An FBO avoids it: its colour attachment is an ordinary pipe_resource from the
 * screen, so nothing in the GBM/DRI buffer path is involved.
 *
 * The FBO is 1024x1024, not 1280x1024, because the screen advertises
 * npot_textures = false and glTexImage2D therefore rejects a 1280-wide texture.
 * That costs nothing geometrically: the backend normalizes window coordinates
 * back to NDC against the bound framebuffer, and the hardware viewport maps NDC
 * over the whole target, so the two size factors cancel and the triangle lands
 * on exactly the same screen pixels as wildcat-triangle-probe's.  It does mean
 * the framebuffer is not the same size as the scanout, so this needs
 * WILDCAT_NATIVE=2 rather than 1.  Both of those are worth removing later: the
 * npot cap is inconsistent with a device whose render target is 1280 wide.
 *
 * The verdict is IMAGE0 read out of BAR0, sampled at the same points as
 * wildcat-triangle-probe and drawing the same triangle, so the two clients must
 * produce the same pixels.
 *
 * The frame holds two draws and a real glClear, which is the point: with the
 * kernel adding its own opaque-black clear to every DRAW (pbuffer_clear=1) a
 * frame can only ever show its last draw, so this needs pbuffer_clear=0.
 * The checks are written so that configuration mistake fails with a message
 * saying so rather than looking like a driver bug.
 *
 * This deliberately does not present.  The kernel renders into the live
 * scanout, so the frame is already displayed; there is nothing to flip.
 *
 * Build and run on the blade:
 *   cc -O2 -Wall -Wextra -Werror -Wno-unused-const-variable \
 *      -o glnativetriangle glnativetriangle.c \
 *      $(pkg-config --cflags --libs libdrm gbm egl gl)
 *   cd /root/mesa && meson devenv -C b-wildcat \
 *      env WILDCAT_NATIVE=2 /root/wildcat/glnativetriangle
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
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

/* The geometry the kernel bootstrap oracle covers; see tests/wc3dtest.c.  This
 * is the scanout, which is also the kernel's render target. */
#define W 1280
#define H 1024

/* The GL framebuffer.  Power of two; see the note above. */
#define FBO_W 1024
#define FBO_H 1024

/* The clear colour, which must be what shows through outside both triangles. */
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

/* FBO entry points, resolved at run time: the context reports GL 1.5, so these
 * come from ARB_framebuffer_object or its EXT predecessor rather than core. */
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

/* A colour texture bound as the draw framebuffer. */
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

	status = p_check_framebuffer_status(GL_FRAMEBUFFER_TARGET);
	printf("fbo=%ux%u status=0x%x\n", FBO_W, FBO_H, status);
	return status == GL_FRAMEBUFFER_IS_COMPLETE;
}

static int egl_fail(const char *what)
{
	fprintf(stderr, "%s failed: EGL error 0x%x\n", what, eglGetError());
	return 1;
}

/* Establish the scanout the kernel will bind as the render target. */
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
		fprintf(stderr, "oracle mode %ux%u is unavailable\n", W, H);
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
	printf("modeset=%ux%u@%u crtc=%u connector=%u\n", W, H, mode.vrefresh,
	       res->crtcs[0], conn->connector_id);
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

/* ---- IMAGE verdict, the same BAR0 view /root/wildcat/fbpix uses ---------- */

struct sample { unsigned x, y; uint8_t r, g, b; };

static unsigned next_pow2(unsigned v)
{
	unsigned r = 1;

	while (r < v) r <<= 1;
	return r;
}

static int read_samples(unsigned image, struct sample *s, unsigned n)
{
	wc_bar_check();
	const char *path = "/sys/class/drm/card0/device/resource0";
	unsigned stride = next_pow2(W);
	size_t image_size = (size_t)stride * H * 4;
	size_t map_size = (image + 1) * image_size;
	volatile const uint8_t *bar;
	int bar_fd = open(path, O_RDONLY);
	unsigned i;

	if (image > 1)
		return 0;
	if (bar_fd < 0) { perror(path); return 0; }
	bar = mmap(NULL, map_size, PROT_READ, MAP_SHARED, bar_fd, 0);
	close(bar_fd);
	if (bar == MAP_FAILED) { perror("mmap resource0"); return 0; }

	for (i = 0; i < n; i++) {
		size_t off = image * image_size +
			     ((size_t)s[i].y * stride + s[i].x) * 4;

		s[i].r = bar[off]; s[i].g = bar[off + 1]; s[i].b = bar[off + 2];
	}
	munmap((void *)bar, map_size);
	return 1;
}

/*
 * Optional, observation-only physical-target differential.  It snapshots the
 * same coordinates in IMAGE0 and IMAGE1 before and after the GL frame.  The
 * mode layout puts IMAGE1 immediately after the stride*height*4 IMAGE0 span.
 * This neither writes BAR0 nor changes GL/DRM state.
 */
#define DB_PROBE_SAMPLES 8
static const unsigned db_probe_xy[DB_PROBE_SAMPLES][2] = {
	{ W / 2, H / 2 },
	{ W / 2, H * 3 / 20 },
	{ W * 5 / 32, H * 7 / 8 },
	{ W * 27 / 32, H * 7 / 8 },
	{ 240, 205 },
	{ W / 64, H / 64 },
	{ W - 8, H / 64 },
	{ W / 2, H - 8 },
};
static struct sample db_before[2][DB_PROBE_SAMPLES];
static int db_probe_valid;
static unsigned db_changed[2];

static void db_probe_begin(void)
{
	unsigned image, i;

	db_probe_valid = 0;
	db_changed[0] = 0;
	db_changed[1] = 0;
	for (image = 0; image < 2; image++) {
		for (i = 0; i < DB_PROBE_SAMPLES; i++) {
			db_before[image][i].x = db_probe_xy[i][0];
			db_before[image][i].y = db_probe_xy[i][1];
		}
		if (!read_samples(image, db_before[image], DB_PROBE_SAMPLES))
			return;
	}
	db_probe_valid = 1;
}

static void db_probe_end(void)
{
	struct sample after[2][DB_PROBE_SAMPLES];
	unsigned image, i;

	if (!db_probe_valid)
		return;
	for (image = 0; image < 2; image++) {
		memcpy(after[image], db_before[image], sizeof(after[image]));
		if (!read_samples(image, after[image], DB_PROBE_SAMPLES))
			return;
		for (i = 0; i < DB_PROBE_SAMPLES; i++) {
			const struct sample *a = &db_before[image][i];
			const struct sample *b = &after[image][i];

			if (a->r == b->r && a->g == b->g && a->b == b->b)
				continue;
			db_changed[image]++;
			printf("  IMAGE%u (%4u,%4u) %02x%02x%02x -> %02x%02x%02x\n",
			       image, b->x, b->y, a->r, a->g, a->b,
			       b->r, b->g, b->b);
		}
	}
	printf("  DB_TARGET_DIFF: IMAGE0 %u/%u changed, IMAGE1 %u/%u changed\n",
	       db_changed[0], DB_PROBE_SAMPLES,
	       db_changed[1], DB_PROBE_SAMPLES);
}

static void check_image_color(unsigned image, uint8_t r, uint8_t g, uint8_t b)
{
	struct sample samples[DB_PROBE_SAMPLES];
	unsigned i;
	int exact = 1;
	char verdict[96];

	for (i = 0; i < DB_PROBE_SAMPLES; i++) {
		samples[i].x = db_probe_xy[i][0];
		samples[i].y = db_probe_xy[i][1];
	}
	if (!read_samples(image, samples, DB_PROBE_SAMPLES)) {
		failures++;
		return;
	}
	for (i = 0; i < DB_PROBE_SAMPLES; i++)
		if (samples[i].r != r || samples[i].g != g || samples[i].b != b)
			exact = 0;
	snprintf(verdict, sizeof(verdict),
		 "IMAGE%u samples equal clear colour %02x%02x%02x",
		 image, r, g, b);
	check(exact, verdict);
}

static void check_image_background(unsigned image,
				   uint8_t r, uint8_t g, uint8_t b)
{
	struct sample samples[DB_PROBE_SAMPLES];
	unsigned i;
	int exact = 1;
	char verdict[96];

	for (i = 0; i < DB_PROBE_SAMPLES; i++) {
		samples[i].x = db_probe_xy[i][0];
		samples[i].y = db_probe_xy[i][1];
	}
	if (!read_samples(image, samples, DB_PROBE_SAMPLES)) {
		failures++;
		return;
	}
	for (i = 5; i < DB_PROBE_SAMPLES; i++)
		if (samples[i].r != r || samples[i].g != g || samples[i].b != b)
			exact = 0;
	snprintf(verdict, sizeof(verdict),
		 "IMAGE%u background samples equal clear colour %02x%02x%02x",
		 image, r, g, b);
	check(exact, verdict);
}

/* Rounded 8-bit value of a float clear component, as the driver converts it. */
#define CLEAR8(f) ((int)((f) * 255.0f + 0.5f))

static void check_scanout(void)
{
	struct sample s[] = {
		{ W / 2, H / 2, 0, 0, 0 },	 /* centre, weight (.5,.25,.25) */
		{ W / 2, H * 3 / 20, 0, 0, 0 }, /* below the red apex         */
		{ W * 5 / 32, H * 7 / 8, 0, 0, 0 }, /* green bottom-left      */
		{ W * 27 / 32, H * 7 / 8, 0, 0, 0 }, /* blue bottom-right      */
		{ 240, 205, 0, 0, 0 },		 /* inside the yellow triangle */
		{ W / 64, H / 64, 0, 0, 0 },	 /* outside both               */
		{ W - 8, H / 64, 0, 0, 0 },	 /* outside both               */
		{ W / 2, H - 8, 0, 0, 0 },	 /* outside both               */
	};
	const unsigned n = sizeof(s) / sizeof(s[0]);
	unsigned i;
	int clear_ok = 1;

	if (!read_samples(0, s, n)) { failures++; return; }
	for (i = 0; i < n; i++)
		printf("  IMAGE0 (%4u,%4u) R=%02x G=%02x B=%02x\n",
		       s[i].x, s[i].y, s[i].r, s[i].g, s[i].b);

	check(abs((int)s[0].r - 128) <= 28 && abs((int)s[0].g - 64) <= 28 &&
	      abs((int)s[0].b - 64) <= 28,
	      "centre carries the interpolated (0.5, 0.25, 0.25) Gouraud value");
	check(s[1].r > s[1].g && s[1].r > s[1].b, "the apex is red");
	check(s[2].g > s[2].r && s[2].g > s[2].b,
	      "the bottom-left corner is green");
	check(s[3].b > s[3].r && s[3].b > s[3].g,
	      "the bottom-right corner is blue");

	/* The second draw must not have erased the first, and vice versa. */
	check(s[4].r > 0xc0 && s[4].g > 0xc0 && s[4].b < 0x30,
	      "the second triangle in the same frame is yellow");

	for (i = 5; i < n; i++) {
		if (s[i].r != CLEAR8(CLEAR_R) ||
		    s[i].g != CLEAR8(CLEAR_G) ||
		    s[i].b != CLEAR8(CLEAR_B))
			clear_ok = 0;
	}
	check(clear_ok, "outside both triangles is glClear's own colour");
	/* This is the first DRAW, so its x>1024 corner gates the kernel's
	 * first-use live-clip restore. */
	check(s[3].b > 0x80, "the wide triangle reaches past x=1024");
	if (!clear_ok)
		printf("        expected R=%02x G=%02x B=%02x; a black background "
		       "means the kernel is still adding its per-DRAW clear "
		       "(reload with pbuffer_clear=0)\n",
		       CLEAR8(CLEAR_R), CLEAR8(CLEAR_G), CLEAR8(CLEAR_B));
}

/* ---- the GL frame -------------------------------------------------------- */

/* Interleaved position + unsigned-byte colour, the same triangle
 * wildcat-triangle-probe draws so the two clients must agree. */
struct vertex {
	float x, y, z;
	uint8_t r, g, b, a;
};

static const struct vertex vertices[] = {
	{  0.0f,  0.8f, 0.0f, 255,   0,   0, 255 },	/* red apex     */
	{ -0.8f, -0.8f, 0.0f,   0, 255,   0, 255 },	/* green bottom-left */
	{  0.8f, -0.8f, 0.0f,   0,   0, 255, 255 },	/* blue bottom-right */
};
static const GLushort indices[] = { 0, 1, 2 };

/*
 * A second, solid-yellow triangle in the top-left corner, which the first one
 * does not reach: at y = 0.7 the big triangle spans only x in [-0.05, 0.05].
 * Its whole point is that BOTH triangles have to survive the frame.
 */
static const struct vertex vertices2[] = {
	{ -0.900f, 0.450f, 0.0f, 255, 255, 0, 255 },
	{ -0.350f, 0.450f, 0.0f, 255, 255, 0, 255 },
	{ -0.625f, 0.900f, 0.0f, 255, 255, 0, 255 },
};

/* Distinct second-cycle colours make a stale-buffer false positive obvious. */
static const struct vertex vertices_alt[] = {
	{  0.0f,  0.8f, 0.0f,   0, 255, 255, 255 },
	{ -0.8f, -0.8f, 0.0f,   0, 255, 255, 255 },
	{  0.8f, -0.8f, 0.0f,   0, 255, 255, 255 },
};
static const struct vertex vertices2_alt[] = {
	{ -0.900f, 0.450f, 0.0f, 255,   0, 255, 255 },
	{ -0.350f, 0.450f, 0.0f, 255,   0, 255, 255 },
	{ -0.625f, 0.900f, 0.0f, 255,   0, 255, 255 },
};

static void draw_one(const struct vertex *v)
{
	glVertexPointer(3, GL_FLOAT, sizeof(*v), &v[0].x);
	glColorPointer(4, GL_UNSIGNED_BYTE, sizeof(*v), &v[0].r);
	glDrawElements(GL_TRIANGLES, 3, GL_UNSIGNED_SHORT, indices);
}

static void draw_frame(unsigned variant)
{
	glViewport(0, 0, FBO_W, FBO_H);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();

	glDisable(GL_DEPTH_TEST);
	glDisable(GL_CULL_FACE);
	glShadeModel(GL_SMOOTH);

	glClearColor(CLEAR_R, CLEAR_G, CLEAR_B, 1.0f);
	/* GLNATIVE_NO_CLEAR isolates the clear from the draw: whatever was on the
	 * screen before stays as the background. */
	if (!getenv("GLNATIVE_NO_CLEAR"))
		glClear(GL_COLOR_BUFFER_BIT);

	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_COLOR_ARRAY);
	/*
	 * Keep the wide triangle first: its right corner is beyond x=1024, so it
	 * gates the kernel's virgin-state clip restore.  The second draw then
	 * proves that a frame is no longer erased between GL draw calls.
	 */
	draw_one(variant ? vertices_alt : vertices);
	draw_one(variant ? vertices2_alt : vertices2);
	glDisableClientState(GL_COLOR_ARRAY);
	glDisableClientState(GL_VERTEX_ARRAY);

	glFinish();
}

static int submit_swap(void)
{
	struct drm_wildcat_submit submit = {
		.size = sizeof(submit),
		.op = DRM_WILDCAT_SUBMIT_SWAP,
	};
	struct drm_wildcat_wait wait = {
		.size = sizeof(wait),
		.flags = DRM_WILDCAT_WAIT_RENDER,
		.timeout_ns = 1000000000ull,
	};

	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &submit)) {
		perror("DRM_WILDCAT_SUBMIT_SWAP");
		return 0;
	}
	printf("  SWAP sequence=%llu\n",
	       (unsigned long long)submit.out_sequence);
	wait.sequence = submit.out_sequence;
	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_WAIT, &wait)) {
		perror("DRM_WILDCAT_WAIT_RENDER after SWAP");
		return 0;
	}
	return 1;
}

static void run_double_swap(void)
{
	unsigned cycle;
	const char *hold_text = getenv("GLNATIVE_SWAP_HOLD");
	unsigned hold = hold_text ? strtoul(hold_text, NULL, 0) : 0;
	int with_clear = !getenv("GLNATIVE_NO_CLEAR");

	for (cycle = 0; cycle < 2; cycle++) {
		unsigned image = cycle ? 0 : 1;

		printf("\n== double-buffer cycle %u: DRAW -> SWAP ==\n",
		       cycle + 1);
		db_probe_begin();
		draw_frame(cycle);
		db_probe_end();
		check(glGetError() == GL_NO_ERROR,
		      "the GL frame raised no error");
		if (!cycle)
			check(db_changed[0] == 0 &&
			      db_changed[1] >= (with_clear ?
					       DB_PROBE_SAMPLES : 5),
			      "cycle 1 renders only into hidden IMAGE1");
		else
			check(db_changed[0] >= (with_clear ?
					       DB_PROBE_SAMPLES : 5) &&
			      db_changed[1] == 0,
			      "cycle 2 renders only into hidden IMAGE0");
		if (with_clear)
			check_image_background(image, CLEAR8(CLEAR_R),
					       CLEAR8(CLEAR_G),
					       CLEAR8(CLEAR_B));
		check(submit_swap(), "SWAP and its render fence complete");
		if (cycle == 1 && getenv("GLNATIVE_SWAP_PAUSE")) {
			printf("  displayed IMAGE0 paused; press Enter to release CRTC\n");
			fflush(stdout);
			(void)getchar();
		}
		if (hold) {
			struct timespec remaining = {
				.tv_sec = hold,
			};

			printf("  holding displayed IMAGE%u for %u second(s)\n",
			       cycle ? 0 : 1, hold);
			fflush(stdout);
			while (nanosleep(&remaining, &remaining) && errno == EINTR)
				;
		}
	}
}

static void run_double_clear(void)
{
	static const uint8_t color[2][3] = {
		{ 0x12, 0x34, 0x56 },
		{ 0x9a, 0xbc, 0xde },
	};
	unsigned cycle;

	for (cycle = 0; cycle < 2; cycle++) {
		unsigned image = cycle ? 0 : 1;

		printf("\n== double-buffer clear cycle %u: CLEAR -> SWAP ==\n",
		       cycle + 1);
		db_probe_begin();
		glClearColor(color[cycle][0] / 255.0f,
			     color[cycle][1] / 255.0f,
			     color[cycle][2] / 255.0f, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT);
		glFinish();
		db_probe_end();
		check(glGetError() == GL_NO_ERROR,
		      "the GL clear raised no error");
		if (!cycle)
			check(db_changed[0] == 0 &&
			      db_changed[1] == DB_PROBE_SAMPLES,
			      "cold clear changes only hidden IMAGE1");
		else
			check(db_changed[0] == DB_PROBE_SAMPLES &&
			      db_changed[1] == 0,
			      "second clear changes only hidden IMAGE0");
		check_image_color(image, color[cycle][0],
				  color[cycle][1], color[cycle][2]);
		check(submit_swap(), "SWAP and its render fence complete");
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
	const char *path = argc > 1 ? argv[1] : "/dev/dri/card0";
	struct gbm_device *gbm;
	EGLDisplay display;
	EGLConfig config;
	EGLContext context;
	EGLint major, minor, count;
	GLenum gl_error;

	fd = open(path, O_RDWR | O_CLOEXEC);
	if (fd < 0) { perror(path); return 1; }
	/* First opener of the primary node; assert it anyway. */
	if (drmSetMaster(fd) && errno != EINVAL && errno != EACCES)
		perror("drmSetMaster");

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
	/* Surfaceless: everything is drawn into the FBO below. */
	if (!eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, context))
		return egl_fail("eglMakeCurrent(surfaceless)");

	printf("egl=%d.%d vendor=%s\n", major, minor,
	       eglQueryString(display, EGL_VENDOR));
	printf("gl_vendor=%s\n", glGetString(GL_VENDOR));
	printf("gl_renderer=%s\n", glGetString(GL_RENDERER));
	printf("gl_version=%s\n", glGetString(GL_VERSION));

	if (!resolve_fbo_entry_points()) {
		fprintf(stderr, "no framebuffer-object entry points\n");
		return 1;
	}
	if (!make_fbo())
		return 1;

	printf("\n== real GL: glDrawElements(GL_TRIANGLES, GL_UNSIGNED_SHORT) ==\n");
	if (getenv("GLNATIVE_DOUBLE_CLEAR")) {
		run_double_clear();
		goto verdict;
	}
	if (getenv("GLNATIVE_DOUBLE_SWAP")) {
		run_double_swap();
		goto verdict;
	}
	if (getenv("GLNATIVE_DB_TARGET"))
		db_probe_begin();
	draw_frame(0);
	if (getenv("GLNATIVE_DB_TARGET"))
		db_probe_end();
	gl_error = glGetError();
	printf("  gl_error=0x%x\n", gl_error);
	check(gl_error == GL_NO_ERROR, "the GL frame raised no error");

	check_scanout();
verdict:
	printf("== %s: %d failure(s) ==\n", failures ? "FAIL" : "PASS",
	       failures);

	eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglDestroyContext(display, context);
	eglTerminate(display);
	gbm_device_destroy(gbm);
	undo_modeset();
	close(fd);
	return failures ? 1 : 0;
}
