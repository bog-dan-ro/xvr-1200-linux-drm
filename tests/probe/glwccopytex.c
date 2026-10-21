// SPDX-License-Identifier: MIT
/*
 * glwccopytex -- what glCopyTexSubImage2D costs on the native path, and are
 * the copied texels the framebuffer's?
 *
 * The vendor copies framebuffer to texture on the engine (__TCCopyTexels
 * @0016cc1a, ICDCopyTexels@0001ee41). This stack copies directly into a
 * resident texture from an alpha visual, and translates on the CPU from an
 * RGB visual (docs/11-textures.md section 11.14.3). The probe draws a
 * 4-colour pattern into a W x W corner,
 * then, N times: copies it into a W x W texture and draws the texture beside
 * it, glFinish after each.  The same loop without the copy is the baseline;
 * the difference is the copy.  The drawn quad is sampled after each loop,
 * then every glGetTexImage texel must match the pattern with
 * alpha 1.0: a copy the engine made into a resident texture is only in
 * texture memory until the driver reads it back (ABI 1.97).  The engine copy
 * runs only from a framebuffer that stores alpha (GLWCCOPYTEX_ALPHA=1 asks
 * for one); without, the copy is the CPU's, and GL's alpha of 1.0 is the
 * driver's to supply.
 *
 *   GLWCCOPYTEX_SIZE (default 256), GLWCCOPYTEX_N (default 50),
 *   GLWCCOPYTEX_ALPHA (default 0: an RGB visual),
 *   GLWCCOPYTEX_PBUFFER (default 0; a pbuffer cannot exceed the scanout)
 *   GLWCCOPYTEX_NEW (default 0; define the texture with glCopyTexImage2D)
 *
 * Build and run on the blade (X must be UP):
 *   gcc -O2 -Wall -Wextra -std=c99 -o glwccopytex glwccopytex.c -lGL -lX11
 *   /root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 DISPLAY=:1 \
 *      /root/wildcat/probe/glwccopytex
 */
#define _POSIX_C_SOURCE 200809L
#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int failures;

static double now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

static const unsigned char quadrant[4][3] = {
	{ 0xff, 0x00, 0x00 }, { 0x00, 0xff, 0x00 },
	{ 0x00, 0x00, 0xff }, { 0xff, 0xff, 0x00 },
};

static void draw_pattern(int w)
{
	unsigned q;

	glDisable(GL_TEXTURE_2D);
	glBegin(GL_QUADS);
	for (q = 0; q < 4; q++) {
		const int x = (q & 1) ? w / 2 : 0, y = (q & 2) ? w / 2 : 0;

		glColor3ubv(quadrant[q]);
		glVertex2i(x, y);
		glVertex2i(x + w / 2, y);
		glVertex2i(x + w / 2, y + w / 2);
		glVertex2i(x, y + w / 2);
	}
	glEnd();
	glColor3ub(0xff, 0xff, 0xff);
}

static void draw_texture(GLuint tex, int x0, int w)
{
	glEnable(GL_TEXTURE_2D);
	glBindTexture(GL_TEXTURE_2D, tex);
	glBegin(GL_QUADS);
	glTexCoord2f(0, 0); glVertex2i(x0, 0);
	glTexCoord2f(1, 0); glVertex2i(x0 + w, 0);
	glTexCoord2f(1, 1); glVertex2i(x0 + w, w);
	glTexCoord2f(0, 1); glVertex2i(x0, w);
	glEnd();
	glDisable(GL_TEXTURE_2D);
}

/* The texture's own texels: row 0 is the copy's bottom row. */
static void check_texels(GLuint tex, int w)
{
	unsigned char *texels = malloc((size_t)w * w * 4);
	int x, y;

	if (!texels) {
		fprintf(stderr, "cannot allocate texture read-back buffer\n");
		failures++;
		return;
	}

	glBindTexture(GL_TEXTURE_2D, tex);
	glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, texels);
	for (y = 0; y < w; y++)
		for (x = 0; x < w; x++) {
			const unsigned q = (x >= w / 2) + 2 * (y >= w / 2);
			const unsigned char *t = texels + ((size_t)y * w + x) * 4;

			if (memcmp(t, quadrant[q], 3) || t[3] != 0xff) {
				failures++;
				printf("  [FAIL] glGetTexImage texel %d,%d: %02x %02x %02x %02x, want %02x %02x %02x ff\n",
				       x, y, t[0], t[1], t[2], t[3],
				       quadrant[q][0], quadrant[q][1], quadrant[q][2]);
				goto done;
			}
		}
done:
	free(texels);
}

static void check_copy(int x0, int w)
{
	unsigned q;

	for (q = 0; q < 4; q++) {
		const int x = x0 + ((q & 1) ? 3 * w / 4 : w / 4);
		const int y = (q & 2) ? 3 * w / 4 : w / 4;
		unsigned char px[4];

		glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
		if (memcmp(px, quadrant[q], 3)) {
			failures++;
			printf("  [FAIL] copied quadrant %u at %d,%d: %02x %02x %02x, want %02x %02x %02x\n",
			       q, x, y, px[0], px[1], px[2], quadrant[q][0],
			       quadrant[q][1], quadrant[q][2]);
		}
	}
}

int main(void)
{
	static int attribs[] = {
		GLX_RGBA, GLX_DOUBLEBUFFER, GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8,
		GLX_BLUE_SIZE, 8, None, 0, None
	};
	const char *a_env = getenv("GLWCCOPYTEX_ALPHA");
	const char *p_env = getenv("GLWCCOPYTEX_PBUFFER");
	const char *s_env = getenv("GLWCCOPYTEX_SIZE");
	const char *n_env = getenv("GLWCCOPYTEX_N");
	const char *new_env = getenv("GLWCCOPYTEX_NEW");
	const int w = s_env ? atoi(s_env) : 256;
	const int n = n_env ? atoi(n_env) : 50;
	const int use_new = new_env && atoi(new_env);
	XSetWindowAttributes swa;
	Display *dpy;
	XVisualInfo *vi;
	GLXFBConfig *configs;
	GLXContext ctx;
	GLXPbuffer pbuffer = 0;
	Window win = 0;
	const char *renderer;
	unsigned W, H;
	int use_pbuffer, draw_w, count;
	GLuint tex;
	double t0, base_ms, copy_ms;
	int i;

	if (a_env && atoi(a_env)) {
		attribs[8] = GLX_ALPHA_SIZE;
		attribs[9] = 8;
	}
	dpy = XOpenDisplay(NULL);
	if (!dpy)
		return 1;
	W = (unsigned)DisplayWidth(dpy, DefaultScreen(dpy));
	H = (unsigned)DisplayHeight(dpy, DefaultScreen(dpy));
	if (w <= 0 || w > 2048 || n <= 0)
		return 1;
	use_pbuffer = p_env && atoi(p_env);
	if (w > (int)H || w + 80 > (int)W) {
		fprintf(stderr, "copy %dx%d needs a scanout at least %dx%d; "
			"offscreen targets cannot exceed it\n", w, w, w + 80, w);
		return 1;
	}
	vi = NULL;
	if (use_pbuffer) {
		int fb_attribs[] = {
			GLX_DRAWABLE_TYPE, GLX_PBUFFER_BIT,
			GLX_RENDER_TYPE, GLX_RGBA_BIT,
			GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8,
			GLX_BLUE_SIZE, 8, GLX_ALPHA_SIZE,
			a_env && atoi(a_env) ? 8 : 0,
			GLX_DOUBLEBUFFER, False, None
		};
		int pb_attribs[] = {
			GLX_PBUFFER_WIDTH, w + 80,
			GLX_PBUFFER_HEIGHT, w,
			None
		};

		configs = glXChooseFBConfig(dpy, DefaultScreen(dpy),
					    fb_attribs, &count);
		if (!configs || !count)
			return 1;
		ctx = glXCreateNewContext(dpy, configs[0], GLX_RGBA_TYPE,
					  NULL, True);
		pbuffer = glXCreatePbuffer(dpy, configs[0], pb_attribs);
		XFree(configs);
		if (!ctx || !pbuffer ||
		    !glXMakeContextCurrent(dpy, pbuffer, pbuffer, ctx))
			return 1;
		W = (unsigned)w + 80;
		H = (unsigned)w;
	} else {
		vi = glXChooseVisual(dpy, DefaultScreen(dpy), attribs);
		if (!vi)
			return 1;
		ctx = glXCreateContext(dpy, vi, NULL, True);
		memset(&swa, 0, sizeof(swa));
		swa.colormap = XCreateColormap(dpy, RootWindow(dpy, vi->screen),
					       vi->visual, AllocNone);
		win = XCreateWindow(dpy, RootWindow(dpy, vi->screen), 0, 0,
				    W, H, 0, vi->depth, InputOutput,
				    vi->visual, CWColormap, &swa);
		XStoreName(dpy, win, "glwccopytex");
		XMapWindow(dpy, win);
		XSync(dpy, False);
		if (!ctx || !glXMakeCurrent(dpy, win, ctx))
			return 1;
	}
	draw_w = use_pbuffer ? 64 :
			(w < (int)W - w - 16 ? w : (int)W - w - 16);
	renderer = (const char *)glGetString(GL_RENDERER);
	{
		GLint alpha_bits = 0;

		glGetIntegerv(GL_ALPHA_BITS, &alpha_bits);
		printf("GL_RENDERER: %s\n%s: %ux%u, %d alpha bits, copy %dx%d, %d iterations\n",
		       renderer ? renderer : "(null)",
		       use_pbuffer ? "pbuffer" : "window ", W, H,
		       alpha_bits, w, w, n);
	}
	if (!renderer || !strstr(renderer, "native draw submission")) {
		printf("== FAIL: not the native path ==\n");
		return 1;
	}
	glViewport(0, 0, (GLsizei)W, (GLsizei)H);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrtho(0.0, (double)W, 0.0, (double)H, -1.0, 1.0);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glShadeModel(GL_FLAT);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);

	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	if (!use_new)
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, w, 0, GL_RGBA,
			     GL_UNSIGNED_BYTE, NULL);

	glClearColor(0, 0, 0, 0);
	glClear(GL_COLOR_BUFFER_BIT);
	draw_pattern(w);
	glFinish();
	if (use_new) {
		t0 = now_ms();
		glCopyTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 0, 0, w, w, 0);
		glFinish();
		copy_ms = now_ms() - t0;
		draw_texture(tex, w + 16, draw_w);
		glFinish();
		check_copy(w + 16, draw_w);
		check_texels(tex, w);
		printf("glCopyTexImage: %.2f ms (%dx%d)\n", copy_ms, w, w);
		goto report;
	}

	/* Warm both paths once. */
	glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, w, w);
	draw_texture(tex, w + 16, draw_w);
	glFinish();
	check_copy(w + 16, draw_w);

	t0 = now_ms();
	for (i = 0; i < n; i++) {
		draw_texture(tex, w + 16, draw_w);
		glFinish();
	}
	base_ms = (now_ms() - t0) / n;

	t0 = now_ms();
	for (i = 0; i < n; i++) {
		glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, w, w);
		draw_texture(tex, w + 16, draw_w);
		glFinish();
	}
	copy_ms = (now_ms() - t0) / n;
	check_copy(w + 16, draw_w);
	check_texels(tex, w);

	printf("draw only        : %.2f ms per iteration\n", base_ms);
	printf("copy + draw      : %.2f ms per iteration\n", copy_ms);
	printf("glCopyTexSubImage: %.2f ms (%dx%d)\n", copy_ms - base_ms, w, w);
report:
	if (win)
		glXSwapBuffers(dpy, win);
	printf(failures ? "== FAIL: %d failure(s) ==\n"
			: "== PASS: %d failure(s) ==\n", failures);
	glXMakeContextCurrent(dpy, None, None, NULL);
	glXDestroyContext(dpy, ctx);
	if (win)
		XDestroyWindow(dpy, win);
	if (pbuffer)
		glXDestroyPbuffer(dpy, pbuffer);
	if (vi)
		XFree(vi);
	XCloseDisplay(dpy);
	return failures ? 1 : 0;
}
