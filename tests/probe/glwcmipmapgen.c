// SPDX-License-Identifier: MIT
/* GL_SGIS_generate_mipmap: generated texels must be visible to GetTexImage. */
#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef GL_GENERATE_MIPMAP_SGIS
#define GL_GENERATE_MIPMAP_SGIS 0x8191
#endif

int main(int argc, char **argv)
{
	static int attribs[] = { GLX_RGBA, GLX_DOUBLEBUFFER, None };
	unsigned size = argc > 1 ? (unsigned)atoi(argv[1]) : 8u;
	unsigned char *src, *dst;
	XSetWindowAttributes swa = { 0 };
	Display *dpy = XOpenDisplay(NULL);
	XVisualInfo *vi;
	GLXContext ctx;
	Window win;
	GLuint tex;
	int failures = 0;

	if (size < 8 || size > 1024 || (size & (size - 1)))
		return 1;
	src = malloc((size_t)size * size * 4);
	dst = malloc((size_t)size * size * 4);
	if (!src || !dst)
		return 1;

	if (!dpy)
		return 1;
	vi = glXChooseVisual(dpy, DefaultScreen(dpy), attribs);
	if (!vi)
		return 1;
	ctx = glXCreateContext(dpy, vi, NULL, True);
	swa.colormap = XCreateColormap(dpy, RootWindow(dpy, vi->screen),
				     vi->visual, AllocNone);
	win = XCreateWindow(dpy, RootWindow(dpy, vi->screen), 0, 0,
			    64, 64, 0, vi->depth, InputOutput, vi->visual,
			    CWColormap, &swa);
	XMapWindow(dpy, win);
	XSync(dpy, False);
	if (!ctx || !glXMakeCurrent(dpy, win, ctx))
		return 1;
	printf("GL_RENDERER: %s\n", glGetString(GL_RENDERER));
	for (unsigned y = 0; y < size; y++)
		for (unsigned x = 0; x < size; x++) {
			unsigned char *p = src + ((size_t)y * size + x) * 4;
			p[0] = size == 8 ? x * 16 : (x < size / 2 ? 32 : 160);
			p[1] = size == 8 ? y * 16 : (y < size / 2 ? 48 : 176);
			p[2] = size == 8 ? (x + y) * 8 : (p[0] + p[1]) / 2;
			p[3] = 200;
		}
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
			GL_LINEAR_MIPMAP_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_GENERATE_MIPMAP_SGIS, GL_TRUE);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, size, size, 0,
		     GL_RGBA, GL_UNSIGNED_BYTE, src);
	if (glGetError() != GL_NO_ERROR) {
		fprintf(stderr, "texture definition failed\n");
		failures++;
	}
	for (unsigned level = 1; (size >> level) != 0; level++) {
		unsigned s = size >> level;
		unsigned step = 1u << level;
		unsigned center = (step - 1u) * 8u;

		memset(dst, 0xa5, (size_t)size * size * 4);
		glGetTexImage(GL_TEXTURE_2D, level, GL_RGBA,
			      GL_UNSIGNED_BYTE, dst);
		if (glGetError() != GL_NO_ERROR) {
			fprintf(stderr, "GetTexImage level %u failed\n", level);
			failures++;
			continue;
		}
		for (unsigned y = 0; y < s; y++)
			for (unsigned x = 0; x < s; x++) {
				unsigned char *p = dst + (y * s + x) * 4;
				unsigned char want[4] = {
					(unsigned char)(x * step * 16 + center),
					(unsigned char)(y * step * 16 + center),
					(unsigned char)((x + y) * step * 8 + center),
					200
				};
				if (size != 8) {
					want[0] = s == 1 ? 96 : (x < s / 2 ? 32 : 160);
					want[1] = s == 1 ? 112 : (y < s / 2 ? 48 : 176);
					want[2] = (want[0] + want[1]) / 2;
				}
				if (memcmp(p, want, 4)) {
					if (failures < 8)
						printf("level %u (%u,%u): %u,%u,%u,%u expected %u,%u,%u,%u\n",
						       level, x, y, p[0], p[1], p[2], p[3],
						       want[0], want[1], want[2], want[3]);
					failures++;
				}
			}
		printf("level %u: %ux%u checked\n", level, s, s);
	}
	printf("%s: %d mismatches\n", failures ? "FAIL" : "PASS", failures);
	glDeleteTextures(1, &tex);
	glXMakeCurrent(dpy, None, NULL);
	glXDestroyContext(dpy, ctx);
	XDestroyWindow(dpy, win);
	XFree(vi);
	XCloseDisplay(dpy);
	free(src);
	free(dst);
	return failures ? 1 : 0;
}
