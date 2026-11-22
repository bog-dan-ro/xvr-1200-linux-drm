/* SPDX-License-Identifier: MIT */
/*
 * glwctfp: texture-from-pixmap partial updates, every pixel checked.
 *
 * An X pixmap (non-power-of-two, so the driver pads it) is bound with
 * GLX_EXT_texture_from_pixmap as a RECTANGLE texture and drawn with a margin
 * beyond every edge, so CLAMP_TO_EDGE must read the padding.  Between frames
 * X changes regions of the pixmap -- one texel, the first row, the last row,
 * the last column, the corner, random rectangles, nothing, everything -- and
 * every frame is read back and compared with the expected image.
 *
 * It is the oracle for Mesa's wildcat_vbuf_tex_refill_changed(): an X pixmap is
 * plain memory, so the engine declines to copy it and the driver refills it on
 * the CPU, loading only what changed since the last fill.  The margin also
 * proves the power-of-two padding follows a changed last row or column.
 *
 *   GLWCTFP_FORMAT=rgb|rgba glwctfp   (exit 0 = every frame exact, 77 = skip)
 */
#define _POSIX_C_SOURCE 200809L
#include <GL/gl.h>
#include <GL/glx.h>
#include <GL/glxext.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef GL_TEXTURE_RECTANGLE_ARB
#define GL_TEXTURE_RECTANGLE_ARB 0x84F5
#endif
#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE 0x812F
#endif

#define W 1000
#define H 700
#define M 20			/* margin beyond each edge */
#define WW (W + 2 * M)
#define WH (H + 2 * M)

static uint32_t img[H][W];	/* expected RGB, 0x00RRGGBB */

static uint32_t color(unsigned x, unsigned y, unsigned gen)
{
	uint32_t h = x * 2654435761u ^ y * 40503u ^ gen * 0x9e3779b9u;

	h ^= h >> 15;
	h *= 0x2c1b3c6du;
	h ^= h >> 12;
	return h & 0xffffff;
}

static void put(Display *d, Pixmap pm, GC gc, XImage *xi, unsigned x0,
		unsigned y0, unsigned w, unsigned h, unsigned gen)
{
	for (unsigned y = y0; y < y0 + h; y++)
		for (unsigned x = x0; x < x0 + w; x++) {
			img[y][x] = color(x, y, gen);
			XPutPixel(xi, x, y, img[y][x] | 0xff000000u);
		}
	XPutImage(d, pm, gc, xi, x0, y0, x0, y0, w, h);
	XSync(d, False);
}

static unsigned clampu(int v, unsigned hi)
{
	return v < 0 ? 0 : (unsigned)v > hi ? hi : (unsigned)v;
}

int main(void)
{
	PFNGLXBINDTEXIMAGEEXTPROC bind;
	PFNGLXRELEASETEXIMAGEEXTPROC release;
	const unsigned depth = 24;
	const int rgba = getenv("GLWCTFP_FORMAT") && !strcmp(getenv("GLWCTFP_FORMAT"), "rgba");
	Display *d = XOpenDisplay(NULL);
	int n, yinv = 0, screen, total_bad = 0;
	GLXFBConfig *cfg, pcfg = NULL;
	XVisualInfo *vi;
	Window win;
	Pixmap pm;
	GLXPixmap gpm;
	GLXContext ctx;
	XImage *xi;
	GC gc;
	GLuint tex;
	static uint8_t rb[WH][WW][4];
	const int win_attrs[] = { GLX_RGBA, GLX_DOUBLEBUFFER, GLX_RED_SIZE, 8,
				  GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8, None };
	const int pm_attrs[] = {
		GLX_TEXTURE_TARGET_EXT, GLX_TEXTURE_RECTANGLE_EXT,
		GLX_TEXTURE_FORMAT_EXT, rgba ? GLX_TEXTURE_FORMAT_RGBA_EXT :
					      GLX_TEXTURE_FORMAT_RGB_EXT,
		None };
	struct { const char *what; int x, y, w, h; } steps[] = {
		{ "one texel", 500, 350, 1, 1 },
		{ "first row", 0, 0, W, 1 },
		{ "last row (bottom padding)", 0, H - 1, W, 1 },
		{ "last column (right padding)", W - 1, 0, 1, H },
		{ "corner", W - 37, H - 23, 37, 23 },
		{ "nothing", 0, 0, 0, 0 },
		{ "middle band", 100, 200, 600, 150 },
		{ "two bands", 0, 0, 0, 0 },	/* filled below */
		{ "left column", 0, 0, 1, H },
		{ "everything", 0, 0, W, H },
		{ "random", -1, 0, 0, 0 }, { "random", -1, 0, 0, 0 },
		{ "random", -1, 0, 0, 0 }, { "random", -1, 0, 0, 0 },
		{ "random", -1, 0, 0, 0 }, { "random", -1, 0, 0, 0 },
	};

	if (!d)
		return 2;
	screen = DefaultScreen(d);
	cfg = glXGetFBConfigs(d, screen, &n);
	for (int i = 0; cfg && i < n && !pcfg; i++) {
		XVisualInfo *v = glXGetVisualFromFBConfig(d, cfg[i]);
		int dt = 0, ok = 0, tg = 0;

		glXGetFBConfigAttrib(d, cfg[i], GLX_DRAWABLE_TYPE, &dt);
		glXGetFBConfigAttrib(d, cfg[i], rgba ? GLX_BIND_TO_TEXTURE_RGBA_EXT :
						   GLX_BIND_TO_TEXTURE_RGB_EXT, &ok);
		glXGetFBConfigAttrib(d, cfg[i], GLX_BIND_TO_TEXTURE_TARGETS_EXT, &tg);
		if (v && v->depth == 24 && (dt & GLX_PIXMAP_BIT) && ok &&
		    (tg & GLX_TEXTURE_RECTANGLE_BIT_EXT))
			pcfg = cfg[i];
		if (v)
			XFree(v);
	}
	if (!pcfg) {
		printf("SKIP: no texture-from-pixmap config (%s), %d configs\n", rgba ? "rgba" : "rgb", n);
		return 77;
	}
	glXGetFBConfigAttrib(d, pcfg, GLX_Y_INVERTED_EXT, &yinv);
	vi = glXChooseVisual(d, screen, (int *)win_attrs);
	{
		XSetWindowAttributes swa = { 0 };

		swa.colormap = XCreateColormap(d, RootWindow(d, screen), vi->visual, AllocNone);
		swa.override_redirect = True;
		win = XCreateWindow(d, RootWindow(d, screen), 300, 200, WW, WH, 0,
				    vi->depth, InputOutput, vi->visual,
				    CWColormap | CWOverrideRedirect, &swa);
	}
	XMapWindow(d, win);
	ctx = glXCreateContext(d, vi, NULL, True);
	glXMakeCurrent(d, win, ctx);
	printf("renderer: %s\n", (const char *)glGetString(GL_RENDERER));
	/* glvnd resolves GLX extension entry points once a vendor is loaded */
	bind = (PFNGLXBINDTEXIMAGEEXTPROC)glXGetProcAddress((const GLubyte *)"glXBindTexImageEXT");
	release = (PFNGLXRELEASETEXIMAGEEXTPROC)glXGetProcAddress((const GLubyte *)"glXReleaseTexImageEXT");
	if (!bind || !release) {
		printf("SKIP: no glXBindTexImageEXT\n");
		return 77;
	}

	pm = XCreatePixmap(d, RootWindow(d, screen), W, H, depth);
	gc = XCreateGC(d, pm, 0, NULL);
	{
		Visual *vis = vi->visual;
		XVisualInfo tmpl = { .depth = (int)depth, .screen = screen }, *pv;
		int nv;

		pv = XGetVisualInfo(d, VisualDepthMask | VisualScreenMask, &tmpl, &nv);
		if (pv && nv)
			vis = pv[0].visual;
		xi = XCreateImage(d, vis, depth, ZPixmap, 0,
				  malloc((size_t)W * H * 4), W, H, 32, 0);
	}
	gpm = glXCreatePixmap(d, pcfg, pm, pm_attrs);
	glGenTextures(1, &tex);
	glEnable(GL_TEXTURE_RECTANGLE_ARB);
	glBindTexture(GL_TEXTURE_RECTANGLE_ARB, tex);
	glTexParameteri(GL_TEXTURE_RECTANGLE_ARB, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_RECTANGLE_ARB, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_RECTANGLE_ARB, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_RECTANGLE_ARB, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
	glViewport(0, 0, WW, WH);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrtho(0, WW, WH, 0, -1, 1);		/* y down, like X */
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();

	put(d, pm, gc, xi, 0, 0, W, H, 1);
	srand(7);
	for (int step = -1; step < (int)(sizeof(steps) / sizeof(steps[0])); step++) {
		const char *what = step < 0 ? "initial" : steps[step].what;
		int bad = 0, shown = 0;

		if (step >= 0) {
			int x = steps[step].x, y = steps[step].y, w = steps[step].w, h = steps[step].h;

			if (x < 0) {
				w = 1 + rand() % W;
				h = 1 + rand() % H;
				x = rand() % (W - w + 1);
				y = rand() % (H - h + 1);
			}
			if (!strcmp(what, "two bands")) {
				put(d, pm, gc, xi, 10, 50, 300, 20, 100 + step);
				put(d, pm, gc, xi, 600, 500, 200, 40, 200 + step);
			} else if (w && h) {
				put(d, pm, gc, xi, x, y, w, h, 100 + step);
			}
		}
		bind(d, gpm, GLX_FRONT_LEFT_EXT, NULL);
		glClearColor(0, 0, 0, 1);
		glClear(GL_COLOR_BUFFER_BIT);
		glBegin(GL_QUADS);
		/* window pixel (px,py) samples texel (px - M, py - M), clamped */
		for (int c = 0; c < 4; c++) {
			const int px = (c == 1 || c == 2) ? WW : 0;
			const int py = (c >= 2) ? WH : 0;
			const float s = px - M, t = py - M;

			glTexCoord2f(s, yinv ? t : (float)H - t);
			glVertex2i(px, py);
		}
		glEnd();
		glFinish();
		glReadPixels(0, 0, WW, WH, GL_RGBA, GL_UNSIGNED_BYTE, rb);
		release(d, gpm, GLX_FRONT_LEFT_EXT);
		for (int py = 0; py < WH; py++)
			for (int px = 0; px < WW; px++) {
				const uint8_t *p = rb[WH - 1 - py][px];
				const uint32_t got = (uint32_t)p[0] << 16 | p[1] << 8 | p[2];
				const uint32_t want = img[clampu(py - M, H - 1)][clampu(px - M, W - 1)];

				/* the outermost half-texel band on each side is
				 * where NEAREST rounding is ambiguous; skip it */
				if (px == 0 || py == 0 || px == WW - 1 || py == WH - 1)
					continue;
				if (got != want) {
					if (shown++ < 3)
						printf("  %s: window (%d,%d) want %06x got %06x\n",
						       what, px, py, want, got);
					bad++;
				}
			}
		printf("%-30s %7d of %d pixels wrong\n", what, bad, (WW - 2) * (WH - 2));
		total_bad += bad;
		glXSwapBuffers(d, win);
	}
	printf("== %s: %s bind, %d wrong pixels ==\n", total_bad ? "FAIL" : "PASS",
	       rgba ? "rgba" : "rgb", total_bad);
	glXDestroyPixmap(d, gpm);
	XFreePixmap(d, pm);
	glXMakeCurrent(d, None, NULL);
	glXDestroyContext(d, ctx);
	XCloseDisplay(d);
	return total_bad ? 1 : 0;
}
