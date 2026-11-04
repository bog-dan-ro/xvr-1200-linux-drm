// SPDX-License-Identifier: MIT
/*
 * Real OpenGL polygon offset through the native Wildcat path (P4).
 *
 * AVP's decal bracket is the only live P4 state: GL_POLYGON_OFFSET_FILL
 * enabled around glPolygonOffset(0.0, -0.09375).  This proves that exact
 * state end to end: st -> pipe_rasterizer_state -> wildcat_cs ->
 * DRM_WILDCAT_CMD_STATE_POLYOFFSET (ABI 1.10) -> Cougar registers 7/13/14
 * plus the 0xb9/0x9b output routines (findings
 * docs/10-fragment-pipeline.md section 10.13).
 *
 * The verdict needs depth: two coplanar quads at the same z fight, and the
 * offset decides the winner.
 *   frame 1  baseline: red quad z=0 under GL_LESS, then green quad z=0 --
 *            equal depth fails LESS, centre stays RED.
 *   frame 2  offset:   same, but green carries the AVP decal offset -- its
 *            fragment depth drops by 24 hardware units, LESS passes, centre
 *            turns GREEN.
 *   frame 3  disarm:   offset disabled again, frame 1 repeated -- centre
 *            must be RED again.  This can only pass if the zeroed
 *            register-7 form actually landed: that register persists across
 *            submissions, so a missed disarm keeps offsetting forever.
 *
 * Scaffolding (modeset, surfaceless EGL + FBO, double-read BAR0 verdict) is
 * glnativetexdraw's; the FBO gains a DEPTH_COMPONENT16 renderbuffer because
 * GL treats a framebuffer without a depth attachment as depth-test-disabled.
 * The hardware depth is the modeset's global 24-bit plane either way.
 *
 * Build and run on the blade:
 *   cc -O2 -Wall -Wextra -Werror -Wno-unused-const-variable \
 *      -o glnativepolyoffset glnativepolyoffset.c \
 *      $(pkg-config --cflags --libs libdrm gbm egl gl)
 *   cd /root/mesa && meson devenv -C b-wildcat \
 *      env WILDCAT_NATIVE=2 /root/wildcat/probe/glnativepolyoffset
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
	if (!(info.features & DRM_WILDCAT_FEATURE_POLYGON_OFFSET)) {
		fprintf(stderr, "kernel lacks FEATURE_POLYGON_OFFSET "
			"(needs ABI 1.10)\n");
		ok = 0;
	}
	if (!(info.features & DRM_WILDCAT_FEATURE_DEPTH)) {
		fprintf(stderr, "kernel lacks FEATURE_DEPTH\n");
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

/* ---- FBO entry points ----------------------------------------------------- */

static void (*p_gen_framebuffers)(GLsizei, GLuint *);
static void (*p_bind_framebuffer)(GLenum, GLuint);
static void (*p_framebuffer_texture2d)(GLenum, GLenum, GLenum, GLuint, GLint);
static GLenum (*p_check_framebuffer_status)(GLenum);
static void (*p_gen_renderbuffers)(GLsizei, GLuint *);
static void (*p_bind_renderbuffer)(GLenum, GLuint);
static void (*p_renderbuffer_storage)(GLenum, GLenum, GLsizei, GLsizei);
static void (*p_framebuffer_renderbuffer)(GLenum, GLenum, GLenum, GLuint);

#define GL_FRAMEBUFFER_TARGET 0x8D40
#define GL_COLOR_ATTACHMENT_0 0x8CE0
#define GL_DEPTH_ATTACHMENT_0 0x8D00
#define GL_FRAMEBUFFER_IS_COMPLETE 0x8CD5
#define GL_RENDERBUFFER_TARGET 0x8D41
#define GL_DEPTH_COMPONENT_16 0x81A5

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
	p_gen_renderbuffers = resolve("glGenRenderbuffers",
				      "glGenRenderbuffersEXT");
	p_bind_renderbuffer = resolve("glBindRenderbuffer",
				      "glBindRenderbufferEXT");
	p_renderbuffer_storage = resolve("glRenderbufferStorage",
					 "glRenderbufferStorageEXT");
	p_framebuffer_renderbuffer = resolve("glFramebufferRenderbuffer",
					     "glFramebufferRenderbufferEXT");
	return p_gen_framebuffers && p_bind_framebuffer &&
	       p_framebuffer_texture2d && p_check_framebuffer_status &&
	       p_gen_renderbuffers && p_bind_renderbuffer &&
	       p_renderbuffer_storage && p_framebuffer_renderbuffer;
}

static int make_fbo(void)
{
	GLuint texture = 0, framebuffer = 0, depthrb = 0;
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

	/* Without a depth attachment GL behaves as if the depth test were
	 * permanently disabled -- the whole point of this probe needs one. */
	p_gen_renderbuffers(1, &depthrb);
	p_bind_renderbuffer(GL_RENDERBUFFER_TARGET, depthrb);
	p_renderbuffer_storage(GL_RENDERBUFFER_TARGET, GL_DEPTH_COMPONENT_16,
			       FBO_W, FBO_H);
	p_framebuffer_renderbuffer(GL_FRAMEBUFFER_TARGET, GL_DEPTH_ATTACHMENT_0,
				   GL_RENDERBUFFER_TARGET, depthrb);

	status = p_check_framebuffer_status(GL_FRAMEBUFFER_TARGET);
	printf("fbo=%ux%u+Z16 status=0x%x\n", FBO_W, FBO_H, status);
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

/* ---- geometry -------------------------------------------------------------- */

struct vertex {
	float x, y, z;
	uint8_t r, g, b, a;
};

static const GLushort quad_indices[] = { 0, 1, 2, 0, 2, 3 };

/* Both quads span clip +-0.5 at z=0: window x 320..960, y 256..768. */
static void draw_quad_rgb(uint8_t r, uint8_t g, uint8_t b)
{
	const struct vertex v[4] = {
		{ -0.5f,  0.5f, 0.0f, r, g, b, 255 },
		{  0.5f,  0.5f, 0.0f, r, g, b, 255 },
		{  0.5f, -0.5f, 0.0f, r, g, b, 255 },
		{ -0.5f, -0.5f, 0.0f, r, g, b, 255 },
	};

	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_COLOR_ARRAY);
	glVertexPointer(3, GL_FLOAT, sizeof(*v), &v[0].x);
	glColorPointer(4, GL_UNSIGNED_BYTE, sizeof(*v), &v[0].r);
	glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, quad_indices);
	glDisableClientState(GL_COLOR_ARRAY);
	glDisableClientState(GL_VERTEX_ARRAY);
}

/* One coplanar-fight frame; `offset_green` arms AVP's exact decal offset. */
static void fight_frame(int offset_green)
{
	glViewport(0, 0, FBO_W, FBO_H);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glDisable(GL_CULL_FACE);
	glDisable(GL_BLEND);
	glDisable(GL_ALPHA_TEST);
	glEnable(GL_DEPTH_TEST);
	glDepthFunc(GL_LESS);
	glDepthMask(GL_TRUE);

	glClearColor(CLEAR_R, CLEAR_G, CLEAR_B, 1.0f);
	glClearDepth(1.0);
	glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

	draw_quad_rgb(255, 0, 0);
	if (offset_green) {
		glEnable(GL_POLYGON_OFFSET_FILL);
		glPolygonOffset(0.0f, -0.09375f);	/* AVP's decal values */
	}
	draw_quad_rgb(0, 255, 0);
	if (offset_green) {
		glPolygonOffset(0.0f, 0.0f);
		glDisable(GL_POLYGON_OFFSET_FILL);
	}
	glFinish();
}

static void check_centre(const char *label, uint8_t r, uint8_t g, uint8_t b)
{
	struct sample s[2] = {
		{ W / 2, H / 2, 0, 0, 0 },
		{ 32, H / 2, 0, 0, 0 },
	};
	char what[96];

	if (!read_samples(s, 2)) {
		failures++;
		return;
	}
	printf("  IMAGE0 (%4u,%4u) R=%02x G=%02x B=%02x\n",
	       s[0].x, s[0].y, s[0].r, s[0].g, s[0].b);
	snprintf(what, sizeof(what), "%s: centre is %02x/%02x/%02x", label,
		 r, g, b);
	check(s[0].r == r && s[0].g == g && s[0].b == b, what);
	snprintf(what, sizeof(what), "%s: outside the quads is the clear "
		 "colour", label);
	check(s[1].r == CLEAR8(CLEAR_R) && s[1].g == CLEAR8(CLEAR_G) &&
	      s[1].b == CLEAR8(CLEAR_B), what);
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
		fprintf(stderr, "no framebuffer/renderbuffer entry points\n");
		return 1;
	}
	if (!make_fbo())
		return 1;

	printf("\n== frame 1: coplanar fight, no offset ==\n");
	fight_frame(0);
	check(glGetError() == GL_NO_ERROR, "frame 1 raised no GL error");
	check_centre("no offset: equal depth fails GL_LESS, red wins",
		     0xff, 0x00, 0x00);

	printf("\n== frame 2: green carries glPolygonOffset(0, -0.09375) ==\n");
	fight_frame(1);
	check(glGetError() == GL_NO_ERROR, "frame 2 raised no GL error");
	check_centre("offset: green pulled nearer, wins GL_LESS",
		     0x00, 0xff, 0x00);

	printf("\n== frame 3: offset disabled again ==\n");
	fight_frame(0);
	check(glGetError() == GL_NO_ERROR, "frame 3 raised no GL error");
	check_centre("disarm: red wins again (register 7 really unarmed)",
		     0xff, 0x00, 0x00);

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
