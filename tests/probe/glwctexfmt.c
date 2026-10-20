// SPDX-License-Identifier: MIT
/*
 * glwctexfmt -- the ABI 1.92 native texel formats through real GL.
 *
 * The driver stores a texture in the narrowest of the vendor's eight native
 * texel formats that samples the same as RGBA8 (wildcat_vbuf_texel_format,
 * docs/11-textures.md section 11.4): A8, L8, LA8, I8, RGB8, RGBA4, RGB5_A1.
 * That is a claim about the SAMPLER -- tests/wc3dtex `formats` proved the
 * storage and the read-back conversion, not what a draw sees.  This probe draws
 * every class through the cases that could tell them apart from RGBA8:
 *
 *   - each GL base format under GL_REPLACE and GL_MODULATE, NEAREST, with the
 *     pixels checked against what GL defines (TOL);
 *   - LINEAR magnification, a mipmapped minification, CLAMP_TO_BORDER with a
 *     border colour, a 3D and a cube texture, a 1D one, 1x1 and 2x1 maps
 *     (rows that are not whole words), a glTexSubImage2D rectangle into a
 *     resident map, two units, and fog;
 *
 * and prints one `CASE <name> fnv=<hash>` line per case over its whole cell.
 * The gate runs it twice -- WILDCAT_TEXEL_FORMATS=0 (every texture RGBA8) and
 * the default -- and requires the two sets of lines to be identical, and the
 * driver's "native texel format" census to name every class in the default
 * arm only.  Identical hashes are the proof that a class samples exactly as
 * RGBA8 does; the GL checks are what make RGBA8 itself the right answer.
 *
 * `glwctexfmt bench` instead streams full-size glTexSubImage2D updates of a
 * 1024x1024 texture in each format, each followed by one textured draw and
 * glFinish, and prints texels per second -- the upload cost the native formats
 * are meant to cut.  Compare the two arms by hand.
 *
 * Build and run on the blade (X must be UP):
 *   gcc -O2 -Wall -Wextra -std=c99 -o glwctexfmt glwctexfmt.c -lGL -lX11 -lm
 *   /root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 DISPLAY=:1 \
 *      /root/wildcat/probe/glwctexfmt
 */
#define _POSIX_C_SOURCE 199309L
#define GL_GLEXT_PROTOTYPES
#include <GL/gl.h>
#include <GL/glext.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define TOL	2
#define CELL	64	/* pixels per case cell */
#define TEXN	8	/* texels per side of the ordinary case texture */

static int failures;
static unsigned W, H;
static int cell_index;

static void check(int ok, const char *what)
{
	if (!ok) {
		printf("  [FAIL] %s\n", what);
		failures++;
	}
}

/* The next free cell, left to right, bottom to top. */
static void next_cell(int *x, int *y)
{
	const int per_row = (int)(W / CELL) - 1;

	*x = 8 + (cell_index % per_row) * CELL;
	*y = 8 + (cell_index / per_row) * CELL;
	cell_index++;
}

static uint32_t fnv(const unsigned char *p, size_t n)
{
	uint32_t h = 2166136261u;

	while (n--) {
		h ^= *p++;
		h *= 16777619u;
	}
	return h;
}

static void report_cell(const char *name, int x, int y)
{
	static unsigned char px[CELL * CELL * 4];

	glReadPixels(x, y, CELL, CELL, GL_RGBA, GL_UNSIGNED_BYTE, px);
	printf("CASE %-24s fnv=%08x\n", name, fnv(px, sizeof(px)));
}

static void quad(int x, int y, int w, int h, float s0, float t0, float s1,
		 float t1)
{
	glBegin(GL_QUADS);
	glTexCoord2f(s0, t0); glVertex2f((float)x, (float)y);
	glTexCoord2f(s1, t0); glVertex2f((float)(x + w), (float)y);
	glTexCoord2f(s1, t1); glVertex2f((float)(x + w), (float)(y + h));
	glTexCoord2f(s0, t1); glVertex2f((float)x, (float)(y + h));
	glEnd();
}

/* GL's texture environment, for one texel already expanded to RGBA by its
 * base format, against primary colour p.  Bytes throughout. */
static unsigned mul8(unsigned a, unsigned b)
{
	return (a * b + 127u) / 255u;
}

static void env_expect(GLenum base, GLenum env, const unsigned t[4],
		       const unsigned p[4], unsigned out[4])
{
	unsigned i;

	for (i = 0; i < 4; i++) {
		const int colour = i < 3;
		const int has = base == GL_ALPHA ? !colour :
				base == GL_LUMINANCE || base == GL_RGB ? colour :
				1;

		if (!has)
			out[i] = p[i];
		else if (env == GL_REPLACE)
			out[i] = t[i];
		else
			out[i] = mul8(p[i], t[i]);
	}
}

/*
 * One NEAREST case: a TEXNxTEXN texture of `ifmt` from `texels` (`fmt`/`type`,
 * `bpt` bytes a texel), drawn over a 64x64 cell so each texel covers 8x8
 * pixels, every texel centre checked against GL and the cell hashed.
 * `expand` turns texel i into its base-format RGBA bytes.
 */
typedef void (*expand_fn)(const unsigned char *texel, unsigned out[4]);

static void ex_alpha(const unsigned char *t, unsigned o[4])
{ o[0] = o[1] = o[2] = 0; o[3] = t[0]; }
static void ex_lum(const unsigned char *t, unsigned o[4])
{ o[0] = o[1] = o[2] = t[0]; o[3] = 255; }
static void ex_la(const unsigned char *t, unsigned o[4])
{ o[0] = o[1] = o[2] = t[0]; o[3] = t[1]; }
static void ex_int(const unsigned char *t, unsigned o[4])
{ o[0] = o[1] = o[2] = o[3] = t[0]; }
static void ex_rgb(const unsigned char *t, unsigned o[4])
{ o[0] = t[0]; o[1] = t[1]; o[2] = t[2]; o[3] = 255; }
static void ex_rgba(const unsigned char *t, unsigned o[4])
{ o[0] = t[0]; o[1] = t[1]; o[2] = t[2]; o[3] = t[3]; }
/* GL_UNSIGNED_SHORT_4_4_4_4: R in the top nibble.  Host order. */
static void ex_4444(const unsigned char *t, unsigned o[4])
{
	uint16_t v;

	memcpy(&v, t, 2);
	o[0] = ((v >> 12) & 15u) * 17u;
	o[1] = ((v >> 8) & 15u) * 17u;
	o[2] = ((v >> 4) & 15u) * 17u;
	o[3] = (v & 15u) * 17u;
}
/* GL_UNSIGNED_SHORT_5_5_5_1: R in the top five bits, A the lowest. */
static unsigned x5(unsigned x)
{
	return (x << 3) | (x >> 2);
}
static void ex_5551(const unsigned char *t, unsigned o[4])
{
	uint16_t v;

	memcpy(&v, t, 2);
	o[0] = x5((v >> 11) & 31u);
	o[1] = x5((v >> 6) & 31u);
	o[2] = x5((v >> 1) & 31u);
	o[3] = (v & 1u) ? 255u : 0u;
}

static void fill_texels(unsigned char *p, unsigned n, unsigned seed)
{
	unsigned i;

	for (i = 0; i < n; i++)
		p[i] = (unsigned char)(i * 37u + seed * 101u + (i >> 3) * 59u);
}

static GLuint make_tex2d(GLenum ifmt, int w, int h, GLenum fmt, GLenum type,
			 const void *texels, GLenum filter, GLenum wrap)
{
	GLuint tex;

	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, (GLint)filter);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, (GLint)filter);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, (GLint)wrap);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, (GLint)wrap);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	glTexImage2D(GL_TEXTURE_2D, 0, (GLint)ifmt, w, h, 0, fmt, type, texels);
	return tex;
}

static void nearest_case(const char *name, GLenum ifmt, GLenum base,
			 GLenum fmt, GLenum type, unsigned bpt,
			 expand_fn expand, GLenum env, int tw, int th)
{
	static const unsigned p[4] = { 255, 153, 102, 204 };
	unsigned char texels[TEXN * TEXN * 4];
	char label[200];
	GLuint tex;
	int x, y, i, j;

	next_cell(&x, &y);
	fill_texels(texels, (unsigned)(tw * th) * bpt, (unsigned)ifmt);
	tex = make_tex2d(ifmt, tw, th, fmt, type, texels, GL_NEAREST,
			 GL_REPEAT);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, (GLint)env);
	glEnable(GL_TEXTURE_2D);
	glColor4ub((GLubyte)p[0], (GLubyte)p[1], (GLubyte)p[2],
		   (GLubyte)p[3]);
	quad(x, y, CELL, CELL, 0.0f, 0.0f, 1.0f, 1.0f);
	glDisable(GL_TEXTURE_2D);
	glFinish();
	for (j = 0; j < th; j++) {
		for (i = 0; i < tw; i++) {
			const int px = x + (i * CELL + CELL / 2) / tw;
			const int py = y + (j * CELL + CELL / 2) / th;
			unsigned t[4], want[4];
			unsigned char got[4];

			expand(texels + (size_t)(j * tw + i) * bpt, t);
			env_expect(base, env, t, p, want);
			glReadPixels(px, py, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE,
				     got);
			snprintf(label, sizeof(label),
				 "%s texel (%d,%d): %u/%u/%u/%u, GL says %u/%u/%u/%u",
				 name, i, j, got[0], got[1], got[2], got[3],
				 want[0], want[1], want[2], want[3]);
			check(abs((int)got[0] - (int)want[0]) <= TOL &&
			      abs((int)got[1] - (int)want[1]) <= TOL &&
			      abs((int)got[2] - (int)want[2]) <= TOL &&
			      abs((int)got[3] - (int)want[3]) <= TOL, label);
		}
	}
	report_cell(name, x, y);
	glDeleteTextures(1, &tex);
}

/* A case judged only by the hash, against the RGBA8 arm. */
static void hashed_case(const char *name, GLenum ifmt, GLenum fmt,
			GLenum type, unsigned bpt, GLenum filter, GLenum wrap,
			float s0, float s1)
{
	unsigned char texels[TEXN * TEXN * 4];
	GLuint tex;
	int x, y;

	next_cell(&x, &y);
	fill_texels(texels, TEXN * TEXN * bpt, (unsigned)ifmt + 7u);
	tex = make_tex2d(ifmt, TEXN, TEXN, fmt, type, texels, filter, wrap);
	if (wrap == GL_CLAMP_TO_BORDER) {
		static const GLfloat border[4] = { 0.2f, 0.5f, 0.8f, 0.4f };

		glTexParameterfv(GL_TEXTURE_2D, GL_TEXTURE_BORDER_COLOR,
				 border);
	}
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
	glEnable(GL_TEXTURE_2D);
	glColor4ub(255, 255, 255, 255);
	quad(x, y, CELL, CELL, s0, s0, s1, s1);
	glDisable(GL_TEXTURE_2D);
	glFinish();
	report_cell(name, x, y);
	glDeleteTextures(1, &tex);
}

static void mipmap_case(const char *name, GLenum ifmt, GLenum fmt,
			unsigned bpt)
{
	unsigned char texels[64 * 64 * 4];
	GLuint tex;
	int x, y, level, size;

	next_cell(&x, &y);
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
			GL_LINEAR_MIPMAP_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	/* Every level its own pattern, so a level fetched from the wrong place
	 * or the wrong class changes the picture. */
	for (level = 0, size = 64; size >= 1; level++, size /= 2) {
		fill_texels(texels, (unsigned)(size * size) * bpt,
			    (unsigned)level * 3u + 1u);
		glTexImage2D(GL_TEXTURE_2D, level, (GLint)ifmt, size, size, 0,
			     fmt, GL_UNSIGNED_BYTE, texels);
	}
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
	glEnable(GL_TEXTURE_2D);
	glColor4ub(255, 255, 255, 255);
	/* 64x64 texels over a 16-pixel quad: minified, two levels a pixel. */
	quad(x, y, 16, 16, 0.0f, 0.0f, 1.0f, 1.0f);
	quad(x + 24, y, 24, 24, 0.0f, 0.0f, 3.0f, 3.0f);
	glDisable(GL_TEXTURE_2D);
	glFinish();
	report_cell(name, x, y);
	glDeleteTextures(1, &tex);
}

static void subimage_case(void)
{
	unsigned char texels[TEXN * TEXN], patch[3 * 2];
	unsigned t[4], want[4];
	unsigned char got[4];
	static const unsigned p[4] = { 255, 255, 255, 255 };
	char label[160];
	GLuint tex;
	int x, y, i, j;

	next_cell(&x, &y);
	fill_texels(texels, sizeof(texels), 5);
	tex = make_tex2d(GL_LUMINANCE8, TEXN, TEXN, GL_LUMINANCE,
			 GL_UNSIGNED_BYTE, texels, GL_NEAREST, GL_REPEAT);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
	glEnable(GL_TEXTURE_2D);
	glColor4ub(255, 255, 255, 255);
	/* Resident first, then a 3x2 rectangle at an odd offset: three bytes a
	 * row, so neither the rows nor the rectangle are whole words. */
	quad(x, y, CELL, CELL, 0.0f, 0.0f, 1.0f, 1.0f);
	glFinish();
	for (i = 0; i < 6; i++)
		patch[i] = (unsigned char)(0xf0 - i * 17);
	glTexSubImage2D(GL_TEXTURE_2D, 0, 3, 5, 3, 2, GL_LUMINANCE,
			GL_UNSIGNED_BYTE, patch);
	for (j = 0; j < 2; j++)
		for (i = 0; i < 3; i++)
			texels[(5 + j) * TEXN + 3 + i] = patch[j * 3 + i];
	quad(x, y, CELL, CELL, 0.0f, 0.0f, 1.0f, 1.0f);
	glDisable(GL_TEXTURE_2D);
	glFinish();
	for (j = 0; j < TEXN; j++) {
		for (i = 0; i < TEXN; i++) {
			ex_lum(&texels[j * TEXN + i], t);
			env_expect(GL_LUMINANCE, GL_REPLACE, t, p, want);
			glReadPixels(x + i * 8 + 4, y + j * 8 + 4, 1, 1, GL_RGBA,
				     GL_UNSIGNED_BYTE, got);
			snprintf(label, sizeof(label),
				 "subimage L8 texel (%d,%d): %u, GL says %u",
				 i, j, got[0], want[0]);
			check(abs((int)got[0] - (int)want[0]) <= TOL, label);
		}
	}
	report_cell("subimage-l8", x, y);
	glDeleteTextures(1, &tex);
}

static void tex3d_case(void)
{
	unsigned char texels[8 * 8 * 8];
	GLuint tex;
	int x, y;

	next_cell(&x, &y);
	fill_texels(texels, sizeof(texels), 9);
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_3D, tex);
	glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	glTexImage3D(GL_TEXTURE_3D, 0, GL_LUMINANCE8, 8, 8, 8, 0, GL_LUMINANCE,
		     GL_UNSIGNED_BYTE, texels);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
	glEnable(GL_TEXTURE_3D);
	glColor4ub(255, 255, 255, 255);
	glBegin(GL_QUADS);
	glTexCoord3f(0, 0, 0.1f); glVertex2f((float)x, (float)y);
	glTexCoord3f(1, 0, 0.4f); glVertex2f((float)(x + CELL), (float)y);
	glTexCoord3f(1, 1, 0.9f);
	glVertex2f((float)(x + CELL), (float)(y + CELL));
	glTexCoord3f(0, 1, 0.6f); glVertex2f((float)x, (float)(y + CELL));
	glEnd();
	glDisable(GL_TEXTURE_3D);
	glFinish();
	report_cell("3d-l8", x, y);
	glDeleteTextures(1, &tex);
}

static void cube_case(void)
{
	unsigned char texels[8 * 8 * 2];
	GLuint tex;
	int x, y, f;

	next_cell(&x, &y);
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_CUBE_MAP, tex);
	glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	for (f = 0; f < 6; f++) {
		fill_texels(texels, sizeof(texels), (unsigned)f * 11u + 2u);
		glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + (GLenum)f, 0,
			     GL_LUMINANCE8_ALPHA8, 8, 8, 0, GL_LUMINANCE_ALPHA,
			     GL_UNSIGNED_BYTE, texels);
	}
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
	glEnable(GL_TEXTURE_CUBE_MAP);
	glColor4ub(255, 255, 255, 255);
	/* Directions through four faces across the cell. */
	glBegin(GL_QUADS);
	glTexCoord3f(1.0f, -0.6f, -0.7f); glVertex2f((float)x, (float)y);
	glTexCoord3f(-0.7f, 1.0f, -0.5f);
	glVertex2f((float)(x + CELL), (float)y);
	glTexCoord3f(-0.4f, -0.3f, 1.0f);
	glVertex2f((float)(x + CELL), (float)(y + CELL));
	glTexCoord3f(0.3f, 0.2f, -1.0f); glVertex2f((float)x, (float)(y + CELL));
	glEnd();
	glDisable(GL_TEXTURE_CUBE_MAP);
	glFinish();
	report_cell("cube-la8", x, y);
	glDeleteTextures(1, &tex);
}

static void tex1d_case(void)
{
	unsigned char texels[16];
	GLuint tex;
	int x, y;

	next_cell(&x, &y);
	fill_texels(texels, sizeof(texels), 13);
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_1D, tex);
	glTexParameteri(GL_TEXTURE_1D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_1D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	glTexImage1D(GL_TEXTURE_1D, 0, GL_INTENSITY8, 16, 0, GL_LUMINANCE,
		     GL_UNSIGNED_BYTE, texels);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
	glEnable(GL_TEXTURE_1D);
	quad(x, y, CELL, CELL, 0.0f, 0.0f, 1.0f, 1.0f);
	glDisable(GL_TEXTURE_1D);
	glFinish();
	report_cell("1d-i8", x, y);
	glDeleteTextures(1, &tex);
}

static void two_unit_case(void)
{
	unsigned char lum[TEXN * TEXN], rgb[TEXN * TEXN * 3];
	GLuint tex[2];
	int x, y;

	next_cell(&x, &y);
	fill_texels(lum, sizeof(lum), 17);
	fill_texels(rgb, sizeof(rgb), 19);
	glActiveTexture(GL_TEXTURE0);
	tex[0] = make_tex2d(GL_LUMINANCE8, TEXN, TEXN, GL_LUMINANCE,
			    GL_UNSIGNED_BYTE, lum, GL_NEAREST, GL_REPEAT);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
	glEnable(GL_TEXTURE_2D);
	glActiveTexture(GL_TEXTURE1);
	tex[1] = make_tex2d(GL_RGB8, TEXN, TEXN, GL_RGB, GL_UNSIGNED_BYTE, rgb,
			    GL_NEAREST, GL_REPEAT);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
	glEnable(GL_TEXTURE_2D);
	/* Per-vertex colours: a constant glColor folds into the program, and the
	 * two-unit MODULATE reader takes only a colour input. */
	glBegin(GL_TRIANGLES);
	glColor4ub(255, 255, 255, 255);
	glMultiTexCoord2f(GL_TEXTURE0, 0, 0);
	glMultiTexCoord2f(GL_TEXTURE1, 0, 0);
	glVertex2f((float)x, (float)y);
	glColor4ub(250, 240, 230, 255);
	glMultiTexCoord2f(GL_TEXTURE0, 1, 0);
	glMultiTexCoord2f(GL_TEXTURE1, 2, 0);
	glVertex2f((float)(x + CELL), (float)y);
	glColor4ub(255, 255, 255, 255);
	glMultiTexCoord2f(GL_TEXTURE0, 1, 1);
	glMultiTexCoord2f(GL_TEXTURE1, 2, 2);
	glVertex2f((float)(x + CELL), (float)(y + CELL));
	glMultiTexCoord2f(GL_TEXTURE0, 0, 0);
	glMultiTexCoord2f(GL_TEXTURE1, 0, 0);
	glVertex2f((float)x, (float)y);
	glMultiTexCoord2f(GL_TEXTURE0, 1, 1);
	glMultiTexCoord2f(GL_TEXTURE1, 2, 2);
	glVertex2f((float)(x + CELL), (float)(y + CELL));
	glColor4ub(240, 250, 255, 255);
	glMultiTexCoord2f(GL_TEXTURE0, 0, 1);
	glMultiTexCoord2f(GL_TEXTURE1, 0, 2);
	glVertex2f((float)x, (float)(y + CELL));
	glEnd();
	glDisable(GL_TEXTURE_2D);
	glActiveTexture(GL_TEXTURE0);
	glDisable(GL_TEXTURE_2D);
	glFinish();
	report_cell("two-unit-l8-rgb8", x, y);
	glDeleteTextures(2, tex);
}

static void fog_case(void)
{
	unsigned char texels[TEXN * TEXN * 2];
	static const GLfloat fog_colour[4] = { 0.1f, 0.6f, 0.3f, 1.0f };
	GLuint tex;
	int x, y;

	next_cell(&x, &y);
	fill_texels(texels, sizeof(texels), 23);
	tex = make_tex2d(GL_LUMINANCE8_ALPHA8, TEXN, TEXN, GL_LUMINANCE_ALPHA,
			 GL_UNSIGNED_BYTE, texels, GL_NEAREST, GL_REPEAT);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
	glFogi(GL_FOG_MODE, GL_LINEAR);
	glFogf(GL_FOG_START, 0.0f);
	glFogf(GL_FOG_END, 2.0f);
	glFogfv(GL_FOG_COLOR, fog_colour);
	glEnable(GL_FOG);
	glEnable(GL_TEXTURE_2D);
	glColor4ub(255, 255, 255, 255);
	glBegin(GL_QUADS);
	glTexCoord2f(0, 0); glVertex3f((float)x, (float)y, -0.2f);
	glTexCoord2f(1, 0); glVertex3f((float)(x + CELL), (float)y, -0.6f);
	glTexCoord2f(1, 1);
	glVertex3f((float)(x + CELL), (float)(y + CELL), -1.0f);
	glTexCoord2f(0, 1); glVertex3f((float)x, (float)(y + CELL), -0.8f);
	glEnd();
	glDisable(GL_TEXTURE_2D);
	glDisable(GL_FOG);
	glFinish();
	report_cell("fog-la8", x, y);
	glDeleteTextures(1, &tex);
}

static double now_s(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void bench(void)
{
	static const struct {
		const char *name;
		GLenum ifmt, fmt, type;
		unsigned bpt;
	} f[] = {
		{ "RGBA8", GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 4 },
		{ "RGB8", GL_RGB8, GL_RGB, GL_UNSIGNED_BYTE, 3 },
		{ "LA8", GL_LUMINANCE8_ALPHA8, GL_LUMINANCE_ALPHA,
		  GL_UNSIGNED_BYTE, 2 },
		{ "L8", GL_LUMINANCE8, GL_LUMINANCE, GL_UNSIGNED_BYTE, 1 },
		{ "A8", GL_ALPHA8, GL_ALPHA, GL_UNSIGNED_BYTE, 1 },
		{ "I8", GL_INTENSITY8, GL_LUMINANCE, GL_UNSIGNED_BYTE, 1 },
		{ "RGBA4", GL_RGBA4, GL_RGBA, GL_UNSIGNED_SHORT_4_4_4_4, 2 },
		{ "RGB5_A1", GL_RGB5_A1, GL_RGBA, GL_UNSIGNED_SHORT_5_5_5_1, 2 },
	};
	const int side = 1024, reps = 24;
	unsigned char *texels = malloc((size_t)side * side * 4);
	unsigned i;

	if (!texels)
		return;
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
	for (i = 0; i < sizeof(f) / sizeof(f[0]); i++) {
		double t0, t1;
		GLuint tex;
		int r;

		fill_texels(texels, (unsigned)(side * side) * f[i].bpt, i);
		tex = make_tex2d(f[i].ifmt, side, side, f[i].fmt, f[i].type,
				 texels, GL_NEAREST, GL_REPEAT);
		glEnable(GL_TEXTURE_2D);
		quad(8, 8, 64, 64, 0.0f, 0.0f, 1.0f, 1.0f);
		glFinish();
		t0 = now_s();
		for (r = 0; r < reps; r++) {
			texels[0] = (unsigned char)r;
			glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, side, side,
					f[i].fmt, f[i].type, texels);
			quad(8, 8, 64, 64, 0.0f, 0.0f, 1.0f, 1.0f);
			glFinish();
		}
		t1 = now_s();
		glDisable(GL_TEXTURE_2D);
		printf("BENCH %-8s %4dx%-4d x%d: %6.1f ms/update, %6.1f Mtexel/s, %6.1f MB/s of %s texels\n",
		       f[i].name, side, side, reps, (t1 - t0) * 1e3 / reps,
		       (double)side * side * reps / (t1 - t0) / 1e6,
		       (double)side * side * f[i].bpt * reps / (t1 - t0) / 1e6,
		       f[i].name);
		glDeleteTextures(1, &tex);
	}
	free(texels);
}

int main(int argc, char **argv)
{
	static int attribs[] = {
		GLX_RGBA, GLX_DOUBLEBUFFER, GLX_ALPHA_SIZE, 8,
		GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8, None
	};
	static const struct {
		const char *name;
		GLenum ifmt, base, fmt, type;
		unsigned bpt;
		expand_fn expand;
	} plain[] = {
		{ "a8", GL_ALPHA8, GL_ALPHA, GL_ALPHA, GL_UNSIGNED_BYTE, 1,
		  ex_alpha },
		{ "l8", GL_LUMINANCE8, GL_LUMINANCE, GL_LUMINANCE,
		  GL_UNSIGNED_BYTE, 1, ex_lum },
		{ "la8", GL_LUMINANCE8_ALPHA8, GL_LUMINANCE_ALPHA,
		  GL_LUMINANCE_ALPHA, GL_UNSIGNED_BYTE, 2, ex_la },
		{ "i8", GL_INTENSITY8, GL_INTENSITY, GL_LUMINANCE,
		  GL_UNSIGNED_BYTE, 1, ex_int },
		{ "rgb8", GL_RGB8, GL_RGB, GL_RGB, GL_UNSIGNED_BYTE, 3, ex_rgb },
		{ "rgba8", GL_RGBA8, GL_RGBA, GL_RGBA, GL_UNSIGNED_BYTE, 4,
		  ex_rgba },
		{ "rgba4", GL_RGBA4, GL_RGBA, GL_RGBA,
		  GL_UNSIGNED_SHORT_4_4_4_4, 2, ex_4444 },
		{ "rgb5a1", GL_RGB5_A1, GL_RGBA, GL_RGBA,
		  GL_UNSIGNED_SHORT_5_5_5_1, 2, ex_5551 },
	};
	Display *dpy;
	XVisualInfo *vi;
	GLXContext ctx;
	XSetWindowAttributes swa;
	Window win;
	const char *renderer;
	GLint alpha_bits = 0;
	char name[64];
	unsigned i;

	dpy = XOpenDisplay(NULL);
	if (!dpy) {
		fprintf(stderr, "glwctexfmt: cannot open DISPLAY (X must be up)\n");
		return 1;
	}
	W = (unsigned)DisplayWidth(dpy, DefaultScreen(dpy));
	H = (unsigned)DisplayHeight(dpy, DefaultScreen(dpy));
	vi = glXChooseVisual(dpy, DefaultScreen(dpy), attribs);
	if (!vi) {
		fprintf(stderr, "glwctexfmt: no double-buffered RGBA8+A8 visual\n");
		return 1;
	}
	ctx = glXCreateContext(dpy, vi, NULL, True);
	memset(&swa, 0, sizeof(swa));
	swa.colormap = XCreateColormap(dpy, RootWindow(dpy, vi->screen),
				       vi->visual, AllocNone);
	win = XCreateWindow(dpy, RootWindow(dpy, vi->screen), 0, 0, W, H, 0,
			    vi->depth, InputOutput, vi->visual, CWColormap,
			    &swa);
	XStoreName(dpy, win, "glwctexfmt");
	XMapWindow(dpy, win);
	XSync(dpy, False);
	if (!ctx || !glXMakeCurrent(dpy, win, ctx)) {
		fprintf(stderr, "glwctexfmt: context/make-current failed\n");
		return 1;
	}
	renderer = (const char *)glGetString(GL_RENDERER);
	glGetIntegerv(GL_ALPHA_BITS, &alpha_bits);
	printf("GL_RENDERER: %s\nwindow     : %ux%u, %d alpha bits\n",
	       renderer ? renderer : "(null)", W, H, alpha_bits);
	if (!renderer || !strstr(renderer, "native draw submission") ||
	    alpha_bits != 8) {
		printf("== FAIL: cannot measure (native path, alpha visual) ==\n");
		return 1;
	}

	glViewport(0, 0, (GLsizei)W, (GLsizei)H);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrtho(0.0, (double)W, 0.0, (double)H, 0.0, 2.0);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_BLEND);
	glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);

	if (argc > 1 && !strcmp(argv[1], "bench")) {
		bench();
		glXMakeCurrent(dpy, None, NULL);
		glXDestroyContext(dpy, ctx);
		XDestroyWindow(dpy, win);
		XFree(vi);
		XCloseDisplay(dpy);
		return 0;
	}
	for (i = 0; i < sizeof(plain) / sizeof(plain[0]); i++) {
		snprintf(name, sizeof(name), "%s-replace", plain[i].name);
		nearest_case(name, plain[i].ifmt, plain[i].base, plain[i].fmt,
			     plain[i].type, plain[i].bpt, plain[i].expand,
			     GL_REPLACE, TEXN, TEXN);
		snprintf(name, sizeof(name), "%s-modulate", plain[i].name);
		nearest_case(name, plain[i].ifmt, plain[i].base, plain[i].fmt,
			     plain[i].type, plain[i].bpt, plain[i].expand,
			     GL_MODULATE, TEXN, TEXN);
		snprintf(name, sizeof(name), "%s-linear", plain[i].name);
		hashed_case(name, plain[i].ifmt, plain[i].fmt, plain[i].type,
			    plain[i].bpt, GL_LINEAR, GL_REPEAT, 0.0f, 1.0f);
		snprintf(name, sizeof(name), "%s-border", plain[i].name);
		hashed_case(name, plain[i].ifmt, plain[i].fmt, plain[i].type,
			    plain[i].bpt, GL_NEAREST, GL_CLAMP_TO_BORDER,
			    -0.5f, 1.5f);
	}
	/* Rows narrower than a word: 1x1, 2x1, 1x2, at one and two bytes. */
	nearest_case("l8-1x1", GL_LUMINANCE8, GL_LUMINANCE, GL_LUMINANCE,
		     GL_UNSIGNED_BYTE, 1, ex_lum, GL_REPLACE, 1, 1);
	nearest_case("l8-2x1", GL_LUMINANCE8, GL_LUMINANCE, GL_LUMINANCE,
		     GL_UNSIGNED_BYTE, 1, ex_lum, GL_REPLACE, 2, 1);
	nearest_case("la8-1x2", GL_LUMINANCE8_ALPHA8, GL_LUMINANCE_ALPHA,
		     GL_LUMINANCE_ALPHA, GL_UNSIGNED_BYTE, 2, ex_la, GL_REPLACE,
		     1, 2);
	nearest_case("rgb8-2x2", GL_RGB8, GL_RGB, GL_RGB, GL_UNSIGNED_BYTE, 3,
		     ex_rgb, GL_REPLACE, 2, 2);
	mipmap_case("mip-l8", GL_LUMINANCE8, GL_LUMINANCE, 1);
	mipmap_case("mip-la8", GL_LUMINANCE8_ALPHA8, GL_LUMINANCE_ALPHA, 2);
	mipmap_case("mip-rgb8", GL_RGB8, GL_RGB, 3);
	subimage_case();
	tex3d_case();
	cube_case();
	tex1d_case();
	two_unit_case();
	fog_case();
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
