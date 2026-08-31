// SPDX-License-Identifier: MIT
/*
 * glwcla -- LUMINANCE_ALPHA uploads: does the alpha plane survive, for both
 * the plain and the LATC-compressed storage?
 *
 * C2 of the GL 1.3 closure (GL13_C2_luminance_alpha_2026-08-31.md):
 * GL_COMPRESSED_LUMINANCE_ALPHA is stored as LATC2, and Mesa's LATC
 * unpack_rgba_8unorm is the raw RGTC delegation -- (L, A, 0, 255) -- while
 * its float unpack (what softpipe samples) expands to the described
 * (L, L, L, A).  The sampler view's swizzle is built for the described form,
 * so an upload decoded through the 8unorm path alone reads A=255 everywhere:
 * fbo-generatemipmap-formats' one failing format.  The driver now repairs the
 * channels before the view swizzle; this probe is the pixel witness.
 *
 * Each arm uploads a 2x2 texture, draws it 4x4 pixels with GL_REPLACE onto a
 * black clear (alpha visual required), and reads the four texel centres back:
 *
 *   plain   GL_LUMINANCE8_ALPHA8,           L=255, A = 0 / 128 / 255 / 64
 *   latc2   GL_COMPRESSED_LUMINANCE_ALPHA,  same texels; also asserts the
 *           texture really is stored compressed (GL_TEXTURE_COMPRESSED=1),
 *           so a Mesa that silently stops choosing LATC2 is noticed rather
 *           than the arm passing on uncompressed storage
 *   latc1   GL_COMPRESSED_LUMINANCE,        L = 0 / 64 / 128 / 255, A must
 *           read 255 (LATC1's raw unpack happens to be alpha-safe only
 *           because luminance forces A=1 -- pin it)
 *
 * Build and run on the blade (X must be UP):
 *   gcc -O2 -Wall -Wextra -std=c99 -o glwcla glwcla.c -lGL -lX11 -lm
 *   cd /root/mesa && meson devenv -C b-wildcat \
 *      env WILDCAT_NATIVE=1 DISPLAY=:1 /root/wildcat/probe/glwcla
 */
#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TOL		8

static int failures;
static unsigned W, H;

static void check(int ok, const char *what)
{
	printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what);
	if (!ok)
		failures++;
}

static void expect_rgba(int x, int y, unsigned r, unsigned g, unsigned b,
			unsigned a, const char *what)
{
	unsigned char px[4];
	char label[200];

	glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
	snprintf(label, sizeof(label),
		 "%s: (%d,%d) %u/%u/%u/A=%u, GL says %u/%u/%u/A=%u",
		 what, x, y, px[0], px[1], px[2], px[3], r, g, b, a);
	check(abs((int)px[0] - (int)r) <= TOL &&
	      abs((int)px[1] - (int)g) <= TOL &&
	      abs((int)px[2] - (int)b) <= TOL &&
	      abs((int)px[3] - (int)a) <= TOL, label);
}

static void run_arm(const char *name, GLenum ifmt, GLenum upload_fmt,
		    const unsigned char *texels, int expect_compressed,
		    const unsigned char expect[4][4])
{
	GLuint tex;
	GLint comp = -1;
	int i;
	static const int qx[4] = { 101, 103, 101, 103 };
	static const int qy[4] = { 101, 101, 103, 103 };
	char label[120];

	printf("\n-- %s arm --\n", name);
	glClear(GL_COLOR_BUFFER_BIT);
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	glTexImage2D(GL_TEXTURE_2D, 0, (GLint)ifmt, 2, 2, 0, upload_fmt,
		     GL_UNSIGNED_BYTE, texels);
	glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_COMPRESSED,
				 &comp);
	if (expect_compressed >= 0) {
		snprintf(label, sizeof(label),
			 "storage is %scompressed (GL_TEXTURE_COMPRESSED=%d)",
			 expect_compressed ? "" : "un", comp);
		check(comp == expect_compressed, label);
	}
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
	glEnable(GL_TEXTURE_2D);
	glBegin(GL_QUADS);
	glTexCoord2f(0, 0); glVertex2f(100, 100);
	glTexCoord2f(1, 0); glVertex2f(104, 100);
	glTexCoord2f(1, 1); glVertex2f(104, 104);
	glTexCoord2f(0, 1); glVertex2f(100, 104);
	glEnd();
	glFinish();
	glDisable(GL_TEXTURE_2D);
	for (i = 0; i < 4; i++) {
		snprintf(label, sizeof(label), "texel %d", i);
		expect_rgba(qx[i], qy[i], expect[i][0], expect[i][1],
			    expect[i][2], expect[i][3], label);
	}
	glDeleteTextures(1, &tex);
}

int main(void)
{
	static int attribs[] = {
		GLX_RGBA, GLX_DOUBLEBUFFER, GLX_ALPHA_SIZE, 8,
		GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8, None
	};
	/* row 0 first = texels 0,1 at t=0 (drawn at the quad's bottom). */
	static const unsigned char la_texels[] = {
		255, 0, 255, 128,
		255, 255, 255, 64,
	};
	static const unsigned char la_expect[4][4] = {
		{ 255, 255, 255, 0 }, { 255, 255, 255, 128 },
		{ 255, 255, 255, 255 }, { 255, 255, 255, 64 },
	};
	static const unsigned char l_texels[] = { 0, 64, 128, 255 };
	static const unsigned char l_expect[4][4] = {
		{ 0, 0, 0, 255 }, { 64, 64, 64, 255 },
		{ 128, 128, 128, 255 }, { 255, 255, 255, 255 },
	};
	Display *dpy;
	XVisualInfo *vi;
	GLXContext ctx;
	XSetWindowAttributes swa;
	Window win;
	const char *renderer;
	GLint alpha_bits = 0;
	int native;

	dpy = XOpenDisplay(NULL);
	if (!dpy) {
		fprintf(stderr, "glwcla: cannot open DISPLAY (X must be up)\n");
		return 1;
	}
	W = (unsigned)DisplayWidth(dpy, DefaultScreen(dpy));
	H = (unsigned)DisplayHeight(dpy, DefaultScreen(dpy));
	vi = glXChooseVisual(dpy, DefaultScreen(dpy), attribs);
	if (!vi) {
		fprintf(stderr, "glwcla: no double-buffered RGBA8+A8 visual\n");
		return 1;
	}
	ctx = glXCreateContext(dpy, vi, NULL, True);
	memset(&swa, 0, sizeof(swa));
	swa.colormap = XCreateColormap(dpy, RootWindow(dpy, vi->screen),
				       vi->visual, AllocNone);
	win = XCreateWindow(dpy, RootWindow(dpy, vi->screen), 0, 0, W, H, 0,
			    vi->depth, InputOutput, vi->visual, CWColormap,
			    &swa);
	XStoreName(dpy, win, "glwcla");
	XMapWindow(dpy, win);
	XSync(dpy, False);
	if (!ctx || !glXMakeCurrent(dpy, win, ctx)) {
		fprintf(stderr, "glwcla: context/make-current failed\n");
		return 1;
	}
	renderer = (const char *)glGetString(GL_RENDERER);
	glGetIntegerv(GL_ALPHA_BITS, &alpha_bits);
	printf("GL_RENDERER: %s\nwindow     : %ux%u, %d alpha bits\n",
	       renderer ? renderer : "(null)", W, H, alpha_bits);
	native = renderer && strstr(renderer, "native draw submission") != NULL;
	check(native, "the native draw path is installed");
	check(alpha_bits == 8, "the drawable has a readable alpha channel");
	if (!native || alpha_bits != 8) {
		printf("== FAIL: cannot measure ==\n");
		return 1;
	}

	glViewport(0, 0, (GLsizei)W, (GLsizei)H);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrtho(0.0, (double)W, 0.0, (double)H, -1.0, 1.0);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_BLEND);
	glClearColor(0.0f, 0.0f, 0.0f, 1.0f);

	run_arm("plain", GL_LUMINANCE8_ALPHA8, GL_LUMINANCE_ALPHA, la_texels,
		0, la_expect);
	run_arm("latc2", GL_COMPRESSED_LUMINANCE_ALPHA, GL_LUMINANCE_ALPHA,
		la_texels, 1, la_expect);
	run_arm("latc1", GL_COMPRESSED_LUMINANCE, GL_LUMINANCE, l_texels,
		1, l_expect);
	glXSwapBuffers(dpy, win);

	printf(failures ? "== FAIL: %d failure(s) ==\n"
			: "== PASS: %d failure(s) ==\n", failures);
	glXMakeCurrent(dpy, None, NULL);
	glXDestroyContext(dpy, ctx);
	XDestroyWindow(dpy, win);
	XFree(vi);
	XCloseDisplay(dpy);
	return failures ? 1 : 0;
}
