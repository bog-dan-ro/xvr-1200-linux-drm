// SPDX-License-Identifier: MIT
/* Polygon smooth must change real edge coverage on a native GLX target.
 * Run with GLWCPOLYSMOOTH_REFERENCE=1 under WILDCAT_NATIVE=0 to record
 * softpipe's unsmoothed reference; its rasterizer currently ignores the bit.
 */
#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct edge_result {
	unsigned partial, inside, outside;
	unsigned char row[301];
};

static int failures;

static void check(int ok, const char *message)
{
	printf("  [%s] %s\n", ok ? "PASS" : "FAIL", message);
	if (!ok)
		failures++;
}

static struct edge_result draw_edge(int smooth)
{
	struct edge_result result = {0};
	unsigned char rgba[301 * 4];
	unsigned i;

	glDisable(GL_POLYGON_SMOOTH);
	glClearColor(0, 0, 0, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	if (smooth)
		glEnable(GL_POLYGON_SMOOTH);
	glColor4f(1, 0, 0, 1);
	glBegin(GL_TRIANGLES);
	glVertex2f(100.25f, 100.25f);
	glVertex2f(400.25f, 100.25f);
	glVertex2f(100.25f, 400.25f);
	glEnd();
	glFinish();
	glReadPixels(100, 250, 301, 1, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
	for (i = 0; i < 301; i++) {
		unsigned char r = rgba[4 * i];

		result.row[i] = r;
		if (r > 8 && r < 247)
			result.partial++;
		if (i == 20 && r > 240)
			result.inside++;
		if (i == 280 && r < 8)
			result.outside++;
	}
	return result;
}

int main(void)
{
	static int attribs[] = {
		GLX_RGBA, GLX_DOUBLEBUFFER,
		GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8,
		None
	};
	Display *dpy = XOpenDisplay(NULL);
	XVisualInfo *vi;
	GLXContext ctx;
	XSetWindowAttributes swa = {0};
	Window win;
	const char *renderer;
	struct edge_result plain, smooth;
	unsigned i, differences = 0;
	int reference = getenv("GLWCPOLYSMOOTH_REFERENCE") != NULL;

	if (!dpy) {
		fprintf(stderr, "cannot open DISPLAY\n");
		return 1;
	}
	vi = glXChooseVisual(dpy, DefaultScreen(dpy), attribs);
	if (!vi) {
		fprintf(stderr, "no double-buffered RGBA visual\n");
		return 1;
	}
	ctx = glXCreateContext(dpy, vi, NULL, True);
	swa.colormap = XCreateColormap(dpy, RootWindow(dpy, vi->screen),
				       vi->visual, AllocNone);
	swa.event_mask = ExposureMask | StructureNotifyMask;
	win = XCreateWindow(dpy, RootWindow(dpy, vi->screen), 0, 0,
			    (unsigned)DisplayWidth(dpy, vi->screen),
			    (unsigned)DisplayHeight(dpy, vi->screen), 0,
			    vi->depth, InputOutput, vi->visual,
			    CWColormap | CWEventMask, &swa);
	XMapWindow(dpy, win);
	XSync(dpy, False);
	if (!ctx || !glXMakeCurrent(dpy, win, ctx)) {
		fprintf(stderr, "context/make-current failed\n");
		return 1;
	}
	renderer = (const char *)glGetString(GL_RENDERER);
	printf("renderer: %s\n", renderer ? renderer : "(null)");
	if (!reference)
		check(renderer && strstr(renderer, "native draw submission"),
		      "native draw path is installed");
	glViewport(0, 0, DisplayWidth(dpy, vi->screen),
		   DisplayHeight(dpy, vi->screen));
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrtho(0, DisplayWidth(dpy, vi->screen),
		0, DisplayHeight(dpy, vi->screen), -1, 1);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_STENCIL_TEST);
	glDisable(GL_DITHER);
	/* Mesa's rasterizer atom suppresses smooth when GL_MULTISAMPLE is
	 * enabled, even on a visual without sample buffers. */
	glDisable(GL_MULTISAMPLE);
	glEnable(GL_BLEND);
	glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	glReadBuffer(GL_BACK);
	plain = draw_edge(0);
	smooth = draw_edge(1);
	for (i = 0; i < 301; i++)
		if (plain.row[i] != smooth.row[i])
			differences++;
	printf("plain partial=%u smooth partial=%u differing=%u\n",
	       plain.partial, smooth.partial, differences);
	for (i = 140; i <= 155; i++)
		printf("x=%u plain=%u smooth=%u\n",
		       i + 100, plain.row[i], smooth.row[i]);
	if (!reference) {
		check(plain.inside && plain.outside && smooth.inside &&
		      smooth.outside, "interior and exterior are correct");
		check(plain.partial == 0, "ordinary polygon has binary coverage");
		check(smooth.partial > 0 && differences > 0,
		      "polygon smooth produces fractional edge coverage");
	}
	printf(failures ? "== FAIL: %d failure(s) ==\n" :
			    "== PASS: %d failure(s) ==\n", failures);
	glXMakeCurrent(dpy, None, NULL);
	glXDestroyContext(dpy, ctx);
	XDestroyWindow(dpy, win);
	XFree(vi);
	XCloseDisplay(dpy);
	return failures ? 1 : 0;
}
