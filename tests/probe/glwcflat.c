// SPDX-License-Identifier: MIT
/*
 * glwcflat -- GL_FLAT on the Cougar: geometry-mode bit 0 (ABI 1.75).
 *
 * The vendor serves GL_FLAT with one bit: __C3ValidateSystem@00102964 ORs 1
 * into dwTcGeometryMode when the shade model is GL_FLAT, and the flat
 * clip-output rows (0x92/0x93/0x97) carry the provoking colour onto the
 * vertices a clip makes.  Mesa used to serve GL_FLAT by replicating the
 * provoking vertex's colour and normal at every corner, which cannot work
 * when the lit colour depends on the vertex POSITION -- those draws fell back
 * to the draw module, and under fog diverted to softpipe (planet).
 *
 * Every arm draws with GL_FLAT and per-vertex colours that differ, so a
 * sample names the vertex it came from, and compares against GL's rule
 * computed here (no reference renderer in the loop):
 *
 *   tri        GL_TRIANGLES: the last vertex
 *   trifirst   the same under GL_FIRST_VERTEX_CONVENTION (skipped without
 *              GL_EXT_provoking_vertex)
 *   strip      GL_TRIANGLE_STRIP: vertex i+2 for triangle i
 *   fan        GL_TRIANGLE_FAN: vertex i+2 for triangle i
 *   quads      GL_QUADS: the quad's 4th vertex, both halves
 *   quadstrip  GL_QUAD_STRIP: vertex 2i+3
 *   polygon    GL_POLYGON: the FIRST vertex
 *   tex        a two-texel texture under the flat colour: the texcoords must
 *              still interpolate
 *   fog        linear fog across a flat triangle: the fog must still
 *              interpolate, the colour must not
 *   clipfar    the provoking vertex lies beyond the far plane, so the engine
 *              clips it away and the flat clip row must carry its colour
 *   clipnear   a non-provoking vertex lies beyond the far plane
 *   litpos     one positional light right above the provoking vertex: lit
 *              white there, nearly black at the other corners
 *   litstrip   a positional light, a strip: each triangle its own lit value
 *   litquads   the same for GL_QUADS (the 4th vertex)
 *   litpoly    the same for GL_POLYGON (the first vertex)
 *   litfog     litpos under linear fog (planet's draw)
 *
 * Under the driver's default (WILDCAT_HW_FLAT=1) the unlit arms are served
 * by replication and the lit ones by the bit; WILDCAT_HW_FLAT=2 takes every
 * arm to the bit, and WILDCAT_HW_FLAT_CORNER=0|1|2 chooses the corner the
 * packer rotates the provoking vertex to -- the measuring arm.
 *
 * Refuses to report unless GL_RENDERER says the native path is installed
 * (GLWCFLAT_ANY_RENDERER=1 overrides, for checking the expectations against
 * softpipe with WILDCAT_NATIVE=0); the gate additionally requires clean
 * native statistics.
 *
 * Build and run on the blade (X must be UP):
 *   gcc -O2 -Wall -Wextra -std=c99 -o glwcflat glwcflat.c -lGL -lX11 -lm
 *   cd /root/mesa && meson devenv -C b-wildcat \
 *      env WILDCAT_NATIVE=1 DISPLAY=:1 /root/wildcat/probe/glwcflat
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

#ifndef GL_FIRST_VERTEX_CONVENTION_EXT
#define GL_FIRST_VERTEX_CONVENTION_EXT	0x8E4D
#define GL_LAST_VERTEX_CONVENTION_EXT	0x8E4E
#endif

#define TOL	10

static int failures;
static void (*provoking_vertex)(GLenum);

static const unsigned char palette[4][3] = {
	{ 255, 0, 0 }, { 0, 255, 0 }, { 0, 0, 255 }, { 255, 255, 0 }
};
static const char *const palette_name[4] = { "red", "green", "blue", "yellow" };

struct vtx {
	float x, y, z;
};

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

static int near3(const unsigned char px[4], const float e[3])
{
	return fabsf((float)px[0] - e[0]) <= TOL &&
	       fabsf((float)px[1] - e[1]) <= TOL &&
	       fabsf((float)px[2] - e[2]) <= TOL;
}

/* Which palette entry a pixel is, for the report: -1 when none. */
static int classify(const unsigned char px[4])
{
	int k;

	for (k = 0; k < 4; k++) {
		const float e[3] = { palette[k][0], palette[k][1], palette[k][2] };

		if (near3(px, e))
			return k;
	}
	return -1;
}

static void expect_rgb(unsigned x, unsigned y, const float e[3],
		       const char *what)
{
	unsigned char px[4];
	char label[240];
	int k;

	read_px(x, y, px);
	k = classify(px);
	snprintf(label, sizeof(label),
		 "(%u,%u) %s: %u/%u/%u%s%s%s, want %.0f/%.0f/%.0f", x, y, what,
		 px[0], px[1], px[2], k >= 0 ? " (" : "",
		 k >= 0 ? palette_name[k] : "", k >= 0 ? ")" : "",
		 e[0], e[1], e[2]);
	check(near3(px, e), label);
}

static void expect_vertex(unsigned x, unsigned y, int k, const char *what)
{
	const float e[3] = { palette[k][0], palette[k][1], palette[k][2] };

	expect_rgb(x, y, e, what);
}

static void begin_frame(void)
{
	glClearColor(0.25f, 0.25f, 0.25f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
}

static void end_frame(Display *dpy, Window win)
{
	glFinish();
	(void)dpy;
	(void)win;
}

/* Vertices with palette colours 0.. in order. */
static void draw_colored(GLenum mode, const struct vtx *v, unsigned n)
{
	unsigned i;

	glBegin(mode);
	for (i = 0; i < n; i++) {
		glColor3ub(palette[i & 3][0], palette[i & 3][1], palette[i & 3][2]);
		glVertex3f(v[i].x + 0.5f, v[i].y + 0.5f, v[i].z);
	}
	glEnd();
}

/* Barycentric weight of corner b at (x, y) in triangle (a, b, c). */
static float bary_b(const struct vtx *a, const struct vtx *b,
		    const struct vtx *c, float x, float y)
{
	const float den = (b->y - c->y) * (a->x - c->x) +
			  (c->x - b->x) * (a->y - c->y);
	const float wa = ((b->y - c->y) * (x - c->x) +
			  (c->x - b->x) * (y - c->y)) / den;
	const float wb = ((c->y - a->y) * (x - c->x) +
			  (a->x - c->x) * (y - c->y)) / den;

	(void)wa;
	return wb;
}

/* Diffuse-only white light at `l` (eye space = object space here) on a +z
 * normal at `p`: 255 * max(N.L, 0). */
static float lit_value(const float l[3], const struct vtx *p)
{
	const float dx = l[0] - (p->x + 0.5f), dy = l[1] - (p->y + 0.5f),
		    dz = l[2] - p->z;
	const float len = sqrtf(dx * dx + dy * dy + dz * dz);
	const float d = len > 0.0f ? dz / len : 0.0f;

	return d > 0.0f ? 255.0f * d : 0.0f;
}

static void setup_light(const float l[3])
{
	const GLfloat white[4] = { 1, 1, 1, 1 }, black[4] = { 0, 0, 0, 1 };
	const GLfloat pos[4] = { l[0], l[1], l[2], 1.0f };

	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glLightModelfv(GL_LIGHT_MODEL_AMBIENT, black);
	glLightModeli(GL_LIGHT_MODEL_LOCAL_VIEWER, GL_FALSE);
	glLightModeli(GL_LIGHT_MODEL_TWO_SIDE, GL_FALSE);
	glLightfv(GL_LIGHT0, GL_AMBIENT, black);
	glLightfv(GL_LIGHT0, GL_DIFFUSE, white);
	glLightfv(GL_LIGHT0, GL_SPECULAR, black);
	glLightfv(GL_LIGHT0, GL_POSITION, pos);
	glMaterialfv(GL_FRONT_AND_BACK, GL_AMBIENT, black);
	glMaterialfv(GL_FRONT_AND_BACK, GL_DIFFUSE, white);
	glMaterialfv(GL_FRONT_AND_BACK, GL_SPECULAR, black);
	glMaterialfv(GL_FRONT_AND_BACK, GL_EMISSION, black);
	glEnable(GL_LIGHT0);
	glEnable(GL_LIGHTING);
}

static void draw_lit(GLenum mode, const struct vtx *v, unsigned n)
{
	unsigned i;

	glBegin(mode);
	for (i = 0; i < n; i++) {
		glNormal3f(0.0f, 0.0f, 1.0f);
		glVertex3f(v[i].x + 0.5f, v[i].y + 0.5f, v[i].z);
	}
	glEnd();
}

static void expect_gray(unsigned x, unsigned y, float value, const char *what)
{
	const float e[3] = { value, value, value };

	expect_rgb(x, y, e, what);
}

#define NARMS 16
static const char *const names[NARMS] = {
	"tri", "trifirst", "strip", "fan", "quads", "quadstrip", "polygon",
	"tex", "fog", "clipfar", "clipnear", "litpos", "litstrip", "litquads",
	"litpoly", "litfog"
};

static void run_arm(unsigned arm, Display *dpy, Window win, int has_pv)
{
	/* The big triangle and the rectangle every arm shares. */
	static const struct vtx tri[3] = {
		{ 100, 100, 0 }, { 900, 100, 0 }, { 500, 700, 0 }
	};
	static const struct vtx rect[4] = {
		{ 100, 100, 0 }, { 900, 100, 0 }, { 900, 700, 0 }, { 100, 700, 0 }
	};

	begin_frame();
	switch (arm) {
	case 0:	/* tri */
		draw_colored(GL_TRIANGLES, tri, 3);
		end_frame(dpy, win);
		expect_vertex(200, 130, 2, "near vertex 0");
		expect_vertex(800, 130, 2, "near vertex 1");
		expect_vertex(500, 650, 2, "near vertex 2");
		expect_vertex(500, 300, 2, "centroid");
		break;
	case 1:	/* trifirst */
		if (!has_pv) {
			printf("  [SKIP] no GL_EXT_provoking_vertex\n");
			break;
		}
		provoking_vertex(GL_FIRST_VERTEX_CONVENTION_EXT);
		draw_colored(GL_TRIANGLES, tri, 3);
		end_frame(dpy, win);
		provoking_vertex(GL_LAST_VERTEX_CONVENTION_EXT);
		expect_vertex(200, 130, 0, "near vertex 0");
		expect_vertex(800, 130, 0, "near vertex 1");
		expect_vertex(500, 650, 0, "near vertex 2");
		break;
	case 2: {	/* strip: tri0 = 0,1,2 (lower left), tri1 = 1,2,3 */
		static const struct vtx s[4] = {
			{ 100, 100, 0 }, { 100, 700, 0 }, { 900, 100, 0 },
			{ 900, 700, 0 }
		};

		draw_colored(GL_TRIANGLE_STRIP, s, 4);
		end_frame(dpy, win);
		expect_vertex(200, 200, 2, "triangle 0, near vertex 0");
		expect_vertex(300, 300, 2, "triangle 0, interior");
		expect_vertex(800, 600, 3, "triangle 1, near vertex 3");
		expect_vertex(700, 500, 3, "triangle 1, interior");
		break;
	}
	case 3: {	/* fan: tri0 = 0,1,2 (right), tri1 = 0,2,3 (left) */
		static const struct vtx f[4] = {
			{ 500, 100, 0 }, { 900, 400, 0 }, { 500, 700, 0 },
			{ 100, 400, 0 }
		};

		draw_colored(GL_TRIANGLE_FAN, f, 4);
		end_frame(dpy, win);
		expect_vertex(650, 400, 2, "triangle 0");
		expect_vertex(550, 200, 2, "triangle 0, near the hub");
		expect_vertex(350, 400, 3, "triangle 1");
		expect_vertex(450, 200, 3, "triangle 1, near the hub");
		break;
	}
	case 4:	/* quads */
		draw_colored(GL_QUADS, rect, 4);
		end_frame(dpy, win);
		expect_vertex(150, 150, 3, "near vertex 0");
		expect_vertex(850, 150, 3, "near vertex 1");
		expect_vertex(850, 650, 3, "near vertex 2");
		expect_vertex(150, 650, 3, "near vertex 3");
		expect_vertex(500, 400, 3, "centre");
		break;
	case 5: {	/* quadstrip: one quad 0,1,3,2 */
		static const struct vtx q[4] = {
			{ 100, 100, 0 }, { 100, 700, 0 }, { 900, 100, 0 },
			{ 900, 700, 0 }
		};

		draw_colored(GL_QUAD_STRIP, q, 4);
		end_frame(dpy, win);
		expect_vertex(150, 150, 3, "near vertex 0");
		expect_vertex(150, 650, 3, "near vertex 1");
		expect_vertex(850, 150, 3, "near vertex 2");
		expect_vertex(850, 650, 3, "near vertex 3");
		break;
	}
	case 6:	/* polygon */
		draw_colored(GL_POLYGON, rect, 4);
		end_frame(dpy, win);
		expect_vertex(150, 150, 0, "near vertex 0");
		expect_vertex(850, 150, 0, "near vertex 1");
		expect_vertex(850, 650, 0, "near vertex 2");
		expect_vertex(150, 650, 0, "near vertex 3");
		break;
	case 7: {	/* tex: left texel white, right texel half grey */
		static const GLubyte texels[2][4] = {
			{ 255, 255, 255, 255 }, { 128, 128, 128, 255 }
		};
		const float left[3] = { 0, 0, 255 }, right[3] = { 0, 0, 128 };
		GLuint t;
		unsigned i;

		glGenTextures(1, &t);
		glBindTexture(GL_TEXTURE_2D, t);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 1, 0, GL_RGBA,
			     GL_UNSIGNED_BYTE, texels);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
		glEnable(GL_TEXTURE_2D);
		glBegin(GL_TRIANGLES);
		for (i = 0; i < 3; i++) {
			glColor3ub(palette[i][0], palette[i][1], palette[i][2]);
			glTexCoord2f((tri[i].x - 100.0f) / 800.0f,
				     (tri[i].y - 100.0f) / 600.0f);
			glVertex3f(tri[i].x + 0.5f, tri[i].y + 0.5f, 0.0f);
		}
		glEnd();
		end_frame(dpy, win);
		glDisable(GL_TEXTURE_2D);
		glDeleteTextures(1, &t);
		expect_rgb(250, 150, left, "left texel under the flat colour");
		expect_rgb(750, 150, right, "right texel under the flat colour");
		break;
	}
	case 8:	/* fog */
	case 15: {	/* litfog */
		/* Vertex 1 is 100 units deep: f = 1 at vertices 0 and 2, 0 at
		 * vertex 1.  The fog colour is red. */
		static const struct vtx fv[3] = {
			{ 100, 100, 0 }, { 900, 100, -100 }, { 500, 700, 0 }
		};
		const GLfloat red[4] = { 1, 0, 0, 1 };
		const float l[3] = { 500.5f, 700.5f, 40.0f };
		static const unsigned pts[4][2] = {
			{ 250, 150 }, { 500, 300 }, { 700, 200 }, { 820, 140 }
		};
		float base[3];
		unsigned i;

		glMatrixMode(GL_PROJECTION);
		glPushMatrix();
		glLoadIdentity();
		glOrtho(0.0, 1024.0, 0.0, 768.0, -200.0, 200.0);
		glMatrixMode(GL_MODELVIEW);
		glFogi(GL_FOG_MODE, GL_LINEAR);
		glFogf(GL_FOG_START, 0.0f);
		glFogf(GL_FOG_END, 100.0f);
		glFogfv(GL_FOG_COLOR, red);
		glHint(GL_FOG_HINT, GL_DONT_CARE);
		glEnable(GL_FOG);
		if (arm == 15) {
			setup_light(l);
			draw_lit(GL_TRIANGLES, fv, 3);
			base[0] = base[1] = base[2] = lit_value(l, &fv[2]);
		} else {
			draw_colored(GL_TRIANGLES, fv, 3);
			base[0] = palette[2][0];
			base[1] = palette[2][1];
			base[2] = palette[2][2];
		}
		end_frame(dpy, win);
		glDisable(GL_FOG);
		glDisable(GL_LIGHTING);
		glMatrixMode(GL_PROJECTION);
		glPopMatrix();
		glMatrixMode(GL_MODELVIEW);
		for (i = 0; i < 4; i++) {
			const float x = pts[i][0] + 0.5f, y = pts[i][1] + 0.5f;
			const float f = 1.0f - bary_b(&fv[0], &fv[1], &fv[2], x, y);
			const float e[3] = {
				f * base[0] + (1.0f - f) * 255.0f,
				f * base[1], f * base[2]
			};
			char what[64];

			snprintf(what, sizeof(what), "fog factor %.2f", f);
			expect_rgb(pts[i][0], pts[i][1], e, what);
		}
		break;
	}
	case 9:		/* clipfar: vertex 2 (provoking) beyond the far plane */
	case 10: {	/* clipnear: vertex 0 beyond it */
		struct vtx c[3];

		memcpy(c, tri, sizeof(c));
		/* The window's ortho maps eye z -1..1; z = -3 is past the far
		 * plane, so the visible part ends where z crosses -1. */
		if (arm == 9)
			c[2].z = -3.0f;
		else
			c[0].z = -3.0f;
		draw_colored(GL_TRIANGLES, c, 3);
		end_frame(dpy, win);
		if (arm == 9) {
			expect_vertex(500, 200, 2, "inside the clipped part");
			expect_vertex(300, 150, 2, "inside, left");
			expect_vertex(700, 150, 2, "inside, right");
			expect_rgb(500, 500, (const float[3]){ 64, 64, 64 },
				   "past the far plane (clear)");
		} else {
			expect_vertex(800, 130, 2, "near vertex 1");
			expect_vertex(500, 600, 2, "near vertex 2");
			expect_vertex(600, 300, 2, "interior");
			expect_rgb(160, 115, (const float[3]){ 64, 64, 64 },
				   "near vertex 0, past the far plane (clear)");
		}
		break;
	}
	case 11: {	/* litpos: the light right above vertex 2 */
		const float l[3] = { 500.5f, 700.5f, 40.0f };
		const float e = lit_value(l, &tri[2]);

		setup_light(l);
		draw_lit(GL_TRIANGLES, tri, 3);
		end_frame(dpy, win);
		glDisable(GL_LIGHTING);
		printf("   lit at the corners: %.0f %.0f %.0f\n",
		       lit_value(l, &tri[0]), lit_value(l, &tri[1]), e);
		expect_gray(200, 130, e, "near vertex 0");
		expect_gray(800, 130, e, "near vertex 1");
		expect_gray(500, 650, e, "near vertex 2");
		expect_gray(500, 300, e, "centroid");
		break;
	}
	case 12: {	/* litstrip */
		static const struct vtx s[4] = {
			{ 100, 100, 0 }, { 100, 700, 0 }, { 900, 100, 0 },
			{ 900, 700, 0 }
		};
		const float l[3] = { 100.5f, 100.5f, 400.0f };

		setup_light(l);
		draw_lit(GL_TRIANGLE_STRIP, s, 4);
		end_frame(dpy, win);
		glDisable(GL_LIGHTING);
		printf("   lit at the vertices: %.0f %.0f %.0f %.0f\n",
		       lit_value(l, &s[0]), lit_value(l, &s[1]),
		       lit_value(l, &s[2]), lit_value(l, &s[3]));
		expect_gray(200, 200, lit_value(l, &s[2]),
			    "triangle 0, near vertex 0");
		expect_gray(300, 300, lit_value(l, &s[2]), "triangle 0");
		expect_gray(800, 600, lit_value(l, &s[3]),
			    "triangle 1, near vertex 3");
		expect_gray(700, 500, lit_value(l, &s[3]), "triangle 1");
		break;
	}
	case 13:	/* litquads */
	case 14: {	/* litpoly */
		const float l[3] = { 100.5f, 100.5f, 400.0f };
		const float e = lit_value(l, &rect[arm == 13 ? 3 : 0]);

		setup_light(l);
		draw_lit(arm == 13 ? GL_QUADS : GL_POLYGON, rect, 4);
		end_frame(dpy, win);
		glDisable(GL_LIGHTING);
		printf("   lit at the vertices: %.0f %.0f %.0f %.0f\n",
		       lit_value(l, &rect[0]), lit_value(l, &rect[1]),
		       lit_value(l, &rect[2]), lit_value(l, &rect[3]));
		expect_gray(150, 150, e, "near vertex 0");
		expect_gray(850, 150, e, "near vertex 1");
		expect_gray(850, 650, e, "near vertex 2");
		expect_gray(150, 650, e, "near vertex 3");
		expect_gray(500, 400, e, "centre");
		break;
	}
	}
}

int main(void)
{
	static int attribs[] = {
		GLX_RGBA, GLX_DOUBLEBUFFER, GLX_DEPTH_SIZE, 16,
		GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8, None
	};
	Display *dpy;
	XVisualInfo *vi;
	GLXContext ctx;
	XSetWindowAttributes swa;
	Window win;
	const char *renderer, *arm, *ext;
	unsigned W, H, arm_index, arm_first = 0, arm_end = NARMS;
	int native, has_pv;

	arm = getenv("GLWCFLAT_ARM");
	if (arm && *arm) {
		unsigned k;

		for (k = 0; k < NARMS; k++)
			if (!strcmp(arm, names[k]))
				break;
		if (k == NARMS) {
			fprintf(stderr, "GLWCFLAT_ARM must be one of:");
			for (k = 0; k < NARMS; k++)
				fprintf(stderr, " %s", names[k]);
			fprintf(stderr, "\n");
			return 2;
		}
		arm_first = k;
		arm_end = k + 1;
	}

	dpy = XOpenDisplay(NULL);
	if (!dpy) {
		fprintf(stderr, "glwcflat: cannot open DISPLAY (X must be up)\n");
		return 1;
	}
	W = (unsigned)DisplayWidth(dpy, DefaultScreen(dpy));
	H = (unsigned)DisplayHeight(dpy, DefaultScreen(dpy));
	if (W < 1024 || H < 768) {
		fprintf(stderr, "glwcflat: needs a display of at least 1024x768\n");
		return 1;
	}
	W = 1024;
	H = 768;
	vi = glXChooseVisual(dpy, DefaultScreen(dpy), attribs);
	if (!vi) {
		fprintf(stderr, "glwcflat: no double-buffered RGBA visual\n");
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
	XStoreName(dpy, win, "glwcflat");
	XMapWindow(dpy, win);
	XSync(dpy, False);
	if (!ctx || !glXMakeCurrent(dpy, win, ctx)) {
		fprintf(stderr, "glwcflat: context/make-current failed\n");
		return 1;
	}
	renderer = (const char *)glGetString(GL_RENDERER);
	printf("GL_RENDERER: %s\nwindow     : %ux%u\n",
	       renderer ? renderer : "(null)", W, H);
	native = renderer && strstr(renderer, "native draw submission") != NULL;
	if (!native && getenv("GLWCFLAT_ANY_RENDERER") &&
	    *getenv("GLWCFLAT_ANY_RENDERER") == '1') {
		printf("GLWCFLAT_ANY_RENDERER=1: measuring %s, NOT the hardware\n",
		       renderer ? renderer : "(null)");
		native = 1;
	}
	check(native, "the native draw path is installed");
	if (!native) {
		printf("== FAIL: not measuring the hardware ==\n");
		return 1;
	}
	ext = (const char *)glGetString(GL_EXTENSIONS);
	has_pv = ext && strstr(ext, "GL_EXT_provoking_vertex") != NULL;
	if (has_pv)
		provoking_vertex = (void (*)(GLenum))glXGetProcAddress(
			(const GLubyte *)"glProvokingVertexEXT");
	has_pv = has_pv && provoking_vertex;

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
		run_arm(arm_index, dpy, win, has_pv);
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
