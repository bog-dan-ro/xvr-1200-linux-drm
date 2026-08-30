// SPDX-License-Identifier: MIT
/*
 * glwctexgen -- what does glTexGen / the texture matrix do on this driver, and
 * which path runs it?
 *
 * The vendor implements texture-coordinate generation on the geometry engine
 * (per-coordinate function codes 0xa9 OBJECT_LINEAR, 0xaa EYE_LINEAR, 0xab
 * SPHERE_MAP, 0xac NORMAL_MAP, 0xad REFLECTION_MAP in registers 110..113, the
 * planes in 114..129, the texture matrix in 94..109 and texcoord function 51 --
 * findings/phase8_go_wild/A14_texgen_re_2026-08-30.md).  Mesa compiles all of
 * it into the vertex program instead, and this driver's hardware-T&L reader
 * keeps a draw on the engine only when every output is an affine map of ONE
 * vertex input.  Object- and eye-linear generation and a texture matrix are
 * such maps (of the position, or of the texcoord); sphere/reflection mapping
 * is not (it needs the normal and a normalise), so those draws are interpreted
 * on the CPU.
 *
 * Each arm draws one quad, x,y in [-1,1] (object space), under
 * glOrtho(-2,2,-2,2), textured with a 2x2 NEAREST/CLAMP_TO_EDGE image whose
 * texels are red (0,0), green (1,0), blue (0,1), white (1,1), and reads the
 * quad's four quadrant centres; the expectation is the GL specification's
 * arithmetic, worked in the arm comment.  Pixels prove correctness; the
 * per-process "hardware T&L ... fell back" statistics that Mesa prints at
 * exit say which path drew them, and are the reason this probe exists.
 *
 * Arms (GLWCTEXGEN_ARM=, default all):
 *   objlinear  S = 0.5 x + 0.5, T = 0.5 y + 0.5 (object planes): texels as laid out
 *   eyelinear  S plane set at identity modelview, then the quad drawn under a
 *              modelview translated by +1 in x: S = 0.25 (x + 1) + 0.5, in
 *              [0.5, 1.0] -- the whole quad samples texel column 1
 *   texmatrix  glMatrixMode(GL_TEXTURE) translate(0.5, 0, 0): s in [0.5, 1.5],
 *              clamped -- column 1 everywhere
 *   sphere     GL_SPHERE_MAP on S and T, flat normal (1,1,1)/sqrt(3), the quad
 *              at eye z = -10 so GL's per-vertex eye vector u = normalize(x, y,
 *              -10) is nearly (0,0,-1) at every vertex: r = u - 2 (n.u) n is
 *              (0.63..0.69, same, -0.46..-0.20), s = t in [0.77, 0.80] --
 *              texel (1,1), white, everywhere.  (At eye z = 0 the eye vector
 *              lies in the quad's plane and the map degenerates to a texel
 *              per quadrant -- measured on the interpreter, not a bug.)
 *              Not run by default: it is interpreted on the CPU (the normal
 *              and the normalise are not an affine map), so the gate's
 *              native-statistics check would refuse it.  GLWCTEXGEN_ARM=sphere
 *              or =all runs it.
 *
 * Build and run on the blade (X must be UP):
 *   gcc -O2 -Wall -Wextra -std=c99 -o glwctexgen glwctexgen.c -lGL -lX11 -lm
 *   cd /root/mesa && meson devenv -C b-wildcat \
 *      env WILDCAT_NATIVE=1 DISPLAY=:1 /root/wildcat/probe/glwctexgen
 */
#include <GL/gl.h>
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

/* Texel colours: index = s_texel + 2 * t_texel. */
static const unsigned char texel_rgb[4][3] = {
	{ 255, 0, 0 }, { 0, 255, 0 }, { 0, 0, 255 }, { 255, 255, 255 }
};
static const char *const texel_name[4] = { "red", "green", "blue", "white" };

/* Window pixel of object-space (x, y) under glOrtho(-2,2,-2,2) and a modelview
 * translation of (tx, 0). */
static void window_of(float x, float y, float tx, unsigned *px, unsigned *py)
{
	*px = (unsigned)((float)W * ((x + tx) / 4.0f + 0.5f) + 0.5f);
	*py = (unsigned)((float)H * (y / 4.0f + 0.5f) + 0.5f);
}

static void expect_texel(float x, float y, float tx, unsigned texel,
			 const char *what)
{
	unsigned char px[4];
	unsigned wx, wy;
	char label[200];

	window_of(x, y, tx, &wx, &wy);
	glReadPixels((GLint)wx, (GLint)wy, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
	snprintf(label, sizeof(label),
		 "%s at object (%+.1f,%+.1f) -> window (%u,%u) is %s: %u/%u/%u",
		 what, (double)x, (double)y, wx, wy, texel_name[texel],
		 px[0], px[1], px[2]);
	check(abs((int)px[0] - (int)texel_rgb[texel][0]) <= TOL &&
	      abs((int)px[1] - (int)texel_rgb[texel][1]) <= TOL &&
	      abs((int)px[2] - (int)texel_rgb[texel][2]) <= TOL, label);
}

static void draw_quad(float nx, float ny, float nz, float z)
{
	glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	glColor3f(1.0f, 1.0f, 1.0f);
	glBegin(GL_QUADS);
	glNormal3f(nx, ny, nz);
	glTexCoord2f(0.0f, 0.0f); glVertex3f(-1.0f, -1.0f, z);
	glTexCoord2f(1.0f, 0.0f); glVertex3f( 1.0f, -1.0f, z);
	glTexCoord2f(1.0f, 1.0f); glVertex3f( 1.0f,  1.0f, z);
	glTexCoord2f(0.0f, 1.0f); glVertex3f(-1.0f,  1.0f, z);
	glEnd();
	glFinish();
}

int main(void)
{
	static int attribs[] = {
		GLX_RGBA, GLX_DOUBLEBUFFER, GLX_DEPTH_SIZE, 16,
		GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8, None
	};
	static const char *const names[] = {
		"objlinear", "eyelinear", "texmatrix", "sphere"
	};
	static const GLfloat s_obj[4] = { 0.5f, 0.0f, 0.0f, 0.5f };
	static const GLfloat t_obj[4] = { 0.0f, 0.5f, 0.0f, 0.5f };
	static const GLfloat s_eye[4] = { 0.25f, 0.0f, 0.0f, 0.75f };
	unsigned char texels[4 * 4];
	Display *dpy;
	XVisualInfo *vi;
	GLXContext ctx;
	XSetWindowAttributes swa;
	Window win;
	GLuint tex;
	const char *renderer, *arm;
	unsigned arm_index, arm_first = 0, arm_end = 3, i;
	int native;

	arm = getenv("GLWCTEXGEN_ARM");
	if (arm && *arm && strcmp(arm, "all")) {
		unsigned k;

		for (k = 0; k < 4; k++)
			if (!strcmp(arm, names[k]))
				break;
		if (k == 4) {
			fprintf(stderr, "GLWCTEXGEN_ARM must be objlinear, eyelinear, "
					"texmatrix, sphere or all\n");
			return 2;
		}
		arm_first = k;
		arm_end = k + 1;
	} else if (arm && *arm) {
		arm_end = 4;
	}

	dpy = XOpenDisplay(NULL);
	if (!dpy) {
		fprintf(stderr, "glwctexgen: cannot open DISPLAY (X must be up)\n");
		return 1;
	}
	W = (unsigned)DisplayWidth(dpy, DefaultScreen(dpy));
	H = (unsigned)DisplayHeight(dpy, DefaultScreen(dpy));
	vi = glXChooseVisual(dpy, DefaultScreen(dpy), attribs);
	if (!vi) {
		fprintf(stderr, "glwctexgen: no double-buffered RGBA visual\n");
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
	XStoreName(dpy, win, "glwctexgen");
	XMapWindow(dpy, win);
	XSync(dpy, False);
	if (!ctx || !glXMakeCurrent(dpy, win, ctx)) {
		fprintf(stderr, "glwctexgen: context/make-current failed\n");
		return 1;
	}
	renderer = (const char *)glGetString(GL_RENDERER);
	printf("GL_RENDERER: %s\nwindow     : %ux%u\n",
	       renderer ? renderer : "(null)", W, H);
	native = renderer && strstr(renderer, "native draw submission") != NULL;
	check(native, "the native draw path is installed");
	if (!native) {
		printf("== FAIL: not measuring the hardware ==\n");
		return 1;
	}

	glViewport(0, 0, (GLsizei)W, (GLsizei)H);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	/* Eye z in [-20, 0]: the sphere arm places its quad at z = -10. */
	glOrtho(-2.0, 2.0, -2.0, 2.0, 0.0, 20.0);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_LIGHTING);
	glShadeModel(GL_FLAT);

	for (i = 0; i < 4; i++) {
		texels[i * 4 + 0] = texel_rgb[i][0];
		texels[i * 4 + 1] = texel_rgb[i][1];
		texels[i * 4 + 2] = texel_rgb[i][2];
		texels[i * 4 + 3] = 255;
	}
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA,
		     GL_UNSIGNED_BYTE, texels);
	glEnable(GL_TEXTURE_2D);
	check(glGetError() == GL_NO_ERROR, "texture created");

	for (arm_index = arm_first; arm_index < arm_end; arm_index++) {
		float tx = 0.0f;

		printf("\n-- %s arm --\n", names[arm_index]);
		glDisable(GL_TEXTURE_GEN_S);
		glDisable(GL_TEXTURE_GEN_T);
		glMatrixMode(GL_TEXTURE);
		glLoadIdentity();
		glMatrixMode(GL_MODELVIEW);
		glLoadIdentity();

		switch (arm_index) {
		case 0:	/* objlinear */
			glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_OBJECT_LINEAR);
			glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_OBJECT_LINEAR);
			glTexGenfv(GL_S, GL_OBJECT_PLANE, s_obj);
			glTexGenfv(GL_T, GL_OBJECT_PLANE, t_obj);
			glEnable(GL_TEXTURE_GEN_S);
			glEnable(GL_TEXTURE_GEN_T);
			draw_quad(0.0f, 0.0f, 1.0f, -1.0f);
			expect_texel(-0.5f, -0.5f, tx, 0, "lower left");
			expect_texel( 0.5f, -0.5f, tx, 1, "lower right");
			expect_texel(-0.5f,  0.5f, tx, 2, "upper left");
			expect_texel( 0.5f,  0.5f, tx, 3, "upper right");
			break;
		case 1:	/* eyelinear */
			/* Planes are multiplied by the inverse modelview at
			 * glTexGen time: identity here, so the eye plane IS
			 * s_eye.  The draw then runs under translate(+1,0,0),
			 * S = 0.25 x_eye + 0.75 = 0.25 (x + 1) + 0.75 in
			 * [0.75, 1.25] for x in [-1, 1] -- column 1 everywhere,
			 * while an object-space reading of the same numbers
			 * would give [0.5, 1.0]: also column 1.  So T carries
			 * the discriminator instead: T = 0.5 y_eye + 0.5 with
			 * the modelview ALSO translated by +1 in y is
			 * [0.5, 1.5] -- row 1 everywhere; an object-space
			 * reading gives rows 0 and 1. */
			glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_EYE_LINEAR);
			glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_EYE_LINEAR);
			glTexGenfv(GL_S, GL_EYE_PLANE, s_eye);
			glTexGenfv(GL_T, GL_EYE_PLANE, t_obj);
			glEnable(GL_TEXTURE_GEN_S);
			glEnable(GL_TEXTURE_GEN_T);
			tx = 1.0f;
			glTranslatef(tx, 1.0f, 0.0f);
			draw_quad(0.0f, 0.0f, 1.0f, -1.0f);
			/* The quad now sits at window y in [H/2, 3H/4]; read
			 * its lower and upper halves at object y = -0.5, +0.5
			 * which map to eye y = 0.5, 1.5. */
			{
				unsigned char px[4];
				unsigned wx, wy;
				char label[160];
				float ys[2] = { -0.5f, 0.5f };
				unsigned k;

				for (k = 0; k < 2; k++) {
					wx = (unsigned)((float)W * ((-0.5f + tx) / 4.0f + 0.5f) + 0.5f);
					wy = (unsigned)((float)H * ((ys[k] + 1.0f) / 4.0f + 0.5f) + 0.5f);
					glReadPixels((GLint)wx, (GLint)wy, 1, 1, GL_RGBA,
						     GL_UNSIGNED_BYTE, px);
					snprintf(label, sizeof(label),
						 "eye-linear at object (-0.5,%+.1f) -> window (%u,%u) "
						 "is white (column 1, row 1): %u/%u/%u",
						 (double)ys[k], wx, wy, px[0], px[1], px[2]);
					check(abs((int)px[0] - 255) <= TOL &&
					      abs((int)px[1] - 255) <= TOL &&
					      abs((int)px[2] - 255) <= TOL, label);
				}
			}
			break;
		case 2:	/* texmatrix */
			glMatrixMode(GL_TEXTURE);
			glTranslatef(0.5f, 0.0f, 0.0f);
			glMatrixMode(GL_MODELVIEW);
			draw_quad(0.0f, 0.0f, 1.0f, -1.0f);
			expect_texel(-0.5f, -0.5f, tx, 1, "lower left");
			expect_texel( 0.5f, -0.5f, tx, 1, "lower right");
			expect_texel(-0.5f,  0.5f, tx, 3, "upper left");
			expect_texel( 0.5f,  0.5f, tx, 3, "upper right");
			break;
		case 3:	/* sphere */
			glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_SPHERE_MAP);
			glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_SPHERE_MAP);
			glEnable(GL_TEXTURE_GEN_S);
			glEnable(GL_TEXTURE_GEN_T);
			draw_quad(0.57735f, 0.57735f, 0.57735f, -10.0f);
			expect_texel(-0.5f, -0.5f, tx, 3, "lower left");
			expect_texel( 0.5f,  0.5f, tx, 3, "upper right");
			break;
		}
		glXSwapBuffers(dpy, win);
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
