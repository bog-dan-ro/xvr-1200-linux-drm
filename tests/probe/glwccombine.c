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
#include <GL/gl.h>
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

/* GL 1.3 table 3.19's source, for unit 0: PREVIOUS is the primary colour. */
static const float *source_value(GLenum source)
{
	return source == GL_TEXTURE ? Cs : source == GL_CONSTANT ? Cc : Cf;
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

	printf(failures ? "== FAIL: %d failure(s) ==\n"
			: "== PASS: %d failure(s) ==\n", failures);
	glXMakeCurrent(dpy, None, NULL);
	glXDestroyContext(dpy, ctx);
	XDestroyWindow(dpy, win);
	XFree(vi);
	XCloseDisplay(dpy);
	return failures ? 1 : 0;
}
