// SPDX-License-Identifier: MIT
/*
 * glwcclip -- do user clip planes clip the right half of the world on the
 * geometry engine?
 *
 * The vendor selects a dedicated Tomcat routine (0x24) whenever a user clip
 * plane is enabled and hands the planes over in EYE space
 * (docs/09-geometry-engine.md section 9.7).  What that
 * routine dots the planes with is the open question the probe exists for: it
 * draws one full-screen quad at a known eye distance with ONE plane enabled and
 * reads pixels on both sides of the plane.  A plane is chosen so that the three
 * candidate spaces (object, eye, clip) disagree about which side survives:
 *
 *   - the modelview carries a translation along x, so an object-space plane
 *     "x = 0" and an eye-space plane "x = 0" cut the quad at different columns;
 *   - the projection is perspective, so a clip-space plane is different again.
 *
 * GL semantics: glClipPlane(GL_CLIP_PLANE0, eq) stores eq * inverse(modelview
 * at call time) as an eye-space plane; a vertex is kept iff dot(eye, plane) >= 0.
 * With modelview = translate(TX, 0, -D) and eq = {1, 0, 0, 0} at that moment,
 * the eye plane is x_eye - TX >= 0, i.e. the kept half starts at eye x = TX,
 * which projects to window column W/2 * (1 + TX/D)   (frustum -1..1 at the
 * near plane, distance D, near 1).  A routine that wrongly dotted those same
 * four numbers with OBJECT coordinates would cut at x_eye = 2*TX, column
 * W/2 * (1 + 2*TX/D); one dotting them with CLIP coordinates cuts somewhere
 * else again.  The probe reads: well left of every cut (must be the clear
 * colour), well right (must be the quad colour), the eye cut's two neighbours
 * at +/- 8 px, and the column half way to the object-space cut, which must be
 * drawn.
 *
 * Arms (GLWCCLIP_ARM=, the gate runs all):
 *   plain     one plane, untextured, no fog
 *   fogged    the same with GL_LINEAR fog on (the modelview is then also
 *             carried for fog, ABI 1.32; the plane and fog must agree)
 *   twoplane  two planes, x >= TX and y <= 0 -- only the lower-right quadrant
 *             of the cut survives
 *   texgen    (ABI 1.83) the plain arm with texgen: a 2x2 red/green/blue/
 *             white texture under GL_REPLACE, object-linear S,T planes that
 *             sample the white texel, then a normal map (n = (0.9, 0.3, 0.3):
 *             s 0.9, t 0.3, green) -- generation that did not happen would
 *             sample the red corner instead; drawn smooth, so its quads stay
 *             native quads beside the plane (ABI 1.88)
 *   after     (opt-in, not in the default run) the plain arm's clipped quad,
 *             then the plane disabled and a GL_LINES line and a GL_POINTS
 *             point drawn across the clipped-away half.  Points and lines go
 *             through the draw module, which has already clipped them, so the
 *             engine's user-clip state the quad left behind must not follow
 *             them there (the clip routine takes triangles only, so a stale
 *             one refuses the whole batch).  Opt-in because those two draws
 *             are draw-module draws by design, and the default run's gate
 *             forbids any.
 *
 * Refuses to report unless GL_RENDERER says the native path is installed, and
 * the gate additionally forbids the clip-plane divert counter, so a correct
 * picture from the CPU draw module cannot pass as hardware clipping.
 *
 * Build and run on the blade (X must be UP):
 *   gcc -O2 -Wall -Wextra -std=c99 -o glwcclip glwcclip.c -lGL -lX11 -lm
 *   cd /root/mesa && meson devenv -C b-wildcat \
 *      env WILDCAT_NATIVE=1 DISPLAY=:1 /root/wildcat/probe/glwcclip
 */
#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define Z_NEAR		1.0f
#define Z_FAR		200.0f
#define D		10.0f		/* eye distance of the quad */
#define TX		2.5f		/* modelview x translation */
#define FOG_START	5.0f
#define FOG_END		15.0f
#define TOL		8

static int failures;

static void check(int ok, const char *what)
{
	printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what);
	if (!ok)
		failures++;
}

static void read_px(unsigned x, unsigned y, unsigned char px[4])
{
	glReadPixels((GLint)x, (GLint)y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
}

static int near_rgb(const unsigned char px[4], unsigned r, unsigned g,
		    unsigned b)
{
	return abs((int)px[0] - (int)r) <= TOL &&
	       abs((int)px[1] - (int)g) <= TOL &&
	       abs((int)px[2] - (int)b) <= TOL;
}

int main(void)
{
	static int attribs[] = {
		GLX_RGBA, GLX_DOUBLEBUFFER, GLX_DEPTH_SIZE, 16,
		GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8, None
	};
	const GLfloat fog_color[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
	const GLdouble plane_x[4] = { 1.0, 0.0, 0.0, 0.0 };
	const GLdouble plane_y[4] = { 0.0, -1.0, 0.0, 0.0 };
	Display *dpy;
	XVisualInfo *vi;
	GLXContext ctx;
	XSetWindowAttributes swa;
	Window win;
	const char *renderer, *arm;
	unsigned W, H, arm_index, arm_first = 0, arm_end = 4, cut, i;
	GLuint tex = 0;
	int after = 0;
	int native;

	arm = getenv("GLWCCLIP_ARM");
	if (arm && *arm) {
		if (!strcmp(arm, "plain"))
			arm_end = 1;
		else if (!strcmp(arm, "fogged")) {
			arm_first = 1;
			arm_end = 2;
		} else if (!strcmp(arm, "twoplane")) {
			arm_first = 2;
			arm_end = 3;
		} else if (!strcmp(arm, "texgen"))
			arm_first = 3;
		else if (!strcmp(arm, "after")) {
			after = 1;
			arm_end = 1;
		} else {
			fprintf(stderr, "GLWCCLIP_ARM must be plain, fogged, "
					"twoplane, texgen or after\n");
			return 2;
		}
	}

	dpy = XOpenDisplay(NULL);
	if (!dpy) {
		fprintf(stderr, "glwcclip: cannot open DISPLAY (X must be up)\n");
		return 1;
	}
	W = (unsigned)DisplayWidth(dpy, DefaultScreen(dpy));
	H = (unsigned)DisplayHeight(dpy, DefaultScreen(dpy));
	vi = glXChooseVisual(dpy, DefaultScreen(dpy), attribs);
	if (!vi) {
		fprintf(stderr, "glwcclip: no double-buffered RGBA visual\n");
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
	XStoreName(dpy, win, "glwcclip");
	XMapWindow(dpy, win);
	XSync(dpy, False);
	if (!ctx || !glXMakeCurrent(dpy, win, ctx)) {
		fprintf(stderr, "glwcclip: context/make-current failed\n");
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

	/*
	 * The eye-space cut column.  Window x = W/2 * (1 + x_eye / (D * tan))
	 * with tan = 1 for glFrustum(-1, 1, ...) at near 1 -- but the aspect
	 * ratio is not 1, so use the true horizontal half-extent at distance D:
	 * the frustum is symmetric, x_ndc = x_eye / D, window x = W/2 (1 + x_ndc).
	 */
	cut = (unsigned)((float)W / 2.0f * (1.0f + TX / D) + 0.5f);
	printf("eye-space cut column %u (a wrong object-space cut would be %u)\n",
	       cut, (unsigned)((float)W / 2.0f * (1.0f + 2.0f * TX / D) + 0.5f));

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

	for (arm_index = arm_first; arm_index < arm_end; arm_index++) {
		const int fogged = arm_index == 1;
		const int twoplane = arm_index == 2;
		const int texgen = arm_index == 3;
		const float e = 1.2f * D / Z_NEAR;
		/* fog factor at distance D: (END - D)/(END - START) = 0.5 */
		const unsigned base = fogged ? 128u : 255u;
		unsigned char px[4];
		char label[160];

		printf("\n-- %s arm --\n",
		       texgen ? "one plane, object-linear texgen" :
		       twoplane ? "two planes (x >= TX, y <= 0)" :
		       fogged ? "one plane, fogged" : "one plane, plain");
		if (texgen) {
			static const GLubyte texels[16] = {
				255, 0, 0, 255,   0, 255, 0, 255,
				0, 0, 255, 255,   255, 255, 255, 255
			};
			static const GLfloat white_plane[4] = { 0, 0, 0, 0.75f };

			glGenTextures(1, &tex);
			glBindTexture(GL_TEXTURE_2D, tex);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
					GL_NEAREST);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER,
					GL_NEAREST);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S,
					GL_CLAMP_TO_EDGE);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T,
					GL_CLAMP_TO_EDGE);
			glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA,
				     GL_UNSIGNED_BYTE, texels);
			glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE,
				  GL_REPLACE);
			glEnable(GL_TEXTURE_2D);
			glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_OBJECT_LINEAR);
			glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_OBJECT_LINEAR);
			glTexGenfv(GL_S, GL_OBJECT_PLANE, white_plane);
			glTexGenfv(GL_T, GL_OBJECT_PLANE, white_plane);
			glEnable(GL_TEXTURE_GEN_S);
			glEnable(GL_TEXTURE_GEN_T);
			/* Smooth, so the clipped texgen quads stay native
			 * quads (ABI 1.88; the general packer's quads are
			 * smooth-only).  The colour is constant either way. */
			glShadeModel(GL_SMOOTH);
		}
		if (fogged)
			glEnable(GL_FOG);
		else
			glDisable(GL_FOG);

		glClearColor(0.0f, 0.0f, 1.0f, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
		glLoadIdentity();
		glTranslatef(TX, 0.0f, -D);
		/* Planes are transformed by the CURRENT modelview when set. */
		glClipPlane(GL_CLIP_PLANE0, plane_x);
		glEnable(GL_CLIP_PLANE0);
		if (twoplane) {
			glClipPlane(GL_CLIP_PLANE1, plane_y);
			glEnable(GL_CLIP_PLANE1);
		} else {
			glDisable(GL_CLIP_PLANE1);
		}
		glColor3f(1.0f, 1.0f, 1.0f);
		glBegin(GL_QUADS);
		glVertex3f(-e - TX, -e, 0.0f);
		glVertex3f( e - TX, -e, 0.0f);
		glVertex3f( e - TX,  e, 0.0f);
		glVertex3f(-e - TX,  e, 0.0f);
		glEnd();
		glFinish();

		/* Far left: clipped away, the clear shows. */
		read_px(W / 8, H / 2, px);
		snprintf(label, sizeof(label),
			 "x=%u (left of both cuts) is the clear colour: %u/%u/%u",
			 W / 8, px[0], px[1], px[2]);
		check(near_rgb(px, 0, 0, 255), label);
		/* Far right: drawn. */
		read_px(W - W / 8, twoplane ? H / 4 : H / 2, px);
		snprintf(label, sizeof(label),
			 "x=%u (right of both cuts) is the quad: %u/%u/%u want %u",
			 W - W / 8, px[0], px[1], px[2], base);
		check(near_rgb(px, base, base, base), label);
		/* The eye-space cut: 8 px either side. */
		read_px(cut - 8, twoplane ? H / 4 : H / 2, px);
		snprintf(label, sizeof(label),
			 "x=%u (8 px left of the EYE-space cut) is clipped: %u/%u/%u",
			 cut - 8, px[0], px[1], px[2]);
		check(near_rgb(px, 0, 0, 255), label);
		read_px(cut + 8, twoplane ? H / 4 : H / 2, px);
		snprintf(label, sizeof(label),
			 "x=%u (8 px right of the EYE-space cut) is drawn: %u/%u/%u",
			 cut + 8, px[0], px[1], px[2]);
		check(near_rgb(px, base, base, base), label);
		/* Half way to where a wrong object-space reading would cut: drawn. */
		{
			const unsigned mid = (unsigned)((float)W / 2.0f *
						 (1.0f + 1.5f * TX / D) + 0.5f);

			read_px(mid, twoplane ? H / 4 : H / 2, px);
			snprintf(label, sizeof(label),
				 "x=%u (between the eye cut and a wrong object cut) is "
				 "drawn: %u/%u/%u", mid, px[0], px[1], px[2]);
			check(near_rgb(px, base, base, base), label);
		}
		if (twoplane) {
			/* Upper half is clipped by plane 1 (y <= 0 kept). */
			read_px(W - W / 8, H - H / 4, px);
			snprintf(label, sizeof(label),
				 "upper right (y > 0) is clipped by plane 1: %u/%u/%u",
				 px[0], px[1], px[2]);
			check(near_rgb(px, 0, 0, 255), label);
		}
		if (texgen) {
			/* The normal map under the same plane: s 0.9, t 0.3. */
			glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_NORMAL_MAP);
			glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_NORMAL_MAP);
			glClear(GL_COLOR_BUFFER_BIT);
			glNormal3f(0.9f, 0.3f, 0.3f);
			glBegin(GL_QUADS);
			glVertex3f(-e - TX, -e, 0.0f);
			glVertex3f( e - TX, -e, 0.0f);
			glVertex3f( e - TX,  e, 0.0f);
			glVertex3f(-e - TX,  e, 0.0f);
			glEnd();
			glFinish();
			read_px(W / 8, H / 2, px);
			snprintf(label, sizeof(label),
				 "normal map, x=%u (clipped) is the clear colour: "
				 "%u/%u/%u", W / 8, px[0], px[1], px[2]);
			check(near_rgb(px, 0, 0, 255), label);
			read_px(W - W / 8, H / 2, px);
			snprintf(label, sizeof(label),
				 "normal map, x=%u (kept) samples s 0.9 t 0.3, "
				 "green: %u/%u/%u", W - W / 8, px[0], px[1], px[2]);
			check(near_rgb(px, 0, 255, 0), label);
			glDisable(GL_TEXTURE_GEN_S);
			glDisable(GL_TEXTURE_GEN_T);
			glDisable(GL_TEXTURE_2D);
			glDeleteTextures(1, &tex);
		}
		for (i = 0; i < 2; i++)
			glDisable(GL_CLIP_PLANE0 + i);
		if (after) {
			/*
			 * Window column c / row r at their pixel centres, as eye
			 * coordinates at distance D (x_ndc = x_eye / D).
			 */
			const float lx = (2.0f * ((float)(W / 8) + 0.5f) /
					  (float)W - 1.0f) * D;
			const float ly = (2.0f * ((float)(H * 5 / 8) + 0.5f) /
					  (float)H - 1.0f) * D;
			const float py = (2.0f * ((float)(H * 3 / 8) + 0.5f) /
					  (float)H - 1.0f) * D;

			glLoadIdentity();
			glTranslatef(0.0f, 0.0f, -D);
			glColor3f(1.0f, 1.0f, 0.0f);
			glBegin(GL_LINES);
			glVertex3f(-0.95f * D, ly, 0.0f);
			glVertex3f(0.95f * D, ly, 0.0f);
			glEnd();
			glPointSize(5.0f);
			glBegin(GL_POINTS);
			glVertex3f(lx, py, 0.0f);
			glEnd();
			glPointSize(1.0f);
			glFinish();
			read_px(W / 8, H * 5 / 8, px);
			snprintf(label, sizeof(label),
				 "unclipped GL_LINES after the clipped quad, x=%u "
				 "(in the clipped half) is drawn: %u/%u/%u", W / 8,
				 px[0], px[1], px[2]);
			check(near_rgb(px, 255, 255, 0), label);
			read_px(W / 8, H * 3 / 8, px);
			snprintf(label, sizeof(label),
				 "unclipped GL_POINTS after the clipped quad, x=%u is "
				 "drawn: %u/%u/%u", W / 8, px[0], px[1], px[2]);
			check(near_rgb(px, 255, 255, 0), label);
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
