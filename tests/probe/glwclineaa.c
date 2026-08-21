// SPDX-License-Identifier: MIT
/*
 * REPURPOSED.  This began as an antialiased-line coverage instrument and turned
 * into the reproducer for a different bug: on a full-screen single-buffered GLX
 * window, neither the glClear nor any draw reaches the buffer glReadPixels
 * reads, while the same geometry through a piglit -fbo framebuffer works.
 *
 * Run it and every arm prints zeros -- including the SANITY filled quad and the
 * aliased line, neither of which can legitimately be zero -- while the
 * whole-column scan shows the same static band at rows 379..386 in every arm,
 * unchanged by any draw.  The readback is NOT the liar: the trace shows
 * "read back 1x7 at 512,743", the correct top-origin translation of GL row 18
 * of 768, and readback_engine=0 (the CPU aperture path) agrees with the engine
 * path.  The driver reports success throughout: batches submitted, no drops, no
 * DRAW rejection.
 *
 * gl-1.0-polygon-line-aa fails with exactly this signature, so it is probably
 * one cause and two symptoms.  See
 * findings/profile/line_aa_quality_2026-08-21.md section 6.
 *
 * The AA-line measurement it was written for lives in
 * tests/piglit/wc-line-smooth-profile.c instead, hosted inside piglit because
 * piglit already owns the FBO, the ortho projection and the visual the failing
 * tests use.  The original question and the reasoning are kept below because
 * they are still what this file draws.
 *
 * ---------------------------------------------------------------------------
 *
 * What coverage does a GL_LINE_SMOOTH line actually produce on this hardware?
 *
 * line-smooth-coverage and line-smooth-stipple both fail by the same ratio --
 * they want 127 and observe 80 and 79 -- and the arithmetic alone cannot say
 * why.  The test accumulates many SHORT segments with glBlendFunc(GL_SRC_ALPHA,
 * GL_ONE) and asserts the total coverage of a pixel is exactly 1.0, so there
 * are two independent things it could be measuring:
 *
 *   A  the per-row coverage PROFILE of one long line is wrong -- the hardware's
 *      antialiasing filter is not the box the test assumes, or LineWidth is not
 *      reaching it;
 *   B  the profile is right but SPLITTING a line into short segments loses
 *      coverage -- each fragment of a 0.25-pixel segment is quantised, or a
 *      short line gets an end cap the test does not expect.
 *
 * Phase A draws ONE full-width line per width and prints the profile.  Phase B
 * draws the same geometry as N short segments and prints it again.  If A is
 * already wrong the fault is the filter; if A is right and B is not, it is the
 * splitting; if both are wrong the two effects are separable by comparing them.
 *
 * A row of a width-3 line centred on a pixel centre must come out fully
 * covered, so the reference answer for both phases is the same and is not a
 * matter of opinion: 0.5 grey accumulated once, i.e. 127 or 128.
 *
 * Full-screen window on purpose: wildcat_readback_plan() serves glReadPixels
 * from the hardware only while the framebuffer maps pixel-exactly onto the
 * scanout, and a smaller window would silently return software content and
 * measure nothing.  The renderer string is asserted for the same reason.
 *
 * Build and run on the blade:
 *   cc -O2 -Wall -Wextra -o glwclineaa glwclineaa.c -lGL -lX11 -lm
 *   cd /root/mesa && meson devenv -C b-wildcat \
 *      env WILDCAT_NATIVE=1 DISPLAY=:1 /root/wildcat/glwclineaa
 */
#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static Display *dpy;
static Window win;
static unsigned W, H;

/* One row band per probe: rows BASE-2 .. BASE+4 of column x. */
#define BASE	20
#define ROWS	7

static void read_profile(unsigned x, unsigned char out[ROWS][4])
{
	glReadPixels((GLint)x, BASE - 2, 1, ROWS, GL_RGBA,
		     GL_UNSIGNED_BYTE, out);
}

static void draw_line(float width, float y, float x0, float x1, float seg)
{
	glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	glColor4f(0.5f, 0.5f, 0.5f, 1.0f);
	glEnable(GL_LINE_SMOOTH);
	glEnable(GL_BLEND);
	glBlendFunc(GL_SRC_ALPHA, GL_ONE);
	glLineWidth(width);
	if (seg <= 0.0f) {
		glBegin(GL_LINES);
		glVertex2f(x0, y);
		glVertex2f(x1, y);
		glEnd();
	} else {
		float x;

		for (x = x0; x < x1; x += seg) {
			glBegin(GL_LINES);
			glVertex2f(x, y);
			glVertex2f(x + seg, y);
			glEnd();
		}
	}
	glFinish();
}

/*
 * Where did anything land at all?  Reports every non-zero row of one column
 * over the whole height, so a draw that went somewhere unexpected is visible
 * instead of reading as "nothing was drawn".
 */
static void scan_column(unsigned x, const char *what)
{
	unsigned char *col = malloc((size_t)H * 4);
	unsigned y, first = H, last = 0, peak = 0, peaky = 0;

	if (!col)
		return;
	glReadPixels((GLint)x, 0, 1, (GLsizei)H, GL_RGBA, GL_UNSIGNED_BYTE,
		     col);
	for (y = 0; y < H; y++) {
		unsigned v = col[y * 4];

		if (!v)
			continue;
		if (y < first)
			first = y;
		last = y;
		if (v > peak) { peak = v; peaky = y; }
	}
	if (first > last)
		printf("      scan(%s): the whole column is zero\n", what);
	else
		printf("      scan(%s): non-zero rows %u..%u, peak %u at row %u\n",
		       what, first, last, peak, peaky);
	free(col);
}

static void report(const char *what, unsigned char p[ROWS][4])
{
	int i, sum = 0;

	printf("  %-34s", what);
	for (i = 0; i < ROWS; i++) {
		printf(" %3u", p[i][0]);
		sum += p[i][0];
	}
	printf("   sum %4d (%.3f of one 0.5 grey)\n", sum, sum / 127.5);
}

int main(void)
{
	static int attribs[] = { GLX_RGBA, GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8,
				 GLX_BLUE_SIZE, 8, None };
	XVisualInfo *vi;
	GLXContext ctx;
	XSetWindowAttributes swa;
	const char *renderer;
	unsigned char prof[ROWS][4];
	const float widths[] = { 1.0f, 2.0f, 3.0f };
	unsigned i;

	dpy = XOpenDisplay(NULL);
	if (!dpy) { fprintf(stderr, "cannot open display\n"); return 1; }
	W = (unsigned)DisplayWidth(dpy, DefaultScreen(dpy));
	H = (unsigned)DisplayHeight(dpy, DefaultScreen(dpy));
	vi = glXChooseVisual(dpy, DefaultScreen(dpy), attribs);
	if (!vi) { fprintf(stderr, "no matching GLX visual\n"); return 1; }
	ctx = glXCreateContext(dpy, vi, NULL, True);
	if (!ctx) { fprintf(stderr, "glXCreateContext failed\n"); return 1; }
	memset(&swa, 0, sizeof(swa));
	swa.colormap = XCreateColormap(dpy, RootWindow(dpy, vi->screen),
				       vi->visual, AllocNone);
	win = XCreateWindow(dpy, RootWindow(dpy, vi->screen), 0, 0, W, H, 0,
			    vi->depth, InputOutput, vi->visual,
			    CWColormap, &swa);
	XMapWindow(dpy, win);
	if (!glXMakeCurrent(dpy, win, ctx)) {
		fprintf(stderr, "glXMakeCurrent failed\n");
		return 1;
	}

	renderer = (const char *)glGetString(GL_RENDERER);
	printf("GL_RENDERER: %s\n", renderer ? renderer : "(null)");
	if (!renderer || !strstr(renderer, "Wildcat")) {
		fprintf(stderr, "REFUSED: not the wildcat driver -- run inside "
				"the Mesa devenv\n");
		return 1;
	}
	printf("window %ux%u, rows %d..%d of column %u, red channel\n\n",
	       W, H, BASE - 2, BASE + 4, W / 2);

	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrtho(0.0, (double)W, 0.0, (double)H, -1.0, 1.0);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();

	/*
	 * SANITY FIRST.  A filled quad covering the same rows, no blending, no
	 * smoothing: if this does not read back the draw colour then nothing
	 * below is a measurement of line antialiasing, it is a measurement of a
	 * broken probe.  The first version of this file printed seven zeros for
	 * every arm INCLUDING its aliased control, and without this quad there
	 * was no way to tell a hardware answer from a misplaced read.
	 */
	glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	glDisable(GL_BLEND);
	glDisable(GL_LINE_SMOOTH);
	glColor4f(0.5f, 0.5f, 0.5f, 1.0f);
	glBegin(GL_QUADS);
	glVertex2f(0.0f, BASE - 1.0f);
	glVertex2f((float)W, BASE - 1.0f);
	glVertex2f((float)W, BASE + 2.0f);
	glVertex2f(0.0f, BASE + 2.0f);
	glEnd();
	glFinish();
	read_profile(W / 2, prof);
	report("SANITY: filled quad rows 19..21", prof);
	scan_column(W / 2, "quad");
	putchar('\n');

	puts("PHASE A -- one line across the whole width");
	for (i = 0; i < sizeof(widths) / sizeof(widths[0]); i++) {
		char label[64];

		draw_line(widths[i], BASE + 0.5f, 0.0f, (float)W, 0.0f);
		read_profile(W / 2, prof);
		snprintf(label, sizeof(label), "width %.0f, y=%d.5",
			 widths[i], BASE);
		report(label, prof);
		scan_column(W / 2, label);
	}

	puts("\nPHASE B -- the same geometry as short segments");
	{
		const float segs[] = { 0.25f, 0.5f, 1.0f, 2.0f };

		for (i = 0; i < sizeof(segs) / sizeof(segs[0]); i++) {
			char label[64];

			draw_line(3.0f, BASE + 0.5f, 0.0f, (float)W, segs[i]);
			read_profile(W / 2, prof);
			snprintf(label, sizeof(label),
				 "width 3, segments of %.2f", segs[i]);
			report(label, prof);
			scan_column(W / 2, label);
		}
	}

	puts("\nCONTROL -- no LINE_SMOOTH, one line (coverage must be all-or-nothing)");
	glDisable(GL_LINE_SMOOTH);
	glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	glColor4f(0.5f, 0.5f, 0.5f, 1.0f);
	glDisable(GL_BLEND);
	glLineWidth(3.0f);
	glBegin(GL_LINES);
	glVertex2f(0.0f, BASE + 0.5f);
	glVertex2f((float)W, BASE + 0.5f);
	glEnd();
	glFinish();
	read_profile(W / 2, prof);
	report("width 3, aliased, no blend", prof);
	scan_column(W / 2, "aliased");

	glXMakeCurrent(dpy, None, NULL);
	glXDestroyContext(dpy, ctx);
	XDestroyWindow(dpy, win);
	XCloseDisplay(dpy);
	return 0;
}
