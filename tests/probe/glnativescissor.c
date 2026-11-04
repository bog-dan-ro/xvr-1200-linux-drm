// SPDX-License-Identifier: MIT
/*
 * Real OpenGL glScissor through the native Wildcat path.
 *
 * The scissor rectangle reaches the hardware as bank-0x63 registers 3 and 4
 * (command word 0x63000018) plus geometry-mode bit 0x00100000, carried by
 * DRM_WILDCAT_CMD_STATE_FRAGMENT's ABI 1.12 scissor triple.  The vendor
 * producer is __CGValidateFragmentRegisters@00100fb3; the full call chain and
 * the coordinate-space argument are in
 * docs/10-fragment-pipeline.md section 10.11
 *
 * What actually needs proving is the geometry, because the rectangle takes the
 * same framebuffer -> target journey the vertices take and there are two ways
 * to get it wrong: forgetting the target/framebuffer scale, and flipping y
 * twice (st_atom_scissor.c has already flipped it) or not at all.  So the
 * probe scissors an ASYMMETRIC rectangle -- different insets on all four sides,
 * and off-centre in y -- and samples inside it, outside each of its four
 * edges, and at the quad's own corners.  A double flip or a missing scale
 * would put the surviving band somewhere else, and a symmetric rectangle would
 * hide both.
 *
 *   frame 1  no scissor: the full quad is drawn -- establishes the unclipped
 *            extent the other frames are measured against.
 *   frame 2  scissor on: only the intersection survives; every sample outside
 *            the rectangle must be the clear colour, including the parts of
 *            the quad the scissor cut away.
 *   frame 3  scissor off again: frame 1 must come back.  Geometry-mode bit
 *            0x00100000 persists in the shared state block, so a missed
 *            disable would keep clipping forever.
 *   frame 4  scissor on, TEXTURED.  The geometry mode is one register that
 *            both CMD_STATE_TEXTURE and CMD_STATE_FRAGMENT write, so a
 *            textured scissored draw carries bit 0x00100000 in *both* blocks
 *            and the kernel has to accept it in both.  The first version of
 *            this driver widened only the fragment validator's mask, and
 *            every textured draw was rejected with EINVAL -- invisible to
 *            frames 1-3, which draw no texture.
 *
 * Scaffolding (modeset, surfaceless EGL + FBO, double-read BAR0 verdict) is
 * glnativepolyoffset's.
 *
 * Build and run on the blade:
 *   cc -O2 -Wall -Wextra -Werror -Wno-unused-const-variable \
 *      -o glnativescissor glnativescissor.c \
 *      $(pkg-config --cflags --libs libdrm gbm egl gl)
 *   cd /root/mesa && meson devenv -C b-wildcat \
 *      env WILDCAT_NATIVE=2 /root/wildcat/probe/glnativescissor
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

/* The quad spans clip +-0.5 at z=0: FBO window x 256..768, y 256..768, which
 * the full-surface hardware viewport maps to target x 320..960, device y
 * 256..768.  Device y is bottom-origin; BAR0 row 0 is the top of the screen,
 * so memory row = H - 1 - device_y. */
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

/*
 * The scissor, in FBO window coordinates: x 300..700, y 300..600.  Deliberately
 * asymmetric on all four sides and off-centre in y, so that a missing
 * target/framebuffer x scale or a doubled y flip changes the answer.
 *
 *   device x = x_fbo * W / FBO_W = 1.25 * x_fbo  ->  375..875
 *   device y = y_fbo * H / FBO_H = 1.00 * y_fbo  ->  300..600
 */
#define SC_X 300
#define SC_Y 300
#define SC_W 400
#define SC_H 300

static void scissor_frame(int scissor_on)
{
	glViewport(0, 0, FBO_W, FBO_H);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glDisable(GL_CULL_FACE);
	glDisable(GL_BLEND);
	glDisable(GL_ALPHA_TEST);
	glDisable(GL_DEPTH_TEST);

	/* The clear is deliberately OUTSIDE the scissor bracket: this probe is
	 * about the draw-side rectangle, and a scissored clear is a separate
	 * mechanism the driver only accepts at full-surface size. */
	glDisable(GL_SCISSOR_TEST);
	glClearColor(CLEAR_R, CLEAR_G, CLEAR_B, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);

	if (scissor_on) {
		glScissor(SC_X, SC_Y, SC_W, SC_H);
		glEnable(GL_SCISSOR_TEST);
	}
	draw_quad_rgb(0, 255, 0);
	glDisable(GL_SCISSOR_TEST);
	glFinish();
}

/*
 * A flat green 2x2 texture, sampled with GL_MODULATE against white vertices,
 * so a textured draw lands the same colour the untextured frames do and the
 * verdict table can be reused unchanged.  The point of the frame is not the
 * texel path -- glnativetexdraw owns that -- it is that a submission carrying
 * BOTH the texture block and the scissor triple is accepted at all.
 */
#define TEX_W 2
#define TEX_H 2

static GLuint make_green_texture(void)
{
	static const uint8_t texels[TEX_W * TEX_H * 4] = {
		0, 255, 0, 255,   0, 255, 0, 255,
		0, 255, 0, 255,   0, 255, 0, 255,
	};
	GLuint tex = 0;

	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, TEX_W, TEX_H, 0, GL_RGBA,
		     GL_UNSIGNED_BYTE, texels);
	/* The GL default min filter needs mipmaps; with only level 0 the
	 * texture would be INCOMPLETE and the draw silently untextured. */
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	return tex;
}

struct tex_vertex {
	float x, y, z;
	float s, t;
	uint8_t r, g, b, a;
};

static void textured_scissor_frame(GLuint tex)
{
	static const struct tex_vertex v[4] = {
		{ -0.5f,  0.5f, 0.0f, 0.0f, 1.0f, 255, 255, 255, 255 },
		{  0.5f,  0.5f, 0.0f, 1.0f, 1.0f, 255, 255, 255, 255 },
		{  0.5f, -0.5f, 0.0f, 1.0f, 0.0f, 255, 255, 255, 255 },
		{ -0.5f, -0.5f, 0.0f, 0.0f, 0.0f, 255, 255, 255, 255 },
	};

	glViewport(0, 0, FBO_W, FBO_H);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glDisable(GL_CULL_FACE);
	glDisable(GL_BLEND);
	glDisable(GL_ALPHA_TEST);
	glDisable(GL_DEPTH_TEST);

	glDisable(GL_SCISSOR_TEST);
	glClearColor(CLEAR_R, CLEAR_G, CLEAR_B, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);

	glScissor(SC_X, SC_Y, SC_W, SC_H);
	glEnable(GL_SCISSOR_TEST);

	glEnable(GL_TEXTURE_2D);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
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
	glBindTexture(GL_TEXTURE_2D, 0);
	glDisable(GL_TEXTURE_2D);

	glDisable(GL_SCISSOR_TEST);
	glFinish();
}

/* device (x,y) -> BAR0 memory (x,row) */
#define DEV_ROW(dy) (H - 1 - (dy))

struct probe_point {
	unsigned dev_x, dev_y;
	int inside;		/* inside the scissor rectangle? */
	const char *what;
};

static const struct probe_point points[] = {
	{ 600, 500, 1, "the middle of the scissored band survives" },
	{ 350, 500, 0, "left of the rectangle is cut (proves the x scale: an "
		       "unscaled 300..700 would have kept device x 350)" },
	{ 900, 500, 0, "right of the rectangle is cut" },
	{ 600, 280, 0, "below the rectangle is cut" },
	{ 600, 700, 0, "above the rectangle is cut (a doubled y flip would "
		       "have kept device y 700)" },
	{ 600, 350, 1, "low-y inside the rectangle survives (a doubled y flip "
		       "would have cut device y 350)" },
	{ 800, 500, 1, "high-x inside the rectangle survives (an unscaled "
		       "rectangle would have cut device x 800)" },
	{  32, 500, 0, "the background outside the quad stays clear" },
};
#define NPOINTS ((unsigned)(sizeof(points) / sizeof(points[0])))

static void verdict(const char *label, int scissor_on)
{
	struct sample s[NPOINTS];
	unsigned i;

	for (i = 0; i < NPOINTS; i++) {
		s[i].x = points[i].dev_x;
		s[i].y = DEV_ROW(points[i].dev_y);
		s[i].r = s[i].g = s[i].b = 0;
	}
	if (!read_samples(s, NPOINTS)) {
		failures++;
		return;
	}
	for (i = 0; i < NPOINTS; i++) {
		/* The last point is outside the quad, so it is clear in every
		 * frame; the others are quad-coloured unless the scissor cut
		 * them away. */
		int background = i == NPOINTS - 1;
		int want_quad = !background && (!scissor_on || points[i].inside);
		char what[192];

		printf("  dev(%4u,%4u) IMAGE0 row %4u: R=%02x G=%02x B=%02x\n",
		       points[i].dev_x, points[i].dev_y, s[i].y,
		       s[i].r, s[i].g, s[i].b);
		snprintf(what, sizeof(what), "%s: %s", label,
			 scissor_on ? points[i].what :
			 background ? "the background stays clear" :
				      "the unscissored quad covers this point");
		if (want_quad)
			check(s[i].r == 0x00 && s[i].g == 0xff &&
			      s[i].b == 0x00, what);
		else
			check(s[i].r == CLEAR8(CLEAR_R) &&
			      s[i].g == CLEAR8(CLEAR_G) &&
			      s[i].b == CLEAR8(CLEAR_B), what);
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
	printf("scissor: FBO rect %d,%d %dx%d -> device x %d..%d, y %d..%d\n",
	       SC_X, SC_Y, SC_W, SC_H,
	       SC_X * W / FBO_W, (SC_X + SC_W) * W / FBO_W,
	       SC_Y * H / FBO_H, (SC_Y + SC_H) * H / FBO_H);

	if (!resolve_fbo_entry_points()) {
		fprintf(stderr, "no framebuffer/renderbuffer entry points\n");
		return 1;
	}
	if (!make_fbo())
		return 1;

	printf("\n== frame 1: no scissor, the whole quad ==\n");
	scissor_frame(0);
	check(glGetError() == GL_NO_ERROR, "frame 1 raised no GL error");
	verdict("unscissored", 0);

	printf("\n== frame 2: GL_SCISSOR_TEST on ==\n");
	scissor_frame(1);
	check(glGetError() == GL_NO_ERROR, "frame 2 raised no GL error");
	verdict("scissored", 1);

	printf("\n== frame 3: scissor off again ==\n");
	scissor_frame(0);
	check(glGetError() == GL_NO_ERROR, "frame 3 raised no GL error");
	verdict("disabled again", 0);

	printf("\n== frame 4: scissor on, textured ==\n");
	textured_scissor_frame(make_green_texture());
	check(glGetError() == GL_NO_ERROR, "frame 4 raised no GL error");
	verdict("scissored + textured", 1);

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
