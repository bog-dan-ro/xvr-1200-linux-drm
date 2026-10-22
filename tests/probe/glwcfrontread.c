// SPDX-License-Identifier: MIT
/* Fullscreen double-buffered GLX front/back readback separation. */
#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;

static void
expect_rgb(const char *name, int red, int green, int blue)
{
	unsigned char rgba[4];
	int ok;

	glReadPixels(512, 384, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
	ok = abs((int)rgba[0] - red) <= 2 &&
	     abs((int)rgba[1] - green) <= 2 &&
	     abs((int)rgba[2] - blue) <= 2;
	printf("[%s] %s: got %u,%u,%u expected %d,%d,%d\n",
	       ok ? "PASS" : "FAIL", name, rgba[0], rgba[1], rgba[2],
	       red, green, blue);
	if (!ok)
		failures++;
}

static void
quad(float red, float green, float blue)
{
	glColor3f(red, green, blue);
	glBegin(GL_QUADS);
	glVertex2f(-1, -1);
	glVertex2f( 1, -1);
	glVertex2f( 1,  1);
	glVertex2f(-1,  1);
	glEnd();
}

int
main(void)
{
	int attrs[] = { GLX_RGBA, GLX_DOUBLEBUFFER, GLX_RED_SIZE, 8,
			GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8, None };
	Display *display = XOpenDisplay(NULL);
	XVisualInfo *info;
	GLXContext context;
	XSetWindowAttributes swa;
	Window window;
	const char *renderer;
	int width, height;

	if (!display)
		return 2;
	width = DisplayWidth(display, DefaultScreen(display));
	height = DisplayHeight(display, DefaultScreen(display));
	if (width != 1024 || height != 768) {
		fprintf(stderr, "expected 1024x768 scanout, got %dx%d\n",
			width, height);
		return 2;
	}
	info = glXChooseVisual(display, DefaultScreen(display), attrs);
	if (!info)
		return 2;
	context = glXCreateContext(display, info, NULL, True);
	memset(&swa, 0, sizeof(swa));
	swa.colormap = XCreateColormap(display, RootWindow(display, info->screen),
					info->visual, AllocNone);
	swa.event_mask = ExposureMask | StructureNotifyMask;
	window = XCreateWindow(display, RootWindow(display, info->screen),
			       0, 0, width, height, 0, info->depth,
			       InputOutput, info->visual,
			       CWColormap | CWEventMask, &swa);
	XMapWindow(display, window);
	XSync(display, False);
	if (!context || !glXMakeCurrent(display, window, context))
		return 2;
	renderer = (const char *)glGetString(GL_RENDERER);
	printf("renderer: %s\n", renderer ? renderer : "(null)");
	if (!renderer || !strstr(renderer, "native draw submission"))
		return 2;
	glViewport(0, 0, width, height);
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_TEXTURE_2D);
	glDrawBuffer(GL_BACK);
	quad(1, 0, 0);
	glXSwapBuffers(display, window);
	glDrawBuffer(GL_BACK);
	quad(0, 0, 1);
	glFinish();
	glReadBuffer(GL_BACK);
	expect_rgb("back after swap", 0, 0, 255);
	glReadBuffer(GL_FRONT);
	expect_rgb("front after swap", 255, 0, 0);
	glReadBuffer(GL_BACK);
	expect_rgb("back remains blue", 0, 0, 255);
	printf("== %s: fullscreen front readback (%d failures) ==\n",
	       failures ? "FAIL" : "PASS", failures);
	glXMakeCurrent(display, None, NULL);
	glXDestroyContext(display, context);
	XDestroyWindow(display, window);
	XFreeColormap(display, swa.colormap);
	XFree(info);
	XCloseDisplay(display);
	return failures ? 1 : 0;
}
