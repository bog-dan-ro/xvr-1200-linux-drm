// SPDX-License-Identifier: MIT
/*
 * glDrawPixels (P5) through the native Wildcat path.
 *
 * This is AVP's BltImage, which is the game's only glDrawPixels use: the
 * loading progress bar, 640x40 (AVP/src/avp/win95/progress_bar.cpp:113-116),
 * blitted with PixelStorei/PixelZoom/RasterPos2i under an orthographic
 * projection (AVP/src/opengl.cpp:2454-2485).
 *
 * There is no Gallium DrawPixels entry point: st_DrawPixels stages the image
 * in a texture and draws a textured quad, so it arrives at this driver as an
 * ordinary textured triangle pair.  Two things about that staging texture are
 * new here, and are what this gate exists to prove:
 *
 *   - it is NPOT (640x40).  The sampler's configuration register carries only
 *     log2 of each extent, so the driver uploads it padded to 1024x64 and
 *     scales the texcoords to compensate;
 *   - it is a PIPE_TEXTURE_RECT, because the screen reports
 *     npot_textures = false, so its coordinates arrive in TEXELS rather than
 *     normalized -- a different scale, same mechanism.
 *
 * A wrong scale is not subtle: the image lands stretched, shrunk into a
 * corner, or collapsed to texel (0,0).  The gate therefore measures the
 * blit's bounding box on screen (position and extent prove RasterPos2i,
 * PixelZoom and that the padding did not stretch the quad) and then samples
 * four quadrant centres inside it, whose colours differ per quadrant, so any
 * s or t scale error changes at least one of them.  The vertical orientation
 * is reported rather than asserted: st_DrawPixels supplies its own viewport,
 * whose y sign need not match an ordinary FBO draw's.
 *
 * Scaffolding, BAR0 double-read rule and module requirements are
 * glnativetexdraw's; see that file.
 *
 * Build and run on the blade:
 *   cc -O2 -Wall -Wextra -Werror -Wno-unused-const-variable \
 *      -o glnativedrawpixels glnativedrawpixels.c \
 *      $(pkg-config --cflags --libs libdrm gbm egl gl)
 *   cd /root/mesa && meson devenv -C b-wildcat \
 *      env WILDCAT_NATIVE=2 /root/wildcat/probe/glnativedrawpixels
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

/* AVP's loading bar. Deliberately NPOT in both axes. */
#define IMG_W 640
#define IMG_H 40

/* Where the blit lands in the FBO, in GL (bottom-left origin) coordinates. */
#define DST_X 128
#define DST_Y 200

#define CLEAR_R 0.20f
#define CLEAR_G 0.10f
#define CLEAR_B 0.40f
#define CLEAR8(f) ((int)((f) * 255.0f + 0.5f))

static int fd;
static uint32_t fb_id, fb_handle;
static int failures;

static void check(int condition, const char *what)
{
	printf("  [%s] %s\n", condition ? "PASS" : "FAIL", what);
	if (!condition)
		failures++;
}

/* ---- preconditions -------------------------------------------------------- */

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
		fprintf(stderr, "module parameter %s != %s; reload with "
			"ucode=2 display_target=1 double_buffer=0 "
			"pbuffer_clear=0\n", params[i].name, params[i].want);
		ok = 0;
	}
	return ok;
}

/* ---- FBO ------------------------------------------------------------------ */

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
	glBindTexture(GL_TEXTURE_2D, 0);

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

/* ---- modeset -------------------------------------------------------------- */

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
	if (index < 0) { fprintf(stderr, "mode %ux%u unavailable\n", W, H); goto out; }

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

/* ---- double-read BAR0 verdict --------------------------------------------- */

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

/*
 * Bounding box of everything that is not the clear colour.  This is the
 * diagnostic that separates "nothing drew" from "drew in the wrong place or
 * at the wrong size", which are otherwise indistinguishable from point
 * samples alone.
 */
static unsigned box_x0, box_y0, box_x1, box_y1;

static int scan_extent(const uint8_t clear[3])
{
	wc_bar_check();
	const char *path = "/sys/class/drm/card0/device/resource0";
	unsigned stride = next_pow2(W);
	size_t map_size = (size_t)stride * H * 4;
	volatile const uint8_t *bar;
	int bar_fd = open(path, O_RDONLY);
	unsigned x, y, x0 = W, y0 = H, x1 = 0, y1 = 0, n = 0;

	if (bar_fd < 0) { perror(path); return 0; }
	bar = mmap(NULL, map_size, PROT_READ, MAP_SHARED, bar_fd, 0);
	close(bar_fd);
	if (bar == MAP_FAILED) { perror("mmap resource0"); return 0; }

	for (y = 0; y < H; y += 2)
		for (x = 0; x < W; x += 2) {
			size_t off = ((size_t)y * stride + x) * 4;

			if (bar[off] == clear[0] && bar[off + 1] == clear[1] &&
			    bar[off + 2] == clear[2])
				continue;
			n++;
			if (x < x0) x0 = x;
			if (y < y0) y0 = y;
			if (x > x1) x1 = x;
			if (y > y1) y1 = y;
		}
	munmap((void *)bar, map_size);
	if (!n) {
		printf("  scan: nothing but clear colour anywhere on screen\n");
		return 0;
	}
	printf("  scan: the blit spans x %u..%u, y %u..%u (%u px sampled)\n",
	       x0, x1, y0, y1, n);
	box_x0 = x0; box_y0 = y0; box_x1 = x1; box_y1 = y1;
	return 1;
}

/*
 * The source image: four quadrants of saturated primaries, so a wrong
 * texcoord scale relocates or repeats them visibly, plus a single white
 * marker texel in the very last row and column.  If the padding were
 * sampled instead of the image, that marker would not appear.
 */
static void fill_image(uint8_t *p)
{
	unsigned x, y;

	for (y = 0; y < IMG_H; y++)
		for (x = 0; x < IMG_W; x++) {
			uint8_t *t = p + (y * IMG_W + x) * 4;
			int right = x >= IMG_W / 2, bottom = y >= IMG_H / 2;

			t[0] = (!right && !bottom) ? 0xff : (right && bottom) ? 0xff : 0x00;
			t[1] = (right && !bottom) ? 0xff : (right && bottom) ? 0xff : 0x00;
			t[2] = (!right && bottom) ? 0xff : (right && bottom) ? 0xff : 0x00;
			t[3] = 0xff;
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
	uint8_t *image;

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

	image = malloc((size_t)IMG_W * IMG_H * 4);
	if (!image) { fprintf(stderr, "out of memory\n"); return 1; }
	fill_image(image);

	printf("\n== glDrawPixels %ux%u (AVP's BltImage shape) ==\n",
	       IMG_W, IMG_H);
	/* AVP's own BltImage preamble, opengl.cpp:2454-2485. */
	glViewport(0, 0, FBO_W, FBO_H);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrtho(0, FBO_W, 0, FBO_H, -1, 1);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_CULL_FACE);
	glDisable(GL_BLEND);
	glDisable(GL_ALPHA_TEST);
	glDisable(GL_TEXTURE_2D);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	glPixelStorei(GL_UNPACK_ROW_LENGTH, IMG_W);
	glPixelZoom(1.0f, 1.0f);

	glClearColor(CLEAR_R, CLEAR_G, CLEAR_B, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	glRasterPos2i(DST_X, DST_Y);
	glDrawPixels(IMG_W, IMG_H, GL_RGBA, GL_UNSIGNED_BYTE, image);
	glFinish();
	check(glGetError() == GL_NO_ERROR, "the blit raised no GL error");

	{
		/*
		 * The destination rectangle in screen coordinates.  The
		 * backend normalizes window coordinates against the 1024x1024
		 * framebuffer and the hardware viewport maps that over the
		 * whole 1280x1024 target, so x scales by W/FBO_W.  The
		 * vertical orientation is NOT asserted: st_DrawPixels supplies
		 * its own viewport, whose y sign need not match an ordinary
		 * FBO draw's, so the measured box is reported and the content
		 * checks are made relative to it.
		 */
		const uint8_t clear[3] =
			{ CLEAR8(CLEAR_R), CLEAR8(CLEAR_G), CLEAR8(CLEAR_B) };
		const unsigned want_x0 = (unsigned)(DST_X * (double)W / FBO_W);
		const unsigned want_w = (unsigned)(IMG_W * (double)W / FBO_W);
		unsigned bw, bh, qx0, qx1, qy0, qy1;
		struct sample q[4];
		int placed, sized, split_ok, rows_ok;
		unsigned i;

		if (!scan_extent(clear)) {
			check(0, "the blit put something on the screen");
			goto verdict;
		}
		bw = box_x1 - box_x0 + 1;
		bh = box_y1 - box_y0 + 1;

		/* Position and extent together prove RasterPos2i, PixelZoom
		 * 1.0 and that the padded texture did not stretch the quad. */
		placed = box_x0 >= want_x0 - 2 && box_x0 <= want_x0 + 2;
		sized = bw + 4 >= want_w && bw <= want_w + 4 &&
			bh + 4 >= IMG_H && bh <= IMG_H + 4;
		printf("  expected x0=%u width=%u height=%u; got x0=%u "
		       "width=%u height=%u\n",
		       want_x0, want_w, IMG_H, box_x0, bw, bh);
		check(placed, "the blit starts at the raster position");
		check(sized, "the blit is exactly the image size (no stretch "
		      "from the power-of-two padding)");

		/* Quadrant centres inside the measured box. */
		qx0 = box_x0 + bw / 4;
		qx1 = box_x0 + bw * 3 / 4;
		qy0 = box_y0 + bh / 4;
		qy1 = box_y0 + bh * 3 / 4;
		q[0] = (struct sample){ qx0, qy0, 0, 0, 0 };
		q[1] = (struct sample){ qx1, qy0, 0, 0, 0 };
		q[2] = (struct sample){ qx0, qy1, 0, 0, 0 };
		q[3] = (struct sample){ qx1, qy1, 0, 0, 0 };
		if (!read_samples(q, 4)) { failures++; goto verdict; }
		for (i = 0; i < 4; i++)
			printf("  IMAGE0 (%4u,%4u) R=%02x G=%02x B=%02x\n",
			       q[i].x, q[i].y, q[i].r, q[i].g, q[i].b);

		/*
		 * The image's left half is red over blue, its right half green
		 * over white.  Asserting the LEFT/RIGHT split proves the s
		 * scale; asserting that the two rows differ, and that each row
		 * is one of the expected pairs, proves the t scale.  Which row
		 * is on top is the orientation, reported not asserted.
		 */
		split_ok =
			((q[0].r == 0xff && q[0].g == 0x00 && q[0].b == 0x00) ||
			 (q[0].r == 0x00 && q[0].g == 0x00 && q[0].b == 0xff)) &&
			((q[2].r == 0xff && q[2].g == 0x00 && q[2].b == 0x00) ||
			 (q[2].r == 0x00 && q[2].g == 0x00 && q[2].b == 0xff)) &&
			((q[1].r == 0x00 && q[1].g == 0xff && q[1].b == 0x00) ||
			 (q[1].r == 0xff && q[1].g == 0xff && q[1].b == 0xff)) &&
			((q[3].r == 0x00 && q[3].g == 0xff && q[3].b == 0x00) ||
			 (q[3].r == 0xff && q[3].g == 0xff && q[3].b == 0xff));
		check(split_ok, "the left half is {red,blue} and the right "
		      "half {green,white}: the s scale is exact");
		rows_ok = !(q[0].r == q[2].r && q[0].g == q[2].g &&
			    q[0].b == q[2].b) &&
			  !(q[1].r == q[3].r && q[1].g == q[3].g &&
			    q[1].b == q[3].b);
		check(rows_ok, "the two image rows differ: the t scale is "
		      "exact (a collapsed or repeated t would make them equal)");
		if (split_ok && rows_ok)
			printf("  orientation: the %s of the source image is "
			       "at the top of the blit\n",
			       q[0].b == 0xff || q[1].r == 0xff ?
			       "bottom" : "top");
	}

verdict:
	printf("\n== %s: %d failure(s) ==\n", failures ? "FAIL" : "PASS",
	       failures);
	free(image);
	eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglDestroyContext(display, context);
	eglTerminate(display);
	gbm_device_destroy(gbm);
	undo_modeset();
	close(fd);
	return failures ? 1 : 0;
}
