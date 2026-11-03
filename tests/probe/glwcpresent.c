// SPDX-License-Identifier: MIT
/* X :1 must be 640x480, with no WM. Arguments 8/16 check native MSAA
 * swaps; 0 checks native -> software -> native presentation in one context.
 * gcc -O2 -Wall -Wextra glwcpresent.c -lGL -lX11 -o glwcpresent
 */
#define GL_GLEXT_PROTOTYPES
#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int state_ok(int samples)
{
	char buf[16384];
	FILE *f = fopen("/sys/kernel/debug/dri/0/wildcat_state", "r");
	size_t n;

	if (!f)
		return 0;
	n = fread(buf, 1, sizeof(buf) - 1, f);
	buf[n] = 0;
	fclose(f);
	if (!strstr(buf, "engine_wedged     0\n"))
		return 0;
	if (!samples)
		return 1;
	return strstr(buf, samples == 8 ? "msaa_msctrl       0x000011df\n" :
		      "msaa_msctrl       0x000001cf\n") &&
		strstr(buf, "msaa_active       1\n") &&
		strstr(buf, "msaa_owner        held\n") &&
		strstr(buf, "double_buf_owner  held\n");
}

int main(int argc, char **argv)
{
	int samples = argc == 2 ? atoi(argv[1]) : 8;
	int attrs[] = {GLX_X_RENDERABLE, True, GLX_DRAWABLE_TYPE, GLX_WINDOW_BIT,
		GLX_RENDER_TYPE, GLX_RGBA_BIT, GLX_DOUBLEBUFFER, True,
		GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8,
		GLX_ALPHA_SIZE, 0, GLX_DEPTH_SIZE, 0, GLX_STENCIL_SIZE, 0,
		GLX_SAMPLE_BUFFERS, samples ? 1 : 0, GLX_SAMPLES, samples, None};
	Display *d = XOpenDisplay(NULL);
	GLXFBConfig *configs, selected = NULL;
	XVisualInfo *vi;
	XSetWindowAttributes wa = {.override_redirect = True};
	GLXContext ctx;
	Window win;
	int count = 0, i, failed = 0;
	unsigned rgb[] = {0xff0000, 0x00ff00, 0x0000ff};

	if (!d || (samples != 0 && samples != 8 && samples != 16) ||
	    DisplayWidth(d, DefaultScreen(d)) != 640 ||
	    DisplayHeight(d, DefaultScreen(d)) != 480) return 2;
	configs = glXChooseFBConfig(d, DefaultScreen(d), attrs, &count);
	for (i = 0; configs && i < count; i++) {
		int got;

		glXGetFBConfigAttrib(d, configs[i], GLX_SAMPLES, &got);
		if (got == samples) {
			selected = configs[i];
			break;
		}
	}
	if (!selected || !(vi = glXGetVisualFromFBConfig(d, selected))) return 2;
	wa.colormap = XCreateColormap(d, RootWindow(d, vi->screen), vi->visual, AllocNone);
	win = XCreateWindow(d, RootWindow(d, vi->screen), 0, 0, 640, 480, 0,
		vi->depth, InputOutput, vi->visual, CWColormap | CWOverrideRedirect, &wa);
	XMapRaised(d, win);
	XSync(d, False);
	ctx = glXCreateNewContext(d, selected, GLX_RGBA_TYPE, NULL, True);
	if (!ctx || !glXMakeCurrent(d, win, ctx)) return 2;
	printf("renderer %s; samples %d\n", glGetString(GL_RENDERER), samples);
	if (!strstr((const char *)glGetString(GL_RENDERER), "native draw submission")) return 2;
	glViewport(0, 0, 640, 480);
	glEnable(GL_MULTISAMPLE);
	glDisable(GL_DITHER);
	for (i = 0; i < (samples ? 3 : 6); i++) {
		XImage *im;
		unsigned pixel;
		unsigned color = rgb[i % 3];
		GLuint texture = 0;
		int owned;

		glClearColor(0, 0, 0, 1);
		glClear(GL_COLOR_BUFFER_BIT);
		if (!samples && i >= 2 && i < 4) {
			GLbyte texel[4] = {color & 0xff0000 ? 127 : 0,
				color & 0xff00 ? 127 : 0, color & 0xff ? 127 : 0, 127};

			glGenTextures(1, &texture);
			glBindTexture(GL_TEXTURE_2D, texture);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
			glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8_SNORM, 1, 1, 0,
				GL_RGBA, GL_BYTE, texel);
			glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
			glEnable(GL_TEXTURE_2D); /* SNORM is a proved softpipe diversion. */
		} else {
			glDisable(GL_TEXTURE_2D);
		}
		glColor3ub((color >> 16) & 255, (color >> 8) & 255, color & 255);
		glBegin(GL_TRIANGLES);
		glVertex2f(-1, -1); glVertex2f(1, -1); glVertex2f(1, 1);
		glVertex2f(-1, -1); glVertex2f(1, 1); glVertex2f(-1, 1);
		glEnd();
		glXSwapBuffers(d, win);
		glFinish();
		XSync(d, False);
		im = XGetImage(d, win, 160, 120, 1, 1, AllPlanes, ZPixmap);
		pixel = im ? XGetPixel(im, 0, 0) & 0xffffff : 0;
		owned = state_ok(samples);
		printf("frame %d X=%06x want=%06x state-ok=%d\n", i, pixel, color, owned);
		failed += !im || pixel != color || !owned || glGetError() != GL_NO_ERROR;
		if (im) XDestroyImage(im);
		if (texture) glDeleteTextures(1, &texture);
		if (!owned)
			break;
	}
	glXMakeCurrent(d, None, NULL);
	glXDestroyContext(d, ctx);
	XDestroyWindow(d, win);
	XFreeColormap(d, wa.colormap);
	XFree(vi);
	XFree(configs);
	XCloseDisplay(d);
	printf("== %s: %d failure(s) ==\n", failed ? "FAIL" : "PASS", failed);
	return !!failed;
}
