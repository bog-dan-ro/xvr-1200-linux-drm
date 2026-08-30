// SPDX-License-Identifier: MIT
/*
 * glwcfcalpha -- a CLEAR that arrives while a hardware fast-clear tag (A8) is
 * armed: does the deferred clear still come out whole?
 *
 * WHY.  Piglit `spec/!opengl 1.1/draw-pixels` failed only at fastclear=1, only
 * in its GL_STENCIL_INDEX arm, and the captured output was exact: RGB read the
 * clear colour but ALPHA read what the previous GL_LUMINANCE_ALPHA DrawPixels
 * had written (54/127 -> 108, 104, 0x4321 -> 67 ...).  The Mesa trace showed
 * the shape: glClear(COLOR) arms a tag, then glClear(DEPTH) or glClear(STENCIL)
 * runs as an ORDINARY fill (v1 cannot tag depth or stencil alone), then the
 * readback materializes.  Measured 2026-08-30 on both images:
 *
 *   - an ordinary depth-only fill under an armed colour tag leaves the tag's
 *     later expansion restoring RGB but NOT the alpha plane (E, G);
 *   - a colour-only tag "superseding" a colour+depth tag drops the deferred
 *     depth clear: depth reads 1.0 where 0.25 was cleared (I);
 *   - with no fill in between (B, C) and with both buffers in one glClear
 *     (E2) everything is right, so neither is a property of the expansion.
 *
 * The kernel now re-arms with the union of the buffers or materializes first
 * (wc3d_fastclear_merge, RHEL3 ICDClear's order).  This probe is the gate for
 * that rule, on an alpha-bearing GLX visual with a depth plane, full-screen,
 * on the native path:
 *
 *   A   storage control: a full-screen quad with alpha 0.4 reads back 102.
 *       If it reads 255 the visual has no destination alpha -- stop.
 *   B   clear, readback, no draw: the expansion itself.
 *   C   clear, half-screen quad, probe the undrawn half: the DRAW-path
 *       materialize.
 *   E   clear colour, clear DEPTH, readback           (the defect)
 *   E2  clear colour|depth in one call, readback       (the control)
 *   G   as E, materialized on the DRAW path
 *   I   colour|depth tag then colour-only tag: depth must survive
 *   then swap and do it all on the other image.
 *
 * Run it both ways -- fastclear=1 is the arm under test, fastclear=0 the
 * reference on the same build (echo 0 > /sys/module/wildcat_kms/parameters/
 * fastclear; it is a runtime parameter).
 *
 * Build and run on the blade (X must be UP):
 *   gcc -O2 -Wall -Wextra -std=c99 -o glwcfcalpha glwcfcalpha.c -lGL -lX11 -lm
 *   cd /root/mesa && meson devenv -C b-wildcat \
 *      env WILDCAT_NATIVE=1 DISPLAY=:1 /root/wildcat/probe/glwcfcalpha
 */
#include <GL/gl.h>
#include <GL/glx.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <X11/Xlib.h>

static int failures;

static void check(int ok, const char *what)
{
	printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what);
	if (!ok)
		failures++;
}

static void read_px(unsigned x, unsigned y, unsigned char px[4])
{
	px[0] = px[1] = px[2] = px[3] = 0xa5;
	glReadPixels((GLint)x, (GLint)y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
}

static int px_is(const unsigned char px[4], unsigned r, unsigned g,
		 unsigned b, unsigned a)
{
	/* one LSB of tolerance on the 8-bit conversions, none on alpha 255 */
	return abs((int)px[0] - (int)r) <= 1 && abs((int)px[1] - (int)g) <= 1 &&
	       abs((int)px[2] - (int)b) <= 1 && abs((int)px[3] - (int)a) <= 1;
}

static void quad(float x0, float x1, float r, float g, float b, float a)
{
	glColor4f(r, g, b, a);
	glBegin(GL_QUADS);
	glVertex3f(x0, -1.0f, 0.0f);
	glVertex3f(x1, -1.0f, 0.0f);
	glVertex3f(x1,  1.0f, 0.0f);
	glVertex3f(x0,  1.0f, 0.0f);
	glEnd();
}

static void fastclear_param(char *buf, size_t n)
{
	FILE *f = fopen("/sys/module/wildcat_kms/parameters/fastclear", "r");

	strcpy(buf, "?");
	if (!f)
		return;
	if (fgets(buf, (int)n, f)) {
		size_t l = strlen(buf);
		if (l && buf[l - 1] == '\n')
			buf[l - 1] = 0;
	}
	fclose(f);
}

int main(void)
{
	static int attribs[] = {
		GLX_RGBA,
		GLX_DOUBLEBUFFER,
		GLX_RED_SIZE, 8,
		GLX_GREEN_SIZE, 8,
		GLX_BLUE_SIZE, 8,
		GLX_ALPHA_SIZE, 8,
		GLX_DEPTH_SIZE, 1,
		None
	};
	Display *dpy;
	XVisualInfo *vi;
	GLXContext ctx;
	XSetWindowAttributes swa;
	Window win;
	const char *renderer;
	unsigned W, H, image;
	int native, alpha_size = -1, alpha_bits = -1, depth_size = -1;
	float dz;
	unsigned char px[4];
	char label[160], fc[16];

	dpy = XOpenDisplay(NULL);
	if (!dpy) {
		fprintf(stderr, "glwcfcalpha: cannot open DISPLAY (X must be up)\n");
		return 1;
	}
	W = (unsigned)DisplayWidth(dpy, DefaultScreen(dpy));
	H = (unsigned)DisplayHeight(dpy, DefaultScreen(dpy));

	vi = glXChooseVisual(dpy, DefaultScreen(dpy), attribs);
	if (!vi) {
		fprintf(stderr, "glwcfcalpha: no double-buffered RGBA visual with alpha\n");
		return 1;
	}
	glXGetConfig(dpy, vi, GLX_ALPHA_SIZE, &alpha_size);
	glXGetConfig(dpy, vi, GLX_DEPTH_SIZE, &depth_size);
	ctx = glXCreateContext(dpy, vi, NULL, True);
	if (!ctx) {
		fprintf(stderr, "glwcfcalpha: glXCreateContext failed\n");
		return 1;
	}
	memset(&swa, 0, sizeof(swa));
	swa.colormap = XCreateColormap(dpy, RootWindow(dpy, vi->screen),
				       vi->visual, AllocNone);
	swa.event_mask = ExposureMask | StructureNotifyMask;
	win = XCreateWindow(dpy, RootWindow(dpy, vi->screen), 0, 0, W, H, 0,
			    vi->depth, InputOutput, vi->visual,
			    CWColormap | CWEventMask, &swa);
	XStoreName(dpy, win, "glwcfcalpha");
	XMapWindow(dpy, win);
	XSync(dpy, False);
	if (!glXMakeCurrent(dpy, win, ctx)) {
		fprintf(stderr, "glwcfcalpha: glXMakeCurrent failed\n");
		return 1;
	}

	renderer = (const char *)glGetString(GL_RENDERER);
	glGetIntegerv(GL_ALPHA_BITS, &alpha_bits);
	fastclear_param(fc, sizeof(fc));
	printf("GL_RENDERER: %s\n", renderer ? renderer : "(null)");
	printf("window     : %ux%u  GLX_ALPHA_SIZE %d  GL_ALPHA_BITS %d  GLX_DEPTH_SIZE %d  "
	       "fastclear=%s\n", W, H, alpha_size, alpha_bits, depth_size, fc);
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

	for (image = 0; image < 2; image++) {
		/* A: storage control -- a draw must be able to store alpha 0.4 */
		glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT);
		quad(-1.0f, 1.0f, 0.2f, 0.4f, 0.6f, 0.4f);
		glFinish();
		read_px(W / 2, H / 2, px);
		snprintf(label, sizeof(label),
			 "image %u A: quad alpha 0.4 stores  -> %3u %3u %3u %3u (want 51 102 153 102)",
			 image, px[0], px[1], px[2], px[3]);
		check(px_is(px, 51, 102, 153, 102), label);
		if (px[3] == 255 && image == 0) {
			printf("== the visual has no destination alpha; nothing "
			       "below can be measured ==\n");
			return 1;
		}

		/* B: clear over it, read with NO draw in between */
		glClearColor(0.1f, 0.2f, 0.3f, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT);
		read_px(W / 2, H / 2, px);
		snprintf(label, sizeof(label),
			 "image %u B: clear, readback, no draw -> %3u %3u %3u %3u (want 26 51 77 255)",
			 image, px[0], px[1], px[2], px[3]);
		check(px_is(px, 26, 51, 77, 255), label);

		/* C: quad with alpha 0.4 again, clear, half-screen quad, probe the
		 * undrawn half (materialize ran on the DRAW path) */
		quad(-1.0f, 1.0f, 0.2f, 0.4f, 0.6f, 0.4f);
		glClearColor(0.5f, 0.6f, 0.7f, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT);
		quad(-1.0f, 0.0f, 0.9f, 0.1f, 0.1f, 0.6f);
		glFinish();
		read_px(3 * W / 4, H / 2, px);
		snprintf(label, sizeof(label),
			 "image %u C: undrawn half after half quad -> %3u %3u %3u %3u (want 128 153 179 255)",
			 image, px[0], px[1], px[2], px[3]);
		check(px_is(px, 128, 153, 179, 255), label);
		read_px(W / 4, H / 2, px);
		snprintf(label, sizeof(label),
			 "image %u C: drawn half                   -> %3u %3u %3u %3u (want 230 26 26 153)",
			 image, px[0], px[1], px[2], px[3]);
		check(px_is(px, 230, 26, 26, 153), label);

		/* E: the piglit draw-pixels shape.  Colour tag armed, then an
		 * ORDINARY depth-only clear runs under it, then a readback with
		 * no draw in between. */
		quad(-1.0f, 1.0f, 0.2f, 0.4f, 0.6f, 0.4f);
		glClearColor(0.1f, 0.2f, 0.3f, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT);
		glClearDepth(0.0);
		glClear(GL_DEPTH_BUFFER_BIT);
		read_px(W / 2, H / 2, px);
		snprintf(label, sizeof(label),
			 "image %u E: clear colour, clear DEPTH, readback -> %3u %3u %3u %3u (want 26 51 77 255)",
			 image, px[0], px[1], px[2], px[3]);
		check(px_is(px, 26, 51, 77, 255), label);

		/* E2: the same two clears in ONE call (one tag carries both) */
		quad(-1.0f, 1.0f, 0.2f, 0.4f, 0.6f, 0.4f);
		glClearColor(0.1f, 0.2f, 0.3f, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
		read_px(W / 2, H / 2, px);
		snprintf(label, sizeof(label),
			 "image %u E2: clear colour|depth together, readback -> %3u %3u %3u %3u (want 26 51 77 255)",
			 image, px[0], px[1], px[2], px[3]);
		check(px_is(px, 26, 51, 77, 255), label);

		/* G: as E, but the materialize runs on the DRAW path */
		quad(-1.0f, 1.0f, 0.2f, 0.4f, 0.6f, 0.4f);
		glClearColor(0.5f, 0.6f, 0.7f, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT);
		glClear(GL_DEPTH_BUFFER_BIT);
		quad(-1.0f, 0.0f, 0.9f, 0.1f, 0.1f, 0.6f);
		glFinish();
		read_px(3 * W / 4, H / 2, px);
		snprintf(label, sizeof(label),
			 "image %u G: clear colour, clear DEPTH, half quad, undrawn half -> %3u %3u %3u %3u (want 128 153 179 255)",
			 image, px[0], px[1], px[2], px[3]);
		check(px_is(px, 128, 153, 179, 255), label);

		/* I: a colour+depth tag superseded by a colour-only tag must not
		 * lose the deferred depth clear */
		glClearDepth(1.0);
		glClear(GL_DEPTH_BUFFER_BIT);
		glClearDepth(0.25);
		glClearColor(0.1f, 0.2f, 0.3f, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
		glClearColor(0.5f, 0.6f, 0.7f, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT);
		dz = -1.0f;
		glReadPixels((GLint)(W / 2), (GLint)(H / 2), 1, 1, GL_DEPTH_COMPONENT,
			     GL_FLOAT, &dz);
		read_px(W / 2, H / 2, px);
		snprintf(label, sizeof(label),
			 "image %u I: colour|depth tag then colour-only tag -> depth %.4f colour %3u %3u %3u %3u (want 0.2500, 128 153 179 255)",
			 image, dz, px[0], px[1], px[2], px[3]);
		check(dz > 0.24f && dz < 0.26f && px_is(px, 128, 153, 179, 255), label);

		/* D: the other image */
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
