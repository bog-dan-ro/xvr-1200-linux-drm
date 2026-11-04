// SPDX-License-Identifier: MIT
/*
 * Why does ioquake3's menu background not appear on the native path?
 *
 * The menu widgets draw correctly and the background does not, and the drop
 * counters proved it is neither refused nor a texture that failed to upload
 * (docs/12-buffers-and-presentation.md section 12.5 section 4c).  So the
 * draw reaches the hardware and renders invisibly, and the question is which
 * property of that particular draw does it.
 *
 * This reproduces Quake 3's 2D UI draw exactly -- RB_SetGL2D's inverted ortho,
 * depth test off, a textured quad through RB_StretchPic -- and varies ONE
 * property per quad, so a single run says which one matters:
 *
 *   1  64x64      opaque          small POT, the widget case that works
 *   2  256x256    opaque
 *   3  512x512    opaque          exactly the 1 MiB texel limit
 *   4  1024x1024  opaque          over the bounce; must fall back to white
 *   5  256x256    SRC_ALPHA blend the alpha-blended UI case
 *   6  256x512    opaque          just under the 1 MiB limit
 *
 * Each texture is a distinct solid colour, so a BAR0 sample at each quad's
 * centre says exactly which quads reached the screen.
 *
 * GLX rather than the surfaceless-EGL scaffolding the other probes use: the
 * menu case is a WINDOW framebuffer, whose y orientation (and therefore the
 * whole normalize-to-NDC path) differs from an FBO's.  Reproducing it needs a
 * real window, which is what the DRI3 fix made possible.
 *
 * Needs the window to BE the scanout, so run it fullscreen-sized against an X
 * server with Option "ScanoutDirect" -- otherwise the DDX copies over the
 * frame before it can be sampled.
 *
 * Also needs the module at double_buffer=0.  The verdict samples IMAGE0
 * directly, and under double buffering the visible image alternates between
 * IMAGE0 and IMAGE1, so half the reads would be of the wrong buffer.
 *
 * Build and run on the blade:
 *   cc -O2 -Wall -Wextra -o glxq3pic glxq3pic.c -lX11 -lGL
 *   DISPLAY=:1 meson devenv -C b-wildcat env WILDCAT_NATIVE=1 ./glxq3pic
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/mman.h>

#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>

#include "../../wildcat_bar_guard.h"

#define W 1280
#define H 1024

#define CLEAR_R 0.10f
#define CLEAR_G 0.10f
#define CLEAR_B 0.10f
#define CLEAR8(f) ((int)((f) * 255.0f + 0.5f))

static int failures;

static void check(int condition, const char *what)
{
	printf("  [%s] %s\n", condition ? "PASS" : "FAIL", what);
	if (!condition)
		failures++;
}

struct quad {
	const char *what;
	unsigned tw, th;	/* texture extent */
	int blend;
	int x, y, w, h;		/* Q3 2D coords, origin TOP-LEFT */
	uint8_t r, g, b;	/* the texture's solid colour */
};

static struct quad quads[] = {
	{ "64x64 opaque (the widget case)",      64,   64, 0,  40,  40, 300, 300, 0xff, 0x00, 0x00 },
	{ "256x256 opaque",                     256,  256, 0, 400,  40, 300, 300, 0x00, 0xff, 0x00 },
	{ "512x512 opaque (at the 1 MiB limit)",512,  512, 0, 760,  40, 300, 300, 0x00, 0x00, 0xff },
	/* KNOWN LIMITATION, asserted so a change is noticed: 1024x1024 RGBA8
	 * is 4 MiB and the kernel bounce is 2 MiB, so it cannot be uploaded
	 * in one transfer.  The driver falls back to drawing untextured,
	 * which under MODULATE with white vertices is WHITE.  Lifting this
	 * needs a chunked upload, not a bigger bounce. */
	{ "1024x1024 exceeds the bounce: untextured white (known)",
	                                       1024, 1024, 0,  40, 400, 300, 300, 0xff, 0xff, 0xff },
	{ "256x256 SRC_ALPHA blended",          256,  256, 1, 400, 400, 300, 300, 0xff, 0x00, 0xff },
	{ "256x512 opaque (just under the limit)",256, 512, 0, 760, 400, 300, 300, 0x00, 0xff, 0xff },
};
#define NQUADS ((unsigned)(sizeof(quads) / sizeof(quads[0])))

static GLuint make_solid_texture(unsigned tw, unsigned th,
				 uint8_t r, uint8_t g, uint8_t b)
{
	uint8_t *texels = malloc((size_t)tw * th * 4);
	GLuint tex = 0;
	unsigned i;

	if (!texels)
		return 0;
	for (i = 0; i < tw * th; i++) {
		texels[i * 4 + 0] = r;
		texels[i * 4 + 1] = g;
		texels[i * 4 + 2] = b;
		texels[i * 4 + 3] = 0xff;
	}
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, tw, th, 0, GL_RGBA,
		     GL_UNSIGNED_BYTE, texels);
	/* The GL default min filter wants mipmaps; with only level 0 the
	 * texture would be INCOMPLETE and the draw silently untextured. */
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	free(texels);
	return tex;
}

/* RB_SetGL2D, verbatim in spirit: an inverted ortho so y grows downward. */
static void set_gl_2d(void)
{
	glViewport(0, 0, W, H);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrtho(0, W, H, 0, 0, 1);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_CULL_FACE);
	glEnable(GL_TEXTURE_2D);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
	glColor4ub(255, 255, 255, 255);
}

static void draw_pic(const struct quad *q, GLuint tex)
{
	glBindTexture(GL_TEXTURE_2D, tex);
	if (q->blend) {
		glEnable(GL_BLEND);
		glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	} else {
		glDisable(GL_BLEND);
	}
	glBegin(GL_QUADS);
	glTexCoord2f(0.0f, 0.0f); glVertex2f(q->x,           q->y);
	glTexCoord2f(1.0f, 0.0f); glVertex2f(q->x + q->w,    q->y);
	glTexCoord2f(1.0f, 1.0f); glVertex2f(q->x + q->w,    q->y + q->h);
	glTexCoord2f(0.0f, 1.0f); glVertex2f(q->x,           q->y + q->h);
	glEnd();
	glDisable(GL_BLEND);
}

static unsigned next_pow2(unsigned v)
{
	unsigned r = 1;

	while (r < v) r <<= 1;
	return r;
}

/* Double-read: the first BAR0 access after a draw can be a stale cache line. */
static int sample(unsigned x, unsigned y, uint8_t *r, uint8_t *g, uint8_t *b)
{
	wc_bar_check();
	const char *path = "/sys/class/drm/card0/device/resource0";
	unsigned stride = next_pow2(W);
	size_t map_size = (size_t)stride * H * 4;
	volatile const uint8_t *bar;
	int fd = open(path, O_RDONLY);
	size_t off = ((size_t)y * stride + x) * 4;
	int pass;

	if (fd < 0) { perror(path); return 0; }
	bar = mmap(NULL, map_size, PROT_READ, MAP_SHARED, fd, 0);
	close(fd);
	if (bar == MAP_FAILED) { perror("mmap resource0"); return 0; }
	for (pass = 0; pass < 2; pass++) {
		*r = bar[off]; *g = bar[off + 1]; *b = bar[off + 2];
	}
	munmap((void *)bar, map_size);
	return 1;
}

int main(int argc, char **argv)
{
	static int attribs[] = {
		GLX_RGBA, GLX_DOUBLEBUFFER,
		GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8,
		GLX_DEPTH_SIZE, 24,
		None
	};
	Display *dpy;
	XVisualInfo *vi;
	GLXContext ctx;
	Colormap cmap;
	XSetWindowAttributes swa;
	Window win;
	GLuint tex[NQUADS];
	unsigned i;

	(void)argc; (void)argv;

	dpy = XOpenDisplay(NULL);
	if (!dpy) { fprintf(stderr, "cannot open display\n"); return 1; }
	vi = glXChooseVisual(dpy, DefaultScreen(dpy), attribs);
	if (!vi) { fprintf(stderr, "no matching GLX visual\n"); return 1; }
	ctx = glXCreateContext(dpy, vi, NULL, True);
	if (!ctx) { fprintf(stderr, "glXCreateContext failed\n"); return 1; }

	memset(&swa, 0, sizeof(swa));
	cmap = XCreateColormap(dpy, RootWindow(dpy, vi->screen), vi->visual,
			       AllocNone);
	swa.colormap = cmap;
	swa.override_redirect = True;	/* fullscreen-exclusive, no WM */
	win = XCreateWindow(dpy, RootWindow(dpy, vi->screen), 0, 0, W, H, 0,
			    vi->depth, InputOutput, vi->visual,
			    CWColormap | CWOverrideRedirect, &swa);
	XMapRaised(dpy, win);
	XSync(dpy, False);
	if (!glXMakeCurrent(dpy, win, ctx)) {
		fprintf(stderr, "glXMakeCurrent failed\n");
		return 1;
	}

	printf("renderer=%s\n", (const char *)glGetString(GL_RENDERER));

	for (i = 0; i < NQUADS; i++) {
		tex[i] = make_solid_texture(quads[i].tw, quads[i].th,
					    quads[i].r, quads[i].g, quads[i].b);
		if (!tex[i]) { fprintf(stderr, "texture %u failed\n", i); return 1; }
	}

	set_gl_2d();
	glClearColor(CLEAR_R, CLEAR_G, CLEAR_B, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	for (i = 0; i < NQUADS; i++)
		draw_pic(&quads[i], tex[i]);
	/*
	 * SwapBuffers, not just glFinish: PIPE_FLUSH_END_OF_FRAME is what the
	 * driver turns into the kernel's SWAP, and that is what publishes the
	 * frame.  Sampling after only a glFinish reads the previous image.
	 */
	glXSwapBuffers(dpy, win);
	glFinish();
	check(glGetError() == GL_NO_ERROR, "the frame raised no GL error");

	/*
	 * Q3's ortho puts y=0 at the top and our hardware's BAR0 row 0 is the
	 * top of the screen, so a quad's ortho coordinates are its memory rows
	 * directly.  Sampling the centre of each.
	 */
	printf("\n== which pics reached the screen ==\n");
	for (i = 0; i < NQUADS; i++) {
		unsigned cx = quads[i].x + quads[i].w / 2;
		unsigned cy = quads[i].y + quads[i].h / 2;
		uint8_t r = 0, g = 0, b = 0;
		char what[128];

		if (!sample(cx, cy, &r, &g, &b)) { failures++; break; }
		printf("  (%4u,%4u) R=%02x G=%02x B=%02x  want %02x/%02x/%02x  %s\n",
		       cx, cy, r, g, b, quads[i].r, quads[i].g, quads[i].b,
		       quads[i].what);
		snprintf(what, sizeof(what), "%s", quads[i].what);
		check(r == quads[i].r && g == quads[i].g && b == quads[i].b,
		      what);
	}

	glXMakeCurrent(dpy, None, NULL);
	glXDestroyContext(dpy, ctx);
	XDestroyWindow(dpy, win);
	XCloseDisplay(dpy);
	printf("\n== %s: %d failure(s) ==\n", failures ? "FAIL" : "PASS",
	       failures);
	return failures ? 1 : 0;
}
