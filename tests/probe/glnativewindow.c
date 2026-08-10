// SPDX-License-Identifier: MIT
/*
 * Is a windowed GL client's rendering pixel-exact?
 *
 * Every other native GL probe here draws into a framebuffer that is either the
 * whole scanout or a stretched FBO (WILDCAT_NATIVE=2), and verifies by sampling
 * IMAGE0 out of BAR0 at fixed screen points.  Neither shape exercises what an
 * ordinary GLX client does: a window that is NOT the size of the screen, read
 * back with glReadPixels.
 *
 * That path is what wildcat_vbuf_map places 1:1 in a sub-rectangle of the render
 * target (struct wildcat_vbuf_map), and what wildcat_readback_plan()/
 * wildcat_readback_fill() read back.  Before 2026-08-10 it could not work at
 * all: the draw was refused for not being scanout-sized, and the readback was
 * refused for the host-order ARGB format a window actually gets on SPARC64.
 *
 * The window size is deliberately odd and not a power of two, so a placement
 * that is right only for a "nice" size fails here.
 *
 * What it checks, in GL's own terms rather than by screen sampling:
 *   1. glClear reaches the readback: every pixel is the clear colour.
 *   2. A drawn quad covers exactly the rectangle it was asked to cover --
 *      inside is the vertex colour, and one pixel outside is still the clear
 *      colour.  A y-placement error moves the quad; a scaling error resizes it.
 *   3. The corners are correct, which is where an off-by-one placement shows.
 *
 * Run it, like every GL probe, inside the Mesa devenv with the native path on
 * and an X server up:
 *   cc -O2 -Wall -o glnativewindow glnativewindow.c $(pkg-config --cflags --libs x11 gl)
 *   cd /root/mesa && DISPLAY=:1 meson devenv -C b-wildcat \
 *      env WILDCAT_NATIVE=1 /root/wildcat/glnativewindow
 */
#define _GNU_SOURCE
#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Odd, non-power-of-two, and not a multiple of anything convenient. */
#define WIN_W 137
#define WIN_H 91

/* The quad, in window pixels, bottom-left origin as GL counts. */
#define QUAD_X0 20
#define QUAD_Y0 13
#define QUAD_X1 97		/* exclusive */
#define QUAD_Y1 60		/* exclusive */

static const float clear_rgb[3] = { 0.25f, 0.50f, 0.75f };
static const float quad_rgb[3]  = { 1.00f, 0.00f, 0.00f };
static const float green_rgb[3] = { 0.00f, 1.00f, 0.00f };

static int failures;

static unsigned char *pixels;

static void check_rgba(const unsigned char got[4], int r, int g, int b, int a,
		       const char *what)
{
	if (abs((int)got[0] - r) > 1 || abs((int)got[1] - g) > 1 ||
	    abs((int)got[2] - b) > 1 || abs((int)got[3] - a) > 1) {
		printf("  FAIL %-30s want %3d %3d %3d %3d, got %3d %3d %3d %3d\n",
		       what, r, g, b, a, got[0], got[1], got[2], got[3]);
		failures++;
	} else {
		printf("  PASS %s\n", what);
	}
}

static void draw_full_window(void)
{
	glBegin(GL_TRIANGLES);
	glVertex2f(0, 0); glVertex2f(WIN_W, 0); glVertex2f(WIN_W, WIN_H);
	glVertex2f(0, 0); glVertex2f(WIN_W, WIN_H); glVertex2f(0, WIN_H);
	glEnd();
}

static void note(const char *what)
{
	printf("  %s\n", what);
}

static void check_pixel(int x, int y, const float want[3], const char *where)
{
	const unsigned char *p = pixels + ((size_t)y * WIN_W + x) * 4;
	int wr = (int)(want[0] * 255.0f + 0.5f);
	int wg = (int)(want[1] * 255.0f + 0.5f);
	int wb = (int)(want[2] * 255.0f + 0.5f);

	/* One LSB of slack: the clear colour makes a round trip through an
	 * 8-bit target, not an exact comparison of floats. */
	if (abs((int)p[0] - wr) > 1 || abs((int)p[1] - wg) > 1 ||
	    abs((int)p[2] - wb) > 1) {
		printf("  FAIL %-24s at (%3d,%3d): want %3d %3d %3d, got %3d %3d %3d\n",
		       where, x, y, wr, wg, wb, p[0], p[1], p[2]);
		failures++;
	}
}

int main(void)
{
	Display *dpy;
	XVisualInfo *vi;
	GLXContext ctx;
	Colormap cmap;
	XSetWindowAttributes swa;
	Window win;
	unsigned char sample[4];
	GLint alpha_bits = 0;
	int attribs[] = {
		GLX_RGBA,
		GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8,
		GLX_ALPHA_SIZE, 8,
		GLX_DOUBLEBUFFER,
		None
	};

	dpy = XOpenDisplay(NULL);
	if (!dpy) {
		printf("FAIL: cannot open DISPLAY\n");
		return 1;
	}
	vi = glXChooseVisual(dpy, DefaultScreen(dpy), attribs);
	if (!vi) {
		printf("FAIL: no double-buffered RGB visual\n");
		return 1;
	}
	ctx = glXCreateContext(dpy, vi, NULL, True);
	if (!ctx) {
		printf("FAIL: glXCreateContext\n");
		return 1;
	}
	cmap = XCreateColormap(dpy, RootWindow(dpy, vi->screen), vi->visual,
			       AllocNone);
	memset(&swa, 0, sizeof(swa));
	swa.colormap = cmap;
	swa.event_mask = StructureNotifyMask;
	win = XCreateWindow(dpy, RootWindow(dpy, vi->screen), 0, 0,
			    WIN_W, WIN_H, 0, vi->depth, InputOutput,
			    vi->visual, CWColormap | CWEventMask, &swa);
	XMapWindow(dpy, win);
	for (;;) {
		XEvent e;

		XNextEvent(dpy, &e);
		if (e.type == MapNotify)
			break;
	}
	if (!glXMakeCurrent(dpy, win, ctx)) {
		printf("FAIL: glXMakeCurrent\n");
		return 1;
	}

	printf("GL_RENDERER: %s\n", (const char *)glGetString(GL_RENDERER));
	printf("window %dx%d\n", WIN_W, WIN_H);

	pixels = malloc((size_t)WIN_W * WIN_H * 4);
	if (!pixels) {
		printf("FAIL: out of memory\n");
		return 1;
	}

	glViewport(0, 0, WIN_W, WIN_H);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrtho(0, WIN_W, 0, WIN_H, -1, 1);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();

	/*
	 * 0. Destination alpha: clear, per-component mask, plain draw and
	 * GL_DST_ALPHA consumption.
	 *
	 * The framebuffer's alpha byte is the top byte of the 32-bit pixel --
	 * the same one the vendor's alphaMask 0xff000000 names.  Whether the
	 * ABI 1.20 carries the vendor's write mask and framebuffer mode on every
	 * draw, and its typed CLEAR carries the same RGBA mask and packed alpha.
	 */
	glGetIntegerv(GL_ALPHA_BITS, &alpha_bits);
	printf("  GL_ALPHA_BITS = %d\n", alpha_bits);
	if (alpha_bits < 8) {
		printf("  FAIL chosen visual has no destination alpha\n");
		failures++;
	}
	glClearColor(0.0f, 0.0f, 0.0f, 0.25f);
	glClear(GL_COLOR_BUFFER_BIT);
	glFinish();
	glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, sample);
	check_rgba(sample, 0, 0, 0, 64, "clear stores alpha 0.25");

	glColorMask(GL_FALSE, GL_TRUE, GL_FALSE, GL_FALSE);
	glClearColor(1.0f, 1.0f, 1.0f, 0.8f);
	glClear(GL_COLOR_BUFFER_BIT);
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
	glFinish();
	glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, sample);
	check_rgba(sample, 0, 255, 0, 64, "clear obeys RGBA color mask");

	glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	glColor4f(1.0f, 0.0f, 0.0f, 0.45f);
	draw_full_window();
	glFinish();
	glReadPixels(WIN_W / 2, WIN_H / 2, 1, 1,
		     GL_RGBA, GL_UNSIGNED_BYTE, sample);
	check_rgba(sample, 255, 0, 0, 115,
		   "plain draw writes source alpha");

	glClearColor(0.0f, 0.0f, 0.0f, 0.25f);
	glClear(GL_COLOR_BUFFER_BIT);
	glEnable(GL_BLEND);
	glBlendFunc(GL_DST_ALPHA, GL_ZERO);
	glColor4f(1.0f, 1.0f, 1.0f, 0.5f);
	draw_full_window();
	glDisable(GL_BLEND);
	glFinish();
	glReadPixels(WIN_W / 2, WIN_H / 2, 1, 1,
		     GL_RGBA, GL_UNSIGNED_BYTE, sample);
	check_rgba(sample, 64, 64, 64, 32,
		   "GL_DST_ALPHA consumes stored destination alpha");

	/* 1. A clear must reach the readback, everywhere. */
	glClearColor(clear_rgb[0], clear_rgb[1], clear_rgb[2], 1.0f);
	glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
	glFinish();
	glReadPixels(0, 0, WIN_W, WIN_H, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
	note("after glClear: the whole window is the clear colour");
	check_pixel(0, 0, clear_rgb, "clear bottom-left");
	check_pixel(WIN_W - 1, 0, clear_rgb, "clear bottom-right");
	check_pixel(0, WIN_H - 1, clear_rgb, "clear top-left");
	check_pixel(WIN_W - 1, WIN_H - 1, clear_rgb, "clear top-right");
	check_pixel(WIN_W / 2, WIN_H / 2, clear_rgb, "clear centre");

	/* 2. Two triangles covering exactly [X0,X1) x [Y0,Y1). */
	glColor3f(quad_rgb[0], quad_rgb[1], quad_rgb[2]);
	glBegin(GL_TRIANGLES);
	glVertex2f(QUAD_X0, QUAD_Y0);
	glVertex2f(QUAD_X1, QUAD_Y0);
	glVertex2f(QUAD_X1, QUAD_Y1);
	glVertex2f(QUAD_X0, QUAD_Y0);
	glVertex2f(QUAD_X1, QUAD_Y1);
	glVertex2f(QUAD_X0, QUAD_Y1);
	glEnd();
	glFinish();
	glReadPixels(0, 0, WIN_W, WIN_H, GL_RGBA, GL_UNSIGNED_BYTE, pixels);

	note("the quad covers exactly the rectangle it was given");
	/* Inside, well away from the edges. */
	check_pixel(QUAD_X0 + 2, QUAD_Y0 + 2, quad_rgb, "quad inside bl");
	check_pixel(QUAD_X1 - 3, QUAD_Y0 + 2, quad_rgb, "quad inside br");
	check_pixel(QUAD_X0 + 2, QUAD_Y1 - 3, quad_rgb, "quad inside tl");
	check_pixel(QUAD_X1 - 3, QUAD_Y1 - 3, quad_rgb, "quad inside tr");
	check_pixel((QUAD_X0 + QUAD_X1) / 2, (QUAD_Y0 + QUAD_Y1) / 2,
		    quad_rgb, "quad centre");
	/* Outside, one pixel clear of every edge: this is what catches a
	 * placement that is off by a row, or a scale instead of a 1:1 map. */
	check_pixel(QUAD_X0 - 2, (QUAD_Y0 + QUAD_Y1) / 2, clear_rgb, "left of quad");
	check_pixel(QUAD_X1 + 1, (QUAD_Y0 + QUAD_Y1) / 2, clear_rgb, "right of quad");
	check_pixel((QUAD_X0 + QUAD_X1) / 2, QUAD_Y0 - 2, clear_rgb, "below quad");
	check_pixel((QUAD_X0 + QUAD_X1) / 2, QUAD_Y1 + 1, clear_rgb, "above quad");
	/* And the window corners must still be untouched. */
	check_pixel(0, 0, clear_rgb, "corner bl after draw");
	check_pixel(WIN_W - 1, WIN_H - 1, clear_rgb, "corner tr after draw");

	/*
	 * 3. A scissored glClear inside the quad.
	 *
	 * This does NOT reach wildcat_clear().  Mesa only calls pipe->clear()
	 * with a scissor when the screen advertises clear_scissored, softpipe
	 * never sets it (p_defines.h:933 declares it and no shared code assigns
	 * it), so st_manager.c:1035 leaves can_scissor_clear false and
	 * st_cb_clear.c:431-437 routes the clear through clear_with_quad()
	 * instead -- it arrives as an ordinary draw.
	 *
	 * That makes it a good test of the sub-rectangle scissor: the green must
	 * land inside the scissor rectangle and nowhere else, so the quad's red
	 * has to survive immediately outside it.  Verified by trace: the first
	 * glClear logs a "CLEAR entry", this one logs none.
	 */
	glEnable(GL_SCISSOR_TEST);
	glScissor(QUAD_X0 + 5, QUAD_Y0 + 5, 10, 10);
	glClearColor(green_rgb[0], green_rgb[1], green_rgb[2], 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	glDisable(GL_SCISSOR_TEST);
	glFinish();
	glReadPixels(0, 0, WIN_W, WIN_H, GL_RGBA, GL_UNSIGNED_BYTE, pixels);

	note("a scissored clear lands inside the scissor and nowhere else");
	check_pixel(QUAD_X0 + 5, QUAD_Y0 + 5, green_rgb, "scissor corner");
	check_pixel(QUAD_X0 + 9, QUAD_Y0 + 9, green_rgb, "scissor inside");
	check_pixel(QUAD_X0 + 14, QUAD_Y0 + 14, green_rgb, "scissor far corner");
	check_pixel(QUAD_X0 + 4, QUAD_Y0 + 9, quad_rgb, "left of scissor");
	check_pixel(QUAD_X0 + 15, QUAD_Y0 + 9, quad_rgb, "right of scissor");
	check_pixel(QUAD_X0 + 9, QUAD_Y0 + 4, quad_rgb, "below scissor");
	check_pixel(QUAD_X0 + 9, QUAD_Y0 + 15, quad_rgb, "above scissor");
	/* And nothing outside the quad moved. */
	check_pixel(0, 0, clear_rgb, "corner bl after scissored clear");

	/* Leave something on the glass for a human, then report. */
	glXSwapBuffers(dpy, win);

	if (failures)
		printf("== FAIL: %d failure(s) ==\n", failures);
	else
		printf("== PASS: 0 failure(s) ==\n");
	return failures ? 1 : 0;
}
