// SPDX-License-Identifier: MIT
/*
 * glwclight -- fixed-function lighting: which path runs it, and are the pixels
 * GL's arithmetic?
 *
 * The vendor lights on the geometry engine (light parameters in state-frame
 * registers 192.., scene/model ambient in 42..48, the light function code in
 * 50, the normal as a 0x30001003 vertex attribute, the material as
 * 0x3000{5,6,7,8,9}x0n current-attribute commands --
 * docs/09-geometry-engine.md section 9.11).  Mesa compiles
 * lighting into the vertex program, which is not an affine map, so this driver
 * interprets those draws on the CPU today.  Each arm draws one quad under
 * glOrtho with a known normal and light, and reads its centre; the expectation
 * is the GL 1.x lighting equation worked in the arm comment.  Pixels prove
 * correctness; Mesa's exit statistics say which path drew them.
 *
 * Light 0 is directional at eye (0,0,1,0) with diffuse (1,1,1), specular
 * (1,1,1), ambient 0; the global ambient is (0.1,0.1,0.1); the material comes
 * from glColor through GL_COLOR_MATERIAL (GL_AMBIENT_AND_DIFFUSE) unless an
 * arm says otherwise.
 *
 * Arms (GLWCLIGHT_ARM=, default all):
 *   facing    normal (0,0,1), colour (0.5,0.25,1): N.L = 1
 *             -> 0.1*c + 1.0*c = 1.1c clamped: (0.55, 0.275, 1.0) -> 140/70/255
 *   tilted    normal (0.6,0,0.8): N.L = 0.8 -> 0.9c: (0.45,0.225,0.9) -> 115/57/230
 *   away      normal (0,0,-1): N.L clamps to 0 -> 0.1c: (0.05,0.025,0.1) -> 13/6/26
 *   material  GL_COLOR_MATERIAL off, glMaterial diffuse (0.2,0.8,0.4) ambient
 *             (0.5,0.5,0.5), normal (0,0,1): 0.1*(0.5) + 0.2/0.8/0.4 ->
 *             (0.25,0.85,0.45) -> 64/217/115
 *   specular  material specular (1,1,1) shininess 4, normal (0,0,1), light and
 *             viewer both along +z so the half vector is (0,0,1): N.H = 1,
 *             1^4 = 1 -> adds (1,1,1): white 255/255/255 on top of `facing`
 *   emission  material emission (0,0.5,0), colour black: (0,0.5,0) -> 0/128/0
 *   textured  colour (1,1,1) under a solid 2x2 GL_MODULATE texel (0.5,1,0.25):
 *             lit 1.1 clamps to 1 -> the texel: (0.5,1,0.25) -> 128/255/64
 *             (routine 0x13, selector 0x1d, vertex output 0xbf)
 *   twolights light 0 diffuse (0.5,0,0) from +z, light 1 diffuse (0,0.5,0)
 *             ambient (0,0,0.2) from (0.6,0,0.8), colour (1,1,1):
 *             (0.6, 0.5, 0.3) -> 153/128/77.  ABI 1.48 runs it on the complex
 *             routine 0x20; a driver that sends both lights to the
 *             single-light routine reads 153/25/76 (light 1's diffuse gone),
 *             which is the bug this arm caught.
 *   positional / attenuated / rotated  the ABI 1.48 complex forms: function
 *             0x83 with the table w word -1.0, function 0x85 with live
 *             attenuation words, and the isotropic object-space transform
 *             under a rotated+translated modelview.  All native.
 *   anisoposrot  a positional, attenuated light under a modelview that is
 *             anisotropic AND rotated AND translated: T(1,0,0) R(90,z)
 *             S(1,1,2) over the rectangle x in [-1,1], y in [0.5,1.5],
 *             which lands in eye space as x in [-0.5,0.5], y in [-1,1],
 *             z = -2 -- centred, so every corner is equidistant from the
 *             light at eye (0,0,98).  The eye-space-position form has to
 *             use the real modelview ROWS and its translation: a transposed
 *             rotation puts the rectangle at x in [1.5,2.5] and the centre
 *             reads the clear colour, and before ABI 1.74 the translation
 *             was read as a projective bottom row and the draw refused.
 *   sepspec2s (opt-in) `sepspec`'s highlight with GL_LIGHT_MODEL_TWO_SIDE and a
 *             second (black) light: separate specular beside two-sided
 *             lighting is outside the engine's envelope (one 2D unit,
 *             smooth, single-sided), so the draw leaves hardware T&L.  The
 *             separate specular must survive wherever it goes -- GL still
 *             says 255/255/255; a path that drops COLOR[1] reads the folded
 *             64/64/64.  Opt-in because the gate requires zero fallbacks
 *             from the default run.
 *   twosided2 two-sided lighting with TWO directional lights, front and back
 *             materials that differ in every channel (diffuse 1/0.5/0 and
 *             0.25/1/0.5, ambient 0.2 red and 0.2 blue) and light colours
 *             that differ per channel too: no single light-times-material
 *             product serves both faces, so the per-face RATIO is what is
 *             measured.  The lights carry specular too, front shininess 4
 *             and back 8.  GL: front 199/92/24, back 46/175/124.
 *   twosidedpos two-sided lighting under one POSITIONAL SPOT light at eye
 *             (0,0,1), pointing down -z (cutoff 45, exponent 2), with linear
 *             attenuation 0.25: every corner sees N.L = 2/sqrt6 at distance
 *             sqrt6, inside the cone at cosine 2/sqrt6.  GL: front 86/43/0,
 *             back 22/86/43.
 *   twosidedpos2 the positional light of `twosidedpos` plus a directional
 *             one: the ratio beside an attenuated light.  GL: front
 *             165/92/0, back 41/183/101.
 *   twosidedcm two-sided lighting under GL_COLOR_MATERIAL: every face
 *             (GL_FRONT, GL_BACK, GL_FRONT_AND_BACK) times every mode
 *             (AMBIENT_AND_DIFFUSE, DIFFUSE, AMBIENT, SPECULAR), with
 *             twosided2's lights and per-face materials plus a per-face
 *             emission, the vertex colour 0.6/0.3/0.9 replacing the
 *             tracked material on the tracked faces only.  The tracked
 *             term carries the raw light colour while an untracked face of
 *             it carries its product -- the mixed form.  GL_EMISSION is
 *             not exercised (refused by name).
 *   manylights more than 8 lights (ABI 1.76): 9, 16 and 32 lights of 1/32
 *             grey each sum to 72, 128 and 255, and with all 32 enabled
 *             each of lights 8, 15, 23 and 31 alone reads 128/64/191.
 *             SKIPs while GL_MAX_LIGHTS < 32: Mesa's MAX_LIGHTS is 8 in the
 *             development tree and 32 only in the package build
 *             (debian/patches/xvr-max-lights-32.patch); wc3dlights covers
 *             the engine without Mesa.
 *   normalize (opt-in) GL_NORMALIZE must FALL BACK: the engine's normalize is
 *             a table rsqrt (~14% off a non-unit normal); the CPU is exact.
 *   normalize (opt-in) GL_NORMALIZE with non-unit normals: (3,0,4) is
 *             (0.6,0,0.8) normalized, N.L = 0.8 -> 115/57/230 as `tilted`,
 *             and (0,0,0.5) is (0,0,1), N.L = 1 -> 140/70/255 as `facing`.
 *             The lit routines dot the normal exactly as sent and the
 *             vendor's normalizing routine pair is not in ABI 1.44, so Mesa
 *             must keep these draws on the CPU; gaterun.sh requires the
 *             fallback counter as well as the pixels.  A reader that cannot
 *             see GL_NORMALIZE (it leaves no state slot) sends the raw
 *             normal and reads 255/255/255 and 77/38/153 -- which is how
 *             piglit's draw-elements-vs-inputs failed on the first 1.44 Mesa.
 *
 * Build and run on the blade (X must be UP):
 *   gcc -O2 -Wall -Wextra -std=c99 -o glwclight glwclight.c -lGL -lX11 -lm
 *   cd /root/mesa && meson devenv -C b-wildcat \
 *      env WILDCAT_NATIVE=1 DISPLAY=:1 /root/wildcat/probe/glwclight
 */
#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <math.h>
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

static void expect_rgb(unsigned r, unsigned g, unsigned b, const char *what)
{
	unsigned char px[4];
	char label[200];

	glReadPixels((GLint)(W / 2), (GLint)(H / 2), 1, 1, GL_RGBA,
		     GL_UNSIGNED_BYTE, px);
	snprintf(label, sizeof(label), "%s: centre %u/%u/%u, GL says %u/%u/%u",
		 what, px[0], px[1], px[2], r, g, b);
	check(abs((int)px[0] - (int)r) <= TOL &&
	      abs((int)px[1] - (int)g) <= TOL &&
	      abs((int)px[2] - (int)b) <= TOL, label);
}

static void draw_quad(float nx, float ny, float nz, float r, float g, float b)
{
	/* GLWCLIGHT_GREY=1 clears to 64/64/64 so "drawn black" and "not
	 * drawn" read differently at the centre pixel. */
	glClearColor(getenv("GLWCLIGHT_GREY") ? 0.25f : 0.0f,
		     getenv("GLWCLIGHT_GREY") ? 0.25f : 0.0f,
		     getenv("GLWCLIGHT_GREY") ? 0.25f : 0.0f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	if (getenv("GLWCLIGHT_NOCM")) {
		const GLfloat m[4] = { r, g, b, 1.0f };

		glDisable(GL_COLOR_MATERIAL);
		glMaterialfv(GL_FRONT_AND_BACK, GL_AMBIENT_AND_DIFFUSE, m);
	}
	glColor3f(r, g, b);
	glBegin(GL_QUADS);
	glNormal3f(nx, ny, nz);
	glTexCoord2f(0.0f, 0.0f); glVertex3f(-1.0f, -1.0f, -1.0f);
	glTexCoord2f(1.0f, 0.0f); glVertex3f( 1.0f, -1.0f, -1.0f);
	glTexCoord2f(1.0f, 1.0f); glVertex3f( 1.0f,  1.0f, -1.0f);
	glTexCoord2f(0.0f, 1.0f); glVertex3f(-1.0f,  1.0f, -1.0f);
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
		"facing", "tilted", "away", "material", "specular", "emission",
		"textured", "twolights", "positional", "attenuated", "rotated",
		"culled", "spot", "localviewer", "twosided", "normalize",
		"aniso", "flatlit", "anisopos", "sepspec", "anisolv",
		"anisoposrot", "eyespace", "sepspec2s", "twosided2", "twosidedpos",
		"twosidedpos2", "twosidedcm", "manylights"
	};
	static const GLfloat light_pos[4] = { 0.0f, 0.0f, 1.0f, 0.0f };
	static const GLfloat white[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
	static const GLfloat black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
	static const GLfloat global_ambient[4] = { 0.1f, 0.1f, 0.1f, 1.0f };
	static const GLfloat mat_diffuse[4] = { 0.2f, 0.8f, 0.4f, 1.0f };
	static const GLfloat mat_ambient[4] = { 0.5f, 0.5f, 0.5f, 1.0f };
	static const GLfloat mat_emission[4] = { 0.0f, 0.5f, 0.0f, 1.0f };
	Display *dpy;
	XVisualInfo *vi;
	GLXContext ctx;
	XSetWindowAttributes swa;
	Window win;
	const char *renderer, *arm;
	/* eyespace and sepspec2s are opt-in */
	unsigned arm_index, arm_first = 0, arm_end = 29;
	int one_arm = 0;
	int native;

	arm = getenv("GLWCLIGHT_ARM");
	if (arm && *arm) {
		unsigned k;

		for (k = 0; k < 29; k++)
			if (!strcmp(arm, names[k]))
				break;
		if (k == 29) {
			fprintf(stderr, "GLWCLIGHT_ARM must be facing, tilted, away, "
					"material, specular, emission, textured, "
					"twolights, positional, attenuated, "
					"rotated, culled, spot, localviewer, "
					"twosided, normalize, aniso, flatlit, "
					"anisopos, sepspec, anisolv, anisoposrot, "
					"eyespace, sepspec2s, twosided2, "
					"twosidedpos, twosidedpos2, twosidedcm or "
					"manylights\n");
			return 2;
		}
		arm_first = k;
		arm_end = k + 1;
		one_arm = 1;
	}

	dpy = XOpenDisplay(NULL);
	if (!dpy) {
		fprintf(stderr, "glwclight: cannot open DISPLAY (X must be up)\n");
		return 1;
	}
	W = (unsigned)DisplayWidth(dpy, DefaultScreen(dpy));
	H = (unsigned)DisplayHeight(dpy, DefaultScreen(dpy));
	vi = glXChooseVisual(dpy, DefaultScreen(dpy), attribs);
	if (!vi) {
		fprintf(stderr, "glwclight: no double-buffered RGBA visual\n");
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
	XStoreName(dpy, win, "glwclight");
	XMapWindow(dpy, win);
	XSync(dpy, False);
	if (!ctx || !glXMakeCurrent(dpy, win, ctx)) {
		fprintf(stderr, "glwclight: context/make-current failed\n");
		return 1;
	}
	renderer = (const char *)glGetString(GL_RENDERER);
	printf("GL_RENDERER: %s\nwindow     : %ux%u\n",
	       renderer ? renderer : "(null)", W, H);
	native = renderer && strstr(renderer, "native draw submission") != NULL;
	/* GLWCLIGHT_ANY_RENDERER=1: run on whatever renderer is installed --
	 * the softpipe bootstrap (WILDCAT_NATIVE=0) as GL's own reference.  The
	 * verdict then says nothing about the hardware. */
	if (!native && getenv("GLWCLIGHT_ANY_RENDERER") &&
	    *getenv("GLWCLIGHT_ANY_RENDERER") == '1') {
		printf("GLWCLIGHT_ANY_RENDERER: measuring %s, NOT the hardware\n",
		       renderer ? renderer : "(null)");
		native = 1;
	}
	check(native, "the native draw path is installed");
	if (!native) {
		printf("== FAIL: not measuring the hardware ==\n");
		return 1;
	}

	glViewport(0, 0, (GLsizei)W, (GLsizei)H);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrtho(-2.0, 2.0, -2.0, 2.0, 0.0, 20.0);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_TEXTURE_2D);
	glShadeModel(GL_SMOOTH);

	glEnable(GL_LIGHTING);
	glEnable(GL_LIGHT0);
	glLightfv(GL_LIGHT0, GL_POSITION, light_pos);
	/* Diagnostics: GLWCLIGHT_DARK=1 makes the light black (only the global
	 * ambient survives); GLWCLIGHT_NOCM=1 replaces GL_COLOR_MATERIAL with
	 * glMaterial of the same values in the tracked arms; GLWCLIGHT_GREY=1
	 * clears to 64/64/64 so "drawn black" and "not drawn" differ. */
	glLightfv(GL_LIGHT0, GL_DIFFUSE, getenv("GLWCLIGHT_DARK") ? black : white);
	glLightfv(GL_LIGHT0, GL_SPECULAR, getenv("GLWCLIGHT_DARK") ? black : white);
	glLightfv(GL_LIGHT0, GL_AMBIENT, black);
	glLightModelfv(GL_LIGHT_MODEL_AMBIENT, global_ambient);
	glLightModeli(GL_LIGHT_MODEL_LOCAL_VIEWER, 0);
	glLightModeli(GL_LIGHT_MODEL_TWO_SIDE, 0);

	for (arm_index = arm_first; arm_index < arm_end; arm_index++) {
		if (!one_arm && (arm_index == 22 || arm_index == 23))
			continue;	/* the opt-in arms */
		printf("\n-- %s arm --\n", names[arm_index]);
		glColorMaterial(GL_FRONT_AND_BACK, GL_AMBIENT_AND_DIFFUSE);
		glEnable(GL_COLOR_MATERIAL);
		glMaterialfv(GL_FRONT_AND_BACK, GL_SPECULAR, black);
		glMaterialfv(GL_FRONT_AND_BACK, GL_EMISSION, black);
		glMaterialf(GL_FRONT_AND_BACK, GL_SHININESS, 0.0f);

		switch (arm_index) {
		case 0:	/* facing */
			draw_quad(0.0f, 0.0f, 1.0f, 0.5f, 0.25f, 1.0f);
			expect_rgb(140, 70, 255, "N.L = 1, ambient 0.1");
			break;
		case 1:	/* tilted */
			draw_quad(0.6f, 0.0f, 0.8f, 0.5f, 0.25f, 1.0f);
			expect_rgb(115, 57, 230, "N.L = 0.8, ambient 0.1");
			break;
		case 2:	/* away */
			draw_quad(0.0f, 0.0f, -1.0f, 0.5f, 0.25f, 1.0f);
			expect_rgb(13, 6, 26, "N.L clamped to 0, ambient 0.1");
			break;
		case 3:	/* material */
			glDisable(GL_COLOR_MATERIAL);
			glMaterialfv(GL_FRONT_AND_BACK, GL_DIFFUSE, mat_diffuse);
			glMaterialfv(GL_FRONT_AND_BACK, GL_AMBIENT, mat_ambient);
			draw_quad(0.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f);
			expect_rgb(64, 217, 115, "glMaterial diffuse/ambient");
			break;
		case 4:	/* specular */
			glMaterialfv(GL_FRONT_AND_BACK, GL_SPECULAR, white);
			glMaterialf(GL_FRONT_AND_BACK, GL_SHININESS, 4.0f);
			draw_quad(0.0f, 0.0f, 1.0f, 0.5f, 0.25f, 1.0f);
			expect_rgb(255, 255, 255, "N.H = 1 specular saturates");
			break;
		case 5:	/* emission */
			glMaterialfv(GL_FRONT_AND_BACK, GL_EMISSION, mat_emission);
			draw_quad(0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f);
			expect_rgb(0, 128, 0, "emission alone");
			break;
		case 6: {	/* textured: the lit colour modulated by a solid texel */
			static const GLubyte texels[4 * 4] = {
				128, 255, 64, 255, 128, 255, 64, 255,
				128, 255, 64, 255, 128, 255, 64, 255
			};
			GLuint tex;

			glGenTextures(1, &tex);
			glBindTexture(GL_TEXTURE_2D, tex);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
			glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
			glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA,
				     GL_UNSIGNED_BYTE, texels);
			glEnable(GL_TEXTURE_2D);
			/* colour (1,1,1) lit = (1.1 clamped to 1) x texel (0.5, 1, 0.25)
			 * = (0.5, 1.0, 0.25) -> 128/255/64 (far from the grey clear) */
			draw_quad(0.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f);
			expect_rgb(128, 255, 64, "lit and textured (GL_MODULATE)");
			glDisable(GL_TEXTURE_2D);
			glDeleteTextures(1, &tex);
			break;
		}
		case 7: {	/* twolights: ABI 1.48 runs two to eight lights on the
				 * complex routine 0x20; gaterun.sh asserts the draw
				 * stays NATIVE and correct. */
			static const GLfloat red_half[4] = { 0.5f, 0.0f, 0.0f, 1.0f };
			static const GLfloat green_half[4] = { 0.0f, 0.5f, 0.0f, 1.0f };
			static const GLfloat blue_amb[4] = { 0.0f, 0.0f, 0.2f, 1.0f };
			static const GLfloat light1_pos[4] = { 0.6f, 0.0f, 0.8f, 0.0f };

			glLightfv(GL_LIGHT0, GL_DIFFUSE, red_half);
			glLightfv(GL_LIGHT0, GL_SPECULAR, black);
			glLightfv(GL_LIGHT1, GL_POSITION, light1_pos);
			glLightfv(GL_LIGHT1, GL_DIFFUSE, green_half);
			glLightfv(GL_LIGHT1, GL_SPECULAR, black);
			glLightfv(GL_LIGHT1, GL_AMBIENT, blue_amb);
			glEnable(GL_LIGHT1);
			/* colour (1,1,1): 0.1 global + 0.2 light-1 ambient (b) +
			 * 1.0*(0.5,0,0) + 0.8*(0,0.5,0) = (0.6, 0.5, 0.3) -> 153/128/77;
			 * a routine that added the per-light ambient words on top of
			 * the summed scene ambient would read 128 in blue. */
			draw_quad(0.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f);
			expect_rgb(153, 128, 77, "two lights, one with ambient");
			glDisable(GL_LIGHT1);
			glLightfv(GL_LIGHT0, GL_DIFFUSE, getenv("GLWCLIGHT_DARK") ? black : white);
			glLightfv(GL_LIGHT0, GL_SPECULAR, getenv("GLWCLIGHT_DARK") ? black : white);
			break;
		}
		case 12: {	/* spot: ABI 1.48 -- word 7 the exponent, word 11
				 * the cos cutoff, the direction words the negated
				 * spot direction, function 0x85.  Light at
				 * (0,0,1), spot dir (0,0,-1): every corner sees
				 * spot . dir = 2/sqrt(6) = 0.8165. */
			static const GLfloat pos_light[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
			static const GLfloat spot_dir[3] = { 0.0f, 0.0f, -1.0f };

			glLightfv(GL_LIGHT0, GL_POSITION, pos_light);
			glLightfv(GL_LIGHT0, GL_SPECULAR, black);
			glLightfv(GL_LIGHT0, GL_SPOT_DIRECTION, spot_dir);
			/* cutoff 45: cos 0.707 < 0.8165, inside, exponent 0 ->
			 * the plain positional value. */
			glLightf(GL_LIGHT0, GL_SPOT_CUTOFF, 45.0f);
			draw_quad(0.0f, 0.0f, 1.0f, 1.0f, 0.5f, 0.25f);
			expect_rgb(234, 117, 58, "spot, corners inside the cone");
			/* cutoff 30: cos 0.866 > 0.8165, outside -> only the
			 * global ambient 0.1c. */
			glLightf(GL_LIGHT0, GL_SPOT_CUTOFF, 30.0f);
			draw_quad(0.0f, 0.0f, 1.0f, 1.0f, 0.5f, 0.25f);
			expect_rgb(26, 13, 6, "spot, corners outside the cone");
			/* cutoff 45, exponent 2: 0.8165^2 = 0.6667 scales the
			 * light: c x (0.1 + 0.6667 x 0.8165) -> 164/82/41. */
			glLightf(GL_LIGHT0, GL_SPOT_CUTOFF, 45.0f);
			glLightf(GL_LIGHT0, GL_SPOT_EXPONENT, 2.0f);
			draw_quad(0.0f, 0.0f, 1.0f, 1.0f, 0.5f, 0.25f);
			expect_rgb(164, 82, 41, "spot, exponent 2");
			glLightf(GL_LIGHT0, GL_SPOT_EXPONENT, 0.0f);
			glLightf(GL_LIGHT0, GL_SPOT_CUTOFF, 180.0f);
			glLightfv(GL_LIGHT0, GL_POSITION, light_pos);
			glLightfv(GL_LIGHT0, GL_SPECULAR, getenv("GLWCLIGHT_DARK") ? black : white);
			break;
		}
		case 15: /* normalize: NATIVE.  The engine's own
			 * normalize is a table rsqrt (~14% off a non-unit
			 * normal) and stays OFF; the PACKER
			 * computes the unit normal in float instead, so the
			 * draw is both native and exact.  In the default run
			 * under the clean-statistics rule. */
			glEnable(GL_NORMALIZE);
			/* (3,0,4) -> (0.6,0,0.8): N.L = 0.8, 0.9c -> 115/57/230; the raw
			 * normal gives N.L = 4, 4.1c, saturated white 255/255/255. */
			draw_quad(3.0f, 0.0f, 4.0f, 0.5f, 0.25f, 1.0f);
			expect_rgb(115, 57, 230, "GL_NORMALIZE, long normal (3,0,4)");
			/* (0,0,0.5) -> (0,0,1): N.L = 1, 1.1c clamped -> 140/70/255; the
			 * raw normal gives N.L = 0.5, 0.6c -> 77/38/153. */
			draw_quad(0.0f, 0.0f, 0.5f, 0.5f, 0.25f, 1.0f);
			expect_rgb(140, 70, 255, "GL_NORMALIZE, short normal (0,0,0.5)");
			glDisable(GL_NORMALIZE);
			break;
		case 16: /* aniso: an ANISOTROPIC modelview.  scale
			  * (1,1,2) is not length-preserving, so GL switches to
			  * eye-space lighting and the normal goes through the
			  * inverse-transpose diag(1,1,0.5) -- which no rotation
			  * of the light can imitate, which is why this used to
			  * fall back.  The packer applies the inverse-transpose
			  * itself and the lights travel in eye space untouched.
			  * Object normal (0.6,0,0.8) -> eye (0.6,0,0.4):
			  * N.L = 0.4 (an object-space reading would give 0.8,
			  * i.e. 115/57/230), so 0.5c -> 64/32/128. */
			glMatrixMode(GL_MODELVIEW);
			glLoadIdentity();
			glScalef(1.0f, 1.0f, 2.0f);
			draw_quad(0.6f, 0.0f, 0.8f, 0.5f, 0.25f, 1.0f);
			expect_rgb(64, 32, 128, "anisotropic modelview, raw normal");
			/* + GL_NORMALIZE: (0.6,0,0.4)/|.| = (0.832,0,0.5547),
			 * N.L = 0.5547 -> 0.6547c -> 83/42/167. */
			glEnable(GL_NORMALIZE);
			draw_quad(0.6f, 0.0f, 0.8f, 0.5f, 0.25f, 1.0f);
			expect_rgb(83, 42, 167, "anisotropic modelview + GL_NORMALIZE");
			glDisable(GL_NORMALIZE);
			/* + GL_RESCALE_NORMAL: GL scales the transformed normal
			 * by 1/sqrt(inv[2]^2+inv[6]^2+inv[10]^2) = 2, so
			 * (0.6,0,0.4)*2 = (1.2,0,0.8), N.L = 0.8 -> 0.9c ->
			 * 115/57/230.  The packer folds that factor into the
			 * matrix it applies. */
			glEnable(GL_RESCALE_NORMAL);
			draw_quad(0.6f, 0.0f, 0.8f, 0.5f, 0.25f, 1.0f);
			expect_rgb(115, 57, 230,
				   "anisotropic modelview + GL_RESCALE_NORMAL");
			glDisable(GL_RESCALE_NORMAL);
			glLoadIdentity();
			break;
		case 17: /* flatlit: GL_FLAT with lighting.  The engine
			  * lights per vertex and interpolates; GL takes the
			  * provoking vertex's colour for the whole primitive.
			  * They agree exactly when the primitive's normal (and
			  * tracked colour) is uniform -- which is what faceted
			  * geometry has, and what the driver now checks per
			  * primitive instead of refusing every flat lit draw.
			  * One glNormal3f per quad, so the value is `facing`'s. */
			glShadeModel(GL_FLAT);
			draw_quad(0.0f, 0.0f, 1.0f, 0.5f, 0.25f, 1.0f);
			expect_rgb(140, 70, 255, "flat + lighting, uniform normal");
			draw_quad(0.6f, 0.0f, 0.8f, 0.5f, 0.25f, 1.0f);
			expect_rgb(115, 57, 230, "flat + lighting, tilted uniform normal");
			glShadeModel(GL_SMOOTH);
			break;
		case 11: {	/* culled: the culled lit routines -- simple 0x18,
				 * and complex 0x22 with register 122's per-face
				 * discard codes (ABI 1.48). */
			static const GLfloat pos_light[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
			int cg = getenv("GLWCLIGHT_GREY") ? 64 : 0;

			glEnable(GL_CULL_FACE);
			/* First the SIMPLE culled routine 0x18 (directional
			 * light): its culling was whitelisted in ABI 1.44 but
			 * never measured by an arm. */
			draw_quad(0.0f, 0.0f, 1.0f, 0.5f, 0.25f, 1.0f);
			expect_rgb(140, 70, 255, "culled simple: front-facing quad lit");
			glFrontFace(GL_CW);
			draw_quad(0.0f, 0.0f, 1.0f, 0.5f, 0.25f, 1.0f);
			expect_rgb(cg, cg, cg, "culled simple: back-facing quad culled");
			glFrontFace(GL_CCW);
			/* Then the COMPLEX culled routine 0x22. */
			glLightfv(GL_LIGHT0, GL_POSITION, pos_light);
			glLightfv(GL_LIGHT0, GL_SPECULAR, black);
			draw_quad(0.0f, 0.0f, 1.0f, 1.0f, 0.5f, 0.25f);
			expect_rgb(234, 117, 58, "culled complex: front-facing quad lit");
			glFrontFace(GL_CW);
			draw_quad(0.0f, 0.0f, 1.0f, 1.0f, 0.5f, 0.25f);
			expect_rgb(cg, cg, cg, "culled complex: back-facing quad culled");
			glFrontFace(GL_CCW);
			glDisable(GL_CULL_FACE);
			glLightfv(GL_LIGHT0, GL_POSITION, light_pos);
			glLightfv(GL_LIGHT0, GL_SPECULAR, getenv("GLWCLIGHT_DARK") ? black : white);
			break;
		}
		case 8: {	/* positional: ABI 1.48, the complex routine with
				 * light function 0x83 and the table's w word -1.0. */
			static const GLfloat pos_light[4] = { 0.0f, 0.0f, 1.0f, 1.0f };

			glLightfv(GL_LIGHT0, GL_POSITION, pos_light);
			glLightfv(GL_LIGHT0, GL_SPECULAR, black);
			/* Corners (+-1,+-1,-1), light at (0,0,1), identity
			 * modelview: L = (-+0.408, -+0.408, 0.816), so N.L =
			 * 0.816 at every corner, constant attenuation 1.
			 * colour (1, 0.5, 0.25) x (0.1 + 0.816) -> 234/117/58.
			 * A driver that silently read the light as directional
			 * would give 1.1c -> 255/140/70. */
			draw_quad(0.0f, 0.0f, 1.0f, 1.0f, 0.5f, 0.25f);
			expect_rgb(234, 117, 58, "one positional light");
			glLightfv(GL_LIGHT0, GL_POSITION, light_pos);
			glLightfv(GL_LIGHT0, GL_SPECULAR, getenv("GLWCLIGHT_DARK") ? black : white);
			break;
		}
		case 9: {	/* attenuated: ABI 1.48, quadratic attenuation on a
				 * positional light -- function 0x85, live table
				 * words 19..21. */
			static const GLfloat pos_light[4] = { 0.0f, 0.0f, 1.0f, 1.0f };

			glLightfv(GL_LIGHT0, GL_POSITION, pos_light);
			glLightfv(GL_LIGHT0, GL_SPECULAR, black);
			glLightf(GL_LIGHT0, GL_QUADRATIC_ATTENUATION, 0.5f);
			/* |VP| = sqrt(6) at every corner, att = 1/(1 + 0.5*6)
			 * = 0.25, N.L = 0.816: colour (1, 0.5, 0.25) x
			 * (0.1 + 0.25*0.816) -> 78/39/19.  Unattenuated the
			 * same light reads 234/117/58. */
			draw_quad(0.0f, 0.0f, 1.0f, 1.0f, 0.5f, 0.25f);
			expect_rgb(78, 39, 19, "quadratic attenuation");
			glLightf(GL_LIGHT0, GL_QUADRATIC_ATTENUATION, 0.0f);
			glLightfv(GL_LIGHT0, GL_POSITION, light_pos);
			glLightfv(GL_LIGHT0, GL_SPECULAR, getenv("GLWCLIGHT_DARK") ? black : white);
			break;
		}
		case 10: {	/* rotated: the isotropic object-space light
				 * transform (ABI 1.48).  The same light as
				 * the attenuated arm under a rotated+translated
				 * modelview: every corner still sees N.L = 0.816
				 * and att = 0.25 (both are rotation-invariant),
				 * so the value must be exactly the attenuated
				 * arm's; a driver that skipped the object-space
				 * transform reads an asymmetric, different
				 * centre. */
			static const GLfloat pos_light[4] = { 0.0f, 0.0f, 1.0f, 1.0f };

			glMatrixMode(GL_MODELVIEW);
			glLoadIdentity();
			glRotatef(33.0f, 0.0f, 0.0f, 1.0f);
			glTranslatef(0.37f, -0.21f, 0.13f);
			glLightfv(GL_LIGHT0, GL_POSITION, pos_light);
			glLightfv(GL_LIGHT0, GL_SPECULAR, black);
			glLightf(GL_LIGHT0, GL_QUADRATIC_ATTENUATION, 0.5f);
			draw_quad(0.0f, 0.0f, 1.0f, 1.0f, 0.5f, 0.25f);
			expect_rgb(78, 39, 19,
				   "positional+attenuated, rotated modelview");
			/* And under a UNIFORM SCALE with GL_NORMALIZE (the
			 * planet-sphere shape): the light stays at object
			 * (0,0,1), N.L stays 0.816, but GL attenuates by the
			 * EYE distance 2*sqrt(6): att = 1/(1 + 0.5*24) = 1/13.
			 * colour x (0.1 + 0.816/13) -> 42/21/10. */
			glEnable(GL_NORMALIZE);
			glScalef(2.0f, 2.0f, 2.0f);
			glLightfv(GL_LIGHT0, GL_POSITION, pos_light);
			draw_quad(0.0f, 0.0f, 1.0f, 1.0f, 0.5f, 0.25f);
			expect_rgb(42, 21, 10,
				   "positional+attenuated, scaled + GL_NORMALIZE");
			glDisable(GL_NORMALIZE);
			glLightf(GL_LIGHT0, GL_QUADRATIC_ATTENUATION, 0.0f);
			glLoadIdentity();
			glLightfv(GL_LIGHT0, GL_POSITION, light_pos);
			glLightfv(GL_LIGHT0, GL_SPECULAR, getenv("GLWCLIGHT_DARK") ? black : white);
			break;
		}
		case 13: {	/* localviewer: ABI 1.48, register 27 bit 2 + the
				 * 0x85 row (the viewer at the object-space
				 * origin).  Black colour, white specular
				 * shininess 4: infinite viewer reads (N.H)^4 =
				 * 1 -> white; the local viewer's per-corner
				 * half gives N.H = 0.8881, ^4 = 0.622 ->
				 * 159/159/159. */
			static const GLfloat wht[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
			static const GLfloat blk4[4] = { 0.0f, 0.0f, 0.0f, 1.0f };

			glMaterialfv(GL_FRONT_AND_BACK, GL_SPECULAR, wht);
			glMaterialf(GL_FRONT_AND_BACK, GL_SHININESS, 4.0f);
			draw_quad(0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f);
			expect_rgb(255, 255, 255, "infinite viewer: specular saturates");
			glLightModeli(GL_LIGHT_MODEL_LOCAL_VIEWER, GL_TRUE);
			draw_quad(0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f);
			expect_rgb(159, 159, 159, "local viewer: per-vertex half");
			glLightModeli(GL_LIGHT_MODEL_LOCAL_VIEWER, GL_FALSE);
			glMaterialfv(GL_FRONT_AND_BACK, GL_SPECULAR, blk4);
			glMaterialf(GL_FRONT_AND_BACK, GL_SHININESS, 0.0f);
			break;
		}
		case 14: {	/* twosided: ABI 1.48 -- GL_LIGHT_MODEL_TWO_SIDE
				 * on routine 0x22 (reg 27 bit 8, cull control
				 * 0x200, the BDU back pairs).  Front face takes
				 * the front diffuse, the back face the BACK
				 * diffuse with the negated normal. */
			static const GLfloat mf[4] = { 1.0f, 0.0f, 0.0f, 1.0f };
			static const GLfloat mb[4] = { 0.0f, 1.0f, 0.0f, 1.0f };
			static const GLfloat blk4[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
			static const GLfloat wht4[4] = { 1.0f, 1.0f, 1.0f, 1.0f };

			glDisable(GL_COLOR_MATERIAL);
			glLightModeli(GL_LIGHT_MODEL_TWO_SIDE, GL_TRUE);
			glLightfv(GL_LIGHT0, GL_SPECULAR, black);
			glMaterialfv(GL_FRONT, GL_DIFFUSE, mf);
			glMaterialfv(GL_BACK, GL_DIFFUSE, mb);
			glMaterialfv(GL_FRONT_AND_BACK, GL_AMBIENT, blk4);
			/* front: N.L = 1 on the front diffuse -> red 255. */
			draw_quad(0.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f);
			expect_rgb(255, 0, 0, "two-sided: front face, front diffuse");
			/* back (CW winding): GL negates the normal, N.L = 1 on
			 * the BACK diffuse -> green 255. */
			glFrontFace(GL_CW);
			draw_quad(0.0f, 0.0f, -1.0f, 1.0f, 1.0f, 1.0f);
			expect_rgb(0, 255, 0, "two-sided: back face, back diffuse");
			glFrontFace(GL_CCW);
			/* And WITH face culling: the same 0x22 must both cull
			 * the back face away and light the front per face. */
			{
				int cg = getenv("GLWCLIGHT_GREY") ? 64 : 0;

				glEnable(GL_CULL_FACE);
				draw_quad(0.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f);
				expect_rgb(255, 0, 0,
					   "two-sided + cull: front face lit");
				glFrontFace(GL_CW);
				draw_quad(0.0f, 0.0f, -1.0f, 1.0f, 1.0f, 1.0f);
				expect_rgb(cg, cg, cg,
					   "two-sided + cull: back face culled");
				glFrontFace(GL_CCW);
				glDisable(GL_CULL_FACE);
			}
			glLightModeli(GL_LIGHT_MODEL_TWO_SIDE, GL_FALSE);
			glMaterialfv(GL_FRONT_AND_BACK, GL_DIFFUSE, wht4);
			glMaterialfv(GL_FRONT_AND_BACK, GL_AMBIENT, blk4);
			glEnable(GL_COLOR_MATERIAL);
			glLightfv(GL_LIGHT0, GL_SPECULAR, getenv("GLWCLIGHT_DARK") ? black : white);
			break;
		}
		case 19: {	/* sepspec (ABI 1.52): GL_SEPARATE_SPECULAR_COLOR.
				 * GL_SEPARATE_SPECULAR_COLOR with a texture.
				 * GL adds the specular AFTER the texture, so a
				 * white highlight on a dark texel stays bright;
				 * folding it in before the modulate (what this
				 * driver's engine does today) darkens it.
				 *
				 * Texture (0.25,0.25,0.25), material specular
				 * white with shininess 4, light and viewer both
				 * along +z so N.H = 1: GL gives
				 * texel x (ambient 0.1 + diffuse 1) + specular 1
				 * = 0.25 x 1.1 clamped 1 -> 0.25, + 1 -> 1.0,
				 * i.e. WHITE 255/255/255.  Folded-in specular
				 * gives (1.1 + 1) clamped 1 x 0.25 = 64/64/64.
				 * Native since ABI 1.52: the four vendor words
				 * (wc3dspec rung D), recognized from st's
				 * MODULATE + COLOR[1] program. */
			static const GLubyte grey[4 * 4] = {
				64, 64, 64, 255, 64, 64, 64, 255,
				64, 64, 64, 255, 64, 64, 64, 255
			};
			GLuint tex;

			glGenTextures(1, &tex);
			glBindTexture(GL_TEXTURE_2D, tex);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
			glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
			glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA,
				     GL_UNSIGNED_BYTE, grey);
			glEnable(GL_TEXTURE_2D);
			glLightModeli(GL_LIGHT_MODEL_COLOR_CONTROL,
				      GL_SEPARATE_SPECULAR_COLOR);
			glMaterialfv(GL_FRONT_AND_BACK, GL_SPECULAR, white);
			glMaterialf(GL_FRONT_AND_BACK, GL_SHININESS, 4.0f);
			draw_quad(0.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f);
			expect_rgb(255, 255, 255,
				   "separate specular: the highlight survives the texture");
			glLightModeli(GL_LIGHT_MODEL_COLOR_CONTROL,
				      GL_SINGLE_COLOR);
			glMaterialfv(GL_FRONT_AND_BACK, GL_SPECULAR, black);
			glMaterialf(GL_FRONT_AND_BACK, GL_SHININESS, 0.0f);
			glDisable(GL_TEXTURE_2D);
			glDeleteTextures(1, &tex);
			break;
		}
		case 18: {	/* anisopos: a POSITIONAL, ATTENUATED light
				 * under the anisotropic modelview of `aniso`.
				 * The packer hands the engine the EYE-space
				 * vertex and the engine's transform becomes the
				 * projection, so light position, attenuation
				 * distance and normal share one frame -- no
				 * engine matrix register involved.
				 *
				 * Light at eye (0,0,98,1), set under identity so
				 * GL stores it in eye space; the quad is at
				 * object z = -1, scaled to eye z = -2, so the
				 * light vector at the centre is (0,0,100)/100 =
				 * (0,0,1) -- `aniso`'s direction -- and the
				 * distance is 100.  Linear attenuation 0.01 makes
				 * the factor 1/(1 + 1) = 0.5 on the light's
				 * terms only (the 0.1 global ambient is not
				 * attenuated).  So 0.1 + 0.5 x N.L on c:
				 *   raw          N.L 0.4    -> 0.3   -> 38/19/77
				 *   NORMALIZE    N.L 0.5547 -> 0.377 -> 48/24/96
				 *   RESCALE      N.L 0.8    -> 0.5   -> 64/32/128
				 * (the corners' light vectors tilt by 1/100,
				 * symmetric about the centre pixel, well inside
				 * TOL). */
			static const GLfloat far_pos[4] = { 0.0f, 0.0f, 98.0f, 1.0f };

			glMatrixMode(GL_MODELVIEW);
			glLoadIdentity();
			glLightfv(GL_LIGHT0, GL_POSITION, far_pos);
			glLightf(GL_LIGHT0, GL_LINEAR_ATTENUATION, 0.01f);
			glScalef(1.0f, 1.0f, 2.0f);
			draw_quad(0.6f, 0.0f, 0.8f, 0.5f, 0.25f, 1.0f);
			expect_rgb(38, 19, 77,
				   "positional + attenuated light, anisotropic modelview");
			glEnable(GL_NORMALIZE);
			draw_quad(0.6f, 0.0f, 0.8f, 0.5f, 0.25f, 1.0f);
			expect_rgb(48, 24, 96,
				   "positional + attenuated, anisotropic + GL_NORMALIZE");
			glDisable(GL_NORMALIZE);
			glEnable(GL_RESCALE_NORMAL);
			draw_quad(0.6f, 0.0f, 0.8f, 0.5f, 0.25f, 1.0f);
			expect_rgb(64, 32, 128,
				   "positional + attenuated, anisotropic + GL_RESCALE_NORMAL");
			glDisable(GL_RESCALE_NORMAL);
			glLoadIdentity();
			glLightf(GL_LIGHT0, GL_LINEAR_ATTENUATION, 0.0f);
			glLightfv(GL_LIGHT0, GL_POSITION, light_pos);
			break;
		}
		case 20: {	/* anisolv: GL_LIGHT_MODEL_LOCAL_VIEWER under
				 * the anisotropic modelview.  The engine puts the
				 * viewer at the origin of the space it is handed;
				 * the driver hands it EYE-space positions here, so
				 * that origin is the eye and the engine's own half
				 * vector is GL's.
				 *
				 * scale (1,1,2), GL_NORMALIZE, facing normal ->
				 * eye normal (0,0,1), N.L = 1.  The quad's eye
				 * corners are (+-1,+-1,-2): V = (-+1,-+1,2)/sqrt6,
				 * H = normalize(L+V), N.H = 1.816/1.906 = 0.953,
				 * shininess 32 -> 0.214, the same at all four
				 * corners so the centre interpolates to it.  On
				 * c = (0.5,0.25,1): 0.1c + c + 0.214 ->
				 * 195/125/255.  An infinite viewer would read
				 * 255/255/255 (N.H = 1); the object-space viewer
				 * the refused form would read 146/76/255 (N.H = 0.888,
				 * ^32 = 0.022). */
			glMatrixMode(GL_MODELVIEW);
			glLoadIdentity();
			glScalef(1.0f, 1.0f, 2.0f);
			glEnable(GL_NORMALIZE);
			glLightModeli(GL_LIGHT_MODEL_LOCAL_VIEWER, 1);
			glMaterialfv(GL_FRONT_AND_BACK, GL_SPECULAR, white);
			glMaterialf(GL_FRONT_AND_BACK, GL_SHININESS, 32.0f);
			draw_quad(0.0f, 0.0f, 1.0f, 0.5f, 0.25f, 1.0f);
			expect_rgb(195, 125, 255,
				   "local viewer under an anisotropic modelview");
			glMaterialfv(GL_FRONT_AND_BACK, GL_SPECULAR, black);
			glMaterialf(GL_FRONT_AND_BACK, GL_SHININESS, 0.0f);
			glLightModeli(GL_LIGHT_MODEL_LOCAL_VIEWER, 0);
			glDisable(GL_NORMALIZE);
			glLoadIdentity();
			break;
		}
		case 21: {	/* anisoposrot: see the header.  Eye corners
				 * (+-0.5, +-1, -2), light at eye (0,0,98): |VP| =
				 * sqrt(10001.25) = 100.006, L.z = 0.99994, linear
				 * attenuation 0.01 -> 0.49998.  The eye normal is
				 * R S^-1 (0,0,1) = (0,0,0.5):
				 *   raw        N.L 0.49997 -> 0.34998 c -> 45/22/89
				 *   NORMALIZE  N.L 0.99994 -> 0.59995 c -> 76/38/153
				 *   RESCALE    the inverse's third row is (0,0,0.5),
				 *              factor 2 -> as NORMALIZE */
			static const GLfloat far_pos[4] = { 0.0f, 0.0f, 98.0f, 1.0f };
			int pass;

			glMatrixMode(GL_MODELVIEW);
			glLoadIdentity();
			glLightfv(GL_LIGHT0, GL_POSITION, far_pos);
			glLightfv(GL_LIGHT0, GL_SPECULAR, black);
			glLightf(GL_LIGHT0, GL_LINEAR_ATTENUATION, 0.01f);
			glTranslatef(1.0f, 0.0f, 0.0f);
			glRotatef(90.0f, 0.0f, 0.0f, 1.0f);
			glScalef(1.0f, 1.0f, 2.0f);
			for (pass = 0; pass < 3; pass++) {
				if (pass == 1)
					glEnable(GL_NORMALIZE);
				if (pass == 2)
					glEnable(GL_RESCALE_NORMAL);
				glClearColor(getenv("GLWCLIGHT_GREY") ? 0.25f : 0.0f,
					     getenv("GLWCLIGHT_GREY") ? 0.25f : 0.0f,
					     getenv("GLWCLIGHT_GREY") ? 0.25f : 0.0f, 1.0f);
				glClear(GL_COLOR_BUFFER_BIT);
				glColor3f(0.5f, 0.25f, 1.0f);
				glBegin(GL_QUADS);
				glNormal3f(0.0f, 0.0f, 1.0f);
				glVertex3f(-1.0f, 0.5f, -1.0f);
				glVertex3f( 1.0f, 0.5f, -1.0f);
				glVertex3f( 1.0f, 1.5f, -1.0f);
				glVertex3f(-1.0f, 1.5f, -1.0f);
				glEnd();
				glFinish();
				if (pass == 0)
					expect_rgb(45, 22, 89, "positional + attenuated, "
						   "rotated, translated, anisotropic");
				else if (pass == 1)
					expect_rgb(76, 38, 153, "... + GL_NORMALIZE");
				else
					expect_rgb(76, 38, 153, "... + GL_RESCALE_NORMAL");
				glDisable(GL_NORMALIZE);
				glDisable(GL_RESCALE_NORMAL);
			}
			glLoadIdentity();
			glLightf(GL_LIGHT0, GL_LINEAR_ATTENUATION, 0.0f);
			glLightfv(GL_LIGHT0, GL_POSITION, light_pos);
			glLightfv(GL_LIGHT0, GL_SPECULAR, getenv("GLWCLIGHT_DARK") ? black : white);
			break;
		}
		case 22: {	/* eyespace: opt-in (WILDCAT_X_EYE) --
				 * routine 0x14 / function 0x82 with the REAL
				 * modelview and normal matrix.  MV =
				 * T(0,-0.5,0) R(30,x): the object normal
				 * (0,0,1) becomes (0,-0.5,0.866) in eye space,
				 * N.L = cos30 = 0.866 against the eye light:
				 * colour (0.5,0.25,1) x 0.966 -> 123/62/246. */
			glMatrixMode(GL_MODELVIEW);
			glLoadIdentity();
			glTranslatef(0.0f, -0.5f, 0.0f);
			glRotatef(30.0f, 1.0f, 0.0f, 0.0f);
			glLightfv(GL_LIGHT0, GL_SPECULAR, black);
			draw_quad(0.0f, 0.0f, 1.0f, 0.5f, 0.25f, 1.0f);
			expect_rgb(123, 62, 246,
				   "eye-space: rotated normal, eye light");
			glLoadIdentity();
			glLightfv(GL_LIGHT0, GL_SPECULAR, getenv("GLWCLIGHT_DARK") ? black : white);
			break;
		}
		case 23: {	/* sepspec2s: see the header.  The sepspec scene
				 * (grey 64/64/64 texel, white specular shininess
				 * 4, N.H = 1) plus two-sided lighting and a
				 * second light with no colour at all, so GL's
				 * answer is sepspec's 255/255/255. */
			static const GLubyte grey[4 * 4] = {
				64, 64, 64, 255, 64, 64, 64, 255,
				64, 64, 64, 255, 64, 64, 64, 255
			};
			static const GLfloat side_dir[4] = { 0.6f, 0.0f, 0.8f, 0.0f };
			GLuint tex;

			glGenTextures(1, &tex);
			glBindTexture(GL_TEXTURE_2D, tex);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
			glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
			glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA,
				     GL_UNSIGNED_BYTE, grey);
			glEnable(GL_TEXTURE_2D);
			glLightModeli(GL_LIGHT_MODEL_TWO_SIDE, GL_TRUE);
			glLightfv(GL_LIGHT1, GL_POSITION, side_dir);
			glLightfv(GL_LIGHT1, GL_AMBIENT, black);
			glLightfv(GL_LIGHT1, GL_DIFFUSE, black);
			glLightfv(GL_LIGHT1, GL_SPECULAR, black);
			glEnable(GL_LIGHT1);
			glLightModeli(GL_LIGHT_MODEL_COLOR_CONTROL,
				      GL_SEPARATE_SPECULAR_COLOR);
			glMaterialfv(GL_FRONT_AND_BACK, GL_SPECULAR, white);
			glMaterialf(GL_FRONT_AND_BACK, GL_SHININESS, 4.0f);
			draw_quad(0.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f);
			expect_rgb(255, 255, 255, "separate specular beside two-sided "
				   "lighting and two lights (off the engine)");
			glLightModeli(GL_LIGHT_MODEL_COLOR_CONTROL, GL_SINGLE_COLOR);
			glMaterialfv(GL_FRONT_AND_BACK, GL_SPECULAR, black);
			glMaterialf(GL_FRONT_AND_BACK, GL_SHININESS, 0.0f);
			glDisable(GL_LIGHT1);
			glLightModeli(GL_LIGHT_MODEL_TWO_SIDE, GL_FALSE);
			glDisable(GL_TEXTURE_2D);
			glDeleteTextures(1, &tex);
			break;
		}
		case 24:	/* twosided2 */
		case 25:	/* twosidedpos */
		case 26: {	/* twosidedpos2: see the header */
			static const GLfloat mf[4] = { 1.0f, 0.5f, 0.0f, 1.0f };
			static const GLfloat mb[4] = { 0.25f, 1.0f, 0.5f, 1.0f };
			static const GLfloat af[4] = { 0.2f, 0.0f, 0.0f, 1.0f };
			static const GLfloat ab[4] = { 0.0f, 0.0f, 0.2f, 1.0f };
			static const GLfloat l0d[4] = { 0.5f, 0.4f, 0.3f, 1.0f };
			static const GLfloat l0a[4] = { 0.1f, 0.1f, 0.1f, 1.0f };
			static const GLfloat l1d[4] = { 0.2f, 0.3f, 0.4f, 1.0f };
			static const GLfloat l1p[4] = { 1.0f, 0.0f, 1.0f, 0.0f };
			static const GLfloat ppos[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
			/* twosided2's specular: per-channel light colours,
			 * per-face materials and per-face shininess. */
			static const GLfloat l0s[4] = { 0.1f, 0.2f, 0.1f, 1.0f };
			static const GLfloat l1s[4] = { 0.2f, 0.1f, 0.3f, 1.0f };
			static const GLfloat sf[4] = { 0.4f, 0.2f, 0.3f, 1.0f };
			static const GLfloat sb[4] = { 0.1f, 0.3f, 0.6f, 1.0f };
			static const GLfloat blk4[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
			static const GLfloat wht4[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
			const int positional = arm_index != 24;
			const int light1 = arm_index != 25;
			/* Every corner (+-1,+-1,-1) sees the positional light at
			 * (0,0,1) along (-+1,-+1,2): N.L = 2/sqrt6 at distance
			 * sqrt6, linear attenuation 0.25 -- so the centre pixel is
			 * the corners' common value. */
			const float d = sqrtf(6.0f);
			const float pndl = 2.0f / d, patt = 1.0f / (1.0f + 0.25f * d);
			const float k1 = 0.70710678f;	/* N.L of (1,0,1) */
			/* N.H of (1,0,1) beside the infinite viewer (0,0,1):
			 * H = (0.707,0,1.707)/|.|; light 0's H is N itself. */
			const float nh1 = 1.70710678f / sqrtf(0.5f + 1.70710678f * 1.70710678f);
			const int spec = arm_index == 24;
			/* twosidedpos's spot: direction (0,0,-1), cutoff 45,
			 * exponent 2; each corner's light-to-vertex cosine is
			 * 2/sqrt6 (inside the cone), so the factor is 4/6. */
			static const GLfloat sdir[3] = { 0.0f, 0.0f, -1.0f };
			const int spotted = arm_index == 25;
			const float spotf = spotted ? pndl * pndl : 1.0f;
			float ef[3], eb[3];
			unsigned c;

			glDisable(GL_COLOR_MATERIAL);
			glLightModeli(GL_LIGHT_MODEL_TWO_SIDE, GL_TRUE);
			glMatrixMode(GL_MODELVIEW);
			glPushMatrix();
			glLoadIdentity();
			if (positional) {
				glLightfv(GL_LIGHT0, GL_POSITION, ppos);
				glLightf(GL_LIGHT0, GL_LINEAR_ATTENUATION, 0.25f);
				if (spotted) {
					glLightfv(GL_LIGHT0, GL_SPOT_DIRECTION, sdir);
					glLightf(GL_LIGHT0, GL_SPOT_CUTOFF, 45.0f);
					glLightf(GL_LIGHT0, GL_SPOT_EXPONENT, 2.0f);
				}
				glLightfv(GL_LIGHT0, GL_DIFFUSE, wht4);
				glLightfv(GL_LIGHT0, GL_AMBIENT, blk4);
			} else {
				glLightfv(GL_LIGHT0, GL_DIFFUSE, l0d);
				glLightfv(GL_LIGHT0, GL_AMBIENT, l0a);
			}
			glLightfv(GL_LIGHT0, GL_SPECULAR, spec ? l0s : black);
			if (light1) {
				glLightfv(GL_LIGHT1, GL_POSITION, l1p);
				glLightfv(GL_LIGHT1, GL_DIFFUSE, l1d);
				glLightfv(GL_LIGHT1, GL_SPECULAR, spec ? l1s : blk4);
				glLightfv(GL_LIGHT1, GL_AMBIENT, blk4);
				glEnable(GL_LIGHT1);
			}
			glPopMatrix();
			glMaterialfv(GL_FRONT, GL_DIFFUSE, mf);
			glMaterialfv(GL_BACK, GL_DIFFUSE, mb);
			glMaterialfv(GL_FRONT, GL_AMBIENT, positional ? blk4 : af);
			glMaterialfv(GL_BACK, GL_AMBIENT, positional ? blk4 : ab);
			if (spec) {
				glMaterialfv(GL_FRONT, GL_SPECULAR, sf);
				glMaterialfv(GL_BACK, GL_SPECULAR, sb);
				glMaterialf(GL_FRONT, GL_SHININESS, 4.0f);
				glMaterialf(GL_BACK, GL_SHININESS, 8.0f);
			}
			for (c = 0; c < 3; c++) {
				/* GL: emission + global ambient x Ma + sum over the
				 * lights of att x (La x Ma + N.L x Ld x Md). */
				const float dif = (positional ? pndl * patt * spotf : l0d[c]) +
						  (light1 ? k1 * l1d[c] : 0.0f);
				const float amb = positional ? 0.0f :
						  global_ambient[c] + l0a[c];
				float f = dif * mf[c] + amb * af[c];
				float b = dif * mb[c] + amb * ab[c];

				if (spec) {
					f += (l0s[c] + l1s[c] * powf(nh1, 4.0f)) * sf[c];
					b += (l0s[c] + l1s[c] * powf(nh1, 8.0f)) * sb[c];
				}

				ef[c] = 255.0f * (f > 1.0f ? 1.0f : f);
				eb[c] = 255.0f * (b > 1.0f ? 1.0f : b);
			}
			draw_quad(0.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f);
			expect_rgb((unsigned)(ef[0] + 0.5f), (unsigned)(ef[1] + 0.5f),
				   (unsigned)(ef[2] + 0.5f),
				   "two-sided: front face, front materials");
			glFrontFace(GL_CW);
			draw_quad(0.0f, 0.0f, -1.0f, 1.0f, 1.0f, 1.0f);
			expect_rgb((unsigned)(eb[0] + 0.5f), (unsigned)(eb[1] + 0.5f),
				   (unsigned)(eb[2] + 0.5f),
				   "two-sided: back face, back materials");
			glFrontFace(GL_CCW);

			glDisable(GL_LIGHT1);
			glMatrixMode(GL_MODELVIEW);
			glPushMatrix();
			glLoadIdentity();
			glLightfv(GL_LIGHT0, GL_POSITION, light_pos);
			glLightfv(GL_LIGHT0, GL_SPOT_DIRECTION, sdir);
			glPopMatrix();
			glLightf(GL_LIGHT0, GL_LINEAR_ATTENUATION, 0.0f);
			glLightf(GL_LIGHT0, GL_SPOT_CUTOFF, 180.0f);
			glLightf(GL_LIGHT0, GL_SPOT_EXPONENT, 0.0f);
			glLightfv(GL_LIGHT0, GL_DIFFUSE,
				  getenv("GLWCLIGHT_DARK") ? black : white);
			glLightfv(GL_LIGHT0, GL_SPECULAR,
				  getenv("GLWCLIGHT_DARK") ? black : white);
			glLightfv(GL_LIGHT0, GL_AMBIENT, black);
			glLightModeli(GL_LIGHT_MODEL_TWO_SIDE, GL_FALSE);
			glMaterialfv(GL_FRONT_AND_BACK, GL_DIFFUSE, wht4);
			glMaterialfv(GL_FRONT_AND_BACK, GL_AMBIENT, blk4);
			glEnable(GL_COLOR_MATERIAL);
			break;
		}
		case 27: {	/* twosidedcm: see the header */
			static const GLenum faces[3] = {
				GL_FRONT, GL_BACK, GL_FRONT_AND_BACK
			};
			static const GLenum modes[4] = {
				GL_AMBIENT_AND_DIFFUSE, GL_DIFFUSE, GL_AMBIENT,
				GL_SPECULAR
			};
			static const char *const face_name[3] = {
				"GL_FRONT", "GL_BACK", "GL_FRONT_AND_BACK"
			};
			static const char *const mode_name[4] = {
				"AMBIENT_AND_DIFFUSE", "DIFFUSE", "AMBIENT", "SPECULAR"
			};
			/* [face][term]: ambient, diffuse, specular, emission */
			static const GLfloat mat[2][4][4] = {
				{ { 0.2f, 0.0f, 0.0f, 1.0f }, { 1.0f, 0.5f, 0.0f, 1.0f },
				  { 0.4f, 0.2f, 0.3f, 1.0f }, { 0.05f, 0.1f, 0.0f, 1.0f } },
				{ { 0.0f, 0.0f, 0.2f, 1.0f }, { 0.25f, 1.0f, 0.5f, 1.0f },
				  { 0.1f, 0.3f, 0.6f, 1.0f }, { 0.0f, 0.05f, 0.1f, 1.0f } },
			};
			static const GLfloat shin[2] = { 4.0f, 8.0f };
			static const GLfloat vc[3] = { 0.6f, 0.3f, 0.9f };
			static const GLfloat l0d[4] = { 0.5f, 0.4f, 0.3f, 1.0f };
			static const GLfloat l0a[4] = { 0.1f, 0.1f, 0.1f, 1.0f };
			static const GLfloat l0s[4] = { 0.1f, 0.2f, 0.1f, 1.0f };
			static const GLfloat l1d[4] = { 0.2f, 0.3f, 0.4f, 1.0f };
			static const GLfloat l1s[4] = { 0.2f, 0.1f, 0.3f, 1.0f };
			static const GLfloat l1p[4] = { 1.0f, 0.0f, 1.0f, 0.0f };
			static const GLfloat blk4[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
			static const GLfloat wht4[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
			const float k1 = 0.70710678f;
			const float nh1 = 1.70710678f / sqrtf(0.5f + 1.70710678f * 1.70710678f);
			unsigned fi, mi, side, c;

			glLightModeli(GL_LIGHT_MODEL_TWO_SIDE, GL_TRUE);
			glMatrixMode(GL_MODELVIEW);
			glPushMatrix();
			glLoadIdentity();
			glLightfv(GL_LIGHT0, GL_DIFFUSE, l0d);
			glLightfv(GL_LIGHT0, GL_AMBIENT, l0a);
			glLightfv(GL_LIGHT0, GL_SPECULAR, l0s);
			glLightfv(GL_LIGHT1, GL_POSITION, l1p);
			glLightfv(GL_LIGHT1, GL_DIFFUSE, l1d);
			glLightfv(GL_LIGHT1, GL_SPECULAR, l1s);
			glLightfv(GL_LIGHT1, GL_AMBIENT, blk4);
			glEnable(GL_LIGHT1);
			glPopMatrix();
			for (fi = 0; fi < 3; fi++) {
				for (mi = 0; mi < 4; mi++) {
					float e[2][3];
					char what[120];

					/* Fresh materials every combination: a
					 * tracked one keeps the last colour after
					 * GL_COLOR_MATERIAL moves on. */
					glDisable(GL_COLOR_MATERIAL);
					for (side = 0; side < 2; side++) {
						const GLenum f = side ? GL_BACK : GL_FRONT;

						glMaterialfv(f, GL_AMBIENT, mat[side][0]);
						glMaterialfv(f, GL_DIFFUSE, mat[side][1]);
						glMaterialfv(f, GL_SPECULAR, mat[side][2]);
						glMaterialfv(f, GL_EMISSION, mat[side][3]);
						glMaterialf(f, GL_SHININESS, shin[side]);
					}
					glColorMaterial(faces[fi], modes[mi]);
					glEnable(GL_COLOR_MATERIAL);
					for (side = 0; side < 2; side++) {
						const int tr = faces[fi] == GL_FRONT_AND_BACK ||
							       (faces[fi] == GL_FRONT) == !side;
						const int ta = tr && (mi == 0 || mi == 2);
						const int td = tr && (mi == 0 || mi == 1);
						const int ts = tr && mi == 3;

						for (c = 0; c < 3; c++) {
							const float ma = ta ? vc[c] : mat[side][0][c];
							const float md = td ? vc[c] : mat[side][1][c];
							const float ms = ts ? vc[c] : mat[side][2][c];
							float v = mat[side][3][c] +
								  global_ambient[c] * ma +
								  l0a[c] * ma +
								  (l0d[c] + k1 * l1d[c]) * md +
								  (l0s[c] + powf(nh1, shin[side]) * l1s[c]) * ms;

							e[side][c] = 255.0f * (v > 1.0f ? 1.0f : v);
						}
					}
					draw_quad(0.0f, 0.0f, 1.0f, vc[0], vc[1], vc[2]);
					snprintf(what, sizeof(what), "%s %s: front face",
						 face_name[fi], mode_name[mi]);
					expect_rgb((unsigned)(e[0][0] + 0.5f),
						   (unsigned)(e[0][1] + 0.5f),
						   (unsigned)(e[0][2] + 0.5f), what);
					glFrontFace(GL_CW);
					draw_quad(0.0f, 0.0f, -1.0f, vc[0], vc[1], vc[2]);
					glFrontFace(GL_CCW);
					snprintf(what, sizeof(what), "%s %s: back face",
						 face_name[fi], mode_name[mi]);
					expect_rgb((unsigned)(e[1][0] + 0.5f),
						   (unsigned)(e[1][1] + 0.5f),
						   (unsigned)(e[1][2] + 0.5f), what);
				}
			}
			glDisable(GL_LIGHT1);
			glLightModeli(GL_LIGHT_MODEL_TWO_SIDE, GL_FALSE);
			glLightfv(GL_LIGHT0, GL_DIFFUSE,
				  getenv("GLWCLIGHT_DARK") ? black : white);
			glLightfv(GL_LIGHT0, GL_SPECULAR,
				  getenv("GLWCLIGHT_DARK") ? black : white);
			glLightfv(GL_LIGHT0, GL_AMBIENT, black);
			glDisable(GL_COLOR_MATERIAL);
			glMaterialfv(GL_FRONT_AND_BACK, GL_DIFFUSE, wht4);
			glMaterialfv(GL_FRONT_AND_BACK, GL_AMBIENT, blk4);
			glColorMaterial(GL_FRONT_AND_BACK, GL_AMBIENT_AND_DIFFUSE);
			glEnable(GL_COLOR_MATERIAL);
			break;
		}
		case 28: {	/* manylights: see the header */
			static const unsigned sums[3] = { 9, 16, 32 };
			static const unsigned slots[4] = { 8, 15, 23, 31 };
			static const GLfloat dir[4] = { 0.0f, 0.0f, 1.0f, 0.0f };
			static const GLfloat lit[4] = { 0.5f, 0.25f, 0.75f, 1.0f };
			static const GLfloat blk4[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
			const GLfloat d32[4] = { 1.0f / 32.0f, 1.0f / 32.0f,
						 1.0f / 32.0f, 1.0f };
			GLint max_lights = 0;
			unsigned i, l;
			char what[96];

			glGetIntegerv(GL_MAX_LIGHTS, &max_lights);
			if (max_lights < 32) {
				printf("  [SKIP] GL_MAX_LIGHTS is %d: the packaged Mesa "
				       "carries 32 (debian/patches/"
				       "xvr-max-lights-32.patch)\n", max_lights);
				break;
			}
			glLightModelfv(GL_LIGHT_MODEL_AMBIENT, blk4);
			glMatrixMode(GL_MODELVIEW);
			glPushMatrix();
			glLoadIdentity();
			for (l = 0; l < 32; l++) {
				glLightfv(GL_LIGHT0 + l, GL_POSITION, dir);
				glLightfv(GL_LIGHT0 + l, GL_AMBIENT, blk4);
				glLightfv(GL_LIGHT0 + l, GL_SPECULAR, blk4);
			}
			glPopMatrix();
			/* N lights of 1/32 grey each: N/32 grey. */
			for (i = 0; i < 3; i++) {
				const unsigned e = (sums[i] * 255u + 16u) / 32u;

				for (l = 0; l < 32; l++) {
					glLightfv(GL_LIGHT0 + l, GL_DIFFUSE, d32);
					if (l < sums[i])
						glEnable(GL_LIGHT0 + l);
					else
						glDisable(GL_LIGHT0 + l);
				}
				draw_quad(0.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f);
				snprintf(what, sizeof(what), "%u lights x 1/32",
					 sums[i]);
				expect_rgb(e, e, e, what);
			}
			/* All 32 enabled, only light k lit. */
			for (i = 0; i < 4; i++) {
				for (l = 0; l < 32; l++) {
					glLightfv(GL_LIGHT0 + l, GL_DIFFUSE,
						  l == slots[i] ? lit : blk4);
					glEnable(GL_LIGHT0 + l);
				}
				draw_quad(0.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f);
				snprintf(what, sizeof(what),
					 "light %u of 32 alone", slots[i]);
				expect_rgb(128, 64, 191, what);
			}
			for (l = 1; l < 32; l++)
				glDisable(GL_LIGHT0 + l);
			glEnable(GL_LIGHT0);
			glMatrixMode(GL_MODELVIEW);
			glPushMatrix();
			glLoadIdentity();
			glLightfv(GL_LIGHT0, GL_POSITION, light_pos);
			glPopMatrix();
			glLightfv(GL_LIGHT0, GL_DIFFUSE,
				  getenv("GLWCLIGHT_DARK") ? black : white);
			glLightfv(GL_LIGHT0, GL_SPECULAR,
				  getenv("GLWCLIGHT_DARK") ? black : white);
			glLightfv(GL_LIGHT0, GL_AMBIENT, black);
			glLightModelfv(GL_LIGHT_MODEL_AMBIENT, global_ambient);
			break;
		}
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
