// SPDX-License-Identifier: MIT
/* Occlusion witness: a screen-sized GLX window is still an X window and may be
 * partly obscured.  The runner compares the displayed VRAM image with an X
 * window painted over it before and after two GL swaps.
 *
 * On the Blade: cc -O2 -Wall -Wextra -Werror -std=c99 -o glwcocclude \
 *     glwcocclude.c -lGL -lX11
 */
#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SCREEN_W 1024
#define SCREEN_H 768

static int failures;

static void check(int ok, const char *name)
{
	printf("  [%s] %s\n", ok ? "PASS" : "FAIL", name);
	if (!ok)
		failures++;
}

static unsigned channel(unsigned long pixel, unsigned long mask)
{
	unsigned shift = 0;

	if (!mask)
		return 0;
	while (!(mask & 1)) {
		mask >>= 1;
		shift++;
	}
	return ((pixel >> shift) & mask) * 255 / mask;
}

static void check_overlay(Display *dpy, Window overlay, XVisualInfo *vi,
			  const char *phase)
{
	XImage *image = XGetImage(dpy, overlay, 50, 50, 1, 1,
				 AllPlanes, ZPixmap);
	unsigned red = 0, green = 0, blue = 0;
	char label[160];

	if (image) {
		unsigned long pixel = XGetPixel(image, 0, 0);

		red = channel(pixel, vi->red_mask);
		green = channel(pixel, vi->green_mask);
		blue = channel(pixel, vi->blue_mask);
		XDestroyImage(image);
	}
	snprintf(label, sizeof(label), "%s X overlay pixel %u/%u/%u",
		 phase, red, green, blue);
	check(image && abs((int)red - 220) <= 8 &&
	      abs((int)green - 40) <= 8 &&
	      abs((int)blue - 40) <= 8, label);
}

static void print_x_capture(Display *dpy, Drawable drawable,
			    XVisualInfo *vi, const char *name)
{
	XImage *image = XGetImage(dpy, drawable, 50, 50, 1, 1,
				 AllPlanes, ZPixmap);

	if (!image) {
		printf("X capture %s: unavailable\n", name);
		return;
	}
	{
		unsigned long pixel = XGetPixel(image, 0, 0);

		printf("X capture %s GL quad: %u/%u/%u\n", name,
		       channel(pixel, vi->red_mask),
		       channel(pixel, vi->green_mask),
		       channel(pixel, vi->blue_mask));
	}
	XDestroyImage(image);
}

int main(int argc, char **argv)
{
	int double_attrs[] = { GLX_RGBA, GLX_DOUBLEBUFFER,
			GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8,
			GLX_BLUE_SIZE, 8, None };
	int single_attrs[] = { GLX_RGBA,
			GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8,
			GLX_BLUE_SIZE, 8, None };
	int single = argc == 2 && !strcmp(argv[1], "--single");
	int windowed = argc == 2 && (!strcmp(argv[1], "--windowed") ||
				     !strcmp(argv[1], "--windowed-late"));
	int late = argc == 2 && (!strcmp(argv[1], "--late-overlay") ||
				 !strcmp(argv[1], "--windowed-late"));
	int window_w = windowed ? SCREEN_W - 1 : SCREEN_W;
	Display *dpy = XOpenDisplay(NULL);
	XVisualInfo *vi;
	XSetWindowAttributes wa = {0};
	XColor red = {.red = 220 * 257, .green = 40 * 257,
		      .blue = 40 * 257, .flags = DoRed | DoGreen | DoBlue};
	GLXContext ctx;
	Window glwin, overlay;
	const char *renderer;
	int frame;

	if (argc > 2 || (argc == 2 && !single && !windowed && !late)) {
		fprintf(stderr,
			"usage: %s [--single|--windowed|--late-overlay|--windowed-late]\n",
			argv[0]);
		return 2;
	}
	if (!dpy) {
		fprintf(stderr, "no X display\n");
		return 2;
	}
	if (DisplayWidth(dpy, DefaultScreen(dpy)) != SCREEN_W ||
	    DisplayHeight(dpy, DefaultScreen(dpy)) != SCREEN_H) {
		fprintf(stderr, "requires 1024x768 X desktop\n");
		return 2;
	}
	vi = glXChooseVisual(dpy, DefaultScreen(dpy),
			     single ? single_attrs : double_attrs);
	if (!vi) {
		fprintf(stderr, "no matching GLX visual\n");
		return 2;
	}
	wa.colormap = XCreateColormap(dpy, RootWindow(dpy, vi->screen),
				     vi->visual, AllocNone);
	wa.override_redirect = True;
	glwin = XCreateWindow(dpy, RootWindow(dpy, vi->screen),
				      0, 0, window_w, SCREEN_H, 0, vi->depth,
			      InputOutput, vi->visual,
			      CWColormap | CWOverrideRedirect, &wa);
	XMapRaised(dpy, glwin);
	XSync(dpy, False);
	ctx = glXCreateContext(dpy, vi, NULL, True);
	if (!ctx || !glXMakeCurrent(dpy, glwin, ctx)) {
		fprintf(stderr, "GLX context creation failed\n");
		return 2;
	}
	renderer = (const char *)glGetString(GL_RENDERER);
	printf("renderer=%s direct=%d\n", renderer ? renderer : "(null)",
	       glXIsDirect(dpy, ctx));
	check(renderer && strstr(renderer, "native draw submission") &&
	      glXIsDirect(dpy, ctx), "native direct GLX context");

	if (!XAllocColor(dpy, wa.colormap, &red)) {
		fprintf(stderr, "could not allocate overlay colour\n");
		return 2;
	}
	wa.background_pixel = red.pixel;
	overlay = XCreateWindow(dpy, RootWindow(dpy, vi->screen),
				300, 300, 200, 200, 0, vi->depth,
				InputOutput, vi->visual,
				CWColormap | CWOverrideRedirect | CWBackPixel,
				&wa);
	if (!late)
		XMapRaised(dpy, overlay);
	XSync(dpy, False);
	if (!late)
		check_overlay(dpy, overlay, vi, "before GL");
	puts(late ? "READY initial GL window mapped" :
	     "READY overlay mapped");
	fflush(stdout);
	if (getchar() == EOF)
		return 2;

	glViewport(0, 0, window_w, SCREEN_H);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrtho(0, window_w, 0, SCREEN_H, -1, 1);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glDisable(GL_DITHER);
	for (frame = 0; frame < 2; frame++) {
		glClearColor(40.0f / 255.0f, 160.0f / 255.0f,
			     220.0f / 255.0f, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT);
		glColor3ub(30, 70, 230);
		glRecti(0, SCREEN_H - 200, 200, SCREEN_H);
		glFinish();
		if (!single)
			glXSwapBuffers(dpy, glwin);
		else
			glFlush();
		glFinish();
		if (late && frame == 0) {
			XMapRaised(dpy, overlay);
			XSync(dpy, False);
			check_overlay(dpy, overlay, vi, "after first swap");
			puts("READY overlay mapped after first swap");
			fflush(stdout);
			if (getchar() == EOF)
				return 2;
		}
	}
	XSync(dpy, False);
	check_overlay(dpy, overlay, vi, "after GL");
	print_x_capture(dpy, glwin, vi, "GL window");
	print_x_capture(dpy, RootWindow(dpy, vi->screen), vi, "root");
	check(glGetError() == GL_NO_ERROR, "GL frame completed");
	puts("READY GL frames complete");
	fflush(stdout);
	if (getchar() == EOF)
		return 2;
	if (single) {
		unsigned char gl_pixel[4] = {0};
		XImage *x_image;
		unsigned x_red = 0, x_green = 0, x_blue = 0;

		glReadPixels(50, SCREEN_H - 50, 1, 1, GL_RGBA,
			     GL_UNSIGNED_BYTE, gl_pixel);
		x_image = XGetImage(dpy, glwin, 50, 50, 1, 1,
				    AllPlanes, ZPixmap);
		if (x_image) {
			unsigned long pixel = XGetPixel(x_image, 0, 0);

			x_red = channel(pixel, vi->red_mask);
			x_green = channel(pixel, vi->green_mask);
			x_blue = channel(pixel, vi->blue_mask);
			XDestroyImage(x_image);
		}
		printf("single quad: GL read=%u/%u/%u, X window=%u/%u/%u\n",
		       gl_pixel[0], gl_pixel[1], gl_pixel[2],
		       x_red, x_green, x_blue);
	}

	glXMakeCurrent(dpy, None, NULL);
	glXDestroyContext(dpy, ctx);
	XDestroyWindow(dpy, overlay);
	XDestroyWindow(dpy, glwin);
	XSync(dpy, False);
	XCloseDisplay(dpy);
	printf("== %s: %d failure(s) ==\n", failures ? "FAIL" : "PASS",
	       failures);
	return failures ? 1 : 0;
}
