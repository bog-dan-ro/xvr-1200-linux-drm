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
 * Two things this deliberately does NOT do:
 *
 *  - present.  The kernel renders into the live scanout, so the frame is
 *    already displayed; there is nothing to flip.
 *  - expect glClear's colour to be visible.  Clears still go to softpipe, into
 *    the FBO texture, and the kernel's own per-DRAW opaque-black clear
 *    (pbuffer_clear=1) is what the background comes from.
 *
 * Build and run on the blade:
 *   cc -O2 -o glnativetriangle glnativetriangle.c -ldrm -lgbm -lEGL -lGL \
 *      $(pkg-config --cflags libdrm)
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
#include <unistd.h>

#include <sys/mman.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <gbm.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

/* The geometry the kernel bootstrap oracle covers; see tests/wc3dtest.c.  This
 * is the scanout, which is also the kernel's render target. */
#define W 1280
#define H 1024

/* The GL framebuffer.  Power of two; see the note above. */
#define FBO_W 1024
#define FBO_H 1024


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

/* ---- IMAGE0 verdict, the same view /root/wildcat/fbpix uses -------------- */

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
	size_t size = (size_t)stride * H * 4;
	volatile const uint8_t *bar;
	int bar_fd = open(path, O_RDONLY);
	unsigned i;

	if (bar_fd < 0) { perror(path); return 0; }
	bar = mmap(NULL, size, PROT_READ, MAP_SHARED, bar_fd, 0);
	close(bar_fd);
	if (bar == MAP_FAILED) { perror("mmap resource0"); return 0; }

	for (i = 0; i < n; i++) {
		size_t off = ((size_t)s[i].y * stride + s[i].x) * 4;

		s[i].r = bar[off]; s[i].g = bar[off + 1]; s[i].b = bar[off + 2];
	}
	munmap((void *)bar, size);
	return 1;
}

static void check_scanout(void)
{
	struct sample s[] = {
		{ W / 2, H / 2 },		/* centre, weight (.5,.25,.25) */
		{ W / 2, H * 3 / 20 },		/* below the red apex         */
		{ W * 5 / 32, H * 7 / 8 },	/* green bottom-left          */
		{ W * 27 / 32, H * 7 / 8 },	/* blue bottom-right          */
		{ W / 64, H / 64 },		/* outside                    */
		{ W - 8, H / 64 },		/* outside                    */
		{ W / 2, H - 8 },		/* outside                    */
	};
	const unsigned n = sizeof(s) / sizeof(s[0]);
	unsigned i;

	if (!read_samples(s, n)) { failures++; return; }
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
	check(!s[4].r && !s[4].g && !s[4].b && !s[5].r && !s[5].g && !s[5].b &&
	      !s[6].r && !s[6].g && !s[6].b,
	      "everything outside the triangle is the kernel's own clear");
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

static void draw_frame(void)
{
	glViewport(0, 0, FBO_W, FBO_H);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();

	glDisable(GL_DEPTH_TEST);
	glDisable(GL_CULL_FACE);
	glShadeModel(GL_SMOOTH);

	/* Not visible yet: clears still go to softpipe and the background comes
	 * from the kernel's per-DRAW clear.  Issued anyway because a real
	 * program does, and it must not break the draw that follows. */
	glClearColor(0.04f, 0.06f, 0.10f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);

	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_COLOR_ARRAY);
	glVertexPointer(3, GL_FLOAT, sizeof(struct vertex), &vertices[0].x);
	glColorPointer(4, GL_UNSIGNED_BYTE, sizeof(struct vertex),
		       &vertices[0].r);
	glDrawElements(GL_TRIANGLES, 3, GL_UNSIGNED_SHORT, indices);
	glDisableClientState(GL_COLOR_ARRAY);
	glDisableClientState(GL_VERTEX_ARRAY);

	glFinish();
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
	draw_frame();
	gl_error = glGetError();
	printf("  gl_error=0x%x\n", gl_error);
	check(gl_error == GL_NO_ERROR, "the GL frame raised no error");

	check_scanout();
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
