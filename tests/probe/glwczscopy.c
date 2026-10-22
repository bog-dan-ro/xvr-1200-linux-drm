// SPDX-License-Identifier: MIT
/* A same-target depth CopyPixels witness for the READBACK -> ZS_WRITE path. */
#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;

static void
expect_depth(const char *name, int x, int y, float expected)
{
	float value = -1.0f;
	int ok;

	glReadPixels(x, y, 1, 1, GL_DEPTH_COMPONENT, GL_FLOAT, &value);
	ok = fabsf(value - expected) < 0.001f;
	printf("[%s] %s: got %.6f expected %.6f\n",
	       ok ? "PASS" : "FAIL", name, value, expected);
	if (!ok)
		failures++;
}

int
main(void)
{
	int attrs[] = { GLX_RGBA, GLX_DOUBLEBUFFER, GLX_RED_SIZE, 8,
			GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8,
			GLX_DEPTH_SIZE, 24, None };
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
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrtho(0, width, 0, height, -1, 1);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glDrawBuffer(GL_BACK);
	glReadBuffer(GL_BACK);
	glClearDepth(0.75);
	glClear(GL_DEPTH_BUFFER_BIT);
	glEnable(GL_SCISSOR_TEST);
	glScissor(100, 100, 32, 32);
	glClearDepth(0.25);
	glClear(GL_DEPTH_BUFFER_BIT);
	glDisable(GL_SCISSOR_TEST);
	glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
	glEnable(GL_DEPTH_TEST);
	glDepthFunc(GL_ALWAYS);
	glDepthMask(GL_TRUE);
	glRasterPos2i(300, 200);
	glCopyPixels(100, 100, 32, 32, GL_DEPTH);
	glFinish();
	expect_depth("source", 116, 116, 0.25f);
	expect_depth("copied destination", 316, 216, 0.25f);
	expect_depth("outside destination", 350, 216, 0.75f);
	glRasterPos2i(116, 100);
	glCopyPixels(100, 100, 32, 32, GL_DEPTH);
	glFinish();
	expect_depth("overlap source snapshot", 140, 116, 0.25f);
	expect_depth("overlap outside guard", 160, 116, 0.75f);
	{
		unsigned int image[8 * 8];

		for (int row = 0; row < 8; row++)
			for (int col = 0; col < 8; col++)
				image[row * 8 + col] =
					row < 4 ? 0x20000000u : 0x60000000u;
		glRasterPos2i(500, 300);
		glDrawPixels(8, 8, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, image);
		glFinish();
		expect_depth("DrawPixels bottom row", 504, 301, 0.125f);
		expect_depth("DrawPixels top row", 504, 306, 0.375f);
		expect_depth("DrawPixels outside guard", 510, 304, 0.75f);
	}
	printf("== %s: depth DrawPixels and CopyPixels (%d failures) ==\n",
	       failures ? "FAIL" : "PASS", failures);
	glXMakeCurrent(display, None, NULL);
	glXDestroyContext(display, context);
	XDestroyWindow(display, window);
	XFreeColormap(display, swa.colormap);
	XFree(info);
	XCloseDisplay(display);
	return failures ? 1 : 0;
}
