// SPDX-License-Identifier: MIT
/*
 * ABI 1.36 native offscreen render -> ordered stage -> texture sample gate.
 *
 * Two ordinary level-0 RGBA textures become colour-only FBOs.  The source is
 * cleared and receives an untextured triangle.  Binding the destination must
 * FINISH and READBACK the source while its file-owned kernel target is still
 * selected.  A textured draw then samples that staged Gallium resource into
 * the destination, whose final pixels are read through the same ordered
 * explicit-target path.  This is intentionally a staged path, not a claim
 * that the Wildcat framebuffer tile layout is sampler-compatible.
 *
 * Run in Mesa's devenv with WILDCAT_NATIVE=1 and WILDCAT_TRACE=1.  Native=2
 * is the older FBO-to-scanout laboratory mode and must not be used here.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <gbm.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include "../wildcat_drm.h"

#define MODE_W 1280
#define MODE_H 1024
#define FBO_W 256
#define FBO_H 128

#define GL_FRAMEBUFFER_TARGET 0x8d40
#define GL_COLOR_ATTACHMENT_0 0x8ce0
#define GL_FRAMEBUFFER_IS_COMPLETE 0x8cd5

static int fd;
static uint32_t fb_id, fb_handle;
static int failures;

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
	int i, mode_index = -1, ret = 1;

	if (!res) {
		perror("drmModeGetResources");
		return 1;
	}
	for (i = 0; i < res->count_connectors && !conn; i++) {
		drmModeConnector *candidate =
			drmModeGetConnector(fd, res->connectors[i]);

		if (candidate && candidate->connection == DRM_MODE_CONNECTED &&
		    candidate->count_modes)
			conn = candidate;
		else if (candidate)
			drmModeFreeConnector(candidate);
	}
	if (!conn || !res->count_crtcs) {
		fprintf(stderr, "no connected connector with a CRTC\n");
		goto out;
	}
	for (i = 0; i < conn->count_modes; i++)
		if (conn->modes[i].hdisplay == MODE_W &&
		    conn->modes[i].vdisplay == MODE_H) {
			mode_index = i;
			break;
		}
	if (mode_index < 0) {
		fprintf(stderr, "oracle mode %ux%u is unavailable\n",
			MODE_W, MODE_H);
		goto out;
	}

	mode = conn->modes[mode_index];
	creq.width = MODE_W;
	creq.height = MODE_H;
	creq.bpp = 32;
	if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq)) {
		perror("CREATE_DUMB");
		goto out;
	}
	fb_handle = creq.handle;
	if (drmModeAddFB(fd, MODE_W, MODE_H, 24, 32, creq.pitch,
			 fb_handle, &fb_id)) {
		perror("drmModeAddFB");
		goto out;
	}
	if (drmModeSetCrtc(fd, res->crtcs[0], fb_id, 0, 0,
			   &conn->connector_id, 1, &mode)) {
		perror("drmModeSetCrtc");
		goto out;
	}
	printf("modeset=%ux%u@%u crtc=%u connector=%u\n",
	       MODE_W, MODE_H, mode.vrefresh, res->crtcs[0],
	       conn->connector_id);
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

static void (*p_gen_framebuffers)(GLsizei, GLuint *);
static void (*p_bind_framebuffer)(GLenum, GLuint);
static void (*p_framebuffer_texture2d)(GLenum, GLenum, GLenum, GLuint, GLint);
static GLenum (*p_check_framebuffer_status)(GLenum);

static void *resolve(const char *core, const char *ext)
{
	void *fn = (void *)eglGetProcAddress(core);

	return fn ? fn : (void *)eglGetProcAddress(ext);
}

static int resolve_fbo(void)
{
	p_gen_framebuffers = resolve("glGenFramebuffers",
				     "glGenFramebuffersEXT");
	p_bind_framebuffer = resolve("glBindFramebuffer",
				     "glBindFramebufferEXT");
	p_framebuffer_texture2d = resolve("glFramebufferTexture2D",
					 "glFramebufferTexture2DEXT");
	p_check_framebuffer_status = resolve("glCheckFramebufferStatus",
					    "glCheckFramebufferStatusEXT");
	return p_gen_framebuffers && p_bind_framebuffer &&
	       p_framebuffer_texture2d && p_check_framebuffer_status;
}

static int make_fbo(GLuint *texture, GLuint *framebuffer)
{
	GLenum status;

	glGenTextures(1, texture);
	glBindTexture(GL_TEXTURE_2D, *texture);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, FBO_W, FBO_H, 0,
		     GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	p_gen_framebuffers(1, framebuffer);
	p_bind_framebuffer(GL_FRAMEBUFFER_TARGET, *framebuffer);
	p_framebuffer_texture2d(GL_FRAMEBUFFER_TARGET, GL_COLOR_ATTACHMENT_0,
				GL_TEXTURE_2D, *texture, 0);
	status = p_check_framebuffer_status(GL_FRAMEBUFFER_TARGET);
	printf("fbo=%u texture=%u %ux%u status=%#x\n", *framebuffer,
	       *texture, FBO_W, FBO_H, status);
	return status == GL_FRAMEBUFFER_IS_COMPLETE;
}

struct color_vertex {
	float x, y, z;
	uint8_t r, g, b, a;
};

static void draw_source_triangle(void)
{
	static const struct color_vertex v[3] = {
		{ -0.8f, -0.8f, 0.0f, 0xe0, 0x30, 0x90, 0xff },
		{  0.8f, -0.8f, 0.0f, 0xe0, 0x30, 0x90, 0xff },
		{  0.0f,  0.8f, 0.0f, 0xe0, 0x30, 0x90, 0xff },
	};

	glDisable(GL_TEXTURE_2D);
	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_COLOR_ARRAY);
	glVertexPointer(3, GL_FLOAT, sizeof(v[0]), &v[0].x);
	glColorPointer(4, GL_UNSIGNED_BYTE, sizeof(v[0]), &v[0].r);
	glDrawArrays(GL_TRIANGLES, 0, 3);
	glDisableClientState(GL_COLOR_ARRAY);
	glDisableClientState(GL_VERTEX_ARRAY);
}

struct texture_vertex {
	float x, y, z;
	float s, t;
	uint8_t r, g, b, a;
};

static void draw_textured_quad(GLuint texture)
{
	static const struct texture_vertex v[4] = {
		{ -1.0f, -1.0f, 0.0f, 0.0f, 0.0f, 0xff, 0xff, 0xff, 0xff },
		{  1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 0xff, 0xff, 0xff, 0xff },
		{  1.0f,  1.0f, 0.0f, 1.0f, 1.0f, 0xff, 0xff, 0xff, 0xff },
		{ -1.0f,  1.0f, 0.0f, 0.0f, 1.0f, 0xff, 0xff, 0xff, 0xff },
	};
	static const GLushort indices[6] = { 0, 1, 2, 0, 2, 3 };

	glBindTexture(GL_TEXTURE_2D, texture);
	glEnable(GL_TEXTURE_2D);
	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_TEXTURE_COORD_ARRAY);
	glEnableClientState(GL_COLOR_ARRAY);
	glVertexPointer(3, GL_FLOAT, sizeof(v[0]), &v[0].x);
	glTexCoordPointer(2, GL_FLOAT, sizeof(v[0]), &v[0].s);
	glColorPointer(4, GL_UNSIGNED_BYTE, sizeof(v[0]), &v[0].r);
	glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, indices);
	glDisableClientState(GL_COLOR_ARRAY);
	glDisableClientState(GL_TEXTURE_COORD_ARRAY);
	glDisableClientState(GL_VERTEX_ARRAY);
	glDisable(GL_TEXTURE_2D);
}

static int near_rgb(const uint8_t pixel[4], int r, int g, int b)
{
	return abs((int)pixel[0] - r) <= 3 &&
	       abs((int)pixel[1] - g) <= 3 &&
	       abs((int)pixel[2] - b) <= 3;
}

static void setup_frame(void)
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
}

static void check_target_owner(const char *node)
{
	struct drm_wildcat_target target = {
		.size = sizeof(target),
		.op = DRM_WILDCAT_TARGET_DISPLAY,
	};
	int contender = open(node, O_RDWR | O_CLOEXEC);
	int ret = 0, saved_errno = 0;

	if (contender >= 0) {
		errno = 0;
		ret = drmIoctl(contender, DRM_IOCTL_WILDCAT_TARGET, &target);
		saved_errno = errno;
	}
	printf("contender TARGET/DISPLAY ret=%d errno=%d (%s)\n", ret,
	       saved_errno, saved_errno ? strerror(saved_errno) : "-");
	check(contender >= 0 && ret != 0 && saved_errno == EBUSY,
	      "Mesa owns a kernel offscreen target while the FBO is bound");
	if (contender >= 0)
		close(contender);
}

int main(int argc, char **argv)
{
	static const EGLint config_attribs[] = {
		EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
		EGL_RED_SIZE, 8,
		EGL_GREEN_SIZE, 8,
		EGL_BLUE_SIZE, 8,
		EGL_NONE,
	};
	const char *node = argc > 1 ? argv[1] : "/dev/dri/card0";
	struct drm_wildcat_get_info info = { .size = sizeof(info) };
	struct gbm_device *gbm;
	EGLDisplay display;
	EGLConfig config;
	EGLContext context;
	EGLint major, minor, count;
	GLuint source_tex, source_fbo, dest_tex, dest_fbo;
	uint8_t centre[4] = { 0 }, corner[4] = { 0 };
	GLenum error;

	fd = open(node, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		perror(node);
		return 1;
	}
	if (drmSetMaster(fd) && errno != EINVAL && errno != EACCES)
		perror("drmSetMaster");
	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_GET_INFO, &info)) {
		perror("GET_INFO");
		return 1;
	}
	printf("abi=%u.%u features=%#llx\n", info.abi_major,
	       info.abi_minor, (unsigned long long)info.features);
	check(info.abi_major == 1 && info.abi_minor >= 36,
	      "ABI 1.36 offscreen contract is present");
	check((info.features & (DRM_WILDCAT_FEATURE_SUBMIT |
				DRM_WILDCAT_FEATURE_TEXTURE_SAMPLE |
				DRM_WILDCAT_FEATURE_READBACK |
				DRM_WILDCAT_FEATURE_OFFSCREEN_TARGET)) ==
	      (DRM_WILDCAT_FEATURE_SUBMIT |
	       DRM_WILDCAT_FEATURE_TEXTURE_SAMPLE |
	       DRM_WILDCAT_FEATURE_READBACK |
	       DRM_WILDCAT_FEATURE_OFFSCREEN_TARGET),
	      "submit, texture, readback and offscreen features are advertised");
	if (failures || do_modeset())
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
	printf("egl=%d.%d renderer=%s version=%s\n", major, minor,
	       glGetString(GL_RENDERER), glGetString(GL_VERSION));
	if (!resolve_fbo()) {
		fprintf(stderr, "framebuffer-object entry points are unavailable\n");
		return 1;
	}

	printf("\n== source: native clear plus untextured draw ==\n");
	check(make_fbo(&source_tex, &source_fbo), "source FBO is complete");
	setup_frame();
	glClearColor(32.0f / 255.0f, 64.0f / 255.0f,
		     96.0f / 255.0f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	draw_source_triangle();
	glFinish();
	check_target_owner(node);

	printf("\n== destination: stage source, upload, sample, read back ==\n");
	check(make_fbo(&dest_tex, &dest_fbo), "destination FBO is complete");
	setup_frame();
	glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	draw_textured_quad(source_tex);
	glFinish();
	glReadPixels(FBO_W / 2, FBO_H / 2, 1, 1, GL_RGBA,
		     GL_UNSIGNED_BYTE, centre);
	glReadPixels(4, 4, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, corner);
	error = glGetError();
	printf("centre=%02x%02x%02x%02x corner=%02x%02x%02x%02x "
	       "gl_error=%#x\n", centre[0], centre[1], centre[2], centre[3],
	       corner[0], corner[1], corner[2], corner[3], error);
	check(error == GL_NO_ERROR, "the staged render-to-texture sequence has no GL error");
	check(near_rgb(centre, 0xe0, 0x30, 0x90),
	      "the sampled centre contains the source native triangle");
	check(near_rgb(corner, 0x20, 0x40, 0x60),
	      "the sampled corner contains the source native clear");

	p_bind_framebuffer(GL_FRAMEBUFFER_TARGET, 0);
	glFinish();
	eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglDestroyContext(display, context);
	eglTerminate(display);
	gbm_device_destroy(gbm);
	undo_modeset();
	close(fd);
	printf("\n== summary: %d passed, %d failed ==\n",
	       8 - failures, failures);
	return failures ? 1 : 0;
}
