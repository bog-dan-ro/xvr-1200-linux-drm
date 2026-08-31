// SPDX-License-Identifier: MIT
/*
 * glwcwindow -- windowed single-visual GL: do draws, reads and the
 * window-system copy agree, at the one position that ever broke?
 *
 * The C4 defect class (findings/phase8_go_wild/GL13_C4_window_fix_2026-08-31.md):
 * a single-buffered client's front flush makes the DRI loader copy the
 * client's OWN buffer into the window, X paints it at the WINDOW'S POSITION
 * on the glass this driver renders to, and that buffer was only ever as
 * fresh as the last readback fill.  A window at (0,0) -- where piglit
 * creates every window -- sits exactly on the top-left render band, so the
 * copy painted zeros, then one-materialization-old pixels, over just-drawn
 * content, and every read came back one clear behind.  A window elsewhere
 * failed the same way in its own rectangle, where nothing ever read.
 *
 * The fix freshens the drawable's resource from the render target before
 * every window-system copy (wildcat_flush_resource) and serves reads of the
 * unbound sibling attachment while the device draws single-buffered.  The
 * ALPHA plane stays a casualty of the copy itself (X preserves its shadow's
 * zero fourth byte), so this probe asserts RGB only -- see phase A.
 *
 * This probe replays the failure shape at BOTH positions with per-phase
 * UNIQUE colours (derived from the pid), so a stale or one-behind read can
 * never false-pass against an earlier run -- the C4 triage's own
 * instrument lesson.  Phase A is clear-only (no draw may intervene: this is
 * the arm that read X's stale bytes); phase B adds an engine quad.
 *
 * Build and run on the blade (X must be UP):
 *   gcc -O2 -Wall -Wextra -std=c99 -o glwcwindow glwcwindow.c -lGL -lX11 -lm
 *   cd /root/mesa && meson devenv -C b-wildcat \
 *      env WILDCAT_NATIVE=1 DISPLAY=:1 /root/wildcat/probe/glwcwindow
 */
#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define TOL	8
#define WSZ	160

static int failures;

static void check(int ok, const char *what)
{
	printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what);
	if (!ok)
		failures++;
}

static int near3(const unsigned char *p, const unsigned char *w)
{
	return abs((int)p[0] - w[0]) <= TOL &&
	       abs((int)p[1] - w[1]) <= TOL &&
	       abs((int)p[2] - w[2]) <= TOL;
}

static void read_check(const char *what, int x, int y,
		       const unsigned char *want, int want_alpha)
{
	unsigned char p[4] = {1, 2, 3, 4};
	char msg[128];

	glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, p);
	snprintf(msg, sizeof(msg),
		 "%s (%d,%d): got %u/%u/%u/%u want %u/%u/%u/%d",
		 what, x, y, p[0], p[1], p[2], p[3],
		 want[0], want[1], want[2], want_alpha);
	check(near3(p, want) &&
	      (want_alpha < 0 || abs((int)p[3] - want_alpha) <= TOL), msg);
}

static void run_position(Display *dpy, XVisualInfo *vi, int px, int py,
			 unsigned seed)
{
	XSetWindowAttributes swa;
	GLXContext ctx;
	Window win;
	unsigned char ca[3], cb[3], cq[3];
	char what[64];
	int i;

	/* Per-phase unique colours; 32..223 keeps them clear of clamp. */
	for (i = 0; i < 3; i++) {
		ca[i] = 32 + (seed * (13 + i * 7)) % 192;
		cb[i] = 32 + (seed * (29 + i * 11)) % 192;
		cq[i] = 32 + (seed * (53 + i * 17)) % 192;
	}
	printf("-- window at %d,%d --\n", px, py);

	ctx = glXCreateContext(dpy, vi, NULL, True);
	memset(&swa, 0, sizeof(swa));
	swa.colormap = XCreateColormap(dpy, RootWindow(dpy, vi->screen),
				       vi->visual, AllocNone);
	/* Piglit's ingredients: a black background pixel and an expose wait
	 * were measurably irrelevant -- position was the whole story -- so
	 * keep the window minimal. */
	win = XCreateWindow(dpy, RootWindow(dpy, vi->screen), px, py,
			    WSZ, WSZ, 0, vi->depth, InputOutput, vi->visual,
			    CWColormap, &swa);
	XMapWindow(dpy, win);
	XSync(dpy, False);
	if (!ctx || !glXMakeCurrent(dpy, win, ctx)) {
		check(0, "context/window creation");
		return;
	}
	glViewport(0, 0, WSZ, WSZ);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrtho(0, WSZ, 0, WSZ, -1, 1);

	/* Phase A: clear-only.  The read must be THIS clear.  RGB only: the
	 * windowed alpha plane is real (fbconfigs carry alpha 8) but a
	 * single-buffered front flush makes X copy the drawable into the
	 * window and X's copy preserves its shadow's zero fourth byte, so
	 * glass alpha dies wherever the copy lands -- the known C4 residual
	 * (gl-1.0-polygon-line-aa is its piglit witness; the fix is an
	 * alpha-preserving DDX upload, not this probe looking away). */
	glClearColor(ca[0] / 255.0f, ca[1] / 255.0f, ca[2] / 255.0f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	glFinish();
	snprintf(what, sizeof(what), "A clear-only");
	read_check(what, 80, 80, ca, -1);

	/* Phase B: clear + engine quad. */
	glClearColor(cb[0] / 255.0f, cb[1] / 255.0f, cb[2] / 255.0f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	glColor3f(cq[0] / 255.0f, cq[1] / 255.0f, cq[2] / 255.0f);
	glRecti(0, 0, 80, 80);
	glFinish();
	read_check("B quad", 40, 40, cq, -1);
	read_check("B clear", 120, 120, cb, -1);

	glXMakeCurrent(dpy, None, NULL);
	glXDestroyContext(dpy, ctx);
	XDestroyWindow(dpy, win);
	XSync(dpy, False);
}

int main(void)
{
	int sattr[] = { GLX_RGBA, GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8,
			GLX_BLUE_SIZE, 8, None };
	Display *dpy = XOpenDisplay(NULL);
	XVisualInfo *vi;
	GLXContext probe_ctx;
	Window probe_win;
	XSetWindowAttributes swa;
	const char *renderer;
	unsigned seed = (unsigned)getpid() | 1u;

	if (!dpy) {
		fprintf(stderr, "no display\n");
		return 2;
	}
	vi = glXChooseVisual(dpy, DefaultScreen(dpy), sattr);
	if (!vi) {
		fprintf(stderr, "no single-buffered visual\n");
		return 2;
	}

	/* The renderer gate every pixel probe carries: correct pixels alone
	 * cannot tell the native path from softpipe. */
	probe_ctx = glXCreateContext(dpy, vi, NULL, True);
	memset(&swa, 0, sizeof(swa));
	swa.colormap = XCreateColormap(dpy, RootWindow(dpy, vi->screen),
				       vi->visual, AllocNone);
	probe_win = XCreateWindow(dpy, RootWindow(dpy, vi->screen), 400, 400,
				  32, 32, 0, vi->depth, InputOutput,
				  vi->visual, CWColormap, &swa);
	XMapWindow(dpy, probe_win);
	XSync(dpy, False);
	if (!probe_ctx || !glXMakeCurrent(dpy, probe_win, probe_ctx))
		return 2;
	renderer = (const char *)glGetString(GL_RENDERER);
	printf("GL_RENDERER: %s\n", renderer ? renderer : "(null)");
	check(renderer && strstr(renderer, "native draw submission"),
	      "the native draw path is installed");
	glXMakeCurrent(dpy, None, NULL);
	glXDestroyContext(dpy, probe_ctx);
	XDestroyWindow(dpy, probe_win);
	XSync(dpy, False);

	/* (0,0) is piglit's position and the one that broke; (200,300) is
	 * the control that always worked -- both must hold. */
	run_position(dpy, vi, 0, 0, seed);
	run_position(dpy, vi, 200, 300, seed + 7);

	printf("== %s: %d failure(s) ==\n", failures ? "FAIL" : "PASS",
	       failures);
	return failures ? 1 : 0;
}
