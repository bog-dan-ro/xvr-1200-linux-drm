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
 * Method: one full-screen quad per frame at a known eye distance, first white
 * and then modulated by a solid non-grey 2D texture, on a black fog colour.
 * GL_LINEAR fog makes every read-back channel equal to base_channel *
 * f = (end - d)/(end - start), clamped to [0,1].  The textured arm is the A7
 * selector gate: it must run natively with vertex output 0xbf, not merely
 * reproduce the old untextured 0xbd pixels.
 *
 * Run it BOTH ways -- WILDCAT_FOG=1 is the hardware, WILDCAT_FOG=0 diverts to
 * softpipe and is the reference arm.  GLWCFOG_ARM=untextured, textured,
 * textured-varying, tex3d or texcube selects one diagnostic arm; the gate
 * leaves it unset and always covers all five.
 *
 * The tex3d and texcube arms are the 2026-08-30 widening of A7: fog with one
 * 3D or one cube-map texture.  __TC3ValidateFunctions@00139acc selects vertex
 * output 0xbf for every textured fogged pre-lit state -- the target only
 * changes the vertex-mode target field (0x70000 / 0x30000), exactly as it does
 * unfogged -- and the Solaris device libraries agree
 * (findings/phase8_go_wild/A5_A7_vertex_output_selector_proved_2026-08-30.md).
 * Both arms use a solid single-level texture so the expected pixel is the same
 * fogged colour as the 2D arm; what they test is that the draw runs NATIVELY
 * with fog (the gate forbids the fog divert counters) and lands the right
 * pixels.
 * It refuses to report anything unless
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
#define GL_GLEXT_PROTOTYPES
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
	static const GLubyte texels[2 * 2 * 4] = {
		224, 128, 64, 255,  224, 128, 64, 255,
		224, 128, 64, 255,  224, 128, 64, 255,
	};
	Display *dpy;
	XVisualInfo *vi;
	GLXContext ctx;
	XSetWindowAttributes swa;
	Window win;
	const char *renderer;
	GLuint texture, texture1;
	const char *arm;
	GLuint texture3d, texturecube;
	unsigned W, H, i, arm_index, arm_first = 0, arm_end = 6;
	int native, nofog;
	void (*tex_image_3d)(GLenum, GLint, GLint, GLsizei, GLsizei, GLsizei,
			     GLint, GLenum, GLenum, const void *);

	arm = getenv("GLWCFOG_ARM");
	if (arm && *arm) {
		if (!strcmp(arm, "untextured"))
			arm_end = 1;
		else if (!strcmp(arm, "textured")) {
			arm_first = 1;
			arm_end = 2;
		} else if (!strcmp(arm, "textured-varying")) {
			arm_first = 2;
			arm_end = 3;
		} else if (!strcmp(arm, "tex3d")) {
			arm_first = 3;
			arm_end = 4;
		} else if (!strcmp(arm, "texcube")) {
			arm_first = 4;
			arm_end = 5;
		} else if (!strcmp(arm, "twounit"))
			arm_first = 5;
		else {
			fprintf(stderr,
				"GLWCFOG_ARM must be untextured, textured, "
				"textured-varying, tex3d, texcube or twounit\n");
			return 2;
		}
	}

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
	/*
	 * GLWCFOG_NOFOG=1 is a diagnostic: the same arms with fog OFF, so a
	 * failing textured arm can be told apart from a failing texture target.
	 */
	nofog = getenv("GLWCFOG_NOFOG") && *getenv("GLWCFOG_NOFOG") == '1';
	if (nofog)
		printf("GLWCFOG_NOFOG: fog disabled, expecting f = 1 everywhere\n");
	else
		glEnable(GL_FOG);
	glGenTextures(1, &texture);
	glBindTexture(GL_TEXTURE_2D, texture);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA,
		     GL_UNSIGNED_BYTE, texels);

	/*
	 * One solid 2x2x2 3D texture and one solid 2x2 cube map, both a single
	 * level, both the same colour as the 2D texture.  glTexImage3D is GL 1.2
	 * core but fetched through GLX so the probe builds against any header.
	 */
	tex_image_3d = (void (*)(GLenum, GLint, GLint, GLsizei, GLsizei,
				 GLsizei, GLint, GLenum, GLenum, const void *))
		glXGetProcAddressARB((const GLubyte *)"glTexImage3D");
	check(tex_image_3d != NULL, "glTexImage3D is available");
	glGenTextures(1, &texture3d);
	glBindTexture(GL_TEXTURE_3D, texture3d);
	glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_S, GL_CLAMP);
	glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_T, GL_CLAMP);
	glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_R, GL_CLAMP);
	if (tex_image_3d) {
		static GLubyte texels3d[2 * 2 * 2 * 4];

		for (i = 0; i < sizeof(texels3d); i++)
			texels3d[i] = texels[i % 4];
		tex_image_3d(GL_TEXTURE_3D, 0, GL_RGBA, 2, 2, 2, 0, GL_RGBA,
			     GL_UNSIGNED_BYTE, texels3d);
	}
	glGenTextures(1, &texturecube);
	glBindTexture(GL_TEXTURE_CUBE_MAP, texturecube);
	glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	for (i = 0; i < 6; i++)
		glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + i, 0, GL_RGBA, 2, 2,
			     0, GL_RGBA, GL_UNSIGNED_BYTE, texels);
	glBindTexture(GL_TEXTURE_2D, texture);
	check(glGetError() == GL_NO_ERROR, "3D and cube textures created");
	/*
	 * ABI 1.53: unit 1's texture for the two-unit arm -- solid WHITE, so
	 * MODULATE x MODULATE reduces to the one-unit arithmetic and the
	 * expected pixel stays the textured arm's fogged 224/128/64.  What the
	 * arm tests is that a two-unit fogged draw runs NATIVELY (the gate
	 * forbids the fog divert counters) and fogs.
	 */
	{
		static const GLubyte white_texels[2 * 2 * 4] = {
			255, 255, 255, 255, 255, 255, 255, 255,
			255, 255, 255, 255, 255, 255, 255, 255,
		};

		glActiveTexture(GL_TEXTURE1);
		glGenTextures(1, &texture1);
		glBindTexture(GL_TEXTURE_2D, texture1);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP);
		glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 2, 2, 0, GL_RGBA,
			     GL_UNSIGNED_BYTE, white_texels);
		glDisable(GL_TEXTURE_2D);
		glActiveTexture(GL_TEXTURE0);
		check(glGetError() == GL_NO_ERROR, "unit 1 texture created");
	}

	for (arm_index = arm_first; arm_index < arm_end; arm_index++) {
		const int textured = arm_index != 0;
		const int varying_color = arm_index == 2;
		const int tex3d = arm_index == 3;
		const int texcube = arm_index == 4;
		const int twounit = arm_index == 5;
		const unsigned base[3] = {
			textured ? 224u : 255u,
			textured ? 128u : 255u,
			textured ?  64u : 255u,
		};

		printf("\n-- %s fog arm --\n",
		       twounit ?
			"TWO 2D units (MODULATE x MODULATE), vertex colour (ABI 1.53)" :
		       texcube ?
			"single CUBE textured, constant colour (expect output 0xbf)" :
		       tex3d ?
			"single 3D textured, constant colour (expect output 0xbf)" :
		       varying_color ?
			"single 2D textured, vertex colour (expect output 0xbf)" :
		       textured ?
			"single 2D textured, constant colour (expect output 0xbf)" :
			"untextured (output 0xbd control)");
		/* Exactly one target enabled at a time; GL samples the highest
		 * enabled one, so the others must be OFF, not merely unbound. */
		if (textured && !tex3d && !texcube)
			glEnable(GL_TEXTURE_2D);
		else
			glDisable(GL_TEXTURE_2D);
		glActiveTexture(GL_TEXTURE1);
		if (twounit)
			glEnable(GL_TEXTURE_2D);
		else
			glDisable(GL_TEXTURE_2D);
		glActiveTexture(GL_TEXTURE0);
		if (tex3d)
			glEnable(GL_TEXTURE_3D);
		else
			glDisable(GL_TEXTURE_3D);
		if (texcube)
			glEnable(GL_TEXTURE_CUBE_MAP);
		else
			glDisable(GL_TEXTURE_CUBE_MAP);
		if (tex3d && !tex_image_3d) {
			check(0, "3D arm skipped: no glTexImage3D");
			continue;
		}

		for (i = 0; i < NPROBE; i++) {
			const float d = probe_distance[i];
			/*
			 * A quad that covers the window at this distance.  With
			 * glFrustum(-1,1,-1,1,n,f) the visible half-extent at eye
			 * distance d is d/n; 1.2x guarantees the centre pixel is
			 * inside it whatever the aspect ratio does.
			 */
			const float e = 1.2f * d / Z_NEAR;
			unsigned char px[4] = { 0, 0, 0, 0 };
			unsigned want[3], c;
			float factor;
			char label[160];

			glClearColor(0.0f, 0.0f, 1.0f, 1.0f);
			glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
			glLoadIdentity();
			glTranslatef(0.0f, 0.0f, -d);
			glColor3f(1.0f, 1.0f, 1.0f);
			glBegin(GL_QUADS);
			if (texcube)
				glTexCoord3f(0.0f, 0.0f, 1.0f);
			else
				glTexCoord3f(0.0f, 0.0f, 0.5f);
			if (twounit)
				glMultiTexCoord2f(GL_TEXTURE1, 0.0f, 0.0f);
			if (varying_color || twounit)
				glColor3f(1.0f, 1.0f, 1.0f);
			glVertex3f(-e, -e, 0.0f);
			if (texcube)
				glTexCoord3f(0.0f, 0.0f, 1.0f);
			else
				glTexCoord3f(1.0f, 0.0f, 0.5f);
			if (twounit)
				glMultiTexCoord2f(GL_TEXTURE1, 1.0f, 0.0f);
			if (varying_color || twounit)
				glColor3f(1.0f, 1.0f, 1.0f);
			glVertex3f( e, -e, 0.0f);
			if (texcube)
				glTexCoord3f(0.0f, 0.0f, 1.0f);
			else
				glTexCoord3f(1.0f, 1.0f, 0.5f);
			if (twounit)
				glMultiTexCoord2f(GL_TEXTURE1, 1.0f, 1.0f);
			if (varying_color || twounit)
				glColor3f(1.0f, 1.0f, 1.0f);
			glVertex3f( e,  e, 0.0f);
			if (texcube)
				glTexCoord3f(0.0f, 0.0f, 1.0f);
			else
				glTexCoord3f(0.0f, 1.0f, 0.5f);
			if (twounit)
				glMultiTexCoord2f(GL_TEXTURE1, 0.0f, 1.0f);
			if (varying_color || twounit)
				glColor3f(1.0f, 1.0f, 1.0f);
			glVertex3f(-e,  e, 0.0f);
			glEnd();

			glFinish();
			glReadPixels((GLint)(W / 2), (GLint)(H / 2), 1, 1,
				     GL_RGBA, GL_UNSIGNED_BYTE, px);
			glXSwapBuffers(dpy, win);

			factor = nofog ? 1.0f : expected_factor(d);
			for (c = 0; c < 3; c++)
				want[c] =
					(unsigned)(factor * (float)base[c] + 0.5f);
			snprintf(label, sizeof(label),
				 "d=%5.1f f=%.3f RGB got %3u/%3u/%3u, want "
				 "%3u/%3u/%3u", d, factor, px[0], px[1], px[2],
				 want[0], want[1], want[2]);
			check(abs((int)px[0] - (int)want[0]) <= TOL &&
			      abs((int)px[1] - (int)want[1]) <= TOL &&
			      abs((int)px[2] - (int)want[2]) <= TOL, label);
			/* The clear is blue and no expected sample is. */
			if (px[2] > px[0] + TOL)
				check(0, "  ...and the quad did not cover the "
				         "centre (read back the clear colour)");
		}
	}

	printf(failures ? "== FAIL: %d failure(s) ==\n"
			: "== PASS: %d failure(s) ==\n", failures);
	glDeleteTextures(1, &texture);
	glDeleteTextures(1, &texture1);
	glDeleteTextures(1, &texture3d);
	glDeleteTextures(1, &texturecube);
	glXMakeCurrent(dpy, None, NULL);
	glXDestroyContext(dpy, ctx);
	XDestroyWindow(dpy, win);
	XFree(vi);
	XCloseDisplay(dpy);
	return failures ? 1 : 0;
}
