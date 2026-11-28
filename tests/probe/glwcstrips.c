// SPDX-License-Identifier: MIT
/*
 * glwcstrips -- GL_TRIANGLE_STRIP and GL_TRIANGLE_FAN under their own begin
 * headers (ABI 1.108), against the same geometry as triangle lists.
 *
 * The Mesa driver sends a smooth, unlit strip or fan with at most one 2D
 * unit natively: the vendor's begin header (__TCBeginHeaders@00233a1c:
 * 0x61815342, 0x61816252) and the triangles' routine, N vertices instead of
 * 3(N - 2).  WILDCAT_NATIVE_STRIPS=1 sends them natively (off by default since 2026-11-28;
 * the lists otherwise).  This probe draws one scene in regions, reads every region back and
 * prints a hash per region; the two runs must agree region for region.
 * Colours are affine in x and y, so the order in which the engine walks a
 * triangle's corners cannot move an interpolated value.
 *
 *   strip    a 12-vertex strip, float RGBA colours, glDrawArrays
 *   fan      an 11-vertex fan, the same
 *   texfog   a strip textured (8x8 checker, NEAREST, MODULATE) and fogged
 *            (linear, factor varying across the region)
 *   cull     back-face culling: a CCW strip and fan left (kept), their CW
 *            twins right (culled)
 *   big      a 1201-vertex strip and a 1101-vertex fan: the driver must cut
 *            both into packets (510 / 511 at most)
 *   indexed  glDrawElements: a strip through GL_UNSIGNED_SHORT and a fan
 *            through GL_UNSIGNED_INT, over a shuffled vertex array
 *   first    glDrawArrays with first != 0, a strip and a fan
 *   ubyte    GL_UNSIGNED_BYTE colours: a 12-vertex strip (native) and a
 *            4-vertex fan (kept a packed list: the smaller payload)
 *   small    a 3-vertex strip and a 4-vertex fan, float colours
 *   imm      glBegin(GL_TRIANGLE_STRIP) and glBegin(GL_TRIANGLE_FAN)
 *   flat     GL_FLAT, a colour per vertex (lists in both runs today)
 *   twounit  two 2D units MODULATE (lists in both runs today)
 *   odd      a strip with non-affine colours (informational)
 *
 * PASS here means only that every compared region drew something and the
 * culled twins did not; the hashes are compared across the two runs, and the
 * gate requires the native run's census to report native strip/fan draws.
 *
 * Build and run on the blade (X must be UP):
 *   gcc -O2 -Wall -Wextra -std=c99 -o glwcstrips glwcstrips.c -lGL -lX11 -lm
 *   cd /root/mesa && meson devenv -C b-wildcat \
 *      env WILDCAT_NATIVE=1 DISPLAY=:1 /root/wildcat/probe/glwcstrips
 */
#define _GNU_SOURCE
#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
static unsigned W, H;

static void check(int ok, const char *what)
{
	printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what);
	if (!ok)
		failures++;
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

static uint64_t hash_rect(int x, int y, int w, int h, unsigned *lit)
{
	unsigned char *px = malloc((size_t)w * h * 4);
	uint64_t hs = 1469598103934665603ull;
	int i;

	glReadPixels(x, y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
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
	free(px);
	return hs;
}

static void put(float *v, float *c, int n, float x, float y)
{
	v[n * 3] = x;
	v[n * 3 + 1] = y;
	v[n * 3 + 2] = 0.0f;
	affine(x, y, &c[n * 4]);
}

/* A horizontal zigzag strip of n vertices over [x0,x0+w) x [y0,y0+h),
 * counter-clockwise (top vertex first) or clockwise. */
static int strip(float *v, float *c, int n, int ccw, float x0, float y0,
		 float w, float h)
{
	int i;

	/* Vertex pairs share a column: i / 2 of (n - 1) / 2 columns. */
	const int columns = (n - 1) / 2;

	for (i = 0; i < n; i++) {
		const int column = i / 2;
		float x = x0 + w * (float)column / (float)columns;
		int top = (i & 1) ? !ccw : ccw;

		put(v, c, i, x, top ? y0 + h : y0);
	}
	return n;
}

/* A fan of n vertices: the hub at (cx, cy) and n - 1 rim vertices over
 * `arc` radians, counter-clockwise or clockwise. */
static int fan(float *v, float *c, int n, int ccw, float cx, float cy,
	       float rx, float ry, float arc)
{
	int i;

	put(v, c, 0, cx, cy);
	for (i = 1; i < n; i++) {
		float a = arc * (float)(i - 1) / (float)(n - 2);

		if (!ccw)
			a = -a;
		put(v, c, i, cx + rx * cosf(a), cy + ry * sinf(a));
	}
	return n;
}

static void draw_arrays(GLenum mode, const float *v, const float *c,
			int first, int n)
{
	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_COLOR_ARRAY);
	glVertexPointer(3, GL_FLOAT, 0, v);
	glColorPointer(4, GL_FLOAT, 0, c);
	glDrawArrays(mode, first, n);
	glDisableClientState(GL_COLOR_ARRAY);
	glDisableClientState(GL_VERTEX_ARRAY);
}

static GLuint checker_texture(int variant)
{
	unsigned char px[8 * 8 * 4];
	GLuint tex;
	int i;

	for (i = 0; i < 64; i++) {
		unsigned char on = ((i % 8) ^ (i / 8)) & 1 ? 255 : 96;

		px[i * 4] = variant ? 255 : on;
		px[i * 4 + 1] = on;
		px[i * 4 + 2] = variant ? on : 255;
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

int main(void)
{
	static int attribs[] = {
		GLX_RGBA, GLX_DOUBLEBUFFER, GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8,
		GLX_BLUE_SIZE, 8, GLX_DEPTH_SIZE, 16, None
	};
	static float v[4096 * 3], c[4096 * 4], t[4096 * 2], t1[4096 * 2];
	static const struct region regions[] = {
		{ "strip", 10, 10, 240, 160, 1 },
		{ "fan", 260, 10, 240, 160, 1 },
		{ "texfog", 510, 10, 240, 160, 1 },
		{ "cull", 760, 10, 240, 160, 1 },
		{ "big", 10, 190, 490, 160, 1 },
		{ "indexed", 510, 190, 240, 160, 1 },
		{ "first", 760, 190, 240, 160, 1 },
		{ "ubyte", 10, 370, 240, 160, 1 },
		{ "small", 260, 370, 240, 160, 1 },
		{ "imm", 510, 370, 240, 160, 1 },
		{ "flat", 760, 370, 240, 160, 1 },
		{ "twounit", 10, 550, 240, 160, 1 },
		{ "odd", 260, 550, 240, 160, 0 },
	};
	Display *dpy;
	XVisualInfo *vi;
	GLXContext ctx;
	XSetWindowAttributes swa;
	Window win;
	const char *renderer;
	GLuint tex0, tex1;
	unsigned r;
	int n, i, native;

	dpy = XOpenDisplay(NULL);
	if (!dpy) {
		fprintf(stderr, "glwcstrips: cannot open DISPLAY (X must be up)\n");
		return 1;
	}
	W = (unsigned)DisplayWidth(dpy, DefaultScreen(dpy));
	H = (unsigned)DisplayHeight(dpy, DefaultScreen(dpy));
	vi = glXChooseVisual(dpy, DefaultScreen(dpy), attribs);
	if (!vi) {
		fprintf(stderr, "glwcstrips: no double-buffered RGB8 visual\n");
		return 1;
	}
	ctx = glXCreateContext(dpy, vi, NULL, True);
	memset(&swa, 0, sizeof(swa));
	swa.colormap = XCreateColormap(dpy, RootWindow(dpy, vi->screen),
				       vi->visual, AllocNone);
	win = XCreateWindow(dpy, RootWindow(dpy, vi->screen), 0, 0, W, H, 0,
			    vi->depth, InputOutput, vi->visual, CWColormap,
			    &swa);
	XStoreName(dpy, win, "glwcstrips");
	XMapWindow(dpy, win);
	XSync(dpy, False);
	if (!ctx || !glXMakeCurrent(dpy, win, ctx)) {
		fprintf(stderr, "glwcstrips: context/make-current failed\n");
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

	/* strip, fan */
	n = strip(v, c, 12, 1, 20, 20, 220, 140);
	draw_arrays(GL_TRIANGLE_STRIP, v, c, 0, n);
	n = fan(v, c, 11, 1, 380, 90, 110, 70, 4.5f);
	draw_arrays(GL_TRIANGLE_FAN, v, c, 0, n);

	/* texfog */
	tex0 = checker_texture(0);
	glEnable(GL_TEXTURE_2D);
	{
		static const float fogc[4] = { 0.2f, 0.0f, 0.3f, 1.0f };

		glFogi(GL_FOG_MODE, GL_LINEAR);
		glFogf(GL_FOG_START, 0.0f);
		glFogf(GL_FOG_END, 1.0f);
		glFogfv(GL_FOG_COLOR, fogc);
		glEnable(GL_FOG);
	}
	n = strip(v, c, 14, 1, 520, 20, 220, 140);
	for (i = 0; i < n; i++) {
		/* Eye distance 0..0.8 across x: fog factor 1..0.2. */
		v[i * 3 + 2] = -0.8f * (v[i * 3] - 520.0f) / 220.0f;
		t[i * 2] = (v[i * 3] - 520.0f) / 60.0f;
		t[i * 2 + 1] = (v[i * 3 + 1] - 20.0f) / 40.0f;
	}
	glEnableClientState(GL_TEXTURE_COORD_ARRAY);
	glTexCoordPointer(2, GL_FLOAT, 0, t);
	draw_arrays(GL_TRIANGLE_STRIP, v, c, 0, n);
	glDisableClientState(GL_TEXTURE_COORD_ARRAY);
	glDisable(GL_FOG);
	glDisable(GL_TEXTURE_2D);

	/* cull: CCW kept on the left, CW culled on the right (x >= 880) */
	glCullFace(GL_BACK);
	glFrontFace(GL_CCW);
	glEnable(GL_CULL_FACE);
	n = strip(v, c, 10, 1, 770, 20, 100, 60);
	draw_arrays(GL_TRIANGLE_STRIP, v, c, 0, n);
	n = fan(v, c, 9, 1, 820, 120, 45, 35, 4.0f);
	draw_arrays(GL_TRIANGLE_FAN, v, c, 0, n);
	n = strip(v, c, 10, 0, 890, 20, 100, 60);
	draw_arrays(GL_TRIANGLE_STRIP, v, c, 0, n);
	n = fan(v, c, 9, 0, 940, 120, 45, 35, 4.0f);
	draw_arrays(GL_TRIANGLE_FAN, v, c, 0, n);
	glDisable(GL_CULL_FACE);

	/* big: cut across packets */
	n = strip(v, c, 1201, 1, 20, 200, 230, 140);
	draw_arrays(GL_TRIANGLE_STRIP, v, c, 0, n);
	n = fan(v, c, 1101, 1, 375, 270, 115, 70, 6.0f);
	draw_arrays(GL_TRIANGLE_FAN, v, c, 0, n);

	/* indexed: the vertex array stored back to front */
	{
		static float sv[64 * 3], sc[64 * 4];
		GLushort us[64];
		GLuint ui[64];
		int k, ns, nf;

		ns = strip(v, c, 12, 1, 520, 200, 100, 140);
		for (k = 0; k < ns; k++) {
			memcpy(&sv[(ns - 1 - k) * 3], &v[k * 3], 3 * sizeof(float));
			memcpy(&sc[(ns - 1 - k) * 4], &c[k * 4], 4 * sizeof(float));
			us[k] = (GLushort)(ns - 1 - k);
		}
		glEnableClientState(GL_VERTEX_ARRAY);
		glEnableClientState(GL_COLOR_ARRAY);
		glVertexPointer(3, GL_FLOAT, 0, sv);
		glColorPointer(4, GL_FLOAT, 0, sc);
		glDrawElements(GL_TRIANGLE_STRIP, ns, GL_UNSIGNED_SHORT, us);
		nf = fan(v, c, 13, 1, 690, 270, 55, 65, 5.0f);
		for (k = 0; k < nf; k++) {
			memcpy(&sv[(nf - 1 - k) * 3], &v[k * 3], 3 * sizeof(float));
			memcpy(&sc[(nf - 1 - k) * 4], &c[k * 4], 4 * sizeof(float));
			ui[k] = (GLuint)(nf - 1 - k);
		}
		glDrawElements(GL_TRIANGLE_FAN, nf, GL_UNSIGNED_INT, ui);
		glDisableClientState(GL_COLOR_ARRAY);
		glDisableClientState(GL_VERTEX_ARRAY);
	}

	/* first: the shapes start five vertices into their arrays */
	n = strip(v + 5 * 3, c + 5 * 4, 12, 1, 770, 200, 100, 140);
	draw_arrays(GL_TRIANGLE_STRIP, v, c, 5, n);
	n = fan(v + 5 * 3, c + 5 * 4, 11, 1, 940, 270, 55, 65, 4.5f);
	draw_arrays(GL_TRIANGLE_FAN, v, c, 5, n);

	/* ubyte */
	{
		static unsigned char cb[64 * 4];
		int k, which;

		for (which = 0; which < 2; which++) {
			n = which ? fan(v, c, 4, 1, 190, 450, 50, 60, 2.5f)
				  : strip(v, c, 12, 1, 20, 380, 120, 140);
			for (k = 0; k < n * 4; k++)
				cb[k] = (unsigned char)(c[k] * 255.0f + 0.5f);
			glEnableClientState(GL_VERTEX_ARRAY);
			glEnableClientState(GL_COLOR_ARRAY);
			glVertexPointer(3, GL_FLOAT, 0, v);
			glColorPointer(4, GL_UNSIGNED_BYTE, 0, cb);
			glDrawArrays(which ? GL_TRIANGLE_FAN : GL_TRIANGLE_STRIP,
				     0, n);
			glDisableClientState(GL_COLOR_ARRAY);
			glDisableClientState(GL_VERTEX_ARRAY);
		}
	}

	/* small */
	n = strip(v, c, 3, 1, 270, 380, 90, 140);
	draw_arrays(GL_TRIANGLE_STRIP, v, c, 0, n);
	n = fan(v, c, 4, 1, 420, 450, 60, 60, 2.5f);
	draw_arrays(GL_TRIANGLE_FAN, v, c, 0, n);

	/* imm */
	n = strip(v, c, 10, 1, 520, 380, 100, 140);
	glBegin(GL_TRIANGLE_STRIP);
	for (i = 0; i < n; i++) {
		glColor4fv(&c[i * 4]);
		glVertex3fv(&v[i * 3]);
	}
	glEnd();
	n = fan(v, c, 9, 1, 690, 450, 55, 65, 4.0f);
	glBegin(GL_TRIANGLE_FAN);
	for (i = 0; i < n; i++) {
		glColor4fv(&c[i * 4]);
		glVertex3fv(&v[i * 3]);
	}
	glEnd();

	/* flat: a colour per vertex; GL takes each triangle's last */
	n = strip(v, c, 12, 1, 770, 380, 220, 140);
	for (i = 0; i < n; i++) {
		c[i * 4] = (float)((i * 37) % 11) / 10.0f;
		c[i * 4 + 1] = (float)((i * 53) % 7) / 6.0f;
		c[i * 4 + 2] = (float)((i * 29) % 5) / 4.0f;
	}
	glShadeModel(GL_FLAT);
	draw_arrays(GL_TRIANGLE_STRIP, v, c, 0, n);
	glShadeModel(GL_SMOOTH);

	/* twounit: both units MODULATE, each its own affine coordinate */
	tex1 = checker_texture(1);
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, tex0);
	glEnable(GL_TEXTURE_2D);
	glActiveTexture(GL_TEXTURE1);
	glBindTexture(GL_TEXTURE_2D, tex1);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
	glEnable(GL_TEXTURE_2D);
	n = strip(v, c, 12, 1, 20, 560, 220, 140);
	for (i = 0; i < n; i++) {
		t[i * 2] = (v[i * 3] - 20.0f) / 60.0f;
		t[i * 2 + 1] = (v[i * 3 + 1] - 560.0f) / 40.0f;
		t1[i * 2] = 0.1f + (v[i * 3] - 20.0f) / 96.0f;
		t1[i * 2 + 1] = 0.05f + (v[i * 3 + 1] - 560.0f) / 64.0f;
	}
	glClientActiveTexture(GL_TEXTURE0);
	glEnableClientState(GL_TEXTURE_COORD_ARRAY);
	glTexCoordPointer(2, GL_FLOAT, 0, t);
	glClientActiveTexture(GL_TEXTURE1);
	glEnableClientState(GL_TEXTURE_COORD_ARRAY);
	glTexCoordPointer(2, GL_FLOAT, 0, t1);
	draw_arrays(GL_TRIANGLE_STRIP, v, c, 0, n);
	glDisableClientState(GL_TEXTURE_COORD_ARRAY);
	glClientActiveTexture(GL_TEXTURE0);
	glDisableClientState(GL_TEXTURE_COORD_ARRAY);
	glDisable(GL_TEXTURE_2D);
	glActiveTexture(GL_TEXTURE0);
	glDisable(GL_TEXTURE_2D);

	/* odd: non-affine colours (informational) */
	n = strip(v, c, 12, 1, 270, 560, 220, 140);
	for (i = 0; i < n; i++) {
		c[i * 4] = (float)((i * 3) % 4) / 3.0f;
		c[i * 4 + 1] = (float)((i * 5) % 3) / 2.0f;
		c[i * 4 + 2] = (i & 1) ? 1.0f : 0.2f;
	}
	draw_arrays(GL_TRIANGLE_STRIP, v, c, 0, n);
	glFinish();

	for (r = 0; r < sizeof(regions) / sizeof(regions[0]); r++) {
		unsigned lit;
		uint64_t hs = hash_rect(regions[r].x, regions[r].y,
					regions[r].w, regions[r].h, &lit);
		char label[160];

		printf("region %-8s hash %016llx lit %u%s\n", regions[r].name,
		       (unsigned long long)hs, lit,
		       regions[r].compared ? "" : " (informational)");
		if (regions[r].compared) {
			snprintf(label, sizeof(label), "%s drew pixels",
				 regions[r].name);
			check(lit > 0, label);
		}
	}
	{
		unsigned left, right;

		hash_rect(762, 12, 112, 156, &left);
		hash_rect(884, 12, 114, 156, &right);
		check(left > 0 && right == 0,
		      "cull: the CCW strip and fan drew, their CW twins did not");
	}

	glXMakeCurrent(dpy, None, NULL);
	glXDestroyContext(dpy, ctx);
	XDestroyWindow(dpy, win);
	XCloseDisplay(dpy);
	printf(failures ? "== FAIL: %d failure(s) ==\n"
			: "== PASS: %d failure(s) ==\n", failures);
	return failures ? 1 : 0;
}
