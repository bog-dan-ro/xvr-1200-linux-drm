// SPDX-License-Identifier: MIT
/*
 * Offscreen colour target WITH a depth attachment -- the default path, with
 * WILDCAT_OFFSCREEN_DEPTH=0 retained as a fail-closed diagnostic override.
 *
 * The kernel's offscreen colour target is planned into the private reservation
 * and repointed per bind, while the depth buffer is device-global and placed by
 * the modeset (CG_DEPTHBUFBASE sits in the display register block and no code in
 * any of the four binaries ever writes it).  Whether depth addressing stays
 * consistent when the colour target moves and the depth buffer does not is the
 * question this probe exists to answer, and it is the question that holds every
 * Wayland game in softpipe: a game asks for a depth buffer, so its framebuffer
 * is refused and the whole frame diverts.
 *
 * The shape is deliberately Quake III's, because that is the case that matters:
 * CLEAR DEPTH ONLY, never colour, then draw depth-tested geometry over whatever
 * the colour buffer already held.  A driver that needs a full colour clear to
 * own the target natively never gets one from a client like that.
 *
 * Each iteration renders into an FBO whose colour is a texture and whose depth
 * is a renderbuffer, and verifies the ordering both ways round:
 *   - a far quad drawn AFTER a near quad must be rejected;
 *   - a near quad drawn AFTER a far quad must win.
 * Getting that right needs real per-fragment depth, so a broken or aliased
 * depth buffer shows up as a wrong pixel rather than as nothing at all.
 *
 * The loop repeats so the target is bound, left and re-bound many times: the
 * ownership transition is per bind, and a fault that needs a few hundred
 * transitions to appear is exactly what a single-shot probe misses.
 *
 * On the Blade: cc -O2 -Wall -Wextra -Werror -std=c99 -o glwcoffdepth \
 *     glwcoffdepth.c -lGL -lX11
 *
 *   usage: glwcoffdepth [iterations]   (default 200)
 */
#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FBO_W 256
#define FBO_H 256
#define WIN_W 320
#define WIN_H 240

#define GL_FRAMEBUFFER_EXT		0x8D40
#define GL_RENDERBUFFER_EXT		0x8D41
#define GL_COLOR_ATTACHMENT0_EXT	0x8CE0
#define GL_DEPTH_ATTACHMENT_EXT		0x8D00
#define GL_FRAMEBUFFER_COMPLETE_EXT	0x8CD5
#define GL_DEPTH_COMPONENT24		0x81A6
#ifndef GL_DEPTH24_STENCIL8_EXT
#define GL_DEPTH24_STENCIL8_EXT		0x88F0
#endif
#ifndef GL_STENCIL_ATTACHMENT_EXT
#define GL_STENCIL_ATTACHMENT_EXT	0x8D20
#endif

typedef void (*PFNglGenFramebuffers)(GLsizei, GLuint *);
typedef void (*PFNglBindFramebuffer)(GLenum, GLuint);
typedef void (*PFNglFramebufferTexture2D)(GLenum, GLenum, GLenum, GLuint, GLint);
typedef void (*PFNglGenRenderbuffers)(GLsizei, GLuint *);
typedef void (*PFNglBindRenderbuffer)(GLenum, GLuint);
typedef void (*PFNglRenderbufferStorage)(GLenum, GLenum, GLsizei, GLsizei);
typedef void (*PFNglFramebufferRenderbuffer)(GLenum, GLenum, GLenum, GLuint);
typedef GLenum (*PFNglCheckFramebufferStatus)(GLenum);

static PFNglGenFramebuffers p_glGenFramebuffers;
static PFNglBindFramebuffer p_glBindFramebuffer;
static PFNglFramebufferTexture2D p_glFramebufferTexture2D;
static PFNglGenRenderbuffers p_glGenRenderbuffers;
static PFNglBindRenderbuffer p_glBindRenderbuffer;
static PFNglRenderbufferStorage p_glRenderbufferStorage;
static PFNglFramebufferRenderbuffer p_glFramebufferRenderbuffer;
static PFNglCheckFramebufferStatus p_glCheckFramebufferStatus;

static int failures;

static void check(int ok, const char *what)
{
	printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what);
	if (!ok)
		failures++;
}

static void *resolve(const char *name)
{
	void *fn = (void *)glXGetProcAddressARB((const GLubyte *)name);

	if (!fn) {
		fprintf(stderr, "glwcoffdepth: no %s\n", name);
		exit(2);
	}
	return fn;
}

/* z is the window-space depth the quad is drawn at: -1 near, +1 far. */
static void quad(float z, float r, float g, float b)
{
	glColor3f(r, g, b);
	glBegin(GL_QUADS);
	glVertex3f(-1.0f, -1.0f, z);
	glVertex3f(1.0f, -1.0f, z);
	glVertex3f(1.0f, 1.0f, z);
	glVertex3f(-1.0f, 1.0f, z);
	glEnd();
}

static void pixel(int x, int y, unsigned char rgb[3])
{
	glReadPixels(x, y, 1, 1, GL_RGB, GL_UNSIGNED_BYTE, rgb);
}

static int near_enough(const unsigned char rgb[3], int r, int g, int b)
{
	return abs((int)rgb[0] - r) <= 12 && abs((int)rgb[1] - g) <= 12 &&
	       abs((int)rgb[2] - b) <= 12;
}

int main(int argc, char **argv)
{
	int iterations = argc > 1 ? atoi(argv[1]) : 200;
	int attribs[] = { GLX_RGBA, GLX_DOUBLEBUFFER, GLX_RED_SIZE, 8,
			  GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8,
			  GLX_DEPTH_SIZE, 24, None };
	Display *dpy;
	XVisualInfo *vi;
	XSetWindowAttributes swa;
	Window win;
	GLXContext ctx;
	GLuint fbo, colour, depth;
	unsigned char rgb[3];
	int near_won = 0, far_rejected = 0;
	int verbose = getenv("GLWCOFFDEPTH_VERBOSE") != NULL;
	int verify_zs = getenv("GLWCOFFDEPTH_VERIFY_ZS") != NULL;
	int want_stencil = getenv("GLWCOFFDEPTH_STENCIL") != NULL;
	int bad_depth = 0, bad_stencil = 0;
	/*
	 * Clear COLOUR as well as depth every iteration.  A full native colour
	 * clear is the one operation that makes the driver hardware-authoritative
	 * for an offscreen colour target, so this is the arm in which the draws
	 * really do run on the engine -- which is the only way to ask whether the
	 * HARDWARE depth test works when the colour target has moved and the
	 * device-global depth buffer has not.  The default (depth only) is the
	 * shape a game has.
	 */
	int clear_colour = getenv("GLWCOFFDEPTH_CLEAR_COLOUR") != NULL;
	GLbitfield clear_bits = GL_DEPTH_BUFFER_BIT |
		(clear_colour ? GL_COLOR_BUFFER_BIT : 0) |
		(want_stencil ? GL_STENCIL_BUFFER_BIT : 0);

	dpy = XOpenDisplay(NULL);
	if (!dpy) {
		fprintf(stderr, "glwcoffdepth: no display\n");
		return 2;
	}
	vi = glXChooseVisual(dpy, DefaultScreen(dpy), attribs);
	if (!vi) {
		fprintf(stderr, "glwcoffdepth: no depth visual\n");
		return 2;
	}
	memset(&swa, 0, sizeof(swa));
	swa.colormap = XCreateColormap(dpy, RootWindow(dpy, vi->screen),
				       vi->visual, AllocNone);
	win = XCreateWindow(dpy, RootWindow(dpy, vi->screen), 0, 0, WIN_W,
			    WIN_H, 0, vi->depth, InputOutput, vi->visual,
			    CWColormap, &swa);
	XMapWindow(dpy, win);
	ctx = glXCreateContext(dpy, vi, NULL, True);
	if (!ctx || !glXMakeCurrent(dpy, win, ctx)) {
		fprintf(stderr, "glwcoffdepth: no context\n");
		return 2;
	}
	printf("GL_RENDERER: %s\n", (const char *)glGetString(GL_RENDERER));

	p_glGenFramebuffers = resolve("glGenFramebuffersEXT");
	p_glBindFramebuffer = resolve("glBindFramebufferEXT");
	p_glFramebufferTexture2D = resolve("glFramebufferTexture2DEXT");
	p_glGenRenderbuffers = resolve("glGenRenderbuffersEXT");
	p_glBindRenderbuffer = resolve("glBindRenderbufferEXT");
	p_glRenderbufferStorage = resolve("glRenderbufferStorageEXT");
	p_glFramebufferRenderbuffer = resolve("glFramebufferRenderbufferEXT");
	p_glCheckFramebufferStatus = resolve("glCheckFramebufferStatusEXT");

	glGenTextures(1, &colour);
	glBindTexture(GL_TEXTURE_2D, colour);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, FBO_W, FBO_H, 0, GL_RGBA,
		     GL_UNSIGNED_BYTE, NULL);

	p_glGenRenderbuffers(1, &depth);
	p_glBindRenderbuffer(GL_RENDERBUFFER_EXT, depth);
	p_glRenderbufferStorage(GL_RENDERBUFFER_EXT,
				want_stencil ? GL_DEPTH24_STENCIL8_EXT : GL_DEPTH_COMPONENT24,
				FBO_W, FBO_H);

	p_glGenFramebuffers(1, &fbo);
	p_glBindFramebuffer(GL_FRAMEBUFFER_EXT, fbo);
	p_glFramebufferTexture2D(GL_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT,
				 GL_TEXTURE_2D, colour, 0);
	p_glFramebufferRenderbuffer(GL_FRAMEBUFFER_EXT, GL_DEPTH_ATTACHMENT_EXT,
				   GL_RENDERBUFFER_EXT, depth);
	if (want_stencil)
		p_glFramebufferRenderbuffer(GL_FRAMEBUFFER_EXT, GL_STENCIL_ATTACHMENT_EXT,
					   GL_RENDERBUFFER_EXT, depth);
	check(p_glCheckFramebufferStatus(GL_FRAMEBUFFER_EXT) ==
	      GL_FRAMEBUFFER_COMPLETE_EXT, "FBO with a depth renderbuffer is complete");

	glViewport(0, 0, FBO_W, FBO_H);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glEnable(GL_DEPTH_TEST);
	glDepthFunc(GL_LESS);
	if (want_stencil) {
		glEnable(GL_STENCIL_TEST);
		glStencilMask(0xff);
		glClearStencil(0x5a);
		glStencilFunc(GL_ALWAYS, 0x7e, 0xff);
		glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
	}

	/* One full colour clear, ONCE, so the first iteration starts from a
	 * known page.  Every iteration after this clears depth alone -- which
	 * is the case the driver has to survive. */
	glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

	for (int i = 0; i < iterations; i++) {
		/* Leave and re-enter the target every iteration, exactly as a
		 * client rotating window-system buffers does. */
		p_glBindFramebuffer(GL_FRAMEBUFFER_EXT, 0);
		glViewport(0, 0, WIN_W, WIN_H);
		quad(0.0f, 0.1f, 0.1f, 0.1f);
		glXSwapBuffers(dpy, win);

		p_glBindFramebuffer(GL_FRAMEBUFFER_EXT, fbo);
		glViewport(0, 0, FBO_W, FBO_H);
		glClear(clear_bits);

		/* far first, then near: the near quad must win. */
		quad(0.8f, 1.0f, 0.0f, 0.0f);
		quad(-0.8f, 0.0f, 1.0f, 0.0f);
		pixel(FBO_W / 2, FBO_H / 2, rgb);
		if (verbose)
			printf("    iter %d near-last: %u/%u/%u (want 0/255/0)\n",
			       i, rgb[0], rgb[1], rgb[2]);
		if (near_enough(rgb, 0, 255, 0))
			near_won++;

		/* and again the other way round: the far quad must be rejected. */
		glClear(clear_bits);
		if (verbose || verify_zs) {
			float z;

			glReadPixels(FBO_W / 2, FBO_H / 2, 1, 1,
				     GL_DEPTH_COMPONENT, GL_FLOAT, &z);
			if (verbose)
				printf("    iter %d depth after clear: %.4f (want 1.0000)\n", i, z);
			if (!(z >= 0.999f && z <= 1.001f))
				bad_depth++;
		}
		if (want_stencil && verify_zs) {
			unsigned char s = 0;

			glReadPixels(FBO_W / 2, FBO_H / 2, 1, 1, GL_STENCIL_INDEX,
				     GL_UNSIGNED_BYTE, &s);
			if (s != 0x5a)
				bad_stencil++;
		}
		quad(-0.8f, 0.0f, 0.0f, 1.0f);
		if (verbose || verify_zs) {
			float z;

			glReadPixels(FBO_W / 2, FBO_H / 2, 1, 1,
				     GL_DEPTH_COMPONENT, GL_FLOAT, &z);
			if (verbose)
				printf("    iter %d depth after near: %.4f (want 0.1000)\n", i, z);
			if (!(z >= 0.099f && z <= 0.101f))
				bad_depth++;
		}
		if (want_stencil && verify_zs) {
			unsigned char s = 0;

			glReadPixels(FBO_W / 2, FBO_H / 2, 1, 1, GL_STENCIL_INDEX,
				     GL_UNSIGNED_BYTE, &s);
			if (s != 0x7e)
				bad_stencil++;
		}
		quad(0.8f, 1.0f, 1.0f, 0.0f);
		pixel(FBO_W / 2, FBO_H / 2, rgb);
		if (verbose)
			printf("    iter %d far-last:  %u/%u/%u (want 0/0/255)\n",
			       i, rgb[0], rgb[1], rgb[2]);
		if (near_enough(rgb, 0, 0, 255))
			far_rejected++;
	}

	printf("  %d/%d iterations: the nearer quad won\n", near_won, iterations);
	printf("  %d/%d iterations: the farther quad was rejected\n",
	       far_rejected, iterations);
	check(near_won == iterations, "depth test keeps the nearer fragment");
	check(far_rejected == iterations, "depth test rejects the farther fragment");
	if (verify_zs) {
		printf("  bad depth samples: %d/%d\n", bad_depth, 2 * iterations);
		check(!bad_depth, "depth readback matches clear and draw");
		if (want_stencil) {
			printf("  bad stencil samples: %d/%d\n", bad_stencil, 2 * iterations);
			check(!bad_stencil, "stencil readback matches clear and draw");
		}
	}
	check(glGetError() == GL_NO_ERROR, "no GL error");

	p_glBindFramebuffer(GL_FRAMEBUFFER_EXT, 0);
	glXMakeCurrent(dpy, None, NULL);
	glXDestroyContext(dpy, ctx);
	XDestroyWindow(dpy, win);
	XCloseDisplay(dpy);
	printf("== %s: %d failure(s) ==\n", failures ? "FAIL" : "PASS", failures);
	return failures ? 1 : 0;
}
