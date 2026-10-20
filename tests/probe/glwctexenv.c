// SPDX-License-Identifier: MIT
/*
 * glwctexenv -- does the fixed-function TEXTURE ENVIRONMENT put the right
 * pixels on the screen, for every mode and every legacy base format?
 *
 * WHY THIS EXISTS.  The hardware's texture environment is three words per
 * stage -- a combine equation and two operand-control words -- and the vendor
 * chooses them from an exact matrix indexed by (env mode, texture base
 * format).  This driver implemented two of the five modes, and it did NOT
 * refuse the other three: a single-sampler draw that the GL_REPLACE token
 * recognizer rejects falls through to GL_MODULATE.  So GL_BLEND, GL_DECAL and
 * GL_ADD were silently rendered as GL_MODULATE -- wrong pixels, no counter, no
 * log line.  That is the failure mode this probe is built to see.
 *
 * The base format is half of the index and is invisible in a naive test: the
 * upload path converts every texture to RGBA8, so an ALPHA, LUMINANCE or
 * INTENSITY texture reaches the sampler looking exactly like an RGBA one and
 * only the combine equation still knows the difference.  Each format is
 * therefore driven with a texel whose channels disagree, so a wrong arm cannot
 * produce the right colour by accident.
 *
 * The numbers: source texel, primary colour and environment colour are three
 * unrelated triples, and every GL 1.3 table-3.21 equation over them gives a
 * distinct answer.  MODULATE and REPLACE are the CONTROLS -- they are already
 * hardware -- so a run whose controls fail is measuring something other than
 * what it claims.
 *
 * Run BOTH ways: WILDCAT_TEXENV_BLEND=1 is the hardware and =0 is the
 * reference arm on the same build.
 *
 * Build and run on the blade (X must be UP):
 *   gcc -O2 -Wall -Wextra -std=c99 -o glwctexenv glwctexenv.c -lGL -lX11 -lm
 *   cd /root/mesa && meson devenv -C b-wildcat \
 *      env WILDCAT_NATIVE=1 DISPLAY=:1 /root/wildcat/probe/glwctexenv
 *
 * `dump` as argv[1] renders one quad per (mode, format) and does not check
 * anything; combine it with WILDCAT_DUMP_FS=1 to read the fragment program the
 * state tracker compiled for each combination.
 *
 * the documentation set in docs/
 */
#include <GL/gl.h>
#include <GL/glx.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <X11/Xlib.h>

#ifndef GL_INTENSITY
#define GL_INTENSITY 0x8049
#endif
#ifndef GL_COMBINE
#define GL_COMBINE		0x8570
#define GL_COMBINE_RGB		0x8571
#define GL_COMBINE_ALPHA	0x8572
#define GL_SOURCE0_RGB		0x8580
#define GL_SOURCE1_RGB		0x8581
#define GL_SOURCE0_ALPHA	0x8588
#define GL_OPERAND0_RGB		0x8590
#define GL_OPERAND0_ALPHA	0x8598
#define GL_CONSTANT		0x8576
#define GL_PRIMARY_COLOR	0x8577
#endif
#ifndef GL_DOT3_RGB
#define GL_DOT3_RGB		0x86ae
#endif
#ifndef GL_RGB_SCALE
#define GL_RGB_SCALE		0x8573
#define GL_SOURCE1_RGB		0x8581
#define GL_OPERAND1_RGB		0x8591
#endif
/* Not a GL enum: the probe's unreadable canary row, GL_COMBINE DOT3_RGB under
 * RGB_SCALE 2 (see `modes`). */
#define WC_DOT3_SCALED		0x10000

#define TEX_W 8
#define TEX_H 8
#define TOL   3		/* 8-bit fixed point, two roundings deep */

/* Source texel, primary colour and environment colour.  Deliberately unrelated:
 * no channel of one is a channel of another, and no equation below collapses
 * two of them onto the same answer. */
static const float Cs[4] = { 0.80f, 0.40f, 0.20f, 0.60f };  /* texel RGB + A  */
static const float Ls    = 0.80f;			     /* luminance     */
static const float Is    = 0.60f;			     /* intensity     */
static const float Cf[4] = { 0.25f, 0.50f, 0.75f, 0.50f };  /* primary       */
static const float Cc[4] = { 0.10f, 0.90f, 0.30f, 0.80f };  /* env colour    */

static int failures;
static int alpha_bits;

static void check(int ok, const char *what)
{
	printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what);
	if (!ok)
		failures++;
}

struct fmt {
	GLenum internal;	/* glTexImage2D internalformat */
	GLenum upload;		/* the matching pixel format   */
	const char *name;
};

static const struct fmt formats[] = {
	{ GL_RGBA,		GL_RGBA,		"RGBA"      },
	{ GL_RGB,		GL_RGB,			"RGB"       },
	{ GL_LUMINANCE,		GL_LUMINANCE,		"LUMINANCE" },
	{ GL_ALPHA,		GL_ALPHA,		"ALPHA"     },
	{ GL_LUMINANCE_ALPHA,	GL_LUMINANCE_ALPHA,	"LUM_ALPHA" },
	{ GL_INTENSITY,		GL_LUMINANCE,		"INTENSITY" },
};
#define NFORMATS ((int)(sizeof(formats) / sizeof(formats[0])))

struct mode {
	GLenum gl;
	const char *name;
	int control;		/* already hardware: a failure here is the harness */
};

static const struct mode modes[] = {
	{ GL_MODULATE,	"GL_MODULATE",	1 },
	{ GL_REPLACE,	"GL_REPLACE",	1 },
	{ GL_BLEND,	"GL_BLEND",	0 },
	/* GL_ADD (ABI 1.68), GL_DECAL (ABI 1.71) and GL_COMBINE (ABI 1.93)
	 * are read and native.  An environment the driver cannot express must
	 * still DIVERT -- correct and slow -- rather than render as
	 * GL_MODULATE, which is exactly what it silently did once
	 * (gl-1.3-texture-env's ADD/DECAL rows, all of texture-env-combine).
	 * The DOT3x2 row is that canary: GL_DOT3_RGB under RGB_SCALE 2, which
	 * the vendor's combine arm writes as the unscaled word, so no stage
	 * the hardware has computes it.  gaterun.sh requires this probe's run
	 * to show `texture-program=` diverts, which that row provides alone. */
	{ GL_ADD,	"GL_ADD",	0 },
	{ GL_DECAL,	"GL_DECAL",	0 },
	{ GL_COMBINE,	"GL_COMBINE",	0 },
	{ WC_DOT3_SCALED, "DOT3x2",	0 },
};
#define NMODES ((int)(sizeof(modes) / sizeof(modes[0])))

/*
 * GL 1.3 table 3.21, transcribed.  `rgb` is the three colour channels and
 * `a` the alpha channel of the texture function's output.
 */
static void expected(GLenum mode, const char *fmt, float rgb[3], float *a)
{
	int i;
	const int is_alpha = !strcmp(fmt, "ALPHA");
	const int is_lum = !strcmp(fmt, "LUMINANCE");
	const int is_la = !strcmp(fmt, "LUM_ALPHA");
	const int is_int = !strcmp(fmt, "INTENSITY");
	const int is_rgb = !strcmp(fmt, "RGB");
	/* Cs as the equation sees it, per base format. */
	float src[3], src_a;

	if (is_alpha) {
		src[0] = src[1] = src[2] = 0.0f;	/* unused */
		src_a = Cs[3];
	} else if (is_lum) {
		src[0] = src[1] = src[2] = Ls;
		src_a = 1.0f;				/* unused */
	} else if (is_la) {
		src[0] = src[1] = src[2] = Ls;
		src_a = Cs[3];
	} else if (is_int) {
		src[0] = src[1] = src[2] = Is;
		src_a = Is;
	} else {					/* RGB, RGBA */
		src[0] = Cs[0];
		src[1] = Cs[1];
		src[2] = Cs[2];
		src_a = is_rgb ? 1.0f : Cs[3];
	}

	switch (mode) {
	case GL_REPLACE:
		for (i = 0; i < 3; i++)
			rgb[i] = is_alpha ? Cf[i] : src[i];
		*a = (is_lum || is_rgb) ? Cf[3] : src_a;
		break;
	case GL_MODULATE:
		for (i = 0; i < 3; i++)
			rgb[i] = is_alpha ? Cf[i] : Cf[i] * src[i];
		*a = (is_lum || is_rgb) ? Cf[3] : Cf[3] * src_a;
		break;
	case GL_ADD:
		/* Table 3.22: Cv = Cf + Cs (clamped by q()); alpha multiplies
		 * where the format has one, adds for INTENSITY. */
		for (i = 0; i < 3; i++)
			rgb[i] = is_alpha ? Cf[i] : Cf[i] + src[i];
		*a = is_int ? Cf[3] + src_a :
		     (is_lum || is_rgb) ? Cf[3] : Cf[3] * src_a;
		break;
	case GL_DECAL:
		/* Defined only over RGB/RGBA; the caller skips the rest. */
		for (i = 0; i < 3; i++)
			rgb[i] = is_rgb ? src[i] :
				 Cf[i] * (1.0f - src_a) + src[i] * src_a;
		*a = Cf[3];
		break;
	case GL_COMBINE:
		/* The probe's combine: RGB MODULATE(TEXTURE, CONSTANT), alpha
		 * REPLACE from GL_PRIMARY_COLOR -- an answer no plain mode
		 * produces, and the program KEEPS its sampler, which is what
		 * routes it through the texture-program divert.  (An
		 * all-constant combine compiles to an UNTEXTURED program and
		 * exposes a different, pre-existing hole -- the flat-colour
		 * lone-vec4 rule picking among multiple constants -- recorded
		 * open in the documentation set in docs/, not probed
		 * here.)  RGB/RGBA only. */
		for (i = 0; i < 3; i++)
			rgb[i] = src[i] * Cc[i];
		*a = Cf[3];
		break;
	case WC_DOT3_SCALED: {
		/* RGB DOT3_RGB(ONE_MINUS_SRC_COLOR texture, CONSTANT) x 2,
		 * alpha REPLACE(PRIMARY): 0.8 where the unscaled word gives 0.4.
		 * RGB/RGBA only. */
		float d = 0.0f;

		for (i = 0; i < 3; i++)
			d += (1.0f - src[i] - 0.5f) * (Cc[i] - 0.5f);
		for (i = 0; i < 3; i++)
			rgb[i] = 2.0f * 4.0f * d;
		*a = Cf[3];
		break;
	}
	default:	/* GL_BLEND */
		for (i = 0; i < 3; i++)
			rgb[i] = is_alpha ? Cf[i] :
				 Cf[i] * (1.0f - src[i]) + Cc[i] * src[i];
		*a = is_int ? Cf[3] * (1.0f - src_a) + Cc[3] * src_a :
		     (is_lum || is_rgb) ? Cf[3] : Cf[3] * src_a;
		break;
	}
}

static unsigned char q(float f)
{
	if (!(f > 0.0f))
		return 0;
	if (f >= 1.0f)
		return 255;
	return (unsigned char)(f * 255.0f + 0.5f);
}

/* One 8x8 image in `internal`'s upload format, every texel identical. */
static void upload(const struct fmt *f)
{
	unsigned char buf[TEX_W * TEX_H * 4];
	unsigned i, n = TEX_W * TEX_H;

	if (f->upload == GL_RGBA) {
		for (i = 0; i < n; i++) {
			buf[i * 4 + 0] = q(Cs[0]);
			buf[i * 4 + 1] = q(Cs[1]);
			buf[i * 4 + 2] = q(Cs[2]);
			buf[i * 4 + 3] = q(Cs[3]);
		}
	} else if (f->upload == GL_RGB) {
		for (i = 0; i < n; i++) {
			buf[i * 3 + 0] = q(Cs[0]);
			buf[i * 3 + 1] = q(Cs[1]);
			buf[i * 3 + 2] = q(Cs[2]);
		}
	} else if (f->upload == GL_LUMINANCE_ALPHA) {
		for (i = 0; i < n; i++) {
			buf[i * 2 + 0] = q(Ls);
			buf[i * 2 + 1] = q(Cs[3]);
		}
	} else if (f->upload == GL_ALPHA) {
		for (i = 0; i < n; i++)
			buf[i] = q(Cs[3]);
	} else {	/* GL_LUMINANCE, also the INTENSITY source */
		for (i = 0; i < n; i++)
			buf[i] = q(f->internal == GL_INTENSITY ? Is : Ls);
	}
	glTexImage2D(GL_TEXTURE_2D, 0, (GLint)f->internal, TEX_W, TEX_H, 0,
		     f->upload, GL_UNSIGNED_BYTE, buf);
}

int main(int argc, char **argv)
{
	static int attribs[] = {
		GLX_RGBA,
		GLX_DOUBLEBUFFER,
		GLX_DEPTH_SIZE, 16,
		GLX_RED_SIZE, 8,
		GLX_GREEN_SIZE, 8,
		GLX_BLUE_SIZE, 8,
		GLX_ALPHA_SIZE, 8,
		None
	};
	Display *dpy;
	XVisualInfo *vi;
	GLXContext ctx;
	XSetWindowAttributes swa;
	Window win;
	const char *renderer;
	unsigned W, H;
	int native, m, f, vc, dump = argc > 1 && !strcmp(argv[1], "dump");
	GLuint tex;

	dpy = XOpenDisplay(NULL);
	if (!dpy) {
		fprintf(stderr, "glwctexenv: cannot open DISPLAY (X must be up)\n");
		return 1;
	}
	W = (unsigned)DisplayWidth(dpy, DefaultScreen(dpy));
	H = (unsigned)DisplayHeight(dpy, DefaultScreen(dpy));

	vi = glXChooseVisual(dpy, DefaultScreen(dpy), attribs);
	if (!vi) {
		fprintf(stderr, "glwctexenv: no double-buffered RGBA visual\n");
		return 1;
	}
	ctx = glXCreateContext(dpy, vi, NULL, True);
	if (!ctx) {
		fprintf(stderr, "glwctexenv: glXCreateContext failed\n");
		return 1;
	}
	memset(&swa, 0, sizeof(swa));
	swa.colormap = XCreateColormap(dpy, RootWindow(dpy, vi->screen),
				       vi->visual, AllocNone);
	swa.event_mask = ExposureMask | StructureNotifyMask;
	win = XCreateWindow(dpy, RootWindow(dpy, vi->screen), 0, 0, W, H, 0,
			    vi->depth, InputOutput, vi->visual,
			    CWColormap | CWEventMask, &swa);
	XStoreName(dpy, win, "glwctexenv");
	XMapWindow(dpy, win);
	XSync(dpy, False);
	if (!glXMakeCurrent(dpy, win, ctx)) {
		fprintf(stderr, "glwctexenv: glXMakeCurrent failed\n");
		return 1;
	}

	renderer = (const char *)glGetString(GL_RENDERER);
	printf("GL_RENDERER: %s\n", renderer ? renderer : "(null)");
	printf("window     : %ux%u\n", W, H);
	glGetIntegerv(GL_ALPHA_BITS, &alpha_bits);
	printf("alpha bits : %d\n", alpha_bits);
	printf("texel      : %.2f %.2f %.2f a %.2f   L %.2f   I %.2f\n",
	       Cs[0], Cs[1], Cs[2], Cs[3], Ls, Is);
	printf("primary    : %.2f %.2f %.2f a %.2f\n", Cf[0], Cf[1], Cf[2], Cf[3]);
	printf("env colour : %.2f %.2f %.2f a %.2f\n", Cc[0], Cc[1], Cc[2], Cc[3]);
	native = renderer && strstr(renderer, "native draw submission") != NULL;
	if (!dump) {
		check(native, "the native draw path is installed");
		if (!native) {
			printf("== FAIL: not measuring the hardware; run under "
			       "meson devenv with WILDCAT_NATIVE=1 ==\n");
			return 1;
		}
	}

	glViewport(0, 0, (GLsizei)W, (GLsizei)H);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_BLEND);
	glDisable(GL_COLOR_LOGIC_OP);
	glShadeModel(GL_FLAT);

	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glEnable(GL_TEXTURE_2D);
	glTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, Cc);

	/*
	 * `vc` is the whole reason this runs twice.  glColor4f() OUTSIDE
	 * glBegin is a CONSTANT attribute: Mesa folds it into the fragment
	 * shader's constant buffer and the compiled program has no colour
	 * varying at all, so the driver has to recover the primary colour from
	 * a constant slot.  The same glColor4f INSIDE glBegin is a per-vertex
	 * array and the colour arrives as a varying instead.  The two compile
	 * to DIFFERENT programs for the same GL state, and only one of them
	 * was ever recognized; the pixels must be identical either way.
	 */
	for (vc = 0; vc < 2; vc++) {
	for (m = 0; m < NMODES; m++) {
		glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE,
			  modes[m].gl == WC_DOT3_SCALED ? GL_COMBINE :
			  (GLint)modes[m].gl);
		if (modes[m].gl == WC_DOT3_SCALED) {
			glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, GL_DOT3_RGB);
			glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE0_RGB, GL_TEXTURE);
			glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND0_RGB,
				  GL_ONE_MINUS_SRC_COLOR);
			glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE1_RGB, GL_CONSTANT);
			glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND1_RGB,
				  GL_SRC_COLOR);
			glTexEnvf(GL_TEXTURE_ENV, GL_RGB_SCALE, 2.0f);
			glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_ALPHA,
				  GL_REPLACE);
			glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE0_ALPHA,
				  GL_PRIMARY_COLOR);
			glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND0_ALPHA,
				  GL_SRC_ALPHA);
		}
		if (modes[m].gl == GL_COMBINE) {
			glTexEnvf(GL_TEXTURE_ENV, GL_RGB_SCALE, 1.0f);
			glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND1_RGB,
				  GL_SRC_COLOR);
			glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, GL_MODULATE);
			glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE0_RGB, GL_TEXTURE);
			glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND0_RGB,
				  GL_SRC_COLOR);
			glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE1_RGB, GL_CONSTANT);
			glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_ALPHA,
				  GL_REPLACE);
			glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE0_ALPHA,
				  GL_PRIMARY_COLOR);
			glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND0_ALPHA,
				  GL_SRC_ALPHA);
		}
		for (f = 0; f < NFORMATS; f++) {
			unsigned char px[4] = { 0, 0, 0, 0 };
			float want[3], want_a;
			char label[192];
			int ok;

			/* GL leaves DECAL undefined off RGB/RGBA; one
			 * format is enough for the combine canary. */
			if ((modes[m].gl == GL_DECAL || modes[m].gl == GL_COMBINE ||
			     modes[m].gl == WC_DOT3_SCALED) &&
			    formats[f].internal != GL_RGB &&
			    formats[f].internal != GL_RGBA)
				continue;
			upload(&formats[f]);
			glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
			glClear(GL_COLOR_BUFFER_BIT);
			if (!vc)
				glColor4f(Cf[0], Cf[1], Cf[2], Cf[3]);
			glBegin(GL_QUADS);
			if (vc) glColor4f(Cf[0], Cf[1], Cf[2], Cf[3]);
			glTexCoord2f(0.0f, 0.0f); glVertex3f(-1.0f, -1.0f, 0.0f);
			if (vc) glColor4f(Cf[0], Cf[1], Cf[2], Cf[3]);
			glTexCoord2f(1.0f, 0.0f); glVertex3f( 1.0f, -1.0f, 0.0f);
			if (vc) glColor4f(Cf[0], Cf[1], Cf[2], Cf[3]);
			glTexCoord2f(1.0f, 1.0f); glVertex3f( 1.0f,  1.0f, 0.0f);
			if (vc) glColor4f(Cf[0], Cf[1], Cf[2], Cf[3]);
			glTexCoord2f(0.0f, 1.0f); glVertex3f(-1.0f,  1.0f, 0.0f);
			glEnd();
			glFinish();
			glReadPixels((GLint)(W / 2), (GLint)(H / 2), 1, 1,
				     GL_RGBA, GL_UNSIGNED_BYTE, px);
			glXSwapBuffers(dpy, win);

			expected(modes[m].gl, formats[f].name, want, &want_a);
			ok = abs((int)px[0] - (int)q(want[0])) <= TOL &&
			     abs((int)px[1] - (int)q(want[1])) <= TOL &&
			     abs((int)px[2] - (int)q(want[2])) <= TOL &&
			     (alpha_bits == 0 ||
			      abs((int)px[3] - (int)q(want_a)) <= TOL);
			snprintf(label, sizeof(label),
				 "%-7s %-11s %-9s -> %02x %02x %02x %02x, "
				 "GL says %02x %02x %02x %02x%s",
				 vc ? "vertex" : "flat",
				 modes[m].name, formats[f].name,
				 px[0], px[1], px[2], px[3],
				 q(want[0]), q(want[1]), q(want[2]), q(want_a),
				 modes[m].control ? "   (control)" : "");
			if (dump)
				printf("  [dump] %s\n", label);
			else
				check(ok, label);
		}
	}
	}

	glDeleteTextures(1, &tex);
	glDisable(GL_TEXTURE_2D);

	if (!dump)
		printf(failures ? "== FAIL: %d failure(s) ==\n"
				: "== PASS: %d failure(s) ==\n", failures);
	glXMakeCurrent(dpy, None, NULL);
	glXDestroyContext(dpy, ctx);
	XDestroyWindow(dpy, win);
	XFree(vi);
	XCloseDisplay(dpy);
	return failures ? 1 : 0;
}
