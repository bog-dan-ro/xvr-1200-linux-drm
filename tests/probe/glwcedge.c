// SPDX-License-Identifier: MIT
/*
 * glwcedge -- GL edge flags and GL_POLYGONs longer than one packet on the
 * geometry engine (ABI 1.110, handoff 02 task 3).
 *
 * The Mesa driver sends an unfilled GL_POLYGON that carries GL edge flags, or
 * that is longer than 511 vertices, as the edge-flagged polygon class
 * (DRM_WILDCAT_CMD_PRIM_POLYGON_EDGE): an edge flag before every vertex, the
 * vendor's split for a long one (__glim_DrawArrays@000a1422).
 * WILDCAT_NATIVE_EDGES=0 hands both back to the draw module's unfilled stage,
 * which is the control run.
 *
 * Every vertex sits on a pixel centre under an orthographic projection and a
 * vertex's colour depends on its index only, so a copy of a polygon moved by
 * whole pixels rasterizes identically.  That gives each region an EXACT
 * reference drawn in the same run:
 *
 *   piglit   the gl-1.0-edgeflag square in immediate mode, flags T F T F:
 *            the horizontal edges drawn, the vertical ones not
 *   ones     an octagon with an edge-flag array of all GL_TRUE, against the
 *            same octagon with no array (the packed n-gon): identical
 *   alt      flags alternating: a subset of the packed octagon, every pixel
 *            that went missing on a hidden edge, every hidden edge's
 *            midpoint clear and every drawn one's lit
 *   imm      the alt octagon in immediate mode (glEdgeFlag per vertex):
 *            identical to alt
 *   indexed  the alt octagon through glDrawElements over a shuffled array:
 *            identical to alt
 *   point    POINT faces, flags alternating: exactly the flagged vertices
 *            of the packed octagon's points
 *   twosided front LINE / back FILL, a clockwise (back-facing) octagon with
 *            alternating flags: fills exactly as without them
 *   big      a 1500-vertex circle under LINE, no edge flags: the driver must
 *            split it (three packets).  The outline is closed and the
 *            interior clear -- a wrong split draws spokes from the hub
 *   bigedge  the same circle with the edges of vertices 300..699 hidden (an
 *            arc across the first packet boundary): a subset of big, the
 *            hidden arc clear, the rest drawn
 *   quads    the gl-1.0-edgeflag-quads shape: GL_QUADS with edge flags stay
 *            with the draw module (expected fallback); checked the same way
 *            in both runs
 *
 * The control run judges the same geometric checks; a comparison whose two
 * sides are different paths there (draw module against engine) is printed,
 * not judged, because the two paths' line colours differ by 1 LSB on a few
 * pixels.  The probe prints, per region, a colour hash and a hash of WHICH
 * pixels are lit; the gate requires the lit masks of the two runs to agree
 * region by region (see gaterun.sh), and the native run's census to report
 * edge-flagged polygons with GL edge flags.
 *
 * Build and run on the blade (X must be UP):
 *   gcc -O2 -Wall -Wextra -std=c99 -o glwcedge glwcedge.c -lGL -lX11 -lm
 *   cd /root/mesa && meson devenv -C b-wildcat \
 *      env WILDCAT_NATIVE=1 DISPLAY=:1 /root/wildcat/probe/glwcedge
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
/* WILDCAT_NATIVE_EDGES=0: the draw module draws the edge-flagged polygons,
 * so a reference drawn by the engine is not the same path and those
 * comparisons are reported, not judged. */
static int control;

static void check(int ok, const char *what)
{
	printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what);
	if (!ok)
		failures++;
}

/* A vertex's colour, from its index only. */
static void index_colour(int i, float *c)
{
	c[0] = 0.25f + 0.7f * (float)((i * 37) % 17) / 16.0f;
	c[1] = 0.25f + 0.7f * (float)((i * 11) % 13) / 12.0f;
	c[2] = 0.25f + 0.7f * (float)((i * 7) % 5) / 4.0f;
	c[3] = 1.0f;
}

#define MAXV 1600
static float vx[MAXV * 3], vc[MAXV * 4];
static GLboolean vflag[MAXV];

/* n vertices on an ellipse round (cx, cy), each on a pixel centre,
 * counter-clockwise (GL's front face) or clockwise. */
static void ring(int n, int ccw, int cx, int cy, float rx, float ry,
		 float phase)
{
	int i;

	for (i = 0; i < n; i++) {
		float a = phase + 6.2831853f * (float)i / (float)n;

		if (!ccw)
			a = -a;
		vx[i * 3] = floorf((float)cx + rx * cosf(a)) + 0.5f;
		vx[i * 3 + 1] = floorf((float)cy + ry * sinf(a)) + 0.5f;
		vx[i * 3 + 2] = 0.0f;
		index_colour(i, &vc[i * 4]);
	}
}

/* The current ring moved by whole pixels. */
static void shift(int n, int dx, int dy)
{
	int i;

	for (i = 0; i < n; i++) {
		vx[i * 3] += (float)dx;
		vx[i * 3 + 1] += (float)dy;
	}
}

static void draw_polygon(int n, int with_flags)
{
	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_COLOR_ARRAY);
	glVertexPointer(3, GL_FLOAT, 0, vx);
	glColorPointer(4, GL_FLOAT, 0, vc);
	if (with_flags) {
		glEdgeFlagPointer(0, vflag);
		glEnableClientState(GL_EDGE_FLAG_ARRAY);
	}
	glDrawArrays(GL_POLYGON, 0, n);
	glDisableClientState(GL_EDGE_FLAG_ARRAY);
	glDisableClientState(GL_COLOR_ARRAY);
	glDisableClientState(GL_VERTEX_ARRAY);
}

struct region {
	const char *name;
	int x, y, w, h;
};

static const struct region regions[] = {
	{ "piglit", 10, 590, 160, 160 },
	{ "ones", 180, 590, 120, 120 },		/* packed reference at +130 */
	{ "alt", 440, 590, 120, 120 },		/* packed reference at +130 */
	{ "imm", 700, 590, 120, 120 },
	{ "indexed", 830, 590, 120, 120 },
	{ "point", 180, 450, 120, 120 },	/* packed reference at +130 */
	{ "twosided", 440, 450, 120, 120 },	/* packed reference at +130 */
	{ "big", 10, 10, 330, 330 },
	{ "bigedge", 350, 10, 330, 330 },
	{ "quads", 700, 450, 300, 120 },
};

static unsigned char *grab(int x, int y, int w, int h)
{
	unsigned char *px = malloc((size_t)w * h * 4);

	glReadPixels(x, y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
	return px;
}

static int lit_px(const unsigned char *p)
{
	return p[0] | p[1] | p[2];
}

/* FNV-1a over the region's RGB, and (mask) over which pixels are lit. */
static uint64_t hash_rect_mask(int x, int y, int w, int h, unsigned *lit,
			       uint64_t *mask)
{
	unsigned char *px = grab(x, y, w, h);
	uint64_t hs = 1469598103934665603ull, hm = hs;
	int i, k;

	*lit = 0;
	for (i = 0; i < w * h; i++) {
		int on = !!lit_px(&px[i * 4]);

		*lit += on;
		hm ^= (uint64_t)on;
		hm *= 1099511628211ull;
		for (k = 0; k < 3; k++) {
			hs ^= px[i * 4 + k];
			hs *= 1099511628211ull;
		}
	}
	free(px);
	if (mask)
		*mask = hm;
	return hs;
}

static uint64_t hash_rect(int x, int y, int w, int h, unsigned *lit)
{
	return hash_rect_mask(x, y, w, h, lit, NULL);
}

/* Region r against the same-sized rectangle dx pixels to its right: equal,
 * or (subset) every lit pixel of r equal to the reference's.  `cross`: in
 * the control run the two sides are different paths (draw module against
 * engine), so the result is printed and not judged. */
static void compare_shifted(const struct region *r, int dx, int subset,
			    int cross, const char *what)
{
	unsigned char *a = grab(r->x, r->y, r->w, r->h);
	unsigned char *b = grab(r->x + dx, r->y, r->w, r->h);
	unsigned diff = 0, lit_a = 0, lit_b = 0;
	int i;
	char label[200];

	for (i = 0; i < r->w * r->h; i++) {
		const unsigned char *p = &a[i * 4], *q = &b[i * 4];
		int same = p[0] == q[0] && p[1] == q[1] && p[2] == q[2];

		lit_a += !!lit_px(p);
		lit_b += !!lit_px(q);
		if (subset ? (lit_px(p) && !same) : !same) {
			if (diff < 6)
				printf("    (%d,%d): %02x%02x%02x against %02x%02x%02x\n",
				       r->x + i % r->w, r->y + i / r->w,
				       p[0], p[1], p[2], q[0], q[1], q[2]);
			diff++;
		}
	}
	snprintf(label, sizeof(label), "%s (%u / %u lit; %u differ)", what,
		 lit_a, lit_b, diff);
	if (control && cross)
		printf("  [INFO] %s -- control run, draw module against the engine\n",
		       label);
	else
		check(!diff && lit_a && lit_b, label);
	free(a);
	free(b);
}

/* Is any pixel within `rad` of window point (x, y) lit? */
static int lit_near(float x, float y, int rad)
{
	int x0 = (int)floorf(x) - rad, y0 = (int)floorf(y) - rad;
	int w = 2 * rad + 1, i, any = 0;
	unsigned char *px = grab(x0, y0, w, w);

	for (i = 0; i < w * w; i++)
		any |= !!lit_px(&px[i * 4]);
	free(px);
	return any;
}

/* The edge midpoints of the ring in vx[]: lit exactly where flag is set. */
static void check_midpoints(int n, const char *what)
{
	int i, bad = 0;
	char label[200];

	for (i = 0; i < n; i++) {
		int j = (i + 1) % n;
		float mx = 0.5f * (vx[i * 3] + vx[j * 3]);
		float my = 0.5f * (vx[i * 3 + 1] + vx[j * 3 + 1]);

		if (lit_near(mx, my, 1) != !!vflag[i]) {
			printf("    edge %d->%d midpoint (%.1f,%.1f): %s, flag %d\n",
			       i, j, mx, my, vflag[i] ? "clear" : "lit",
			       vflag[i]);
			bad++;
		}
	}
	snprintf(label, sizeof(label),
		 "%s: drawn edges' midpoints lit, hidden edges' clear", what);
	check(!bad, label);
}

/* Every lit pixel of region r lies within `rad` of an edge whose flag is
 * set (the ring in vx[], already at r's position). */
static void check_only_flagged(const struct region *r, int n, float rad,
			       const char *what)
{
	unsigned char *px = grab(r->x, r->y, r->w, r->h);
	unsigned stray = 0;
	int i, e;
	char label[200];

	for (i = 0; i < r->w * r->h; i++) {
		float x = (float)(r->x + i % r->w) + 0.5f;
		float y = (float)(r->y + i / r->w) + 0.5f;
		int near = 0;

		if (!lit_px(&px[i * 4]))
			continue;
		for (e = 0; e < n && !near; e++) {
			const float *a = &vx[e * 3], *b = &vx[((e + 1) % n) * 3];
			float dx = b[0] - a[0], dy = b[1] - a[1];
			float l2 = dx * dx + dy * dy;
			float t = l2 > 0.0f ?
				((x - a[0]) * dx + (y - a[1]) * dy) / l2 : 0.0f;
			float ex, ey;

			if (!vflag[e])
				continue;
			t = t < 0.0f ? 0.0f : t > 1.0f ? 1.0f : t;
			ex = a[0] + t * dx - x;
			ey = a[1] + t * dy - y;
			near = ex * ex + ey * ey <= rad * rad;
		}
		stray += !near;
	}
	snprintf(label, sizeof(label),
		 "%s: every lit pixel on a drawn edge (%u stray)", what, stray);
	check(!stray, label);
	free(px);
}

/* No lit pixel inside radius r0 of (cx, cy). */
static void check_interior_clear(int cx, int cy, float r0, const char *what)
{
	int w = (int)(2.0f * r0), x0 = cx - w / 2, y0 = cy - w / 2, i;
	unsigned char *px = grab(x0, y0, w, w);
	unsigned bad = 0;
	char label[160];

	for (i = 0; i < w * w; i++) {
		float x = (float)(x0 + i % w) + 0.5f - (float)cx;
		float y = (float)(y0 + i / w) + 0.5f - (float)cy;

		if (x * x + y * y < r0 * r0 && lit_px(&px[i * 4]))
			bad++;
	}
	snprintf(label, sizeof(label), "%s: the interior is clear (%u lit)",
		 what, bad);
	check(!bad, label);
	free(px);
}

int main(void)
{
	static int attribs[] = {
		GLX_RGBA, GLX_DOUBLEBUFFER, GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8,
		GLX_BLUE_SIZE, 8, GLX_DEPTH_SIZE, 16, None
	};
	Display *dpy;
	XVisualInfo *vi;
	GLXContext ctx;
	XSetWindowAttributes swa;
	Window win;
	const char *renderer;
	unsigned r;
	int i, native;

	control = getenv("WILDCAT_NATIVE_EDGES") &&
		  !strcmp(getenv("WILDCAT_NATIVE_EDGES"), "0");
	dpy = XOpenDisplay(NULL);
	if (!dpy) {
		fprintf(stderr, "glwcedge: cannot open DISPLAY (X must be up)\n");
		return 1;
	}
	W = (unsigned)DisplayWidth(dpy, DefaultScreen(dpy));
	H = (unsigned)DisplayHeight(dpy, DefaultScreen(dpy));
	vi = glXChooseVisual(dpy, DefaultScreen(dpy), attribs);
	if (!vi) {
		fprintf(stderr, "glwcedge: no double-buffered RGB8 visual\n");
		return 1;
	}
	ctx = glXCreateContext(dpy, vi, NULL, True);
	memset(&swa, 0, sizeof(swa));
	swa.colormap = XCreateColormap(dpy, RootWindow(dpy, vi->screen),
				       vi->visual, AllocNone);
	win = XCreateWindow(dpy, RootWindow(dpy, vi->screen), 0, 0, W, H, 0,
			    vi->depth, InputOutput, vi->visual, CWColormap,
			    &swa);
	XStoreName(dpy, win, "glwcedge");
	XMapWindow(dpy, win);
	XSync(dpy, False);
	if (!ctx || !glXMakeCurrent(dpy, win, ctx)) {
		fprintf(stderr, "glwcedge: context/make-current failed\n");
		return 1;
	}
	renderer = (const char *)glGetString(GL_RENDERER);
	printf("GL_RENDERER: %s\nwindow     : %ux%u\n",
	       renderer ? renderer : "(null)", W, H);
	native = renderer && strstr(renderer, "native draw submission") != NULL;
	check(native, "the native draw path is installed");
	if (!native || W < 1010 || H < 760) {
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
	glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);

	/* piglit: gl-1.0-edgeflag, scaled up (verticals' flags clear) */
	glColor4f(0.0f, 1.0f, 0.0f, 1.0f);
	glBegin(GL_POLYGON);
	glEdgeFlag(GL_TRUE);
	glVertex2f(30.5f, 610.5f);
	glEdgeFlag(GL_FALSE);
	glVertex2f(150.5f, 610.5f);
	glEdgeFlag(GL_TRUE);
	glVertex2f(150.5f, 730.5f);
	glEdgeFlag(GL_FALSE);
	glVertex2f(30.5f, 730.5f);
	glEnd();
	glEdgeFlag(GL_TRUE);

	/* ones: all-TRUE array, and the packed reference 130 px right */
	ring(8, 1, 240, 650, 50.0f, 50.0f, 0.3927f);
	memset(vflag, GL_TRUE, sizeof(vflag));
	draw_polygon(8, 1);
	shift(8, 130, 0);
	draw_polygon(8, 0);

	/* alt: alternating flags, packed reference 130 px right */
	ring(8, 1, 500, 650, 50.0f, 50.0f, 0.3927f);
	for (i = 0; i < 8; i++)
		vflag[i] = (i & 1) ? GL_FALSE : GL_TRUE;
	draw_polygon(8, 1);
	shift(8, 130, 0);
	draw_polygon(8, 0);

	/* imm: the same polygon at alt + 260, glEdgeFlag per vertex */
	ring(8, 1, 760, 650, 50.0f, 50.0f, 0.3927f);
	glBegin(GL_POLYGON);
	for (i = 0; i < 8; i++) {
		glEdgeFlag(vflag[i]);
		glColor4fv(&vc[i * 4]);
		glVertex3fv(&vx[i * 3]);
	}
	glEnd();
	glEdgeFlag(GL_TRUE);

	/* indexed: at alt + 390, glDrawElements over a reversed array */
	{
		static float rx[8 * 3], rc[8 * 4];
		static GLboolean rf[8];
		static const GLushort order[8] = { 7, 6, 5, 4, 3, 2, 1, 0 };

		ring(8, 1, 890, 650, 50.0f, 50.0f, 0.3927f);
		for (i = 0; i < 8; i++) {
			memcpy(&rx[(7 - i) * 3], &vx[i * 3], 3 * sizeof(float));
			memcpy(&rc[(7 - i) * 4], &vc[i * 4], 4 * sizeof(float));
			rf[7 - i] = vflag[i];
		}
		glEnableClientState(GL_VERTEX_ARRAY);
		glEnableClientState(GL_COLOR_ARRAY);
		glEnableClientState(GL_EDGE_FLAG_ARRAY);
		glVertexPointer(3, GL_FLOAT, 0, rx);
		glColorPointer(4, GL_FLOAT, 0, rc);
		glEdgeFlagPointer(0, rf);
		glDrawElements(GL_POLYGON, 8, GL_UNSIGNED_SHORT, order);
		glDisableClientState(GL_EDGE_FLAG_ARRAY);
		glDisableClientState(GL_COLOR_ARRAY);
		glDisableClientState(GL_VERTEX_ARRAY);
	}

	/* point: POINT faces, alternating flags, packed reference +130 */
	glPolygonMode(GL_FRONT_AND_BACK, GL_POINT);
	ring(8, 1, 240, 510, 50.0f, 50.0f, 0.3927f);
	draw_polygon(8, 1);
	shift(8, 130, 0);
	draw_polygon(8, 0);

	/* twosided: front LINE / back FILL, a clockwise octagon */
	glPolygonMode(GL_FRONT, GL_LINE);
	glPolygonMode(GL_BACK, GL_FILL);
	ring(8, 0, 500, 510, 50.0f, 50.0f, -0.3927f);
	draw_polygon(8, 1);
	shift(8, 130, 0);
	draw_polygon(8, 0);
	glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);

	/* big: 1500 vertices, no edge flags */
	ring(1500, 1, 175, 175, 150.0f, 150.0f, 0.0f);
	draw_polygon(1500, 0);

	/* bigedge: vertices 300..699 hidden */
	ring(1500, 1, 515, 175, 150.0f, 150.0f, 0.0f);
	memset(vflag, GL_TRUE, sizeof(vflag));
	for (i = 300; i < 700; i++)
		vflag[i] = GL_FALSE;
	draw_polygon(1500, 1);

	/* quads: gl-1.0-edgeflag-quads, scaled (the draw module's) */
	glColor4f(0.0f, 1.0f, 0.0f, 1.0f);
	glBegin(GL_QUADS);
	glEdgeFlag(GL_TRUE);
	glVertex2f(720.5f, 470.5f);
	glEdgeFlag(GL_FALSE);
	glVertex2f(830.5f, 470.5f);
	glEdgeFlag(GL_TRUE);
	glVertex2f(830.5f, 550.5f);
	glEdgeFlag(GL_FALSE);
	glVertex2f(720.5f, 550.5f);
	glEdgeFlag(GL_TRUE);
	glVertex2f(860.5f, 470.5f);
	glEdgeFlag(GL_FALSE);
	glVertex2f(980.5f, 470.5f);
	glEdgeFlag(GL_TRUE);
	glVertex2f(980.5f, 550.5f);
	glEdgeFlag(GL_FALSE);
	glVertex2f(860.5f, 550.5f);
	glEnd();
	glEdgeFlag(GL_TRUE);
	glFinish();

	/* ---- the checks ---- */
	check(lit_near(90.5f, 610.5f, 1) && lit_near(90.5f, 730.5f, 1) &&
	      !lit_near(30.5f, 670.5f, 2) && !lit_near(150.5f, 670.5f, 2),
	      "piglit: horizontal edges drawn, vertical edges hidden");

	compare_shifted(&regions[1], 130, 0, 1,
			"ones: an all-TRUE edge-flag array == no array");

	ring(8, 1, 500, 650, 50.0f, 50.0f, 0.3927f);
	for (i = 0; i < 8; i++)
		vflag[i] = (i & 1) ? GL_FALSE : GL_TRUE;
	compare_shifted(&regions[2], 130, 1, 1,
			"alt: every drawn pixel as the packed octagon draws it");
	check_midpoints(8, "alt");
	check_only_flagged(&regions[2], 8, 2.0f, "alt");
	shift(8, 260, 0);
	check_midpoints(8, "imm");
	shift(8, 130, 0);
	check_midpoints(8, "indexed");
	{
		const struct region a = { "alt", 440, 590, 120, 120 };
		unsigned la, lb, lc;
		uint64_t ha = hash_rect(a.x, a.y, a.w, a.h, &la);
		uint64_t hb = hash_rect(a.x + 260, a.y, a.w, a.h, &lb);
		uint64_t hc = hash_rect(a.x + 390, a.y, a.w, a.h, &lc);

		check(ha == hb && la == lb, "imm == alt (glEdgeFlag per vertex)");
		check(ha == hc && la == lc,
		      "indexed == alt (glDrawElements, reversed array)");
	}

	/* point: lit exactly at the flagged vertices, as the packed points */
	ring(8, 1, 240, 510, 50.0f, 50.0f, 0.3927f);
	compare_shifted(&regions[5], 130, 1, 1,
			"point: every drawn point as the packed octagon draws it");
	{
		int bad = 0;

		for (i = 0; i < 8; i++)
			if (lit_near(vx[i * 3], vx[i * 3 + 1], 1) != !!vflag[i])
				bad++;
		check(!bad, "point: flagged vertices drawn, the others not");
	}

	compare_shifted(&regions[6], 130, 0, 1,
			"twosided: the back-facing octagon fills as without flags");

	/* big: a closed outline, nothing inside */
	ring(1500, 1, 175, 175, 150.0f, 150.0f, 0.0f);
	{
		int gaps = 0;

		for (i = 0; i < 1500; i += 25)
			gaps += !lit_near(vx[i * 3], vx[i * 3 + 1], 1);
		check(!gaps, "big: the outline is drawn all round");
	}
	check_interior_clear(175, 175, 146.0f, "big");

	ring(1500, 1, 515, 175, 150.0f, 150.0f, 0.0f);
	memset(vflag, GL_TRUE, sizeof(vflag));
	for (i = 300; i < 700; i++)
		vflag[i] = GL_FALSE;
	{
		int bad = 0;

		for (i = 0; i < 1500; i += 25) {
			int hidden = i >= 310 && i < 690;
			int shown = i < 290 || i >= 710;

			if (hidden && lit_near(vx[i * 3], vx[i * 3 + 1], 1))
				bad++;
			if (shown && !lit_near(vx[i * 3], vx[i * 3 + 1], 1))
				bad++;
		}
		check(!bad, "bigedge: the hidden arc is clear, the rest drawn");
	}
	check_interior_clear(515, 175, 146.0f, "bigedge");
	/* In the control run both are the draw module's, and its colours with
	 * and without an edge-flag output differ by 1 LSB on some pixels
	 * (measured 2026-11-06): reported there, not judged. */
	compare_shifted(&regions[8], -340, 1, 1,
			"bigedge: every drawn pixel as big draws it");

	check(lit_near(775.5f, 470.5f, 1) && lit_near(775.5f, 550.5f, 1) &&
	      !lit_near(720.5f, 510.5f, 2) && !lit_near(830.5f, 510.5f, 2) &&
	      lit_near(920.5f, 470.5f, 1) && !lit_near(980.5f, 510.5f, 2),
	      "quads: horizontal edges drawn, vertical edges hidden");

	/* `mask` is which pixels are lit: the gate compares it with the
	 * control run's, region by region.  The colours are not compared
	 * across runs -- the draw module's line colours and the engine's
	 * differ by 1 LSB on a few pixels (2026-11-06). */
	for (r = 0; r < sizeof(regions) / sizeof(regions[0]); r++) {
		unsigned lit;
		uint64_t mask;
		uint64_t hs = hash_rect_mask(regions[r].x, regions[r].y,
					     regions[r].w, regions[r].h, &lit,
					     &mask);

		printf("region %-8s hash %016llx mask %016llx lit %u\n",
		       regions[r].name, (unsigned long long)hs,
		       (unsigned long long)mask, lit);
	}

	glXMakeCurrent(dpy, None, NULL);
	glXDestroyContext(dpy, ctx);
	XDestroyWindow(dpy, win);
	XCloseDisplay(dpy);
	printf(failures ? "== FAIL: %d failure(s) ==\n"
			: "== PASS: %d failure(s) ==\n", failures);
	return failures ? 1 : 0;
}
