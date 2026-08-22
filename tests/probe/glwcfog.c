// SPDX-License-Identifier: MIT
/*
 * glwcfog -- does hardware fog put the right pixels on the screen?
 *
 * This probe exists because the piglit fog tests CANNOT answer it -- though not
 * for the reason first assumed.  `fog-modes` DOES reach the hardware under the
 * profile's own environment, and it is a real guard: it is what caught fog being
 * silently dropped on the draw module.  What it cannot do is see a WRONG FOG
 * COORDINATE, because it is orthographic AND sets its fog range equal to its
 * depth range -- clip z, NDC z and eye distance are then all affine in each
 * other, so every wrong mapping looks partly right.  Three different scale
 * constants were fitted against it and each got some of its five probes.
 *
 * (`gl-1.0-fog-linear-floor` is a separate matter: it fails on bare system
 * softpipe with no wildcat driver loaded, so it is not this driver's test to
 * pass at all.)
 *
 * So this probe is built to tell EYE-SPACE fog apart from fog computed on a
 * transformed z, which is the bug ABI 1.32 fixed:
 *
 *   - the projection is PERSPECTIVE, so eye z is not affine in clip z or NDC z;
 *   - the fog range (FOG_START..FOG_END) is deliberately NOT the depth range
 *     (Z_NEAR..Z_FAR), so a coordinate normalised to the depth range cannot
 *     accidentally agree.
 *
 * Method: one full-screen quad per frame at a known eye distance, white on a
 * black fog colour.  GL_LINEAR fog then makes the read-back grey level BE the
 * fog factor f = (end - d)/(end - start) clamped to [0,1], so the measurement
 * is direct and the numbers are printed whether they pass or fail.
 *
 * Run it BOTH ways -- WILDCAT_FOG=1 is the hardware, WILDCAT_FOG=0 diverts to
 * softpipe and is the reference arm.  It refuses to report anything unless
 * GL_RENDERER says the native path is installed, because a probe that silently
 * measured softpipe is exactly how this project has fooled itself before -- and
 * on 2026-08-22 a MISSING statistics line (wildcat_report_drops used to bail out
 * when nothing had been submitted natively) was itself misread as proof that
 * piglit never reached the hardware.
 *
 * Build and run on the blade (X must be UP):
 *   gcc -O2 -Wall -Wextra -std=c99 -o glwcfog glwcfog.c -lGL -lX11 -lm
 *   cd /root/mesa && meson devenv -C b-wildcat \
 *      env WILDCAT_NATIVE=1 DISPLAY=:1 WILDCAT_FOG=1 /root/wildcat/probe/glwcfog
 */
#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * The depth range and the fog range are different intervals ON PURPOSE; see the
 * header comment.  FOG_START/END are eye-space distances.
 */
#define Z_NEAR		1.0f
#define Z_FAR		200.0f
#define FOG_START	10.0f
#define FOG_END		50.0f

/*
 * Tolerance, in 0..255 levels.  The hardware ramp is 32 piecewise-linear
 * segments with 10-bit levels; a LINEAR fog curve is exactly representable in
 * that form, so what is left is colour rounding and the ramp's level
 * quantisation.  Wide enough not to be flaky, far tighter than the errors the
 * wrong-coordinate bug produced (which reflected the curve entirely).
 */
#define TOL		8

static const float probe_distance[] = {
	5.0f,		/* nearer than FOG_START: f clamps to 1, no fog */
	10.0f,		/* exactly FOG_START */
	17.5f,		/* deliberately off a 32-segment boundary */
	20.0f,
	30.0f,		/* the midpoint: f = 0.5 */
	40.0f,
	50.0f,		/* exactly FOG_END */
	80.0f,		/* beyond FOG_END: f clamps to 0, fully fogged */
};
#define NPROBE (sizeof(probe_distance) / sizeof(probe_distance[0]))

static int failures;

static void check(int ok, const char *what)
{
	printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what);
	if (!ok)
		failures++;
}

/* GL_LINEAR fog, straight out of the GL specification. */
static float expected_factor(float d)
{
	float f = (FOG_END - d) / (FOG_END - FOG_START);

	return f < 0.0f ? 0.0f : (f > 1.0f ? 1.0f : f);
}

int main(void)
{
	static int attribs[] = {
		GLX_RGBA,
		GLX_DOUBLEBUFFER,
		GLX_DEPTH_SIZE, 16,
		GLX_RED_SIZE, 8,
		GLX_GREEN_SIZE, 8,
		GLX_BLUE_SIZE, 8,
		None
	};
	const GLfloat fog_color[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
	Display *dpy;
	XVisualInfo *vi;
	GLXContext ctx;
	XSetWindowAttributes swa;
	Window win;
	const char *renderer;
	unsigned W, H, i;
	int native;

	dpy = XOpenDisplay(NULL);
	if (!dpy) {
		fprintf(stderr, "glwcfog: cannot open DISPLAY (X must be up)\n");
		return 1;
	}
	W = (unsigned)DisplayWidth(dpy, DefaultScreen(dpy));
	H = (unsigned)DisplayHeight(dpy, DefaultScreen(dpy));

	vi = glXChooseVisual(dpy, DefaultScreen(dpy), attribs);
	if (!vi) {
		fprintf(stderr, "glwcfog: no double-buffered RGBA visual\n");
		return 1;
	}
	ctx = glXCreateContext(dpy, vi, NULL, True);
	if (!ctx) {
		fprintf(stderr, "glwcfog: glXCreateContext failed\n");
		return 1;
	}
	memset(&swa, 0, sizeof(swa));
	swa.colormap = XCreateColormap(dpy, RootWindow(dpy, vi->screen),
				       vi->visual, AllocNone);
	swa.event_mask = ExposureMask | StructureNotifyMask;
	win = XCreateWindow(dpy, RootWindow(dpy, vi->screen), 0, 0, W, H, 0,
			    vi->depth, InputOutput, vi->visual,
			    CWColormap | CWEventMask, &swa);
	XStoreName(dpy, win, "glwcfog");
	XMapWindow(dpy, win);
	XSync(dpy, False);
	if (!glXMakeCurrent(dpy, win, ctx)) {
		fprintf(stderr, "glwcfog: glXMakeCurrent failed\n");
		return 1;
	}

	renderer = (const char *)glGetString(GL_RENDERER);
	printf("GL_RENDERER: %s\n", renderer ? renderer : "(null)");
	printf("window     : %ux%u\n", W, H);
	printf("fog        : GL_LINEAR %.1f..%.1f, depth range %.1f..%.1f, "
	       "PERSPECTIVE\n", FOG_START, FOG_END, Z_NEAR, Z_FAR);
	/*
	 * The whole point of the probe.  Without the native path this measures
	 * softpipe and would "pass" while proving nothing about the hardware.
	 */
	native = renderer && strstr(renderer, "native draw submission") != NULL;
	check(native, "the native draw path is installed");
	if (!native) {
		printf("== FAIL: not measuring the hardware; "
		       "run under meson devenv with WILDCAT_NATIVE=1 ==\n");
		return 1;
	}

	glViewport(0, 0, (GLsizei)W, (GLsizei)H);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glFrustum(-1.0, 1.0, -1.0, 1.0, Z_NEAR, Z_FAR);
	glMatrixMode(GL_MODELVIEW);

	glDisable(GL_DEPTH_TEST);
	glShadeModel(GL_FLAT);
	glFogi(GL_FOG_MODE, GL_LINEAR);
	glFogf(GL_FOG_START, FOG_START);
	glFogf(GL_FOG_END, FOG_END);
	glFogfv(GL_FOG_COLOR, fog_color);
	glEnable(GL_FOG);

	for (i = 0; i < NPROBE; i++) {
		const float d = probe_distance[i];
		/*
		 * A quad that covers the window at this distance.  With
		 * glFrustum(-1,1,-1,1,n,f) the visible half-extent at eye
		 * distance d is d/n; 1.2x guarantees the centre pixel is inside
		 * it whatever the aspect ratio does.
		 */
		const float e = 1.2f * d / Z_NEAR;
		unsigned char px[4] = { 0, 0, 0, 0 };
		float want, got;
		char label[96];

		glClearColor(0.0f, 0.0f, 1.0f, 1.0f);	/* blue: never expected */
		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
		glLoadIdentity();
		glTranslatef(0.0f, 0.0f, -d);
		glColor3f(1.0f, 1.0f, 1.0f);
		glBegin(GL_QUADS);
		glVertex3f(-e, -e, 0.0f);
		glVertex3f( e, -e, 0.0f);
		glVertex3f( e,  e, 0.0f);
		glVertex3f(-e,  e, 0.0f);
		glEnd();

		glFinish();
		glReadPixels((GLint)(W / 2), (GLint)(H / 2), 1, 1, GL_RGBA,
			     GL_UNSIGNED_BYTE, px);
		glXSwapBuffers(dpy, win);

		want = expected_factor(d);
		got = (float)px[0] / 255.0f;
		snprintf(label, sizeof(label),
			 "d=%5.1f  f expected %.3f, measured %.3f  "
			 "(grey %3u, want %3u)", d, want, got, px[0],
			 (unsigned)(want * 255.0f + 0.5f));
		check(fabsf((float)px[0] - want * 255.0f) <= (float)TOL, label);
		/*
		 * A blue pixel means the quad never covered the centre, which
		 * would make the grey comparison meaningless rather than wrong.
		 */
		if (px[2] > px[0] + TOL)
			check(0, "  ...and the quad did not cover the centre "
			         "(read back the clear colour)");
	}

	printf(failures ? "== FAIL: %d failure(s) ==\n"
			: "== PASS: %d failure(s) ==\n", failures);
	glXMakeCurrent(dpy, None, NULL);
	glXDestroyContext(dpy, ctx);
	XDestroyWindow(dpy, win);
	XFree(vi);
	XCloseDisplay(dpy);
	return failures ? 1 : 0;
}
