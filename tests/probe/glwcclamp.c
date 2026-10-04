// SPDX-License-Identifier: MIT
/*
 * glwcclamp -- where does the hardware clamp an out-of-range vertex colour?
 *
 * GL clamps each vertex colour to [0,1] BEFORE interpolation
 * (GL_CLAMP_VERTEX_COLOR, on by default).  The Mesa driver does that on the
 * host, per vertex, in the pack loop.  The vendor does not: its immediate-mode
 * __TCColor4f_RGB@0013479c copies the four float arguments into the stream
 * unchanged.  So either the engine clamps per vertex, or it clamps (or wraps)
 * later.  WILDCAT_COLOR_CLAMP=0 drops the host clamp so this probe can see
 * what the engine itself does.
 *
 * Each arm draws one 200x40 smooth-shaded quad on a black clear: the left
 * edge in colour L, the right edge in colour R, then reads the midpoint and
 * both ends.  An out-of-range end separates the cases at the midpoint:
 *
 *   over    L = 2.0, R = 0.0   per-vertex clamp: 0.5   per-fragment: 1.0
 *   under   L = -1.0, R = 1.0  per-vertex clamp: 0.5   per-fragment: 0.0
 *   range   L = 1.0, R = 0.0   0.5 either way (the control)
 *
 * Alpha rides along in each arm (same L/R), read from an alpha visual.
 * PASS means GL's answer, the per-vertex clamp.
 *
 * The three colour pairs run under each state that changes the vertex
 * routine or its output function, because each one could clamp differently:
 *
 *   plain    untextured, no cull         routine 0x10
 *   tex      one 2D unit, white texel, GL_MODULATE
 *   cull     back-face culling (the quad is front-facing)   0x1a
 *   culltex  culling with the texture                       0x1b
 *   fog      linear fog whose factor is 1 at the quad       fog output function
 *   fogtex   the same, textured
 *   two      two 2D units, both white, both GL_MODULATE    0x20 (per-attribute stream)
 *   twocull  two units under culling                        0x22
 *   clip     one user clip plane that clips nothing          0x24
 *   tex3d    one 3D unit, white                             0x20 (STR)
 *
 * Build and run on the blade (X must be UP):
 *   gcc -O2 -Wall -Wextra -std=c99 -o glwcclamp glwcclamp.c -lGL -lX11
 * GLWCCLAMP_STATE=<name> runs one state only.
 *   cd /root/mesa && meson devenv -C b-wildcat \
 *      env WILDCAT_NATIVE=1 DISPLAY=:1 /root/wildcat/probe/glwcclamp
 */
#define GL_GLEXT_PROTOTYPES
#include <GL/gl.h>
#include <GL/glext.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TOL		8

static int failures;
static unsigned W, H;

static void check(int ok, const char *what)
{
	printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what);
	if (!ok)
		failures++;
}

static unsigned expect_byte(float l, float r, float t)
{
	float cl = l < 0.0f ? 0.0f : l > 1.0f ? 1.0f : l;
	float cr = r < 0.0f ? 0.0f : r > 1.0f ? 1.0f : r;
	float v = cl + (cr - cl) * t;

	return (unsigned)(v * 255.0f + 0.5f);
}

enum {
	S_TEX = 1, S_CULL = 2, S_FOG = 4, S_TWO = 8, S_CLIP = 16, S_TEX3D = 32
};

static GLuint tex2d[2], tex3d;

static void white_textures(void)
{
	static const unsigned char white[4] = { 255, 255, 255, 255 };
	int u;

	glGenTextures(2, tex2d);
	for (u = 0; u < 2; u++) {
		glBindTexture(GL_TEXTURE_2D, tex2d[u]);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA,
			     GL_UNSIGNED_BYTE, white);
	}
	glGenTextures(1, &tex3d);
	glBindTexture(GL_TEXTURE_3D, tex3d);
	glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexImage3D(GL_TEXTURE_3D, 0, GL_RGBA8, 1, 1, 1, 0, GL_RGBA,
		    GL_UNSIGNED_BYTE, white);
}

static void set_state(unsigned st, int on)
{
	static const GLdouble keep_all[4] = { 0.0, 0.0, 0.0, 1.0 };

	if (st & (S_TEX | S_TWO)) {
		glActiveTexture(GL_TEXTURE0);
		glBindTexture(GL_TEXTURE_2D, tex2d[0]);
		glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
		if (on)
			glEnable(GL_TEXTURE_2D);
		else
			glDisable(GL_TEXTURE_2D);
	}
	if (st & S_TWO) {
		glActiveTexture(GL_TEXTURE1);
		glBindTexture(GL_TEXTURE_2D, tex2d[1]);
		glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
		if (on)
			glEnable(GL_TEXTURE_2D);
		else
			glDisable(GL_TEXTURE_2D);
		glActiveTexture(GL_TEXTURE0);
	}
	if (st & S_TEX3D) {
		glBindTexture(GL_TEXTURE_3D, tex3d);
		glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
		if (on)
			glEnable(GL_TEXTURE_3D);
		else
			glDisable(GL_TEXTURE_3D);
	}
	if (st & S_CULL) {
		glCullFace(GL_BACK);
		glFrontFace(GL_CCW);
		if (on)
			glEnable(GL_CULL_FACE);
		else
			glDisable(GL_CULL_FACE);
	}
	if (st & S_FOG) {
		/* Linear fog at eye distance 0 with start 10, end 20: the
		 * factor (20 - 0) / 10 clamps to 1, so the colour is kept. */
		glFogi(GL_FOG_MODE, GL_LINEAR);
		glFogf(GL_FOG_START, 10.0f);
		glFogf(GL_FOG_END, 20.0f);
		if (on)
			glEnable(GL_FOG);
		else
			glDisable(GL_FOG);
	}
	if (st & S_CLIP) {
		glClipPlane(GL_CLIP_PLANE0, keep_all);
		if (on)
			glEnable(GL_CLIP_PLANE0);
		else
			glDisable(GL_CLIP_PLANE0);
	}
}

static void corner(unsigned st, float c, float x, float y, float s, float t)
{
	glColor4f(c, c, c, c);
	if (st & S_TWO) {
		glMultiTexCoord2f(GL_TEXTURE0, s, t);
		glMultiTexCoord2f(GL_TEXTURE1, s, t);
	} else if (st & S_TEX3D) {
		glTexCoord3f(s, t, 0.5f);
	} else if (st & S_TEX) {
		glTexCoord2f(s, t);
	}
	glVertex2f(x, y);
}

static void run_arm(const char *state, unsigned st, const char *name,
		    float l, float r)
{
	static const int xs[3] = { 102, 200, 297 };
	unsigned char px[4];
	char label[200];
	int i;

	printf("\n-- %s/%s arm: left %.2f, right %.2f --\n", state, name, l, r);
	glClear(GL_COLOR_BUFFER_BIT);
	set_state(st, 1);
	glBegin(GL_QUADS);
	corner(st, l, 100, 100, 0.25f, 0.25f);
	corner(st, r, 300, 100, 0.75f, 0.25f);
	corner(st, r, 300, 140, 0.75f, 0.75f);
	corner(st, l, 100, 140, 0.25f, 0.75f);
	glEnd();
	glFinish();
	set_state(st, 0);
	for (i = 0; i < 3; i++) {
		float t = ((float)xs[i] + 0.5f - 100.0f) / 200.0f;
		unsigned e = expect_byte(l, r, t);

		glReadPixels(xs[i], 120, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
		snprintf(label, sizeof(label),
			 "x=%d: %u/%u/%u/A=%u, per-vertex clamp says %u",
			 xs[i], px[0], px[1], px[2], px[3], e);
		check(abs((int)px[0] - (int)e) <= TOL &&
		      abs((int)px[1] - (int)e) <= TOL &&
		      abs((int)px[2] - (int)e) <= TOL &&
		      abs((int)px[3] - (int)e) <= TOL, label);
	}
}

int main(void)
{
	static int attribs[] = {
		GLX_RGBA, GLX_DOUBLEBUFFER, GLX_ALPHA_SIZE, 8,
		GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8, None
	};
	Display *dpy;
	XVisualInfo *vi;
	GLXContext ctx;
	XSetWindowAttributes swa;
	Window win;
	const char *renderer;
	GLint alpha_bits = 0;
	int native;

	dpy = XOpenDisplay(NULL);
	if (!dpy) {
		fprintf(stderr, "glwcclamp: cannot open DISPLAY (X must be up)\n");
		return 1;
	}
	W = (unsigned)DisplayWidth(dpy, DefaultScreen(dpy));
	H = (unsigned)DisplayHeight(dpy, DefaultScreen(dpy));
	vi = glXChooseVisual(dpy, DefaultScreen(dpy), attribs);
	if (!vi) {
		fprintf(stderr, "glwcclamp: no double-buffered RGBA8+A8 visual\n");
		return 1;
	}
	ctx = glXCreateContext(dpy, vi, NULL, True);
	memset(&swa, 0, sizeof(swa));
	swa.colormap = XCreateColormap(dpy, RootWindow(dpy, vi->screen),
				       vi->visual, AllocNone);
	win = XCreateWindow(dpy, RootWindow(dpy, vi->screen), 0, 0, W, H, 0,
			    vi->depth, InputOutput, vi->visual, CWColormap,
			    &swa);
	XStoreName(dpy, win, "glwcclamp");
	XMapWindow(dpy, win);
	XSync(dpy, False);
	if (!ctx || !glXMakeCurrent(dpy, win, ctx)) {
		fprintf(stderr, "glwcclamp: context/make-current failed\n");
		return 1;
	}
	renderer = (const char *)glGetString(GL_RENDERER);
	glGetIntegerv(GL_ALPHA_BITS, &alpha_bits);
	printf("GL_RENDERER: %s\nwindow     : %ux%u, %d alpha bits\n",
	       renderer ? renderer : "(null)", W, H, alpha_bits);
	native = renderer && strstr(renderer, "native draw submission") != NULL;
	check(native, "the native draw path is installed");
	check(alpha_bits == 8, "the drawable has a readable alpha channel");
	if (!native || alpha_bits != 8) {
		printf("== FAIL: cannot measure ==\n");
		return 1;
	}

	glViewport(0, 0, (GLsizei)W, (GLsizei)H);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrtho(0.0, (double)W, 0.0, (double)H, -1.0, 1.0);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_BLEND);
	glDisable(GL_DITHER);
	glShadeModel(GL_SMOOTH);
	glClearColor(0.0f, 0.0f, 0.0f, 0.0f);

	white_textures();
	{
		static const struct { const char *name; unsigned st; } states[] = {
			{ "plain", 0 }, { "tex", S_TEX }, { "cull", S_CULL },
			{ "culltex", S_CULL | S_TEX }, { "fog", S_FOG },
			{ "fogtex", S_FOG | S_TEX }, { "two", S_TWO },
			{ "twocull", S_TWO | S_CULL }, { "clip", S_CLIP },
			{ "tex3d", S_TEX3D },
		};
		const char *only = getenv("GLWCCLAMP_STATE");
		unsigned k;

		for (k = 0; k < sizeof(states) / sizeof(states[0]); k++) {
			if (only && strcmp(only, states[k].name))
				continue;
			run_arm(states[k].name, states[k].st, "range", 1.0f, 0.0f);
			run_arm(states[k].name, states[k].st, "over", 2.0f, 0.0f);
			run_arm(states[k].name, states[k].st, "under", -1.0f, 1.0f);
		}
	}
	glXSwapBuffers(dpy, win);

	printf(failures ? "== FAIL: %d failure(s) ==\n"
			: "== PASS: %d failure(s) ==\n", failures);
	glXMakeCurrent(dpy, None, NULL);
	glXDestroyContext(dpy, ctx);
	XDestroyWindow(dpy, win);
	XFree(vi);
	XCloseDisplay(dpy);
	return failures ? 1 : 0;
}
