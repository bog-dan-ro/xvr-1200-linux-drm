// SPDX-License-Identifier: MIT
/* ABI 1.115: compare homogeneous positions to WILDCAT_XYZW=0 and softpipe.
 * Exact vendor layout: V4f/C4ub/T2f with U16 indices, plus DrawArrays.
 * Write RGB and quantized depth images; the runner compares every pixel. */
#define GL_GLEXT_PROTOTYPES 1
#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define SIZE 128
struct vertex { GLfloat s, t; GLubyte c[4]; GLfloat p[4]; };
static const char *names[] = { "uniform", "perspective", "matrix", "nearclip",
	"sideclip", "eyeclip", "zerow", "largew", "blend",
	"float-color", "flat", "texmatrix" };
static const GLushort indices[] = { 0, 1, 2 };
static const GLfloat ndc[3][2] = { {-.8f, -.8f}, {.8f, -.8f}, {0, .8f} };
static const GLubyte colors[3][4] = {
	{255, 96, 32, 128}, {32, 255, 96, 192}, {96, 32, 255, 64} };

static int save(const char *dir, const char *name)
{
	GLubyte rgb[SIZE * SIZE * 3], depth[SIZE * SIZE * 2];
	GLfloat z[SIZE * SIZE];
	char path[1024];
	FILE *file;
	unsigned i;

	glFinish();
	glReadPixels(0, 0, SIZE, SIZE, GL_RGB, GL_UNSIGNED_BYTE, rgb);
	glReadPixels(0, 0, SIZE, SIZE, GL_DEPTH_COMPONENT, GL_FLOAT, z);
	if (glGetError() != GL_NO_ERROR)
		return 0;
	snprintf(path, sizeof(path), "%s/%s.ppm", dir, name);
	file = fopen(path, "wb");
	if (!file) return 0;
	fprintf(file, "P6\n%d %d\n255\n", SIZE, SIZE);
	if (fwrite(rgb, 1, sizeof(rgb), file) != sizeof(rgb)) return 0;
	fclose(file);
	for (i = 0; i < SIZE * SIZE; i++) {
		unsigned value = (unsigned)(z[i] * 65535.0f + .5f);
		depth[2 * i] = value >> 8;
		depth[2 * i + 1] = value;
	}
	snprintf(path, sizeof(path), "%s/%s.pgm", dir, name);
	file = fopen(path, "wb");
	if (!file) return 0;
	fprintf(file, "P5\n%d %d\n65535\n", SIZE, SIZE);
	if (fwrite(depth, 1, sizeof(depth), file) != sizeof(depth)) return 0;
	fclose(file);
	printf("PASS: %s captured, centre RGB %u %u %u depth %.6f\n", name,
	       rgb[(SIZE / 2 * SIZE + SIZE / 2) * 3],
	       rgb[(SIZE / 2 * SIZE + SIZE / 2) * 3 + 1],
	       rgb[(SIZE / 2 * SIZE + SIZE / 2) * 3 + 2], z[SIZE / 2 * SIZE + SIZE / 2]);
	return 1;
}

int main(int argc, char **argv)
{
	Display *dpy;
	XVisualInfo *visual;
	XSetWindowAttributes attrs = {0};
	GLXContext context;
	Window win;
	GLuint texture;
	GLubyte texels[8 * 8 * 3];
	int attribs[] = { GLX_RGBA, GLX_DOUBLEBUFFER, GLX_RED_SIZE, 8,
		GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8, GLX_DEPTH_SIZE, 16, None };
	unsigned c, i;

	if (argc != 2) { fprintf(stderr, "usage: %s image-directory\n", argv[0]); return 2; }
	if (mkdir(argv[1], 0755)) { perror(argv[1]); return 2; }
	dpy = XOpenDisplay(NULL);
	if (!dpy) return 2;
	visual = glXChooseVisual(dpy, DefaultScreen(dpy), attribs);
	if (!visual) return 2;
	attrs.colormap = XCreateColormap(dpy, RootWindow(dpy, visual->screen), visual->visual, AllocNone);
	win = XCreateWindow(dpy, RootWindow(dpy, visual->screen), 0, 0, SIZE, SIZE, 0,
		visual->depth, InputOutput, visual->visual, CWColormap, &attrs);
	XMapWindow(dpy, win);
	XSync(dpy, False);
	context = glXCreateContext(dpy, visual, NULL, True);
	if (!context || !glXMakeCurrent(dpy, win, context)) return 2;
	printf("GL_RENDERER: %s\nGL_VERSION: %s\n", glGetString(GL_RENDERER), glGetString(GL_VERSION));
	glViewport(0, 0, SIZE, SIZE);
	glReadBuffer(GL_BACK);
	glDisable(GL_DITHER);
	glDisable(GL_CULL_FACE);
	glShadeModel(GL_SMOOTH);
	glHint(GL_PERSPECTIVE_CORRECTION_HINT, GL_NICEST);
	glGenTextures(1, &texture);
	glBindTexture(GL_TEXTURE_2D, texture);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	for (i = 0; i < 64; i++) {
		texels[i * 3] = (i % 8) * 32 + 16;
		texels[i * 3 + 1] = (i / 8) * 32 + 16;
		texels[i * 3 + 2] = ((i / 8 + i % 8) % 2) * 192 + 32;
	}
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 8, 8, 0, GL_RGB, GL_UNSIGNED_BYTE, texels);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
	for (c = 0; c < sizeof(names) / sizeof(names[0]); c++) {
		struct vertex v[3];
		GLfloat color_float[3][4];
		const GLfloat w[] = { c == 0 ? 2.f : .5f, 2.f, c == 0 ? 2.f : 4.f };

		glMatrixMode(GL_PROJECTION); glLoadIdentity();
		glMatrixMode(GL_MODELVIEW); glLoadIdentity();
		glMatrixMode(GL_TEXTURE); glLoadIdentity();
		glMatrixMode(GL_MODELVIEW);
		glShadeModel(GL_SMOOTH);
		glEnable(GL_DEPTH_TEST); glDepthFunc(GL_LESS); glDepthMask(GL_TRUE);
		glDisable(GL_BLEND);
		glClearColor(.125f, .25f, .375f, 1.f); glClearDepth(1);
		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
		if (c) glEnable(GL_TEXTURE_2D); else glDisable(GL_TEXTURE_2D);
		for (i = 0; i < 3; i++) {
			GLfloat wi = c == 7 ? (i == 0 ? 1000.f : i == 1 ? 30000.f : 1000000.f) : w[i];
			v[i].s = i == 1 ? 1.f : 0.f;
			v[i].t = i == 2 ? 1.f : 0.f;
			unsigned k;
			memcpy(v[i].c, colors[i], 4);
			/* GL 1.3 permits affine colour interpolation (section 3.5.1).
			 * Use constant colour while checking perspective texture mapping. */
			if (c) memset(v[i].c, 255, 4);
			if (c == 8) v[i].c[3] = 128;
			for (k = 0; k < 4; k++) color_float[i][k] = v[i].c[k] / 255.f;
			v[i].p[0] = ndc[i][0] * wi;
			v[i].p[1] = ndc[i][1] * wi;
			v[i].p[2] = (.1f + .2f * i) * wi;
			v[i].p[3] = wi;
		}
		if (c == 2) {
			glMatrixMode(GL_PROJECTION); glFrustum(-1, 1, -1, 1, 1, 12);
			glMatrixMode(GL_MODELVIEW); glTranslatef(.1f, .05f, 0);
			for (i = 0; i < 3; i++) v[i].p[2] = -3.f * w[i];
		}
		if (c == 3) v[0].p[2] = -2.f * v[0].p[3];
		if (c == 4) v[0].p[0] = -2.f * v[0].p[3];
		if (c == 5) {
			const GLfloat p[3][4] = { {-.4f,-.4f,-.2f,1}, {.7f,-.4f,.2f,1}, {0,.5f,-.1f,-.5f} };
			for (i = 0; i < 3; i++) memcpy(v[i].p, p[i], sizeof(p[i]));
		}
		if (c == 6) { v[2].p[0] = 0; v[2].p[1] = .8f; v[2].p[2] = 0; v[2].p[3] = 0; }
		if (c == 8) { glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA); }
		if (c == 10) glShadeModel(GL_FLAT);
		if (c == 11) {
			glMatrixMode(GL_TEXTURE); glTranslatef(.125f, .125f, 0); glScalef(.5f, .5f, 1);
			glMatrixMode(GL_MODELVIEW);
		}
		glEnableClientState(GL_VERTEX_ARRAY);
		glEnableClientState(GL_COLOR_ARRAY);
		glEnableClientState(GL_TEXTURE_COORD_ARRAY);
		glVertexPointer(4, GL_FLOAT, sizeof(v[0]), v[0].p);
		if (c == 9) glColorPointer(4, GL_FLOAT, sizeof(color_float[0]), color_float);
		else glColorPointer(4, GL_UNSIGNED_BYTE, sizeof(v[0]), v[0].c);
		glTexCoordPointer(2, GL_FLOAT, sizeof(v[0]), &v[0].s);
		if (c & 1) glDrawArrays(GL_TRIANGLES, 0, 3);
		else glDrawElements(GL_TRIANGLES, 3, GL_UNSIGNED_SHORT, indices);
		/* A following XYZ draw must not inherit the four-component layout. */
		{
			const GLfloat p[3][3] = { {-.98f,.98f,0}, {-.98f,.85f,0}, {-.85f,.98f,0} };
			glDisable(GL_TEXTURE_2D); glDisable(GL_BLEND); glDisable(GL_DEPTH_TEST);
			glDisableClientState(GL_COLOR_ARRAY); glDisableClientState(GL_TEXTURE_COORD_ARRAY);
			glColor4f(1, 1, 1, 1);
			glVertexPointer(3, GL_FLOAT, sizeof(p[0]), p);
			glDrawArrays(GL_TRIANGLES, 0, 3);
		}
		if (!save(argv[1], names[c])) { fprintf(stderr, "FAIL: %s GL error or image write\n", names[c]); return 1; }
	}
	glXMakeCurrent(dpy, None, NULL); glXDestroyContext(dpy, context);
	XDestroyWindow(dpy, win); XCloseDisplay(dpy);
	puts("PASS: all XYZW cases captured");
	return 0;
}
