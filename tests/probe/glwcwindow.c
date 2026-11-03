// SPDX-License-Identifier: MIT
/*
 * glwcwindow -- windowed single-visual GL: do draws, reads and the
 * window-system copy agree, at the one position that ever broke?
 *
 * The windowed-read defect class (docs/12-buffers-and-presentation.md section 12.5):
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
 * unbound sibling attachment while the device draws single-buffered.  Since
 * ABI 1.46 the kernel's 2D writes mask to RGB (the alpha plane belongs to
 * GL), so phase A also asserts the cleared ALPHA survives the copy.
 *
 * This probe replays the failure shape at BOTH positions with per-phase
 * UNIQUE colours (derived from the pid), so a stale or one-behind read can
 * never false-pass against an earlier run -- the triage's own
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
#include <X11/Xutil.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define TOL	8
#define WSZ	160

static int failures;

static void x_check(Display *dpy, Window win, XVisualInfo *vi,
		    int x, int y, const unsigned char want[3]);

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

static void x_check(Display *dpy, Window win, XVisualInfo *vi,
		    int x, int y, const unsigned char want[3])
{
	XImage *image = XGetImage(dpy, win, x, y, 1, 1, AllPlanes, ZPixmap);
	unsigned long masks[3] = {vi->red_mask, vi->green_mask, vi->blue_mask};
	unsigned char got[3] = {0};
	unsigned i;
	char message[160];

	if (image) {
		unsigned long pixel = XGetPixel(image, 0, 0);

		for (i = 0; i < 3; i++) {
			unsigned shift = 0;
			unsigned long mask = masks[i];

			while (mask && !(mask & 1)) {
				mask >>= 1;
				shift++;
			}
			got[i] = mask ? ((pixel >> shift) & mask) * 255 / mask : 0;
		}
		XDestroyImage(image);
	}
	snprintf(message, sizeof(message), "X window pixel (%d,%d): %u/%u/%u want %u/%u/%u",
		 x, y, got[0], got[1], got[2], want[0], want[1], want[2]);
	check(image && near3(got, want), message);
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

	/* Phase A: clear-only, ALPHA ASSERTED.  The windowed alpha plane is
	 * real (fbconfigs carry alpha 8) and since ABI 1.46 every 2D write --
	 * the KMS damage flush the front-flush copy lands as included --
	 * masks to RGB, so the cleared alpha must survive the copy round
	 * trip.  This is the kernel planemask's canary; before 1.46 the copy
	 * zeroed it (gl-1.0-polygon-line-aa was the piglit witness). */
	glClearColor(ca[0] / 255.0f, ca[1] / 255.0f, ca[2] / 255.0f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	glFinish();
	snprintf(what, sizeof(what), "A clear-only");
	read_check(what, 80, 80, ca, 255);
	x_check(dpy, win, vi, 80, WSZ - 1 - 80, ca);

	/* Phase B: clear + engine quad. */
	glClearColor(cb[0] / 255.0f, cb[1] / 255.0f, cb[2] / 255.0f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	glColor3f(cq[0] / 255.0f, cq[1] / 255.0f, cq[2] / 255.0f);
	glRecti(0, 0, 80, 80);
	glFinish();
	read_check("B quad", 40, 40, cq, -1);
	read_check("B clear", 120, 120, cb, -1);
	x_check(dpy, win, vi, 40, WSZ - 1 - 40, cq);
	x_check(dpy, win, vi, 120, WSZ - 1 - 120, cb);

	/* Leave persistent client state armed when X composes the next snapshot.
	 * Neither NOOP nor an empty stipple changes GL's pixels; X must still copy
	 * those pixels in full instead of inheriting either operation. */
	{
		unsigned char empty[128] = {0};

		glPolygonStipple(empty);
		glEnable(GL_POLYGON_STIPPLE);
		glLogicOp(GL_NOOP);
		glEnable(GL_COLOR_LOGIC_OP);
		glRecti(0, 0, WSZ, WSZ);
		glFinish();
		x_check(dpy, win, vi, 40, WSZ - 1 - 40, cq);
		x_check(dpy, win, vi, 120, WSZ - 1 - 120, cb);
	}

	glDisable(GL_POLYGON_STIPPLE);
	glDisable(GL_COLOR_LOGIC_OP);
	glClearColor(cq[0] / 255.f, cq[1] / 255.f, cq[2] / 255.f, 1.f);
	glClear(GL_COLOR_BUFFER_BIT);
	glFinish();
	/* Move a fresh native frame without another GL draw or X read first. */
	XMoveWindow(dpy, win, px + 30, py + 20);
	XSync(dpy, False);
	x_check(dpy, win, vi, 80, 80, cq);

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
	const char *native = getenv("WILDCAT_NATIVE");
	int software = native && !strcmp(native, "0");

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
	check(renderer && (software ? !strstr(renderer, "native draw submission") :
				    !!strstr(renderer, "native draw submission")),
	      software ? "explicit software control" : "the native draw path is installed");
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
