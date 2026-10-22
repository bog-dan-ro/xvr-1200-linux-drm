// SPDX-License-Identifier: MIT
/* glBitmap coverage with blending and a user alpha test on the native driver. */
#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <stdio.h>
#include <stdlib.h>

static int failures;

static void
check_pixel(const char *name, int x, int y, int red, int green, int blue)
{
	unsigned char rgba[4];
	int ok;

	glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
	ok = abs((int)rgba[0] - red) <= 2 &&
	     abs((int)rgba[1] - green) <= 2 &&
	     abs((int)rgba[2] - blue) <= 2;
	printf("[%s] %s (%d,%d): got %u,%u,%u expected %d,%d,%d\n",
	       ok ? "PASS" : "FAIL", name, x, y, rgba[0], rgba[1],
	       rgba[2], red, green, blue);
	if (!ok)
		failures++;
}

static void
draw_bitmap(void)
{
	/* Eight rows, a one-bit border with a transparent center. */
	static const GLubyte bits[8] = {
		0xff, 0x81, 0x81, 0x81, 0x81, 0x81, 0x81, 0xff,
	};

	glClear(GL_COLOR_BUFFER_BIT);
	glRasterPos2i(32, 32);
	glBitmap(8, 8, 0, 0, 0, 0, bits);
	glFinish();
}

int
main(void)
{
	int visual[] = { GLX_RGBA, GLX_DOUBLEBUFFER, GLX_RED_SIZE, 8,
			 GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8, None };
	Display *display = XOpenDisplay(NULL);
	XVisualInfo *info;
	GLXContext context;
	Colormap cmap;
	XSetWindowAttributes attrs;
	Window window;

	if (!display) {
		fprintf(stderr, "XOpenDisplay failed\n");
		return 2;
	}
	info = glXChooseVisual(display, DefaultScreen(display), visual);
	if (!info) {
		fprintf(stderr, "GLX visual unavailable\n");
		return 2;
	}
	cmap = XCreateColormap(display, RootWindow(display, info->screen),
				info->visual, AllocNone);
	attrs.colormap = cmap;
	attrs.event_mask = StructureNotifyMask;
	window = XCreateWindow(display, RootWindow(display, info->screen),
			       0, 0, 128, 128, 0, info->depth, InputOutput,
			       info->visual, CWColormap | CWEventMask, &attrs);
	XMapWindow(display, window);
	XSync(display, False);
	context = glXCreateContext(display, info, NULL, True);
	if (!context || !glXMakeCurrent(display, window, context)) {
		fprintf(stderr, "GLX context unavailable\n");
		return 2;
	}
	printf("renderer: %s\n", glGetString(GL_RENDERER));
	glViewport(0, 0, 128, 128);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrtho(0, 128, 0, 128, -1, 1);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_TEXTURE_2D);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	glClearColor(0, 0, 1, 1);
	glReadBuffer(GL_BACK);

	glColor4f(1, 0, 0, 1);
	draw_bitmap();
	check_pixel("plain covered", 32, 32, 255, 0, 0);
	check_pixel("plain hole", 35, 35, 0, 0, 255);

	glEnable(GL_BLEND);
	glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	glColor4f(1, 0, 0, 0.5f);
	draw_bitmap();
	check_pixel("blend covered", 32, 32, 128, 0, 127);
	check_pixel("blend hole", 35, 35, 0, 0, 255);
	glDisable(GL_BLEND);

	glEnable(GL_ALPHA_TEST);
	glAlphaFunc(GL_GREATER, 0.4f);
	draw_bitmap();
	check_pixel("alpha covered", 32, 32, 255, 0, 0);
	check_pixel("alpha hole", 35, 35, 0, 0, 255);
	glAlphaFunc(GL_GREATER, 0.6f);
	draw_bitmap();
	check_pixel("alpha rejected", 32, 32, 0, 0, 255);
	glDisable(GL_ALPHA_TEST);

	printf("== %s: glBitmap (%d failures) ==\n",
	       failures ? "FAIL" : "PASS", failures);
	glXMakeCurrent(display, None, NULL);
	glXDestroyContext(display, context);
	XDestroyWindow(display, window);
	XFreeColormap(display, cmap);
	XFree(info);
	XCloseDisplay(display);
	return failures ? 1 : 0;
}
