// SPDX-License-Identifier: MIT
/*
 * Real EGL/GBM window-surface double-buffer gate for the native Wildcat path.
 *
 * The process owns DRM master, establishes the 1280x1024 scanout, creates an
 * exact-XR24 GBM window surface with a depth buffer, and renders two distinct
 * GL frames.  The optional `blend` mode replaces the established depth gate
 * with alpha-test enable/disable and GL_SRC_ALPHA/GL_ONE additive blending.
 * eglSwapBuffers must reach Mesa's
 * PIPE_FLUSH_END_OF_FRAME hook; no direct Wildcat CLEAR, DRAW, FINISH or SWAP
 * ioctl is issued here.  BAR0 snapshots prove which physical IMAGE buffer each
 * frame changed: a far blue challenger must leave the red triangle intact,
 * then a near green challenger must replace it.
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

#include "../wildcat_bar_guard.h"

#define W 1280
#define H 1024
#define SAMPLE_COUNT 8

struct sample {
	unsigned x, y;
	uint8_t r, g, b;
};

static const unsigned sample_xy[SAMPLE_COUNT][2] = {
	{ W / 2, H / 2 },
	{ W / 2, H * 3 / 20 },
	{ W * 5 / 32, H * 7 / 8 },
	{ W * 27 / 32, H * 7 / 8 },
	{ 20, 16 },
	{ W - 8, 16 },
	{ 20, H - 8 },
	{ W - 8, H - 8 },
};

static const uint8_t clear_rgb[2][3] = {
	{ 0x21, 0x43, 0x65 },
	{ 0x87, 0xa9, 0xcb },
};

static const uint8_t centre_rgb[2][3] = {
	{ 0xff, 0x00, 0x00 },
	{ 0x00, 0xff, 0x00 },
};

static int fd;
static uint32_t fb_id, fb_handle;
static int failures;
static int blend_mode;

static void check(int condition, const char *what)
{
	printf("  [%s] %s\n", condition ? "PASS" : "FAIL", what);
	if (!condition)
		failures++;
}

static int egl_fail(const char *what)
{
	fprintf(stderr, "%s failed: EGL error 0x%x\n", what, eglGetError());
	return 1;
}

static int do_modeset(void)
{
	struct drm_mode_create_dumb creq = { 0 };
	drmModeRes *res = drmModeGetResources(fd);
	drmModeConnector *conn = NULL;
	drmModeModeInfo mode;
	int i, index = -1, ret = 1;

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

static unsigned next_pow2(unsigned value)
{
	unsigned result = 1;

	while (result < value)
		result <<= 1;
	return result;
}

static int read_samples(unsigned image, struct sample *samples)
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
	if (bar_fd < 0) {
		perror(path);
		return 0;
	}
	bar = mmap(NULL, map_size, PROT_READ, MAP_SHARED, bar_fd, 0);
	close(bar_fd);
	if (bar == MAP_FAILED) {
		perror("mmap resource0");
		return 0;
	}
	for (i = 0; i < SAMPLE_COUNT; i++) {
		size_t offset = image * image_size +
			((size_t)samples[i].y * stride + samples[i].x) * 4;

		samples[i].r = bar[offset];
		samples[i].g = bar[offset + 1];
		samples[i].b = bar[offset + 2];
	}
	munmap((void *)bar, map_size);
	return 1;
}

static int snapshot(struct sample samples[2][SAMPLE_COUNT])
{
	unsigned image, i;

	for (image = 0; image < 2; image++) {
		for (i = 0; i < SAMPLE_COUNT; i++) {
			samples[image][i].x = sample_xy[i][0];
			samples[image][i].y = sample_xy[i][1];
		}
		if (!read_samples(image, samples[image]))
			return 0;
	}
	return 1;
}

static void check_frame(unsigned cycle,
			const struct sample before[2][SAMPLE_COUNT])
{
	static int prev_drawn = -1;
	struct sample after[2][SAMPLE_COUNT];
	unsigned changed[2] = { 0, 0 };
	unsigned image, i, target;
	int drawn;
	int background_ok = 1;
	int triangle_ok = 1;

	memcpy(after, before, sizeof(after));
	for (image = 0; image < 2; image++) {
		if (!read_samples(image, after[image])) {
			failures++;
			return;
		}
		for (i = 0; i < SAMPLE_COUNT; i++) {
			const struct sample *a = &before[image][i];
			const struct sample *b = &after[image][i];

			if (a->r == b->r && a->g == b->g && a->b == b->b)
				continue;
			changed[image]++;
			printf("  IMAGE%u (%4u,%4u) %02x%02x%02x -> "
			       "%02x%02x%02x\n",
			       image, b->x, b->y, a->r, a->g, a->b,
			       b->r, b->g, b->b);
		}
	}
	printf("  EGL_SWAP_DIFF: IMAGE0 %u/%u changed, "
	       "IMAGE1 %u/%u changed\n",
	       changed[0], SAMPLE_COUNT, changed[1], SAMPLE_COUNT);
	/*
	 * Which plane a given frame lands in is NOT a fixed phase, so do not
	 * assert one.  The driver cannot know a client is double-buffered until it
	 * sees the first eglSwapBuffers -- a scanout-sized client that renders and
	 * reads back without ever swapping (every glnative* probe) must stay
	 * single-buffered or it would render into the hidden plane and show
	 * nothing.  So double buffering is requested at the first END_OF_FRAME,
	 * and frame 1 has already been drawn into the then-current plane by then.
	 * Asserting "frame 1 lands in IMAGE1" encodes WHEN the driver learns that,
	 * not whether double buffering works.
	 *
	 * The phase-independent invariants are the ones that matter, and they are
	 * strictly stronger: each frame must touch exactly ONE plane, and
	 * consecutive frames must alternate.  Both planes changing, or the same
	 * plane twice, is a real double-buffering failure; either would be caught
	 * here while a fixed phase would not distinguish them.
	 */
	drawn = (changed[0] && !changed[1]) ? 0 :
		(changed[1] && !changed[0]) ? 1 : -1;
	check(drawn >= 0, "eglSwapBuffers changed exactly one IMAGE plane");
	if (drawn < 0) {
		printf("      (no single drawn plane -- content checks skipped)\n");
		return;
	}
	printf("  frame %u was drawn into IMAGE%d\n", cycle + 1, drawn);
	if (prev_drawn >= 0)
		check(drawn != prev_drawn,
		      "consecutive frames alternate IMAGE planes");
	prev_drawn = drawn;
	target = (unsigned)drawn;

	/* The first two samples are inside the triangle. */
	for (i = 0; i < 2; i++) {
		if (blend_mode && cycle) {
			/* Blue base plus half-strength green additive source. */
			if (after[target][i].r > 0x02 ||
			    after[target][i].g < 0x70 ||
			    after[target][i].g > 0x90 ||
			    after[target][i].b < 0xf0)
				triangle_ok = 0;
		} else if (after[target][i].r != centre_rgb[cycle][0] ||
			   after[target][i].g != centre_rgb[cycle][1] ||
			   after[target][i].b != centre_rgb[cycle][2]) {
			triangle_ok = 0;
		}
	}
	if (blend_mode)
		check(triangle_ok, cycle ?
		      "SRC_ALPHA/ONE produced blue plus half-strength green" :
		      "GL_GREATER accepted alpha .75 and rejected alpha .25");
	else
		check(triangle_ok, cycle ?
		      "near GL_LESS challenger replaced red with green" :
		      "far GL_LESS challenger was rejected and red remained");

	/* The remaining samples are outside the triangle. */
	for (i = 2; i < SAMPLE_COUNT; i++)
		if (after[target][i].r != clear_rgb[cycle][0] ||
		    after[target][i].g != clear_rgb[cycle][1] ||
		    after[target][i].b != clear_rgb[cycle][2])
			background_ok = 0;
	check(background_ok,
	      "the swapped image carries the exact GL clear background");
}

static void draw_triangle_color(float r, float g, float b, float a, float z)
{
	glBegin(GL_TRIANGLES);
	glColor4f(r, g, b, a);
	glVertex3f(-0.75f, -0.65f, z);
	glVertex3f(0.75f, -0.65f, z);
	glVertex3f(0.0f, 0.75f, z);
	glEnd();
}

static void draw_frame(unsigned cycle)
{
	const float r = clear_rgb[cycle][0] / 255.0f;
	const float g = clear_rgb[cycle][1] / 255.0f;
	const float b = clear_rgb[cycle][2] / 255.0f;

	glViewport(0, 0, W, H);
	glDisable(GL_CULL_FACE);
	glClearColor(r, g, b, 1.0f);
	glClearDepth(1.0);
	glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

	if (blend_mode) {
		glDisable(GL_DEPTH_TEST);
		glDepthMask(GL_FALSE);
		if (!cycle) {
			glDisable(GL_BLEND);
			glAlphaFunc(GL_GREATER, 0.5f);
			glEnable(GL_ALPHA_TEST);
			draw_triangle_color(1.0f, 0.0f, 0.0f, 0.75f, 0.0f);
			draw_triangle_color(0.0f, 1.0f, 0.0f, 0.25f, 0.0f);
		} else {
			/* Alpha zero proves the prior enabled test was cleared. */
			glDisable(GL_BLEND);
			glAlphaFunc(GL_NEVER, 0.0f);
			glDisable(GL_ALPHA_TEST);
			draw_triangle_color(0.0f, 0.0f, 1.0f, 0.0f, 0.0f);

			/* AVP's primary translucent mode. */
			glAlphaFunc(GL_GREATER, 0.0f);
			glEnable(GL_ALPHA_TEST);
			glBlendFunc(GL_SRC_ALPHA, GL_ONE);
			glEnable(GL_BLEND);
			draw_triangle_color(0.0f, 1.0f, 0.0f, 0.5f, 0.0f);
		}
		return;
	}

	glDisable(GL_ALPHA_TEST);
	glDisable(GL_BLEND);
	glEnable(GL_DEPTH_TEST);
	glDepthMask(GL_TRUE);
	glDepthFunc(GL_ALWAYS);
	glBegin(GL_TRIANGLES);
	glColor3f(1.0f, 0.0f, 0.0f);
	glVertex3f(-0.75f, -0.65f, 0.0f);
	glColor3f(1.0f, 0.0f, 0.0f);
	glVertex3f(0.75f, -0.65f, 0.0f);
	glColor3f(1.0f, 0.0f, 0.0f);
	glVertex3f(0.0f, 0.75f, 0.0f);
	glEnd();

	glDepthFunc(GL_LESS);
	glBegin(GL_TRIANGLES);
	if (cycle)
		glColor3f(0.0f, 1.0f, 0.0f);
	else
		glColor3f(0.0f, 0.0f, 1.0f);
	glVertex3f(-0.75f, -0.65f, cycle ? -0.5f : 0.5f);
	if (cycle)
		glColor3f(0.0f, 1.0f, 0.0f);
	else
		glColor3f(0.0f, 0.0f, 1.0f);
	glVertex3f(0.75f, -0.65f, cycle ? -0.5f : 0.5f);
	if (cycle)
		glColor3f(0.0f, 1.0f, 0.0f);
	else
		glColor3f(0.0f, 0.0f, 1.0f);
	glVertex3f(0.0f, 0.75f, cycle ? -0.5f : 0.5f);
	glEnd();
}

int main(int argc, char **argv)
{
	static const EGLint config_attribs[] = {
		EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
		EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
		EGL_RED_SIZE, 8,
		EGL_GREEN_SIZE, 8,
		EGL_BLUE_SIZE, 8,
		EGL_DEPTH_SIZE, 16,
		EGL_NONE,
	};
	const char *path = argc > 1 ? argv[1] : "/dev/dri/card0";
	struct gbm_device *gbm;
	struct gbm_surface *gbm_surface;
	EGLDisplay display;
	EGLConfig config = NULL;
	EGLConfig *configs;
	EGLContext context;
	EGLSurface surface;
	EGLint major, minor, count, native_visual, render_buffer, depth_size;
	unsigned cycle;
	int trace_only = getenv("WILDCAT_EGL_SWAP_TRACE_ONLY") != NULL;

	blend_mode = argc > 2 && !strcmp(argv[2], "blend");

	fd = open(path, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		perror(path);
		return 1;
	}
	if (drmSetMaster(fd) && errno != EINVAL && errno != EACCES)
		perror("drmSetMaster");
	if (do_modeset())
		return 1;

	gbm = gbm_create_device(fd);
	if (!gbm) {
		fprintf(stderr, "gbm_create_device failed\n");
		return 1;
	}
	display = eglGetPlatformDisplay(EGL_PLATFORM_GBM_KHR, gbm, NULL);
	if (display == EGL_NO_DISPLAY)
		return egl_fail("eglGetPlatformDisplay(GBM)");
	if (!eglInitialize(display, &major, &minor))
		return egl_fail("eglInitialize");
	if (!eglBindAPI(EGL_OPENGL_API))
		return egl_fail("eglBindAPI(OpenGL)");
	if (!eglChooseConfig(display, config_attribs, NULL, 0, &count) ||
	    count < 1) {
		fprintf(stderr, "eglChooseConfig counted %d configs\n", count);
		return 1;
	}
	configs = calloc((size_t)count, sizeof(*configs));
	if (!configs) {
		perror("calloc EGLConfigs");
		return 1;
	}
	if (!eglChooseConfig(display, config_attribs, configs, count, &count)) {
		free(configs);
		return egl_fail("eglChooseConfig");
	}
	for (EGLint i = 0; i < count; i++) {
		if (!eglGetConfigAttrib(display, configs[i],
					EGL_NATIVE_VISUAL_ID, &native_visual)) {
			free(configs);
			return egl_fail(
				"eglGetConfigAttrib(EGL_NATIVE_VISUAL_ID)");
		}
		if ((uint32_t)native_visual == GBM_FORMAT_XRGB8888) {
			config = configs[i];
			break;
		}
	}
	free(configs);
	if (!config) {
		fprintf(stderr, "no XR24 EGLConfig among %d candidates\n", count);
		return 1;
	}

	gbm_surface = gbm_surface_create(gbm, W, H, GBM_FORMAT_XRGB8888,
					 GBM_BO_USE_RENDERING);
	if (!gbm_surface) {
		fprintf(stderr, "gbm_surface_create failed\n");
		return 1;
	}
	surface = eglCreatePlatformWindowSurface(display, config, gbm_surface,
						 NULL);
	if (surface == EGL_NO_SURFACE)
		return egl_fail("eglCreatePlatformWindowSurface");
	context = eglCreateContext(display, config, EGL_NO_CONTEXT, NULL);
	if (context == EGL_NO_CONTEXT)
		return egl_fail("eglCreateContext");
	if (!eglMakeCurrent(display, surface, surface, context))
		return egl_fail("eglMakeCurrent");
	if (!eglQuerySurface(display, surface, EGL_RENDER_BUFFER, &render_buffer))
		return egl_fail("eglQuerySurface(EGL_RENDER_BUFFER)");
	if (!eglGetConfigAttrib(display, config, EGL_DEPTH_SIZE, &depth_size))
		return egl_fail("eglGetConfigAttrib(EGL_DEPTH_SIZE)");

	printf("egl=%d.%d visual=XR24 depth=%d render_buffer=0x%x vendor=%s\n",
	       major, minor, depth_size, render_buffer,
	       eglQueryString(display, EGL_VENDOR));
	printf("gl_vendor=%s\n", glGetString(GL_VENDOR));
	printf("gl_renderer=%s\n", glGetString(GL_RENDERER));
	printf("gl_version=%s\n", glGetString(GL_VERSION));
	printf("mode=%s\n", blend_mode ? "blend-alpha" : "depth");
	check(render_buffer == EGL_BACK_BUFFER,
	      "the EGL window surface is double-buffered");
	check(depth_size >= 16, "the EGL window surface has a depth buffer");
	if (trace_only)
		printf("trace-only: skipping physical IMAGE assertions\n");

	for (cycle = 0; cycle < 2; cycle++) {
		struct sample before[2][SAMPLE_COUNT];

		printf("\n== EGL %s frame %u: clear + draw + "
		       "eglSwapBuffers ==\n",
		       blend_mode ? "blend-alpha" : "depth", cycle + 1);
		if (!trace_only && !snapshot(before)) {
			failures++;
			break;
		}
		draw_frame(cycle);
		/* Bisection knob for the queued-swap bring-up: finishing HERE
		 * means the swap ioctl runs against an already-idle engine, so
		 * a frame that only survives with EGL_PREFINISH=1 is being
		 * damaged by something the swap ioctl does while the frame is
		 * still in flight. */
		if (getenv("EGL_PREFINISH"))
			glFinish();
		if (!eglSwapBuffers(display, surface)) {
			egl_fail("eglSwapBuffers");
			failures++;
			break;
		}
		/*
		 * FENCE before sampling.  This test reads BOTH physical IMAGE
		 * planes through a raw BAR0 mapping -- an out-of-band read no
		 * ordered consumer performs -- and eglSwapBuffers has never
		 * promised completion at return.  The synchronous kernel swap
		 * happened to block until the flip landed, which was this
		 * test's accidental fence; the ABI 1.47 queued swap returns
		 * immediately and exposed the omission (frame 2 sampled
		 * mid-render).  glFinish reaches the kernel's
		 * render-finished boundary, which waits any queued flip out
		 * first, so the snapshots below see the presented frame under
		 * either swap arm.
		 */
		glFinish();
		check(glGetError() == GL_NO_ERROR,
		      "the EGL window frame raised no GL error");
		if (!trace_only)
			check_frame(cycle, before);
	}

	printf("== %s: %d failure(s) ==\n",
	       failures ? "FAIL" : "PASS", failures);
	eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglDestroyContext(display, context);
	eglDestroySurface(display, surface);
	eglTerminate(display);
	gbm_surface_destroy(gbm_surface);
	gbm_device_destroy(gbm);
	undo_modeset();
	close(fd);
	return failures ? 1 : 0;
}
