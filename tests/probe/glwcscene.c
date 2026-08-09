// SPDX-License-Identifier: MIT
/*
 * glwcscene -- wc3dscene's scene, through X and Mesa.
 *
 * tests/probe/wc3dscene.c measures the hardware by going straight to the DRM
 * ABI: no Mesa, no X, no game.  This renders the IDENTICAL scene -- same
 * generator, same seed, same camera, same per-frame rotation, same triangle
 * count and size -- through GLX and the Wildcat Gallium driver, so the two
 * numbers subtract.  What is left is the cost of the stack above the command
 * stream.
 *
 * Same measurement protocol as wc3dscene: reps of at least N seconds, median
 * reported with the spread, so a single run is comparable to the other one.
 *
 * The GL is deliberately plain fixed-function GL 1.x -- glVertexPointer,
 * glColorPointer, glDrawArrays(GL_TRIANGLES), glLoadMatrixf -- because that is
 * exactly the shape the driver's hardware-T&L path recovers a matrix from.
 * WILDCAT_HWTL=0 puts the draw module back and gives the "pre" arm:
 *
 *   WILDCAT_HWTL=0  draw module transforms, clips, culls on the CPU  ("pre")
 *   default         geometry engine transforms, clips and culls      ("hwtl")
 *
 * -c enables GL_CULL_FACE, matching wc3dscene -c.
 *
 * Needs an X server whose screen is the scanout size, and the Mesa devenv with
 * WILDCAT_NATIVE -- run bare it silently uses the softpipe bootstrap and
 * measures nothing.  GL_RENDERER is printed so a result can never be misread.
 * Run under benchlock.sh.
 *
 *   cc -O2 -Wall -Wextra -o glwcscene glwcscene.c -lX11 -lGL -lm
 *   DISPLAY=:1 meson devenv -C b-wildcat env WILDCAT_NATIVE=1 \
 *       ./glwcscene -t 6285 -T 10 -r 3 -s 0.3
 */
#define _GNU_SOURCE
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>

/* ---- the scene, byte-for-byte wc3dscene's ------------------------------- */

struct tri { float v[3][6]; };		/* per vertex: r,g,b,x,y,z */
static struct tri *scene;

static uint64_t rng_s = 0x2545f4914f6cdd1dull;
static double rnd(void)			/* deterministic, in [0,1) */
{
	rng_s ^= rng_s << 13; rng_s ^= rng_s >> 7; rng_s ^= rng_s << 17;
	return (double)((rng_s >> 11) & 0xffffffffu) / 4294967296.0;
}

static void build_scene(unsigned n, float size)
{
	unsigned i, v;

	scene = malloc((size_t)n * sizeof(*scene));
	if (!scene) { fprintf(stderr, "scene alloc failed\n"); exit(1); }
	for (i = 0; i < n; i++) {
		float cx = (float)(rnd() * 4.0 - 2.0);
		float cy = (float)(rnd() * 3.0 - 1.5);
		float cz = (float)(rnd() * 4.0 - 2.0);

		for (v = 0; v < 3; v++) {
			scene[i].v[v][0] = (float)rnd();
			scene[i].v[v][1] = (float)rnd();
			scene[i].v[v][2] = (float)rnd();
			scene[i].v[v][3] = cx + (float)((rnd() - 0.5) * 2.0) * size;
			scene[i].v[v][4] = cy + (float)((rnd() - 0.5) * 2.0) * size;
			scene[i].v[v][5] = cz;
		}
	}
}

/*
 * wc3dscene's matrices are row-major for a column vector; GL wants column-major
 * for the same convention, i.e. the transpose.  Building them here in GL's
 * order and letting glLoadMatrixf take them keeps the two programs' cameras
 * identical without a transpose step that could silently differ.
 */
static void gl_perspective(float m[16], float fovy_deg, float aspect,
			   float zn, float zf)
{
	float f = 1.0f / tanf(fovy_deg * 3.14159265f / 360.0f);

	memset(m, 0, 16 * sizeof(float));
	m[0]  = f / aspect;
	m[5]  = f;
	m[10] = (zf + zn) / (zn - zf);
	m[11] = -1.0f;
	m[14] = 2.0f * zf * zn / (zn - zf);
}

static double now_s(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static int cmp_double(const void *a, const void *b)
{
	double x = *(const double *)a, y = *(const double *)b;

	return x < y ? -1 : x > y ? 1 : 0;
}

int main(int argc, char **argv)
{
	static int attribs[] = {
		GLX_RGBA, GLX_DOUBLEBUFFER,
		GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8,
		GLX_DEPTH_SIZE, 24,
		None
	};
	Display *dpy;
	XVisualInfo *vi;
	GLXContext ctx;
	Colormap cmap;
	XSetWindowAttributes swa;
	Window win;
	unsigned tris = 4000, i, W, H;
	double min_s = 10.0, per_frame[16], sorted[16];
	int reps = 3, rep, cull = 0, noswap = 0, noclear = 0;
	float size = 0.05f, proj[16];
	float *verts, *cols;

	for (i = 1; i < (unsigned)argc; i++) {
		if (!strcmp(argv[i], "-t") && i + 1 < (unsigned)argc) tris = atoi(argv[++i]);
		else if (!strcmp(argv[i], "-T") && i + 1 < (unsigned)argc) min_s = atof(argv[++i]);
		else if (!strcmp(argv[i], "-r") && i + 1 < (unsigned)argc) reps = atoi(argv[++i]);
		else if (!strcmp(argv[i], "-s") && i + 1 < (unsigned)argc) size = atof(argv[++i]);
		else if (!strcmp(argv[i], "-c")) cull = 1;
		else if (!strcmp(argv[i], "-n")) noswap = 1;
		else if (!strcmp(argv[i], "-k")) noclear = 1;
		else {
			fprintf(stderr, "usage: %s [-t tris] [-s size] [-c] "
				"[-n] [-T secs/rep] [-r reps]\n"
				"       -n: draw and glFinish without swapping, "
				"which is what wc3dscene does\n", argv[0]);
			return 2;
		}
	}
	if (reps > 16) reps = 16;
	if (reps < 1) reps = 1;

	dpy = XOpenDisplay(NULL);
	if (!dpy) { fprintf(stderr, "cannot open display\n"); return 1; }
	W = (unsigned)DisplayWidth(dpy, DefaultScreen(dpy));
	H = (unsigned)DisplayHeight(dpy, DefaultScreen(dpy));
	vi = glXChooseVisual(dpy, DefaultScreen(dpy), attribs);
	if (!vi) { fprintf(stderr, "no matching GLX visual\n"); return 1; }
	ctx = glXCreateContext(dpy, vi, NULL, True);
	if (!ctx) { fprintf(stderr, "glXCreateContext failed\n"); return 1; }

	memset(&swa, 0, sizeof(swa));
	cmap = XCreateColormap(dpy, RootWindow(dpy, vi->screen), vi->visual,
			       AllocNone);
	swa.colormap = cmap;
	swa.override_redirect = True;		/* fullscreen-exclusive, no WM */
	win = XCreateWindow(dpy, RootWindow(dpy, vi->screen), 0, 0, W, H, 0,
			    vi->depth, InputOutput, vi->visual,
			    CWColormap | CWOverrideRedirect, &swa);
	XMapRaised(dpy, win);
	XSync(dpy, False);
	if (!glXMakeCurrent(dpy, win, ctx)) {
		fprintf(stderr, "glXMakeCurrent failed\n");
		return 1;
	}

	build_scene(tris, size);
	verts = malloc((size_t)tris * 9 * sizeof(float));
	cols  = malloc((size_t)tris * 9 * sizeof(float));
	if (!verts || !cols) { fprintf(stderr, "array alloc failed\n"); return 1; }
	for (i = 0; i < tris; i++) {
		unsigned v;

		for (v = 0; v < 3; v++) {
			cols [i * 9 + v * 3 + 0] = scene[i].v[v][0];
			cols [i * 9 + v * 3 + 1] = scene[i].v[v][1];
			cols [i * 9 + v * 3 + 2] = scene[i].v[v][2];
			verts[i * 9 + v * 3 + 0] = scene[i].v[v][3];
			verts[i * 9 + v * 3 + 1] = scene[i].v[v][4];
			verts[i * 9 + v * 3 + 2] = scene[i].v[v][5];
		}
	}

	printf("glwcscene: %u triangles/frame, size %.3f, %ux%u%s%s\n",
	       tris, size, W, H, cull ? ", GL_CULL_FACE" : "",
	       noswap ? ", no swap" : "");
	if (noclear)
		printf("  no glClear\n");
	printf("  GL_RENDERER: %s\n", (const char *)glGetString(GL_RENDERER));
	printf("  GL_VERSION:  %s\n", (const char *)glGetString(GL_VERSION));
	printf("  %d reps of >=%.1f s each\n\n", reps, min_s);

	glViewport(0, 0, (GLsizei)W, (GLsizei)H);
	glDisable(GL_DEPTH_TEST);		/* wc3dscene has none either */
	glDisable(GL_TEXTURE_2D);
	glDisable(GL_BLEND);
	glShadeModel(GL_SMOOTH);
	if (cull) {
		glEnable(GL_CULL_FACE);
		glCullFace(GL_BACK);
		glFrontFace(GL_CCW);
	} else {
		glDisable(GL_CULL_FACE);
	}
	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_COLOR_ARRAY);
	glVertexPointer(3, GL_FLOAT, 0, verts);
	glColorPointer(3, GL_FLOAT, 0, cols);

	gl_perspective(proj, 60.0f, (float)W / (float)H, 1.0f, 20.0f);
	glMatrixMode(GL_PROJECTION);
	glLoadMatrixf(proj);
	glMatrixMode(GL_MODELVIEW);

	for (rep = 0; rep < reps; rep++) {
		unsigned frames = 0;
		double t0 = now_s(), dt;

		do {
			/* -k drops the clear.  A fullscreen glClear costs the
			 * software colour shadow as well as the hardware
			 * CLEAR, and at 1920x1080 that turned out to be most
			 * of a frame -- so it has to be separable. */
			if (!noclear) {
				glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
				glClear(GL_COLOR_BUFFER_BIT);
			}
			glLoadIdentity();
			glTranslatef(0.0f, 0.0f, -8.0f);
			glRotatef((float)frames * 0.05f * 180.0f / 3.14159265f,
				  0.0f, 1.0f, 0.0f);
			glDrawArrays(GL_TRIANGLES, 0, (GLsizei)(tris * 3));
			/*
			 * wc3dscene draws and drains without presenting, so
			 * -n matches it exactly; swapping additionally pays
			 * the vertical-blanking wait, which the baseline
			 * measured at 9.7% of a game frame.
			 */
			if (!noswap)
				glXSwapBuffers(dpy, win);
			glFinish();
			frames++;
			dt = now_s() - t0;
		} while (dt < min_s);

		per_frame[rep] = dt * 1000.0 / frames;
		printf("  rep %d: %6u frames in %6.2f s   %8.3f ms/frame   "
		       "%7.3f Mtri/s\n", rep, frames, dt, per_frame[rep],
		       tris * frames / dt / 1e6);
	}

	memcpy(sorted, per_frame, (size_t)reps * sizeof(double));
	qsort(sorted, (size_t)reps, sizeof(double), cmp_double);
	printf("\n  MEDIAN %8.3f ms/frame   %7.3f Mtri/s   spread %.1f%%\n",
	       sorted[reps / 2], tris / sorted[reps / 2] / 1e3,
	       reps > 1 ? 100.0 * (sorted[reps - 1] - sorted[0]) / sorted[0] : 0.0);

	glXMakeCurrent(dpy, None, NULL);
	glXDestroyContext(dpy, ctx);
	XDestroyWindow(dpy, win);
	XCloseDisplay(dpy);
	return 0;
}
