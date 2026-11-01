// SPDX-License-Identifier: MIT
/* Guarded native glDrawPixels with a bound texture and a constant texcoord. */
#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W 1024
#define H 768

int main(void)
{
	int attrs[] = { GLX_RGBA, GLX_DOUBLEBUFFER, GLX_RED_SIZE, 8,
		GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8, None };
	Display *dpy = XOpenDisplay(NULL);
	XVisualInfo *vi;
	GLXContext ctx;
	XSetWindowAttributes swa;
	Window win;
	GLuint tex;
	GLubyte image[16 * 16 * 4], tile[2 * 2 * 4] = {
		255, 0, 0, 255, 0, 255, 255, 255,
		0, 255, 0, 255, 0, 0, 255, 255
	};
	GLubyte *frame;
	int x, y, changed = 0, xmin = W, ymin = H, xmax = -1, ymax = -1;
	int failures = 0;

	if (!dpy || !(vi = glXChooseVisual(dpy, DefaultScreen(dpy), attrs)))
		return 2;
	ctx = glXCreateContext(dpy, vi, NULL, True);
	swa.colormap = XCreateColormap(dpy, RootWindow(dpy, vi->screen),
		vi->visual, AllocNone);
	swa.event_mask = StructureNotifyMask;
	win = XCreateWindow(dpy, RootWindow(dpy, vi->screen), 0, 0,
		W, H, 0, vi->depth, InputOutput, vi->visual,
		CWColormap | CWEventMask, &swa);
	XMapWindow(dpy, win);
	XSync(dpy, False);
	if (!ctx || !glXMakeCurrent(dpy, win, ctx))
		return 2;
	printf("renderer: %s\n", glGetString(GL_RENDERER));
	frame = malloc(W * H * 4);
	if (!frame)
		return 2;
	for (x = 0; x < 16 * 16; x++) {
		image[4*x] = 51;
		image[4*x+1] = 255;
		image[4*x+2] = 102;
		image[4*x+3] = 255;
	}
	glViewport(0, 0, W, H);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrtho(0, W, 0, H, -1, 1);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glDisable(GL_DEPTH_TEST);
	glClearColor(0, 0, 0, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0,
		GL_RGBA, GL_UNSIGNED_BYTE, tile);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexCoord2f(0.25f, 0.25f);
	glEnable(GL_TEXTURE_2D);
	glRasterPos2i(50, 50);
	glDrawPixels(16, 16, GL_RGBA, GL_UNSIGNED_BYTE, image);
	glFinish();
	glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, frame);
	for (y = 0; y < H; y++)
		for (x = 0; x < W; x++) {
			GLubyte *p = frame + 4 * (y * W + x);

			if (p[0] || p[1] || p[2]) {
				changed++;
				if (x < xmin) xmin = x;
				if (y < ymin) ymin = y;
				if (x > xmax) xmax = x;
				if (y > ymax) ymax = y;
			}
		}
	printf("changed %d bbox (%d,%d)-(%d,%d)\n",
		changed, xmin, ymin, xmax, ymax);
	if (changed != 256 || xmin != 50 || ymin != 50 ||
	    xmax != 65 || ymax != 65)
		failures++;
	for (x = 0; x < 2; x++) {
		GLubyte *p = frame + 4 * ((50 + 8 * x) * W + 50 + 8 * x);

		printf("sample %d: %u/%u/%u/%u\n", x,
			p[0], p[1], p[2], p[3]);
		if (abs((int)p[0] - 51) > 2 || p[1] > 2 || p[2] > 2)
			failures++;
	}
	/* The same shader variant with a changed constant coordinate and a
	 * doubled pixel zoom must still use both hardware samplers. */
	glTexCoord2f(0.75f, 0.25f);
	glPixelZoom(2.0f, 2.0f);
	glRasterPos2i(100, 100);
	glDrawPixels(16, 16, GL_RGBA, GL_UNSIGNED_BYTE, image);
	glFinish();
	glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, frame);
	for (y = 0; y < H; y++)
		for (x = 0; x < W; x++) {
			GLubyte *p = frame + 4 * (y * W + x);

			if (p[0] || p[1] || p[2]) {
				if (x < xmin) xmin = x;
				if (y < ymin) ymin = y;
				if (x > xmax) xmax = x;
				if (y > ymax) ymax = y;
			}
		}
	{
		GLubyte *p = frame + 4 * (116 * W + 116);

		printf("zoomed sample: %u/%u/%u/%u; bbox (%d,%d)-(%d,%d)\n",
			p[0], p[1], p[2], p[3], xmin, ymin, xmax, ymax);
		if (p[0] > 2 || abs((int)p[1] - 255) > 2 ||
		    abs((int)p[2] - 102) > 2 ||
		    xmax != 131 || ymax != 131)
			failures++;
	}
	printf("== %s: %d failure(s) ==\n", failures ? "FAIL" : "PASS", failures);
	free(frame);
	glXMakeCurrent(dpy, None, NULL);
	glXDestroyContext(dpy, ctx);
	XDestroyWindow(dpy, win);
	XCloseDisplay(dpy);
	return failures ? 1 : 0;
}
