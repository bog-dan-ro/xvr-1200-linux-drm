// SPDX-License-Identifier: MIT
/*
 * glReadPixels (P5) through the native Wildcat path.
 *
 * st takes the direct fallback on this driver, so glReadPixels simply maps
 * the renderbuffer's own resource -- which the hardware never writes, because
 * the backend replaces softpipe's rasterize stage.  Without the readback it
 * therefore returns the clear colour for a hardware-rendered frame.  This
 * gate proves the readback: draw, glReadPixels, and require the result to
 * carry the triangle AND to match the BAR0 aperture pixel for pixel.
 *
 * The framebuffer must BE the scanout for the readback to be exact -- the
 * kernel binds the whole scanout as the target and the backend renders GL's
 * NDC across all of it, so a smaller framebuffer is drawn scaled and cannot
 * be recovered.  A 1280x1024 colour attachment is therefore a RENDERBUFFER,
 * not a texture: the screen reports npot_textures = false, so glTexImage2D
 * would reject a 1280-wide texture, while renderbuffers are unaffected.
 * That also means this probe needs WILDCAT_NATIVE=1, not 2.
 *
 * Build and run on the blade:
 *   cc -O2 -Wall -Wextra -Werror -o glnativereadpixels glnativereadpixels.c \
 *      $(pkg-config --cflags --libs libdrm gbm egl gl)
 *   cd /root/mesa && meson devenv -C b-wildcat \
 *      env WILDCAT_NATIVE=1 /root/wildcat/probe/glnativereadpixels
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

static int param_is(const char *name, const char *want)
{
	char path[128], buf[32];
	FILE *f;

	snprintf(path, sizeof(path), "/sys/module/wildcat_kms/parameters/%s",
		 name);
	f = fopen(path, "r");
	if (!f)
		return 0;
	if (!fgets(buf, sizeof(buf), f)) { fclose(f); return 0; }
	fclose(f);
	buf[strcspn(buf, "\n")] = 0;
	if (!strcmp(buf, "Y")) strcpy(buf, "1");
	else if (!strcmp(buf, "N")) strcpy(buf, "0");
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
	if (!(info.features & DRM_WILDCAT_FEATURE_READBACK)) {
		fprintf(stderr, "kernel does not advertise READBACK\n");
		ok = 0;
	}
	for (i = 0; i < sizeof(params) / sizeof(params[0]); i++) {
		if (param_is(params[i].name, params[i].want))
			continue;
		fprintf(stderr, "module parameter %s != %s\n",
			params[i].name, params[i].want);
		ok = 0;
	}
	return ok;
}

/* ---- FBO with a renderbuffer colour attachment ---------------------------- */

static void (*p_gen_framebuffers)(GLsizei, GLuint *);
static void (*p_bind_framebuffer)(GLenum, GLuint);
static GLenum (*p_check_framebuffer_status)(GLenum);
static void (*p_gen_renderbuffers)(GLsizei, GLuint *);
static void (*p_bind_renderbuffer)(GLenum, GLuint);
static void (*p_renderbuffer_storage)(GLenum, GLenum, GLsizei, GLsizei);
static void (*p_framebuffer_renderbuffer)(GLenum, GLenum, GLenum, GLuint);

#define GL_FRAMEBUFFER_TARGET 0x8D40
#define GL_COLOR_ATTACHMENT_0 0x8CE0
#define GL_FRAMEBUFFER_IS_COMPLETE 0x8CD5
#define GL_RENDERBUFFER_TARGET 0x8D41
#define GL_RGBA8_INTERNAL 0x8058

static void *resolve(const char *core, const char *ext)
{
	void *fn = (void *)eglGetProcAddress(core);

	return fn ? fn : (void *)eglGetProcAddress(ext);
}

static int resolve_entry_points(void)
{
	p_gen_framebuffers = resolve("glGenFramebuffers", "glGenFramebuffersEXT");
	p_bind_framebuffer = resolve("glBindFramebuffer", "glBindFramebufferEXT");
	p_check_framebuffer_status = resolve("glCheckFramebufferStatus",
					     "glCheckFramebufferStatusEXT");
	p_gen_renderbuffers = resolve("glGenRenderbuffers",
				      "glGenRenderbuffersEXT");
	p_bind_renderbuffer = resolve("glBindRenderbuffer",
				      "glBindRenderbufferEXT");
	p_renderbuffer_storage = resolve("glRenderbufferStorage",
					 "glRenderbufferStorageEXT");
	p_framebuffer_renderbuffer = resolve("glFramebufferRenderbuffer",
					     "glFramebufferRenderbufferEXT");
	return p_gen_framebuffers && p_bind_framebuffer &&
	       p_check_framebuffer_status && p_gen_renderbuffers &&
	       p_bind_renderbuffer && p_renderbuffer_storage &&
	       p_framebuffer_renderbuffer;
}

static int make_fbo(void)
{
	GLuint framebuffer = 0, colour = 0;
	GLenum status;

	p_gen_renderbuffers(1, &colour);
	p_bind_renderbuffer(GL_RENDERBUFFER_TARGET, colour);
	p_renderbuffer_storage(GL_RENDERBUFFER_TARGET, GL_RGBA8_INTERNAL, W, H);
	p_gen_framebuffers(1, &framebuffer);
	p_bind_framebuffer(GL_FRAMEBUFFER_TARGET, framebuffer);
	p_framebuffer_renderbuffer(GL_FRAMEBUFFER_TARGET, GL_COLOR_ATTACHMENT_0,
				   GL_RENDERBUFFER_TARGET, colour);
	status = p_check_framebuffer_status(GL_FRAMEBUFFER_TARGET);
	printf("fbo=%ux%u (renderbuffer) status=0x%x\n", W, H, status);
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

/* The whole scanout out of BAR0, as R,G,B bytes per pixel. */
static uint8_t *read_aperture(void)
{
	wc_bar_check();
	const char *path = "/sys/class/drm/card0/device/resource0";
	unsigned stride = 2048;		/* next power of two of 1280 */
	size_t map_size = (size_t)stride * H * 4;
	volatile const uint8_t *bar;
	uint8_t *out;
	int bar_fd = open(path, O_RDONLY);
	unsigned x, y;

	if (bar_fd < 0) { perror(path); return NULL; }
	bar = mmap(NULL, map_size, PROT_READ, MAP_SHARED, bar_fd, 0);
	close(bar_fd);
	if (bar == MAP_FAILED) { perror("mmap resource0"); return NULL; }
	out = malloc((size_t)W * H * 3);
	if (out)
		for (y = 0; y < H; y++)
			for (x = 0; x < W; x++) {
				size_t s = ((size_t)y * stride + x) * 4;
				uint8_t *d = out + ((size_t)y * W + x) * 3;

				d[0] = bar[s]; d[1] = bar[s + 1]; d[2] = bar[s + 2];
			}
	munmap((void *)bar, map_size);
	return out;
}

struct vertex { float x, y, z; uint8_t r, g, b, a; };

int main(int argc, char **argv)
{
	static const EGLint config_attribs[] = {
		EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
		EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
		EGL_ALPHA_SIZE, 0, EGL_NONE,
	};
	static const struct vertex v[3] = {
		{  0.0f,  0.8f, 0.0f, 255,   0,   0, 255 },
		{ -0.8f, -0.8f, 0.0f,   0, 255,   0, 255 },
		{  0.8f, -0.8f, 0.0f,   0,   0, 255, 255 },
	};
	static const GLushort idx[3] = { 0, 1, 2 };
	const char *path = argc > 1 ? argv[1] : "/dev/dri/card0";
	struct gbm_device *gbm;
	EGLDisplay display;
	EGLConfig config;
	EGLContext context;
	EGLint major, minor, count;
	uint8_t *gl, *ap;
	unsigned clear_count = 0, upright = 0, flipped = 0, i;

	fd = open(path, O_RDWR | O_CLOEXEC);
	if (fd < 0) { perror(path); return 1; }
	if (drmSetMaster(fd) && errno != EINVAL && errno != EACCES)
		perror("drmSetMaster");
	if (!require_configuration() || do_modeset())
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
	printf("gl_renderer=%s\n", glGetString(GL_RENDERER));
	if (!resolve_entry_points()) {
		fprintf(stderr, "no framebuffer/renderbuffer entry points\n");
		return 1;
	}
	if (!make_fbo())
		return 1;

	printf("\n== draw, then glReadPixels ==\n");
	glViewport(0, 0, W, H);
	glMatrixMode(GL_PROJECTION); glLoadIdentity();
	glMatrixMode(GL_MODELVIEW); glLoadIdentity();
	glDisable(GL_DEPTH_TEST); glDisable(GL_CULL_FACE); glDisable(GL_BLEND);
	glClearColor(CLEAR_R, CLEAR_G, CLEAR_B, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_COLOR_ARRAY);
	glVertexPointer(3, GL_FLOAT, sizeof(v[0]), &v[0].x);
	glColorPointer(4, GL_UNSIGNED_BYTE, sizeof(v[0]), &v[0].r);
	glDrawElements(GL_TRIANGLES, 3, GL_UNSIGNED_SHORT, idx);
	glDisableClientState(GL_COLOR_ARRAY);
	glDisableClientState(GL_VERTEX_ARRAY);
	glFinish();
	check(glGetError() == GL_NO_ERROR, "the frame raised no GL error");

	gl = malloc((size_t)W * H * 3);
	if (!gl) { fprintf(stderr, "out of memory\n"); return 1; }
	glPixelStorei(GL_PACK_ALIGNMENT, 1);
	glReadPixels(0, 0, W, H, GL_RGB, GL_UNSIGNED_BYTE, gl);
	check(glGetError() == GL_NO_ERROR, "glReadPixels raised no GL error");

	for (i = 0; i < (unsigned)W * H; i++)
		if (gl[i * 3] == CLEAR8(CLEAR_R) &&
		    gl[i * 3 + 1] == CLEAR8(CLEAR_G) &&
		    gl[i * 3 + 2] == CLEAR8(CLEAR_B))
			clear_count++;
	printf("  %u/%u pixels read back are the clear colour\n",
	       clear_count, W * H);
	check(clear_count < (unsigned)W * H,
	      "glReadPixels returns more than the clear colour (the rendered "
	      "triangle is there)");

	ap = read_aperture();
	if (!ap) { failures++; goto verdict; }
	/* GL row 0 is the bottom of the image; the scanout's is the top.
	 * Count both mappings and report which one holds. */
	for (i = 0; i < (unsigned)W * H; i++) {
		unsigned x = i % W, y = i / W;
		const uint8_t *g = gl + (size_t)i * 3;
		const uint8_t *a_up = ap + ((size_t)y * W + x) * 3;
		const uint8_t *a_fl = ap + ((size_t)(H - 1 - y) * W + x) * 3;

		if (!memcmp(g, a_up, 3)) upright++;
		if (!memcmp(g, a_fl, 3)) flipped++;
	}
	printf("  matches against BAR0: %u/%u same-row, %u/%u y-flipped\n",
	       upright, W * H, flipped, W * H);
	check(upright == (unsigned)W * H || flipped == (unsigned)W * H,
	      "glReadPixels matches the scanout pixel for pixel");
	if (upright == (unsigned)W * H || flipped == (unsigned)W * H)
		printf("  orientation: GL row 0 is the %s scanout row\n",
		       upright == (unsigned)W * H ? "same-numbered" : "mirrored");
	free(ap);

verdict:
	printf("\n== %s: %d failure(s) ==\n", failures ? "FAIL" : "PASS",
	       failures);
	free(gl);
	eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglDestroyContext(display, context);
	eglTerminate(display);
	gbm_device_destroy(gbm);
	undo_modeset();
	close(fd);
	return failures ? 1 : 0;
}
