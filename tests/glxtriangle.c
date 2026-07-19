// SPDX-License-Identifier: MIT
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>

static void draw_triangle(int width, int height)
{
	glViewport(0, 0, width, height);
	glClearColor(0.04f, 0.06f, 0.10f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	glBegin(GL_TRIANGLES);
	glColor3f(1.0f, 0.1f, 0.1f);
	glVertex2f(-0.75f, -0.65f);
	glColor3f(0.1f, 1.0f, 0.1f);
	glVertex2f(0.75f, -0.65f);
	glColor3f(0.1f, 0.2f, 1.0f);
	glVertex2f(0.0f, 0.75f);
	glEnd();
}

int main(void)
{
	static int visual_attribs[] = {
		GLX_RGBA, GLX_DOUBLEBUFFER,
		GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8,
		None,
	};
	Display *display;
	XVisualInfo *visual;
	Colormap colormap;
	XSetWindowAttributes attrs;
	XEvent event;
	Window window;
	GLXContext context;
	int screen;

	display = XOpenDisplay(NULL);
	if (!display) {
		fprintf(stderr, "XOpenDisplay failed\n");
		return 1;
	}
	screen = DefaultScreen(display);
	visual = glXChooseVisual(display, screen, visual_attribs);
	if (!visual) {
		fprintf(stderr, "glXChooseVisual failed\n");
		XCloseDisplay(display);
		return 1;
	}

	colormap = XCreateColormap(display, RootWindow(display, screen),
				   visual->visual, AllocNone);
	attrs.colormap = colormap;
	attrs.event_mask = StructureNotifyMask | ExposureMask;
	window = XCreateWindow(display, RootWindow(display, screen),
			       160, 120, 640, 480, 0, visual->depth,
			       InputOutput, visual->visual,
			       CWColormap | CWEventMask, &attrs);
	XStoreName(display, window, "Wildcat GLX triangle probe");
	XMapWindow(display, window);
	do {
		XNextEvent(display, &event);
	} while (event.type != MapNotify);

	context = glXCreateContext(display, visual, NULL, True);
	if (!context || !glXMakeCurrent(display, window, context)) {
		fprintf(stderr, "GLX context creation failed\n");
		return 1;
	}

	printf("vendor=%s\n", glGetString(GL_VENDOR));
	printf("renderer=%s\n", glGetString(GL_RENDERER));
	printf("version=%s\n", glGetString(GL_VERSION));
	printf("direct=%s\n", glXIsDirect(display, context) ? "yes" : "no");

	draw_triangle(640, 480);
	glXSwapBuffers(display, window);
	glFinish();
	printf("gl_error=0x%x\n", glGetError());
	fflush(stdout);
	sleep(3);

	glXMakeCurrent(display, None, NULL);
	glXDestroyContext(display, context);
	XDestroyWindow(display, window);
	XFreeColormap(display, colormap);
	XFree(visual);
	XCloseDisplay(display);
	return 0;
}
