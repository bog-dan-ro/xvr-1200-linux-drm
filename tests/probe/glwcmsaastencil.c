// SPDX-License-Identifier: MIT
/* Native-window 4x MSAA with stencil at the bounded 640x480 mode. */
#define _DEFAULT_SOURCE
#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <glob.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef GL_MULTISAMPLE
#define GL_MULTISAMPLE 0x809d
#define GL_SAMPLE_BUFFERS 0x80a8
#define GL_SAMPLES 0x80a9
#endif
#ifndef GLX_SAMPLE_BUFFERS
#define GLX_SAMPLE_BUFFERS 100000
#define GLX_SAMPLES 100001
#endif

#define WIDTH 640
#define HEIGHT 480

static int failures;

static void check(int ok, const char *what)
{
	printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what);
	if (!ok)
		failures++;
}

static int state_has(const char *needle)
{
	glob_t paths = {0};
	char buf[8192];
	FILE *f;
	size_t n;
	int found = 0;

	if (glob("/sys/kernel/debug/dri/*/wildcat_state", 0, NULL,
		 &paths) || !paths.gl_pathc)
		goto done;
	f = fopen(paths.gl_pathv[0], "r");
	if (!f)
		goto done;
	n = fread(buf, 1, sizeof(buf) - 1, f);
	fclose(f);
	buf[n] = '\0';
	found = strstr(buf, needle) != NULL;
done:
	globfree(&paths);
	return found;
}

static unsigned count_partial(unsigned char *pixels)
{
	unsigned n = 0;

	for (unsigned y = 0; y < HEIGHT; y++)
		for (unsigned x = 0; x < WIDTH; x++) {
			unsigned r = pixels[4 * (y * WIDTH + x)];

			if (r > 8 && r < 247)
				n++;
		}
	return n;
}

static unsigned draw_triangle(unsigned char *pixels, int multisample)
{
	if (multisample)
		glEnable(GL_MULTISAMPLE);
	else
		glDisable(GL_MULTISAMPLE);
	glClearColor(0, 0, 0, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	glColor4f(1, 0, 0, 1);
	glBegin(GL_TRIANGLES);
	glVertex2f(100.2f, 100.2f);
	glVertex2f(540.2f, 100.2f);
	glVertex2f(100.2f, 440.2f);
	glEnd();
	glFinish();
	glReadBuffer(GL_BACK);
	glReadPixels(0, 0, WIDTH, HEIGHT, GL_RGBA, GL_UNSIGNED_BYTE,
		     pixels);
	return count_partial(pixels);
}

int main(void)
{
	static int attrs[] = {
		GLX_X_RENDERABLE, True, GLX_DRAWABLE_TYPE, GLX_WINDOW_BIT,
		GLX_RENDER_TYPE, GLX_RGBA_BIT, GLX_DOUBLEBUFFER, True,
		GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8,
		GLX_ALPHA_SIZE, 0, GLX_DEPTH_SIZE, 24, GLX_STENCIL_SIZE, 8,
		GLX_SAMPLE_BUFFERS, 1, GLX_SAMPLES, 4, None
	};
	Display *dpy = NULL;
	GLXFBConfig *configs = NULL;
	XVisualInfo *vi = NULL;
	GLXContext ctx = NULL;
	Colormap cmap = None;
	Window win = None;
	unsigned char *pixels = NULL;
	const char *renderer;
	unsigned plain, ms;
	int nconfigs = 0, sample_buffers = 0, samples = 0;
	int changed_mode = 0;

	if (system("xrandr -s 640x480") != 0) {
		fprintf(stderr, "could not set 640x480 mode\n");
		return 1;
	}
	changed_mode = 1;
	dpy = XOpenDisplay(NULL);
	if (!dpy || DisplayWidth(dpy, DefaultScreen(dpy)) != WIDTH ||
	    DisplayHeight(dpy, DefaultScreen(dpy)) != HEIGHT) {
		check(0, "640x480 scanout is active");
		goto done;
	}
	configs = glXChooseFBConfig(dpy, DefaultScreen(dpy), attrs,
				    &nconfigs);
	check(configs && nconfigs > 0, "an exact 4x stencil XRGB GLX config exists");
	if (!configs || !nconfigs)
		goto done;
	vi = glXGetVisualFromFBConfig(dpy, configs[0]);
	if (!vi) {
		check(0, "4x stencil visual exists");
		goto done;
	}
	cmap = XCreateColormap(dpy, RootWindow(dpy, vi->screen),
			       vi->visual, AllocNone);
	{
		XSetWindowAttributes wa = {.colormap = cmap};

		win = XCreateWindow(dpy, RootWindow(dpy, vi->screen), 0, 0,
				    WIDTH, HEIGHT, 0, vi->depth, InputOutput,
				    vi->visual, CWColormap, &wa);
	}
	XMapRaised(dpy, win);
	XSync(dpy, False);
	ctx = glXCreateNewContext(dpy, configs[0], GLX_RGBA_TYPE, NULL,
				  True);
	check(ctx && glXMakeCurrent(dpy, win, ctx),
	      "4x stencil context is current on the native window");
	if (!ctx || glXGetCurrentContext() != ctx)
		goto done;
	renderer = (const char *)glGetString(GL_RENDERER);
	glGetIntegerv(GL_SAMPLE_BUFFERS, &sample_buffers);
	glGetIntegerv(GL_SAMPLES, &samples);
	printf("renderer=%s sample_buffers=%d samples=%d\n",
	       renderer ? renderer : "(null)", sample_buffers, samples);
	check(renderer && strstr(renderer, "native draw submission"),
	      "native draw path is installed");
	check(sample_buffers == 1 && samples == 4,
	      "GL reports one buffer with four samples");
	if (sample_buffers != 1 || samples != 4)
		goto done;
	pixels = malloc((size_t)WIDTH * HEIGHT * 4);
	check(pixels != NULL, "readback buffer allocated");
	if (!pixels)
		goto done;
	glViewport(0, 0, WIDTH, HEIGHT);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrtho(0, WIDTH, 0, HEIGHT, -1, 1);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_STENCIL_TEST);
	glDisable(GL_BLEND);
	glDisable(GL_DITHER);
	glClearColor(0, 0, 0, 1);
	glClearStencil(0);
	glStencilMask(0xff);
	glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT |
		GL_STENCIL_BUFFER_BIT);
	glEnable(GL_STENCIL_TEST);
	glStencilFunc(GL_ALWAYS, 1, 0xff);
	glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
	glColor4f(0, 0, 0, 1);
	glBegin(GL_TRIANGLES);
	glVertex2f(160, 160);
	glVertex2f(440, 160);
	glVertex2f(160, 400);
	glEnd();
	glStencilFunc(GL_EQUAL, 1, 0xff);
	glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
	glColor4f(1, 0, 0, 1);
	glBegin(GL_TRIANGLES);
	glVertex2f(0, 0);
	glVertex2f(WIDTH, 0);
	glVertex2f(0, HEIGHT);
	glEnd();
	glBegin(GL_TRIANGLES);
	glVertex2f(WIDTH, 0);
	glVertex2f(WIDTH, HEIGHT);
	glVertex2f(0, HEIGHT);
	glEnd();
	glFinish();
	glReadBuffer(GL_BACK);
	glReadPixels(0, 0, WIDTH, HEIGHT, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
	printf("stencil inside=%u outside=%u\n",
	       pixels[4 * (200 * WIDTH + 200)],
	       pixels[4 * (400 * WIDTH + 500)]);
	check(pixels[4 * (200 * WIDTH + 200)] > 240 &&
	      pixels[4 * (400 * WIDTH + 500)] < 8,
	      "native stencil write and compare mask the red draw");
	glDisable(GL_STENCIL_TEST);
	plain = draw_triangle(pixels, 0);
	ms = draw_triangle(pixels, 1);
	printf("plain_partial=%u msaa4_stencil_partial=%u\n", plain, ms);
	check(plain == 0 && ms > 100,
	      "4x stencil resolve adds fractional edge coverage");
	check(glGetError() == GL_NO_ERROR, "draw and readback have no GL error");
	check(state_has("msaa_active       1") &&
	      state_has("msaa_msctrl       0x000021ef") &&
	      state_has("msaa_store        base_tile"),
	      "kernel owns the 4x stencil store and selected the exact MSCTRL word");
done:
	free(pixels);
	if (dpy && ctx) {
		glXMakeCurrent(dpy, None, NULL);
		glXDestroyContext(dpy, ctx);
	}
	if (dpy && win)
		XDestroyWindow(dpy, win);
	if (dpy && cmap)
		XFreeColormap(dpy, cmap);
	if (vi)
		XFree(vi);
	if (configs)
		XFree(configs);
	if (dpy)
		XCloseDisplay(dpy);
	if (changed_mode) {
		for (int i = 0; i < 40 && !state_has("msaa_active       0"); i++)
			usleep(50000);
		check(state_has("msaa_active       0") &&
		      state_has("msaa_owner        none"),
		      "context release drops store ownership");
		check(system("xrandr -s 1024x768") == 0,
		      "1024x768 scanout is restored");
	}
	printf("== %s: %d failure(s) ==\n",
	       failures ? "FAIL" : "PASS", failures);
	return failures ? 1 : 0;
}
