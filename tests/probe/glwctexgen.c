// SPDX-License-Identifier: MIT
/*
 * glwctexgen -- what does glTexGen / the texture matrix do on this driver, and
 * which path runs it?
 *
 * The vendor implements texture-coordinate generation on the geometry engine
 * (per-coordinate function codes 0xa9 OBJECT_LINEAR, 0xaa EYE_LINEAR, 0xab
 * SPHERE_MAP, 0xac NORMAL_MAP, 0xad REFLECTION_MAP in registers 110..113, the
 * planes in 114..129, the texture matrix in 94..109 and texcoord function 51 --
 * the documentation set in docs/).  Mesa compiles all of
 * it into the vertex program instead, and this driver's hardware-T&L reader
 * keeps a draw on the engine only when every output is an affine map of ONE
 * vertex input.  Object- and eye-linear generation and a texture matrix are
 * such maps (of the position, or of the texcoord); sphere/reflection mapping
 * is not (it needs the normal and a normalise), so those draws are interpreted
 * on the CPU.
 *
 * Each arm draws one quad, x,y in [-1,1] (object space), under
 * glOrtho(-2,2,-2,2), textured with a 2x2 NEAREST/CLAMP_TO_EDGE image whose
 * texels are red (0,0), green (1,0), blue (0,1), white (1,1), and reads the
 * quad's four quadrant centres; the expectation is the GL specification's
 * arithmetic, worked in the arm comment.  Pixels prove correctness; the
 * per-process "hardware T&L ... fell back" statistics that Mesa prints at
 * exit say which path drew them, and are the reason this probe exists.
 *
 * Arms (GLWCTEXGEN_ARM=, default all):
 *   objlinear  S = 0.5 x + 0.5, T = 0.5 y + 0.5 (object planes): texels as laid out
 *   eyelinear  S plane set at identity modelview, then the quad drawn under a
 *              modelview translated by +1 in x: S = 0.25 (x + 1) + 0.5, in
 *              [0.5, 1.0] -- the whole quad samples texel column 1
 *   texmatrix  glMatrixMode(GL_TEXTURE) translate(0.5, 0, 0): s in [0.5, 1.5],
 *              clamped -- column 1 everywhere
 *   sphere     GL_SPHERE_MAP on S and T, flat normal (1,1,1)/sqrt(3), the quad
 *              at eye z = -10 so GL's per-vertex eye vector u = normalize(x, y,
 *              -10) is nearly (0,0,-1) at every vertex: r = u - 2 (n.u) n is
 *              (0.63..0.69, same, -0.46..-0.20), s = t in [0.77, 0.80] --
 *              texel (1,1), white, everywhere.  (At eye z = 0 the eye vector
 *              lies in the quad's plane and the map degenerates to a texel
 *              per quadrant -- measured on the interpreter, not a bug.)
 *
 * ABI 1.50 (DRM_WILDCAT_FEATURE_TEXGEN): sphere/normal/reflection generation
 * runs on the geometry engine (function codes 0xab/0xac/0xad, routine 0x20/
 * 0x22, the STR3+normal layout unlit), so the sphere arm joined the DEFAULT
 * run beside five new native arms -- reflect2d, normalmap (a rotated modelview:
 * the normal-matrix word-order witness), cubereflect (planet --cube-reflect's
 * state), sphererot (the eye distance moved into the modelview) and rescale
 * (GL_RESCALE_NORMAL folded into the engine's normal matrix) and nonunit
 * (|n| = 3 with no GL_NORMALIZE -- measured: the engine does NOT
 * normalize internally, it implements GL's raw non-unit arithmetic exactly,
 * so the arm pins that semantic).  One arm stays OPT-IN: normalize
 * (GL_NORMALIZE stays on the exact CPU path; the gate asserts the fallback).
 * The texgen arms draw with NO glTexCoord: a per-vertex texcoord input
 * beside generated coordinates keeps the draw on the CPU.
 *
 * ABI 1.77 (DRM_WILDCAT_FEATURE_LIT_TEXGEN): `litsphere` -- one directional
 * light beside a 2D sphere map, N.L 0.577 and 0.808 through colour material
 * -- runs in the default run; lighting and texgen share the engine.
 *
 * ABI 1.80 (DRM_WILDCAT_FEATURE_LINEAR_TEXGEN): the engine's object-linear
 * planes and live texture matrix.  Three arms read a 9x9 grid of pixels over
 * an 8x8 texture whose every texel has its own colour, against GL's arithmetic
 * worked here on the CPU (samples within 0.15 texel of a texel edge are
 * skipped), each at three texture-matrix angles:
 *   objrot     GL_OBJECT_LINEAR S,T with oblique planes under a rotated and
 *              translated modelview (object-linear must ignore it)
 *   eyemove    GL_EYE_LINEAR planes set under one modelview, the quad drawn
 *              under another (the eye moved), and a rotating texture matrix
 *   texmatrot  vertex texcoords under a rotating, scaling, translating
 *              texture matrix
 *
 * ABI 1.81 (DRM_WILDCAT_FEATURE2_TEXGEN_FOG): fog beside texgen.  Both arms
 * draw under GL_MODULATE with a white colour: the textured-fog program reader
 * knows the MODULATE shape (a REPLACE fog program diverts to softpipe whatever
 * the coordinates).
 *   fogsphere  the sphere arm under GL_LINEAR fog (start 5, end 15, black):
 *              the quad sits at eye distance 10, f = 0.5, so the white texel
 *              reads 128
 *   fogobjrot  objrot's planes and rotated modelview at 30 degrees under
 *              GL_LINEAR fog (start 0, end 10): the quad sits at eye distance
 *              5, f = 0.5, so every grid texel reads half its colour.  Fog
 *              puts the real modelview in the transform block's second
 *              matrix, so this also says whether object-linear generation
 *              reads it.
 *
 * ABI 1.91 (DRM_WILDCAT_FEATURE2_TWO_UNIT_TEXGEN): texgen beside a second
 * unit.  Unit 0 is the red/green/blue/white texture, unit 1 a 2x2 RGB "shade"
 * texture, both MODULATE under a white per-vertex colour, so every pixel is
 * unit 0's texel times unit 1's (255 or 128).  Drawn smooth, so the quads go
 * out under the quads' header (ABI 1.90) with the normal:
 *   twoobj1    unit 0 per-vertex (s, t) = (0.5 x + 0.5, 0.5 y + 0.5), unit 1
 *              GL_OBJECT_LINEAR S = -0.5 x + 0.5, T = 0.25 over a texture
 *              whose column 1 is grey: the LEFT half is halved -- red 128,
 *              green 255, blue 128, white 255 by quadrant
 *   twoobj0    the roles swapped: unit 0 object-linear (objlinear's planes),
 *              unit 1 per-vertex s = -0.5 x + 0.5 -- the same picture
 *   twosphere  unit 0 per-vertex as twoobj1, unit 1 GL_SPHERE_MAP with the
 *              sphere arm's normal and eye distance (s = t = 0.78) over a
 *              texture grey only at texel (1,1): every quadrant halved
 *   twocull    twoobj1 under back-face culling: a CW quad leaves nothing,
 *              the CCW one twoobj1's picture
 *
 * Build and run on the blade (X must be UP):
 *   gcc -O2 -Wall -Wextra -std=c99 -o glwctexgen glwctexgen.c -lGL -lX11 -lm
 *   cd /root/mesa && meson devenv -C b-wildcat \
 *      env WILDCAT_NATIVE=1 DISPLAY=:1 /root/wildcat/probe/glwctexgen
 */
#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* GL 1.2/1.3 enums, in case the build box's gl.h predates them. */
#ifndef GL_RESCALE_NORMAL
#define GL_RESCALE_NORMAL		0x803A
#endif
#ifndef GL_NORMAL_MAP
#define GL_NORMAL_MAP			0x8511
#endif
#ifndef GL_REFLECTION_MAP
#define GL_REFLECTION_MAP		0x8512
#endif
#ifndef GL_TEXTURE_CUBE_MAP
#define GL_TEXTURE_CUBE_MAP		0x8513
#endif
#ifndef GL_TEXTURE_CUBE_MAP_POSITIVE_X
#define GL_TEXTURE_CUBE_MAP_POSITIVE_X	0x8515
#endif

#define TOL		8

static int failures;
static unsigned W, H;

/* ABI 1.81: the fog factor the grid's expected colours are scaled by (fog
 * colour black). */
static float grid_scale = 1.0f;

static void check(int ok, const char *what)
{
	printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what);
	if (!ok)
		failures++;
}

/* Texel colours: index = s_texel + 2 * t_texel. */
static const unsigned char texel_rgb[4][3] = {
	{ 255, 0, 0 }, { 0, 255, 0 }, { 0, 0, 255 }, { 255, 255, 255 }
};
static const char *const texel_name[4] = { "red", "green", "blue", "white" };

/* Window pixel of object-space (x, y) under glOrtho(-2,2,-2,2) and a modelview
 * translation of (tx, 0). */
static void window_of(float x, float y, float tx, unsigned *px, unsigned *py)
{
	*px = (unsigned)((float)W * ((x + tx) / 4.0f + 0.5f) + 0.5f);
	*py = (unsigned)((float)H * (y / 4.0f + 0.5f) + 0.5f);
}

static void expect_texel(float x, float y, float tx, unsigned texel,
			 const char *what)
{
	unsigned char px[4];
	unsigned wx, wy;
	char label[200];

	window_of(x, y, tx, &wx, &wy);
	glReadPixels((GLint)wx, (GLint)wy, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
	snprintf(label, sizeof(label),
		 "%s at object (%+.1f,%+.1f) -> window (%u,%u) is %s: %u/%u/%u",
		 what, (double)x, (double)y, wx, wy, texel_name[texel],
		 px[0], px[1], px[2]);
	check(abs((int)px[0] - (int)texel_rgb[texel][0]) <= TOL &&
	      abs((int)px[1] - (int)texel_rgb[texel][1]) <= TOL &&
	      abs((int)px[2] - (int)texel_rgb[texel][2]) <= TOL, label);
}

static void expect_rgb(float x, float y, unsigned r, unsigned g, unsigned b,
		       const char *what)
{
	unsigned char px[4];
	unsigned wx, wy;
	char label[200];

	window_of(x, y, 0.0f, &wx, &wy);
	glReadPixels((GLint)wx, (GLint)wy, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
	snprintf(label, sizeof(label),
		 "%s at object (%+.1f,%+.1f) -> window (%u,%u) is %u/%u/%u: "
		 "%u/%u/%u", what, (double)x, (double)y, wx, wy, r, g, b,
		 px[0], px[1], px[2]);
	check(abs((int)px[0] - (int)r) <= TOL && abs((int)px[1] - (int)g) <= TOL &&
	      abs((int)px[2] - (int)b) <= TOL, label);
}

/* Cube face colours, +X -X +Y -Y +Z -Z. */
static const unsigned char face_rgb[6][3] = {
	{ 255, 0, 0 }, { 0, 255, 0 }, { 0, 0, 255 },
	{ 255, 255, 255 }, { 255, 255, 0 }, { 0, 255, 255 }
};
static const char *const face_name[6] = {
	"+X red", "-X green", "+Y blue", "-Y white", "+Z yellow", "-Z cyan"
};

static void expect_face(float x, float y, float tx, unsigned face,
			const char *what)
{
	unsigned char px[4];
	unsigned wx, wy;
	char label[200];

	window_of(x, y, tx, &wx, &wy);
	glReadPixels((GLint)wx, (GLint)wy, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
	snprintf(label, sizeof(label),
		 "%s at object (%+.1f,%+.1f) -> window (%u,%u) is %s: %u/%u/%u",
		 what, (double)x, (double)y, wx, wy, face_name[face],
		 px[0], px[1], px[2]);
	check(abs((int)px[0] - (int)face_rgb[face][0]) <= TOL &&
	      abs((int)px[1] - (int)face_rgb[face][1]) <= TOL &&
	      abs((int)px[2] - (int)face_rgb[face][2]) <= TOL, label);
}

/*
 * ABI 1.80 arms: column-major 4x4 helpers, as GL stores matrices, and the
 * 8x8 grid texture -- texel (i, j) is (32 i + 16, 32 j + 16, 200).
 */
static void mat_mul(const float *a, const float *b, float *out)
{
	float r[16];
	unsigned c, k;

	for (c = 0; c < 4; c++)
		for (k = 0; k < 4; k++)
			r[c * 4 + k] = a[0 * 4 + k] * b[c * 4 + 0] +
				       a[1 * 4 + k] * b[c * 4 + 1] +
				       a[2 * 4 + k] * b[c * 4 + 2] +
				       a[3 * 4 + k] * b[c * 4 + 3];
	memcpy(out, r, sizeof(r));
}

static void mat_apply(const float *m, const float v[4], float out[4])
{
	unsigned k;

	for (k = 0; k < 4; k++)
		out[k] = m[k] * v[0] + m[4 + k] * v[1] + m[8 + k] * v[2] +
			 m[12 + k] * v[3];
}

/* Rotation about z by `deg`, then translation (tx, ty, tz): T * R. */
static void mat_rt(float deg, float tx, float ty, float tz, float *m)
{
	const float a = deg * 3.14159265f / 180.0f;
	const float c = cosf(a), sn = sinf(a);

	memset(m, 0, 16 * sizeof(*m));
	m[0] = c;  m[1] = sn;
	m[4] = -sn; m[5] = c;
	m[10] = 1.0f; m[15] = 1.0f;
	m[12] = tx; m[13] = ty; m[14] = tz;
}

/* The inverse of a mat_rt matrix. */
static void mat_rt_inverse(float deg, float tx, float ty, float tz, float *m)
{
	float r[16], t[16];

	mat_rt(-deg, 0.0f, 0.0f, 0.0f, r);
	mat_rt(0.0f, -tx, -ty, -tz, t);
	mat_mul(r, t, m);
}

/* A plane (row vector) times a matrix: p' = p M. */
static void plane_times(const float p[4], const float *m, float out[4])
{
	unsigned c;

	for (c = 0; c < 4; c++)
		out[c] = p[0] * m[c * 4 + 0] + p[1] * m[c * 4 + 1] +
			 p[2] * m[c * 4 + 2] + p[3] * m[c * 4 + 3];
}

static GLuint grid_texture(void)
{
	unsigned char t[8 * 8 * 4];
	GLuint id;
	unsigned i, j;

	for (j = 0; j < 8; j++)
		for (i = 0; i < 8; i++) {
			t[(j * 8 + i) * 4 + 0] = (unsigned char)(32 * i + 16);
			t[(j * 8 + i) * 4 + 1] = (unsigned char)(32 * j + 16);
			t[(j * 8 + i) * 4 + 2] = 200;
			t[(j * 8 + i) * 4 + 3] = 255;
		}
	glGenTextures(1, &id);
	glBindTexture(GL_TEXTURE_2D, id);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 8, 8, 0, GL_RGBA,
		     GL_UNSIGNED_BYTE, t);
	return id;
}

/* The texel a clamped coordinate lands in, or -1 within 0.15 texel of an
 * edge (where float rounding may legitimately pick either side). */
static int grid_texel(float c)
{
	float f;

	c = c < 0.0f ? 0.0f : c > 1.0f ? 1.0f : c;
	f = c * 8.0f;
	if (f >= 8.0f)
		return 7;
	if (f - (float)(int)f < 0.15f && f >= 0.15f)
		return -1;
	if ((float)(int)f + 1.0f - f < 0.15f && f <= 7.85f)
		return -1;
	return (int)f;
}

/*
 * Read a 9x9 grid over the quad drawn under modelview `mv` at object z = 0,
 * and compare each pixel with texel_of(object point) as GL computes it.
 * glOrtho(-2,2,-2,2) maps eye (x, y) to window W (x/4 + 1/2), H (y/4 + 1/2).
 */
static void expect_grid(const char *what, const float *mv, const float *mv_inv,
			void (*coord)(const float obj[4], float st[2],
				      const void *ctx), const void *ctx)
{
	unsigned k, read = 0, bad = 0;
	char label[200];

	for (k = 0; k < 81; k++) {
		const float o[4] = { -0.9f + 0.225f * (float)(k % 9),
				     -0.9f + 0.225f * (float)(k / 9), 0.0f, 1.0f };
		float e[4], obj[4], st[2];
		unsigned char px[4];
		int wx, wy, ti, tj;

		mat_apply(mv, o, e);
		wx = (int)((float)W * (e[0] / 4.0f + 0.5f));
		wy = (int)((float)H * (e[1] / 4.0f + 0.5f));
		/* The pixel centre, back in object space. */
		e[0] = (((float)wx + 0.5f) / (float)W - 0.5f) * 4.0f;
		e[1] = (((float)wy + 0.5f) / (float)H - 0.5f) * 4.0f;
		mat_apply(mv_inv, e, obj);
		coord(obj, st, ctx);
		ti = grid_texel(st[0]);
		tj = grid_texel(st[1]);
		if (ti < 0 || tj < 0)
			continue;
		read++;
		glReadPixels(wx, wy, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
		if (abs((int)px[0] - (int)((float)(32 * ti + 16) * grid_scale + 0.5f)) > TOL ||
		    abs((int)px[1] - (int)((float)(32 * tj + 16) * grid_scale + 0.5f)) > TOL ||
		    abs((int)px[2] - (int)(200.0f * grid_scale + 0.5f)) > TOL) {
			if (bad < 4)
				printf("    object (%+.2f,%+.2f) window (%d,%d): "
				       "s,t %.3f,%.3f want texel %d,%d, got "
				       "%u/%u/%u\n", (double)obj[0],
				       (double)obj[1], wx, wy, (double)st[0],
				       (double)st[1], ti, tj, px[0], px[1],
				       px[2]);
			bad++;
		}
	}
	snprintf(label, sizeof(label),
		 "%s: %u of %u grid pixels sample GL's texel", what,
		 read - bad, read);
	check(read >= 24 && bad == 0, label);
}

/* Context of the ABI 1.80 arms' coordinate functions. */
struct linear_ctx {
	float s_plane[4], t_plane[4];	/* object planes (eye ones folded) */
	float tm[16];			/* texture matrix, column-major */
	const float *mv;		/* eye-linear: the drawing modelview */
	int from_texcoord;		/* texmatrot: (s, t) = ((x+1)/2, (y+1)/2) */
};

static void linear_coord(const float obj[4], float st[2], const void *p)
{
	const struct linear_ctx *c = p;
	float in[4], out[4];

	if (c->from_texcoord) {
		in[0] = (obj[0] + 1.0f) * 0.5f;
		in[1] = (obj[1] + 1.0f) * 0.5f;
	} else {
		float pos[4];

		memcpy(pos, obj, sizeof(pos));
		if (c->mv)
			mat_apply(c->mv, obj, pos);
		in[0] = c->s_plane[0] * pos[0] + c->s_plane[1] * pos[1] +
			c->s_plane[2] * pos[2] + c->s_plane[3] * pos[3];
		in[1] = c->t_plane[0] * pos[0] + c->t_plane[1] * pos[1] +
			c->t_plane[2] * pos[2] + c->t_plane[3] * pos[3];
	}
	in[2] = 0.0f;
	in[3] = 1.0f;
	mat_apply(c->tm, in, out);
	st[0] = out[0] / out[3];
	st[1] = out[1] / out[3];
}

/* The texgen arms' quad without texcoords, and with them, at object z = 0. */
static void draw_quad_flat(int texcoords)
{
	glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	glColor3f(1.0f, 1.0f, 1.0f);
	glBegin(GL_QUADS);
	if (texcoords) glTexCoord2f(0.0f, 0.0f);
	glVertex3f(-1.0f, -1.0f, 0.0f);
	if (texcoords) glTexCoord2f(1.0f, 0.0f);
	glVertex3f( 1.0f, -1.0f, 0.0f);
	if (texcoords) glTexCoord2f(1.0f, 1.0f);
	glVertex3f( 1.0f,  1.0f, 0.0f);
	if (texcoords) glTexCoord2f(0.0f, 1.0f);
	glVertex3f(-1.0f,  1.0f, 0.0f);
	glEnd();
	glFinish();
}

static void draw_quad(float nx, float ny, float nz, float z)
{
	glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	glColor3f(1.0f, 1.0f, 1.0f);
	glBegin(GL_QUADS);
	glNormal3f(nx, ny, nz);
	glTexCoord2f(0.0f, 0.0f); glVertex3f(-1.0f, -1.0f, z);
	glTexCoord2f(1.0f, 0.0f); glVertex3f( 1.0f, -1.0f, z);
	glTexCoord2f(1.0f, 1.0f); glVertex3f( 1.0f,  1.0f, z);
	glTexCoord2f(0.0f, 1.0f); glVertex3f(-1.0f,  1.0f, z);
	glEnd();
	glFinish();
}

/*
 * The texgen arms' quad: NO glTexCoord.  A per-vertex texcoord would become a
 * TEX0 vertex INPUT feeding the non-generated coordinates, and the engine's
 * packed layout cannot carry a real coordinate beside generated ones -- the
 * driver (correctly) keeps such draws on the CPU.  With no texcoord calls the
 * pass-through coordinates read the current-attribute constant (0, 0, 0, 1),
 * which is the shape the recognizer takes.
 */
/*
 * ABI 1.91: the two-unit quad.  `coords` names the unit that takes per-vertex
 * coordinates -- unit 0 (0.5 x + 0.5, 0.5 y + 0.5) or unit 1 (-0.5 x + 0.5,
 * 0.25) -- the other unit's coordinate is generated.
 */
static void draw_quad_2u_wound(float nx, float ny, float nz, float z,
			       int coords, int cw)
{
	static const float ccw_xy[4][2] = {
		{ -1.0f, -1.0f }, { 1.0f, -1.0f }, { 1.0f, 1.0f }, { -1.0f, 1.0f }
	};
	static const float cw_xy[4][2] = {
		{ -1.0f, -1.0f }, { -1.0f, 1.0f }, { 1.0f, 1.0f }, { 1.0f, -1.0f }
	};
	const float (*xy)[2] = cw ? cw_xy : ccw_xy;
	unsigned k;

	glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	glBegin(GL_QUADS);
	glNormal3f(nx, ny, nz);
	for (k = 0; k < 4; k++) {
		/* Per vertex: a constant colour folds into the fragment program,
		 * and the two-unit MODULATE reader takes the colour INPUT. */
		glColor3f(1.0f, 1.0f, 1.0f);
		if (coords == 0)
			glMultiTexCoord2f(GL_TEXTURE0, 0.5f * xy[k][0] + 0.5f,
					  0.5f * xy[k][1] + 0.5f);
		else
			glMultiTexCoord2f(GL_TEXTURE1, -0.5f * xy[k][0] + 0.5f,
					  0.25f);
		glVertex3f(xy[k][0], xy[k][1], z);
	}
	glEnd();
	glFinish();
}

static void draw_quad_2u(float nx, float ny, float nz, float z, int coords)
{
	draw_quad_2u_wound(nx, ny, nz, z, coords, 0);
}

static void draw_quad_n(float nx, float ny, float nz, float z)
{
	glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	glColor3f(1.0f, 1.0f, 1.0f);
	glBegin(GL_QUADS);
	glNormal3f(nx, ny, nz);
	glVertex3f(-1.0f, -1.0f, z);
	glVertex3f( 1.0f, -1.0f, z);
	glVertex3f( 1.0f,  1.0f, z);
	glVertex3f(-1.0f,  1.0f, z);
	glEnd();
	glFinish();
}

int main(void)
{
	static int attribs[] = {
		GLX_RGBA, GLX_DOUBLEBUFFER, GLX_DEPTH_SIZE, 16,
		GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8, None
	};
	static const char *const names[] = {
		"objlinear", "eyelinear", "texmatrix", "sphere",
		"reflect2d", "normalmap", "cubereflect", "sphererot",
		"rescale", "nonunit", "normalize", "litcube", "litsphere",
		"objrot", "eyemove", "texmatrot", "fogsphere", "fogobjrot",
		"twoobj1", "twoobj0", "twosphere", "twocull"
	};
	const unsigned narms = sizeof(names) / sizeof(names[0]);
	static const GLfloat s_obj[4] = { 0.5f, 0.0f, 0.0f, 0.5f };
	static const GLfloat t_obj[4] = { 0.0f, 0.5f, 0.0f, 0.5f };
	static const GLfloat s_eye[4] = { 0.25f, 0.0f, 0.0f, 0.75f };
	unsigned char texels[4 * 4];
	Display *dpy;
	XVisualInfo *vi;
	GLXContext ctx;
	XSetWindowAttributes swa;
	Window win;
	GLuint tex, cube, grid, shade, corner;
	const char *renderer, *arm;
	unsigned arm_index, arm_first = 0, arm_end = 3, i;
	int default_run = 0;
	int native;

	arm = getenv("GLWCTEXGEN_ARM");
	if (arm && *arm && strcmp(arm, "all")) {
		unsigned k;

		for (k = 0; k < narms; k++)
			if (!strcmp(arm, names[k]))
				break;
		if (k == narms) {
			fprintf(stderr, "GLWCTEXGEN_ARM must be objlinear, eyelinear, "
					"texmatrix, sphere, reflect2d, normalmap, "
					"cubereflect, sphererot, rescale, "
					"nonunit, litcube, litsphere, normalize, "
					"objrot, eyemove, texmatrot, fogsphere, "
					"fogobjrot, twoobj1, twoobj0, twosphere, "
					"twocull or all\n");
			return 2;
		}
		arm_first = k;
		arm_end = k + 1;
	} else if (arm && *arm) {
		arm_end = narms;
	} else {
		/*
		 * ABI 1.50 default run: the sphere/reflection/normal-map arms
		 * are NATIVE now (the gate's clean-statistics check covers
		 * them).  `normalize` (GL_NORMALIZE stays on the exact CPU
		 * path -- the engine's table rsqrt is the lighting campaign's
		 * closed negative) and `litcube` (its cube rungs stay on the
		 * draw module) stay opt-in.  ABI 1.77: `litsphere` joins the
		 * default run.  ABI 1.80: objrot, eyemove and texmatrot too.
		 * ABI 1.81: fogsphere and fogobjrot.
		 */
		arm_end = narms;
		default_run = 1;
	}

	dpy = XOpenDisplay(NULL);
	if (!dpy) {
		fprintf(stderr, "glwctexgen: cannot open DISPLAY (X must be up)\n");
		return 1;
	}
	W = (unsigned)DisplayWidth(dpy, DefaultScreen(dpy));
	H = (unsigned)DisplayHeight(dpy, DefaultScreen(dpy));
	vi = glXChooseVisual(dpy, DefaultScreen(dpy), attribs);
	if (!vi) {
		fprintf(stderr, "glwctexgen: no double-buffered RGBA visual\n");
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
	XStoreName(dpy, win, "glwctexgen");
	XMapWindow(dpy, win);
	XSync(dpy, False);
	if (!ctx || !glXMakeCurrent(dpy, win, ctx)) {
		fprintf(stderr, "glwctexgen: context/make-current failed\n");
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
	/* Eye z in [-20, 0]: the sphere arm places its quad at z = -10. */
	glOrtho(-2.0, 2.0, -2.0, 2.0, 0.0, 20.0);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_LIGHTING);
	glShadeModel(GL_FLAT);

	for (i = 0; i < 4; i++) {
		texels[i * 4 + 0] = texel_rgb[i][0];
		texels[i * 4 + 1] = texel_rgb[i][1];
		texels[i * 4 + 2] = texel_rgb[i][2];
		texels[i * 4 + 3] = 255;
	}
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA,
		     GL_UNSIGNED_BYTE, texels);
	glEnable(GL_TEXTURE_2D);
	check(glGetError() == GL_NO_ERROR, "texture created");

	/* The cube map: six solid-colour 2x2 faces (ABI 1.50's cubereflect
	 * arm).  Created up front so the arm only binds it. */
	glGenTextures(1, &cube);
	glBindTexture(GL_TEXTURE_CUBE_MAP, cube);
	glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	for (i = 0; i < 6; i++) {
		unsigned char face[2 * 2 * 4];
		unsigned k;

		for (k = 0; k < 4; k++) {
			face[k * 4 + 0] = face_rgb[i][0];
			face[k * 4 + 1] = face_rgb[i][1];
			face[k * 4 + 2] = face_rgb[i][2];
			face[k * 4 + 3] = 255;
		}
		glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + i, 0, GL_RGBA,
			     2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, face);
	}
	grid = grid_texture();
	/* ABI 1.91: unit 1's RGB textures -- column 1 grey, and texel (1,1)
	 * alone grey. */
	{
		static const unsigned char shade_texels[2 * 2 * 3] = {
			255, 255, 255, 128, 128, 128,
			255, 255, 255, 128, 128, 128,
		};
		static const unsigned char corner_texels[2 * 2 * 3] = {
			255, 255, 255, 255, 255, 255,
			255, 255, 255, 128, 128, 128,
		};
		const unsigned char *const data[2] = { shade_texels, corner_texels };
		GLuint *const names2[2] = { &shade, &corner };
		unsigned k;

		glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
		for (k = 0; k < 2; k++) {
			glGenTextures(1, names2[k]);
			glBindTexture(GL_TEXTURE_2D, *names2[k]);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
					GL_NEAREST);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER,
					GL_NEAREST);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S,
					GL_CLAMP_TO_EDGE);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T,
					GL_CLAMP_TO_EDGE);
			glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 2, 2, 0, GL_RGB,
				     GL_UNSIGNED_BYTE, data[k]);
		}
		glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
	}
	glBindTexture(GL_TEXTURE_2D, tex);
	check(glGetError() == GL_NO_ERROR, "cube map and grid texture created");

	for (arm_index = arm_first; arm_index < arm_end; arm_index++) {
		float tx = 0.0f;

		if (default_run && (arm_index == 10 || arm_index == 11))
			continue;

		printf("\n-- %s arm --\n", names[arm_index]);
		glDisable(GL_TEXTURE_GEN_S);
		glDisable(GL_TEXTURE_GEN_T);
		glDisable(GL_TEXTURE_GEN_R);
		glDisable(GL_NORMALIZE);
		glDisable(GL_RESCALE_NORMAL);
		glDisable(GL_TEXTURE_CUBE_MAP);
		glDisable(GL_FOG);
		grid_scale = 1.0f;
		glEnable(GL_TEXTURE_2D);
		glBindTexture(GL_TEXTURE_2D, tex);
		glMatrixMode(GL_TEXTURE);
		glLoadIdentity();
		glMatrixMode(GL_MODELVIEW);
		glLoadIdentity();

		switch (arm_index) {
		case 0:	/* objlinear */
			glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_OBJECT_LINEAR);
			glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_OBJECT_LINEAR);
			glTexGenfv(GL_S, GL_OBJECT_PLANE, s_obj);
			glTexGenfv(GL_T, GL_OBJECT_PLANE, t_obj);
			glEnable(GL_TEXTURE_GEN_S);
			glEnable(GL_TEXTURE_GEN_T);
			draw_quad(0.0f, 0.0f, 1.0f, -1.0f);
			expect_texel(-0.5f, -0.5f, tx, 0, "lower left");
			expect_texel( 0.5f, -0.5f, tx, 1, "lower right");
			expect_texel(-0.5f,  0.5f, tx, 2, "upper left");
			expect_texel( 0.5f,  0.5f, tx, 3, "upper right");
			break;
		case 1:	/* eyelinear */
			/* Planes are multiplied by the inverse modelview at
			 * glTexGen time: identity here, so the eye plane IS
			 * s_eye.  The draw then runs under translate(+1,0,0),
			 * S = 0.25 x_eye + 0.75 = 0.25 (x + 1) + 0.75 in
			 * [0.75, 1.25] for x in [-1, 1] -- column 1 everywhere,
			 * while an object-space reading of the same numbers
			 * would give [0.5, 1.0]: also column 1.  So T carries
			 * the discriminator instead: T = 0.5 y_eye + 0.5 with
			 * the modelview ALSO translated by +1 in y is
			 * [0.5, 1.5] -- row 1 everywhere; an object-space
			 * reading gives rows 0 and 1. */
			glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_EYE_LINEAR);
			glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_EYE_LINEAR);
			glTexGenfv(GL_S, GL_EYE_PLANE, s_eye);
			glTexGenfv(GL_T, GL_EYE_PLANE, t_obj);
			glEnable(GL_TEXTURE_GEN_S);
			glEnable(GL_TEXTURE_GEN_T);
			tx = 1.0f;
			glTranslatef(tx, 1.0f, 0.0f);
			draw_quad(0.0f, 0.0f, 1.0f, -1.0f);
			/* The quad now sits at window y in [H/2, 3H/4]; read
			 * its lower and upper halves at object y = -0.5, +0.5
			 * which map to eye y = 0.5, 1.5. */
			{
				unsigned char px[4];
				unsigned wx, wy;
				char label[160];
				float ys[2] = { -0.5f, 0.5f };
				unsigned k;

				for (k = 0; k < 2; k++) {
					wx = (unsigned)((float)W * ((-0.5f + tx) / 4.0f + 0.5f) + 0.5f);
					wy = (unsigned)((float)H * ((ys[k] + 1.0f) / 4.0f + 0.5f) + 0.5f);
					glReadPixels((GLint)wx, (GLint)wy, 1, 1, GL_RGBA,
						     GL_UNSIGNED_BYTE, px);
					snprintf(label, sizeof(label),
						 "eye-linear at object (-0.5,%+.1f) -> window (%u,%u) "
						 "is white (column 1, row 1): %u/%u/%u",
						 (double)ys[k], wx, wy, px[0], px[1], px[2]);
					check(abs((int)px[0] - 255) <= TOL &&
					      abs((int)px[1] - 255) <= TOL &&
					      abs((int)px[2] - 255) <= TOL, label);
				}
			}
			break;
		case 2:	/* texmatrix */
			glMatrixMode(GL_TEXTURE);
			glTranslatef(0.5f, 0.0f, 0.0f);
			glMatrixMode(GL_MODELVIEW);
			draw_quad(0.0f, 0.0f, 1.0f, -1.0f);
			expect_texel(-0.5f, -0.5f, tx, 1, "lower left");
			expect_texel( 0.5f, -0.5f, tx, 1, "lower right");
			expect_texel(-0.5f,  0.5f, tx, 3, "upper left");
			expect_texel( 0.5f,  0.5f, tx, 3, "upper right");
			break;
		case 3:	/* sphere -- NATIVE since ABI 1.50 (no texcoord calls) */
			glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_SPHERE_MAP);
			glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_SPHERE_MAP);
			glEnable(GL_TEXTURE_GEN_S);
			glEnable(GL_TEXTURE_GEN_T);
			draw_quad_n(0.57735f, 0.57735f, 0.57735f, -10.0f);
			expect_texel(-0.5f, -0.5f, tx, 3, "lower left");
			expect_texel( 0.5f,  0.5f, tx, 3, "upper right");
			break;
		case 4:	/* reflect2d: REFLECTION_MAP on S,T, 2D texture.
			 * n = (0.6, 0, 0.8), quad at z = -10: u = normalize(x,
			 * y, -10) is near (0, 0, -1), n.u = -0.79 +- 0.06, so
			 * r = u - 2(n.u)n has rx = 0.95 +- 0.1 (column 1) and
			 * ry = +-0.1 (row 0, negatives clamp): GREEN
			 * everywhere, with >= 0.3 margin to the 0.5 texel
			 * boundary at every read point. */
			glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_REFLECTION_MAP);
			glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_REFLECTION_MAP);
			glEnable(GL_TEXTURE_GEN_S);
			glEnable(GL_TEXTURE_GEN_T);
			draw_quad_n(0.6f, 0.0f, 0.8f, -10.0f);
			expect_texel(-0.5f, -0.5f, tx, 1, "lower left");
			expect_texel( 0.5f, -0.5f, tx, 1, "lower right");
			expect_texel(-0.5f,  0.5f, tx, 1, "upper left");
			expect_texel( 0.5f,  0.5f, tx, 1, "upper right");
			break;
		case 5:	/* normalmap: NORMAL_MAP on S,T under a ROTATED
			 * modelview -- the normal-matrix word-order witness.
			 * n = (0.9, 0, 0.436), MV = rotz(+90): the eye normal
			 * is (0, 0.9, 0.436), s = 0 (column 0), t = 0.9 (row
			 * 1): BLUE.  A transposed normal matrix would rotate
			 * the other way, t = -0.9 clamps to row 0: red.  The
			 * rotation moves the quad's corners but not its
			 * centre, so only the centre is read. */
			glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_NORMAL_MAP);
			glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_NORMAL_MAP);
			glEnable(GL_TEXTURE_GEN_S);
			glEnable(GL_TEXTURE_GEN_T);
			glRotatef(90.0f, 0.0f, 0.0f, 1.0f);
			draw_quad_n(0.9f, 0.0f, 0.43589f, -10.0f);
			expect_texel(0.0f, 0.0f, tx, 2, "centre (rotated NM)");
			break;
		case 6:	/* cubereflect: REFLECTION_MAP on S,T,R with a cube
			 * map -- planet --cube-reflect's exact texgen state.
			 * n = (0, 0, 1): r = (0, 0, 1) at the centre, the +Z
			 * face.  n = (0.707, 0, 0.707): r = (1, 0, 0), +X. */
			glDisable(GL_TEXTURE_2D);
			glEnable(GL_TEXTURE_CUBE_MAP);
			glBindTexture(GL_TEXTURE_CUBE_MAP, cube);
			glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_REFLECTION_MAP);
			glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_REFLECTION_MAP);
			glTexGeni(GL_R, GL_TEXTURE_GEN_MODE, GL_REFLECTION_MAP);
			glEnable(GL_TEXTURE_GEN_S);
			glEnable(GL_TEXTURE_GEN_T);
			glEnable(GL_TEXTURE_GEN_R);
			draw_quad_n(0.0f, 0.0f, 1.0f, -10.0f);
			expect_face(0.0f, 0.0f, tx, 4, "centre reflects +Z");
			draw_quad_n(0.70711f, 0.0f, 0.70711f, -10.0f);
			expect_face(0.0f, 0.0f, tx, 0, "tilted normal reflects +X");
			break;
		case 7:	/* sphererot: the sphere arm's numbers with the eye
			 * distance moved into the MODELVIEW -- quad at z = +5
			 * under translate(0, 0, -15) is the same eye geometry,
			 * so the same white; an engine that ignored the
			 * modelview would see eye z = +5 and reflect the other
			 * way (column 0). */
			glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_SPHERE_MAP);
			glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_SPHERE_MAP);
			glEnable(GL_TEXTURE_GEN_S);
			glEnable(GL_TEXTURE_GEN_T);
			glTranslatef(0.0f, 0.0f, -15.0f);
			draw_quad_n(0.57735f, 0.57735f, 0.57735f, 5.0f);
			expect_texel(-0.5f, -0.5f, tx, 3, "lower left");
			expect_texel( 0.5f,  0.5f, tx, 3, "upper right");
			break;
		case 8:	/* rescale: GL_RESCALE_NORMAL under a uniform scale-2
			 * modelview, the reflect2d shape.  The inverse
			 * transpose halves the normal and the rescale factor
			 * 2 restores it -- folded into the engine's normal
			 * matrix, so the centre is GREEN like reflect2d.  A
			 * missing fold leaves n' = (0.3, 0, 0.4): rx = 0.29,
			 * column 0, red.  The scale moves the read points, so
			 * only the centre is read. */
			glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_REFLECTION_MAP);
			glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_REFLECTION_MAP);
			glEnable(GL_TEXTURE_GEN_S);
			glEnable(GL_TEXTURE_GEN_T);
			glEnable(GL_RESCALE_NORMAL);
			glTranslatef(0.0f, 0.0f, -12.0f);
			glScalef(2.0f, 2.0f, 2.0f);
			draw_quad_n(0.6f, 0.0f, 0.8f, 0.0f);
			expect_texel(0.0f, 0.0f, tx, 1, "centre (rescale folded)");
			break;
		case 10: /* normalize (OPT-IN): GL_NORMALIZE with |n| = 2.
			 * GL normalizes exactly, so the pixels are reflect2d's
			 * -- but the draw must stay on the CPU (the engine's
			 * table rsqrt is approximate; the gate asserts the
			 * fallback counter for this arm). */
			glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_REFLECTION_MAP);
			glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_REFLECTION_MAP);
			glEnable(GL_TEXTURE_GEN_S);
			glEnable(GL_TEXTURE_GEN_T);
			glEnable(GL_NORMALIZE);
			draw_quad_n(1.2f, 0.0f, 1.6f, -10.0f);
			expect_texel(0.0f, 0.0f, tx, 1, "centre (CPU-normalized)");
			break;
		case 11: /* litcube (OPT-IN): LIGHTING and TEXGEN in the same
			  * draw.  Once recorded as a hardware negative ("the
			  * engine draws BLACK"): the pixels read the clear
			  * colour because the kernel refused the submission
			  * -- the client sent the one-light routine 0x13 where
			  * the pair needs the complex class.  ABI 1.77 draws
			  * the 2D sphere rungs here on the engine; the cube
			  * rungs stay on the draw module (lighting beside a
			  * cube target is not admitted), so this arm is a
			  * mixed-path pixel check and stays opt-in. */
			glDisable(GL_TEXTURE_2D);
			glEnable(GL_TEXTURE_CUBE_MAP);
			glBindTexture(GL_TEXTURE_CUBE_MAP, cube);
			glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
			glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_REFLECTION_MAP);
			glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_REFLECTION_MAP);
			glTexGeni(GL_R, GL_TEXTURE_GEN_MODE, GL_REFLECTION_MAP);
			glEnable(GL_TEXTURE_GEN_S);
			glEnable(GL_TEXTURE_GEN_T);
			glEnable(GL_TEXTURE_GEN_R);
			{
				static const GLfloat half[4] = { 0.5f, 0.5f, 0.5f, 1.0f };
				static const GLfloat none[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
				unsigned char px[4];
				unsigned wx, wy;
				char label[200];

				static const GLfloat full[4] = { 1.0f, 1.0f, 1.0f, 1.0f };

				/* Rung 0: the same question with a 2D SPHERE
				 * map, to separate "lit + texgen" from "lit +
				 * a cube target".  The sphere arm's read point
				 * is texel (1,1), white, so ambient-only white
				 * lighting must leave it white. */
				glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
				glLightfv(GL_LIGHT0, GL_DIFFUSE, none);
				glLightfv(GL_LIGHT0, GL_SPECULAR, none);
				glLightModelfv(GL_LIGHT_MODEL_AMBIENT, full);
				glEnable(GL_LIGHTING);
				glEnable(GL_LIGHT0);
				glEnable(GL_COLOR_MATERIAL);
				glDisable(GL_TEXTURE_CUBE_MAP);
				glEnable(GL_TEXTURE_2D);
				glBindTexture(GL_TEXTURE_2D, tex);
				glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_SPHERE_MAP);
				glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_SPHERE_MAP);
				glDisable(GL_TEXTURE_GEN_R);
				draw_quad_n(0.57735f, 0.57735f, 0.57735f, -10.0f);
				window_of(-0.5f, -0.5f, tx, &wx, &wy);
				glReadPixels((GLint)wx, (GLint)wy, 1, 1, GL_RGBA,
					     GL_UNSIGNED_BYTE, px);
				snprintf(label, sizeof(label),
					 "lit(ambient) + 2D sphere map: white texel "
					 "at (%u,%u): %u/%u/%u", wx, wy,
					 px[0], px[1], px[2]);
				check(abs((int)px[0] - 255) <= TOL &&
				      abs((int)px[1] - 255) <= TOL &&
				      abs((int)px[2] - 255) <= TOL, label);
				glDisable(GL_TEXTURE_2D);
				glEnable(GL_TEXTURE_CUBE_MAP);
				glBindTexture(GL_TEXTURE_CUBE_MAP, cube);
				glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_REFLECTION_MAP);
				glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_REFLECTION_MAP);
				glTexGeni(GL_R, GL_TEXTURE_GEN_MODE, GL_REFLECTION_MAP);
				glEnable(GL_TEXTURE_GEN_R);

				/* Rung 0b: the same, on the CULLED complex
				 * twin 0x22 (the quad is front-facing, so
				 * nothing is culled).  The lighting work found
				 * 0x22 as tame as 0x20 for lighting; this asks
				 * whether the lit+texgen combination fares
				 * differently there. */
				glEnable(GL_CULL_FACE);
				glCullFace(GL_BACK);
				glDisable(GL_TEXTURE_CUBE_MAP);
				glEnable(GL_TEXTURE_2D);
				glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_SPHERE_MAP);
				glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_SPHERE_MAP);
				glDisable(GL_TEXTURE_GEN_R);
				draw_quad_n(0.57735f, 0.57735f, 0.57735f, -10.0f);
				window_of(-0.5f, -0.5f, tx, &wx, &wy);
				glReadPixels((GLint)wx, (GLint)wy, 1, 1, GL_RGBA,
					     GL_UNSIGNED_BYTE, px);
				snprintf(label, sizeof(label),
					 "lit(ambient) + 2D sphere on routine 0x22: "
					 "%u/%u/%u", px[0], px[1], px[2]);
				check(abs((int)px[0] - 255) <= TOL &&
				      abs((int)px[1] - 255) <= TOL &&
				      abs((int)px[2] - 255) <= TOL, label);
				glDisable(GL_CULL_FACE);
				glDisable(GL_TEXTURE_2D);
				glEnable(GL_TEXTURE_CUBE_MAP);
				glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_REFLECTION_MAP);
				glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_REFLECTION_MAP);
				glTexGeni(GL_R, GL_TEXTURE_GEN_MODE, GL_REFLECTION_MAP);
				glEnable(GL_TEXTURE_GEN_R);

				/* Rung 1: AMBIENT ONLY -- the lit colour is
				 * white no matter what the normal does, so
				 * this asks only whether a lit texgen draw
				 * reaches the texture stage at all. */
				glLightfv(GL_LIGHT0, GL_DIFFUSE, none);
				glLightfv(GL_LIGHT0, GL_SPECULAR, none);
				glLightModelfv(GL_LIGHT_MODEL_AMBIENT, full);
				glEnable(GL_LIGHTING);
				glEnable(GL_LIGHT0);
				glEnable(GL_COLOR_MATERIAL);
				draw_quad_n(0.0f, 0.0f, 1.0f, -10.0f);
				window_of(0.0f, 0.0f, tx, &wx, &wy);
				glReadPixels((GLint)wx, (GLint)wy, 1, 1, GL_RGBA,
					     GL_UNSIGNED_BYTE, px);
				snprintf(label, sizeof(label),
					 "lit(ambient only) + cube reflection: +Z yellow "
					 "at full: %u/%u/%u", px[0], px[1], px[2]);
				check(abs((int)px[0] - 255) <= TOL &&
				      abs((int)px[1] - 255) <= TOL &&
				      abs((int)px[2] - 0) <= TOL, label);
				/* Rung 2: the diffuse half-light. */
				glLightfv(GL_LIGHT0, GL_DIFFUSE, half);
				glLightModelfv(GL_LIGHT_MODEL_AMBIENT, none);
				draw_quad_n(0.0f, 0.0f, 1.0f, -10.0f);
				window_of(0.0f, 0.0f, tx, &wx, &wy);
				glReadPixels((GLint)wx, (GLint)wy, 1, 1, GL_RGBA,
					     GL_UNSIGNED_BYTE, px);
				snprintf(label, sizeof(label),
					 "lit + cube reflection at (%u,%u): +Z yellow "
					 "dimmed to half by N.L=1 x 0.5: %u/%u/%u",
					 wx, wy, px[0], px[1], px[2]);
				check(abs((int)px[0] - 128) <= TOL &&
				      abs((int)px[1] - 128) <= TOL &&
				      abs((int)px[2] - 0) <= TOL, label);
				glDisable(GL_COLOR_MATERIAL);
				glDisable(GL_LIGHT0);
				glDisable(GL_LIGHTING);
			}
			glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
			break;
		case 12: /* litsphere (OPT-IN): lighting beside texgen with
			  * the NORMAL mattering, for the lit_texgen experiment
			  * (handoff 05 task 3).  One directional light along
			  * +z, diffuse white, no ambient, white material
			  * through colour material; the quad's normal
			  * (1,1,1)/sqrt(3) gives N.L = 0.577, so the white
			  * sphere-map texel (the sphere arm's read point)
			  * modulates to 147.  The cube arm's yellow face at
			  * N.L = 1 x 0.5 is litcube's rung 2. */
			{
				static const GLfloat ldir[4] = { 0.0f, 0.0f, 1.0f, 0.0f };
				static const GLfloat full[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
				static const GLfloat none[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
				unsigned char px[4];
				unsigned wx, wy;
				char label[200];

				glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
				glLightfv(GL_LIGHT0, GL_POSITION, ldir);
				glLightfv(GL_LIGHT0, GL_DIFFUSE, full);
				glLightfv(GL_LIGHT0, GL_AMBIENT, none);
				glLightfv(GL_LIGHT0, GL_SPECULAR, none);
				glLightModelfv(GL_LIGHT_MODEL_AMBIENT, none);
				glEnable(GL_LIGHTING);
				glEnable(GL_LIGHT0);
				glEnable(GL_COLOR_MATERIAL);
				glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_SPHERE_MAP);
				glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_SPHERE_MAP);
				glEnable(GL_TEXTURE_GEN_S);
				glEnable(GL_TEXTURE_GEN_T);
				draw_quad_n(0.57735f, 0.57735f, 0.57735f, -10.0f);
				window_of(-0.5f, -0.5f, tx, &wx, &wy);
				glReadPixels((GLint)wx, (GLint)wy, 1, 1, GL_RGBA,
					     GL_UNSIGNED_BYTE, px);
				snprintf(label, sizeof(label),
					 "lit (N.L = 0.577) + 2D sphere map, white "
					 "texel at (%u,%u): %u/%u/%u, want 147",
					 wx, wy, px[0], px[1], px[2]);
				check(abs((int)px[0] - 147) <= TOL &&
				      abs((int)px[1] - 147) <= TOL &&
				      abs((int)px[2] - 147) <= TOL, label);
				/* A light off the axis, (0, 0.6, 0.8): N.L =
				 * 0.577 x 1.4 = 0.808, 206 -- the dot product
				 * itself, not just its presence. */
				{
					static const GLfloat ld2[4] = { 0.0f, 0.6f, 0.8f, 0.0f };

					glLightfv(GL_LIGHT0, GL_POSITION, ld2);
				}
				draw_quad_n(0.57735f, 0.57735f, 0.57735f, -10.0f);
				glReadPixels((GLint)wx, (GLint)wy, 1, 1, GL_RGBA,
					     GL_UNSIGNED_BYTE, px);
				snprintf(label, sizeof(label),
					 "lit (L = (0, 0.6, 0.8), N.L = 0.808) + 2D "
					 "sphere map: %u/%u/%u, want 206",
					 px[0], px[1], px[2]);
				check(abs((int)px[0] - 206) <= TOL &&
				      abs((int)px[1] - 206) <= TOL &&
				      abs((int)px[2] - 206) <= TOL, label);
				glDisable(GL_COLOR_MATERIAL);
				glDisable(GL_LIGHT0);
				glDisable(GL_LIGHTING);
			}
			glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
			break;
		case 9:	/* nonunit: |n| = 3, NO normalize.  GL's arithmetic
			 * scales the reflection by |n|^2: n = 3*(0.2, 0, 0.98)
			 * gives rx = 3.5, column 1 (green); an engine that
			 * normalized n internally would compute rx = 0.39,
			 * column 0 (red).  Measured: GREEN, native
			 * -- the engine implements GL's raw semantics, so this
			 * arm pins it in the default run. */
			glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_REFLECTION_MAP);
			glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_REFLECTION_MAP);
			glEnable(GL_TEXTURE_GEN_S);
			glEnable(GL_TEXTURE_GEN_T);
			draw_quad_n(0.6f, 0.0f, 2.94f, -10.0f);
			expect_texel(0.0f, 0.0f, tx, 1, "centre (GL's non-unit arithmetic)");
			break;
		case 13:	/* objrot */
		case 14:	/* eyemove */
		case 15: {	/* texmatrot */
			/*
			 * The texture matrix turns about the texture's centre
			 * by `angle` with a scale (and, for texmatrot, a
			 * translation), so every texel of the grid has a
			 * different position at each angle.
			 */
			static const float angles[3] = { 0.0f, 30.0f, 75.0f };
			struct linear_ctx c;
			float mv[16], mv_inv[16];
			unsigned a;

			memset(&c, 0, sizeof(c));
			glBindTexture(GL_TEXTURE_2D, grid);
			if (arm_index == 13) {
				/* Oblique object planes; the modelview turns
				 * and moves the quad, which object-linear
				 * generation must not see. */
				static const float sp[4] = { 0.4f, 0.15f, 0.0f, 0.5f };
				static const float tp[4] = { -0.1f, 0.45f, 0.0f, 0.5f };

				memcpy(c.s_plane, sp, sizeof(sp));
				memcpy(c.t_plane, tp, sizeof(tp));
				glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_OBJECT_LINEAR);
				glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_OBJECT_LINEAR);
				glTexGenfv(GL_S, GL_OBJECT_PLANE, sp);
				glTexGenfv(GL_T, GL_OBJECT_PLANE, tp);
				glEnable(GL_TEXTURE_GEN_S);
				glEnable(GL_TEXTURE_GEN_T);
				mat_rt(25.0f, 0.3f, -0.2f, -5.0f, mv);
				mat_rt_inverse(25.0f, 0.3f, -0.2f, -5.0f, mv_inv);
			} else if (arm_index == 14) {
				/* Eye planes set under M1 = rotz(-20) then
				 * translate(0.2, 0, 0): GL stores p M1^-1.  The
				 * quad is drawn under M2, so s = (p M1^-1)(M2 o). */
				static const float sp[4] = { 0.35f, 0.1f, 0.0f, 0.5f };
				static const float tp[4] = { -0.05f, 0.4f, 0.0f, 0.5f };
				float m1_inv[16];

				mat_rt_inverse(-20.0f, 0.2f, 0.0f, 0.0f, m1_inv);
				plane_times(sp, m1_inv, c.s_plane);
				plane_times(tp, m1_inv, c.t_plane);
				glLoadIdentity();
				glTranslatef(0.2f, 0.0f, 0.0f);
				glRotatef(-20.0f, 0.0f, 0.0f, 1.0f);
				glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_EYE_LINEAR);
				glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_EYE_LINEAR);
				glTexGenfv(GL_S, GL_EYE_PLANE, sp);
				glTexGenfv(GL_T, GL_EYE_PLANE, tp);
				glEnable(GL_TEXTURE_GEN_S);
				glEnable(GL_TEXTURE_GEN_T);
				mat_rt(15.0f, -0.25f, 0.1f, -5.0f, mv);
				mat_rt_inverse(15.0f, -0.25f, 0.1f, -5.0f, mv_inv);
				c.mv = mv;
			} else {
				c.from_texcoord = 1;
				mat_rt(10.0f, 0.0f, 0.0f, -5.0f, mv);
				mat_rt_inverse(10.0f, 0.0f, 0.0f, -5.0f, mv_inv);
			}
			glLoadMatrixf(mv);
			for (a = 0; a < 3; a++) {
				const float sc = arm_index == 15 ? 0.8f : 0.9f;
				const float tt = arm_index == 15 ? 0.1f : 0.0f;
				float t1[16], r[16], t2[16], tmp[16];
				char what[64];

				/* T(0.5 + tt, 0.5) R(angle) S(sc) T(-0.5, -0.5) */
				mat_rt(0.0f, 0.5f + tt, 0.5f, 0.0f, t1);
				mat_rt(angles[a], 0.0f, 0.0f, 0.0f, r);
				r[0] *= sc; r[1] *= sc; r[4] *= sc; r[5] *= sc;
				mat_rt(0.0f, -0.5f, -0.5f, 0.0f, t2);
				mat_mul(t1, r, tmp);
				mat_mul(tmp, t2, c.tm);
				glMatrixMode(GL_TEXTURE);
				glLoadMatrixf(c.tm);
				glMatrixMode(GL_MODELVIEW);
				draw_quad_flat(arm_index == 15);
				snprintf(what, sizeof(what), "%s, texture matrix at %.0f deg",
					 names[arm_index], (double)angles[a]);
				expect_grid(what, mv, mv_inv, linear_coord, &c);
				glXSwapBuffers(dpy, win);
			}
			glMatrixMode(GL_TEXTURE);
			glLoadIdentity();
			glMatrixMode(GL_MODELVIEW);
			break;
		}
		case 16:	/* fogsphere */
			glFogi(GL_FOG_MODE, GL_LINEAR);
			glFogf(GL_FOG_START, 5.0f);
			glFogf(GL_FOG_END, 15.0f);
			{
				static const GLfloat black[4] = { 0, 0, 0, 1 };
				unsigned char px[4];
				unsigned wx, wy;
				char label[160];

				glFogfv(GL_FOG_COLOR, black);
				glEnable(GL_FOG);
				glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE,
					  GL_MODULATE);
				glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_SPHERE_MAP);
				glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_SPHERE_MAP);
				glEnable(GL_TEXTURE_GEN_S);
				glEnable(GL_TEXTURE_GEN_T);
				draw_quad_n(0.57735f, 0.57735f, 0.57735f, -10.0f);
				window_of(0.5f, 0.5f, 0.0f, &wx, &wy);
				glReadPixels((GLint)wx, (GLint)wy, 1, 1, GL_RGBA,
					     GL_UNSIGNED_BYTE, px);
				snprintf(label, sizeof(label),
					 "fogged sphere map at eye distance 10 "
					 "(f = 0.5): %u/%u/%u, want 128",
					 px[0], px[1], px[2]);
				check(abs((int)px[0] - 128) <= TOL &&
				      abs((int)px[1] - 128) <= TOL &&
				      abs((int)px[2] - 128) <= TOL, label);
				glDisable(GL_FOG);
				glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE,
					  GL_REPLACE);
			}
			break;
		case 17: {	/* fogobjrot */
			static const GLfloat black[4] = { 0, 0, 0, 1 };
			static const float sp[4] = { 0.4f, 0.15f, 0.0f, 0.5f };
			static const float tp[4] = { -0.1f, 0.45f, 0.0f, 0.5f };
			struct linear_ctx c;
			float mv[16], mv_inv[16], t1[16], r[16], t2[16], tmp[16];

			memset(&c, 0, sizeof(c));
			glBindTexture(GL_TEXTURE_2D, grid);
			memcpy(c.s_plane, sp, sizeof(sp));
			memcpy(c.t_plane, tp, sizeof(tp));
			glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_OBJECT_LINEAR);
			glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_OBJECT_LINEAR);
			glTexGenfv(GL_S, GL_OBJECT_PLANE, sp);
			glTexGenfv(GL_T, GL_OBJECT_PLANE, tp);
			glEnable(GL_TEXTURE_GEN_S);
			glEnable(GL_TEXTURE_GEN_T);
			mat_rt(25.0f, 0.3f, -0.2f, -5.0f, mv);
			mat_rt_inverse(25.0f, 0.3f, -0.2f, -5.0f, mv_inv);
			glLoadMatrixf(mv);
			mat_rt(0.0f, 0.5f, 0.5f, 0.0f, t1);
			mat_rt(30.0f, 0.0f, 0.0f, 0.0f, r);
			r[0] *= 0.9f; r[1] *= 0.9f; r[4] *= 0.9f; r[5] *= 0.9f;
			mat_rt(0.0f, -0.5f, -0.5f, 0.0f, t2);
			mat_mul(t1, r, tmp);
			mat_mul(tmp, t2, c.tm);
			glMatrixMode(GL_TEXTURE);
			glLoadMatrixf(c.tm);
			glMatrixMode(GL_MODELVIEW);
			glFogi(GL_FOG_MODE, GL_LINEAR);
			glFogf(GL_FOG_START, 0.0f);
			glFogf(GL_FOG_END, 10.0f);
			glFogfv(GL_FOG_COLOR, black);
			glEnable(GL_FOG);
			glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
			grid_scale = 0.5f;
			draw_quad_flat(0);
			expect_grid("fogobjrot, f = 0.5, texture matrix at 30 deg",
				    mv, mv_inv, linear_coord, &c);
			grid_scale = 1.0f;
			glDisable(GL_FOG);
			glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
			glMatrixMode(GL_TEXTURE);
			glLoadIdentity();
			glMatrixMode(GL_MODELVIEW);
			break;
		}
		case 18:	/* twoobj1 */
		case 19:	/* twoobj0 */
		case 20:	/* twosphere */
		case 21: {	/* twocull */
			static const GLfloat s_rev[4] = { -0.5f, 0.0f, 0.0f, 0.5f };
			static const GLfloat t_row[4] = { 0.0f, 0.0f, 0.0f, 0.25f };
			const unsigned gen = arm_index == 19 ? 0u : 1u;
			const unsigned half = 128;

			/* Smooth, so the quads stay native quads (ABI 1.90's
			 * per-attribute class, carrying the normal); the
			 * colour is constant either way. */
			glShadeModel(GL_SMOOTH);
			glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
			glActiveTexture(GL_TEXTURE1);
			glBindTexture(GL_TEXTURE_2D,
				      arm_index == 20 ? corner : shade);
			glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
			glEnable(GL_TEXTURE_2D);
			glActiveTexture(GL_TEXTURE0 + gen);
			if (arm_index == 20) {
				glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_SPHERE_MAP);
				glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_SPHERE_MAP);
			} else {
				glTexGeni(GL_S, GL_TEXTURE_GEN_MODE,
					  GL_OBJECT_LINEAR);
				glTexGeni(GL_T, GL_TEXTURE_GEN_MODE,
					  GL_OBJECT_LINEAR);
				glTexGenfv(GL_S, GL_OBJECT_PLANE,
					   gen ? s_rev : s_obj);
				glTexGenfv(GL_T, GL_OBJECT_PLANE,
					   gen ? t_row : t_obj);
			}
			glEnable(GL_TEXTURE_GEN_S);
			glEnable(GL_TEXTURE_GEN_T);
			glActiveTexture(GL_TEXTURE0);
			if (arm_index == 21) {
				/* twoobj1 under back-face culling: the CW
				 * quad first must leave nothing, then the CCW
				 * one the twoobj1 picture. */
				glCullFace(GL_BACK);
				glFrontFace(GL_CCW);
				glEnable(GL_CULL_FACE);
				draw_quad_2u_wound(0.0f, 0.0f, 1.0f, -1.0f, 0, 1);
				expect_rgb(-0.5f, -0.5f, 0, 0, 0,
					   "the CW quad culled");
				expect_rgb( 0.5f,  0.5f, 0, 0, 0,
					   "the CW quad culled");
			}
			if (arm_index == 20)
				draw_quad_2u(0.57735f, 0.57735f, 0.57735f,
					     -10.0f, 0);
			else
				draw_quad_2u(0.0f, 0.0f, 1.0f, -1.0f,
					     gen ? 0 : 1);
			glDisable(GL_CULL_FACE);
			if (arm_index == 20) {
				expect_rgb(-0.5f, -0.5f, half, 0, 0,
					   "unit 0 red x unit 1 grey");
				expect_rgb( 0.5f, -0.5f, 0, half, 0,
					   "unit 0 green x unit 1 grey");
				expect_rgb(-0.5f,  0.5f, 0, 0, half,
					   "unit 0 blue x unit 1 grey");
				expect_rgb( 0.5f,  0.5f, half, half, half,
					   "unit 0 white x unit 1 grey");
			} else {
				expect_rgb(-0.5f, -0.5f, half, 0, 0,
					   "unit 0 red x unit 1 grey");
				expect_rgb( 0.5f, -0.5f, 0, 255, 0,
					   "unit 0 green x unit 1 white");
				expect_rgb(-0.5f,  0.5f, 0, 0, half,
					   "unit 0 blue x unit 1 grey");
				expect_rgb( 0.5f,  0.5f, 255, 255, 255,
					   "unit 0 white x unit 1 white");
			}
			glActiveTexture(GL_TEXTURE0 + gen);
			glDisable(GL_TEXTURE_GEN_S);
			glDisable(GL_TEXTURE_GEN_T);
			glActiveTexture(GL_TEXTURE1);
			glDisable(GL_TEXTURE_2D);
			glActiveTexture(GL_TEXTURE0);
			glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
			glShadeModel(GL_FLAT);
			break;
		}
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
