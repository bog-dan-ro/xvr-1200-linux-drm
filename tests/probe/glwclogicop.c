// SPDX-License-Identifier: MIT
/*
 * glwclogicop -- do GL's 16 logic operations reach the hardware with the right
 * pixels, through the whole Mesa stack?
 *
 * WHAT THIS COVERS THAT tests/wc3dlogicop DOES NOT.  That test drives the ioctl
 * directly and pins the hardware rule: CG_DLCTRL's selector IS the X11 GX code.
 * This one covers the layer above it, which is where the real risk is:
 *
 *     enum pipe_logicop is NOT in GX order.  It is CLEAR, NOR, AND_INVERTED,
 *     COPY_INVERTED, AND_REVERSE, INVERT, XOR, NAND, AND, EQUIV, NOOP,
 *     OR_INVERTED, COPY, OR_REVERSE, OR, SET.
 *
 * So GL enum -> pipe_logicop -> GX code is a real permutation composed with
 * another, and getting it wrong produces a driver that renders *some* logic ops
 * correctly -- CLEAR, XOR, NAND and SET are fixed points of the mapping -- which
 * is exactly the kind of half-right that a coarse test blesses.  All 16 are
 * checked here, individually, by value.
 *
 * WHY NOT JUST PIGLIT.  gl-1.0-logicop covers all 16 too, but the native draw
 * path installs only for a full-screen client on the scanout, so under the
 * piglit profile it runs entirely on softpipe: it would pass identically with
 * the hardware ROP completely broken.  This probe is full-screen and refuses to
 * report unless GL_RENDERER says the native path is installed.
 *
 * Method: glClear to a known DESTINATION colour, then a full-screen quad of a
 * known SOURCE colour with one logic op enabled, then glReadPixels.  The source
 * channels are 0.0 and 1.0 only, because a ROP is bitwise and a source one LSB
 * off would destroy the comparison rather than shift it.  The three channels get
 * different source/destination pairs so all 16 operations give 16 distinct
 * triples and a channel swap cannot pass.
 *
 * Run it BOTH ways -- WILDCAT_LOGICOP=1 is the hardware, WILDCAT_LOGICOP=0
 * diverts to softpipe and is the reference arm on the same build.
 *
 * Build and run on the blade (X must be UP):
 *   gcc -O2 -Wall -Wextra -std=c99 -o glwclogicop glwclogicop.c -lGL -lX11 -lm
 *   cd /root/mesa && meson devenv -C b-wildcat \
 *      env WILDCAT_NATIVE=1 DISPLAY=:1 WILDCAT_LOGICOP=1 \
 *      /root/wildcat/probe/glwclogicop
 *
 * findings/phase8_go_wild/A2_A3_re_gate_2026-08-22.md section 1.
 */
#include <GL/gl.h>
#include <GL/glx.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <X11/Xlib.h>

/* Exact bytes; see the header comment on why the source is only 0x00/0xff. */
#define SRC_R 0xff
#define SRC_G 0x00
#define SRC_B 0xff
#define DST_R 0x5a
#define DST_G 0x5a
#define DST_B 0xa5

static int failures;

static void check(int ok, const char *what)
{
	printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what);
	if (!ok)
		failures++;
}

struct op {
	GLenum gl;
	const char *name;
};

static const struct op ops[16] = {
	{ GL_CLEAR,		"GL_CLEAR" },
	{ GL_AND,		"GL_AND" },
	{ GL_AND_REVERSE,	"GL_AND_REVERSE" },
	{ GL_COPY,		"GL_COPY" },
	{ GL_AND_INVERTED,	"GL_AND_INVERTED" },
	{ GL_NOOP,		"GL_NOOP" },
	{ GL_XOR,		"GL_XOR" },
	{ GL_OR,		"GL_OR" },
	{ GL_NOR,		"GL_NOR" },
	{ GL_EQUIV,		"GL_EQUIV" },
	{ GL_INVERT,		"GL_INVERT" },
	{ GL_OR_REVERSE,	"GL_OR_REVERSE" },
	{ GL_COPY_INVERTED,	"GL_COPY_INVERTED" },
	{ GL_OR_INVERTED,	"GL_OR_INVERTED" },
	{ GL_NAND,		"GL_NAND" },
	{ GL_SET,		"GL_SET" },
};

/* The operation GL defines for each enum, per bit. */
static unsigned char apply(GLenum gl, unsigned char s, unsigned char d)
{
	switch (gl) {
	case GL_CLEAR:		return 0;
	case GL_AND:		return s & d;
	case GL_AND_REVERSE:	return s & (unsigned char)~d;
	case GL_COPY:		return s;
	case GL_AND_INVERTED:	return (unsigned char)~s & d;
	case GL_NOOP:		return d;
	case GL_XOR:		return s ^ d;
	case GL_OR:		return s | d;
	case GL_NOR:		return (unsigned char)~(s | d);
	case GL_EQUIV:		return (unsigned char)~(s ^ d);
	case GL_INVERT:		return (unsigned char)~d;
	case GL_OR_REVERSE:	return s | (unsigned char)~d;
	case GL_COPY_INVERTED:	return (unsigned char)~s;
	case GL_OR_INVERTED:	return (unsigned char)~s | d;
	case GL_NAND:		return (unsigned char)~(s & d);
	default:		return 0xff;	/* GL_SET */
	}
}

int main(void)
{
	static int attribs[] = {
		GLX_RGBA,
		GLX_DOUBLEBUFFER,
		GLX_DEPTH_SIZE, 16,
		GLX_RED_SIZE, 8,
		GLX_GREEN_SIZE, 8,
		GLX_BLUE_SIZE, 8,
		None
	};
	Display *dpy;
	XVisualInfo *vi;
	GLXContext ctx;
	XSetWindowAttributes swa;
	Window win;
	const char *renderer;
	unsigned W, H, i;
	int native;

	dpy = XOpenDisplay(NULL);
	if (!dpy) {
		fprintf(stderr, "glwclogicop: cannot open DISPLAY (X must be up)\n");
		return 1;
	}
	W = (unsigned)DisplayWidth(dpy, DefaultScreen(dpy));
	H = (unsigned)DisplayHeight(dpy, DefaultScreen(dpy));

	vi = glXChooseVisual(dpy, DefaultScreen(dpy), attribs);
	if (!vi) {
		fprintf(stderr, "glwclogicop: no double-buffered RGBA visual\n");
		return 1;
	}
	ctx = glXCreateContext(dpy, vi, NULL, True);
	if (!ctx) {
		fprintf(stderr, "glwclogicop: glXCreateContext failed\n");
		return 1;
	}
	memset(&swa, 0, sizeof(swa));
	swa.colormap = XCreateColormap(dpy, RootWindow(dpy, vi->screen),
				       vi->visual, AllocNone);
	swa.event_mask = ExposureMask | StructureNotifyMask;
	win = XCreateWindow(dpy, RootWindow(dpy, vi->screen), 0, 0, W, H, 0,
			    vi->depth, InputOutput, vi->visual,
			    CWColormap | CWEventMask, &swa);
	XStoreName(dpy, win, "glwclogicop");
	XMapWindow(dpy, win);
	XSync(dpy, False);
	if (!glXMakeCurrent(dpy, win, ctx)) {
		fprintf(stderr, "glwclogicop: glXMakeCurrent failed\n");
		return 1;
	}

	renderer = (const char *)glGetString(GL_RENDERER);
	printf("GL_RENDERER: %s\n", renderer ? renderer : "(null)");
	printf("window     : %ux%u\n", W, H);
	printf("src        : %02x %02x %02x   dst: %02x %02x %02x\n",
	       SRC_R, SRC_G, SRC_B, DST_R, DST_G, DST_B);
	native = renderer && strstr(renderer, "native draw submission") != NULL;
	check(native, "the native draw path is installed");
	if (!native) {
		printf("== FAIL: not measuring the hardware; "
		       "run under meson devenv with WILDCAT_NATIVE=1 ==\n");
		return 1;
	}

	glViewport(0, 0, (GLsizei)W, (GLsizei)H);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_BLEND);
	glShadeModel(GL_FLAT);

	/*
	 * The control, and it runs first: with GL_COLOR_LOGIC_OP DISABLED the
	 * quad must simply overwrite the clear.  A run whose control fails is
	 * measuring something other than what it claims.
	 */
	for (i = 0; i <= 16; i++) {
		unsigned char px[4] = { 0, 0, 0, 0 };
		unsigned char want_r, want_g, want_b;
		char label[144];

		glClearColor(DST_R / 255.0f, DST_G / 255.0f, DST_B / 255.0f, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT);
		if (i == 0) {
			glDisable(GL_COLOR_LOGIC_OP);
			want_r = SRC_R;
			want_g = SRC_G;
			want_b = SRC_B;
		} else {
			glEnable(GL_COLOR_LOGIC_OP);
			glLogicOp(ops[i - 1].gl);
			want_r = apply(ops[i - 1].gl, SRC_R, DST_R);
			want_g = apply(ops[i - 1].gl, SRC_G, DST_G);
			want_b = apply(ops[i - 1].gl, SRC_B, DST_B);
		}
		glColor3f(SRC_R / 255.0f, SRC_G / 255.0f, SRC_B / 255.0f);
		glBegin(GL_QUADS);
		glVertex3f(-1.0f, -1.0f, 0.0f);
		glVertex3f( 1.0f, -1.0f, 0.0f);
		glVertex3f( 1.0f,  1.0f, 0.0f);
		glVertex3f(-1.0f,  1.0f, 0.0f);
		glEnd();
		glFinish();
		glReadPixels((GLint)(W / 2), (GLint)(H / 2), 1, 1, GL_RGBA,
			     GL_UNSIGNED_BYTE, px);
		glXSwapBuffers(dpy, win);

		snprintf(label, sizeof(label),
			 "%-16s -> %02x %02x %02x, GL says %02x %02x %02x",
			 i == 0 ? "(disabled)" : ops[i - 1].name,
			 px[0], px[1], px[2], want_r, want_g, want_b);
		check(px[0] == want_r && px[1] == want_g && px[2] == want_b,
		      label);
	}
	glDisable(GL_COLOR_LOGIC_OP);

	printf(failures ? "== FAIL: %d failure(s) ==\n"
			: "== PASS: %d failure(s) ==\n", failures);
	glXMakeCurrent(dpy, None, NULL);
	glXDestroyContext(dpy, ctx);
	XDestroyWindow(dpy, win);
	XFree(vi);
	XCloseDisplay(dpy);
	return failures ? 1 : 0;
}
