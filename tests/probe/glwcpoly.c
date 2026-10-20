// SPDX-License-Identifier: MIT
/*
 * glwcpoly -- does glPolygonMode GL_LINE / GL_POINT run on the geometry engine?
 *
 * The vendor never leaves Tomcat for polygon mode: the five vertex-mode words
 * carry a per-face term (FILL 0x2, LINE 0x800001, POINT 0x800000), differing
 * faces select the culling routine class, and the generated edges / vertices
 * rasterize with the ordinary Cougar line / point registers
 * (the documentation set in docs/).  Mesa used to
 * divert every such draw to the CPU draw module.  This probe draws ONE
 * triangle whose vertices sit on pixel centres under an orthographic
 * projection, so every edge midpoint and vertex is a known pixel:
 *
 *      C = (500.5, 700.5)
 *     / \            left edge midpoint  (300, 400)
 *    /   \           right edge midpoint (700, 400)
 *   A-----B          bottom edge         y = 100, x in 100..900
 *  (100.5,100.5) (900.5,100.5)
 *
 * and reads: the interior (must be the clear colour unless FILL), the three
 * edge midpoints (lit under LINE), the three vertices (lit under POINT), and
 * rows next to the bottom edge (line width).
 *
 * Arms (GLWCPOLY_ARM=, the gate runs all):
 *   fill      FILL/FILL sanity: interior lit (boundary pixels are not owned
 *             by a filled triangle -- measured on both paths)
 *   line      LINE/LINE, width 1: edges lit, interior and row 102 clear
 *   wide      LINE/LINE, glLineWidth(3): rows 99 and 101 lit, 103 clear
 *   point     POINT/POINT, size 1: vertices lit, edges and interior clear
 *   twosided  front LINE + back FILL, then front FILL + back LINE, each drawn
 *             CCW (front-facing) and CW (back-facing); then GL_CULL_FACE on a
 *             CW triangle under LINE draws nothing
 *   pointsmooth POINT/POINT under GL_POINT_SMOOTH, size 2.5 (ABI 1.78): the
 *             7x7 pixels round each vertex must equal what smooth GL_POINTS
 *             draw at the same three positions (the vendor moves the raster
 *             output to 0xb5 and the clip output to 0x9c for the face, on the
 *             cull-class routine; GL_POINTS use 0xb6), and the edges stay clear
 *   linepoint front LINE + back POINT: the CCW (front) triangle draws its
 *             edges, the CW (back) one only its vertices.  The stream needs
 *             both the line and the point raster block; with only the line
 *             block the kernel refused the whole submission.
 *   twosided3d front LINE + back FILL and the reverse beside a 3D texture (a
 *             white 2x2x2 map under GL_REPLACE)
 *   twosided2u the same beside two units (white 2D maps, both MODULATE with a
 *             per-vertex white -- the two-unit program the driver reads).
 *             Both are the complex class with differing faces, whose routine
 *             0x22 draws them nondeterministically (the same draw right in one
 *             run and with the previous faces' modes in the next), so the
 *             driver hands them to the draw module -- before, a refusal at
 *             begin dropped them, nothing drawn.  The gate requires that
 *             fallback reason.
 *   quadtwosided (ABI 1.89) differing faces on a native GL_QUADS and
 *             GL_QUAD_STRIP rectangle, drawn front- and back-facing: front
 *             LINE/back FILL, front FILL/back POINT, front POINT/back LINE
 *             -- the facing face's mode, edges without a diagonal
 *   polytwosided (ABI 1.89) the same with GL_POLYGON, routine 0x25
 *
 * Refuses to report unless GL_RENDERER says the native path is installed, and
 * the gate additionally forbids the draw-module fallback counter, so a correct
 * picture from the draw module's unfilled stage cannot pass as hardware.
 *
 * Build and run on the blade (X must be UP):
 *   gcc -O2 -Wall -Wextra -std=c99 -o glwcpoly glwcpoly.c -lGL -lX11 -lm
 *   cd /root/mesa && meson devenv -C b-wildcat \
 *      env WILDCAT_NATIVE=1 DISPLAY=:1 /root/wildcat/probe/glwcpoly
 */
#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TOL		8

/* Vertex pixels; the vertices are drawn at these + 0.5. */
#define AX 100
#define AY 100
#define BX 900
#define BY 100
#define CX 500
#define CY 700

static int failures;

static void check(int ok, const char *what)
{
	printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what);
	if (!ok)
		failures++;
}

static void read_px(unsigned x, unsigned y, unsigned char px[4])
{
	glReadPixels((GLint)x, (GLint)y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
}

static int near_rgb(const unsigned char px[4], unsigned r, unsigned g,
		    unsigned b)
{
	return abs((int)px[0] - (int)r) <= TOL &&
	       abs((int)px[1] - (int)g) <= TOL &&
	       abs((int)px[2] - (int)b) <= TOL;
}

/* `lit` = the triangle colour (white); otherwise the clear colour (blue). */
static void expect(unsigned x, unsigned y, int lit, const char *what)
{
	unsigned char px[4];
	char label[200];

	read_px(x, y, px);
	snprintf(label, sizeof(label), "(%u,%u) %s is %s: %u/%u/%u", x, y, what,
		 lit ? "drawn" : "clear", px[0], px[1], px[2]);
	check(lit ? near_rgb(px, 255, 255, 255) : near_rgb(px, 0, 0, 255),
	      label);
}

/* The n-gon arms' rectangle: (AX,AY)..(BX,QY), drawn at pixel centres.
 * `mode` is GL_QUADS or GL_POLYGON -- four vertices either way, so the two
 * arms share every expectation and differ only in the routine they run
 * (the ordinary one for quads, 0x25 for the unfilled polygon). */
#define QY 700

static void draw_rect_ngon_wound(GLenum mode, int ccw)
{
	glClearColor(0.0f, 0.0f, 1.0f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	glColor3f(1.0f, 1.0f, 1.0f);
	glBegin(mode);
	glVertex2f(AX + 0.5f, AY + 0.5f);
	if (mode == GL_QUAD_STRIP) {
		/* One strip quad is v0 v1 v3 v2. */
		if (ccw) {
			glVertex2f(BX + 0.5f, AY + 0.5f);
			glVertex2f(AX + 0.5f, QY + 0.5f);
		} else {
			glVertex2f(AX + 0.5f, QY + 0.5f);
			glVertex2f(BX + 0.5f, AY + 0.5f);
		}
		glVertex2f(BX + 0.5f, QY + 0.5f);
	} else if (ccw) {
		glVertex2f(BX + 0.5f, AY + 0.5f);
		glVertex2f(BX + 0.5f, QY + 0.5f);
		glVertex2f(AX + 0.5f, QY + 0.5f);
	} else {
		glVertex2f(AX + 0.5f, QY + 0.5f);
		glVertex2f(BX + 0.5f, QY + 0.5f);
		glVertex2f(BX + 0.5f, AY + 0.5f);
	}
	glEnd();
	glFinish();
}

static void draw_rect_ngon(GLenum mode)
{
	draw_rect_ngon_wound(mode, 1);
}

static void expect_rect_edges(int lit)
{
	expect((AX + BX) / 2, AY, lit, "bottom edge midpoint");
	expect((AX + BX) / 2, QY, lit, "top edge midpoint");
	expect(AX, (AY + QY) / 2, lit, "left edge midpoint");
	expect(BX, (AY + QY) / 2, lit, "right edge midpoint");
}

static void expect_rect_corners(int lit)
{
	expect(AX, AY, lit, "corner (AX,AY)");
	expect(BX, AY, lit, "corner (BX,AY)");
	expect(BX, QY, lit, "corner (BX,QY)");
	expect(AX, QY, lit, "corner (AX,QY)");
}

static void expect_rect_diagonals_clear(void)
{
	expect((AX + BX) / 2, (AY + QY) / 2, 0,
	       "centre (both diagonals' midpoint)");
	expect((AX + BX) / 2 - 100, (AY + QY) / 2 - 75, 0,
	       "on the A-to-(BX,QY) diagonal, off centre");
	expect((AX + BX) / 2 + 100, (AY + QY) / 2 - 75, 0,
	       "on the (BX,AY)-to-(AX,QY) diagonal, off centre");
}

static void expect_rect_filled(void)
{
	expect((AX + BX) / 2, (AY + QY) / 2, 1, "centre (filled)");
	expect(AX + 50, AY + 50, 1, "lower-left interior");
	expect(BX - 50, QY - 50, 1, "upper-right interior");
}

/*
 * ABI 1.89: the two faces in different modes on one n-gon.  The facing
 * picks the face: the front-facing (CCW) rectangle takes the front mode,
 * the back-facing (CW) one the back mode.  LINE is four edges and no
 * diagonal, POINT the four corners only, FILL the interior.
 */
static void twosided_ngon(GLenum mode, const char *name)
{
	printf("   %s: front LINE, back FILL; CCW (front-facing)\n", name);
	glPolygonMode(GL_FRONT, GL_LINE);
	glPolygonMode(GL_BACK, GL_FILL);
	draw_rect_ngon_wound(mode, 1);
	expect_rect_edges(1);
	expect_rect_diagonals_clear();
	printf("   %s: front LINE, back FILL; CW (back-facing)\n", name);
	draw_rect_ngon_wound(mode, 0);
	expect_rect_filled();
	printf("   %s: front FILL, back POINT; CCW (front-facing)\n", name);
	glPolygonMode(GL_FRONT, GL_FILL);
	glPolygonMode(GL_BACK, GL_POINT);
	draw_rect_ngon_wound(mode, 1);
	expect_rect_filled();
	printf("   %s: front FILL, back POINT; CW (back-facing)\n", name);
	draw_rect_ngon_wound(mode, 0);
	expect_rect_corners(1);
	expect_rect_edges(0);
	expect((AX + BX) / 2, (AY + QY) / 2, 0, "interior");
	printf("   %s: front POINT, back LINE; CW (back-facing)\n", name);
	glPolygonMode(GL_FRONT, GL_POINT);
	glPolygonMode(GL_BACK, GL_LINE);
	draw_rect_ngon_wound(mode, 0);
	expect_rect_edges(1);
	expect_rect_diagonals_clear();
	glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
}

/* The textured arms' per-vertex coordinates: 0 none, 1 one unit (s,t,r),
 * 2 two units.  A texture sampled at a constant coordinate compiles to a
 * program the driver does not read, so they must vary. */
static int tri_texcoords;

static void tri_vertex(float x, float y, float c)
{
	if (tri_texcoords)
		glMultiTexCoord3f(GL_TEXTURE0, c, c, c);
	if (tri_texcoords == 2) {
		glMultiTexCoord2f(GL_TEXTURE1, c, 1.0f - c);
		glColor3f(1.0f, 1.0f, 1.0f);	/* a COLOR varying */
	}
	glVertex2f(x, y);
}

static void draw_triangle(int ccw)
{
	glClearColor(0.0f, 0.0f, 1.0f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	glColor3f(1.0f, 1.0f, 1.0f);
	glBegin(GL_TRIANGLES);
	if (ccw) {
		tri_vertex(AX + 0.5f, AY + 0.5f, 0.1f);
		tri_vertex(BX + 0.5f, BY + 0.5f, 0.5f);
		tri_vertex(CX + 0.5f, CY + 0.5f, 0.9f);
	} else {
		tri_vertex(AX + 0.5f, AY + 0.5f, 0.1f);
		tri_vertex(CX + 0.5f, CY + 0.5f, 0.9f);
		tri_vertex(BX + 0.5f, BY + 0.5f, 0.5f);
	}
	glEnd();
	glFinish();
}

static void expect_edges(int lit)
{
	expect((AX + CX) / 2, (AY + CY) / 2, lit, "left edge midpoint");
	expect((BX + CX) / 2, (BY + CY) / 2, lit, "right edge midpoint");
	expect((AX + BX) / 2, AY, lit, "bottom edge midpoint");
	expect(AX + 200, AY, lit, "bottom edge, left of centre");
}

static void expect_vertices(int lit)
{
	expect(AX, AY, lit, "vertex A");
	expect(BX, BY, lit, "vertex B");
	expect(CX, CY, lit, "vertex C");
}

static void expect_interior(int lit)
{
	expect(CX, 300, lit, "interior");
	expect(400, 200, lit, "interior, lower left");
	expect(CX, AY + 2, lit, "interior, 2 rows above the bottom edge");
}

int main(void)
{
	static int attribs[] = {
		GLX_RGBA, GLX_DOUBLEBUFFER, GLX_DEPTH_SIZE, 16,
		GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8, None
	};
	static const char *const names[] = {
		"fill", "line", "wide", "point", "twosided",
		"quadline", "quadpoint", "polyline", "pointsmooth", "linepoint",
		"twosided3d", "twosided2u", "quadtwosided", "polytwosided"
	};
	const unsigned narms = sizeof(names) / sizeof(names[0]);
	GLuint tex3d = 0, tex2d[2] = { 0, 0 };
	Display *dpy;
	XVisualInfo *vi;
	GLXContext ctx;
	XSetWindowAttributes swa;
	Window win;
	const char *renderer, *arm;
	unsigned W, H, arm_index, arm_first = 0, arm_end = narms;
	int native;

	arm = getenv("GLWCPOLY_ARM");
	if (arm && *arm) {
		unsigned k;

		for (k = 0; k < narms; k++)
			if (!strcmp(arm, names[k]))
				break;
		if (k == narms) {
			fprintf(stderr, "GLWCPOLY_ARM must be fill, line, wide, "
					"point, twosided, quadline, quadpoint, "
					"polyline, pointsmooth, linepoint, "
					"twosided3d, twosided2u, quadtwosided or "
					"polytwosided\n");
			return 2;
		}
		arm_first = k;
		arm_end = k + 1;
	}

	dpy = XOpenDisplay(NULL);
	if (!dpy) {
		fprintf(stderr, "glwcpoly: cannot open DISPLAY (X must be up)\n");
		return 1;
	}
	W = (unsigned)DisplayWidth(dpy, DefaultScreen(dpy));
	H = (unsigned)DisplayHeight(dpy, DefaultScreen(dpy));
	if (W < 1000 || H < 720) {
		fprintf(stderr, "glwcpoly: needs a display of at least 1000x720\n");
		return 1;
	}
	vi = glXChooseVisual(dpy, DefaultScreen(dpy), attribs);
	if (!vi) {
		fprintf(stderr, "glwcpoly: no double-buffered RGBA visual\n");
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
	XStoreName(dpy, win, "glwcpoly");
	XMapWindow(dpy, win);
	XSync(dpy, False);
	if (!ctx || !glXMakeCurrent(dpy, win, ctx)) {
		fprintf(stderr, "glwcpoly: context/make-current failed\n");
		return 1;
	}
	renderer = (const char *)glGetString(GL_RENDERER);
	printf("GL_RENDERER: %s\nwindow     : %ux%u\n",
	       renderer ? renderer : "(null)", W, H);
	native = renderer && strstr(renderer, "native draw submission") != NULL;
	check(native, "the native draw path is installed");
	if (!native) {
		printf("== FAIL: not measuring the hardware ==\n");
		return 1;
	}

	glViewport(0, 0, (GLsizei)W, (GLsizei)H);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrtho(0.0, (double)W, 0.0, (double)H, -1.0, 1.0);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_CULL_FACE);
	glShadeModel(GL_FLAT);

	for (arm_index = arm_first; arm_index < arm_end; arm_index++) {
		printf("\n-- %s arm --\n", names[arm_index]);
		glLineWidth(1.0f);
		glPointSize(1.0f);
		glDisable(GL_CULL_FACE);
		glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);

		switch (arm_index) {
		case 0:	/* fill */
			/* A filled triangle does not own the pixels whose centres
			 * sit exactly on its boundary (measured: the draw module
			 * and the engine agree), so FILL is judged by the interior
			 * and the first row inside the bottom edge. */
			draw_triangle(1);
			expect_interior(1);
			expect(CX, AY + 1, 1, "first row inside the bottom edge");
			break;
		case 1:	/* line */
			glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
			draw_triangle(1);
			expect_interior(0);
			expect_edges(1);
			expect_vertices(1);
			expect(CX, AY + 1, 0, "row above the bottom edge (width 1)");
			expect(CX, AY - 1, 0, "row below the bottom edge (width 1)");
			break;
		case 2:	/* wide */
			glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
			glLineWidth(3.0f);
			draw_triangle(1);
			expect_interior(0);
			expect_edges(1);
			expect(CX, AY + 1, 1, "row above the bottom edge (width 3)");
			expect(CX, AY - 1, 1, "row below the bottom edge (width 3)");
			expect(CX, AY + 3, 0, "three rows above the bottom edge (width 3)");
			expect(CX, AY - 3, 0, "three rows below the bottom edge (width 3)");
			break;
		case 3:	/* point */
			glPolygonMode(GL_FRONT_AND_BACK, GL_POINT);
			draw_triangle(1);
			expect_interior(0);
			expect_edges(0);
			expect_vertices(1);
			expect(AX + 1, AY, 0, "one pixel right of vertex A (size 1)");
			expect(AX, AY + 1, 0, "one pixel above vertex A (size 1)");
			break;
		case 4:	/* twosided */
			glPolygonMode(GL_FRONT, GL_LINE);
			glPolygonMode(GL_BACK, GL_FILL);
			printf("   front LINE, back FILL; CCW (front-facing) triangle\n");
			draw_triangle(1);
			expect_interior(0);
			expect_edges(1);
			printf("   front LINE, back FILL; CW (back-facing) triangle\n");
			draw_triangle(0);
			expect_interior(1);
			expect(CX, AY + 1, 1, "first row inside the bottom edge");
			glPolygonMode(GL_FRONT, GL_FILL);
			glPolygonMode(GL_BACK, GL_LINE);
			printf("   front FILL, back LINE; CCW (front-facing) triangle\n");
			draw_triangle(1);
			expect_interior(1);
			expect(CX, AY + 1, 1, "first row inside the bottom edge");
			printf("   front FILL, back LINE; CW (back-facing) triangle\n");
			draw_triangle(0);
			expect_interior(0);
			expect_edges(1);
			printf("   GL_CULL_FACE GL_BACK under LINE/LINE; CW triangle\n");
			glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
			glEnable(GL_CULL_FACE);
			glCullFace(GL_BACK);
			draw_triangle(0);
			expect_interior(0);
			expect_edges(0);
			expect_vertices(0);
			printf("   the same, CCW triangle\n");
			draw_triangle(1);
			expect_interior(0);
			expect_edges(1);
			glDisable(GL_CULL_FACE);
			break;
		case 5:	/* quadline: ABI 1.51 -- a native GL_QUADS under
			 * LINE/LINE draws FOUR edges and no diagonal.  The
			 * diagonal midpoints are the witnesses: a triangle
			 * decomposition would light one of them. */
			glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
			draw_rect_ngon(GL_QUADS);
			expect_rect_edges(1);
			expect((AX + BX) / 2, (AY + QY) / 2, 0,
			       "centre (both diagonals' midpoint)");
			expect((AX + BX) / 2 - 100, (AY + QY) / 2 - 75, 0,
			       "on the A-to-(BX,QY) diagonal, off centre");
			expect((AX + BX) / 2 + 100, (AY + QY) / 2 - 75, 0,
			       "on the (BX,AY)-to-(AX,QY) diagonal, off centre");
			break;
		case 6:	/* quadpoint: the POINT face -- corners only. */
			glPolygonMode(GL_FRONT_AND_BACK, GL_POINT);
			draw_rect_ngon(GL_QUADS);
			expect_rect_corners(1);
			expect_rect_edges(0);
			expect((AX + BX) / 2, (AY + QY) / 2, 0, "interior");
			break;
		case 8:	/* pointsmooth */
		{
			static const unsigned vx[3] = { AX, BX, CX };
			static const unsigned vy[3] = { AY, BY, CY };
			unsigned char face[3][7 * 7 * 4], pts[3][7 * 7 * 4];
			unsigned v, i, lit[3] = { 0, 0, 0 }, diff = 0;
			char label[200];

			glEnable(GL_POINT_SMOOTH);
			glPointSize(2.5f);
			glPolygonMode(GL_FRONT_AND_BACK, GL_POINT);
			/* GLWCPOLY_PS_BACK=line|fill: a different BACK mode, so
			 * the front-facing triangle's POINT face runs the
			 * cull-class routine (__TC3VertexFunctionTable rows
			 * 0x20..0x3f). */
			if (getenv("GLWCPOLY_PS_BACK"))
				glPolygonMode(GL_BACK,
					      !strcmp(getenv("GLWCPOLY_PS_BACK"),
						      "fill") ? GL_FILL : GL_LINE);
			draw_triangle(1);
			for (v = 0; v < 3; v++)
				glReadPixels((GLint)vx[v] - 3, (GLint)vy[v] - 3, 7, 7,
					     GL_RGBA, GL_UNSIGNED_BYTE, face[v]);
			expect_interior(0);
			expect_edges(0);
			glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
			glClear(GL_COLOR_BUFFER_BIT);
			glBegin(GL_POINTS);
			glVertex2f(AX + 0.5f, AY + 0.5f);
			glVertex2f(BX + 0.5f, BY + 0.5f);
			glVertex2f(CX + 0.5f, CY + 0.5f);
			glEnd();
			glFinish();
			for (v = 0; v < 3; v++)
				glReadPixels((GLint)vx[v] - 3, (GLint)vy[v] - 3, 7, 7,
					     GL_RGBA, GL_UNSIGNED_BYTE, pts[v]);
			glDisable(GL_POINT_SMOOTH);
			for (v = 0; v < 3; v++)
				for (i = 0; i < 7 * 7; i++) {
					const unsigned char *a = &face[v][4 * i];
					const unsigned char *b = &pts[v][4 * i];

					if (!near_rgb(a, 0, 0, 255))
						lit[v]++;
					if (abs((int)a[0] - (int)b[0]) > TOL ||
					    abs((int)a[1] - (int)b[1]) > TOL ||
					    abs((int)a[2] - (int)b[2]) > TOL)
						diff++;
				}
			for (v = 0; v < 3; v++) {
				snprintf(label, sizeof(label),
					 "smooth POINT face: %u pixels drawn round "
					 "vertex %c", lit[v], 'A' + v);
				check(lit[v] > 0, label);
			}
			snprintf(label, sizeof(label),
				 "the face's points equal smooth GL_POINTS: %u of "
				 "147 pixels differ", diff);
			check(diff == 0, label);
			break;
		}
		case 9:	/* linepoint */
			glPolygonMode(GL_FRONT, GL_LINE);
			glPolygonMode(GL_BACK, GL_POINT);
			printf("   front LINE, back POINT; CCW (front-facing) triangle\n");
			draw_triangle(1);
			expect_interior(0);
			expect_edges(1);
			printf("   the same, CW (back-facing) triangle\n");
			draw_triangle(0);
			expect_interior(0);
			expect_vertices(1);
			expect((AX + BX) / 2, AY, 0, "bottom edge midpoint (POINT face)");
			break;
		case 7:	/* polyline: GL_POLYGON under LINE/LINE runs routine
			 * 0x25 (the vendor's dwPolygonExecAddress) -- same
			 * rectangle, same expectations as quadline. */
			glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
			draw_rect_ngon(GL_POLYGON);
			expect_rect_edges(1);
			expect((AX + BX) / 2, (AY + QY) / 2, 0,
			       "centre (no fan edge)");
			expect((AX + BX) / 2 - 100, (AY + QY) / 2 - 75, 0,
			       "off-centre fan-diagonal probe");
			break;
		case 10:	/* twosided3d */
		case 11: {	/* twosided2u */
			static const GLubyte white[2 * 2 * 2 * 4] = {
				255, 255, 255, 255, 255, 255, 255, 255,
				255, 255, 255, 255, 255, 255, 255, 255,
				255, 255, 255, 255, 255, 255, 255, 255,
				255, 255, 255, 255, 255, 255, 255, 255
			};
			const int two_units = arm_index == 11;
			unsigned u;

			if (!two_units) {
				glGenTextures(1, &tex3d);
				glBindTexture(GL_TEXTURE_3D, tex3d);
				glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MIN_FILTER,
						GL_NEAREST);
				glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAG_FILTER,
						GL_NEAREST);
				glTexImage3D(GL_TEXTURE_3D, 0, GL_RGBA, 2, 2, 2, 0,
					     GL_RGBA, GL_UNSIGNED_BYTE, white);
				glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE,
					  GL_REPLACE);
				glEnable(GL_TEXTURE_3D);
			} else {
				glGenTextures(2, tex2d);
				for (u = 0; u < 2; u++) {
					glActiveTexture(GL_TEXTURE0 + u);
					glBindTexture(GL_TEXTURE_2D, tex2d[u]);
					glTexParameteri(GL_TEXTURE_2D,
							GL_TEXTURE_MIN_FILTER,
							GL_NEAREST);
					glTexParameteri(GL_TEXTURE_2D,
							GL_TEXTURE_MAG_FILTER,
							GL_NEAREST);
					glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2,
						     2, 0, GL_RGBA,
						     GL_UNSIGNED_BYTE, white);
					glTexEnvi(GL_TEXTURE_ENV,
						  GL_TEXTURE_ENV_MODE,
						  GL_MODULATE);
					glEnable(GL_TEXTURE_2D);
				}
				glActiveTexture(GL_TEXTURE0);
			}
			glPolygonMode(GL_FRONT, GL_LINE);
			glPolygonMode(GL_BACK, GL_FILL);
			tri_texcoords = two_units ? 2 : 1;
			printf("   front LINE, back FILL; CCW (front-facing) triangle\n");
			draw_triangle(1);
			expect_interior(0);
			expect_edges(1);
			printf("   front LINE, back FILL; CW (back-facing) triangle\n");
			draw_triangle(0);
			expect_interior(1);
			expect(CX, AY + 1, 1, "first row inside the bottom edge");
			glPolygonMode(GL_FRONT, GL_FILL);
			glPolygonMode(GL_BACK, GL_LINE);
			printf("   front FILL, back LINE; CCW (front-facing) triangle\n");
			draw_triangle(1);
			expect_interior(1);
			expect(CX, AY + 1, 1, "first row inside the bottom edge");
			printf("   front FILL, back LINE; CW (back-facing) triangle\n");
			draw_triangle(0);
			expect_interior(0);
			expect_edges(1);
			tri_texcoords = 0;
			if (!two_units) {
				glDisable(GL_TEXTURE_3D);
				glDeleteTextures(1, &tex3d);
			} else {
				for (u = 2; u-- > 0;) {
					glActiveTexture(GL_TEXTURE0 + u);
					glDisable(GL_TEXTURE_2D);
				}
				glDeleteTextures(2, tex2d);
			}
			break;
		}
		case 12:	/* quadtwosided */
			twosided_ngon(GL_QUADS, "GL_QUADS");
			twosided_ngon(GL_QUAD_STRIP, "GL_QUAD_STRIP");
			break;
		case 13:	/* polytwosided */
			twosided_ngon(GL_POLYGON, "GL_POLYGON");
			break;
		}
		glXSwapBuffers(dpy, win);
	}

	printf(failures ? "== FAIL: %d failure(s) ==\n"
			: "== PASS: %d failure(s) ==\n", failures);
	glXMakeCurrent(dpy, None, NULL);
	glXDestroyContext(dpy, ctx);
	XDestroyWindow(dpy, win);
	XFree(vi);
	XCloseDisplay(dpy);
	return failures ? 1 : 0;
}
