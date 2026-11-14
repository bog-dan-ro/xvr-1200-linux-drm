// SPDX-License-Identifier: MIT
/*
 * glwcarrays -- the vertex arrays and draw calls hardware T&L used to refuse
 * or drop.
 *
 * The geometry-engine packer decoded seven float and unorm8 formats.  Anything
 * else either fell back ("the position array is not 2 or 3 floats") or -- for
 * a client array the attribute resolution never sized -- DROPPED the rest of
 * the draw when the pack loop met it.  And only a lone draw was offered to the
 * engine, so a multi-draw (immediate mode's glBegin/glEnd groups included) ran
 * on the draw module, where a fogged one lost its fog.
 *
 * Each arm draws into its own cell of a grid under glOrtho(-1,1,-1,1) and
 * reads the cell centre; colours are chosen so a dropped or unfogged draw
 * reads wrong.  The gate requires the default run to be wholly native except
 * the one arm that must fall back (vec4w2's fan/current-colour layout is
 * outside the native XYZW triangle-list envelope), and no draw dropped.
 *
 * Arms (GLWCARRAYS_ARM=, default all):
 *   short3     glVertexPointer(3, GL_SHORT)
 *   int2       glVertexPointer(2, GL_INT)
 *   double3    glVertexPointer(3, GL_DOUBLE)
 *   uscolor    glColorPointer(4, GL_UNSIGNED_SHORT)
 *   bcolor     glColorPointer(3, GL_BYTE): 127 is 1.0
 *   stex       glTexCoordPointer(2, GL_SHORT) into a 2x2 texture
 *   bnormal    one directional light, glNormalPointer(GL_BYTE)
 *   vec4w1     glVertexPointer(4, GL_FLOAT), every w 1: native
 *   vec4w2     the same quad with every coordinate and w doubled: the draw
 *              module (a projective position), same pixels
 *   multidraw  glMultiDrawArrays, three fans in one call
 *   immediate  three glBegin(GL_TRIANGLE_FAN) groups between two flushes
 *   multifog   the multidraw under linear fog, f = 0.5 at the quads
 *   restart    GL_NV_primitive_restart: three fans in one glDrawElements
 *   instanced  GL_ARB_draw_instanced: three additive copies of one quad
 *   proj4      glTexCoord4f with q 1 on the left edge, 3 on the right, s = u q:
 *              GL divides per fragment, so s/q = 3f / (1 + 2f) crosses the
 *              2x2 texture's column boundary at f = 0.25, not 0.5; read at
 *              f = 0.2 (red) and f = 0.3 (green -- red if divided per vertex)
 *   projmat    the same q from a projective texture matrix on (u, t)
 *
 * Build and run on the blade (X must be UP):
 *   gcc -O2 -Wall -Wextra -std=c99 -o glwcarrays glwcarrays.c -lGL -lX11
 *   /root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 DISPLAY=:1 \
 *      /root/wildcat/probe/glwcarrays
 */
#define GL_GLEXT_PROTOTYPES
#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef GL_PRIMITIVE_RESTART_NV
#define GL_PRIMITIVE_RESTART_NV		0x8558
#endif

#define TOL	6
#define COLS	6
#define ROWS	3

typedef void (*multidraw_fn)(GLenum, const GLint *, const GLsizei *, GLsizei);
typedef void (*restart_index_fn)(GLuint);
typedef void (*instanced_fn)(GLenum, GLint, GLsizei, GLsizei);

static int failures;
static unsigned W, H;

static void check(int ok, const char *what)
{
	printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what);
	if (!ok)
		failures++;
}

/* Cell c's centre in object space, and its half extent. */
static void cell(unsigned c, float *cx, float *cy, float *h)
{
	*cx = -1.0f + (2.0f * (float)(c % COLS) + 1.0f) / COLS;
	*cy = -1.0f + (2.0f * (float)(c / COLS) + 1.0f) / ROWS;
	*h = 0.6f / ROWS;
}

/* The pixel at object (ox, oy). */
static void expect_at(float ox, float oy, unsigned r, unsigned g, unsigned b,
		      const char *what)
{
	unsigned char px[4];
	char label[200];
	GLint x, y;

	x = (GLint)((ox + 1.0f) * 0.5f * (float)W);
	y = (GLint)((oy + 1.0f) * 0.5f * (float)H);
	glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
	snprintf(label, sizeof(label), "%s: %u/%u/%u, want %u/%u/%u", what,
		 px[0], px[1], px[2], r, g, b);
	check(abs((int)px[0] - (int)r) <= TOL &&
	      abs((int)px[1] - (int)g) <= TOL &&
	      abs((int)px[2] - (int)b) <= TOL, label);
}

static void expect(unsigned c, unsigned r, unsigned g, unsigned b,
		   const char *what)
{
	float cx, cy, h;

	cell(c, &cx, &cy, &h);
	expect_at(cx, cy, r, g, b, what);
}

static int has_ext(const char *name)
{
	const char *e = (const char *)glGetString(GL_EXTENSIONS);
	size_t n = strlen(name);

	while (e && (e = strstr(e, name))) {
		if (e[n] == ' ' || e[n] == '\0')
			return 1;
		e += n;
	}
	return 0;
}

static void reset_arrays(void)
{
	glDisableClientState(GL_VERTEX_ARRAY);
	glDisableClientState(GL_COLOR_ARRAY);
	glDisableClientState(GL_TEXTURE_COORD_ARRAY);
	glDisableClientState(GL_NORMAL_ARRAY);
	glDisable(GL_TEXTURE_2D);
	glDisable(GL_LIGHTING);
	glDisable(GL_FOG);
	glDisable(GL_BLEND);
	glColor3f(1.0f, 1.0f, 1.0f);
}

/* A float fan quad of half extent e centred on (x, y), into out[0..7]. */
static void quad_at(float x, float y, float e, float *out)
{
	out[0] = x - e; out[1] = y - e;
	out[2] = x + e; out[3] = y - e;
	out[4] = x + e; out[5] = y + e;
	out[6] = x - e; out[7] = y + e;
}

/* The fan quad covering cell c. */
static void fan_quad(unsigned c, float *out)
{
	float cx, cy, h;

	cell(c, &cx, &cy, &h);
	quad_at(cx, cy, h, out);
}

int main(void)
{
	static int attribs[] = {
		GLX_RGBA, GLX_DOUBLEBUFFER, GLX_DEPTH_SIZE, 16,
		GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8, None
	};
	static const char *const names[] = {
		"short3", "int2", "double3", "uscolor", "bcolor", "stex",
		"bnormal", "vec4w1", "vec4w2", "multidraw", "immediate",
		"multifog", "restart", "instanced", "proj4", "projmat"
	};
	const unsigned narms = sizeof(names) / sizeof(names[0]);
	static const unsigned char texels[16] = {
		255, 0, 0, 255,  0, 255, 0, 255,
		0, 0, 255, 255,  255, 255, 255, 255
	};
	Display *dpy;
	XVisualInfo *vi;
	GLXContext ctx;
	XSetWindowAttributes swa;
	Window win;
	const char *renderer, *arm;
	unsigned a, arm_first = 0, arm_end = narms;
	multidraw_fn multidraw;
	restart_index_fn restart_index;
	instanced_fn instanced;
	GLuint tex;
	int native;

	arm = getenv("GLWCARRAYS_ARM");
	if (arm && *arm && strcmp(arm, "all")) {
		for (a = 0; a < narms; a++)
			if (!strcmp(arm, names[a]))
				break;
		if (a == narms) {
			fprintf(stderr, "glwcarrays: unknown GLWCARRAYS_ARM %s\n",
				arm);
			return 2;
		}
		arm_first = a;
		arm_end = a + 1;
	}

	dpy = XOpenDisplay(NULL);
	if (!dpy) {
		fprintf(stderr, "glwcarrays: cannot open DISPLAY (X must be up)\n");
		return 1;
	}
	W = (unsigned)DisplayWidth(dpy, DefaultScreen(dpy));
	H = (unsigned)DisplayHeight(dpy, DefaultScreen(dpy));
	vi = glXChooseVisual(dpy, DefaultScreen(dpy), attribs);
	if (!vi) {
		fprintf(stderr, "glwcarrays: no double-buffered RGBA visual\n");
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
	XStoreName(dpy, win, "glwcarrays");
	XMapWindow(dpy, win);
	XSync(dpy, False);
	if (!ctx || !glXMakeCurrent(dpy, win, ctx)) {
		fprintf(stderr, "glwcarrays: context/make-current failed\n");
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
	multidraw = (multidraw_fn)glXGetProcAddress(
		(const GLubyte *)"glMultiDrawArraysEXT");
	restart_index = has_ext("GL_NV_primitive_restart") ?
		(restart_index_fn)glXGetProcAddress(
			(const GLubyte *)"glPrimitiveRestartIndexNV") : NULL;
	instanced = has_ext("GL_ARB_draw_instanced") ?
		(instanced_fn)glXGetProcAddress(
			(const GLubyte *)"glDrawArraysInstancedARB") : NULL;

	glViewport(0, 0, (GLsizei)W, (GLsizei)H);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrtho(-1.0, 1.0, -1.0, 1.0, -1.0, 1.0);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glDisable(GL_DEPTH_TEST);
	glShadeModel(GL_SMOOTH);
	glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);

	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA,
		     GL_UNSIGNED_BYTE, texels);

	for (a = arm_first; a < arm_end; a++) {
		const char *n = names[a];
		float cx, cy, h;

		printf("\n-- %s arm --\n", n);
		reset_arrays();
		cell(a, &cx, &cy, &h);
		if (!strcmp(n, "short3")) {
			/* Object units of 1/100 under a 0.01 scale. */
			GLshort v[12];
			short x = (short)(cx * 100.0f), y = (short)(cy * 100.0f);
			short e = (short)(h * 100.0f);

			v[0] = x - e; v[1] = y - e; v[2] = 0;
			v[3] = x + e; v[4] = y - e; v[5] = 0;
			v[6] = x + e; v[7] = y + e; v[8] = 0;
			v[9] = x - e; v[10] = y + e; v[11] = 0;
			glPushMatrix();
			glScalef(0.01f, 0.01f, 0.01f);
			glColor3f(1.0f, 0.5f, 0.0f);
			glEnableClientState(GL_VERTEX_ARRAY);
			glVertexPointer(3, GL_SHORT, 0, v);
			glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
			glPopMatrix();
			expect(a, 255, 128, 0, "GL_SHORT positions");
		} else if (!strcmp(n, "int2")) {
			GLint v[8];
			int x = (int)(cx * 1000.0f), y = (int)(cy * 1000.0f);
			int e = (int)(h * 1000.0f);

			v[0] = x - e; v[1] = y - e; v[2] = x + e; v[3] = y - e;
			v[4] = x + e; v[5] = y + e; v[6] = x - e; v[7] = y + e;
			glPushMatrix();
			glScalef(0.001f, 0.001f, 1.0f);
			glColor3f(0.0f, 1.0f, 0.5f);
			glEnableClientState(GL_VERTEX_ARRAY);
			glVertexPointer(2, GL_INT, 0, v);
			glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
			glPopMatrix();
			expect(a, 0, 255, 128, "GL_INT positions");
		} else if (!strcmp(n, "double3")) {
			GLdouble v[12] = {
				cx - h, cy - h, 0, cx + h, cy - h, 0,
				cx + h, cy + h, 0, cx - h, cy + h, 0
			};

			glColor3f(0.5f, 0.0f, 1.0f);
			glEnableClientState(GL_VERTEX_ARRAY);
			glVertexPointer(3, GL_DOUBLE, 0, v);
			glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
			expect(a, 128, 0, 255, "GL_DOUBLE positions");
		} else if (!strcmp(n, "uscolor")) {
			float v[8];
			GLushort c[16];
			unsigned i;

			fan_quad(a, v);
			for (i = 0; i < 4; i++) {
				c[4 * i + 0] = 0xffff;
				c[4 * i + 1] = 0x8000;
				c[4 * i + 2] = 0x4000;
				c[4 * i + 3] = 0xffff;
			}
			glEnableClientState(GL_VERTEX_ARRAY);
			glEnableClientState(GL_COLOR_ARRAY);
			glVertexPointer(2, GL_FLOAT, 0, v);
			glColorPointer(4, GL_UNSIGNED_SHORT, 0, c);
			glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
			expect(a, 255, 128, 64, "GL_UNSIGNED_SHORT colours");
		} else if (!strcmp(n, "bcolor")) {
			float v[8];
			GLbyte c[12];
			unsigned i;

			fan_quad(a, v);
			for (i = 0; i < 4; i++) {
				c[3 * i + 0] = 0;
				c[3 * i + 1] = 127;
				c[3 * i + 2] = 64;
			}
			glEnableClientState(GL_VERTEX_ARRAY);
			glEnableClientState(GL_COLOR_ARRAY);
			glVertexPointer(2, GL_FLOAT, 0, v);
			glColorPointer(3, GL_BYTE, 0, c);
			glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
			/* (2c + 1) / 255 for a signed byte in GL 1.x: 64 -> 0.506 */
			expect(a, 0, 255, 129, "GL_BYTE colours");
		} else if (!strcmp(n, "stex")) {
			float v[8];
			/* Texel (1,0) green at every corner: s = 1 is clamped to
			 * the last texel, t = 0 the first. */
			static const GLshort t[8] = { 1, 0, 1, 0, 1, 0, 1, 0 };

			fan_quad(a, v);
			glEnable(GL_TEXTURE_2D);
			glEnableClientState(GL_VERTEX_ARRAY);
			glEnableClientState(GL_TEXTURE_COORD_ARRAY);
			glVertexPointer(2, GL_FLOAT, 0, v);
			glTexCoordPointer(2, GL_SHORT, 0, t);
			glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
			expect(a, 0, 255, 0, "GL_SHORT texture coordinates");
		} else if (!strcmp(n, "bnormal")) {
			/* N = (0, 0, 1) as bytes, L = (0, 0.6, 0.8): N.L 0.8. */
			static const GLfloat lpos[4] = { 0.0f, 0.6f, 0.8f, 0.0f };
			static const GLfloat white[4] = { 1, 1, 1, 1 };
			static const GLfloat black[4] = { 0, 0, 0, 1 };
			static const GLbyte nrm[12] = { 0, 0, 127, 0, 0, 127,
							0, 0, 127, 0, 0, 127 };
			float v[8];

			fan_quad(a, v);
			glEnable(GL_LIGHTING);
			glEnable(GL_LIGHT0);
			glLightModelfv(GL_LIGHT_MODEL_AMBIENT, black);
			glLightfv(GL_LIGHT0, GL_POSITION, lpos);
			glLightfv(GL_LIGHT0, GL_DIFFUSE, white);
			glLightfv(GL_LIGHT0, GL_AMBIENT, black);
			glLightfv(GL_LIGHT0, GL_SPECULAR, black);
			glMaterialfv(GL_FRONT_AND_BACK, GL_DIFFUSE, white);
			glMaterialfv(GL_FRONT_AND_BACK, GL_AMBIENT, black);
			glMaterialfv(GL_FRONT_AND_BACK, GL_SPECULAR, black);
			glMaterialfv(GL_FRONT_AND_BACK, GL_EMISSION, black);
			glEnableClientState(GL_VERTEX_ARRAY);
			glEnableClientState(GL_NORMAL_ARRAY);
			glVertexPointer(2, GL_FLOAT, 0, v);
			glNormalPointer(GL_BYTE, 0, nrm);
			glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
			glDisable(GL_LIGHT0);
			expect(a, 204, 204, 204, "GL_BYTE normals, N.L = 0.8");
		} else if (!strcmp(n, "vec4w1") || !strcmp(n, "vec4w2")) {
			const float s = n[5] == '2' ? 2.0f : 1.0f;
			float v[16];
			float q[8];
			unsigned i;

			fan_quad(a, q);
			for (i = 0; i < 4; i++) {
				v[4 * i + 0] = q[2 * i] * s;
				v[4 * i + 1] = q[2 * i + 1] * s;
				v[4 * i + 2] = 0.0f;
				v[4 * i + 3] = s;
			}
			glColor3f(1.0f, 1.0f, 0.0f);
			glEnableClientState(GL_VERTEX_ARRAY);
			glVertexPointer(4, GL_FLOAT, 0, v);
			glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
			expect(a, 255, 255, 0, s == 1.0f ?
			       "vec4 positions, w = 1" :
			       "vec4 positions, w = 2 (the draw module)");
		} else if (!strcmp(n, "multidraw") || !strcmp(n, "multifog")) {
			/* Three fans in one call: a small quad left of the cell
			 * centre, one at it, one right of it, each a colour of
			 * its own from its range of the colour array. */
			static const float col[3][3] = {
				{ 1.0f, 0.0f, 0.0f }, { 0.0f, 0.6f, 1.0f },
				{ 0.0f, 1.0f, 0.0f }
			};
			const float dx[3] = { -0.6f * h, 0.0f, 0.6f * h };
			float v[24], c[36];
			GLint first[3] = { 0, 4, 8 };
			GLsizei count[3] = { 4, 4, 4 };
			const int fog = n[5] == 'f';
			unsigned i, k;

			if (!multidraw) {
				check(1, "glMultiDrawArraysEXT absent: skipped");
				continue;
			}
			for (k = 0; k < 3; k++) {
				quad_at(cx + dx[k], cy, 0.25f * h, &v[8 * k]);
				for (i = 0; i < 4; i++)
					memcpy(&c[12 * k + 3 * i], col[k],
					       sizeof(col[k]));
			}
			if (fog) {
				static const GLfloat fogc[4] = { 1, 1, 1, 1 };

				glEnable(GL_FOG);
				glFogi(GL_FOG_MODE, GL_LINEAR);
				glFogf(GL_FOG_START, -1.0f);
				glFogf(GL_FOG_END, 1.0f);
				glFogfv(GL_FOG_COLOR, fogc);
			}
			glEnableClientState(GL_VERTEX_ARRAY);
			glEnableClientState(GL_COLOR_ARRAY);
			glVertexPointer(2, GL_FLOAT, 0, v);
			glColorPointer(3, GL_FLOAT, 0, c);
			multidraw(GL_TRIANGLE_FAN, first, count, 3);
			for (k = 0; k < 3; k++) {
				char what[80];
				/* linear fog, f = 0.5: half the colour, half white */
				unsigned r = (unsigned)(255.0f * (fog ?
					0.5f * col[k][0] + 0.5f : col[k][0]) + 0.5f);
				unsigned g = (unsigned)(255.0f * (fog ?
					0.5f * col[k][1] + 0.5f : col[k][1]) + 0.5f);
				unsigned b = (unsigned)(255.0f * (fog ?
					0.5f * col[k][2] + 0.5f : col[k][2]) + 0.5f);

				snprintf(what, sizeof(what),
					 "glMultiDrawArrays range %u%s", k,
					 fog ? ", linear fog f = 0.5" : "");
				expect_at(cx + dx[k], cy, r, g, b, what);
			}
		} else if (!strcmp(n, "immediate")) {
			unsigned g;

			for (g = 0; g < 3; g++) {
				float k = 1.0f - 0.3f * (float)g;

				glColor3f(g == 0 ? 0.2f : 1.0f, g == 0 ? 0.8f : 0.0f,
					  0.4f);
				glBegin(GL_TRIANGLE_FAN);
				glVertex2f(cx - h * k, cy - h * k);
				glVertex2f(cx + h * k, cy - h * k);
				glVertex2f(cx + h * k, cy + h * k);
				glVertex2f(cx - h * k, cy + h * k);
				glEnd();
				if (g == 0)
					glColor3f(1.0f, 0.0f, 0.4f);
			}
			/* The two smaller fans paint over the centre last. */
			expect(a, 255, 0, 102, "three glBegin groups");
		} else if (!strcmp(n, "restart")) {
			/* Three small fans in one glDrawElements, split by the
			 * restart index, each a colour of its own. */
			static const GLushort idx[14] = {
				0, 1, 2, 3, 0xffff, 4, 5, 6, 7, 0xffff,
				8, 9, 10, 11
			};
			static const float col[3][3] = {
				{ 1.0f, 0.4f, 0.0f }, { 0.4f, 0.2f, 1.0f },
				{ 0.0f, 1.0f, 1.0f }
			};
			const float dx[3] = { -0.6f * h, 0.0f, 0.6f * h };
			float v[24], c[36];
			unsigned i, k;

			if (!restart_index) {
				check(1, "GL_NV_primitive_restart absent: skipped");
				continue;
			}
			for (k = 0; k < 3; k++) {
				quad_at(cx + dx[k], cy, 0.25f * h, &v[8 * k]);
				for (i = 0; i < 4; i++)
					memcpy(&c[12 * k + 3 * i], col[k],
					       sizeof(col[k]));
			}
			glEnableClientState(GL_VERTEX_ARRAY);
			glEnableClientState(GL_COLOR_ARRAY);
			glVertexPointer(2, GL_FLOAT, 0, v);
			glColorPointer(3, GL_FLOAT, 0, c);
			glEnableClientState(GL_PRIMITIVE_RESTART_NV);
			restart_index(0xffff);
			glDrawElements(GL_TRIANGLE_FAN, 14, GL_UNSIGNED_SHORT, idx);
			glDisableClientState(GL_PRIMITIVE_RESTART_NV);
			for (k = 0; k < 3; k++) {
				char what[64];

				snprintf(what, sizeof(what),
					 "primitive restart run %u", k);
				expect_at(cx + dx[k], cy,
					  (unsigned)(255.0f * col[k][0] + 0.5f),
					  (unsigned)(255.0f * col[k][1] + 0.5f),
					  (unsigned)(255.0f * col[k][2] + 0.5f),
					  what);
			}
		} else if (!strcmp(n, "proj4") || !strcmp(n, "projmat")) {
			/* Texels: (0,0) red, (1,0) green; row 0 by t/q 0.25. */
			const int mat = n[4] == 'm';
			static const GLfloat tm[16] = {
				3.0f, 0.5f, 0.0f, 2.0f,
				0.0f, 0.0f, 0.0f, 0.0f,
				0.0f, 0.0f, 1.0f, 0.0f,
				0.0f, 0.25f, 0.0f, 1.0f
			};
			const float xs[4] = { cx - h, cx + h, cx + h, cx - h };
			const float ys[4] = { cy - h, cy - h, cy + h, cy + h };
			const float us[4] = { 0.0f, 1.0f, 1.0f, 0.0f };
			unsigned k;

			glEnable(GL_TEXTURE_2D);
			if (mat) {
				glMatrixMode(GL_TEXTURE);
				glLoadMatrixf(tm);
				glMatrixMode(GL_MODELVIEW);
			}
			glBegin(GL_QUADS);
			for (k = 0; k < 4; k++) {
				const float q = 1.0f + 2.0f * us[k];

				if (mat)
					glTexCoord2f(us[k], 0.0f);
				else
					glTexCoord4f(us[k] * q, 0.25f * q, 0.0f, q);
				glVertex2f(xs[k], ys[k]);
			}
			glEnd();
			if (mat) {
				glMatrixMode(GL_TEXTURE);
				glLoadIdentity();
				glMatrixMode(GL_MODELVIEW);
			}
			expect_at(cx - h + 2.0f * h * 0.2f, cy, 255, 0, 0,
				  mat ? "projective texture matrix, f = 0.2: s/q 0.43" :
				  "glTexCoord4f, f = 0.2: s/q 0.43");
			expect_at(cx - h + 2.0f * h * 0.3f, cy, 0, 255, 0,
				  mat ? "projective texture matrix, f = 0.3: s/q 0.56 "
					"(per-fragment divide)" :
				  "glTexCoord4f, f = 0.3: s/q 0.56 (per-fragment "
				  "divide)");
		} else if (!strcmp(n, "instanced")) {
			float v[8];

			if (!instanced) {
				check(1, "GL_ARB_draw_instanced absent: skipped");
				continue;
			}
			fan_quad(a, v);
			glEnable(GL_BLEND);
			glBlendFunc(GL_ONE, GL_ONE);
			glColor3f(0.25f, 0.125f, 0.0f);
			glEnableClientState(GL_VERTEX_ARRAY);
			glVertexPointer(2, GL_FLOAT, 0, v);
			instanced(GL_TRIANGLE_FAN, 0, 4, 3);
			expect(a, 191, 96, 0, "three additive instances");
		}
	}
	reset_arrays();
	check(glGetError() == GL_NO_ERROR, "no GL error");
	glXSwapBuffers(dpy, win);

	glXMakeCurrent(dpy, None, NULL);
	glXDestroyContext(dpy, ctx);
	XDestroyWindow(dpy, win);
	XCloseDisplay(dpy);
	printf("\n== %s (%d failure%s) ==\n", failures ? "FAIL" : "PASS",
	       failures, failures == 1 ? "" : "s");
	return failures ? 1 : 0;
}
