// SPDX-License-Identifier: MIT
/*
 * glwccopy -- glCopyPixels: does the native in-framebuffer copy run, and are
 * the pixels GL's?
 *
 * ABI 1.45 serves the unzoomed, untransferred colour glCopyPixels (Mesa's
 * blit_copy_pixels arm) with the vendor's 12-word ICDCopyPixels frame through
 * DRM_IOCTL_WILDCAT_COPY -- source and destination the same drawable, walk
 * direction chosen by the kernel so an overlapping copy never reads a pixel
 * it has already written (docs/12-buffers-and-presentation.md section 12.8,
 * docs/12-buffers-and-presentation.md section 12.8).  Before it, wildcat_blit's
 * dst_bound arm CPU-copied a software shadow the hardware never wrote, which
 * is exactly piglit's gl-1.0-scissor-copypixels failure.
 *
 * Each arm draws known rectangles, copies with glCopyPixels, and reads
 * centres and edges back; the expectation is GL's own arithmetic.  Pixels
 * alone cannot tell the hardware frame from a lucky CPU blit, so gaterun.sh
 * additionally requires the driver's `hw-copies=` exit counter.
 *
 * Arms (GLWCCOPY_ARM=, default all but xor):
 *   disjoint   green 64x64 copied to a disjoint spot: both intact, the
 *              destination placed exactly (its four outside edges stay black)
 *   up         red-under-blue 64x64 copied 32 up onto itself: GL's overlap
 *              rule -- the copy must behave as if the source were captured
 *              first.  NOTE: Mesa's blit_copy_pixels refuses overlapping
 *              regions, so these two arms run st's textured-quad copy path
 *              (also load-bearing: it is the XOR path and the source-sync
 *              consumer); the kernel's overlap direction bits (0x2/0x7) are
 *              now measured directly by wcpixelpaths, but remain unreachable
 *              from GL.  A wrong copy still fails the pixels either way.
 *   right      green-beside-yellow 64x64 copied 16 right onto itself: the
 *              rightward overlap, same GL rule, same textured-quad path
 *   edge       a red column at x=900 and blue at x=901, copied two wide: one
 *              pixel of placement error in the fixed-point destination or the
 *              2048 anchor swaps or shifts the pair (the B3 corner/centre
 *              question, measured at last)
 *   zoomneg    native negative X and Y zoom reverse all four source quadrants;
 *              the dedicated gate run requires this arm's hw-copies count
 *   zoomoverlap 2x X zoom onto the right half of the source must snapshot
 *              both colour halves before the destination overwrites one;
 *              the dedicated gate run requires this arm's own hw-copies count
 *   xor        (opt-in) glLogicOp(GL_XOR) copy onto itself must erase to 0 --
 *              this arm goes through st's textured-quad path, not the native
 *              frame, and is the gl-1.1-xor-copypixels witness
 *
 * Build and run on the blade (X must be UP):
 *   gcc -O2 -Wall -Wextra -std=c99 -o glwccopy glwccopy.c -lGL -lX11 -lm
 *   cd /root/mesa && meson devenv -C b-wildcat \
 *      env WILDCAT_NATIVE=1 DISPLAY=:1 /root/wildcat/probe/glwccopy
 */
#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TOL		8

static int failures;
static unsigned W, H;

static void check(int ok, const char *what)
{
	printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what);
	if (!ok)
		failures++;
}

static void expect_rgb(int x, int y, unsigned r, unsigned g, unsigned b,
		       const char *what)
{
	unsigned char px[4];
	char label[200];

	glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
	snprintf(label, sizeof(label),
		 "%s: (%d,%d) %u/%u/%u, GL says %u/%u/%u",
		 what, x, y, px[0], px[1], px[2], r, g, b);
	check(abs((int)px[0] - (int)r) <= TOL &&
	      abs((int)px[1] - (int)g) <= TOL &&
	      abs((int)px[2] - (int)b) <= TOL, label);
}

/* GLWCCOPY_SCAN=1: after a copy, read the whole back buffer and print the
 * bounding box of every non-black pixel region, so a copy that landed at the
 * wrong place (or on the wrong image) is located rather than just missed. */
static void scan_frame(const char *label)
{
	static unsigned char *buf;
	int x, y, minx = -1, miny = -1, maxx = -1, maxy = -1, count = 0;

	if (!getenv("GLWCCOPY_SCAN"))
		return;
	if (!buf)
		buf = malloc((size_t)W * H * 4);
	if (!buf)
		return;
	glReadPixels(0, 0, (GLsizei)W, (GLsizei)H, GL_RGBA, GL_UNSIGNED_BYTE,
		     buf);
	for (y = 0; y < (int)H; y++)
		for (x = 0; x < (int)W; x++) {
			const unsigned char *p = buf + ((size_t)y * W + x) * 4;

			if (p[0] < 32 && p[1] < 32 && p[2] < 32)
				continue;
			count++;
			if (minx < 0 || x < minx) minx = x;
			if (maxx < 0 || x > maxx) maxx = x;
			if (miny < 0 || y < miny) miny = y;
			if (maxy < 0 || y > maxy) maxy = y;
		}
	printf("  scan %s: %d lit pixels, bbox x %d..%d y %d..%d (GL coords)\n",
	       label, count, minx, maxx, miny, maxy);
}

static void rect(int x0, int y0, int w, int h, float r, float g, float b)
{
	glColor3f(r, g, b);
	glRecti(x0, y0, x0 + w, y0 + h);
}

int main(void)
{
	static int attribs[] = {
		GLX_RGBA, GLX_DOUBLEBUFFER, GLX_DEPTH_SIZE, 16,
		GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8, None
	};
	static const char *const names[] = {
		"disjoint", "up", "right", "edge", "zoom2", "zoomhalf",
		"zoomneg", "zoomoverlap", "xor"
	};
	Display *dpy;
	XVisualInfo *vi;
	GLXContext ctx;
	XSetWindowAttributes swa;
	Window win;
	const char *renderer, *arm;
	unsigned arm_index, arm_first = 0, arm_end = 8;	/* xor is opt-in */
	int native;

	arm = getenv("GLWCCOPY_ARM");
	if (arm && *arm) {
		unsigned k;

		for (k = 0; k < 9; k++)
			if (!strcmp(arm, names[k]))
				break;
		if (k == 9) {
			fprintf(stderr, "GLWCCOPY_ARM must be disjoint, up, "
					"right, edge, zoom2, zoomhalf, "
					"zoomneg, zoomoverlap or "
					"xor\n");
			return 2;
		}
		arm_first = k;
		arm_end = k + 1;
	}

	dpy = XOpenDisplay(NULL);
	if (!dpy) {
		fprintf(stderr, "glwccopy: cannot open DISPLAY (X must be up)\n");
		return 1;
	}
	W = (unsigned)DisplayWidth(dpy, DefaultScreen(dpy));
	H = (unsigned)DisplayHeight(dpy, DefaultScreen(dpy));
	vi = glXChooseVisual(dpy, DefaultScreen(dpy), attribs);
	if (!vi) {
		fprintf(stderr, "glwccopy: no double-buffered RGBA visual\n");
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
	XStoreName(dpy, win, "glwccopy");
	XMapWindow(dpy, win);
	XSync(dpy, False);
	if (!ctx || !glXMakeCurrent(dpy, win, ctx)) {
		fprintf(stderr, "glwccopy: context/make-current failed\n");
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
	glDisable(GL_TEXTURE_2D);
	glClearColor(0.0f, 0.0f, 0.0f, 1.0f);

	for (arm_index = arm_first; arm_index < arm_end; arm_index++) {
		printf("\n-- %s arm --\n", names[arm_index]);
		glClear(GL_COLOR_BUFFER_BIT);

		switch (arm_index) {
		case 0:	/* disjoint */
			rect(100, 100, 64, 64, 0.0f, 1.0f, 0.0f);
			glRasterPos2i(300, 200);
			glCopyPixels(100, 100, 64, 64, GL_COLOR);
			glFinish();
			scan_frame("after disjoint copy");
			expect_rgb(132, 132, 0, 255, 0, "source intact");
			expect_rgb(332, 232, 0, 255, 0, "copy centre");
			expect_rgb(300, 200, 0, 255, 0, "copy lower-left texel");
			expect_rgb(363, 263, 0, 255, 0, "copy upper-right texel");
			expect_rgb(299, 200, 0, 0, 0, "left of the copy");
			expect_rgb(364, 200, 0, 0, 0, "right of the copy");
			expect_rgb(300, 199, 0, 0, 0, "below the copy");
			expect_rgb(300, 264, 0, 0, 0, "above the copy");
			break;
		case 1:	/* up: overlapping, destination 32 above the source */
			rect(500, 100, 64, 32, 1.0f, 0.0f, 0.0f);
			rect(500, 132, 64, 32, 0.0f, 0.0f, 1.0f);
			glRasterPos2i(500, 132);
			glCopyPixels(500, 100, 64, 64, GL_COLOR);
			glFinish();
			/* dst rows 132..163 <- src 100..131 (red), rows
			 * 164..195 <- src 132..163 (blue).  A walk that
			 * overwrites before reading paints 164..195 red. */
			expect_rgb(532, 116, 255, 0, 0, "untouched source row");
			expect_rgb(532, 148, 255, 0, 0, "copied red half");
			expect_rgb(532, 180, 0, 0, 255, "copied blue half (overlap order)");
			expect_rgb(532, 196, 0, 0, 0, "above the copy");
			break;
		case 2:	/* right: overlapping, destination 16 right */
			rect(700, 300, 32, 64, 0.0f, 1.0f, 0.0f);
			rect(732, 300, 32, 64, 1.0f, 1.0f, 0.0f);
			glRasterPos2i(716, 300);
			glCopyPixels(700, 300, 64, 64, GL_COLOR);
			glFinish();
			/* dst cols 716..747 <- src 700..731 (green), cols
			 * 748..779 <- src 732..763 (yellow). */
			expect_rgb(708, 332, 0, 255, 0, "untouched source column");
			expect_rgb(740, 332, 0, 255, 0, "copied green half");
			expect_rgb(760, 332, 255, 255, 0, "copied yellow half (overlap order)");
			expect_rgb(780, 332, 0, 0, 0, "right of the copy");
			break;
		case 3:	/* edge: single-pixel columns pin the placement */
			rect(900, 500, 1, 32, 1.0f, 0.0f, 0.0f);
			rect(901, 500, 1, 32, 0.0f, 0.0f, 1.0f);
			glRasterPos2i(950, 500);
			glCopyPixels(900, 500, 2, 32, GL_COLOR);
			glFinish();
			expect_rgb(949, 516, 0, 0, 0, "left of the pair");
			expect_rgb(950, 516, 255, 0, 0, "red column landed at 950");
			expect_rgb(951, 516, 0, 0, 255, "blue column landed at 951");
			expect_rgb(952, 516, 0, 0, 0, "right of the pair");
			break;
		case 4:	/* zoom2: ABI 1.49, glPixelZoom(2,2) on the engine
			 * copy (CG_ZOOMX/Y) -- each source pixel becomes a
			 * 2x2 block. */
			rect(100, 400, 8, 8, 0.0f, 1.0f, 0.0f);
			rect(104, 400, 4, 8, 1.0f, 0.0f, 0.0f);
			glRasterPos2i(200, 400);
			glPixelZoom(2.0f, 2.0f);
			glCopyPixels(100, 400, 8, 8, GL_COLOR);
			glPixelZoom(1.0f, 1.0f);
			glFinish();
			scan_frame("after the 2x zoomed copy");
			expect_rgb(200, 400, 0, 255, 0, "zoom2 lower-left");
			expect_rgb(207, 415, 0, 255, 0, "zoom2 green half top");
			expect_rgb(208, 400, 255, 0, 0, "zoom2 red half start");
			expect_rgb(215, 415, 255, 0, 0, "zoom2 upper-right");
			expect_rgb(216, 400, 0, 0, 0, "right of the zoomed copy");
			expect_rgb(200, 416, 0, 0, 0, "above the zoomed copy");
			expect_rgb(199, 400, 0, 0, 0, "left of the zoomed copy");
			break;
		case 5:	/* zoomhalf: glPixelZoom(0.5,0.5), 16x16 -> 8x8; GL's
			 * fragment centers select source pixel 2j+1, which is
			 * nearest sampling exactly. */
			rect(300, 400, 16, 16, 0.0f, 0.0f, 1.0f);
			rect(308, 400, 8, 16, 1.0f, 1.0f, 0.0f);
			glRasterPos2i(400, 400);
			glPixelZoom(0.5f, 0.5f);
			glCopyPixels(300, 400, 16, 16, GL_COLOR);
			glPixelZoom(1.0f, 1.0f);
			glFinish();
			scan_frame("after the half zoomed copy");
			expect_rgb(400, 400, 0, 0, 255, "zoomhalf lower-left blue");
			expect_rgb(403, 407, 0, 0, 255, "zoomhalf blue half");
			expect_rgb(404, 400, 255, 255, 0, "zoomhalf yellow half");
			expect_rgb(407, 407, 255, 255, 0, "zoomhalf upper-right");
			expect_rgb(408, 400, 0, 0, 0, "right of the half copy");
			break;
		case 6:	/* Negative zoom reverses both source axes. */
			rect(100, 500, 4, 4, 0.0f, 1.0f, 0.0f);
			rect(104, 500, 4, 4, 0.0f, 0.0f, 1.0f);
			rect(100, 504, 4, 4, 1.0f, 1.0f, 0.0f);
			rect(104, 504, 4, 4, 1.0f, 0.0f, 0.0f);
			glRasterPos2i(300, 500);
			glPixelZoom(-2.0f, -2.0f);
			glCopyPixels(100, 500, 8, 8, GL_COLOR);
			glPixelZoom(1.0f, 1.0f);
			glFinish();
			expect_rgb(285, 485, 255, 0, 0, "negative zoom lower-left red");
			expect_rgb(297, 485, 255, 255, 0, "negative zoom lower-right yellow");
			expect_rgb(285, 497, 0, 0, 255, "negative zoom upper-left blue");
			expect_rgb(297, 497, 0, 255, 0, "negative zoom upper-right green");
			expect_rgb(283, 490, 0, 0, 0, "left of negative zoom");
			expect_rgb(300, 490, 0, 0, 0, "right of negative zoom");
			break;
		case 7:	/* The destination overwrites half the source before a
			 * naive left-to-right walk could read the yellow half. */
			rect(100, 300, 8, 8, 0.0f, 1.0f, 0.0f);
			rect(108, 300, 8, 8, 1.0f, 1.0f, 0.0f);
			glRasterPos2i(108, 300);
			glPixelZoom(2.0f, 1.0f);
			glCopyPixels(100, 300, 16, 8, GL_COLOR);
			glPixelZoom(1.0f, 1.0f);
			glFinish();
			expect_rgb(101, 304, 0, 255, 0, "overlap source green");
			expect_rgb(110, 304, 0, 255, 0, "zoom overlap green half");
			expect_rgb(130, 304, 255, 255, 0, "zoom overlap yellow half");
			expect_rgb(140, 304, 0, 0, 0, "right of zoom overlap");
			break;
		case 8:	/* xor: opt-in -- st's textured-quad path, the
			 * gl-1.1-xor-copypixels witness */
			rect(200, 400, 64, 64, 0.0f, 1.0f, 0.0f);
			glFinish();
			glEnable(GL_COLOR_LOGIC_OP);
			glLogicOp(GL_XOR);
			glRasterPos2i(200, 400);
			glCopyPixels(200, 400, 64, 64, GL_COLOR);
			glLogicOp(GL_COPY);
			glDisable(GL_COLOR_LOGIC_OP);
			glFinish();
			expect_rgb(232, 432, 0, 0, 0, "green XOR green erases");
			expect_rgb(190, 432, 0, 0, 0, "outside stays black");
			break;
		}
		glXSwapBuffers(dpy, win);
	}

	printf(failures ? "== FAIL: %d failure(s) ==\n"
			: "== PASS: %d failure(s) ==\n", failures);
	glXMakeCurrent(dpy, None, NULL);
	glXDestroyContext(dpy, ctx);
	XDestroyWindow(dpy, win);
	XFree(vi);
	XCloseDisplay(dpy);
	return failures ? 1 : 0;
}
