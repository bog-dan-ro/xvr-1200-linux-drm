// SPDX-License-Identifier: MIT
/*
 * glwccube -- cube maps: do all six faces land on map bases, and does a
 * mipmapped cube refuse the hardware path?
 *
 * Cube maps (docs/11-textures.md section 11.7).  Two facts drive
 * the two arms:
 *
 *  - D2: the six-face address header used to be 0x62888888, whose bits 19/23
 *    sent faces 4 (+Z) and 5 (-Z) to the texture COLOUR KEY and
 *    CG_TXTSETUPCTRL instead of map bases.  Both vendors use consecutive
 *    slots 0..5 (RHEL3 0x620001f8, Solaris 0x622001ff); the driver now does
 *    too, and the `faces` arm reads one solid colour per face direction back
 *    from the glass.
 *  - cubes are single-level on this silicon: Solaris forces the cube's
 *    max-level field to 0 and allocates texel*W*H*6, one level per face.  A
 *    mipmapped min-filter on a cube therefore cannot run natively; the
 *    `mipmap` arm requires BOTH the GL-correct pixels and the cube-mipmap
 *    divert counter, so a driver that quietly samples level 0 natively fails
 *    the counter check even when its pixels happen to match.
 *  - a mirrored wrap on a cube is emulated nowhere -- the mirror is a
 *    reflected copy plus a coordinate scale, which a direction vector cannot
 *    take -- so the `mirror` arm must divert (cube-mirror counter) and still
 *    read every face; it used to be drawn untextured.
 *
 * Build and run on the blade (X must be UP):
 *   gcc -O2 -Wall -Wextra -std=c99 -o glwccube glwccube.c -lGL -lX11 -lm
 *   cd /root/mesa && meson devenv -C b-wildcat \
 *      env WILDCAT_NATIVE=1 DISPLAY=:1 /root/wildcat/probe/glwccube
 */
#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef GL_TEXTURE_CUBE_MAP
#define GL_TEXTURE_CUBE_MAP		0x8513
#define GL_TEXTURE_CUBE_MAP_POSITIVE_X	0x8515
#endif

#define TOL		8

static int failures;
static unsigned W, H;

static void check(int ok, const char *what)
{
	printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what);
	if (!ok)
		failures++;
}

static void expect_rgb(int x, int y, unsigned r, unsigned g, unsigned b,
		       const char *what)
{
	unsigned char px[4];
	char label[200];

	glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
	snprintf(label, sizeof(label),
		 "%s: (%d,%d) %u/%u/%u, GL says %u/%u/%u",
		 what, x, y, px[0], px[1], px[2], r, g, b);
	check(abs((int)px[0] - (int)r) <= TOL &&
	      abs((int)px[1] - (int)g) <= TOL &&
	      abs((int)px[2] - (int)b) <= TOL, label);
}

/* +X red, -X green, +Y blue, -Y yellow, +Z cyan, -Z magenta. */
static const unsigned char face_rgb[6][3] = {
	{ 255, 0, 0 }, { 0, 255, 0 }, { 0, 0, 255 },
	{ 255, 255, 0 }, { 0, 255, 255 }, { 255, 0, 255 },
};
static const float face_dir[6][3] = {
	{ 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 },
	{ 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 },
};
static const char *const face_name[6] = {
	"+X red", "-X green", "+Y blue", "-Y yellow", "+Z cyan", "-Z magenta",
};

static void upload_face(unsigned face, unsigned level, unsigned size)
{
	unsigned char texels[4 * 4 * 4];
	unsigned i;

	for (i = 0; i < size * size; i++) {
		texels[i * 4 + 0] = face_rgb[face][0];
		texels[i * 4 + 1] = face_rgb[face][1];
		texels[i * 4 + 2] = face_rgb[face][2];
		texels[i * 4 + 3] = 255;
	}
	glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + face, (GLint)level,
		     GL_RGBA, (GLsizei)size, (GLsizei)size, 0, GL_RGBA,
		     GL_UNSIGNED_BYTE, texels);
}

static void draw_face_quads(void)
{
	unsigned face;

	glClear(GL_COLOR_BUFFER_BIT);
	for (face = 0; face < 6; face++) {
		int x0 = 100 + (int)face * 40;

		glBegin(GL_QUADS);
		glTexCoord3fv(face_dir[face]);
		glVertex2i(x0, 100);
		glTexCoord3fv(face_dir[face]);
		glVertex2i(x0 + 32, 100);
		glTexCoord3fv(face_dir[face]);
		glVertex2i(x0 + 32, 132);
		glTexCoord3fv(face_dir[face]);
		glVertex2i(x0, 132);
		glEnd();
	}
	glFinish();
}

static void check_face_quads(const char *arm)
{
	unsigned face;
	char label[64];

	for (face = 0; face < 6; face++) {
		snprintf(label, sizeof(label), "%s face %s", arm,
			 face_name[face]);
		expect_rgb(100 + (int)face * 40 + 16, 116,
			   face_rgb[face][0], face_rgb[face][1],
			   face_rgb[face][2], label);
	}
}

int main(void)
{
	static int attribs[] = {
		GLX_RGBA, GLX_DOUBLEBUFFER, GLX_DEPTH_SIZE, 16,
		GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8, None
	};
	Display *dpy;
	XVisualInfo *vi;
	GLXContext ctx;
	XSetWindowAttributes swa;
	Window win;
	const char *renderer;
	GLuint tex;
	unsigned face, level;
	int native;

	dpy = XOpenDisplay(NULL);
	if (!dpy) {
		fprintf(stderr, "glwccube: cannot open DISPLAY (X must be up)\n");
		return 1;
	}
	W = (unsigned)DisplayWidth(dpy, DefaultScreen(dpy));
	H = (unsigned)DisplayHeight(dpy, DefaultScreen(dpy));
	vi = glXChooseVisual(dpy, DefaultScreen(dpy), attribs);
	if (!vi) {
		fprintf(stderr, "glwccube: no double-buffered RGBA visual\n");
		return 1;
	}
	ctx = glXCreateContext(dpy, vi, NULL, True);
	memset(&swa, 0, sizeof(swa));
	swa.colormap = XCreateColormap(dpy, RootWindow(dpy, vi->screen),
				       vi->visual, AllocNone);
	win = XCreateWindow(dpy, RootWindow(dpy, vi->screen), 0, 0, W, H, 0,
			    vi->depth, InputOutput, vi->visual, CWColormap,
			    &swa);
	XStoreName(dpy, win, "glwccube");
	XMapWindow(dpy, win);
	XSync(dpy, False);
	if (!ctx || !glXMakeCurrent(dpy, win, ctx)) {
		fprintf(stderr, "glwccube: context/make-current failed\n");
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
	glOrtho(0.0, (double)W, 0.0, (double)H, -1.0, 1.0);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glDisable(GL_DEPTH_TEST);
	glClearColor(0.0f, 0.0f, 0.0f, 1.0f);

	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_CUBE_MAP, tex);
	glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	for (face = 0; face < 6; face++)
		upload_face(face, 0, 4);
	glEnable(GL_TEXTURE_CUBE_MAP);

	printf("\n-- faces arm (level 0, native; the header witness) --\n");
	draw_face_quads();
	check_face_quads("level-0");

	printf("\n-- mipmap arm (must divert, cube-mipmap counter) --\n");
	for (face = 0; face < 6; face++)
		for (level = 1; level <= 2; level++)
			upload_face(face, level, 4u >> level);
	glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER,
			GL_LINEAR_MIPMAP_LINEAR);
	draw_face_quads();
	check_face_quads("mipmapped");

	printf("\n-- mirror arm (must divert, cube-mirror counter) --\n");
	glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_S,
			GL_MIRRORED_REPEAT);
	glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_T,
			GL_MIRRORED_REPEAT);
	draw_face_quads();
	check_face_quads("mirrored");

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
