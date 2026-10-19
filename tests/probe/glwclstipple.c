// SPDX-License-Identifier: MIT
/*
 * glwclstipple -- GL line stipple on independent GL_LINES, drawn by the
 * Cougar's own stipple instead of the draw module's stage.
 *
 * GL restarts the stipple counter at the start of every independent segment
 * (GL_LINES) and only at glBegin for a strip or a loop.  The draw module cuts
 * every stippled line into its "on" runs on the CPU; the Cougar can carry the
 * pattern itself (CG_LNCTRL's 0x40000f00 enable, the factor in bits [20:13],
 * the pattern in CG_LNSTPAT -- __C3ValidateRasterizationRegisters@00102f30),
 * but a native GL_LINES packet is several segments in one primitive, so the
 * question is whether the hardware restarts the counter per segment.
 *
 * Each arm draws horizontal segments on pixel centres, pattern 0x00ff (eight
 * pixels on, eight off, the low bit first), reads the row, and compares it
 * pixel by pixel with GL's rule.  The first segment is 12 pixels long, so a
 * counter that carried on into the second segment would start it 12 pixels
 * into the pattern -- in an "off" run -- instead of at an "on" one.
 *
 * Arms (GLWCLSTIPPLE_ARM=, default all):
 *   lines    two GL_LINES segments, factor 1
 *   factor   the same, factor 2 (sixteen on, sixteen off)
 *   strip    a two-segment GL_LINE_STRIP: the counter continues across the
 *            joint (the draw module serves strips either way)
 *
 * Build and run on the blade (X must be UP):
 *   gcc -O2 -Wall -Wextra -std=c99 -o glwclstipple glwclstipple.c -lGL -lX11
 *   /root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 DISPLAY=:1 \
 *      /root/wildcat/probe/glwclstipple
 */
#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
static unsigned W, H;

static void check(int ok, const char *what)
{
	printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what);
	if (!ok)
		failures++;
}

/*
 * Read pixels x0..x0+n-1 of row y and compare each with GL's stipple rule for
 * a segment that starts at x0 with the counter at `phase` (in pixels).
 */
static void expect_run(unsigned x0, unsigned n, unsigned y, unsigned phase,
		       unsigned factor, unsigned pattern, const char *what)
{
	unsigned char row[4 * 64];
	char got[65], want[65], label[256];
	unsigned i, bad = 0;

	glReadPixels((GLint)x0, (GLint)y, (GLsizei)n, 1, GL_RGBA,
		     GL_UNSIGNED_BYTE, row);
	for (i = 0; i < n; i++) {
		unsigned bit = ((phase + i) / factor) % 16u;
		int on = (pattern >> bit) & 1u;
		int lit = row[4 * i + 1] > 128;

		got[i] = lit ? '#' : '.';
		want[i] = on ? '#' : '.';
		if (lit != on)
			bad++;
	}
	got[n] = want[n] = '\0';
	printf("    %s\n      got  %s\n      want %s\n", what, got, want);
	snprintf(label, sizeof(label), "%s: %u of %u pixels follow GL's rule",
		 what, n - bad, n);
	check(bad == 0, label);
}

static void hline(float x0, float x1, float y)
{
	glVertex2f(x0, y);
	glVertex2f(x1, y);
}

int main(void)
{
	static int attribs[] = {
		GLX_RGBA, GLX_DOUBLEBUFFER,
		GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8, None
	};
	static const char *const names[] = { "lines", "factor", "strip" };
	const unsigned narms = sizeof(names) / sizeof(names[0]);
	Display *dpy;
	XVisualInfo *vi;
	GLXContext ctx;
	XSetWindowAttributes swa;
	Window win;
	const char *renderer, *arm;
	unsigned a, arm_first = 0, arm_end = narms;
	int native;

	arm = getenv("GLWCLSTIPPLE_ARM");
	if (arm && *arm && strcmp(arm, "all")) {
		for (a = 0; a < narms; a++)
			if (!strcmp(arm, names[a]))
				break;
		if (a == narms) {
			fprintf(stderr, "GLWCLSTIPPLE_ARM must be lines, factor, "
					"strip or all\n");
			return 2;
		}
		arm_first = a;
		arm_end = a + 1;
	}

	dpy = XOpenDisplay(NULL);
	if (!dpy) {
		fprintf(stderr, "glwclstipple: cannot open DISPLAY (X must be up)\n");
		return 1;
	}
	W = (unsigned)DisplayWidth(dpy, DefaultScreen(dpy));
	H = (unsigned)DisplayHeight(dpy, DefaultScreen(dpy));
	vi = glXChooseVisual(dpy, DefaultScreen(dpy), attribs);
	if (!vi) {
		fprintf(stderr, "glwclstipple: no double-buffered RGBA visual\n");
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
	XStoreName(dpy, win, "glwclstipple");
	XMapWindow(dpy, win);
	XSync(dpy, False);
	if (!ctx || !glXMakeCurrent(dpy, win, ctx)) {
		fprintf(stderr, "glwclstipple: context/make-current failed\n");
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
	glOrtho(0.0, (double)W, 0.0, (double)H, -1.0, 1.0);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glDisable(GL_DEPTH_TEST);
	glEnable(GL_LINE_STIPPLE);
	glColor3f(0.0f, 1.0f, 0.0f);

	for (a = arm_first; a < arm_end; a++) {
		const char *n = names[a];
		const unsigned factor = !strcmp(n, "factor") ? 2u : 1u;

		printf("\n-- %s arm --\n", n);
		glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT);
		glLineStipple((GLint)factor, 0x00ff);
		if (!strcmp(n, "strip")) {
			/* 12 pixels, then on from the joint for 32: the
			 * counter carries the 12 across. */
			glBegin(GL_LINE_STRIP);
			glVertex2f(100.5f, 300.5f);
			glVertex2f(112.5f, 300.5f);
			glVertex2f(144.5f, 300.5f);
			glEnd();
			glFinish();
			expect_run(100, 44, 300, 0, 1, 0x00ff,
				   "strip, 12 + 32 pixels, one counter");
		} else {
			glBegin(GL_LINES);
			hline(100.5f, 112.5f, 300.5f);
			hline(200.5f, 248.5f, 300.5f);
			glEnd();
			glFinish();
			expect_run(100, 12, 300, 0, factor, 0x00ff,
				   "segment A, 12 pixels");
			expect_run(200, 48, 300, 0, factor, 0x00ff,
				   "segment B, 48 pixels, counter restarted");
		}
		glXSwapBuffers(dpy, win);
	}
	check(glGetError() == GL_NO_ERROR, "no GL error");

	glXMakeCurrent(dpy, None, NULL);
	glXDestroyContext(dpy, ctx);
	XDestroyWindow(dpy, win);
	XCloseDisplay(dpy);
	printf("\n== %s (%d failure%s) ==\n", failures ? "FAIL" : "PASS",
	       failures, failures == 1 ? "" : "s");
	return failures ? 1 : 0;
}
