// SPDX-License-Identifier: MIT
/*
 * glwcexclusive -- the exclusive fullscreen window's two buffers
 * (docs/12-buffers-and-presentation.md sections 12.3.8 and 12.3.9).
 *
 * An unobscured 1024x768 window becomes the exclusive double-buffered owner
 * at its first swap.  Its back is then the drawn IMAGE and its front the
 * displayed one, which is what this checks:
 *
 *   excursion, at both swap parities: a green quad into the back, then a
 *     64x64 FBO cleared and drawn, then the window again: the quad must read
 *     back from the window (the bind keeps the buffering, ABI 1.111, and
 *     Mesa resumes the back) and the FBO must hold its own pixels;
 *   front/back: fullscreen_dbswitch_repro's three cases -- clears and partial
 *     draws switching between GL_FRONT and GL_BACK, including a software
 *     GL_FRONT_AND_BACK clear (the front is the displayed IMAGE, ABI 1.112);
 *   glass: the back cleared red with a 64x64 yellow corner quad, the front
 *     cleared green with a centred blue quad, read back, then "READY glass"
 *     and a hold until a byte arrives on stdin (or 30 s), so that
 *     run_glwcexclusive.sh can grab the displayed IMAGE straight out of BAR0.
 *
 * WILDCAT_NATIVE=0 is the explicit software control: the renderer must then
 * NOT be the native one, and every pixel check must still pass.
 *
 * Before ABI 1.111/1.112 the excursion failed at one parity (it read the
 * previous frame's clear) and the front/back cases failed 5 of 9
 * (findings/final_push/p1_buffering_2026-11-09.md).
 */
#define _POSIX_C_SOURCE 200809L
#define GL_GLEXT_PROTOTYPES 1
#include <GL/gl.h>
#include <GL/glext.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define W 1024
#define H 768

static int failures;

static const float red[3] = { 1, 0, 0 }, green[3] = { 0, 1, 0 },
		   blue[3] = { 0, 0, 1 }, yellow[3] = { 1, 1, 0 },
		   cyan[3] = { 0, 1, 1 }, black[3] = { 0, 0, 0 },
		   grey[3] = { 0.2f, 0.2f, 0.2f };

static void
check_px(const unsigned char *p, const float *c, const char *what,
	 const char *buf, int x, int y)
{
	int ok = abs(p[0] - (int)(c[0] * 255)) <= 2 &&
		 abs(p[1] - (int)(c[1] * 255)) <= 2 &&
		 abs(p[2] - (int)(c[2] * 255)) <= 2;

	printf("[%s] %s: %s (%d,%d) got %u,%u,%u expected %d,%d,%d\n",
	       ok ? "PASS" : "FAIL", what, buf, x, y, p[0], p[1], p[2],
	       (int)(c[0] * 255), (int)(c[1] * 255), (int)(c[2] * 255));
	if (!ok)
		failures++;
}

static void
expect(GLenum buf, int x, int y, const float *c, const char *what)
{
	unsigned char p[4];

	glReadBuffer(buf);
	glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, p);
	check_px(p, c, what, buf == GL_FRONT ? "FRONT" : "BACK", x, y);
}

static void
clear(GLenum buf, const float *c)
{
	glDrawBuffer(buf);
	glClearColor(c[0], c[1], c[2], 1);
	glClear(GL_COLOR_BUFFER_BIT);
}

/* A quad in window pixels, with the ortho projection set by ortho(). */
static void
quad(GLenum buf, const float *c, float x0, float y0, float x1, float y1)
{
	if (buf != GL_NONE)
		glDrawBuffer(buf);
	glColor3fv(c);
	glBegin(GL_QUADS);
	glVertex2f(x0, y0);
	glVertex2f(x1, y0);
	glVertex2f(x1, y1);
	glVertex2f(x0, y1);
	glEnd();
}

static void
ortho(int w, int h)
{
	glViewport(0, 0, w, h);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrtho(0.0, (double)w, 0.0, (double)h, -1.0, 1.0);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
}

/* One frame of fbo_return_shadow_repro's swapread: quad, FBO, read back. */
static void
excursion(int parity)
{
	char what[64];
	unsigned char p[4];
	GLuint fbo, tex;

	ortho(W, H);
	clear(GL_BACK, black);
	quad(GL_BACK, green, 8, 8, 20, 20);
	glFinish();

	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 64, 64, 0, GL_RGBA,
		     GL_UNSIGNED_BYTE, NULL);
	glBindTexture(GL_TEXTURE_2D, 0);
	glGenFramebuffersEXT(1, &fbo);
	glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, fbo);
	glFramebufferTexture2DEXT(GL_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT,
				  GL_TEXTURE_2D, tex, 0);
	if (glCheckFramebufferStatusEXT(GL_FRAMEBUFFER_EXT) !=
	    GL_FRAMEBUFFER_COMPLETE_EXT) {
		printf("[FAIL] parity %d: FBO incomplete\n", parity);
		failures++;
	}
	ortho(64, 64);
	clear(GL_COLOR_ATTACHMENT0_EXT, blue);
	quad(GL_NONE, red, 4, 4, 12, 12);
	glFinish();
	glReadPixels(6, 6, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, p);
	snprintf(what, sizeof(what), "parity %d FBO quad", parity);
	check_px(p, red, what, "FBO", 6, 6);
	glReadPixels(40, 40, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, p);
	snprintf(what, sizeof(what), "parity %d FBO clear", parity);
	check_px(p, blue, what, "FBO", 40, 40);
	glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, 0);
	glDeleteFramebuffersEXT(1, &fbo);
	glDeleteTextures(1, &tex);
	glDrawBuffer(GL_BACK);

	ortho(W, H);
	snprintf(what, sizeof(what), "parity %d window quad after the FBO",
		 parity);
	expect(GL_BACK, 14, 14, green, what);
	snprintf(what, sizeof(what), "parity %d its mirror row", parity);
	expect(GL_BACK, 14, H - 1 - 14, black, what);
}

int
main(void)
{
	int attrs[] = { GLX_RGBA, GLX_DOUBLEBUFFER, GLX_RED_SIZE, 8,
			GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8, None };
	const char *native = getenv("WILDCAT_NATIVE");
	int software = native && !strcmp(native, "0");
	Display *dpy = XOpenDisplay(NULL);
	XSetWindowAttributes swa;
	struct pollfd pfd = { .fd = 0, .events = POLLIN };
	XVisualInfo *vi;
	GLXContext ctx;
	Window win;
	XEvent ev;
	const char *r;
	char byte;

	if (!dpy)
		return 2;
	if (DisplayWidth(dpy, DefaultScreen(dpy)) != W ||
	    DisplayHeight(dpy, DefaultScreen(dpy)) != H) {
		fprintf(stderr, "expected a %dx%d screen\n", W, H);
		return 2;
	}
	vi = glXChooseVisual(dpy, DefaultScreen(dpy), attrs);
	if (!vi)
		return 2;
	ctx = glXCreateContext(dpy, vi, NULL, True);
	memset(&swa, 0, sizeof(swa));
	swa.colormap = XCreateColormap(dpy, RootWindow(dpy, vi->screen),
				       vi->visual, AllocNone);
	swa.event_mask = ExposureMask | StructureNotifyMask;
	win = XCreateWindow(dpy, RootWindow(dpy, vi->screen), 0, 0, W, H, 0,
			    vi->depth, InputOutput, vi->visual,
			    CWColormap | CWEventMask, &swa);
	XMapWindow(dpy, win);
	do
		XNextEvent(dpy, &ev);
	while (ev.type != Expose);
	if (!ctx || !glXMakeCurrent(dpy, win, ctx))
		return 2;
	r = (const char *)glGetString(GL_RENDERER);
	printf("GL_RENDERER: %s\n", r ? r : "(null)");
	if (!r || (software ? !!strstr(r, "native draw submission") :
			      !strstr(r, "native draw submission"))) {
		printf("== FAIL: the renderer is not the %s path ==\n",
		       software ? "software" : "native");
		return 1;
	}

	/* The first swap makes the window the exclusive owner; the handover
	 * swaps once more, so the excursions below see both parities. */
	ortho(W, H);
	clear(GL_BACK, grey);
	glXSwapBuffers(dpy, win);
	for (int parity = 0; parity < 2; parity++) {
		excursion(parity);
		glXSwapBuffers(dpy, win);
	}

	/* fullscreen_dbswitch_repro's three cases on the exclusive window. */
	ortho(W, H);
	clear(GL_BACK, red);
	clear(GL_FRONT, green);
	quad(GL_BACK, blue, W / 4.0f, H / 4.0f, 3 * W / 4.0f, 3 * H / 4.0f);
	expect(GL_BACK, 5, 5, red, "A back corner keeps its clear");
	expect(GL_BACK, W / 2, H / 2, blue, "A back centre is the quad");
	expect(GL_FRONT, 5, 5, green, "A front corner");
	clear(GL_FRONT, yellow);
	clear(GL_BACK, cyan);
	quad(GL_FRONT, red, W / 4.0f, H / 4.0f, 3 * W / 4.0f, 3 * H / 4.0f);
	expect(GL_FRONT, 5, 5, yellow, "B front corner keeps its clear");
	expect(GL_FRONT, W / 2, H / 2, red, "B front centre is the quad");
	expect(GL_BACK, 5, 5, cyan, "B back corner");
	clear(GL_FRONT_AND_BACK, blue);
	clear(GL_FRONT, green);
	quad(GL_BACK, yellow, W / 4.0f, H / 4.0f, 3 * W / 4.0f, 3 * H / 4.0f);
	expect(GL_BACK, 5, 5, blue, "C back corner keeps FRONT_AND_BACK");
	expect(GL_BACK, W / 2, H / 2, yellow, "C back centre is the quad");
	expect(GL_FRONT, 5, 5, green, "C front corner");

	/* The glass: what the display scans out must be the front alone. */
	clear(GL_BACK, red);
	quad(GL_BACK, yellow, 0, 0, 64, 64);
	clear(GL_FRONT, green);
	quad(GL_FRONT, blue, W / 4.0f, H / 4.0f, 3 * W / 4.0f, 3 * H / 4.0f);
	glFlush();
	glFinish();
	expect(GL_FRONT, 5, 5, green, "glass front corner");
	expect(GL_FRONT, W / 2, H / 2, blue, "glass front centre");
	expect(GL_BACK, 5, H - 5, red, "glass back top corner");
	expect(GL_BACK, 20, 20, yellow, "glass back corner quad");
	expect(GL_BACK, W / 2, H / 2, red, "glass back centre");
	printf("READY glass\n");
	fflush(stdout);
	if (poll(&pfd, 1, 30000) > 0)
		(void)!read(0, &byte, 1);

	printf("== %s: %d failure(s) ==\n", failures ? "FAIL" : "PASS",
	       failures);
	glXMakeCurrent(dpy, None, NULL);
	glXDestroyContext(dpy, ctx);
	XDestroyWindow(dpy, win);
	XCloseDisplay(dpy);
	return failures ? 1 : 0;
}
