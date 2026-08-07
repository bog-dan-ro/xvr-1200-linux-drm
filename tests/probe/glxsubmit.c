// SPDX-License-Identifier: MIT
/*
 * Does a direct GLX client under X actually reach the engine?
 *
 * This is the gate for the two permission blockers, and nothing more.  It
 * does NOT check pixels: the hardware renders the whole screen into VRAM
 * while DRI3 hands the client a window-sized system-RAM buffer, so what ends
 * up on screen is still wrong by design until the render-target model is
 * settled (findings/phase7_dri/glx_direct_rendering_gap_2026-08-07.md §3).
 *
 * What it does check is that the client is a real direct GLX client, that it
 * got our driver rather than swrast, and that a glClear reaches the kernel --
 * which it can only do if
 *
 *   1. the DDX handed it a usable device fd (DRI3 .open_client), and
 *   2. the kernel accepts submission from a non-master fd (DRM_AUTH).
 *
 * The kernel logs "CLEAR seq N ... colour <c>" for every accepted clear, so
 * the caller confirms by grepping dmesg for the distinctive colour printed
 * here.  Run it as:
 *
 *   DISPLAY=:1 meson devenv -C b-wildcat env WILDCAT_NATIVE=2 ./glxsubmit
 *
 * Build on the blade:
 *   cc -O2 -Wall -Wextra -o glxsubmit glxsubmit.c -lX11 -lGL
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>

/* Distinctive so the kernel's CLEAR log line is unmistakable. */
#define CLEAR_R 0.0f
#define CLEAR_G 1.0f
#define CLEAR_B 0.0f

static int failures;

static void check(int condition, const char *what)
{
	printf("  [%s] %s\n", condition ? "PASS" : "FAIL", what);
	if (!condition)
		failures++;
}

int main(void)
{
	static int attribs[] = {
		GLX_RGBA, GLX_DOUBLEBUFFER,
		GLX_RED_SIZE, 5, GLX_GREEN_SIZE, 5, GLX_BLUE_SIZE, 5,
		GLX_DEPTH_SIZE, 16,
		None
	};
	Display *dpy;
	XVisualInfo *vi;
	GLXContext ctx;
	Colormap cmap;
	XSetWindowAttributes swa;
	Window win;
	const char *renderer;
	int direct;

	dpy = XOpenDisplay(NULL);
	if (!dpy) { fprintf(stderr, "cannot open display\n"); return 1; }

	/* AVP's SDL 1.2 visual request: RGB 5/5/5, depth 16, double buffered. */
	vi = glXChooseVisual(dpy, DefaultScreen(dpy), attribs);
	if (!vi) { fprintf(stderr, "no matching GLX visual\n"); return 1; }

	ctx = glXCreateContext(dpy, vi, NULL, True /* direct */);
	if (!ctx) { fprintf(stderr, "glXCreateContext failed\n"); return 1; }

	memset(&swa, 0, sizeof(swa));
	cmap = XCreateColormap(dpy, RootWindow(dpy, vi->screen), vi->visual,
			       AllocNone);
	swa.colormap = cmap;
	swa.event_mask = StructureNotifyMask;
	win = XCreateWindow(dpy, RootWindow(dpy, vi->screen), 0, 0, 640, 480, 0,
			    vi->depth, InputOutput, vi->visual,
			    CWColormap | CWEventMask, &swa);
	XMapWindow(dpy, win);
	XSync(dpy, False);

	if (!glXMakeCurrent(dpy, win, ctx)) {
		fprintf(stderr, "glXMakeCurrent failed\n");
		return 1;
	}

	direct = glXIsDirect(dpy, ctx);
	renderer = (const char *)glGetString(GL_RENDERER);
	printf("renderer=%s\nversion=%s\ndirect=%s\n",
	       renderer ? renderer : "(null)",
	       (const char *)glGetString(GL_VERSION), direct ? "yes" : "no");

	printf("\n== a direct GLX client on our driver ==\n");
	check(direct, "the GLX context is direct");
	check(renderer && strstr(renderer, "Wildcat") != NULL,
	      "the client got the Wildcat driver, not swrast");

	printf("\n== reaching the engine ==\n");
	{
		GLint fb_red = -1, fb_depth = -1, dbl = -1;

		glGetIntegerv(GL_RED_BITS, &fb_red);
		glGetIntegerv(GL_DEPTH_BITS, &fb_depth);
		glGetIntegerv(GL_DOUBLEBUFFER, &dbl);
		printf("  drawable: red=%d depth=%d doublebuffered=%d\n",
		       fb_red, fb_depth, dbl);
	}
	glClearColor(CLEAR_R, CLEAR_G, CLEAR_B, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
	glFinish();
	check(glGetError() == GL_NO_ERROR, "the clear raised no GL error");

	/* AVP's own draw shape: indexed GL_TRIANGLES, unsigned-short indices,
	 * interleaved position + unsigned-byte colour. */
	{
		static const struct { float x, y, z; unsigned char r, g, b, a; }
		v[3] = {
			{  0.0f,  0.8f, 0.0f, 255,   0,   0, 255 },
			{ -0.8f, -0.8f, 0.0f,   0, 255,   0, 255 },
			{  0.8f, -0.8f, 0.0f,   0,   0, 255, 255 },
		};
		static const unsigned short idx[3] = { 0, 1, 2 };

		glViewport(0, 0, 640, 480);
		glMatrixMode(GL_PROJECTION);
		glLoadIdentity();
		glMatrixMode(GL_MODELVIEW);
		glLoadIdentity();
		glDisable(GL_DEPTH_TEST);
		glDisable(GL_CULL_FACE);
		glEnableClientState(GL_VERTEX_ARRAY);
		glEnableClientState(GL_COLOR_ARRAY);
		glVertexPointer(3, GL_FLOAT, sizeof(v[0]), &v[0].x);
		glColorPointer(4, GL_UNSIGNED_BYTE, sizeof(v[0]), &v[0].r);
		glDrawElements(GL_TRIANGLES, 3, GL_UNSIGNED_SHORT, idx);
		glDisableClientState(GL_COLOR_ARRAY);
		glDisableClientState(GL_VERTEX_ARRAY);
		glFinish();
		check(glGetError() == GL_NO_ERROR, "the draw raised no GL error");
	}
	printf("  expect a kernel CLEAR log line with colour ff%02x%02x%02x\n",
	       (int)(CLEAR_B * 255.0f + 0.5f), (int)(CLEAR_G * 255.0f + 0.5f),
	       (int)(CLEAR_R * 255.0f + 0.5f));
	printf("  (a submission refused for lack of master would have logged\n"
	       "   \"typed CLEAR failed: Permission denied\" above)\n");

	glXMakeCurrent(dpy, None, NULL);
	glXDestroyContext(dpy, ctx);
	XDestroyWindow(dpy, win);
	XCloseDisplay(dpy);
	printf("\n== %s: %d failure(s) ==\n", failures ? "FAIL" : "PASS",
	       failures);
	return failures ? 1 : 0;
}
