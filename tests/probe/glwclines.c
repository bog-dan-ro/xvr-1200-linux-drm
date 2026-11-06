// SPDX-License-Identifier: MIT
/*
 * glwclines -- GL_POINTS, GL_LINES, GL_LINE_STRIP and GL_LINE_LOOP on the
 * geometry engine (handoff 02 task 4), against the draw module's path.
 *
 * The Mesa driver now hands unlit points and lines to the engine in object
 * space -- the transform, the near-plane clip and the viewport are the
 * engine's -- and sends line strips and loops under their own begin headers
 * (ABI 1.109: 0x62813321, 0x62812321).  WILDCAT_HWTL_POINTS_LINES=0 leaves
 * every one of them to the draw module, which transforms and clips on the
 * CPU and sends window-space independent points and lines to the same
 * rasterizer.  This probe draws one scene in regions, reads every region back
 * and prints a hash per region; the two runs must agree region for region.
 * Positions are generic (no vertex on a pixel-grid line or centre), so a
 * last-bit difference between the host's and the engine's transform cannot
 * move a rasterization decision.
 *
 *   points    size 1 and 3, float RGBA colours
 *   wpoints   size 4 and 5
 *   lines     40 independent lines, width 1
 *   wide      widths 2 and 3
 *   smooth    antialiased lines, blended
 *   stipple   stippled GL_LINES (the Cougar's per-segment counter)
 *   strip     a 13-vertex strip and a 9-vertex loop
 *   big       a 1201-vertex strip and a 1101-vertex loop (cut into packets,
 *             the loop closed by its last strip); the loop's colours are
 *             GL_UNSIGNED_SHORT, which the general packer serves
 *   indexed   glDrawElements: lines (ushort), a strip (uint), points (ubyte)
 *   tex       textured lines and points (8x8 checker, NEAREST, MODULATE),
 *             then the same through a texture matrix
 *   ubyte     GL_UNSIGNED_BYTE colours, 2D positions
 *   imm       glBegin(GL_LINES / LINE_STRIP / LINE_LOOP / POINTS)
 *   persp     a perspective viewport: lines through the near plane, points
 *             in front of, inside and behind it (size 1: a wide point in a
 *             viewport smaller than the window keeps the draw module)
 *   offscreen lines ending far outside a scissored sub-viewport (the engine
 *             path cuts them at the viewport, the draw module clips them),
 *             and wide points straddling its edge (the draw module's)
 *   controls  draws both runs keep on the draw module: GL_FLAT lines with a
 *             colour per vertex, a smooth point, a stippled strip; and a
 *             GL_FLAT constant-colour line and GL_FLAT points, which the
 *             engine takes
 *   fog       fogged lines and points (informational hash: the draw module
 *             cannot fog, so the control run diverts them to softpipe).
 *             Checked instead against GL's linear fog at sampled pixels,
 *             within 3/255, and drawn LAST so a divert cannot move the
 *             other regions.
 *
 * The two paths cannot be bit-identical, and the reason is the reference's:
 * the draw module's path converts window y back to NDC through 1/768, which
 * is inexact, while the engine path's folded transform is exact for the full
 * window -- so a rasterization decision that sits within an ulp of a tie can
 * go either way (measured: one pixel in 17000 on the 1201-vertex strip, and
 * four antialiased pixels at most 12 levels apart).  wc3dline proves the
 * native classes exact against the list for identical vertices.  So the
 * native run is compared with the control run's pixels, not its hashes:
 *
 *   GLWC_DUMP=<dir>        write each region's RGBA bytes to <dir>/<name>.rgba
 *   GLWC_REFERENCE=<dir>   compare each compared region with <dir>/<name>.rgba:
 *                          at most 1 + lit/5000 pixels may differ by more than
 *                          16 levels in a channel, and 1 + lit/100 at all
 *
 * PASS means every compared region drew something, the fog samples agree
 * and, with GLWC_REFERENCE, every region is inside that budget; the gate also
 * requires the native run's census to report point and line draws on the
 * engine, and the control run's to report none.
 *
 * glwclines -b <seconds> is a benchmark instead: a perspective frame of 4000
 * independent lines, four 1000-vertex strips, a 1000-vertex loop and 4000
 * points from float arrays, glFinish per frame, three repetitions of the same
 * rotation; it prints the median wall and process-CPU ms/frame.  Run it beside WILDCAT_HWTL_POINTS_LINES=0, interleaved.
 *
 * Build and run on the blade (X must be UP):
 *   gcc -O2 -Wall -Wextra -std=c99 -o glwclines glwclines.c -lGL -lX11 -lm
 *   cd /root/mesa && meson devenv -C b-wildcat \
 *      env WILDCAT_NATIVE=1 DISPLAY=:1 /root/wildcat/probe/glwclines
 */
#define _GNU_SOURCE
#include <time.h>
#include <GL/gl.h>
#include <GL/glext.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
static unsigned W, H;
static uint32_t seed = 0x2545f491u;

static void check(int ok, const char *what)
{
	printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what);
	if (!ok)
		failures++;
}

/* A deterministic generic fraction in [0, 1): never a multiple of 1/64. */
static float rnd(void)
{
	seed = seed * 1664525u + 1013904223u;
	return ((float)(seed >> 8) + 0.371f) / 16777216.0f;
}

static void affine(float x, float y, float *c)
{
	c[0] = 0.1f + 0.8f * (x / 1024.0f);
	c[1] = 0.1f + 0.8f * (y / 768.0f);
	c[2] = 0.9f - 0.4f * (x / 1024.0f) - 0.4f * (y / 768.0f);
	c[3] = 1.0f;
}

struct region {
	const char *name;
	int x, y, w, h;
	int compared;
};

/* The reference comparison (see the file comment). */
static void compare_reference(const char *name, const unsigned char *px,
			      int w, int h, unsigned lit)
{
	const char *dir = getenv("GLWC_REFERENCE");
	unsigned char *ref;
	unsigned hard = 0, soft = 0, worst = 0;
	int i, first = -1;
	char path[512], label[640];
	FILE *f;

	if (!dir)
		return;
	ref = malloc((size_t)w * h * 4);
	snprintf(path, sizeof(path), "%s/%s.rgba", dir, name);
	f = fopen(path, "rb");
	if (!f || fread(ref, 4, (size_t)w * h, f) != (size_t)w * h) {
		snprintf(label, sizeof(label), "%s: reference %s readable", name,
			 path);
		check(0, label);
		if (f)
			fclose(f);
		free(ref);
		return;
	}
	fclose(f);
	for (i = 0; i < w * h; i++) {
		unsigned d = 0;
		int k;

		for (k = 0; k < 3; k++) {
			int e = abs((int)px[i * 4 + k] - (int)ref[i * 4 + k]);

			if ((unsigned)e > d)
				d = (unsigned)e;
		}
		if (d) {
			soft++;
			if (first < 0)
				first = i;
		}
		if (d > 16)
			hard++;
		if (d > worst)
			worst = d;
	}
	snprintf(label, sizeof(label),
		 "%s: %u pixels differ from the draw module (%u by more than 16 "
		 "levels, worst %u); budget %u and %u", name, soft, hard, worst,
		 1 + lit / 100, 1 + lit / 5000);
	check(soft <= 1 + lit / 100 && hard <= 1 + lit / 5000, label);
	if (first >= 0)
		printf("    first at region offset (%d,%d)\n", first % w,
		       first / w);
	free(ref);
}

/* GLWC_DUMP=<dir> also writes each region's RGBA bytes to <dir>/<name>.rgba,
 * so two runs' regions can be compared pixel by pixel. */
static uint64_t hash_rect(int x, int y, int w, int h, unsigned *lit,
			  const char *name, int compared)
{
	unsigned char *px = malloc((size_t)w * h * 4);
	uint64_t hs = 1469598103934665603ull;
	const char *dir = getenv("GLWC_DUMP");
	int i;

	glReadPixels(x, y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
	if (dir && name) {
		char path[512];
		FILE *f;

		snprintf(path, sizeof(path), "%s/%s.rgba", dir, name);
		f = fopen(path, "wb");
		if (f) {
			fwrite(px, 4, (size_t)w * h, f);
			fclose(f);
		}
	}
	*lit = 0;
	for (i = 0; i < w * h; i++) {
		int k;

		if (px[i * 4] | px[i * 4 + 1] | px[i * 4 + 2])
			(*lit)++;
		for (k = 0; k < 3; k++) {
			hs ^= px[i * 4 + k];
			hs *= 1099511628211ull;
		}
	}
	if (name && compared)
		compare_reference(name, px, w, h, *lit);
	free(px);
	return hs;
}

static float v[4096 * 3], c[4096 * 4], t[4096 * 2];

static void put(int n, float x, float y)
{
	v[n * 3] = x;
	v[n * 3 + 1] = y;
	v[n * 3 + 2] = 0.0f;
	affine(x, y, &c[n * 4]);
}

/* n generic positions inside [x0+4, x0+w-4) x [y0+4, y0+h-4). */
static void scatter(int n, float x0, float y0, float w, float h)
{
	int i;

	for (i = 0; i < n; i++)
		put(i, x0 + 4.0f + (w - 8.0f) * rnd(),
		    y0 + 4.0f + (h - 8.0f) * rnd());
}

/* A polyline of n vertices across the box, wobbling in y. */
static void polyline(int n, float x0, float y0, float w, float h)
{
	int i;

	for (i = 0; i < n; i++) {
		float s = (float)i / (float)(n - 1);
		float wob = 0.5f + 0.45f * sinf(0.9f * (float)i + 0.3f) *
					   (0.6f + 0.4f * rnd());

		put(i, x0 + 6.0f + (w - 12.0f) * s + 0.21f * rnd(),
		    y0 + 6.0f + (h - 12.0f) * wob);
	}
}

/* A closed outline of n vertices round an ellipse. */
static void outline(int n, float cx, float cy, float rx, float ry)
{
	int i;

	for (i = 0; i < n; i++) {
		float a = 6.2831853f * ((float)i + 0.173f) / (float)n;
		float r = (i & 1) ? 1.0f : 0.63f + 0.2f * rnd();

		put(i, cx + rx * r * cosf(a), cy + ry * r * sinf(a));
	}
}

static void draw_arrays(GLenum mode, int first, int n)
{
	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_COLOR_ARRAY);
	glVertexPointer(3, GL_FLOAT, 0, v);
	glColorPointer(4, GL_FLOAT, 0, c);
	glDrawArrays(mode, first, n);
	glDisableClientState(GL_COLOR_ARRAY);
	glDisableClientState(GL_VERTEX_ARRAY);
}

static GLuint checker_texture(void)
{
	unsigned char px[8 * 8 * 4];
	GLuint tex;
	int i;

	for (i = 0; i < 64; i++) {
		unsigned char on = ((i % 8) ^ (i / 8)) & 1 ? 255 : 96;

		px[i * 4] = on;
		px[i * 4 + 1] = on;
		px[i * 4 + 2] = 255;
		px[i * 4 + 3] = 255;
	}
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 8, 8, 0, GL_RGBA,
		     GL_UNSIGNED_BYTE, px);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
	return tex;
}

/* GL's linear fog of `col` toward `fog` at eye distance d (start 0, end 1),
 * against the pixel read at (x, y).  The engine fogs per vertex and the
 * rasterizer interpolates (docs/09-geometry-engine.md section 9.15.4), which
 * GL allows; along these lines the distance is affine in x, so per vertex and
 * per fragment agree. */
static int fog_sample(int x, int y, const float *col, const float *fog,
		      float d, const char *what)
{
	unsigned char px[4];
	float f = 1.0f - d;
	int k, ok = 1;
	char label[200];

	glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
	for (k = 0; k < 3; k++) {
		float want = (f * col[k] + (1.0f - f) * fog[k]) * 255.0f;

		if (fabsf((float)px[k] - want) > 3.0f)
			ok = 0;
	}
	snprintf(label, sizeof(label),
		 "fog %s at (%d,%d): %u %u %u, GL wants %.0f %.0f %.0f", what,
		 x, y, px[0], px[1], px[2],
		 (f * col[0] + (1.0f - f) * fog[0]) * 255.0f,
		 (f * col[1] + (1.0f - f) * fog[1]) * 255.0f,
		 (f * col[2] + (1.0f - f) * fog[2]) * 255.0f);
	check(ok, label);
	return ok;
}

static double now_s(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static double cpu_s(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static int cmp_double(const void *a, const void *b)
{
	double x = *(const double *)a, y = *(const double *)b;

	return x < y ? -1 : x > y;
}

/* The -b benchmark (see the file comment). */
static int bench(Display *dpy, double seconds)
{
	static float bv[8000 * 3], bc[8000 * 4];
	double ms[3], cpu[3];
	int i, rep;

	(void)dpy;
	for (i = 0; i < 8000; i++) {
		float a = 0.0137f * (float)i, z = -2.0f - 6.0f * rnd();

		bv[i * 3] = (rnd() - 0.5f) * 1.6f * -z * cosf(a);
		bv[i * 3 + 1] = (rnd() - 0.5f) * 1.2f * -z;
		bv[i * 3 + 2] = z;
		bc[i * 4] = rnd();
		bc[i * 4 + 1] = rnd();
		bc[i * 4 + 2] = rnd();
		bc[i * 4 + 3] = 1.0f;
	}
	glViewport(0, 0, (GLsizei)W, (GLsizei)H);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glFrustum(-0.5, 0.5, -0.375, 0.375, 1.0, 50.0);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_COLOR_ARRAY);
	glVertexPointer(3, GL_FLOAT, 0, bv);
	glColorPointer(4, GL_FLOAT, 0, bc);
	for (rep = 0; rep < 3; rep++) {
		double t0 = now_s(), c0 = cpu_s(), t;
		unsigned frames = 0;

		/* Every repetition walks the same angles. */
		glLoadIdentity();
		do {
			glClear(GL_COLOR_BUFFER_BIT);
			glRotatef(0.3f, 0.0f, 1.0f, 0.0f);
			glDrawArrays(GL_LINES, 0, 4000);
			for (i = 0; i < 4; i++)
				glDrawArrays(GL_LINE_STRIP, 4000 + 1000 * i, 1000);
			glDrawArrays(GL_LINE_LOOP, 3000, 1000);
			glDrawArrays(GL_POINTS, 4000, 4000);
			glFinish();
			frames++;
			t = now_s() - t0;
		} while (t < seconds);
		ms[rep] = t * 1000.0 / (double)frames;
		cpu[rep] = (cpu_s() - c0) * 1000.0 / (double)frames;
		printf("bench rep %d: %u frames, %.3f ms/frame, %.3f CPU ms/frame\n",
		       rep, frames, ms[rep], cpu[rep]);
	}
	qsort(ms, 3, sizeof(ms[0]), cmp_double);
	qsort(cpu, 3, sizeof(cpu[0]), cmp_double);
	printf("bench median %.3f ms/frame (spread %.3f), %.3f CPU ms/frame "
	       "(spread %.3f)\n", ms[1], ms[2] - ms[0], cpu[1],
	       cpu[2] - cpu[0]);
	return 0;
}

int main(int argc, char **argv)
{
	static int attribs[] = {
		GLX_RGBA, GLX_DOUBLEBUFFER, GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8,
		GLX_BLUE_SIZE, 8, GLX_DEPTH_SIZE, 16, None
	};
	static const struct region regions[] = {
		{ "points", 10, 10, 240, 160, 1 },
		{ "wpoints", 260, 10, 240, 160, 1 },
		{ "lines", 510, 10, 240, 160, 1 },
		{ "wide", 760, 10, 240, 160, 1 },
		{ "smooth", 10, 190, 240, 160, 1 },
		{ "stipple", 260, 190, 240, 160, 1 },
		{ "strip", 510, 190, 240, 160, 1 },
		{ "big", 760, 190, 240, 160, 1 },
		{ "indexed", 10, 370, 240, 160, 1 },
		{ "tex", 260, 370, 240, 160, 1 },
		{ "ubyte", 510, 370, 240, 160, 1 },
		{ "imm", 760, 370, 240, 160, 1 },
		{ "persp", 10, 550, 240, 160, 1 },
		{ "offscreen", 260, 550, 240, 160, 1 },
		{ "controls", 510, 550, 240, 160, 1 },
		{ "fog", 760, 550, 240, 160, 0 },
	};
	Display *dpy;
	XVisualInfo *vi;
	GLXContext ctx;
	XSetWindowAttributes swa;
	Window win;
	const char *renderer;
	GLuint tex0;
	unsigned r;
	int i, n, native;

	dpy = XOpenDisplay(NULL);
	if (!dpy) {
		fprintf(stderr, "glwclines: cannot open DISPLAY (X must be up)\n");
		return 1;
	}
	W = (unsigned)DisplayWidth(dpy, DefaultScreen(dpy));
	H = (unsigned)DisplayHeight(dpy, DefaultScreen(dpy));
	vi = glXChooseVisual(dpy, DefaultScreen(dpy), attribs);
	if (!vi) {
		fprintf(stderr, "glwclines: no double-buffered RGB8 visual\n");
		return 1;
	}
	ctx = glXCreateContext(dpy, vi, NULL, True);
	memset(&swa, 0, sizeof(swa));
	swa.colormap = XCreateColormap(dpy, RootWindow(dpy, vi->screen),
				       vi->visual, AllocNone);
	win = XCreateWindow(dpy, RootWindow(dpy, vi->screen), 0, 0, W, H, 0,
			    vi->depth, InputOutput, vi->visual, CWColormap,
			    &swa);
	XStoreName(dpy, win, "glwclines");
	XMapWindow(dpy, win);
	XSync(dpy, False);
	if (!ctx || !glXMakeCurrent(dpy, win, ctx)) {
		fprintf(stderr, "glwclines: context/make-current failed\n");
		return 1;
	}
	renderer = (const char *)glGetString(GL_RENDERER);
	printf("GL_RENDERER: %s\nwindow     : %ux%u\n",
	       renderer ? renderer : "(null)", W, H);
	native = renderer && strstr(renderer, "native draw submission") != NULL;
	check(native, "the native draw path is installed");
	if (!native || W < 1010 || H < 720) {
		printf("== FAIL: cannot measure ==\n");
		return 1;
	}

	if (argc > 2 && !strcmp(argv[1], "-b"))
		return bench(dpy, atof(argv[2]));

	glViewport(0, 0, (GLsizei)W, (GLsizei)H);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrtho(0.0, (double)W, 0.0, (double)H, -1.0, 1.0);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_DITHER);
	glShadeModel(GL_SMOOTH);
	glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
	glClear(GL_COLOR_BUFFER_BIT);

	/* points: size 1 and 3 */
	scatter(200, 10, 10, 240, 80);
	draw_arrays(GL_POINTS, 0, 200);
	glPointSize(3.0f);
	scatter(60, 10, 90, 240, 80);
	draw_arrays(GL_POINTS, 0, 60);

	/* wpoints: size 4 and 5 */
	glPointSize(4.0f);
	scatter(30, 260, 10, 240, 80);
	draw_arrays(GL_POINTS, 0, 30);
	glPointSize(5.0f);
	scatter(30, 260, 90, 240, 80);
	draw_arrays(GL_POINTS, 0, 30);
	glPointSize(1.0f);

	/* lines */
	scatter(80, 510, 10, 240, 160);
	draw_arrays(GL_LINES, 0, 80);

	/* wide */
	glLineWidth(2.0f);
	scatter(20, 760, 10, 240, 80);
	draw_arrays(GL_LINES, 0, 20);
	glLineWidth(3.0f);
	scatter(20, 760, 90, 240, 80);
	draw_arrays(GL_LINES, 0, 20);
	glLineWidth(1.0f);

	/* smooth */
	glEnable(GL_LINE_SMOOTH);
	glEnable(GL_BLEND);
	glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	scatter(40, 10, 190, 240, 160);
	draw_arrays(GL_LINES, 0, 40);
	glDisable(GL_BLEND);
	glDisable(GL_LINE_SMOOTH);

	/* stipple */
	glEnable(GL_LINE_STIPPLE);
	glLineStipple(2, 0x0f3f);
	scatter(40, 260, 190, 240, 160);
	draw_arrays(GL_LINES, 0, 40);
	glDisable(GL_LINE_STIPPLE);

	/* strip */
	polyline(13, 510, 190, 240, 80);
	draw_arrays(GL_LINE_STRIP, 0, 13);
	outline(9, 630, 310, 110, 35);
	draw_arrays(GL_LINE_LOOP, 0, 9);

	/* big: a strip on float colours, a loop on GL_UNSIGNED_SHORT ones */
	polyline(1201, 760, 190, 240, 80);
	draw_arrays(GL_LINE_STRIP, 0, 1201);
	{
		static GLushort cs[4096 * 4];

		outline(1101, 880, 310, 110, 35);
		for (i = 0; i < 1101 * 4; i++)
			cs[i] = (GLushort)(c[i] * 65535.0f + 0.5f);
		glEnableClientState(GL_VERTEX_ARRAY);
		glEnableClientState(GL_COLOR_ARRAY);
		glVertexPointer(3, GL_FLOAT, 0, v);
		glColorPointer(4, GL_UNSIGNED_SHORT, 0, cs);
		glDrawArrays(GL_LINE_LOOP, 0, 1101);
		glDisableClientState(GL_COLOR_ARRAY);
		glDisableClientState(GL_VERTEX_ARRAY);
	}

	/* indexed: the arrays stored back to front */
	{
		static float sv[256 * 3], sc[256 * 4];
		GLushort us[256];
		GLuint ui[256];
		GLubyte ub[256];
		int k;

		scatter(40, 10, 370, 240, 60);
		for (k = 0; k < 40; k++) {
			memcpy(&sv[(39 - k) * 3], &v[k * 3], 3 * sizeof(float));
			memcpy(&sc[(39 - k) * 4], &c[k * 4], 4 * sizeof(float));
			us[k] = (GLushort)(39 - k);
		}
		glEnableClientState(GL_VERTEX_ARRAY);
		glEnableClientState(GL_COLOR_ARRAY);
		glVertexPointer(3, GL_FLOAT, 0, sv);
		glColorPointer(4, GL_FLOAT, 0, sc);
		glDrawElements(GL_LINES, 40, GL_UNSIGNED_SHORT, us);
		polyline(15, 10, 430, 240, 50);
		for (k = 0; k < 15; k++) {
			memcpy(&sv[(14 - k) * 3], &v[k * 3], 3 * sizeof(float));
			memcpy(&sc[(14 - k) * 4], &c[k * 4], 4 * sizeof(float));
			ui[k] = (GLuint)(14 - k);
		}
		glDrawElements(GL_LINE_STRIP, 15, GL_UNSIGNED_INT, ui);
		scatter(50, 10, 480, 240, 50);
		for (k = 0; k < 50; k++) {
			memcpy(&sv[(49 - k) * 3], &v[k * 3], 3 * sizeof(float));
			memcpy(&sc[(49 - k) * 4], &c[k * 4], 4 * sizeof(float));
			ub[k] = (GLubyte)(49 - k);
		}
		glPointSize(3.0f);
		glDrawElements(GL_POINTS, 50, GL_UNSIGNED_BYTE, ub);
		glPointSize(1.0f);
		glDisableClientState(GL_COLOR_ARRAY);
		glDisableClientState(GL_VERTEX_ARRAY);
	}

	/* tex: identity coordinates (the fast packer), then through a texture
	 * matrix (the general packer) */
	tex0 = checker_texture();
	glEnable(GL_TEXTURE_2D);
	glEnableClientState(GL_TEXTURE_COORD_ARRAY);
	glTexCoordPointer(2, GL_FLOAT, 0, t);
	for (i = 0; i < 2; i++) {
		int k;

		glLineWidth(2.0f);
		scatter(30, 260, 370 + 80 * i, 240, 50);
		for (k = 0; k < 30; k++) {
			t[k * 2] = (v[k * 3] - 260.0f) / 24.0f;
			t[k * 2 + 1] = (v[k * 3 + 1] - 370.0f) / 16.0f;
		}
		if (i) {
			glMatrixMode(GL_TEXTURE);
			glLoadIdentity();
			glScalef(1.5f, 0.75f, 1.0f);
			glTranslatef(0.125f, 0.25f, 0.0f);
		}
		draw_arrays(GL_LINES, 0, 30);
		glPointSize(4.0f);
		scatter(20, 260, 420 + 80 * i, 240, 26);
		for (k = 0; k < 20; k++) {
			t[k * 2] = (v[k * 3] - 260.0f) / 24.0f;
			t[k * 2 + 1] = (v[k * 3 + 1] - 370.0f) / 16.0f;
		}
		draw_arrays(GL_POINTS, 0, 20);
		glPointSize(1.0f);
		glLineWidth(1.0f);
		if (i) {
			glLoadIdentity();
			glMatrixMode(GL_MODELVIEW);
		}
	}
	glDisableClientState(GL_TEXTURE_COORD_ARRAY);
	glDisable(GL_TEXTURE_2D);

	/* ubyte colours, 2D positions */
	{
		static unsigned char cb[256 * 4];
		static float v2[256 * 2];
		int k, which;

		for (which = 0; which < 2; which++) {
			n = which ? 40 : 60;
			scatter(n, 510, 370 + 80 * which, 240, 80);
			for (k = 0; k < n; k++) {
				v2[k * 2] = v[k * 3];
				v2[k * 2 + 1] = v[k * 3 + 1];
			}
			for (k = 0; k < n * 4; k++)
				cb[k] = (unsigned char)(c[k] * 255.0f + 0.5f);
			glEnableClientState(GL_VERTEX_ARRAY);
			glEnableClientState(GL_COLOR_ARRAY);
			glVertexPointer(2, GL_FLOAT, 0, v2);
			glColorPointer(4, GL_UNSIGNED_BYTE, 0, cb);
			if (which)
				glPointSize(2.0f);
			glDrawArrays(which ? GL_POINTS : GL_LINES, 0, n);
			glPointSize(1.0f);
			glDisableClientState(GL_COLOR_ARRAY);
			glDisableClientState(GL_VERTEX_ARRAY);
		}
	}

	/* imm */
	{
		static const GLenum modes[4] = {
			GL_LINES, GL_LINE_STRIP, GL_LINE_LOOP, GL_POINTS
		};
		int m;

		for (m = 0; m < 4; m++) {
			if (m == 2)
				outline(10, 820, 370 + 40 * m + 20, 50, 16);
			else
				polyline(12, 760, 370 + 40 * m, 240, 40);
			glBegin(modes[m]);
			for (i = 0; i < (m == 2 ? 10 : 12); i++) {
				glColor4fv(&c[i * 4]);
				glVertex3fv(&v[i * 3]);
			}
			glEnd();
		}
	}

	/*
	 * persp: the region as its own viewport, a frustum with near 0.5.  Lines
	 * from in front of the eye to behind it (the engine cuts them at the
	 * near plane), points in front, inside the near plane and behind the eye
	 * (only the first may draw), one constant colour each.
	 */
	glEnable(GL_SCISSOR_TEST);
	glScissor(10, 550, 240, 160);
	glViewport(10, 550, 240, 160);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glFrustum(-0.5, 0.5, -0.333, 0.333, 0.5, 20.0);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glColor3f(0.9f, 0.7f, 0.2f);
	glBegin(GL_LINES);
	for (i = 0; i < 12; i++) {
		float a = 0.53f * (float)i + 0.11f;

		glVertex3f(0.31f * cosf(a), 0.21f * sinf(a), -1.7f - 0.1f * rnd());
		glVertex3f(-7.1f * cosf(a + 0.4f), -5.3f * sinf(a + 0.3f),
			   1.3f + rnd());
	}
	glEnd();
	/* Size 1: a wide point in a sub-viewport keeps the draw module (GL
	 * draws it past the viewport, the engine path's viewport cut would
	 * not), and this arm is about which points the engine discards. */
	glColor3f(0.3f, 0.9f, 0.8f);
	glBegin(GL_POINTS);
	for (i = 0; i < 24; i++) {
		float z = i % 3 == 0 ? -1.0f - 6.0f * rnd() :
			  i % 3 == 1 ? -0.1f - 0.3f * rnd() : 0.5f + 2.0f * rnd();

		glVertex3f((rnd() - 0.5f) * 0.8f * fabsf(z),
			   (rnd() - 0.5f) * 0.5f * fabsf(z), z);
	}
	glEnd();
	glColor3f(1.0f, 1.0f, 1.0f);

	/* offscreen: a sub-viewport, lines ending far outside it, wide points
	 * across its edge (the draw module's in both runs); the scissor keeps
	 * every pixel in the region */
	glScissor(260, 550, 240, 160);
	glViewport(300, 580, 160, 100);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrtho(0.0, 160.0, 0.0, 100.0, -1.0, 1.0);
	glMatrixMode(GL_MODELVIEW);
	scatter(16, 0, 0, 160, 100);
	for (i = 0; i < 16; i += 2) {
		v[(i + 1) * 3] = v[i * 3] + (i & 2 ? 4000.0f : -3500.0f) * rnd();
		v[(i + 1) * 3 + 1] = v[i * 3 + 1] + (i & 4 ? 2600.0f : -2900.0f) * rnd();
	}
	draw_arrays(GL_LINES, 0, 16);
	glPointSize(9.0f);
	put(0, 1.3f + 0.01f * rnd(), 50.2f);
	put(1, 158.7f, 30.3f + rnd());
	put(2, 80.4f + rnd(), 98.6f);
	put(3, 40.2f, 1.4f);
	draw_arrays(GL_POINTS, 0, 4);
	glPointSize(1.0f);
	glDisable(GL_SCISSOR_TEST);
	glViewport(0, 0, (GLsizei)W, (GLsizei)H);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrtho(0.0, (double)W, 0.0, (double)H, -1.0, 1.0);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();

	/* controls */
	glShadeModel(GL_FLAT);
	scatter(20, 510, 550, 240, 40);
	for (i = 0; i < 20; i++) {
		c[i * 4] = (float)((i * 37) % 11) / 10.0f;
		c[i * 4 + 1] = (float)((i * 53) % 7) / 6.0f;
		c[i * 4 + 2] = (float)((i * 29) % 5) / 4.0f;
	}
	draw_arrays(GL_LINES, 0, 20);		/* draw module: per-vertex */
	glPointSize(3.0f);
	scatter(20, 510, 590, 240, 30);
	for (i = 0; i < 20; i++)
		c[i * 4] = (float)((i * 37) % 11) / 10.0f;
	draw_arrays(GL_POINTS, 0, 20);		/* engine: one vertex each */
	glPointSize(1.0f);
	glColor3f(0.4f, 0.8f, 0.3f);
	glBegin(GL_LINE_STRIP);			/* engine: a constant colour */
	for (i = 0; i < 8; i++)
		glVertex2f(520.0f + 220.0f * rnd(), 622.0f + 26.0f * rnd());
	glEnd();
	glShadeModel(GL_SMOOTH);
	glEnable(GL_POINT_SMOOTH);		/* draw module */
	glEnable(GL_BLEND);
	glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	glPointSize(4.0f);
	glBegin(GL_POINTS);
	glColor3f(1.0f, 0.5f, 0.25f);
	glVertex2f(530.37f, 660.21f);
	glVertex2f(560.61f, 668.83f);
	glEnd();
	glPointSize(1.0f);
	glDisable(GL_BLEND);
	glDisable(GL_POINT_SMOOTH);
	glEnable(GL_LINE_STIPPLE);		/* draw module: a stippled strip */
	glLineStipple(1, 0x33ff);
	polyline(9, 590, 650, 160, 56);
	draw_arrays(GL_LINE_STRIP, 0, 9);
	glDisable(GL_LINE_STIPPLE);
	glColor3f(1.0f, 1.0f, 1.0f);

	/*
	 * fog, LAST: linear, start 0, end 1, fog colour (0.2, 0, 0.3).  The eye
	 * distance is -z under this ortho, made affine in x across the region:
	 * d = 0.8 (x - 770) / 220.  Horizontal constant-colour lines, so the
	 * expected colour at a sampled pixel is GL's formula at that x.
	 */
	{
		static const float fogc[4] = { 0.2f, 0.0f, 0.3f, 1.0f };
		static const float col[3] = { 0.9f, 0.85f, 0.1f };
		float y;

		glFogi(GL_FOG_MODE, GL_LINEAR);
		glFogf(GL_FOG_START, 0.0f);
		glFogf(GL_FOG_END, 1.0f);
		glFogfv(GL_FOG_COLOR, fogc);
		glEnable(GL_FOG);
		glColor3fv(col);
		glLineWidth(1.0f);
		glBegin(GL_LINES);
		for (y = 570.37f; y < 620.0f; y += 10.0f) {
			glVertex3f(770.13f, y, 0.0f);
			glVertex3f(990.29f, y, -0.8f * (990.29f - 770.0f) / 220.0f);
		}
		glEnd();
		glBegin(GL_LINE_STRIP);
		glVertex3f(770.13f, 640.37f, 0.0f);
		glVertex3f(880.21f, 640.37f, -0.8f * (880.21f - 770.0f) / 220.0f);
		glVertex3f(990.29f, 640.37f, -0.8f * (990.29f - 770.0f) / 220.0f);
		glEnd();
		glPointSize(3.0f);
		glBegin(GL_POINTS);
		for (i = 0; i < 5; i++) {
			float x = 780.5f + 50.0f * (float)i;

			glVertex3f(x, 680.5f, -0.8f * (x - 770.0f) / 220.0f);
		}
		glEnd();
		glPointSize(1.0f);
		glFinish();
		fog_sample(800, 570, col, fogc, 0.8f * (800.5f - 770.0f) / 220.0f,
			   "line near");
		fog_sample(950, 600, col, fogc, 0.8f * (950.5f - 770.0f) / 220.0f,
			   "line far");
		fog_sample(940, 640, col, fogc, 0.8f * (940.5f - 770.0f) / 220.0f,
			   "strip");
		for (i = 0; i < 5; i += 2) {
			float x = 780.5f + 50.0f * (float)i;

			fog_sample((int)x, 680, col, fogc,
				   0.8f * (x - 770.0f) / 220.0f, "point");
		}
		glDisable(GL_FOG);
	}
	glFinish();
	(void)tex0;

	for (r = 0; r < sizeof(regions) / sizeof(regions[0]); r++) {
		unsigned lit;
		/* Every region is dumped; the compared ones are also checked
		 * against GLWC_REFERENCE. */
		uint64_t hs = hash_rect(regions[r].x, regions[r].y,
					regions[r].w, regions[r].h, &lit,
					regions[r].name, regions[r].compared);
		char label[160];

		printf("region %-9s hash %016llx lit %u%s\n", regions[r].name,
		       (unsigned long long)hs, lit,
		       regions[r].compared ? "" : " (informational)");
		if (regions[r].compared) {
			snprintf(label, sizeof(label), "%s drew pixels",
				 regions[r].name);
			check(lit > 0, label);
		}
	}

	glXMakeCurrent(dpy, None, NULL);
	glXDestroyContext(dpy, ctx);
	XDestroyWindow(dpy, win);
	XCloseDisplay(dpy);
	printf(failures ? "== FAIL: %d failure(s) ==\n"
			: "== PASS: %d failure(s) ==\n", failures);
	return failures ? 1 : 0;
}
