// SPDX-License-Identifier: MIT
/*
 * glwcquads -- filled GL_QUADS and GL_QUAD_STRIP under their own begin
 * headers, against the same geometry as triangle lists.
 *
 * The Mesa driver sends a filled quad list or quad strip natively: the
 * vendor's begin header (__TCBeginHeaders@00233a1c: QUADS 0x6201736f,
 * QUAD_STRIP 0x61818377) and the triangles' routine, four vertices a quad.
 * WILDCAT_NATIVE_QUADS=1 sends them natively (off by default since 2026-11-28).  This
 * probe draws one scene in regions, reads every region back and prints a
 * hash per region; the two runs must agree region for region.
 *
 * GL lets an implementation split a quad along either diagonal, so every
 * comparable region uses colours that are AFFINE in x and y: either split
 * interpolates them identically.  The one non-planar quad (region "diag")
 * is reported, not compared: it says which diagonal the engine splits on.
 *
 *   smooth   GL_QUADS, float RGBA colours, glDrawArrays
 *   strip    GL_QUAD_STRIP, the same
 *   texfog   GL_QUADS textured (8x8 checker, NEAREST, MODULATE) and fogged
 *            (linear, factor varying across the region) -- matrix's shape
 *   flat     GL_QUADS, GL_FLAT, a different colour at each corner: each quad
 *            must take its LAST vertex's colour
 *   cull     back-face culling, CCW quads kept and CW quads culled
 *   big      a 600-vertex quad list and a 700-vertex quad strip, so the
 *            driver must split both across packets (508 and 510 at most)
 *   indexed  glDrawElements(GL_QUADS, GL_UNSIGNED_SHORT)
 *   ubyte    GL_QUADS with GL_UNSIGNED_BYTE colours
 *   imm      glBegin(GL_QUADS) immediate mode
 *   diag     one quad with a non-planar colour (informational)
 *   lit      (ABI 1.84) lit GL_QUADS, one directional light, each quad one
 *            normal (so one colour, which either split interpolates alike)
 *   litstrip (ABI 1.84) a lit GL_QUAD_STRIP, one normal per column: the
 *            colour varies only along the strip, affine in each quad
 *   texgen   (ABI 1.85) GL_QUADS with GL_OBJECT_LINEAR S,T over the 8x8
 *            checker (affine coordinates, either split samples alike)
 *   texnormal (ABI 1.85) GL_QUADS with a normal map, one normal per quad (one
 *            coordinate per quad)
 *   tex3d    (ABI 1.86) its left half GL_QUADS over a 4x4x2 3D texture with
 *            affine (s, t) and a constant r, its right half GL_QUADS over a
 *            cube map with one direction per quad
 *
 * A second scene (ABI 1.90) puts TWO 2D texture units on the quads -- the
 * per-attribute stream under the quads' own begin headers.  Both units
 * MODULATE, each with its own affine coordinate (either split samples alike):
 *
 *   twounit  GL_QUADS
 *   twostrip GL_QUAD_STRIP
 *   twofog   GL_QUADS, linear fog varying across the region
 *   twocull  back-face culling, CCW quads kept and CW quads culled
 *   twobig   a 600-vertex quad list and a 700-vertex quad strip (split)
 *
 * PASS here means only that every comparable region drew something and
 * the culled quads did not; the hashes are compared across the two runs.
 *
 * Build and run on the blade (X must be UP):
 *   gcc -O2 -Wall -Wextra -std=c99 -o glwcquads glwcquads.c -lGL -lX11
 *   cd /root/mesa && meson devenv -C b-wildcat \
 *      env WILDCAT_NATIVE=1 DISPLAY=:1 /root/wildcat/probe/glwcquads
 */
#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <stdint.h>
#include <math.h>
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

/* An affine colour: what either diagonal interpolates identically. */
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

static uint64_t hash_region(const struct region *r, unsigned *lit)
{
	unsigned char *px = malloc((size_t)r->w * r->h * 4);
	uint64_t h = 1469598103934665603ull;
	int i;

	glReadPixels(r->x, r->y, r->w, r->h, GL_RGBA, GL_UNSIGNED_BYTE, px);
	*lit = 0;
	for (i = 0; i < r->w * r->h; i++) {
		int k;

		if (px[i * 4] | px[i * 4 + 1] | px[i * 4 + 2])
			(*lit)++;
		for (k = 0; k < 3; k++) {
			h ^= px[i * 4 + k];
			h *= 1099511628211ull;
		}
	}
	free(px);
	return h;
}

/* A grid of quads covering [x0,x0+w) x [y0,y0+h) as GL_QUADS vertices. */
static int quad_grid(float *v, float *c, int x0, int y0, int w, int h,
		     int nx, int ny)
{
	int i, j, n = 0;
	float qw = (float)w / nx, qh = (float)h / ny;

	for (j = 0; j < ny; j++) {
		for (i = 0; i < nx; i++) {
			float xs[4] = { x0 + i * qw, x0 + (i + 1) * qw,
					x0 + (i + 1) * qw, x0 + i * qw };
			float ys[4] = { y0 + j * qh, y0 + j * qh,
					y0 + (j + 1) * qh, y0 + (j + 1) * qh };
			int k;

			for (k = 0; k < 4; k++, n++) {
				v[n * 3] = xs[k];
				v[n * 3 + 1] = ys[k];
				v[n * 3 + 2] = 0.0f;
				affine(xs[k], ys[k], &c[n * 4]);
			}
		}
	}
	return n;
}

/* A horizontal quad strip of `steps` quads over [x0,x0+w) x [y0,y0+h). */
static int quad_strip(float *v, float *c, int x0, int y0, int w, int h,
		      int steps)
{
	int i, n = 0;

	for (i = 0; i <= steps; i++) {
		float x = x0 + (float)w * i / steps;
		int k;

		for (k = 0; k < 2; k++, n++) {
			float y = (float)(k ? y0 + h : y0);

			v[n * 3] = x;
			v[n * 3 + 1] = y;
			v[n * 3 + 2] = 0.0f;
			affine(x, y, &c[n * 4]);
		}
	}
	return n;
}

static void draw_arrays(GLenum mode, const float *v, const float *c, int n)
{
	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_COLOR_ARRAY);
	glVertexPointer(3, GL_FLOAT, 0, v);
	glColorPointer(4, GL_FLOAT, 0, c);
	glDrawArrays(mode, 0, n);
	glDisableClientState(GL_COLOR_ARRAY);
	glDisableClientState(GL_VERTEX_ARRAY);
}

static void draw_arrays2(GLenum mode, const float *v, const float *c,
			 const float *t0, const float *t1, int n)
{
	glClientActiveTexture(GL_TEXTURE0);
	glEnableClientState(GL_TEXTURE_COORD_ARRAY);
	glTexCoordPointer(2, GL_FLOAT, 0, t0);
	glClientActiveTexture(GL_TEXTURE1);
	glEnableClientState(GL_TEXTURE_COORD_ARRAY);
	glTexCoordPointer(2, GL_FLOAT, 0, t1);
	draw_arrays(mode, v, c, n);
	glDisableClientState(GL_TEXTURE_COORD_ARRAY);
	glClientActiveTexture(GL_TEXTURE0);
	glDisableClientState(GL_TEXTURE_COORD_ARRAY);
}

/* Two affine coordinates at different scales, so the units disagree. */
static void two_coords(const float *v, int n, int x0, int y0, float *t0,
		       float *t1)
{
	int k;

	for (k = 0; k < n; k++) {
		const float x = v[k * 3] - (float)x0, y = v[k * 3 + 1] - (float)y0;

		t0[k * 2] = x / 60.0f;
		t0[k * 2 + 1] = y / 40.0f;
		t1[k * 2] = 0.1f + x / 96.0f;
		t1[k * 2 + 1] = 0.05f + y / 64.0f;
	}
}

static void report_regions(const struct region *regions, unsigned count,
			   const char *cull_name)
{
	unsigned r;

	for (r = 0; r < count; r++) {
		unsigned lit;
		uint64_t hsh = hash_region(&regions[r], &lit);
		char label[160];

		printf("region %-8s hash %016llx lit %u%s\n", regions[r].name,
		       (unsigned long long)hsh, lit,
		       regions[r].compared ? "" : " (informational)");
		if (!strcmp(regions[r].name, cull_name)) {
			/* The right half (x >= 130) must be empty. */
			struct region rr = { "cull-right", 132, 190, 118, 160, 0 };
			unsigned lr;

			hash_region(&rr, &lr);
			snprintf(label, sizeof(label),
				 "%s: CW quads culled (%u lit pixels right)",
				 cull_name, lr);
			check(lr == 0, label);
		}
		if (regions[r].compared) {
			snprintf(label, sizeof(label), "%s drew pixels",
				 regions[r].name);
			check(lit > 0, label);
		}
	}
}

/* Reverse every quad whose first vertex lies right of x = 130 (CW). */
static void wind_right_half_cw(float *v, int n)
{
	int i;

	for (i = 0; i < n; i += 4) {
		if (v[i * 3] >= 130.0f) {
			float tmp[3 * 4];
			int k;

			memcpy(tmp, &v[i * 3], sizeof(tmp));
			for (k = 0; k < 4; k++)
				memcpy(&v[(i + k) * 3], &tmp[(3 - k) * 3],
				       3 * sizeof(float));
		}
	}
}

int main(void)
{
	static int attribs[] = {
		GLX_RGBA, GLX_DOUBLEBUFFER, GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8,
		GLX_BLUE_SIZE, 8, GLX_DEPTH_SIZE, 16, None
	};
	static float v[4096 * 3], c[4096 * 4];
	static struct region regions[] = {
		{ "smooth", 10, 10, 240, 160, 1 },
		{ "strip", 260, 10, 240, 160, 1 },
		{ "texfog", 510, 10, 240, 160, 1 },
		{ "flat", 760, 10, 240, 160, 1 },
		{ "cull", 10, 190, 240, 160, 1 },
		{ "big", 260, 190, 490, 160, 1 },
		{ "indexed", 760, 190, 240, 160, 1 },
		{ "ubyte", 10, 370, 240, 160, 1 },
		{ "imm", 260, 370, 240, 160, 1 },
		{ "diag", 510, 370, 240, 160, 0 },
		{ "lit", 760, 370, 240, 160, 1 },
		{ "litstrip", 10, 550, 240, 160, 1 },
		{ "texgen", 260, 550, 240, 160, 1 },
		{ "texnormal", 510, 550, 240, 160, 1 },
		{ "tex3d", 760, 550, 240, 160, 1 },
	};
	Display *dpy;
	XVisualInfo *vi;
	GLXContext ctx;
	XSetWindowAttributes swa;
	Window win;
	const char *renderer;
	GLuint tex;
	unsigned char checker[8 * 8 * 4];
	int n, i, native;

	dpy = XOpenDisplay(NULL);
	if (!dpy) {
		fprintf(stderr, "glwcquads: cannot open DISPLAY (X must be up)\n");
		return 1;
	}
	W = (unsigned)DisplayWidth(dpy, DefaultScreen(dpy));
	H = (unsigned)DisplayHeight(dpy, DefaultScreen(dpy));
	vi = glXChooseVisual(dpy, DefaultScreen(dpy), attribs);
	if (!vi) {
		fprintf(stderr, "glwcquads: no double-buffered RGB8 visual\n");
		return 1;
	}
	ctx = glXCreateContext(dpy, vi, NULL, True);
	memset(&swa, 0, sizeof(swa));
	swa.colormap = XCreateColormap(dpy, RootWindow(dpy, vi->screen),
				       vi->visual, AllocNone);
	win = XCreateWindow(dpy, RootWindow(dpy, vi->screen), 0, 0, W, H, 0,
			    vi->depth, InputOutput, vi->visual, CWColormap,
			    &swa);
	XStoreName(dpy, win, "glwcquads");
	XMapWindow(dpy, win);
	XSync(dpy, False);
	if (!ctx || !glXMakeCurrent(dpy, win, ctx)) {
		fprintf(stderr, "glwcquads: context/make-current failed\n");
		return 1;
	}
	renderer = (const char *)glGetString(GL_RENDERER);
	printf("GL_RENDERER: %s\nwindow     : %ux%u\n",
	       renderer ? renderer : "(null)", W, H);
	native = renderer && strstr(renderer, "native draw submission") != NULL;
	check(native, "the native draw path is installed");
	if (!native) {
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

	/* smooth */
	n = quad_grid(v, c, 10, 10, 240, 160, 6, 4);
	draw_arrays(GL_QUADS, v, c, n);
	/* strip */
	n = quad_strip(v, c, 260, 10, 240, 160, 9);
	draw_arrays(GL_QUAD_STRIP, v, c, n);
	/* texfog */
	for (i = 0; i < 64; i++) {
		unsigned char on = ((i % 8) ^ (i / 8)) & 1 ? 255 : 96;

		checker[i * 4] = on;
		checker[i * 4 + 1] = on;
		checker[i * 4 + 2] = 255;
		checker[i * 4 + 3] = 255;
	}
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 8, 8, 0, GL_RGBA,
		     GL_UNSIGNED_BYTE, checker);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
	glEnable(GL_TEXTURE_2D);
	{
		static const float fogc[4] = { 0.2f, 0.0f, 0.3f, 1.0f };

		glFogi(GL_FOG_MODE, GL_LINEAR);
		glFogf(GL_FOG_START, 0.0f);
		glFogf(GL_FOG_END, 1.0f);
		glFogfv(GL_FOG_COLOR, fogc);
		glEnable(GL_FOG);
	}
	{
		float t[4096 * 2];
		int k;

		n = quad_grid(v, c, 510, 10, 240, 160, 6, 4);
		for (k = 0; k < n; k++) {
			/* Eye distance 0..0.8 across x: fog factor 1..0.2. */
			v[k * 3 + 2] = -0.8f * (v[k * 3] - 510.0f) / 240.0f;
			t[k * 2] = (v[k * 3] - 510.0f) / 60.0f;
			t[k * 2 + 1] = (v[k * 3 + 1] - 10.0f) / 40.0f;
		}
		glEnableClientState(GL_TEXTURE_COORD_ARRAY);
		glTexCoordPointer(2, GL_FLOAT, 0, t);
		draw_arrays(GL_QUADS, v, c, n);
		glDisableClientState(GL_TEXTURE_COORD_ARRAY);
	}
	glDisable(GL_FOG);
	glDisable(GL_TEXTURE_2D);
	/* flat: a different colour at every corner; the LAST one must win */
	n = quad_grid(v, c, 760, 10, 240, 160, 6, 4);
	for (i = 0; i < n; i++) {
		c[i * 4] = (float)((i * 37) % 11) / 10.0f;
		c[i * 4 + 1] = (float)((i * 53) % 7) / 6.0f;
		c[i * 4 + 2] = (float)((i * 29) % 5) / 4.0f;
	}
	glShadeModel(GL_FLAT);
	draw_arrays(GL_QUADS, v, c, n);
	glShadeModel(GL_SMOOTH);
	/* cull: the left half CCW (kept), the right half CW (culled) */
	n = quad_grid(v, c, 10, 190, 240, 160, 6, 4);
	wind_right_half_cw(v, n);
	glCullFace(GL_BACK);
	glFrontFace(GL_CCW);
	glEnable(GL_CULL_FACE);
	draw_arrays(GL_QUADS, v, c, n);
	glDisable(GL_CULL_FACE);
	/* big: 150 quads as a list, then 349 as one strip */
	n = quad_grid(v, c, 260, 190, 240, 160, 15, 10);
	draw_arrays(GL_QUADS, v, c, n);
	n = quad_strip(v, c, 510, 190, 240, 160, 349);
	draw_arrays(GL_QUAD_STRIP, v, c, n);
	/* indexed */
	{
		GLushort idx[24 * 4];
		int k;

		n = quad_grid(v, c, 760, 190, 240, 160, 6, 4);
		for (k = 0; k < n; k++)
			idx[k] = (GLushort)(n - 4 - (k & ~3) + (k & 3));
		glEnableClientState(GL_VERTEX_ARRAY);
		glEnableClientState(GL_COLOR_ARRAY);
		glVertexPointer(3, GL_FLOAT, 0, v);
		glColorPointer(4, GL_FLOAT, 0, c);
		glDrawElements(GL_QUADS, n, GL_UNSIGNED_SHORT, idx);
		glDisableClientState(GL_COLOR_ARRAY);
		glDisableClientState(GL_VERTEX_ARRAY);
	}
	/* ubyte */
	{
		static unsigned char cb[4096 * 4];
		int k;

		n = quad_grid(v, c, 10, 370, 240, 160, 6, 4);
		for (k = 0; k < n * 4; k++)
			cb[k] = (unsigned char)(c[k] * 255.0f + 0.5f);
		glEnableClientState(GL_VERTEX_ARRAY);
		glEnableClientState(GL_COLOR_ARRAY);
		glVertexPointer(3, GL_FLOAT, 0, v);
		glColorPointer(4, GL_UNSIGNED_BYTE, 0, cb);
		glDrawArrays(GL_QUADS, 0, n);
		glDisableClientState(GL_COLOR_ARRAY);
		glDisableClientState(GL_VERTEX_ARRAY);
	}
	/* imm */
	n = quad_grid(v, c, 260, 370, 240, 160, 6, 4);
	glBegin(GL_QUADS);
	for (i = 0; i < n; i++) {
		glColor4fv(&c[i * 4]);
		glVertex3fv(&v[i * 3]);
	}
	glEnd();
	/* diag: non-planar -- bright at v0 and v2, dark at v1 and v3 */
	glBegin(GL_QUADS);
	glColor3f(1, 1, 1); glVertex2f(510, 370);
	glColor3f(0, 0, 0); glVertex2f(750, 370);
	glColor3f(1, 1, 1); glVertex2f(750, 530);
	glColor3f(0, 0, 0); glVertex2f(510, 530);
	glEnd();
	/* lit and litstrip: one directional light along +z, white diffuse,
	 * no ambient; the normal tilts by quad (lit) or by column (litstrip). */
	{
		static const float light_dir[4] = { 0.0f, 0.0f, 1.0f, 0.0f };
		static const float white[4] = { 1, 1, 1, 1 };
		static const float black[4] = { 0, 0, 0, 1 };
		float nrm[4096 * 3];
		int k;

		glLightfv(GL_LIGHT0, GL_POSITION, light_dir);
		glLightfv(GL_LIGHT0, GL_DIFFUSE, white);
		glLightfv(GL_LIGHT0, GL_AMBIENT, black);
		glLightModelfv(GL_LIGHT_MODEL_AMBIENT, black);
		glMaterialfv(GL_FRONT_AND_BACK, GL_DIFFUSE, white);
		glMaterialfv(GL_FRONT_AND_BACK, GL_AMBIENT, black);
		glEnable(GL_LIGHT0);
		glEnable(GL_LIGHTING);
		glEnableClientState(GL_NORMAL_ARRAY);
		n = quad_grid(v, c, 760, 370, 240, 160, 6, 4);
		for (k = 0; k < n; k++) {
			const float a = 0.12f * (float)(k / 4);

			nrm[k * 3] = sinf(a);
			nrm[k * 3 + 1] = 0.0f;
			nrm[k * 3 + 2] = cosf(a);
		}
		glNormalPointer(GL_FLOAT, 0, nrm);
		draw_arrays(GL_QUADS, v, c, n);
		n = quad_strip(v, c, 10, 550, 240, 160, 9);
		for (k = 0; k < n; k++) {
			const float a = 0.15f * (float)(k / 2);

			nrm[k * 3] = sinf(a);
			nrm[k * 3 + 1] = 0.0f;
			nrm[k * 3 + 2] = cosf(a);
		}
		glNormalPointer(GL_FLOAT, 0, nrm);
		draw_arrays(GL_QUAD_STRIP, v, c, n);
		glDisableClientState(GL_NORMAL_ARRAY);
		glDisable(GL_LIGHTING);
		glDisable(GL_LIGHT0);
	}
	/* texgen and texnormal: the checker under GL_REPLACE */
	{
		static const float sp[4] = { 1.0f / 60.0f, 0.0f, 0.0f,
					     -260.0f / 60.0f };
		static const float tp[4] = { 0.0f, 1.0f / 40.0f, 0.0f,
					     -550.0f / 40.0f };
		float nrm[4096 * 3];
		int k;

		glBindTexture(GL_TEXTURE_2D, tex);
		glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
		glEnable(GL_TEXTURE_2D);
		glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_OBJECT_LINEAR);
		glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_OBJECT_LINEAR);
		glTexGenfv(GL_S, GL_OBJECT_PLANE, sp);
		glTexGenfv(GL_T, GL_OBJECT_PLANE, tp);
		glEnable(GL_TEXTURE_GEN_S);
		glEnable(GL_TEXTURE_GEN_T);
		n = quad_grid(v, c, 260, 550, 240, 160, 6, 4);
		draw_arrays(GL_QUADS, v, c, n);
		glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_NORMAL_MAP);
		glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_NORMAL_MAP);
		n = quad_grid(v, c, 510, 550, 240, 160, 6, 4);
		for (k = 0; k < n; k++) {
			const int q = k / 4;

			nrm[k * 3] = 0.06f + 0.13f * (float)(q % 6);
			nrm[k * 3 + 1] = 0.08f + 0.2f * (float)(q / 6);
			nrm[k * 3 + 2] = 0.5f;
		}
		glEnableClientState(GL_NORMAL_ARRAY);
		glNormalPointer(GL_FLOAT, 0, nrm);
		draw_arrays(GL_QUADS, v, c, n);
		glDisableClientState(GL_NORMAL_ARRAY);
		glDisable(GL_TEXTURE_GEN_S);
		glDisable(GL_TEXTURE_GEN_T);
		glDisable(GL_TEXTURE_2D);
	}
	/* tex3d: a 3D map and a cube map, one quad grid each */
	{
		static unsigned char t3[4 * 4 * 2 * 4], face[2 * 2 * 4];
		float tc[4096 * 3];
		GLuint t3d, tcube;
		int k, f;

		for (k = 0; k < 4 * 4 * 2; k++) {
			t3[k * 4] = (unsigned char)(40 + 50 * (k % 4));
			t3[k * 4 + 1] = (unsigned char)(40 + 50 * ((k / 4) % 4));
			t3[k * 4 + 2] = (unsigned char)(k < 16 ? 60 : 220);
			t3[k * 4 + 3] = 255;
		}
		glGenTextures(1, &t3d);
		glBindTexture(GL_TEXTURE_3D, t3d);
		glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glTexImage3D(GL_TEXTURE_3D, 0, GL_RGBA, 4, 4, 2, 0, GL_RGBA,
			     GL_UNSIGNED_BYTE, t3);
		glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
		glEnable(GL_TEXTURE_3D);
		n = quad_grid(v, c, 760, 550, 120, 160, 3, 4);
		for (k = 0; k < n; k++) {
			tc[k * 3] = (v[k * 3] - 760.0f) / 120.0f;
			tc[k * 3 + 1] = (v[k * 3 + 1] - 550.0f) / 160.0f;
			tc[k * 3 + 2] = 0.75f;
		}
		glEnableClientState(GL_TEXTURE_COORD_ARRAY);
		glTexCoordPointer(3, GL_FLOAT, 0, tc);
		draw_arrays(GL_QUADS, v, c, n);
		glDisable(GL_TEXTURE_3D);
		glGenTextures(1, &tcube);
		glBindTexture(GL_TEXTURE_CUBE_MAP, tcube);
		glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER,
				GL_NEAREST);
		glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER,
				GL_NEAREST);
		for (f = 0; f < 6; f++) {
			for (k = 0; k < 4; k++) {
				face[k * 4] = (unsigned char)(30 + 40 * f);
				face[k * 4 + 1] = (unsigned char)(230 - 35 * f);
				face[k * 4 + 2] = (unsigned char)(f & 1 ? 200 : 90);
				face[k * 4 + 3] = 255;
			}
			glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, 0, GL_RGBA,
				     2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, face);
		}
		glEnable(GL_TEXTURE_CUBE_MAP);
		n = quad_grid(v, c, 880, 550, 120, 160, 3, 4);
		for (k = 0; k < n; k++) {
			static const float dir[6][3] = {
				{ 1, 0.1f, 0.2f }, { -1, 0.2f, 0.1f },
				{ 0.1f, 1, 0.2f }, { 0.2f, -1, 0.1f },
				{ 0.1f, 0.2f, 1 }, { 0.2f, 0.1f, -1 }
			};
			const int q = (k / 4) % 6;

			tc[k * 3] = dir[q][0];
			tc[k * 3 + 1] = dir[q][1];
			tc[k * 3 + 2] = dir[q][2];
		}
		glTexCoordPointer(3, GL_FLOAT, 0, tc);
		draw_arrays(GL_QUADS, v, c, n);
		glDisableClientState(GL_TEXTURE_COORD_ARRAY);
		glDisable(GL_TEXTURE_CUBE_MAP);
		glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
	}
	glFinish();

	report_regions(regions, sizeof(regions) / sizeof(regions[0]), "cull");
	{
		unsigned char px[4];

		/* Centre of the diag quad: 1.0 along the v0-v2 diagonal, 0.0
		 * along v1-v3, about 0.5 for a true bilinear quad. */
		glReadPixels(630, 450, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
		printf("diag centre %u/%u/%u: %s\n", px[0], px[1], px[2],
		       px[0] > 200 ? "split along v0-v2" :
		       px[0] < 55 ? "split along v1-v3" : "neither diagonal");
	}

	/* Scene 2 (ABI 1.90): two 2D units on quads. */
	{
		static const struct region regions2[] = {
			{ "twounit", 10, 10, 240, 160, 1 },
			{ "twostrip", 260, 10, 240, 160, 1 },
			{ "twofog", 510, 10, 240, 160, 1 },
			{ "twocull", 10, 190, 240, 160, 1 },
			{ "twobig", 260, 190, 490, 160, 1 },
		};
		static float t0[4096 * 2], t1[4096 * 2];
		unsigned char tex1[4 * 4 * 4];
		GLuint tex2;
		int k;

		for (k = 0; k < 16; k++) {
			tex1[k * 4] = (unsigned char)(255 - 40 * (k % 4));
			tex1[k * 4 + 1] = (unsigned char)(120 + 40 * (k / 4));
			tex1[k * 4 + 2] = (unsigned char)(k & 1 ? 255 : 150);
			tex1[k * 4 + 3] = 255;
		}
		glClear(GL_COLOR_BUFFER_BIT);
		glActiveTexture(GL_TEXTURE0);
		glBindTexture(GL_TEXTURE_2D, tex);
		glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
		glEnable(GL_TEXTURE_2D);
		glActiveTexture(GL_TEXTURE1);
		glGenTextures(1, &tex2);
		glBindTexture(GL_TEXTURE_2D, tex2);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		/* RGB, as Quake III's lightmaps: the two-unit fog program
		 * Mesa reads is that shape (an RGBA unit 1 diverts). */
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB8, 4, 4, 0, GL_RGBA,
			     GL_UNSIGNED_BYTE, tex1);
		glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
		glEnable(GL_TEXTURE_2D);
		glActiveTexture(GL_TEXTURE0);

		/* twounit */
		n = quad_grid(v, c, 10, 10, 240, 160, 6, 4);
		two_coords(v, n, 10, 10, t0, t1);
		draw_arrays2(GL_QUADS, v, c, t0, t1, n);
		/* twostrip */
		n = quad_strip(v, c, 260, 10, 240, 160, 9);
		two_coords(v, n, 260, 10, t0, t1);
		draw_arrays2(GL_QUAD_STRIP, v, c, t0, t1, n);
		/* twofog: eye distance 0..0.8 across x, fog factor 1..0.2 */
		glEnable(GL_FOG);
		n = quad_grid(v, c, 510, 10, 240, 160, 6, 4);
		for (k = 0; k < n; k++)
			v[k * 3 + 2] = -0.8f * (v[k * 3] - 510.0f) / 240.0f;
		two_coords(v, n, 510, 10, t0, t1);
		draw_arrays2(GL_QUADS, v, c, t0, t1, n);
		glDisable(GL_FOG);
		/* twocull: the left half CCW (kept), the right half CW */
		n = quad_grid(v, c, 10, 190, 240, 160, 6, 4);
		wind_right_half_cw(v, n);
		two_coords(v, n, 10, 190, t0, t1);
		glEnable(GL_CULL_FACE);
		draw_arrays2(GL_QUADS, v, c, t0, t1, n);
		glDisable(GL_CULL_FACE);
		/* twobig: 150 quads as a list, then 349 as one strip */
		n = quad_grid(v, c, 260, 190, 240, 160, 15, 10);
		two_coords(v, n, 260, 190, t0, t1);
		draw_arrays2(GL_QUADS, v, c, t0, t1, n);
		n = quad_strip(v, c, 510, 190, 240, 160, 349);
		two_coords(v, n, 510, 190, t0, t1);
		draw_arrays2(GL_QUAD_STRIP, v, c, t0, t1, n);

		glActiveTexture(GL_TEXTURE1);
		glDisable(GL_TEXTURE_2D);
		glActiveTexture(GL_TEXTURE0);
		glDisable(GL_TEXTURE_2D);
		glFinish();
		report_regions(regions2, sizeof(regions2) / sizeof(regions2[0]),
			       "twocull");
	}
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
