// SPDX-License-Identifier: MIT
/*
 * glwcpacked -- do the packed vertex layouts (ABI 1.72) draw what the float
 * layouts draw?
 *
 * A GL_UNSIGNED_BYTE colour array is what the vendor's array paths send as ONE
 * colour word, four bytes in memory order, and a 2D position as two words
 * (docs/09-geometry-engine.md section 9.4.6).  Mesa packs a draw that way when
 * the kernel advertises DRM_WILDCAT_FEATURE_PACKED_VERTEX; WILDCAT_PACKED_VERTEX
 * caps it (0 the float layouts, 1 the packed colour with xyz, 2 also xy).
 *
 * Every case draws a 2x2 grid of quads in its own cell from client arrays, each
 * quad one colour (and, textured, one texel), and reads back the quads' centres:
 *
 *   C_XY       glVertexPointer(2), RGBA8 colours            [rgba8, x,y]
 *   C_XYZ      glVertexPointer(3)                           [rgba8, x,y,z]
 *   ST_C_XY    + a 2x2 GL_NEAREST texture, GL_MODULATE      [s,t, rgba8, x,y]
 *              (glDrawElements, GL_UNSIGNED_SHORT -- the Dear ImGui shape)
 *   ST_C_XYZ   the same with glVertexPointer(3)             [s,t, rgba8, x,y,z]
 *   BGRA       glColorPointer(GL_BGRA, ...): the byte swizzle
 *   BLEND      SRC_ALPHA / ONE_MINUS_SRC_ALPHA: the alpha byte reaches the blend
 *
 * The expected value is computed from the inputs with a tolerance of 2; every
 * value read is printed, so a WILDCAT_PACKED_VERTEX=0 run is the float-layout
 * control and the two outputs can be diffed.  Mesa's exit statistics say how
 * many triangles went packed ("N by the fast packer, M packed").
 *
 * Build and run on the blade (X must be UP):
 *   gcc -O2 -Wall -Wextra -std=c99 -o glwcpacked glwcpacked.c -lGL -lX11
 *   cd /root/mesa && meson devenv -C b-wildcat \
 *      env WILDCAT_NATIVE=1 DISPLAY=:1 /root/wildcat/probe/glwcpacked
 */
#define GL_GLEXT_PROTOTYPES 1
#include <GL/gl.h>
#include <GL/glext.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CELL	96	/* one case's cell, pixels */
#define QUAD	(CELL / 2)
#define TOL	2

static int failures;

static void check(int ok, const char *what)
{
	printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what);
	if (!ok)
		failures++;
}

static int attribs[] = { GLX_RGBA, GLX_DOUBLEBUFFER, GLX_RED_SIZE, 8,
			 GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8, None };

/* The four quads' colours, RGBA bytes; the last alpha matters only to BLEND. */
static const GLubyte quad_rgba[4][4] = {
	{ 0x12, 0x34, 0x56, 0xff },
	{ 0xff, 0x80, 0x01, 0xc0 },
	{ 0x00, 0xc8, 0x7f, 0x40 },
	{ 0xa5, 0x5a, 0xf0, 0x80 },
};
/* The 2x2 texture, RGB, texel k under quad k. */
static const GLubyte texel_rgb[4][3] = {
	{ 0xff, 0xff, 0xff },
	{ 0x80, 0x40, 0x20 },
	{ 0x00, 0xff, 0x00 },
	{ 0xc8, 0x64, 0x32 },
};
static const GLubyte clear_rgb[3] = { 0x20, 0x40, 0x60 };

struct vtx {
	GLfloat s, t;
	GLubyte c[4];
	GLfloat x, y, z;
};

enum { C_XY, C_XYZ, ST_C_XY, ST_C_XYZ, BGRA, BLEND, NCASES };
static const char *const case_name[NCASES] = {
	"C_XY", "C_XYZ", "ST_C_XY", "ST_C_XYZ", "BGRA", "BLEND",
};

/* Quad k of the cell at (x0, y0): x = k & 1, y = k >> 1. */
static void quad_origin(int x0, int y0, unsigned k, int *qx, int *qy)
{
	*qx = x0 + (int)(k & 1u) * QUAD;
	*qy = y0 + (int)(k >> 1) * QUAD;
}

static unsigned expect(unsigned which, unsigned ch, unsigned k)
{
	unsigned c = quad_rgba[k][ch];

	if (which == ST_C_XY || which == ST_C_XYZ)
		return (c * texel_rgb[k][ch] + 127u) / 255u;
	if (which == BLEND) {
		unsigned a = quad_rgba[k][3];

		return (c * a + clear_rgb[ch] * (255u - a) + 127u) / 255u;
	}
	return c;
}

static void draw_case(unsigned which, int x0, int y0)
{
	struct vtx v[24];
	GLushort idx[24];
	const int textured = which == ST_C_XY || which == ST_C_XYZ;
	const int xyz = which == C_XYZ || which == ST_C_XYZ;
	unsigned k, n = 0, i;

	for (k = 0; k < 4; k++) {
		/* Two triangles per quad, corners in the order below. */
		static const int corner[6][2] = {
			{ 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 0 }, { 1, 1 }, { 0, 1 },
		};
		int qx, qy;

		quad_origin(x0, y0, k, &qx, &qy);
		for (i = 0; i < 6; i++, n++) {
			v[n].x = (GLfloat)(qx + corner[i][0] * QUAD);
			v[n].y = (GLfloat)(qy + corner[i][1] * QUAD);
			v[n].z = 0.0f;
			/* The centre of texel k, NEAREST, for the whole quad. */
			v[n].s = ((GLfloat)(k & 1u) + 0.5f) / 2.0f;
			v[n].t = ((GLfloat)(k >> 1) + 0.5f) / 2.0f;
			if (which == BGRA) {
				v[n].c[0] = quad_rgba[k][2];
				v[n].c[1] = quad_rgba[k][1];
				v[n].c[2] = quad_rgba[k][0];
				v[n].c[3] = quad_rgba[k][3];
			} else {
				memcpy(v[n].c, quad_rgba[k], 4);
			}
			idx[n] = (GLushort)n;
		}
	}

	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_COLOR_ARRAY);
	glVertexPointer(xyz ? 3 : 2, GL_FLOAT, sizeof(struct vtx), &v[0].x);
	glColorPointer(which == BGRA ? GL_BGRA : 4, GL_UNSIGNED_BYTE,
		       sizeof(struct vtx), v[0].c);
	if (textured) {
		glEnableClientState(GL_TEXTURE_COORD_ARRAY);
		glTexCoordPointer(2, GL_FLOAT, sizeof(struct vtx), &v[0].s);
		glEnable(GL_TEXTURE_2D);
	}
	if (which == BLEND) {
		glEnable(GL_BLEND);
		glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	}
	if (which == ST_C_XY)
		glDrawElements(GL_TRIANGLES, (GLsizei)n, GL_UNSIGNED_SHORT, idx);
	else
		glDrawArrays(GL_TRIANGLES, 0, (GLsizei)n);
	glDisable(GL_BLEND);
	glDisable(GL_TEXTURE_2D);
	glDisableClientState(GL_TEXTURE_COORD_ARRAY);
	glDisableClientState(GL_COLOR_ARRAY);
	glDisableClientState(GL_VERTEX_ARRAY);
}

int main(void)
{
	Display *dpy;
	XVisualInfo *vi;
	GLXContext ctx;
	XSetWindowAttributes swa;
	Window win;
	const char *renderer, *cap;
	unsigned win_w, win_h, which, k, ch;
	GLuint tex;
	GLubyte texels[4][4];
	int native;

	setvbuf(stdout, NULL, _IOLBF, 0);

	dpy = XOpenDisplay(NULL);
	if (!dpy) {
		fprintf(stderr, "glwcpacked: cannot open DISPLAY (X must be up)\n");
		return 1;
	}
	win_w = (unsigned)DisplayWidth(dpy, DefaultScreen(dpy));
	win_h = (unsigned)DisplayHeight(dpy, DefaultScreen(dpy));
	vi = glXChooseVisual(dpy, DefaultScreen(dpy), attribs);
	if (!vi) {
		fprintf(stderr, "glwcpacked: no double-buffered RGBA visual\n");
		return 1;
	}
	ctx = glXCreateContext(dpy, vi, NULL, True);
	if (!ctx) {
		fprintf(stderr, "glwcpacked: glXCreateContext failed\n");
		return 1;
	}
	memset(&swa, 0, sizeof(swa));
	swa.colormap = XCreateColormap(dpy, RootWindow(dpy, vi->screen),
				       vi->visual, AllocNone);
	swa.event_mask = ExposureMask | StructureNotifyMask;
	win = XCreateWindow(dpy, RootWindow(dpy, vi->screen), 0, 0, win_w, win_h,
			    0, vi->depth, InputOutput, vi->visual,
			    CWColormap | CWEventMask, &swa);
	XStoreName(dpy, win, "glwcpacked");
	XMapWindow(dpy, win);
	XSync(dpy, False);
	if (!glXMakeCurrent(dpy, win, ctx)) {
		fprintf(stderr, "glwcpacked: glXMakeCurrent failed\n");
		return 1;
	}

	renderer = (const char *)glGetString(GL_RENDERER);
	cap = getenv("WILDCAT_PACKED_VERTEX");
	printf("GL_RENDERER: %s\n", renderer ? renderer : "(null)");
	printf("window     : %ux%u, WILDCAT_PACKED_VERTEX=%s\n", win_w, win_h,
	       cap ? cap : "(unset: 2)");
	native = renderer && strstr(renderer, "native draw submission") != NULL;
	check(native, "the native draw path is installed");
	if (!native) {
		printf("== FAIL: not measuring the hardware; "
		       "run under meson devenv with WILDCAT_NATIVE=1 ==\n");
		return 1;
	}

	glViewport(0, 0, (GLsizei)win_w, (GLsizei)win_h);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrtho(0.0, (GLdouble)win_w, 0.0, (GLdouble)win_h, -1.0, 1.0);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glDisable(GL_DEPTH_TEST);
	glShadeModel(GL_SMOOTH);
	glPixelStorei(GL_PACK_ALIGNMENT, 1);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

	for (k = 0; k < 4; k++) {
		memcpy(texels[k], texel_rgb[k], 3);
		texels[k][3] = 0xff;
	}
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA,
		     GL_UNSIGNED_BYTE, texels);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);

	glClearColor(clear_rgb[0] / 255.0f, clear_rgb[1] / 255.0f,
		     clear_rgb[2] / 255.0f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	for (which = 0; which < NCASES; which++)
		draw_case(which, 16 + (int)which * (CELL + 16), 16);
	glFinish();

	for (which = 0; which < NCASES; which++) {
		const int x0 = 16 + (int)which * (CELL + 16);
		int ok = 1;

		printf("  %-9s", case_name[which]);
		for (k = 0; k < 4; k++) {
			GLubyte px[4];
			int qx, qy;

			quad_origin(x0, 16, k, &qx, &qy);
			glReadPixels(qx + QUAD / 2, qy + QUAD / 2, 1, 1, GL_RGBA,
				     GL_UNSIGNED_BYTE, px);
			printf(" %02x%02x%02x", px[0], px[1], px[2]);
			for (ch = 0; ch < 3; ch++) {
				int d = (int)px[ch] - (int)expect(which, ch, k);

				if (d < -TOL || d > TOL)
					ok = 0;
			}
		}
		printf("  (want");
		for (k = 0; k < 4; k++)
			printf(" %02x%02x%02x", expect(which, 0, k),
			       expect(which, 1, k), expect(which, 2, k));
		printf(")\n");
		{
			char label[64];

			snprintf(label, sizeof(label), "%s draws its four colours",
				 case_name[which]);
			check(ok, label);
		}
	}
	glXSwapBuffers(dpy, win);

	printf(failures ? "== FAIL: %d failure(s) ==\n"
			: "== PASS: %d failure(s) ==\n", failures);
	glDeleteTextures(1, &tex);
	glXMakeCurrent(dpy, None, NULL);
	glXDestroyContext(dpy, ctx);
	XDestroyWindow(dpy, win);
	XFree(vi);
	XCloseDisplay(dpy);
	return failures ? 1 : 0;
}
