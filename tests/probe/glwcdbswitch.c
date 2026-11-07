// SPDX-License-Identifier: MIT
/*
 * glwcdbswitch -- does a PARTIAL draw into a windowed buffer keep that
 * buffer's earlier content across a glDrawBuffer switch?
 *
 * One glass serves both attachments of a windowed drawable.  The checkpoint
 * on a switch saves the OUTGOING buffer; the question is whether the
 * INCOMING buffer's content is back on the glass before a draw that covers
 * only part of it.  A full clear hides the question, so every case here
 * clears, switches away and back, and then draws only a centre quad.
 *
 * Window 160x160 at (0,0), double-buffered, like Piglit's.
 *
 * Case C also covers gl-1.0-front-back-interleave's shape: a software
 * FRONT_AND_BACK clear must leave the back owned by its shadow.
 *
 * Mesa 372049fff52 reloads the incoming buffer onto the glass at a mid-frame
 * switch; before it, all three corner checks read the OTHER buffer's colour
 * (findings/final_push/front_back_interleave_2026-11-07.md).  The gate also
 * requires the reload counter, since correct pixels alone could be softpipe.
 *
 * WILDCAT_NATIVE=0 is the explicit software control: the renderer must then
 * NOT be the native one.  WCDB_LOOP=1 instead runs a plain 30-frame swap
 * loop with no switches (for counting what each frame binds under
 * WILDCAT_TRACE=1); it checks nothing.
 */
#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W 160
#define H 160

static int failures;

static void
expect(GLenum buf, int x, int y, const float *c, const char *what)
{
	unsigned char p[4];
	int ok;

	glReadBuffer(buf);
	glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, p);
	ok = abs(p[0] - (int)(c[0] * 255)) <= 2 &&
	     abs(p[1] - (int)(c[1] * 255)) <= 2 &&
	     abs(p[2] - (int)(c[2] * 255)) <= 2;
	printf("[%s] %s: %s (%d,%d) got %u,%u,%u expected %d,%d,%d\n",
	       ok ? "PASS" : "FAIL", what,
	       buf == GL_FRONT ? "FRONT" : "BACK", x, y, p[0], p[1], p[2],
	       (int)(c[0] * 255), (int)(c[1] * 255), (int)(c[2] * 255));
	if (!ok)
		failures++;
}

static void
clear(GLenum buf, const float *c)
{
	glDrawBuffer(buf);
	glClearColor(c[0], c[1], c[2], 1);
	glClear(GL_COLOR_BUFFER_BIT);
}

static void
centre_quad(GLenum buf, const float *c)
{
	glDrawBuffer(buf);
	glColor3fv(c);
	glBegin(GL_QUADS);
	glVertex2f(-0.25f, -0.25f);
	glVertex2f( 0.25f, -0.25f);
	glVertex2f( 0.25f,  0.25f);
	glVertex2f(-0.25f,  0.25f);
	glEnd();
}

static const float red[3] = { 1, 0, 0 }, green[3] = { 0, 1, 0 },
		   blue[3] = { 0, 0, 1 }, yellow[3] = { 1, 1, 0 },
		   cyan[3] = { 0, 1, 1 };

int
main(void)
{
	int attrs[] = { GLX_RGBA, GLX_DOUBLEBUFFER, GLX_RED_SIZE, 8,
			GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8, None };
	Display *dpy = XOpenDisplay(NULL);
	XSetWindowAttributes swa;
	XVisualInfo *vi;
	GLXContext ctx;
	Window win;
	XEvent ev;
	const char *r;
	int software;

	if (!dpy)
		return 2;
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
	software = getenv("WILDCAT_NATIVE") &&
		   !strcmp(getenv("WILDCAT_NATIVE"), "0");
	if (!r || (software ? !!strstr(r, "native draw submission") :
			      !strstr(r, "native draw submission"))) {
		printf("== FAIL: the renderer is not the %s path ==\n",
		       software ? "software" : "native");
		return 1;
	}
	if (software)
		printf("explicit software control\n");
	glViewport(0, 0, W, H);

	/* WCDB_LOOP=1: an ordinary windowed frame loop, no switches, for
	 * counting what each frame binds (WILDCAT_TRACE=1). */
	if (getenv("WCDB_LOOP")) {
		for (int f = 0; f < 30; f++) {
			glClearColor(0.2f, 0.2f, 0.2f, 1);
			if (f % 2 || !getenv("WCDB_NOCLEAR"))
				glClear(GL_COLOR_BUFFER_BIT);
			centre_quad(GL_BACK, f & 1 ? red : green);
			glXSwapBuffers(dpy, win);
		}
		glFinish();
		printf("loop done\n");
		return 0;
	}

	/* A: back cleared, front cleared over the glass, partial draw back. */
	clear(GL_BACK, red);
	clear(GL_FRONT, green);
	centre_quad(GL_BACK, blue);
	expect(GL_BACK, 5, 5, red, "A back corner keeps its clear");
	expect(GL_BACK, W / 2, H / 2, blue, "A back centre is the quad");
	expect(GL_FRONT, 5, 5, green, "A front corner");

	/* B: the mirror image, partial draw into the front. */
	clear(GL_FRONT, yellow);
	clear(GL_BACK, cyan);
	centre_quad(GL_FRONT, red);
	expect(GL_FRONT, 5, 5, yellow, "B front corner keeps its clear");
	expect(GL_FRONT, W / 2, H / 2, red, "B front centre is the quad");
	expect(GL_BACK, 5, 5, cyan, "B back corner");

	/* C: after a FRONT_AND_BACK clear (software), switch and draw. */
	clear(GL_FRONT_AND_BACK, blue);
	clear(GL_FRONT, green);
	centre_quad(GL_BACK, yellow);
	expect(GL_BACK, 5, 5, blue, "C back corner keeps FRONT_AND_BACK");
	expect(GL_BACK, W / 2, H / 2, yellow, "C back centre is the quad");
	expect(GL_FRONT, 5, 5, green, "C front corner");

	printf("== %s: %d failure(s) ==\n", failures ? "FAIL" : "PASS",
	       failures);
	glXMakeCurrent(dpy, None, NULL);
	glXDestroyContext(dpy, ctx);
	XDestroyWindow(dpy, win);
	XFreeColormap(dpy, swa.colormap);
	XFree(vi);
	XCloseDisplay(dpy);
	return failures ? 1 : 0;
}
