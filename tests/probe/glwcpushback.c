// SPDX-License-Identifier: MIT
/*
 * glwcpushback -- after a draw is diverted to the CPU, does the hardware get
 * the result back, exactly, and do the draws after it stay on the hardware?
 *
 * WHY THIS EXISTS.  A diverted draw leaves softpipe's colour and depth
 * authoritative.  Before the push-back nothing ever returned them to the
 * engine except a native colour clear, so every later draw followed the first
 * divert onto the CPU: the ownership latch, 0.1 fps in Team Arena.  The driver
 * now pushes both planes back after each divert -- depth through
 * DRM_IOCTL_WILDCAT_ZS_WRITE, colour as a native GL_REPLACE quad -- and this
 * probe checks that the pushed values are exact and usable.
 *
 * Each frame, with depth test LESS and writes on (window z in brackets):
 *   A  native, red,   x 100..500, y 100..400   (0.5)
 *   B  GL_DOT3_RGB x2, x 300..700, y 250..550   (0.3)  <- diverted
 *   C  native, green, x   0..600, whole height (0.4)
 *   D  native, yellow x 620..680, y 480..520   (0.1)
 * C must lose to B's depth and win over A's: a depth push that is wrong or
 * missing shows up as green where B's colour belongs.  B's colour must be the
 * texel exactly where C loses: a colour push that is wrong shows there.
 * D lands on top of B: the engine keeps drawing after the push.
 *
 * Frame 1 clears colour and depth.  Frames 2 and 3 clear DEPTH only, the way
 * Quake III does, so nothing but the push-back can hand colour back.
 *
 * The pixels are the same whether C and D ran on the hardware or on the CPU,
 * so they prove only that the push is exact.  Which one it was is in the
 * driver's exit report on stderr: the gate arm requires
 * `sw-owned-color=0` and `sw-owned-depth=0` there, and a
 * `pushed back after a divert` line with no failures.
 *
 * Build and run on the blade (X must be UP):
 *   gcc -O2 -Wall -Wextra -std=c99 -o glwcpushback glwcpushback.c -lGL -lX11
 *   cd /root/mesa && meson devenv -C b-wildcat \
 *      env WILDCAT_NATIVE=1 DISPLAY=:1 /root/wildcat/probe/glwcpushback
 */
#include <GL/gl.h>
#include <GL/glx.h>
#ifndef GL_COMBINE
#define GL_COMBINE		0x8570
#define GL_COMBINE_RGB		0x8571
#define GL_COMBINE_ALPHA	0x8572
#define GL_SOURCE0_RGB		0x8580
#define GL_SOURCE1_RGB		0x8581
#define GL_SOURCE0_ALPHA	0x8588
#define GL_OPERAND0_RGB		0x8590
#define GL_OPERAND1_RGB		0x8591
#define GL_OPERAND0_ALPHA	0x8598
#define GL_CONSTANT		0x8576
#define GL_PRIMARY_COLOR	0x8577
#endif
#ifndef GL_DOT3_RGB
#define GL_DOT3_RGB		0x86ae
#endif
#ifndef GL_RGB_SCALE
#define GL_RGB_SCALE		0x8573
#endif
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <X11/Xlib.h>

static int failures;

static void check(int ok, const char *what)
{
	printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what);
	if (!ok)
		failures++;
}

static double now_ms(void)
{
	struct timeval tv;

	gettimeofday(&tv, NULL);
	return tv.tv_sec * 1e3 + tv.tv_usec / 1e3;
}

/* window z = (1 - z_obj) / 2 under glOrtho(..., -1, 1) */
static void quad(float x0, float y0, float x1, float y1, float wz)
{
	float z = 1.0f - 2.0f * wz;

	glBegin(GL_QUADS);
	glTexCoord2f(0.0f, 0.0f);
	glVertex3f(x0, y0, z);
	glTexCoord2f(1.0f, 0.0f);
	glVertex3f(x1, y0, z);
	glTexCoord2f(1.0f, 1.0f);
	glVertex3f(x1, y1, z);
	glTexCoord2f(0.0f, 1.0f);
	glVertex3f(x0, y1, z);
	glEnd();
}

struct probe {
	const char *name;
	int x, y;		/* GL window coordinates, bottom-origin */
	unsigned char rgb[3];
};

static const unsigned char BG[3] = { 0x33, 0x1a, 0x66 };
static const unsigned char GREEN[3] = { 0x00, 0xff, 0x00 };
static const unsigned char TEXEL[3] = { 0x33, 0x99, 0xe6 };
/* B's colour: 2 * 4 * ((texel - 0.5) . (constant - 0.5)) with the constant
 * (0.5, 0.5, 0.75) -- only blue counts -- is 8 * 0.402 * 0.249 = 0.80. */
static const unsigned char DOT3_GREY[3] = { 0xcc, 0xcc, 0xcc };
static const unsigned char YELLOW[3] = { 0xff, 0xff, 0x00 };

static int near8(unsigned a, unsigned b)
{
	return (a > b ? a - b : b - a) <= 1;
}

int main(void)
{
	static int attribs[] = {
		GLX_RGBA, GLX_DOUBLEBUFFER, GLX_DEPTH_SIZE, 16,
		GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8,
		None
	};
	/* The last two are placed from the window size: the gate runs X at
	 * 1024x768, a hand run usually at the monitor's native mode. */
	struct probe probes[] = {
		{ "A under C (C beats A's depth)",       200, 150, { 0 } },
		{ "A and B under C (B's depth holds)",   400, 300, { 1 } },
		{ "B alone (the scaled dot product)",    650, 380, { 1 } },
		{ "B under C (B's depth holds)",         550, 500, { 1 } },
		{ "D on B (native after the push)",      650, 500, { 2 } },
		{ "background",                          0, 0, { 3 } },
		{ "C over the background",               100, 0, { 4 } },
	};
	const unsigned char *want_of[5] = { GREEN, DOT3_GREY, YELLOW, BG,
					    GREEN };
	unsigned char texels[2 * 2 * 4];
	Display *dpy;
	XVisualInfo *vi;
	GLXContext ctx;
	XSetWindowAttributes swa;
	Window win;
	const char *renderer;
	unsigned W, H, i;
	GLuint tex;
	int frame;

	dpy = XOpenDisplay(NULL);
	if (!dpy) {
		fprintf(stderr, "glwcpushback: cannot open DISPLAY (X must be up)\n");
		return 1;
	}
	W = (unsigned)DisplayWidth(dpy, DefaultScreen(dpy));
	H = (unsigned)DisplayHeight(dpy, DefaultScreen(dpy));
	vi = glXChooseVisual(dpy, DefaultScreen(dpy), attribs);
	if (!vi) {
		fprintf(stderr, "glwcpushback: no double-buffered visual\n");
		return 1;
	}
	ctx = glXCreateContext(dpy, vi, NULL, True);
	memset(&swa, 0, sizeof(swa));
	swa.colormap = XCreateColormap(dpy, RootWindow(dpy, vi->screen),
				       vi->visual, AllocNone);
	swa.event_mask = ExposureMask | StructureNotifyMask;
	win = XCreateWindow(dpy, RootWindow(dpy, vi->screen), 0, 0, W, H, 0,
			    vi->depth, InputOutput, vi->visual,
			    CWColormap | CWEventMask, &swa);
	XStoreName(dpy, win, "glwcpushback");
	XMapWindow(dpy, win);
	XSync(dpy, False);
	if (!ctx || !glXMakeCurrent(dpy, win, ctx)) {
		fprintf(stderr, "glwcpushback: no GLX context\n");
		return 1;
	}
	renderer = (const char *)glGetString(GL_RENDERER);
	printf("GL_RENDERER: %s\nwindow     : %ux%u\n",
	       renderer ? renderer : "(null)", W, H);
	check(renderer && strstr(renderer, "native draw submission"),
	      "the native draw path is installed");
	check(W >= 760 && H >= 600, "the window holds every quad");
	if (failures)
		return 1;
	probes[5].x = (int)W - 40;
	probes[5].y = (int)H - 40;
	probes[6].y = (int)H - 20;

	for (i = 0; i < 4; i++) {
		texels[i * 4 + 0] = TEXEL[0];
		texels[i * 4 + 1] = TEXEL[1];
		texels[i * 4 + 2] = TEXEL[2];
		texels[i * 4 + 3] = 0xff;
	}
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA,
		     GL_UNSIGNED_BYTE, texels);
	/*
	 * An environment the hardware path cannot express, so B diverts:
	 * GL_DOT3_RGB under RGB_SCALE 2, which the vendor's combine arm writes as
	 * the unscaled word (docs/11-textures.md section 11.10.7).  (This was
	 * GL_DECAL until ABI 1.71 and a plain GL_COMBINE until ABI 1.93 made
	 * each native.)
	 */
	{
		static const GLfloat konst[4] = { 0.5f, 0.5f, 0.75f, 1.0f };

		glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_COMBINE);
		glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, GL_DOT3_RGB);
		glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE0_RGB, GL_TEXTURE);
		glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND0_RGB, GL_SRC_COLOR);
		glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE1_RGB, GL_CONSTANT);
		glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND1_RGB, GL_SRC_COLOR);
		glTexEnvf(GL_TEXTURE_ENV, GL_RGB_SCALE, 2.0f);
		glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_ALPHA, GL_REPLACE);
		glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE0_ALPHA, GL_PRIMARY_COLOR);
		glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND0_ALPHA, GL_SRC_ALPHA);
		glTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, konst);
	}

	glViewport(0, 0, (GLsizei)W, (GLsizei)H);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrtho(0, W, 0, H, -1, 1);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glEnable(GL_DEPTH_TEST);
	glDepthFunc(GL_LESS);
	glDepthMask(GL_TRUE);
	glDisable(GL_BLEND);
	glClearColor(BG[0] / 255.0f, BG[1] / 255.0f, BG[2] / 255.0f, 1.0f);
	glClearDepth(1.0);

	for (frame = 1; frame <= 3; frame++) {
		unsigned char px[3];
		double t0, t1;
		char what[160];

		printf("frame %d (%s)\n", frame,
		       frame == 1 ? "colour + depth clear" : "depth clear only");
		t0 = now_ms();
		glClear(frame == 1 ? GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT :
				     GL_DEPTH_BUFFER_BIT);
		/* Frames 2 and 3 redraw the background band C does not cover,
		 * natively, so their probes are not frame 1's leftovers. */
		if (frame > 1) {
			glColor3ub(BG[0], BG[1], BG[2]);
			quad(600.0f, 0.0f, (float)W, (float)H, 0.9f);
		}
		glColor3ub(0xff, 0x00, 0x00);
		quad(100.0f, 100.0f, 500.0f, 400.0f, 0.5f);
		glEnable(GL_TEXTURE_2D);
		glColor3ub(0xff, 0xff, 0xff);
		quad(300.0f, 250.0f, 700.0f, 550.0f, 0.3f);
		glDisable(GL_TEXTURE_2D);
		glColor3ub(GREEN[0], GREEN[1], GREEN[2]);
		quad(0.0f, 0.0f, 600.0f, (float)H, 0.4f);
		glColor3ub(YELLOW[0], YELLOW[1], YELLOW[2]);
		quad(620.0f, 480.0f, 680.0f, 520.0f, 0.1f);
		glFinish();
		t1 = now_ms();
		printf("  frame drawn in %.1f ms\n", t1 - t0);
		for (i = 0; i < sizeof(probes) / sizeof(probes[0]); i++) {
			const unsigned char *want = want_of[probes[i].rgb[0]];

			glReadPixels(probes[i].x, probes[i].y, 1, 1, GL_RGB,
				     GL_UNSIGNED_BYTE, px);
			snprintf(what, sizeof(what),
				 "%s at (%d,%d): %02x%02x%02x, want %02x%02x%02x",
				 probes[i].name, probes[i].x, probes[i].y,
				 px[0], px[1], px[2], want[0], want[1], want[2]);
			check(near8(px[0], want[0]) && near8(px[1], want[1]) &&
			      near8(px[2], want[2]), what);
		}
		glXSwapBuffers(dpy, win);
	}

	glXMakeCurrent(dpy, None, NULL);
	glXDestroyContext(dpy, ctx);
	XDestroyWindow(dpy, win);
	XCloseDisplay(dpy);
	printf("== %s: %d failure(s) ==\n", failures ? "FAIL" : "PASS", failures);
	return failures ? 1 : 0;
}
