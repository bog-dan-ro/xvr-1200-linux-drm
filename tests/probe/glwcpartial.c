/* SPDX-License-Identifier: MIT */
/* P7: sparse/front presentation against a CPU image, with no readbacks in the
 * measured loop. Odd bounds, coalesced boxes, occlusion, move/resize, backing
 * replacement, software diversion, FBO excursion and front/back reuse. */
#define _POSIX_C_SOURCE 200809L
#define GL_GLEXT_PROTOTYPES
#include <GL/gl.h>
#include <GL/glext.h>
#include <GL/glx.h>
#include <GL/glxext.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#define MAXW 319
#define MAXH 239
static unsigned char image[MAXH][MAXW][3];
static int w = 257, h = 193, failures, checks;
static Display *d;
static Window win;
static const unsigned char colors[][3] = {{255, 0, 0}, {0, 255, 0}, {0, 0, 255}, {255, 255, 0}};
static void draw(int x, int y, int bw, int bh, int c)
{
	glEnable(GL_SCISSOR_TEST);
	glScissor(x, y, bw, bh);
	glColor3ubv(colors[c]);
	glBegin(GL_QUADS);
	glVertex2f(-1, -1);
	glVertex2f(1, -1);
	glVertex2f(1, 1);
	glVertex2f(-1, 1);
	glEnd();
	for (int j = y; j < y + bh && j < h; j++)
		for (int i = x; i < x + bw && i < w; i++)
			memcpy(image[j][i], colors[c], 3);
}
static void present(void)
{
	glFlush();
	XSync(d, False);
}
static double seconds(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec * 1e-9;
}
static unsigned long long area(void)
{
	FILE *f = fopen("/sys/kernel/debug/dri/0/wildcat_health", "r");
	char line[512];
	if (!f)
		return 0;
	int wedged = 1;
	fgets(line, sizeof(line), f);
	sscanf(line, "wedged %d", &wedged);
	fclose(f);
	if (wedged)
		exit(2);
	f = fopen("/sys/kernel/debug/dri/0/wildcat_state", "r");
	if (!f)
		return 0;
	unsigned long long copied = 0;
	while (fgets(line, sizeof(line), f))
		if (sscanf(line, "snapshot_area %llu copied", &copied) == 1)
			break;
	fclose(f);
	return copied;
}
static void verify(const char *name)
{
	XImage *im = XGetImage(d, win, 0, 0, w, h, AllPlanes, ZPixmap);
	int bad = 0;
	if (!im) {
		failures++;
		return;
	}
	for (int y = 0; y < h; y++)
		for (int x = 0; x < w; x++) {
			unsigned long p = XGetPixel(im, x, h - 1 - y);
			const unsigned char *c = image[y][x];
			if (abs((int)((p >> 16) & 255) - c[0]) > 1 ||
			    abs((int)((p >> 8) & 255) - c[1]) > 1 ||
			    abs((int)(p & 255) - c[2]) > 1) {
				if (!bad)
					fprintf(stderr,
						"%s first mismatch %d,%d got %06lx expected "
						"%02x%02x%02x\n",
						name, x, y, p & 0xffffff, c[0], c[1], c[2]);
				bad++;
			}
		}
	XDestroyImage(im);
	checks++;
	if (bad)
		failures++;
	printf("%s: %s (%d pixels, %d mismatches)\n", bad ? "FAIL" : "PASS", name, w * h, bad);
}
int main(int argc, char **argv)
{
	int dbl = argc > 1 && !strcmp(argv[1], "--double");
	int attrs[] = {GLX_RGBA, GLX_RED_SIZE,	   8,	GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE,
		       8,	 GLX_DOUBLEBUFFER, None};
	if (!dbl)
		attrs[7] = None;
	d = XOpenDisplay(NULL);
	if (!d)
		return 2;
	XVisualInfo *v = glXChooseVisual(d, DefaultScreen(d), attrs);
	if (!v)
		return 2;
	XSetWindowAttributes a = {
	    .colormap = XCreateColormap(d, RootWindow(d, v->screen), v->visual, AllocNone),
	    .event_mask = StructureNotifyMask};
	win = XCreateWindow(d, RootWindow(d, v->screen), 201, 151, w, h, 0, v->depth, InputOutput,
			    v->visual, CWColormap | CWEventMask, &a);
	XMapWindow(d, win);
	XSync(d, False);
	GLXContext ctx = glXCreateContext(d, v, 0, True);
	if (!ctx || !glXMakeCurrent(d, win, ctx))
		return 2;
	const char *renderer = (const char *)glGetString(GL_RENDERER);
	printf("Renderer: %s\n", renderer);
	int native = strstr(renderer, "Wildcat") && strstr(renderer, "native");
	const char *env = getenv("WILDCAT_NATIVE");
	if ((env && !strcmp(env, "0")) ? native : !native)
		return 2;
	glDisable(GL_DITHER);
	glViewport(0, 0, w, h);
	glDrawBuffer(GL_FRONT);
	draw(0, 0, w, h, 0);
	present();
	verify("initial full frame");
	unsigned long long before = area();
	double t = seconds();
	for (int i = 0; i < 120; i++) {
		draw((i * 17) % (w - 13), (i * 31) % (h - 9), 13, 9, i % 4);
		present();
	}
	printf("MEASURE sparse frames=120 ms=%.3f requested_pixels=%d damage_pixels=%d\n",
	       (seconds() - t) * 1000, 120 * w * h, 120 * 13 * 9);
	unsigned long long sparse_pixels = area() - before;
	printf("AREA sparse copied_pixels=%llu\n", sparse_pixels);
	const char *partial = getenv("WILDCAT_PARTIAL_PRESENT");
	if (native && (!partial || strcmp(partial, "0"))) {
		checks++;
		if (sparse_pixels != 120 * 13 * 9) {
			failures++;
			printf("FAIL: native sparse damage witness\n");
		} else {
			printf("PASS: native sparse damage witness\n");
		}
	}
	verify("sparse updates preserve every outside pixel");
	draw(1, 2, 3, 5, 2);
	draw(w - 7, h - 11, 7, 11, 1);
	present();
	verify("disjoint damage coalescing and odd edges");
	before = area();
	t = seconds();
	for (int i = 0; i < 60; i++) {
		draw(0, 0, w, h, i % 4);
		present();
	}
	printf("MEASURE full frames=60 ms=%.3f pixels=%d\n", (seconds() - t) * 1000, 60 * w * h);
	printf("AREA full copied_pixels=%llu\n", area() - before);
	verify("full-frame fallback");
	/* A real X writer invalidates destination validity independently of source. */
	GC gc = XCreateGC(d, win, 0, NULL);
	XSetForeground(d, gc, 0);
	XFillRectangle(d, win, gc, 0, 0, w, h);
	XSync(d, False);
	draw(7, 11, 17, 13, 2);
	present();
	verify("external X write forces restoration outside damage");
	Window cover =
	    XCreateSimpleWindow(d, RootWindow(d, v->screen), 230, 180, 61, 47, 0, 0, 0x404040);
	XMapRaised(d, cover);
	XSync(d, False);
	for (int i = 0; i < 8; i++) {
		draw(25 + i, 23 + i, 19, 17, i % 4);
		present();
	}
	XDestroyWindow(d, cover);
	XSync(d, False);
	draw(0, 0, 1, 1, 0);
	present();
	verify("clipping and exposed pixels");
	XMoveWindow(d, win, 37, 53);
	XSync(d, False);
	draw(4, 9, 21, 7, 3);
	present();
	verify("window translation invalidates destination");
	w = 319;
	h = 239;
	XResizeWindow(d, win, w, h);
	XSync(d, False);
	glViewport(0, 0, w, h);
	draw(0, 0, w, h, 1);
	present();
	draw(w - 9, h - 13, 9, 13, 2);
	present();
	verify("resize replaces backing generation");
	GLXContext sibling = glXCreateContext(d, v, ctx, True);
	if (!sibling)
		return 2;
	before = area();
	draw(17, 19, 7, 11, 3);
	present();
	if (native && area() - before < (unsigned long long)w * h)
		failures++;
	verify("shared-file contexts conservatively use full snapshots");
	glXDestroyContext(d, sibling);
	before = area();
	draw(19, 23, 11, 13, 0);
	present();
	if (native && area() - before < (unsigned long long)w * h)
		failures++;
	verify("context retirement changes backing generation");
	GLuint fbo, rb;
	glGenFramebuffers(1, &fbo);
	glGenRenderbuffers(1, &rb);
	glBindRenderbuffer(GL_RENDERBUFFER, rb);
	glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, 31, 29);
	glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb);
	glDisable(GL_SCISSOR_TEST);
	glClearColor(1, 1, 1, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	glDrawBuffer(GL_FRONT);
	draw(3, 5, 11, 17, 0);
	present();
	verify("target excursion preserves outside damage");
	glDeleteFramebuffers(1, &fbo);
	glDeleteRenderbuffers(1, &rb);
	/* A partial software clear takes a conservative new snapshot generation. */
	glEnable(GL_SCISSOR_TEST);
	glScissor(7, 9, 15, 11);
	glClearColor(0, 0, 1, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	for (int y = 9; y < 20; y++)
		for (int x = 7; x < 22; x++)
			memcpy(image[y][x], colors[2], 3);
	present();
	verify("software diversion invalidates preservation");
	if (dbl)
		for (int i = 0; i < 8; i++) {
			glDrawBuffer(GL_BACK);
			draw(0, 0, w, h, i % 4);
			draw(9, 11, 17, 19, (i + 1) % 4);
			glXSwapBuffers(d, win);
			PFNGLXWAITFORSBCOMLPROC wait =
			    (PFNGLXWAITFORSBCOMLPROC)glXGetProcAddressARB(
				(const GLubyte *)"glXWaitForSbcOML");
			int64_t ust, msc, sbc;
			if (!wait || !wait(d, win, 0, &ust, &msc, &sbc))
				return 2;
			XSync(d, False);
			verify("back reuse and front transition");
			glDrawBuffer(GL_FRONT);
			draw(3, 7, 11, 13, (i + 2) % 4);
			present();
			verify("front update after swap");
		}
	if (glGetError() != GL_NO_ERROR)
		failures++;
	printf("%s: P7 %d checks, %d failures\n", failures ? "FAIL" : "PASS", checks, failures);
	XFreeGC(d, gc);
	glXMakeCurrent(d, None, 0);
	glXDestroyContext(d, ctx);
	XDestroyWindow(d, win);
	XFree(v);
	XCloseDisplay(d);
	return failures ? 1 : 0;
}
