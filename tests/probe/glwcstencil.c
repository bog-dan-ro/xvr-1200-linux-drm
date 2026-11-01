// SPDX-License-Identifier: MIT
/*
 * glwcstencil -- does the hardware stencil test mask the right pixels, through
 * the whole Mesa stack, and does glReadPixels(GL_STENCIL_INDEX) see what the
 * hardware actually wrote?
 *
 * WHAT THIS COVERS THAT tests/wc3dstencil DOES NOT.  That test drives the ioctl
 * directly and pins the hardware rule -- the CG_STENCTRL field map, the six
 * operation codes and the wrap bit, CG_STEN's two halves.  This one covers the
 * three layers above it, which is where the risk lives:
 *
 *   1. enum pipe_stencil_op has EIGHT values; the hardware has SIX codes plus a
 *      per-stage wrap bit, so INCR_WRAP/DECR_WRAP are a translation and not a
 *      cast.  A wrong table renders INCR and INCR_WRAP identically, which only
 *      shows at the 0xff boundary.
 *   2. the stencil REFERENCE is separate pipe state (set_stencil_ref), not part
 *      of the depth/stencil/alpha object, so it is the one field that can go
 *      missing without any of the rest looking wrong.
 *   3. THE OWNERSHIP BOUNDARY.  softpipe's shadow zs surface and the hardware's
 *      stencil planes are two copies of one GL buffer.  A stencil value written
 *      by the hardware and then read through glReadPixels goes through
 *      DRM_WILDCAT_READBACK_STENCIL; if that path is missing or wrong the read
 *      returns the shadow, which is stale.  That is the failure this probe is
 *      really here to catch, because it is invisible from inside the driver.
 *
 * WHY NOT JUST PIGLIT.  The native draw path installs only for a full-screen
 * client on the scanout, so under the piglit profile the stencil tests run
 * entirely on softpipe -- they would pass identically with the hardware stencil
 * unit completely broken.  This probe is full-screen and refuses to report
 * unless GL_RENDERER says the native path is installed.
 *
 * Method, in three parts:
 *   A  clear stencil to V, read it back with glReadPixels -- the clear and the
 *      readback are independent paths, so agreement over several V means neither
 *      is a constant.  Everything else stands on this, so it runs first.
 *   B  the eight comparison functions against several buffer values, measured by
 *      whether a white quad reached the COLOUR buffer.
 *   C  the eight operations, measured by reading the stencil buffer back.  INCR
 *      and INCR_WRAP are measured at 0xff and DECR/DECR_WRAP at 0x00, because
 *      that is the only place they differ.
 *
 * Run it BOTH ways -- WILDCAT_STENCIL=1 is the hardware, WILDCAT_STENCIL=0
 * diverts to softpipe and is the reference arm on the same build.
 *
 * Build and run on the blade (X must be UP):
 *   gcc -O2 -Wall -Wextra -std=c99 -o glwcstencil glwcstencil.c -lGL -lX11 -lm
 *   cd /root/mesa && meson devenv -C b-wildcat \
 *      env WILDCAT_NATIVE=1 DISPLAY=:1 WILDCAT_STENCIL=1 \
 *      /root/wildcat/probe/glwcstencil
 *
 * docs/10-fragment-pipeline.md section 10.7 sections 3, 4, 6 and 7.
 */
#include <GL/gl.h>
#include <GL/glx.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <X11/Xlib.h>

static int failures;
static unsigned W, H;

static void check(int ok, const char *what)
{
	printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what);
	if (!ok)
		failures++;
}

static const GLenum funcs[8] = {
	GL_NEVER, GL_LESS, GL_EQUAL, GL_LEQUAL,
	GL_GREATER, GL_NOTEQUAL, GL_GEQUAL, GL_ALWAYS,
};
static const char *const func_names[8] = {
	"GL_NEVER", "GL_LESS", "GL_EQUAL", "GL_LEQUAL",
	"GL_GREATER", "GL_NOTEQUAL", "GL_GEQUAL", "GL_ALWAYS",
};

static int compare_passes(unsigned f, unsigned ref, unsigned value)
{
	switch (funcs[f]) {
	case GL_NEVER:		return 0;
	case GL_LESS:		return ref <  value;
	case GL_EQUAL:		return ref == value;
	case GL_LEQUAL:		return ref <= value;
	case GL_GREATER:	return ref >  value;
	case GL_NOTEQUAL:	return ref != value;
	case GL_GEQUAL:		return ref >= value;
	default:		return 1;
	}
}

static const GLenum sops[8] = {
	GL_KEEP, GL_ZERO, GL_REPLACE, GL_INCR,
	GL_DECR, GL_INVERT, GL_INCR_WRAP, GL_DECR_WRAP,
};
static const char *const sop_names[8] = {
	"GL_KEEP", "GL_ZERO", "GL_REPLACE", "GL_INCR",
	"GL_DECR", "GL_INVERT", "GL_INCR_WRAP", "GL_DECR_WRAP",
};

static unsigned op_apply(unsigned o, unsigned value, unsigned ref)
{
	switch (sops[o]) {
	case GL_KEEP:		return value;
	case GL_ZERO:		return 0;
	case GL_REPLACE:	return ref & 0xff;
	case GL_INCR:		return value >= 0xff ? 0xff : value + 1;
	case GL_DECR:		return value == 0 ? 0 : value - 1;
	case GL_INVERT:		return ~value & 0xff;
	case GL_INCR_WRAP:	return (value + 1) & 0xff;
	default:		return (value - 1) & 0xff;
	}
}

/* One full-screen white quad. */
static void full_quad(void)
{
	glColor3f(1.0f, 1.0f, 1.0f);
	glBegin(GL_QUADS);
	glVertex3f(-1.0f, -1.0f, 0.0f);
	glVertex3f( 1.0f, -1.0f, 0.0f);
	glVertex3f( 1.0f,  1.0f, 0.0f);
	glVertex3f(-1.0f,  1.0f, 0.0f);
	glEnd();
}

static void full_quad_at_z(float z)
{
	glBegin(GL_QUADS);
	glVertex3f(-1.0f, -1.0f, z);
	glVertex3f( 1.0f, -1.0f, z);
	glVertex3f( 1.0f,  1.0f, z);
	glVertex3f(-1.0f,  1.0f, z);
	glEnd();
}

static unsigned read_stencil_centre(void)
{
	GLubyte s = 0;

	glReadPixels((GLint)(W / 2), (GLint)(H / 2), 1, 1, GL_STENCIL_INDEX,
		     GL_UNSIGNED_BYTE, &s);
	return s;
}

static unsigned read_red_centre(void)
{
	GLubyte px[4] = { 0, 0, 0, 0 };

	glReadPixels((GLint)(W / 2), (GLint)(H / 2), 1, 1, GL_RGBA,
		     GL_UNSIGNED_BYTE, px);
	return px[0];
}

int main(void)
{
	static int attribs[] = {
		GLX_RGBA,
		GLX_DOUBLEBUFFER,
		GLX_DEPTH_SIZE, 16,
		GLX_STENCIL_SIZE, 8,
		GLX_RED_SIZE, 8,
		GLX_GREEN_SIZE, 8,
		GLX_BLUE_SIZE, 8,
		None
	};
	static const unsigned values[5] = { 0x00, 0x5a, 0xa5, 0xfe, 0xff };
	Display *dpy;
	XVisualInfo *vi;
	GLXContext ctx;
	XSetWindowAttributes swa;
	Window win;
	const char *renderer;
	GLint stencil_bits = 0;
	unsigned i, j;
	int native;

	dpy = XOpenDisplay(NULL);
	if (!dpy) {
		fprintf(stderr, "glwcstencil: cannot open DISPLAY (X must be up)\n");
		return 1;
	}
	W = (unsigned)DisplayWidth(dpy, DefaultScreen(dpy));
	H = (unsigned)DisplayHeight(dpy, DefaultScreen(dpy));

	vi = glXChooseVisual(dpy, DefaultScreen(dpy), attribs);
	if (!vi) {
		fprintf(stderr, "glwcstencil: no double-buffered RGBA visual "
				"with an 8-bit stencil\n");
		return 1;
	}
	ctx = glXCreateContext(dpy, vi, NULL, True);
	if (!ctx) {
		fprintf(stderr, "glwcstencil: glXCreateContext failed\n");
		return 1;
	}
	memset(&swa, 0, sizeof(swa));
	swa.colormap = XCreateColormap(dpy, RootWindow(dpy, vi->screen),
				       vi->visual, AllocNone);
	swa.event_mask = ExposureMask | StructureNotifyMask;
	win = XCreateWindow(dpy, RootWindow(dpy, vi->screen), 0, 0, W, H, 0,
			    vi->depth, InputOutput, vi->visual,
			    CWColormap | CWEventMask, &swa);
	XStoreName(dpy, win, "glwcstencil");
	XMapWindow(dpy, win);
	XSync(dpy, False);
	if (!glXMakeCurrent(dpy, win, ctx)) {
		fprintf(stderr, "glwcstencil: glXMakeCurrent failed\n");
		return 1;
	}

	renderer = (const char *)glGetString(GL_RENDERER);
	glGetIntegerv(GL_STENCIL_BITS, &stencil_bits);
	printf("GL_RENDERER  : %s\n", renderer ? renderer : "(null)");
	printf("window       : %ux%u\n", W, H);
	printf("GL_STENCIL_BITS: %d\n", stencil_bits);
	native = renderer && strstr(renderer, "native draw submission") != NULL;
	check(native, "the native draw path is installed");
	check(stencil_bits == 8, "the visual really has an 8-bit stencil buffer");
	if (!native || stencil_bits != 8) {
		printf("== FAIL: not measuring the hardware; run under meson "
		       "devenv with WILDCAT_NATIVE=1 ==\n");
		return 1;
	}

	glViewport(0, 0, (GLsizei)W, (GLsizei)H);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glDisable(GL_BLEND);
	glShadeModel(GL_FLAT);
	/* Depth ALWAYS with the test on, so the ZPASS arm is the one that fires
	 * by construction rather than by assumption about the disabled case. */
	glEnable(GL_DEPTH_TEST);
	glDepthFunc(GL_ALWAYS);

	/* --- A. the clear and the readback, checking each other ----------- */
	printf("\n-- A. glClear(GL_STENCIL) vs glReadPixels(GL_STENCIL_INDEX) --\n");
	for (i = 0; i < 5; i++) {
		unsigned got;
		char label[128];

		glStencilMask(0xff);
		glClearStencil((GLint)values[i]);
		glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT |
			GL_STENCIL_BUFFER_BIT);
		glFinish();
		got = read_stencil_centre();
		snprintf(label, sizeof(label),
			 "clear to 0x%02x reads back 0x%02x", values[i], got);
		check(got == values[i], label);
	}
	if (failures) {
		printf("== FAIL: the clear and the readback disagree; nothing "
		       "below can be trusted ==\n");
		return 1;
	}

	/* A masked clear must leave the protected bits alone. */
	glStencilMask(0xff);
	glClearStencil(0xff);
	glClear(GL_STENCIL_BUFFER_BIT);
	glStencilMask(0x0f);
	glClearStencil(0x00);
	glClear(GL_STENCIL_BUFFER_BIT);
	glFinish();
	{
		unsigned got = read_stencil_centre();
		char label[128];

		snprintf(label, sizeof(label),
			 "a clear through glStencilMask(0x0f) leaves 0x%02x "
			 "(want 0xf0)", got);
		check(got == 0xf0, label);
	}
	glStencilMask(0xff);

	/* --- B. the eight comparisons ------------------------------------- */
	printf("\n-- B. the comparison functions --\n");
	glEnable(GL_STENCIL_TEST);
	glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
	for (i = 0; i < 8; i++) {
		for (j = 0; j < 3; j++) {
			static const unsigned probe[3] = { 0x00, 0x5a, 0xff };
			const unsigned ref = 0x5a;
			int want = compare_passes(i, ref, probe[j]);
			unsigned got;
			char label[176];

			glClearStencil((GLint)probe[j]);
			glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
			glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT |
				GL_STENCIL_BUFFER_BIT);
			glStencilFunc(funcs[i], (GLint)ref, 0xff);
			full_quad();
			glFinish();
			got = read_red_centre();
			snprintf(label, sizeof(label),
				 "%-12s ref 0x%02x vs 0x%02x -> %-9s, GL says %s",
				 func_names[i], ref, probe[j],
				 got > 0x7f ? "drew" : "discarded",
				 want ? "drew" : "discarded");
			check((got > 0x7f) == (want != 0), label);
			glXSwapBuffers(dpy, win);
		}
	}

	/* --- C. the eight operations -------------------------------------- */
	printf("\n-- C. the stencil operations (ZPASS) --\n");
	glStencilFunc(GL_ALWAYS, 0x3c, 0xff);
	for (i = 0; i < 8; i++) {
		for (j = 0; j < 5; j++) {
			unsigned want = op_apply(i, values[j], 0x3c);
			unsigned got;
			char label[176];

			glClearStencil((GLint)values[j]);
			glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
			glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT |
				GL_STENCIL_BUFFER_BIT);
			glStencilOp(GL_KEEP, GL_KEEP, sops[i]);
			full_quad();
			glFinish();
			got = read_stencil_centre();
			snprintf(label, sizeof(label),
				 "%-13s 0x%02x -> 0x%02x, GL says 0x%02x",
				 sop_names[i], values[j], got, want);
			check(got == want, label);
			glXSwapBuffers(dpy, win);
		}
	}

	/* The FAIL arm, and the write mask. */
	printf("\n-- D. the FAIL arm and glStencilMask --\n");
	glClearStencil(0x5a);
	glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT |
		GL_STENCIL_BUFFER_BIT);
	glStencilFunc(GL_NEVER, 0x3c, 0xff);
	glStencilOp(GL_REPLACE, GL_KEEP, GL_ZERO);
	full_quad();
	glFinish();
	{
		unsigned got = read_stencil_centre();
		char label[128];

		snprintf(label, sizeof(label),
			 "a failing comparison runs the FAIL op: 0x%02x "
			 "(want 0x3c, ZPASS would give 0x00)", got);
		check(got == 0x3c, label);
	}

	glClearStencil(0xa5);
	glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT |
		GL_STENCIL_BUFFER_BIT);
	glStencilFunc(GL_ALWAYS, 0x33, 0xff);
	glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
	glStencilMask(0x0f);
	full_quad();
	glFinish();
	{
		unsigned got = read_stencil_centre();
		char label[128];

		snprintf(label, sizeof(label),
			 "REPLACE 0x33 through glStencilMask(0x0f) over 0xa5 "
			 "-> 0x%02x (want 0xa3)", got);
		check(got == 0xa3, label);
	}
	glStencilMask(0xff);

	/* The value mask applies to both sides of the comparison. */
	glClearStencil(0xf5);
	glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT |
		GL_STENCIL_BUFFER_BIT);
	glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
	glStencilFunc(GL_EQUAL, 0xff, 0xf0);
	full_quad();
	glFinish();
	check(read_red_centre() > 0x7f,
	      "GL_EQUAL under value mask 0xf0 matches 0xff against 0xf5");
	glClear(GL_COLOR_BUFFER_BIT);
	glStencilFunc(GL_EQUAL, 0xff, 0xff);
	full_quad();
	glFinish();
	check(read_red_centre() <= 0x7f,
	      "the same comparison under value mask 0xff does not match");

	/* A clear to 0.75 must compare EQUAL to a fragment at window z=0.75.
	 * The old exact clear word differed from the float32 geometry word by
	 * 0x40 and forced this combined stencil/depth draw to software. */
	printf("\n-- D. depth EQUAL after a depth/stencil clear --\n");
	glDepthMask(GL_TRUE);
	glClearDepth(0.75);
	glClearStencil(0x5a);
	glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT |
		GL_STENCIL_BUFFER_BIT);
	glEnable(GL_STENCIL_TEST);
	glEnable(GL_DEPTH_TEST);
	glDepthFunc(GL_EQUAL);
	glStencilMask(0xff);
	glStencilFunc(GL_EQUAL, 0x5a, 0xff);
	glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
	glColor3f(1.0f, 0.0f, 0.0f);
	full_quad_at_z(0.5f);
	glFinish();
	check(read_red_centre() > 0x7f,
	      "0.75 depth EQUAL with stencil passes after a 0.75 clear");
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_STENCIL_TEST);
	printf(failures ? "\n== FAIL: %d failure(s) ==\n"
			: "\n== PASS: %d failure(s) ==\n", failures);
	glXMakeCurrent(dpy, None, NULL);
	glXDestroyContext(dpy, ctx);
	XDestroyWindow(dpy, win);
	XFree(vi);
	XCloseDisplay(dpy);
	return failures ? 1 : 0;
}
