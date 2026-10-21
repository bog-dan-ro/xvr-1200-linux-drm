// SPDX-License-Identifier: MIT
/*
 * glwcmip -- which mip level the engine samples, on one unit and on two
 * (ABI 1.94).
 *
 * Every level of every texture is one solid colour, so a pixel names the level
 * it came from.  A W x W quad with texture coordinates 0..1 over an S x S
 * texture minifies by S / W, and under GL_NEAREST_MIPMAP_NEAREST samples level
 * log2(S / W) exactly when that is a whole number.
 *
 *   - one unit: a 64x64 texture, GL_REPLACE, quads of 64, 32, 16, 8 and 4
 *     pixels -> levels 0..4 in the red channel;
 *   - two units: unit 0 REPLACE, unit 1 MODULATE, unit 0's level in red and
 *     unit 1's in green, the two textures of DIFFERENT sizes (64 and 128, then
 *     128 and 64) so the units must pick different levels for the same quad --
 *     each unit's chain and LOD are its own (C3FillTextureFrame@00026220 builds
 *     one frame per unit, each with its texture's chain).
 *
 *   - a 3D texture (ABI 1.95): 32x32x32, each level half in all three
 *     extents, r held at 0.5, quads of 32, 16, 8 and 4 pixels -> levels 0..3
 *     (__CGValidateTexture@001005f8 halves the depth of every level too).
 *
 *   - the LOD bias (ABI 1.96, GL_TEXTURE_LOD_BIAS_EXT per unit): a 64x64
 *     texture, quads whose own LOD is 1, 2 and 3, biases of +-1, +2, +-0.75
 *     and -2.25 moving the level GL picks; and two units at the same LOD
 *     with opposite biases.  The vendor packs the bias as an S4.4 into the
 *     target-mode word (__CG3ComputeLODBias@000f7082).
 *
 * Every check is exact.  A trilinear row (GL_LINEAR_MIPMAP_LINEAR halfway
 * between two levels) is printed for information only: the engine's LOD
 * arithmetic is not GL's to the last bit.  The census line says how many
 * two-unit draws went out with a chain on each unit.
 *
 * Build and run on the blade (X must be UP):
 *   gcc -O2 -Wall -Wextra -std=c99 -o glwcmip glwcmip.c -lGL -lX11 -lm
 *   /root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 DISPLAY=:1 \
 *      /root/wildcat/probe/glwcmip
 */
#define GL_GLEXT_PROTOTYPES
#include <GL/gl.h>
#include <GL/glext.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_LEVELS 8

static int failures;

/* The value a level carries in its unit's channel. */
static unsigned char level_value(unsigned level)
{
	return (unsigned char)(32u + 28u * level);
}

/* A size x size texture whose level k is `level_value(k)` in channel `chan`
 * and 255 in the others. */
static GLuint make_tex(unsigned size, unsigned chan)
{
	unsigned char *texels = malloc((size_t)size * size * 4u);
	GLuint tex;
	unsigned level, s, i;

	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	for (level = 0, s = size; s; level++, s >>= 1) {
		for (i = 0; i < s * s; i++) {
			memset(texels + i * 4u, 0xff, 4);
			texels[i * 4u + chan] = level_value(level);
		}
		glTexImage2D(GL_TEXTURE_2D, (GLint)level, GL_RGBA8, (GLsizei)s,
			     (GLsizei)s, 0, GL_RGBA, GL_UNSIGNED_BYTE, texels);
	}
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
			GL_NEAREST_MIPMAP_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	free(texels);
	return tex;
}

/* The same for a size^3 3D texture, every level in the red channel. */
static GLuint make_tex3d(unsigned size)
{
	unsigned char *texels = malloc((size_t)size * size * size * 4u);
	GLuint tex;
	unsigned level, s, i;

	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_3D, tex);
	for (level = 0, s = size; s; level++, s >>= 1) {
		for (i = 0; i < s * s * s; i++) {
			memset(texels + i * 4u, 0xff, 4);
			texels[i * 4u] = level_value(level);
		}
		glTexImage3D(GL_TEXTURE_3D, (GLint)level, GL_RGBA8, (GLsizei)s,
			     (GLsizei)s, (GLsizei)s, 0, GL_RGBA,
			     GL_UNSIGNED_BYTE, texels);
	}
	glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MIN_FILTER,
			GL_NEAREST_MIPMAP_NEAREST);
	glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	free(texels);
	return tex;
}

static void set_min_filter(GLenum unit, GLuint tex, GLenum filter)
{
	glActiveTexture(unit);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, (GLint)filter);
}

/* One quad at (x, y), w pixels, coordinates 0..t on both units. */
static void quad(float x, float y, float w, float t, int units)
{
	const float vx[4] = { x, x + w, x + w, x };
	const float vy[4] = { y, y, y + w, y + w };
	const float s[4] = { 0, t, t, 0 };
	const float u[4] = { 0, 0, t, t };
	unsigned k;

	glBegin(GL_QUADS);
	for (k = 0; k < 4; k++) {
		glMultiTexCoord2f(GL_TEXTURE0, s[k], u[k]);
		if (units > 1)
			glMultiTexCoord2f(GL_TEXTURE1, s[k], u[k]);
		glVertex2f(vx[k], vy[k]);
	}
	glEnd();
}

static void check(const char *what, int x, int y, const unsigned char want[3])
{
	unsigned char px[4];

	glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
	if (px[0] != want[0] || px[1] != want[1] || px[2] != want[2]) {
		failures++;
		printf("  [FAIL] %s: %02x %02x %02x, GL says %02x %02x %02x\n",
		       what, px[0], px[1], px[2], want[0], want[1], want[2]);
	} else {
		printf("  [ok]   %s: %02x %02x %02x\n", what, px[0], px[1],
		       px[2]);
	}
}

static void run_one(GLuint tex64)
{
	static const unsigned sizes[5] = { 64, 32, 16, 8, 4 };
	float x = 8.0f;
	unsigned i;

	glActiveTexture(GL_TEXTURE1);
	glDisable(GL_TEXTURE_2D);
	glActiveTexture(GL_TEXTURE0);
	glEnable(GL_TEXTURE_2D);
	glBindTexture(GL_TEXTURE_2D, tex64);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
	glClear(GL_COLOR_BUFFER_BIT);
	for (i = 0; i < 5; i++) {
		quad(x, 8.0f, (float)sizes[i], 1.0f, 1);
		x += (float)sizes[i] + 8.0f;
	}
	glFinish();
	printf("one unit, 64x64, GL_NEAREST_MIPMAP_NEAREST:\n");
	for (i = 0, x = 8.0f; i < 5; i++) {
		const unsigned char want[3] = { level_value(i), 0xff, 0xff };
		char what[64];

		snprintf(what, sizeof(what), "%2ux%-2u quad -> level %u",
			 sizes[i], sizes[i], i);
		check(what, (int)x + (int)sizes[i] / 2, 8 + (int)sizes[i] / 2,
		      want);
		x += (float)sizes[i] + 8.0f;
	}
}

static void run_two(GLuint tex0, unsigned size0, GLuint tex1, unsigned size1)
{
	static const unsigned sizes[4] = { 64, 32, 16, 8 };
	float x = 8.0f;
	unsigned i;

	glActiveTexture(GL_TEXTURE0);
	glEnable(GL_TEXTURE_2D);
	glBindTexture(GL_TEXTURE_2D, tex0);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
	glActiveTexture(GL_TEXTURE1);
	glEnable(GL_TEXTURE_2D);
	glBindTexture(GL_TEXTURE_2D, tex1);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
	glClear(GL_COLOR_BUFFER_BIT);
	for (i = 0; i < 4; i++) {
		quad(x, 8.0f, (float)sizes[i], 1.0f, 2);
		x += (float)sizes[i] + 8.0f;
	}
	glFinish();
	printf("two units, %ux%u REPLACE then %ux%u MODULATE:\n", size0, size0,
	       size1, size1);
	for (i = 0, x = 8.0f; i < 4; i++) {
		const unsigned l0 = (unsigned)lround(log2((double)size0 / sizes[i]));
		const unsigned l1 = (unsigned)lround(log2((double)size1 / sizes[i]));
		const unsigned char want[3] = {
			level_value(l0), level_value(l1), 0xff,
		};
		char what[80];

		snprintf(what, sizeof(what),
			 "%2ux%-2u quad -> unit 0 level %u, unit 1 level %u",
			 sizes[i], sizes[i], l0, l1);
		check(what, (int)x + (int)sizes[i] / 2, 8 + (int)sizes[i] / 2,
		      want);
		x += (float)sizes[i] + 8.0f;
	}
	glActiveTexture(GL_TEXTURE1);
	glDisable(GL_TEXTURE_2D);
	glActiveTexture(GL_TEXTURE0);
}

static void run_3d(GLuint tex)
{
	static const unsigned sizes[4] = { 32, 16, 8, 4 };
	float x = 8.0f;
	unsigned i, k;

	glActiveTexture(GL_TEXTURE1);
	glDisable(GL_TEXTURE_2D);
	glActiveTexture(GL_TEXTURE0);
	glDisable(GL_TEXTURE_2D);
	glEnable(GL_TEXTURE_3D);
	glBindTexture(GL_TEXTURE_3D, tex);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
	glClear(GL_COLOR_BUFFER_BIT);
	for (i = 0; i < 4; i++) {
		const float w = (float)sizes[i];
		const float vx[4] = { x, x + w, x + w, x };
		const float vy[4] = { 8.0f, 8.0f, 8.0f + w, 8.0f + w };
		const float s[4] = { 0, 1, 1, 0 };
		const float t[4] = { 0, 0, 1, 1 };

		glBegin(GL_QUADS);
		for (k = 0; k < 4; k++) {
			glTexCoord3f(s[k], t[k], 0.5f);
			glVertex2f(vx[k], vy[k]);
		}
		glEnd();
		x += w + 8.0f;
	}
	glFinish();
	printf("3D, 32x32x32, GL_NEAREST_MIPMAP_NEAREST:\n");
	for (i = 0, x = 8.0f; i < 4; i++) {
		const unsigned char want[3] = { level_value(i), 0xff, 0xff };
		char what[64];

		snprintf(what, sizeof(what), "%2ux%-2u quad -> level %u",
			 sizes[i], sizes[i], i);
		check(what, (int)x + (int)sizes[i] / 2, 8 + (int)sizes[i] / 2,
		      want);
		x += (float)sizes[i] + 8.0f;
	}
	glDisable(GL_TEXTURE_3D);
}

static void set_bias(GLenum unit, float bias)
{
	glActiveTexture(unit);
	glTexEnvf(GL_TEXTURE_FILTER_CONTROL_EXT, GL_TEXTURE_LOD_BIAS_EXT, bias);
}

/* GL 1.3 table 3.17's NEAREST_MIPMAP_NEAREST level for lambda > 0. */
static unsigned nearest_level(float lambda)
{
	return lambda <= 0.5f ? 0u : (unsigned)ceilf(lambda + 0.5f) - 1u;
}

static void run_bias(GLuint a64, GLuint b64)
{
	static const struct {
		unsigned size;
		float bias;
	} cases[6] = {
		{ 32, 1.0f }, { 32, -1.0f }, { 16, 2.0f },
		{ 32, 0.75f }, { 32, -0.75f }, { 8, -2.25f },
	};
	float x = 8.0f;
	unsigned i;

	glActiveTexture(GL_TEXTURE1);
	glDisable(GL_TEXTURE_2D);
	glActiveTexture(GL_TEXTURE0);
	glEnable(GL_TEXTURE_2D);
	glBindTexture(GL_TEXTURE_2D, a64);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
	glClear(GL_COLOR_BUFFER_BIT);
	for (i = 0; i < 6; i++) {
		set_bias(GL_TEXTURE0, cases[i].bias);
		quad(x, 8.0f, (float)cases[i].size, 1.0f, 1);
		x += (float)cases[i].size + 8.0f;
	}
	glFinish();
	printf("LOD bias, one unit, 64x64:\n");
	for (i = 0, x = 8.0f; i < 6; i++) {
		const float lambda = log2f(64.0f / (float)cases[i].size) +
				     cases[i].bias;
		const unsigned level = nearest_level(lambda);
		const unsigned char want[3] = { level_value(level), 0xff, 0xff };
		char what[80];

		snprintf(what, sizeof(what),
			 "%2ux%-2u quad, bias %+.2f -> level %u", cases[i].size,
			 cases[i].size, cases[i].bias, level);
		check(what, (int)x + (int)cases[i].size / 2,
		      8 + (int)cases[i].size / 2, want);
		x += (float)cases[i].size + 8.0f;
	}
	set_bias(GL_TEXTURE0, 0.0f);

	/* Two units at the same LOD, opposite biases. */
	glActiveTexture(GL_TEXTURE1);
	glEnable(GL_TEXTURE_2D);
	glBindTexture(GL_TEXTURE_2D, b64);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
	set_bias(GL_TEXTURE0, 1.0f);
	set_bias(GL_TEXTURE1, -1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	quad(8.0f, 8.0f, 32.0f, 1.0f, 2);
	glFinish();
	{
		const unsigned char want[3] = {
			level_value(2), level_value(0), 0xff,
		};

		printf("LOD bias, two units:\n");
		check("32x32 quad, unit 0 bias +1 -> level 2, unit 1 bias -1 -> level 0",
		      24, 24, want);
	}
	set_bias(GL_TEXTURE1, 0.0f);
	glDisable(GL_TEXTURE_2D);
	set_bias(GL_TEXTURE0, 0.0f);
}

/* Halfway between levels 1 and 2 of unit 0 and 2 and 3 of unit 1: shown, not
 * checked. */
static void show_trilinear(GLuint tex0, GLuint tex1)
{
	const float t = 0.70710678f;	/* 16-pixel quad, lambda 1.5 on 64 */
	unsigned char px[4];

	set_min_filter(GL_TEXTURE0, tex0, GL_LINEAR_MIPMAP_LINEAR);
	glEnable(GL_TEXTURE_2D);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
	set_min_filter(GL_TEXTURE1, tex1, GL_LINEAR_MIPMAP_LINEAR);
	glEnable(GL_TEXTURE_2D);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
	glClear(GL_COLOR_BUFFER_BIT);
	quad(8.0f, 8.0f, 16.0f, t, 2);
	glFinish();
	glReadPixels(16, 16, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
	printf("trilinear, lambda 1.5 / 2.5 (not checked): %02x %02x, GL "
	       "about %02x %02x\n", px[0], px[1],
	       (level_value(1) + level_value(2)) / 2,
	       (level_value(2) + level_value(3)) / 2);
	set_min_filter(GL_TEXTURE1, tex1, GL_NEAREST_MIPMAP_NEAREST);
	glDisable(GL_TEXTURE_2D);
	set_min_filter(GL_TEXTURE0, tex0, GL_NEAREST_MIPMAP_NEAREST);
}

int main(void)
{
	static int attribs[] = {
		GLX_RGBA, GLX_DOUBLEBUFFER, GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8,
		GLX_BLUE_SIZE, 8, None
	};
	XSetWindowAttributes swa;
	Display *dpy;
	XVisualInfo *vi;
	GLXContext ctx;
	Window win;
	const char *renderer;
	unsigned W, H;
	GLuint a64, a128, b64, b128, c32;

	dpy = XOpenDisplay(NULL);
	if (!dpy) {
		fprintf(stderr, "glwcmip: cannot open DISPLAY (X must be up)\n");
		return 1;
	}
	W = (unsigned)DisplayWidth(dpy, DefaultScreen(dpy));
	H = (unsigned)DisplayHeight(dpy, DefaultScreen(dpy));
	vi = glXChooseVisual(dpy, DefaultScreen(dpy), attribs);
	if (!vi) {
		fprintf(stderr, "glwcmip: no double-buffered RGB8 visual\n");
		return 1;
	}
	ctx = glXCreateContext(dpy, vi, NULL, True);
	memset(&swa, 0, sizeof(swa));
	swa.colormap = XCreateColormap(dpy, RootWindow(dpy, vi->screen),
				       vi->visual, AllocNone);
	win = XCreateWindow(dpy, RootWindow(dpy, vi->screen), 0, 0, W, H, 0,
			    vi->depth, InputOutput, vi->visual, CWColormap,
			    &swa);
	XStoreName(dpy, win, "glwcmip");
	XMapWindow(dpy, win);
	XSync(dpy, False);
	if (!ctx || !glXMakeCurrent(dpy, win, ctx)) {
		fprintf(stderr, "glwcmip: context/make-current failed\n");
		return 1;
	}
	renderer = (const char *)glGetString(GL_RENDERER);
	printf("GL_RENDERER: %s\nwindow     : %ux%u\n",
	       renderer ? renderer : "(null)", W, H);
	if (!renderer || !strstr(renderer, "native draw submission")) {
		printf("== FAIL: cannot measure (not the native path) ==\n");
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
	glClearColor(0.0f, 0.0f, 0.0f, 0.0f);

	a64 = make_tex(64, 0);
	a128 = make_tex(128, 0);
	b64 = make_tex(64, 1);
	b128 = make_tex(128, 1);
	c32 = make_tex3d(32);

	run_one(a64);
	glXSwapBuffers(dpy, win);
	run_two(a64, 64, b128, 128);
	glXSwapBuffers(dpy, win);
	run_two(a128, 128, b64, 64);
	glXSwapBuffers(dpy, win);
	show_trilinear(a64, b128);
	glXSwapBuffers(dpy, win);
	run_3d(c32);
	glXSwapBuffers(dpy, win);
	run_bias(a64, b64);

	printf(failures ? "== FAIL: %d failure(s) ==\n"
			: "== PASS: %d failure(s) ==\n", failures);
	glXMakeCurrent(dpy, None, NULL);
	glXDestroyContext(dpy, ctx);
	XDestroyWindow(dpy, win);
	XFree(vi);
	XCloseDisplay(dpy);
	return failures ? 1 : 0;
}
