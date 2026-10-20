// SPDX-License-Identifier: MIT
/*
 * glwcoffset -- how much depth offset does glPolygonOffset really add, on
 * every path that can draw the primitive?
 *
 * Three paths can rasterize a polygon here, and each owns polygon offset
 * differently:
 *   - hardware T&L: the Cougar applies it per fragment (register 7/3/4 bit
 *     0x800000 with registers 13/14, docs/10-fragment-pipeline.md);
 *   - the draw module (CPU T&L, WILDCAT_HWTL=0 or any HW T&L decline): its
 *     offset stage moves the window z of every vertex, and the hardware is
 *     armed again from the same rasterizer state when the batch is triangles;
 *   - softpipe (WILDCAT_NATIVE=0): the draw module's stage alone.
 * The suspicion this probe settles is the middle one: offset applied twice.
 *
 * Every arm draws one quad in GL_QUADS at object z = 0 under
 * glOrtho(-1,1,-1,1,-1,1), so its window depth is 0.5, reads the depth at a
 * pixel the quad covers with offset disabled, then again with it enabled, and
 * reports the difference in 24-bit depth LSBs (read back as GL_UNSIGNED_INT,
 * >> 8, so the arithmetic is exact).
 *
 * Arms (GLWCOFFSET_ARM=, default all):
 *   units      FILL, glPolygonOffset(0, U), U = +64 and -64: U * r LSBs, where
 *              r (the "minimum resolvable difference") is implementation-
 *              defined -- 1 LSB on the hardware's own rule, 2 on the draw
 *              module's (mrd * 2).  Either is accepted; 3 is the double.
 *   factor     FILL, a quad sloped in x (window dz/dx = 0.5 / W), offset
 *              factor F = 4, units 0: F * 0.5 / W of the depth range.
 *   fillonly   FILL with only GL_POLYGON_OFFSET_LINE enabled: no offset.
 *   line       GL_LINE faces with GL_POLYGON_OFFSET_LINE, U = +64: offset on
 *              the edge pixels.
 *   lineonly   GL_LINE faces with only GL_POLYGON_OFFSET_FILL: no offset.
 *   point      GL_POINT faces (size 3) with GL_POLYGON_OFFSET_POINT, U = +64.
 *   pointonly  GL_POINT faces with only GL_POLYGON_OFFSET_FILL: no offset.
 *   linefactor GL_LINE faces of the factor arm's sloped quad with
 *              GL_POLYGON_OFFSET_LINE, F = 4, units 0: GL takes the POLYGON's
 *              slope for its edges, so the factor arm's F * max|dz/dx|, read
 *              on the left edge (across the slope)
 *   linefactorx the same read on the bottom edge (along the slope)
 *   pointfactor the same for GL_POINT faces
 * The Cougar's line / point offset bits add the units but never a slope term
 * -- 0 on all three factor arms even with the vendor's routine class 0x1a and
 * outputs 0xb9 / 0x9b (findings/phase7_dri/face_offset_attempt_*.patch) -- so
 * these faces stay on the draw module, which offsets the triangle before its
 * unfilled stage splits it.
 *
 * Run it on each path and compare.  The gate runs it natively and with
 * WILDCAT_HWTL=0, and requires the same verdict from both.
 *
 * Build and run on the blade (X must be UP):
 *   gcc -O2 -Wall -Wextra -std=c99 -o glwcoffset glwcoffset.c -lGL -lX11
 *   /root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 DISPLAY=:1 \
 *      /root/wildcat/probe/glwcoffset
 */
#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
static unsigned W, H;
/* linefactorx: read the LINE face's bottom edge (along the slope) instead of
 * its left edge (across it). */
static int bottom_edge;
static GLuint *row;

static void check(int ok, const char *what)
{
	printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what);
	if (!ok)
		failures++;
}

/* 24-bit depth at window (x, y), exact. */
static long depth_at(unsigned x, unsigned y)
{
	GLuint d = 0;

	glReadPixels((GLint)x, (GLint)y, 1, 1, GL_DEPTH_COMPONENT,
		     GL_UNSIGNED_INT, &d);
	return (long)(d >> 8);
}

/* First pixel of row y, scanning from x0 rightwards, whose depth is not the
 * clear value: the quad's left edge in LINE mode. */
static int first_written(unsigned y, unsigned x0, unsigned *x)
{
	unsigned i;

	glReadPixels(0, (GLint)y, (GLsizei)W, 1, GL_DEPTH_COMPONENT,
		     GL_UNSIGNED_INT, row);
	for (i = x0; i < W; i++)
		if ((row[i] >> 8) != 0xffffffu) {
			*x = i;
			return 1;
		}
	return 0;
}

/* First pixel of column x, scanning upwards from y0, whose depth is not the
 * clear value: the quad's bottom edge in LINE mode. */
static int first_written_up(unsigned x, unsigned y0, unsigned *y)
{
	unsigned j;

	for (j = y0; j < H; j++)
		if (depth_at(x, j) != 0xffffffL) {
			*y = j;
			return 1;
		}
	return 0;
}

/* Any written pixel in the (2k+1)^2 box around (cx, cy): a POINT face's
 * vertex. */
static int written_near(unsigned cx, unsigned cy, unsigned k,
			unsigned *x, unsigned *y)
{
	unsigned i, j;

	for (j = cy - k; j <= cy + k; j++)
		for (i = cx - k; i <= cx + k; i++)
			if (depth_at(i, j) != 0xffffffL) {
				*x = i;
				*y = j;
				return 1;
			}
	return 0;
}

/* The quad, x in [x0, x1], y in [-0.5, 0.5]; z = slope * x. */
static void quad(float x0, float x1, float slope)
{
	glBegin(GL_QUADS);
	glVertex3f(x0, -0.5f, slope * x0);
	glVertex3f(x1, -0.5f, slope * x1);
	glVertex3f(x1, 0.5f, slope * x1);
	glVertex3f(x0, 0.5f, slope * x0);
	glEnd();
}

enum face { FILL, LINE, POINT };

static void set_face(enum face f)
{
	glPolygonMode(GL_FRONT_AND_BACK, f == FILL ? GL_FILL :
		      f == LINE ? GL_LINE : GL_POINT);
}

static void offset_enables(int fill, int line, int point)
{
	(fill ? glEnable : glDisable)(GL_POLYGON_OFFSET_FILL);
	(line ? glEnable : glDisable)(GL_POLYGON_OFFSET_LINE);
	(point ? glEnable : glDisable)(GL_POLYGON_OFFSET_POINT);
}

/*
 * Draw the quad twice -- offset off, then on -- and return the depth
 * difference at the probe pixel in LSBs (offset depth minus plain depth).
 * `locate` picks the pixel from the plain draw: the quad centre for FILL,
 * the left edge for LINE, the lower-left vertex for POINT.
 */
static int measure(enum face f, float factor, float units, int fill,
		   int line, int point, float slope, long *delta,
		   unsigned *px, unsigned *py)
{
	unsigned x = W / 2, y = H / 2;
	long d0, d1;

	set_face(f);
	glPolygonOffset(factor, units);

	offset_enables(0, 0, 0);
	glClear(GL_DEPTH_BUFFER_BIT | GL_COLOR_BUFFER_BIT);
	quad(-0.5f, 0.5f, slope);
	if (f == LINE && bottom_edge) {
		if (!first_written_up(W / 2 + W / 16, H / 8, &y))
			return 0;
		x = W / 2 + W / 16;
	} else if (f == LINE) {
		if (!first_written(H / 2, W / 8, &x))
			return 0;
	} else if (f == POINT) {
		if (!written_near(W / 4, H / 4, 4, &x, &y))
			return 0;
	}
	d0 = depth_at(x, y);

	offset_enables(fill, line, point);
	glClear(GL_DEPTH_BUFFER_BIT | GL_COLOR_BUFFER_BIT);
	quad(-0.5f, 0.5f, slope);
	d1 = depth_at(x, y);
	offset_enables(0, 0, 0);

	*delta = d1 - d0;
	*px = x;
	*py = y;
	printf("    pixel (%u,%u): plain %ld, offset %ld, delta %+ld LSB\n",
	       x, y, d0, d1, *delta);
	return d0 != 0xffffffL;
}

/* U units of r: accept r = 1 (hardware) or r = 2 (draw module), 10%. */
static void expect_units(long delta, float units, const char *what)
{
	double per = (double)delta / (double)units;
	char label[200];

	snprintf(label, sizeof(label),
		 "%s: %+ld LSB for %+g units = %.3f LSB per unit (1 or 2; "
		 "3 is the double offset)", what, delta, (double)units, per);
	check((per > 0.9 && per < 1.1) || (per > 1.8 && per < 2.2), label);
	printf("RESULT %s per_unit=%.3f\n", what, per);
}

static void expect_none(long delta, const char *what)
{
	char label[200];

	snprintf(label, sizeof(label), "%s: %+ld LSB (no offset applies)",
		 what, delta);
	check(labs(delta) <= 1, label);
	printf("RESULT %s delta=%ld\n", what, delta);
}

int main(void)
{
	static int attribs[] = {
		GLX_RGBA, GLX_DOUBLEBUFFER, GLX_DEPTH_SIZE, 24,
		GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8, None
	};
	static const char *const names[] = {
		"units", "factor", "fillonly", "line", "lineonly", "point",
		"pointonly", "linefactor", "pointfactor", "linefactorx"
	};
	const unsigned narms = sizeof(names) / sizeof(names[0]);
	Display *dpy;
	XVisualInfo *vi;
	GLXContext ctx;
	XSetWindowAttributes swa;
	Window win;
	const char *renderer, *arm;
	unsigned arm_first = 0, arm_end = narms, a, x, y;
	GLint depth_bits = 0;
	long delta;
	int native;

	arm = getenv("GLWCOFFSET_ARM");
	if (arm && *arm && strcmp(arm, "all")) {
		for (a = 0; a < narms; a++)
			if (!strcmp(arm, names[a]))
				break;
		if (a == narms) {
			fprintf(stderr, "GLWCOFFSET_ARM must be units, factor, "
					"fillonly, line, lineonly, point, "
					"pointonly, linefactor, pointfactor, "
					"linefactorx or all\n");
			return 2;
		}
		arm_first = a;
		arm_end = a + 1;
	}

	dpy = XOpenDisplay(NULL);
	if (!dpy) {
		fprintf(stderr, "glwcoffset: cannot open DISPLAY (X must be up)\n");
		return 1;
	}
	W = (unsigned)DisplayWidth(dpy, DefaultScreen(dpy));
	H = (unsigned)DisplayHeight(dpy, DefaultScreen(dpy));
	row = calloc(W, sizeof(*row));
	vi = glXChooseVisual(dpy, DefaultScreen(dpy), attribs);
	if (!vi || !row) {
		fprintf(stderr, "glwcoffset: no double-buffered RGBA visual "
				"with a 24-bit depth buffer\n");
		return 1;
	}
	ctx = glXCreateContext(dpy, vi, NULL, True);
	memset(&swa, 0, sizeof(swa));
	swa.colormap = XCreateColormap(dpy, RootWindow(dpy, vi->screen),
				       vi->visual, AllocNone);
	swa.event_mask = ExposureMask | StructureNotifyMask;
	win = XCreateWindow(dpy, RootWindow(dpy, vi->screen), 0, 0, W, H, 0,
			    vi->depth, InputOutput, vi->visual,
			    CWColormap | CWEventMask, &swa);
	XStoreName(dpy, win, "glwcoffset");
	XMapWindow(dpy, win);
	XSync(dpy, False);
	if (!ctx || !glXMakeCurrent(dpy, win, ctx)) {
		fprintf(stderr, "glwcoffset: context/make-current failed\n");
		return 1;
	}
	renderer = (const char *)glGetString(GL_RENDERER);
	glGetIntegerv(GL_DEPTH_BITS, &depth_bits);
	printf("GL_RENDERER: %s\nwindow     : %ux%u, %d depth bits\n",
	       renderer ? renderer : "(null)", W, H, depth_bits);
	native = renderer && strstr(renderer, "native draw submission") != NULL;
	if (!getenv("GLWCOFFSET_ANY_RENDERER")) {
		check(native, "the native draw path is installed");
		if (!native) {
			printf("== FAIL: not measuring the hardware ==\n");
			return 1;
		}
	}
	check(depth_bits == 24, "the depth buffer is 24 bits");

	glViewport(0, 0, (GLsizei)W, (GLsizei)H);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrtho(-1.0, 1.0, -1.0, 1.0, -1.0, 1.0);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glEnable(GL_DEPTH_TEST);
	glDepthFunc(GL_ALWAYS);
	glDisable(GL_CULL_FACE);
	glDisable(GL_LIGHTING);
	glDisable(GL_TEXTURE_2D);
	glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
	glClearDepth(1.0);
	glColor3f(1.0f, 1.0f, 1.0f);
	glPointSize(3.0f);

	for (a = arm_first; a < arm_end; a++) {
		const char *n = names[a];

		printf("\n-- %s arm --\n", n);
		if (!strcmp(n, "units")) {
			if (measure(FILL, 0.0f, 64.0f, 1, 0, 0, 0.0f, &delta,
				    &x, &y))
				expect_units(delta, 64.0f, "fill units +64");
			else
				check(0, "fill units +64: the quad was drawn");
			if (measure(FILL, 0.0f, -64.0f, 1, 0, 0, 0.0f, &delta,
				    &x, &y))
				expect_units(delta, -64.0f, "fill units -64");
			else
				check(0, "fill units -64: the quad was drawn");
		} else if (!strcmp(n, "factor")) {
			/*
			 * Object z = 0.5 x, eye z the same, NDC z = -z, window
			 * depth (1 - z) / 2: 0.25 per object unit of x, and
			 * one object unit is W / 2 pixels, so |dz/dx| =
			 * 0.5 / W.  F = 4 gives 2 / W of the depth range.
			 */
			double want = 4.0 * 0.5 / (double)W * 16777215.0;
			char label[200];

			if (measure(FILL, 4.0f, 0.0f, 1, 0, 0, 0.5f, &delta,
				    &x, &y)) {
				snprintf(label, sizeof(label),
					 "fill factor 4: %+ld LSB, GL's "
					 "F*max|dz/dx| = %.0f (ratio %.3f; 2 "
					 "is the double offset)", delta, want,
					 (double)delta / want);
				check(fabs((double)delta / want - 1.0) < 0.05,
				      label);
				printf("RESULT fill factor ratio=%.3f\n",
				       (double)delta / want);
			} else {
				check(0, "fill factor: the quad was drawn");
			}
		} else if (!strcmp(n, "fillonly")) {
			if (measure(FILL, 0.0f, 64.0f, 0, 1, 1, 0.0f, &delta,
				    &x, &y))
				expect_none(delta, "FILL face, LINE+POINT "
					    "offset enabled");
			else
				check(0, "fillonly: the quad was drawn");
		} else if (!strcmp(n, "line")) {
			if (measure(LINE, 0.0f, 64.0f, 0, 1, 0, 0.0f, &delta,
				    &x, &y))
				expect_units(delta, 64.0f, "line units +64");
			else
				check(0, "line: an edge pixel was found");
		} else if (!strcmp(n, "lineonly")) {
			if (measure(LINE, 0.0f, 64.0f, 1, 0, 1, 0.0f, &delta,
				    &x, &y))
				expect_none(delta, "LINE face, FILL+POINT "
					    "offset enabled");
			else
				check(0, "lineonly: an edge pixel was found");
		} else if (!strcmp(n, "point")) {
			if (measure(POINT, 0.0f, 64.0f, 0, 0, 1, 0.0f, &delta,
				    &x, &y))
				expect_units(delta, 64.0f, "point units +64");
			else
				check(0, "point: a vertex pixel was found");
		} else if (!strcmp(n, "pointonly")) {
			if (measure(POINT, 0.0f, 64.0f, 1, 1, 0, 0.0f, &delta,
				    &x, &y))
				expect_none(delta, "POINT face, FILL+LINE "
					    "offset enabled");
			else
				check(0, "pointonly: a vertex pixel was found");
		} else if (!strcmp(n, "linefactor") ||
			   !strcmp(n, "linefactorx") ||
			   !strcmp(n, "pointfactor")) {
			/* The factor arm's quad and F: the polygon's slope. */
			const int line = strcmp(n, "pointfactor") != 0;

			bottom_edge = !strcmp(n, "linefactorx");
			double want = 4.0 * 0.5 / (double)W * 16777215.0;
			char label[200];

			if (measure(line ? LINE : POINT, 4.0f, 0.0f, 0, line,
				    !line, 0.5f, &delta, &x, &y)) {
				snprintf(label, sizeof(label),
					 "%s factor 4: %+ld LSB, the polygon's "
					 "F*max|dz/dx| = %.0f (ratio %.3f)",
					 line ? "LINE face" : "POINT face", delta,
					 want, (double)delta / want);
				check(fabs((double)delta / want - 1.0) < 0.05,
				      label);
				printf("RESULT %s factor ratio=%.3f\n", n,
				       (double)delta / want);
			} else {
				check(0, "the face was drawn");
			}
		}
		glXSwapBuffers(dpy, win);
	}
	check(glGetError() == GL_NO_ERROR, "no GL error");

	glXMakeCurrent(dpy, None, NULL);
	glXDestroyContext(dpy, ctx);
	XDestroyWindow(dpy, win);
	XCloseDisplay(dpy);
	free(row);
	printf("\n== %s (%d failure%s) ==\n", failures ? "FAIL" : "PASS",
	       failures, failures == 1 ? "" : "s");
	return failures ? 1 : 0;
}
