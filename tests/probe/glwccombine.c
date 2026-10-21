// SPDX-License-Identifier: MIT
/*
 * glwccombine -- GL_COMBINE and GL_DOT3 (ARB_texture_env_combine, _dot3) on
 * the engine, ABI 1.93.
 *
 * The driver reads a one-sampler fixed-function program by what it computes
 * (wildcat_vbuf_texenv_combine_program) and sends the vendor's GL_COMBINE
 * stage words (__C3ValidateTexturing@001037d6, envMode 0x8570;
 * docs/11-textures.md section 11.10.7).  This probe drives every combiner
 * function through the states that pick different words:
 *
 *   - RGB: REPLACE, MODULATE, ADD, ADD_SIGNED, INTERPOLATE, SUBTRACT, DOT3_RGB,
 *     DOT3_RGBA, each at RGB_SCALE 1, 2 and 4, each argument swept over the
 *     four operands and the four sources (TEXTURE, PRIMARY_COLOR, CONSTANT,
 *     PREVIOUS);
 *   - alpha: REPLACE .. SUBTRACT the same way, under an RGB REPLACE(TEXTURE);
 *
 * one 4x4 cell each, the centre checked against GL 1.3 table 3.20 (TOL), and
 * all of it twice: glColor outside glBegin (st folds it into a constant) and
 * per vertex (a varying).  The texel, primary and constant colours are
 * unrelated, so a wrong source or operand cannot land on the right value.
 *
 * The two-unit section (ABI 1.93, read the same way) puts each fixed
 * environment over every base format on unit 0, each fixed environment on
 * unit 1, and GL_COMBINE states on unit 1 -- Quake II's overbright lightmap
 * (REPLACE, then MODULATE x 2 / x 4) and a detail texture's ADD_SIGNED among
 * them -- and checks the two-stage result.
 *
 * Last, a glTexCoord set outside glBegin over a texture with a different texel
 * in each quadrant: st folds the coordinate into a constant, the program has
 * no texcoord varying, and the engine is sent s = t = 0 -- right for a folded
 * (0, 0), which stays on the engine, and wrong for any other, which must
 * divert (wildcat_vbuf_texenv_coord_ok).
 *
 * DOT3 under RGB_SCALE 2 or 4 is not a state the vendor's arm can write -- it
 * sends the same word whatever the scale -- so those cells must still be right,
 * on the CPU.  The gate checks the driver's census: programs read as GL_COMBINE
 * by default, none with WILDCAT_TEXENV_COMBINE=0.
 *
 * Build and run on the blade (X must be UP):
 *   gcc -O2 -Wall -Wextra -std=c99 -o glwccombine glwccombine.c -lGL -lX11 -lm
 *   /root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 DISPLAY=:1 \
 *      /root/wildcat/probe/glwccombine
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

#ifndef GL_COMBINE
#define GL_COMBINE		0x8570
#define GL_COMBINE_RGB		0x8571
#define GL_COMBINE_ALPHA	0x8572
#define GL_RGB_SCALE		0x8573
#define GL_ADD_SIGNED		0x8574
#define GL_INTERPOLATE		0x8575
#define GL_CONSTANT		0x8576
#define GL_PRIMARY_COLOR	0x8577
#define GL_PREVIOUS		0x8578
#define GL_SOURCE0_RGB		0x8580
#define GL_SOURCE0_ALPHA	0x8588
#define GL_OPERAND0_RGB		0x8590
#define GL_OPERAND0_ALPHA	0x8598
#endif
#ifndef GL_SUBTRACT
#define GL_SUBTRACT		0x84e7
#endif
#ifndef GL_DOT3_RGB
#define GL_DOT3_RGB		0x86ae
#define GL_DOT3_RGBA		0x86af
#endif
#ifndef GL_ALPHA_SCALE
#define GL_ALPHA_SCALE		0x0d1c
#endif

#define TOL	3
#define CELL	6

static const float Cs[4] = { 0.80f, 0.35f, 0.60f, 0.70f };	/* texel */
static const float Cf[4] = { 0.30f, 0.70f, 0.45f, 0.55f };	/* primary */
static const float Cc[4] = { 0.60f, 0.25f, 0.90f, 0.40f };	/* constant */

static int failures;

struct arg {
	GLenum source, operand;
};

struct combine_case {
	GLenum rgb_func, alpha_func;
	struct arg rgb[3], alpha[3];
	float rgb_scale, alpha_scale;
	char name[200];
};

static const GLenum sources[4] = {
	GL_TEXTURE, GL_PRIMARY_COLOR, GL_CONSTANT, GL_PREVIOUS,
};
static const GLenum rgb_operands[4] = {
	GL_SRC_COLOR, GL_ONE_MINUS_SRC_COLOR, GL_SRC_ALPHA,
	GL_ONE_MINUS_SRC_ALPHA,
};
static const GLenum alpha_operands[2] = {
	GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA,
};

static const char *gl_name(GLenum e)
{
	switch (e) {
	case GL_REPLACE: return "REPLACE";
	case GL_MODULATE: return "MODULATE";
	case GL_ADD: return "ADD";
	case GL_ADD_SIGNED: return "ADD_SIGNED";
	case GL_INTERPOLATE: return "INTERPOLATE";
	case GL_SUBTRACT: return "SUBTRACT";
	case GL_DOT3_RGB: return "DOT3_RGB";
	case GL_DOT3_RGBA: return "DOT3_RGBA";
	case GL_TEXTURE: return "T";
	case GL_PRIMARY_COLOR: return "P";
	case GL_CONSTANT: return "K";
	case GL_PREVIOUS: return "V";
	case GL_SRC_COLOR: return "c";
	case GL_ONE_MINUS_SRC_COLOR: return "1-c";
	case GL_SRC_ALPHA: return "a";
	case GL_ONE_MINUS_SRC_ALPHA: return "1-a";
	default: return "?";
	}
}

static unsigned nargs(GLenum func)
{
	return func == GL_REPLACE ? 1u : func == GL_INTERPOLATE ? 3u : 2u;
}

/* GL 1.3 table 3.19's sources for the stage being evaluated.  On unit 0
 * PREVIOUS is the primary colour; the two-unit section points them at unit 1's
 * texel, its constant and unit 0's result. */
static const float *src_texture = Cs, *src_constant = Cc;
static const float *src_primary = Cf, *src_previous = Cf;

static const float *source_value(GLenum source)
{
	return source == GL_TEXTURE ? src_texture :
	       source == GL_CONSTANT ? src_constant :
	       source == GL_PRIMARY_COLOR ? src_primary : src_previous;
}

static float arg_value(const struct arg *a, unsigned c)
{
	const float *s = source_value(a->source);

	switch (a->operand) {
	case GL_SRC_COLOR: return s[c];
	case GL_ONE_MINUS_SRC_COLOR: return 1.0f - s[c];
	case GL_SRC_ALPHA: return s[3];
	default: return 1.0f - s[3];
	}
}

static float clamp01(float x)
{
	return x < 0.0f ? 0.0f : x > 1.0f ? 1.0f : x;
}

/* GL 1.3 table 3.20, for channel c of a function over `args`. */
static float combine(GLenum func, const struct arg *args, unsigned c)
{
	switch (func) {
	case GL_REPLACE:
		return arg_value(&args[0], c);
	case GL_MODULATE:
		return arg_value(&args[0], c) * arg_value(&args[1], c);
	case GL_ADD:
		return arg_value(&args[0], c) + arg_value(&args[1], c);
	case GL_ADD_SIGNED:
		return arg_value(&args[0], c) + arg_value(&args[1], c) - 0.5f;
	case GL_INTERPOLATE:
		return arg_value(&args[0], c) * arg_value(&args[2], c) +
		       arg_value(&args[1], c) * (1.0f - arg_value(&args[2], c));
	case GL_SUBTRACT:
		return arg_value(&args[0], c) - arg_value(&args[1], c);
	default: {		/* DOT3 */
		float d = 0.0f;
		unsigned i;

		for (i = 0; i < 3; i++)
			d += (arg_value(&args[0], i) - 0.5f) *
			     (arg_value(&args[1], i) - 0.5f);
		return 4.0f * d;
	}
	}
}

static void expected(const struct combine_case *cc, float out[4])
{
	unsigned c;

	for (c = 0; c < 3; c++)
		out[c] = clamp01(combine(cc->rgb_func, cc->rgb, c) *
				 cc->rgb_scale);
	if (cc->rgb_func == GL_DOT3_RGBA)
		out[3] = out[0];	/* the alpha combine is not consulted */
	else
		out[3] = clamp01(combine(cc->alpha_func, cc->alpha, 3) *
				 cc->alpha_scale);
}

static unsigned char q(float f)
{
	return (unsigned char)(clamp01(f) * 255.0f + 0.5f);
}

static void set_case(const struct combine_case *cc)
{
	unsigned i;

	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_COMBINE);
	glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, (GLint)cc->rgb_func);
	glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_ALPHA, (GLint)cc->alpha_func);
	for (i = 0; i < 3; i++) {
		glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE0_RGB + i,
			  (GLint)cc->rgb[i].source);
		glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND0_RGB + i,
			  (GLint)cc->rgb[i].operand);
		glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE0_ALPHA + i,
			  (GLint)cc->alpha[i].source);
		glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND0_ALPHA + i,
			  (GLint)cc->alpha[i].operand);
	}
	glTexEnvf(GL_TEXTURE_ENV, GL_RGB_SCALE, cc->rgb_scale);
	glTexEnvf(GL_TEXTURE_ENV, GL_ALPHA_SCALE, cc->alpha_scale);
}

static void defaults(struct combine_case *cc)
{
	static const struct arg rgb[3] = {
		{ GL_TEXTURE, GL_SRC_COLOR }, { GL_PRIMARY_COLOR, GL_SRC_COLOR },
		{ GL_CONSTANT, GL_SRC_ALPHA },
	};
	static const struct arg alpha[3] = {
		{ GL_TEXTURE, GL_SRC_ALPHA }, { GL_PRIMARY_COLOR, GL_SRC_ALPHA },
		{ GL_CONSTANT, GL_SRC_ALPHA },
	};

	memset(cc, 0, sizeof(*cc));
	cc->rgb_func = GL_REPLACE;
	cc->alpha_func = GL_REPLACE;
	memcpy(cc->rgb, rgb, sizeof(rgb));
	memcpy(cc->alpha, alpha, sizeof(alpha));
	cc->rgb_scale = cc->alpha_scale = 1.0f;
}

static void name_case(struct combine_case *cc)
{
	char a[3][16], b[3][16];
	unsigned i;

	for (i = 0; i < 3; i++) {
		snprintf(a[i], sizeof(a[i]), "%s.%s", gl_name(cc->rgb[i].source),
			 gl_name(cc->rgb[i].operand));
		snprintf(b[i], sizeof(b[i]), "%s.%s",
			 gl_name(cc->alpha[i].source),
			 gl_name(cc->alpha[i].operand));
	}
	snprintf(cc->name, sizeof(cc->name),
		 "rgb %s(%s,%s,%s)x%g a %s(%s,%s,%s)x%g",
		 gl_name(cc->rgb_func), a[0], nargs(cc->rgb_func) > 1 ? a[1] : "-",
		 nargs(cc->rgb_func) > 2 ? a[2] : "-", cc->rgb_scale,
		 gl_name(cc->alpha_func), b[0],
		 nargs(cc->alpha_func) > 1 ? b[1] : "-",
		 nargs(cc->alpha_func) > 2 ? b[2] : "-", cc->alpha_scale);
}

#define MAX_CASES 512
static struct combine_case cases[MAX_CASES];
static unsigned ncases;

static void add(struct combine_case *cc)
{
	if (ncases < MAX_CASES) {
		name_case(cc);
		cases[ncases++] = *cc;
	}
}

static void build_cases(void)
{
	static const GLenum rgb_funcs[8] = {
		GL_REPLACE, GL_MODULATE, GL_ADD, GL_ADD_SIGNED, GL_INTERPOLATE,
		GL_SUBTRACT, GL_DOT3_RGB, GL_DOT3_RGBA,
	};
	static const float scales[3] = { 1.0f, 2.0f, 4.0f };
	struct combine_case cc;
	unsigned f, s, i, k;

	for (f = 0; f < 8; f++) {
		for (s = 0; s < 3; s++) {
			defaults(&cc);
			cc.rgb_func = rgb_funcs[f];
			cc.rgb_scale = scales[s];
			add(&cc);
		}
		for (i = 0; i < nargs(rgb_funcs[f]); i++) {
			for (k = 0; k < 4; k++) {
				defaults(&cc);
				cc.rgb_func = rgb_funcs[f];
				cc.rgb[i].operand = rgb_operands[k];
				add(&cc);
				defaults(&cc);
				cc.rgb_func = rgb_funcs[f];
				cc.rgb[i].source = sources[k];
				add(&cc);
			}
		}
	}
	for (f = 0; f < 6; f++) {
		for (s = 0; s < 3; s++) {
			defaults(&cc);
			cc.alpha_func = rgb_funcs[f];
			cc.alpha_scale = scales[s];
			add(&cc);
		}
		for (i = 0; i < nargs(rgb_funcs[f]); i++) {
			for (k = 0; k < 4; k++) {
				defaults(&cc);
				cc.alpha_func = rgb_funcs[f];
				cc.alpha[i].source = sources[k];
				add(&cc);
				if (k < 2) {
					defaults(&cc);
					cc.alpha_func = rgb_funcs[f];
					cc.alpha[i].operand = alpha_operands[k];
					add(&cc);
				}
			}
		}
	}
}

/* ---- Two units ------------------------------------------------------------ */

#ifndef GL_INTENSITY
#define GL_INTENSITY		0x8049
#endif
#define TWO_TOL	4	/* two stages, each rounded */

static const float T0[4] = { 0.80f, 0.35f, 0.60f, 0.70f };	/* unit 0 texel */
static const float L0 = 0.45f, I0 = 0.60f;
static const float T1[4] = { 0.25f, 0.90f, 0.50f, 0.35f };	/* unit 1 texel */
static const float L1 = 0.65f;
static const float K1[4] = { 0.15f, 0.55f, 0.80f, 0.65f };	/* unit 1 constant */

struct two_case {
	GLenum mode0, base0;		/* unit 0: a fixed environment */
	GLenum mode1, base1;		/* unit 1: fixed, or GL_COMBINE */
	struct combine_case comb1;	/* unit 1's combiner under GL_COMBINE */
	char name[320];
};

#define MAX_TWO 64
static struct two_case two[MAX_TWO];
static unsigned ntwo;

static const char *base_name(GLenum b)
{
	switch (b) {
	case GL_RGBA: return "RGBA";
	case GL_RGB: return "RGB";
	case GL_ALPHA: return "ALPHA";
	case GL_LUMINANCE: return "LUM";
	case GL_LUMINANCE_ALPHA: return "LA";
	case GL_INTENSITY: return "INT";
	default: return "?";
	}
}

static const char *mode_name(GLenum m)
{
	return m == GL_BLEND ? "BLEND" : m == GL_DECAL ? "DECAL" :
	       m == GL_COMBINE ? "COMBINE" : gl_name(m);
}

/* A texel as GL expands it for its base format. */
static void expand(GLenum base, const float rgba[4], float l, float i,
		   float t[4])
{
	switch (base) {
	case GL_ALPHA: t[0] = t[1] = t[2] = 0.0f; t[3] = rgba[3]; break;
	case GL_LUMINANCE: t[0] = t[1] = t[2] = l; t[3] = 1.0f; break;
	case GL_LUMINANCE_ALPHA: t[0] = t[1] = t[2] = l; t[3] = rgba[3]; break;
	case GL_INTENSITY: t[0] = t[1] = t[2] = t[3] = i; break;
	case GL_RGB: memcpy(t, rgba, 3 * sizeof(float)); t[3] = 1.0f; break;
	default: memcpy(t, rgba, 4 * sizeof(float)); break;
	}
}

/* GL 1.3 table 3.21: one fixed environment over an expanded texel. */
static void fixed_env(GLenum mode, GLenum base, const float p[4],
		      const float t[4], const float k[4], float o[4])
{
	const int rgb = base != GL_ALPHA;
	const int a = base != GL_RGB && base != GL_LUMINANCE;
	const int in = base == GL_INTENSITY;
	unsigned c;

	for (c = 0; c < 3; c++) {
		switch (mode) {
		case GL_REPLACE: o[c] = rgb ? t[c] : p[c]; break;
		case GL_MODULATE: o[c] = rgb ? p[c] * t[c] : p[c]; break;
		case GL_ADD: o[c] = rgb ? clamp01(p[c] + t[c]) : p[c]; break;
		case GL_BLEND:
			o[c] = rgb ? p[c] * (1.0f - t[c]) + k[c] * t[c] : p[c];
			break;
		default:	/* GL_DECAL: RGB or RGBA */
			o[c] = base == GL_RGB ? t[c] :
			       p[c] * (1.0f - t[3]) + t[c] * t[3];
			break;
		}
	}
	switch (mode) {
	case GL_REPLACE: o[3] = a ? t[3] : p[3]; break;
	case GL_ADD: o[3] = in ? clamp01(p[3] + t[3]) : a ? p[3] * t[3] : p[3];
		break;
	case GL_BLEND:
		o[3] = in ? p[3] * (1.0f - t[3]) + k[3] * t[3] :
		       a ? p[3] * t[3] : p[3];
		break;
	case GL_DECAL: o[3] = p[3]; break;
	default: o[3] = a ? p[3] * t[3] : p[3]; break;
	}
}

static void two_expected(const struct two_case *tc, float out[4])
{
	float t0[4], t1[4], s0[4];

	expand(tc->base0, T0, L0, I0, t0);
	expand(tc->base1, T1, L1, L1, t1);
	fixed_env(tc->mode0, tc->base0, Cf, t0, Cc, s0);
	if (tc->mode1 != GL_COMBINE) {
		fixed_env(tc->mode1, tc->base1, s0, t1, K1, out);
		return;
	}
	src_texture = t1;
	src_constant = K1;
	src_primary = Cf;
	src_previous = s0;
	expected(&tc->comb1, out);
	src_texture = Cs;
	src_constant = Cc;
	src_previous = Cf;
}

static void add_two(GLenum mode0, GLenum base0, GLenum mode1, GLenum base1,
		    const struct combine_case *cc)
{
	struct two_case *tc;

	if (ntwo >= MAX_TWO)
		return;
	tc = &two[ntwo++];
	memset(tc, 0, sizeof(*tc));
	tc->mode0 = mode0;
	tc->base0 = base0;
	tc->mode1 = mode1;
	tc->base1 = base1;
	if (cc)
		tc->comb1 = *cc;
	snprintf(tc->name, sizeof(tc->name), "unit0 %s/%s unit1 %s%s%s",
		 mode_name(mode0), base_name(base0), mode_name(mode1),
		 mode1 == GL_COMBINE ? " " : "/",
		 mode1 == GL_COMBINE ? cc->name : base_name(base1));
}

static void build_two_cases(void)
{
	static const GLenum modes[5] = {
		GL_MODULATE, GL_REPLACE, GL_ADD, GL_BLEND, GL_DECAL,
	};
	static const GLenum bases[6] = {
		GL_RGBA, GL_RGB, GL_ALPHA, GL_LUMINANCE, GL_LUMINANCE_ALPHA,
		GL_INTENSITY,
	};
	struct combine_case cc;
	unsigned m, b;

	/* Every fixed environment on unit 0, under a plain MODULATE. */
	for (m = 0; m < 5; m++)
		for (b = 0; b < 6; b++)
			if (modes[m] != GL_DECAL || b < 2)
				add_two(modes[m], bases[b], GL_MODULATE, GL_RGB,
					NULL);
	/* Every fixed environment on unit 1. */
	for (m = 1; m < 5; m++)
		for (b = 0; b < 4; b++)
			if (b != 2 && (modes[m] != GL_DECAL || b < 2))
				add_two(GL_MODULATE, GL_RGBA, modes[m],
					bases[b], NULL);
	/* GL_COMBINE on unit 1. */
	defaults(&cc);
	cc.rgb_func = cc.alpha_func = GL_MODULATE;
	cc.rgb[1].source = cc.alpha[1].source = GL_PREVIOUS;
	cc.rgb_scale = 2.0f;
	name_case(&cc);
	/* Quake II's overbright lightmap: REPLACE base, MODULATE x 2 / x 4. */
	add_two(GL_REPLACE, GL_RGB, GL_COMBINE, GL_RGB, &cc);
	cc.rgb_scale = 4.0f;
	name_case(&cc);
	add_two(GL_REPLACE, GL_RGB, GL_COMBINE, GL_RGB, &cc);
	add_two(GL_MODULATE, GL_RGBA, GL_COMBINE, GL_RGBA, &cc);
	/* A detail texture: ADD_SIGNED(previous, texture). */
	defaults(&cc);
	cc.rgb_func = GL_ADD_SIGNED;
	cc.rgb[0].source = GL_PREVIOUS;
	cc.rgb[1].source = GL_TEXTURE;
	cc.alpha_func = GL_MODULATE;
	cc.alpha[1].source = GL_PREVIOUS;
	name_case(&cc);
	add_two(GL_MODULATE, GL_RGBA, GL_COMBINE, GL_RGBA, &cc);
	/* INTERPOLATE(texture, previous, constant alpha). */
	defaults(&cc);
	cc.rgb_func = GL_INTERPOLATE;
	cc.rgb[1].source = GL_PREVIOUS;
	cc.alpha_func = GL_REPLACE;
	cc.alpha[0].source = GL_PREVIOUS;
	name_case(&cc);
	add_two(GL_MODULATE, GL_RGB, GL_COMBINE, GL_RGBA, &cc);
	/* SUBTRACT, DOT3 and the primary colour behind a stage. */
	defaults(&cc);
	cc.rgb_func = GL_SUBTRACT;
	cc.rgb[0].source = GL_PREVIOUS;
	cc.rgb[1].source = GL_TEXTURE;
	cc.alpha[0].source = GL_PREVIOUS;
	name_case(&cc);
	add_two(GL_MODULATE, GL_RGBA, GL_COMBINE, GL_RGBA, &cc);
	defaults(&cc);
	cc.rgb_func = GL_DOT3_RGB;
	cc.rgb[0].source = GL_PREVIOUS;
	cc.rgb[1].source = GL_TEXTURE;
	cc.alpha[0].source = GL_PREVIOUS;
	name_case(&cc);
	add_two(GL_REPLACE, GL_RGBA, GL_COMBINE, GL_RGBA, &cc);
	defaults(&cc);
	cc.rgb_func = GL_ADD;
	cc.rgb[0].source = GL_PRIMARY_COLOR;
	cc.rgb[1].source = GL_TEXTURE;
	cc.alpha_func = GL_MODULATE;
	cc.alpha[0].source = GL_PREVIOUS;
	cc.alpha[1].source = GL_CONSTANT;
	name_case(&cc);
	add_two(GL_REPLACE, GL_RGBA, GL_COMBINE, GL_RGBA, &cc);
}

static GLuint make_tex(GLenum base, const float rgba[4], float l, float i)
{
	unsigned char texels[4 * 4 * 4];
	unsigned n, bytes = base == GL_RGBA ? 4u : base == GL_RGB ? 3u :
			      base == GL_LUMINANCE_ALPHA ? 2u : 1u;
	GLenum upload = base == GL_INTENSITY ? GL_LUMINANCE : base;
	GLuint tex;

	for (n = 0; n < 16; n++) {
		unsigned char *t = texels + n * bytes;

		switch (base) {
		case GL_ALPHA: t[0] = q(rgba[3]); break;
		case GL_LUMINANCE: t[0] = q(l); break;
		case GL_INTENSITY: t[0] = q(i); break;
		case GL_LUMINANCE_ALPHA: t[0] = q(l); t[1] = q(rgba[3]); break;
		default:
			t[0] = q(rgba[0]);
			t[1] = q(rgba[1]);
			t[2] = q(rgba[2]);
			if (bytes == 4)
				t[3] = q(rgba[3]);
			break;
		}
	}
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	glTexImage2D(GL_TEXTURE_2D, 0, (GLint)base, 4, 4, 0, upload,
		     GL_UNSIGNED_BYTE, texels);
	return tex;
}

static void set_two_case(const struct two_case *tc, GLuint tex0, GLuint tex1)
{
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, tex0);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, (GLint)tc->mode0);
	glTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, Cc);
	glActiveTexture(GL_TEXTURE1);
	glBindTexture(GL_TEXTURE_2D, tex1);
	if (tc->mode1 == GL_COMBINE)
		set_case(&tc->comb1);
	else
		glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE,
			  (GLint)tc->mode1);
	glTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, K1);
}

static void run_two(unsigned W, unsigned per_row)
{
	static const GLenum bases[6] = {
		GL_RGBA, GL_RGB, GL_ALPHA, GL_LUMINANCE, GL_LUMINANCE_ALPHA,
		GL_INTENSITY,
	};
	GLuint tex0[6], tex1[6];
	unsigned i, b, vc;

	(void)W;
	build_two_cases();
	for (b = 0; b < 6; b++) {
		tex0[b] = make_tex(bases[b], T0, L0, I0);
		tex1[b] = make_tex(bases[b], T1, L1, L1);
	}
	printf("%u two-unit states, each with a flat and a per-vertex colour\n",
	       ntwo);
	glActiveTexture(GL_TEXTURE1);
	glEnable(GL_TEXTURE_2D);
	glActiveTexture(GL_TEXTURE0);
	glEnable(GL_TEXTURE_2D);
	for (vc = 0; vc < 2; vc++) {
		glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
		glClear(GL_COLOR_BUFFER_BIT);
		for (i = 0; i < ntwo; i++) {
			const struct two_case *tc = &two[i];
			const float x = 8.0f + (float)((i % per_row) * CELL);
			const float y = 8.0f + (float)((i / per_row) * CELL);
			const float s = CELL - 2;
			const float vx[6] = { x, x + s, x + s, x, x + s, x };
			const float vy[6] = { y, y, y + s, y, y + s, y + s };
			unsigned b0 = 0, b1 = 0, k;

			for (k = 0; k < 6; k++) {
				if (bases[k] == tc->base0)
					b0 = k;
				if (bases[k] == tc->base1)
					b1 = k;
			}
			set_two_case(tc, tex0[b0], tex1[b1]);
			if (!vc)
				glColor4fv(Cf);
			glBegin(GL_TRIANGLES);
			for (k = 0; k < 6; k++) {
				const float st = vx[k] > x ? 1.0f : 0.0f;
				const float tt = vy[k] > y ? 1.0f : 0.0f;

				if (vc)
					glColor4fv(Cf);
				glMultiTexCoord2f(GL_TEXTURE0, st, tt);
				glMultiTexCoord2f(GL_TEXTURE1, st, tt);
				glVertex2f(vx[k], vy[k]);
			}
			glEnd();
		}
		glFinish();
		for (i = 0; i < ntwo; i++) {
			const int x = 8 + (int)((i % per_row) * CELL) + 2;
			const int y = 8 + (int)((i / per_row) * CELL) + 2;
			unsigned char px[4];
			float want[4];

			glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
			two_expected(&two[i], want);
			if (abs((int)px[0] - (int)q(want[0])) > TWO_TOL ||
			    abs((int)px[1] - (int)q(want[1])) > TWO_TOL ||
			    abs((int)px[2] - (int)q(want[2])) > TWO_TOL ||
			    abs((int)px[3] - (int)q(want[3])) > TWO_TOL) {
				failures++;
				printf("  [FAIL] %-6s %s: %02x %02x %02x %02x, GL says %02x %02x %02x %02x\n",
				       vc ? "vertex" : "flat", two[i].name,
				       px[0], px[1], px[2], px[3], q(want[0]),
				       q(want[1]), q(want[2]), q(want[3]));
			}
		}
	}
	glActiveTexture(GL_TEXTURE1);
	glDisable(GL_TEXTURE_2D);
	glActiveTexture(GL_TEXTURE0);
	glDeleteTextures(6, tex0);
	glDeleteTextures(6, tex1);
}

/* GL_MODULATE with the coordinate folded into a constant. */
static void run_folded(void)
{
	/* (s, t) quadrants: (0,0) red, (1,0) green, (0,1) blue, (1,1) white. */
	static const unsigned char texels[2 * 2 * 4] = {
		0xff, 0x00, 0x00, 0xff,  0x00, 0xff, 0x00, 0xff,
		0x00, 0x00, 0xff, 0xff,  0xff, 0xff, 0xff, 0xff,
	};
	static const struct {
		float s, t;
		unsigned char want[4];
	} coord[4] = {
		{ 0.75f, 0.25f, { 0x00, 0xff, 0x00, 0xff } },
		{ 0.25f, 0.75f, { 0x00, 0x00, 0xff, 0xff } },
		{ 0.75f, 0.75f, { 0xff, 0xff, 0xff, 0xff } },
		{ 0.00f, 0.00f, { 0xff, 0x00, 0x00, 0xff } },
	};
	GLuint tex;
	unsigned i;

	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 2, 2, 0, GL_RGBA,
		     GL_UNSIGNED_BYTE, texels);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
	glEnable(GL_TEXTURE_2D);
	glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	for (i = 0; i < 4; i++) {
		const float x = 8.0f + (float)(i * 16);

		glColor4f(1.0f, 1.0f, 1.0f, 1.0f);
		glTexCoord2f(coord[i].s, coord[i].t);
		glBegin(GL_QUADS);
		glVertex2f(x, 8.0f);
		glVertex2f(x + 12.0f, 8.0f);
		glVertex2f(x + 12.0f, 20.0f);
		glVertex2f(x, 20.0f);
		glEnd();
		/* An attribute set while vertices are buffered joins the vertex
		 * format -- a varying, not a folded constant -- so flush each. */
		glFinish();
	}
	for (i = 0; i < 4; i++) {
		unsigned char px[4];

		glReadPixels(14 + (int)(i * 16), 14, 1, 1, GL_RGBA,
			     GL_UNSIGNED_BYTE, px);
		if (memcmp(px, coord[i].want, 4)) {
			failures++;
			printf("  [FAIL] folded coordinate (%.2f, %.2f): %02x %02x %02x %02x, GL says %02x %02x %02x %02x\n",
			       coord[i].s, coord[i].t, px[0], px[1], px[2],
			       px[3], coord[i].want[0], coord[i].want[1],
			       coord[i].want[2], coord[i].want[3]);
		}
	}
	printf("folded coordinate: 4 constant glTexCoords checked\n");
	glDisable(GL_TEXTURE_2D);
	glDeleteTextures(1, &tex);
}

int main(void)
{
	static int attribs[] = {
		GLX_RGBA, GLX_DOUBLEBUFFER, GLX_ALPHA_SIZE, 8,
		GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8, None
	};
	unsigned char texels[4 * 4 * 4];
	Display *dpy;
	XVisualInfo *vi;
	GLXContext ctx;
	XSetWindowAttributes swa;
	Window win;
	const char *renderer;
	GLint alpha_bits = 0;
	unsigned W, H, per_row, i, vc;
	GLuint tex;

	dpy = XOpenDisplay(NULL);
	if (!dpy) {
		fprintf(stderr, "glwccombine: cannot open DISPLAY (X must be up)\n");
		return 1;
	}
	W = (unsigned)DisplayWidth(dpy, DefaultScreen(dpy));
	H = (unsigned)DisplayHeight(dpy, DefaultScreen(dpy));
	vi = glXChooseVisual(dpy, DefaultScreen(dpy), attribs);
	if (!vi) {
		fprintf(stderr, "glwccombine: no double-buffered RGBA8+A8 visual\n");
		return 1;
	}
	ctx = glXCreateContext(dpy, vi, NULL, True);
	memset(&swa, 0, sizeof(swa));
	swa.colormap = XCreateColormap(dpy, RootWindow(dpy, vi->screen),
				       vi->visual, AllocNone);
	win = XCreateWindow(dpy, RootWindow(dpy, vi->screen), 0, 0, W, H, 0,
			    vi->depth, InputOutput, vi->visual, CWColormap,
			    &swa);
	XStoreName(dpy, win, "glwccombine");
	XMapWindow(dpy, win);
	XSync(dpy, False);
	if (!ctx || !glXMakeCurrent(dpy, win, ctx)) {
		fprintf(stderr, "glwccombine: context/make-current failed\n");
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
	glOrtho(0.0, (double)W, 0.0, (double)H, -1.0, 1.0);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_BLEND);
	glShadeModel(GL_FLAT);

	for (i = 0; i < 16; i++) {
		texels[i * 4 + 0] = q(Cs[0]);
		texels[i * 4 + 1] = q(Cs[1]);
		texels[i * 4 + 2] = q(Cs[2]);
		texels[i * 4 + 3] = q(Cs[3]);
	}
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 4, 4, 0, GL_RGBA,
		     GL_UNSIGNED_BYTE, texels);
	glTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, Cc);
	glEnable(GL_TEXTURE_2D);

	build_cases();
	per_row = (W - 16) / CELL;
	printf("%u combiner states, each with a flat and a per-vertex colour\n",
	       ncases);
	for (vc = 0; vc < 2; vc++) {
		glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
		glClear(GL_COLOR_BUFFER_BIT);
		for (i = 0; i < ncases; i++) {
			const float x = 8.0f + (float)((i % per_row) * CELL);
			const float y = 8.0f + (float)((i / per_row) * CELL);
			const float s = CELL - 2;

			set_case(&cases[i]);
			if (!vc)
				glColor4fv(Cf);
			glBegin(GL_QUADS);
			if (vc) glColor4fv(Cf);
			glTexCoord2f(0, 0); glVertex2f(x, y);
			if (vc) glColor4fv(Cf);
			glTexCoord2f(1, 0); glVertex2f(x + s, y);
			if (vc) glColor4fv(Cf);
			glTexCoord2f(1, 1); glVertex2f(x + s, y + s);
			if (vc) glColor4fv(Cf);
			glTexCoord2f(0, 1); glVertex2f(x, y + s);
			glEnd();
		}
		glFinish();
		for (i = 0; i < ncases; i++) {
			const int x = 8 + (int)((i % per_row) * CELL) + 2;
			const int y = 8 + (int)((i / per_row) * CELL) + 2;
			unsigned char px[4];
			float want[4];
			int ok;

			glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
			expected(&cases[i], want);
			ok = abs((int)px[0] - (int)q(want[0])) <= TOL &&
			     abs((int)px[1] - (int)q(want[1])) <= TOL &&
			     abs((int)px[2] - (int)q(want[2])) <= TOL &&
			     abs((int)px[3] - (int)q(want[3])) <= TOL;
			if (!ok) {
				failures++;
				printf("  [FAIL] %-6s %s: %02x %02x %02x %02x, GL says %02x %02x %02x %02x\n",
				       vc ? "vertex" : "flat", cases[i].name,
				       px[0], px[1], px[2], px[3], q(want[0]),
				       q(want[1]), q(want[2]), q(want[3]));
			}
		}
		glXSwapBuffers(dpy, win);
	}
	glDeleteTextures(1, &tex);
	glDisable(GL_TEXTURE_2D);
	run_two(W, per_row);
	run_folded();

	printf(failures ? "== FAIL: %d failure(s) ==\n"
			: "== PASS: %d failure(s) ==\n", failures);
	glXMakeCurrent(dpy, None, NULL);
	glXDestroyContext(dpy, ctx);
	XDestroyWindow(dpy, win);
	XFree(vi);
	XCloseDisplay(dpy);
	return failures ? 1 : 0;
}
