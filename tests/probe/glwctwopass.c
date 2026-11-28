// SPDX-License-Identifier: MIT
/*
 * glwctwopass -- does a lightmap pass land on every pixel the base pass drew?
 *
 * Quake II's gl1 renderer without multitexturing draws each world polygon
 * twice with the same vertices:
 *   pass 1  depth LEQUAL, depth writes ON, MODULATE, tightly packed arrays
 *           (glVertexPointer(3, ..., 0)), glDrawElements(GL_TRIANGLES);
 *   pass 2  depth LEQUAL, depth writes OFF, blend (ZERO, SRC_COLOR), the
 *           polygon's own vertices as an interleaved stride-28 array,
 *           glDrawArrays(GL_TRIANGLE_FAN).
 * A pass-2 pixel that fails LEQUAL keeps the unlit pass-1 colour: the bright
 * polygons of handoff 05.  This probe draws random convex polygons under
 * Quake II's projection (znear 4, zfar 4096, 90 degrees) through both
 * passes, with a black "lightmap", so a pass-2 pixel that was drawn is black
 * and one that was not is white.  Every polygon is classed by whether it
 * crosses the near plane, and the failing pixels are summed per class.
 *
 * Environment:
 *   DEPTHDUMP=file              write each non-PLAIN polygon's pass-1 depth
 *                               (24-bit, uint32) to file, and skip pass 2;
 *                               compare two dumps to see how two routes differ
 *   P1ROUTE=elements|fan|array|quads
 *                               pass-1 submission   (default elements)
 *   P2ROUTE=fan|elements|array|quads
 *                               pass-2 submission   (default fan)
 *                               quads: GL_QUADS for four-vertex polygons,
 *                               a fan for the rest
 *   P2STRIDE=1|0                pass 2 interleaved (default) or packed
 *   NPOLY=n                     random polygons (default 400)
 *   SEED=n
 *
 * Build and run on the blade (X must be UP):
 *   gcc -O2 -Wall -Wextra -std=c99 -o glwctwopass glwctwopass.c -lGL -lX11 -lm
 *   /root/wildcat/bench/mesa-run.sh env WILDCAT_NATIVE=1 DISPLAY=:0 \
 *      /root/wildcat/probe/glwctwopass
 */
#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SZ 256
#define MAXV 6
#define VSZ 7 /* Quake II's VERTEXSIZE: xyz, st, lightmap st */

enum { CLASS_PLAIN, CLASS_NEAR, CLASS_EDGE, CLASS_COUNT };
static const char *const class_name[CLASS_COUNT] = {
	"inside the frustum", "crosses the near plane", "crosses a screen edge"
};

static GLuint tex_white, tex_black;

static unsigned seed = 1;
static float frand(float lo, float hi)
{
	seed = seed * 1103515245u + 12345u;
	return lo + (hi - lo) * (float)((seed >> 8) & 0xffffff) / 16777216.0f;
}

static GLuint make_tex(unsigned char v)
{
	unsigned char t[16 * 16 * 4];
	GLuint id;
	unsigned i;

	for (i = 0; i < sizeof(t); i += 4) {
		t[i] = t[i + 1] = t[i + 2] = v;
		t[i + 3] = 255;
	}
	glGenTextures(1, &id);
	glBindTexture(GL_TEXTURE_2D, id);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 16, 16, 0, GL_RGBA,
		     GL_UNSIGNED_BYTE, t);
	return id;
}

static void draw_pass(const char *route, int n, const float *v /* n * VSZ */,
		      int stride_interleaved, int second)
{
	static float vtx[MAXV * 3], st[MAXV * 2];
	static GLushort idx[(MAXV - 2) * 3];
	int i;

	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_TEXTURE_COORD_ARRAY);

	if (!strcmp(route, "quads")) {
		if (n == 4) {
			for (i = 0; i < n; i++) {
				vtx[i * 3 + 0] = v[i * VSZ + 0];
				vtx[i * 3 + 1] = v[i * VSZ + 1];
				vtx[i * 3 + 2] = v[i * VSZ + 2];
				st[i * 2 + 0] = v[i * VSZ + (second ? 5 : 3)];
				st[i * 2 + 1] = v[i * VSZ + (second ? 6 : 4)];
			}
			glVertexPointer(3, GL_FLOAT, 0, vtx);
			glTexCoordPointer(2, GL_FLOAT, 0, st);
			glDrawArrays(GL_QUADS, 0, 4);
			glDisableClientState(GL_VERTEX_ARRAY);
			glDisableClientState(GL_TEXTURE_COORD_ARRAY);
			return;
		}
		route = "fan";
	}

	if (!strcmp(route, "elements") || !strcmp(route, "array")) {
		int m = 0;
		/* Quake II's R_SetBufferIndices: a fan as triangles. */
		for (i = 0; i < n; i++) {
			vtx[i * 3 + 0] = v[i * VSZ + 0];
			vtx[i * 3 + 1] = v[i * VSZ + 1];
			vtx[i * 3 + 2] = v[i * VSZ + 2];
			st[i * 2 + 0] = v[i * VSZ + (second ? 5 : 3)];
			st[i * 2 + 1] = v[i * VSZ + (second ? 6 : 4)];
		}
		for (i = 2; i < n; i++) {
			idx[m++] = 0;
			idx[m++] = (GLushort)(i - 1);
			idx[m++] = (GLushort)i;
		}
		glVertexPointer(3, GL_FLOAT, 0, vtx);
		glTexCoordPointer(2, GL_FLOAT, 0, st);
		if (!strcmp(route, "elements"))
			glDrawElements(GL_TRIANGLES, m, GL_UNSIGNED_SHORT, idx);
		else
			glDrawArrays(GL_TRIANGLE_FAN, 0, n);
	} else { /* fan */
		if (stride_interleaved) {
			glVertexPointer(3, GL_FLOAT, VSZ * sizeof(float), v);
			glTexCoordPointer(2, GL_FLOAT, VSZ * sizeof(float),
					  v + (second ? 5 : 3));
		} else {
			for (i = 0; i < n; i++) {
				vtx[i * 3 + 0] = v[i * VSZ + 0];
				vtx[i * 3 + 1] = v[i * VSZ + 1];
				vtx[i * 3 + 2] = v[i * VSZ + 2];
				st[i * 2 + 0] = v[i * VSZ + (second ? 5 : 3)];
				st[i * 2 + 1] = v[i * VSZ + (second ? 6 : 4)];
			}
			glVertexPointer(3, GL_FLOAT, 0, vtx);
			glTexCoordPointer(2, GL_FLOAT, 0, st);
		}
		glDrawArrays(GL_TRIANGLE_FAN, 0, n);
	}
	glDisableClientState(GL_VERTEX_ARRAY);
	glDisableClientState(GL_TEXTURE_COORD_ARRAY);
}

int main(void)
{
	static int att[] = { GLX_RGBA, GLX_DOUBLEBUFFER, GLX_DEPTH_SIZE, 24,
			     GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8, None };
	Display *dpy = XOpenDisplay(NULL);
	XVisualInfo *vi;
	XSetWindowAttributes swa;
	Window win;
	GLXContext ctx;
	const char *r1, *r2, *e;
	int stride_i = 1, npoly = 400, p;
	long fail[CLASS_COUNT] = { 0 }, cover[CLASS_COUNT] = { 0 };
	long polyfail[CLASS_COUNT] = { 0 }, polys[CLASS_COUNT] = { 0 };
	unsigned char *px = malloc(SZ * SZ * 4);
	int shown = 0;
	const char *dump_path = getenv("DEPTHDUMP");
	FILE *dump = dump_path ? fopen(dump_path, "wb") : NULL;
	GLuint *dpx = dump ? malloc(SZ * SZ * 4) : NULL;

	if (!dpy) {
		fprintf(stderr, "no display\n");
		return 2;
	}
	vi = glXChooseVisual(dpy, DefaultScreen(dpy), att);
	if (!vi) {
		fprintf(stderr, "no visual\n");
		return 2;
	}
	swa.colormap = XCreateColormap(dpy, RootWindow(dpy, vi->screen),
				       vi->visual, AllocNone);
	swa.event_mask = 0;
	win = XCreateWindow(dpy, RootWindow(dpy, vi->screen), 0, 0, SZ, SZ, 0,
			    vi->depth, InputOutput, vi->visual,
			    CWColormap | CWEventMask, &swa);
	XMapWindow(dpy, win);
	ctx = glXCreateContext(dpy, vi, NULL, True);
	glXMakeCurrent(dpy, win, ctx);

	r1 = (e = getenv("P1ROUTE")) ? e : "elements";
	r2 = (e = getenv("P2ROUTE")) ? e : "fan";
	if ((e = getenv("P2STRIDE")))
		stride_i = atoi(e);
	if ((e = getenv("NPOLY")))
		npoly = atoi(e);
	if ((e = getenv("SEED")))
		seed = (unsigned)atoi(e);
	printf("GL_RENDERER: %s\n", (const char *)glGetString(GL_RENDERER));
	printf("pass1=%s pass2=%s interleaved=%d polygons=%d\n", r1, r2,
	       stride_i, npoly);

	tex_white = make_tex(255);
	tex_black = make_tex(0);

	glViewport(0, 0, SZ, SZ);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glFrustum(-4.0, 4.0, -4.0, 4.0, 4.0, 4096.0);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glEnable(GL_DEPTH_TEST);
	glDepthFunc(GL_LEQUAL);
	glDepthRange(0, 1);
	glEnable(GL_TEXTURE_2D);
	glDisable(GL_CULL_FACE);

	for (p = 0; p < npoly; p++) {
		float v[MAXV * VSZ], cx, cy, cz, rad, ang0, ang;
		int n = 3 + (int)frand(0, 3.99f), i, cls = CLASS_PLAIN;
		float minz = 1e9f, maxz = -1e9f, minx = 1e9f, maxx = -1e9f,
		      miny = 1e9f, maxy = -1e9f;
		long f = 0, c = 0, h = 0, x, y;

		/* A planar convex polygon in a random plane: a disc of radius
		 * rad around (cx, cy, cz), tilted. */
		cz = -frand(6.0f, 900.0f);
		cx = frand(-1.0f, 1.0f) * -cz * 1.1f;
		cy = frand(-1.0f, 1.0f) * -cz * 1.1f;
		rad = frand(10.0f, 0.6f * -cz + 20.0f);
		ang0 = frand(0, 6.2831853f);
		{
			float tx = frand(-1, 1), ty = frand(-1, 1),
			      tz = frand(-1, 1);
			/* plane z = cz + tx*dx + ty*dy, a tilt of up to ~45
			 * degrees in the plane's own units. */
			for (i = 0; i < n; i++) {
				float dx, dy;

				ang = ang0 + i * 6.2831853f / n;
				dx = rad * cosf(ang);
				dy = rad * sinf(ang);
				v[i * VSZ + 0] = cx + dx;
				v[i * VSZ + 1] = cy + dy;
				v[i * VSZ + 2] = cz + (tx * dx + ty * dy) * 0.7f + tz * 0.0f;
				v[i * VSZ + 3] = dx / 32.0f;
				v[i * VSZ + 4] = dy / 32.0f;
				v[i * VSZ + 5] = 0.5f + dx / (2 * rad);
				v[i * VSZ + 6] = 0.5f + dy / (2 * rad);
			}
		}
		for (i = 0; i < n; i++) {
			float z = v[i * VSZ + 2], x0 = v[i * VSZ + 0],
			      y0 = v[i * VSZ + 1];

			if (z < minz) minz = z;
			if (z > maxz) maxz = z;
			if (x0 < minx) minx = x0;
			if (x0 > maxx) maxx = x0;
			if (y0 < miny) miny = y0;
			if (y0 > maxy) maxy = y0;
		}
		(void)maxz;
		if (maxz > -4.0f) {
			cls = CLASS_NEAR;
		} else {
			for (i = 0; i < n; i++) {
				float z = v[i * VSZ + 2];

				if (fabsf(v[i * VSZ + 0]) > -z ||
				    fabsf(v[i * VSZ + 1]) > -z)
					cls = CLASS_EDGE;
			}
		}
		(void)minx;
		(void)maxx;
		(void)miny;
		(void)maxy;

		glClearColor(0, 0, 1, 1);
		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

		/* pass 1 */
		glBindTexture(GL_TEXTURE_2D, tex_white);
		glDisable(GL_BLEND);
		glDepthMask(GL_TRUE);
		glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
		glColor4f(1, 1, 1, 1);
		draw_pass(r1, n, v, 1, 0);

		if (dump) {
			long k;

			glReadPixels(0, 0, SZ, SZ, GL_DEPTH_COMPONENT,
				     GL_UNSIGNED_INT, dpx);
			for (k = 0; k < SZ * SZ; k++)
				dpx[k] >>= 8;
			fwrite(dpx, 4, SZ * SZ, dump);
			glXSwapBuffers(dpy, win);
			continue;
		}

		/* pass 2 */
		glBindTexture(GL_TEXTURE_2D, tex_black);
		glDepthMask(GL_FALSE);
		glEnable(GL_BLEND);
		glBlendFunc(GL_ZERO, GL_SRC_COLOR);
		draw_pass(r2, n, v, stride_i, 1);
		glDepthMask(GL_TRUE);
		glDisable(GL_BLEND);

		glReadPixels(0, 0, SZ, SZ, GL_RGBA, GL_UNSIGNED_BYTE, px);
		for (y = 0; y < SZ; y++)
			for (x = 0; x < SZ; x++) {
				unsigned char *q = px + (y * SZ + x) * 4;

				if (q[2] > 200 && q[0] < 40 && q[1] < 40)
					continue; /* clear colour */
				c++;
				if (q[0] > 128 && q[1] > 128 && q[2] > 128)
					f++; /* pass 1 white survived */
				else if (q[2] > 200 && q[0] < 40 && q[1] < 40)
					h++;
			}
		(void)h;
		fail[cls] += f;
		cover[cls] += c;
		polys[cls]++;
		if (f * 20 > c && c > 50)
			polyfail[cls]++;
		if (f * 20 > c && c > 50 && shown < 6) {
			shown++;
			printf("  polygon %d (%s, n=%d, z %.1f..%.1f): %ld of %ld "
			       "pixels not darkened\n", p, class_name[cls], n,
			       minz, maxz, f, c);
		}
		glXSwapBuffers(dpy, win);
	}

	if (dump) {
		fclose(dump);
		printf("depth dump written\n");
		return 0;
	}
	printf("\n%-26s %8s %10s %10s %10s\n", "class", "polygons", "pixels",
	       "undarkened", "polys>5%");
	for (p = 0; p < CLASS_COUNT; p++)
		printf("%-26s %8ld %10ld %10ld %10ld\n", class_name[p], polys[p],
		       cover[p], fail[p], polyfail[p]);
	{
		long total = fail[0] + fail[1] + fail[2];

		printf("\n== %s (%ld undarkened pixels) ==\n",
		       total ? "FAIL" : "PASS", total);
		glXMakeCurrent(dpy, None, NULL);
		glXDestroyContext(dpy, ctx);
		XDestroyWindow(dpy, win);
		XCloseDisplay(dpy);
		free(px);
		return total ? 1 : 0;
	}
}
