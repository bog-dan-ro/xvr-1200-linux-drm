// SPDX-License-Identifier: MIT
/* Native-window 4x RGBA MSAA at the bounded 640x480 mode. */
#define _DEFAULT_SOURCE
#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <glob.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef GL_MULTISAMPLE
#define GL_MULTISAMPLE 0x809d
#define GL_SAMPLE_BUFFERS 0x80a8
#define GL_SAMPLES 0x80a9
#endif
#ifndef GLX_SAMPLE_BUFFERS
#define GLX_SAMPLE_BUFFERS 100000
#define GLX_SAMPLES 100001
#endif

#define WIDTH 640
#define HEIGHT 480
#ifndef GL_FRAMEBUFFER_EXT
#define GL_FRAMEBUFFER_EXT 0x8d40
#endif
#ifndef GL_COLOR_ATTACHMENT0_EXT
#define GL_COLOR_ATTACHMENT0_EXT 0x8ce0
#endif
#ifndef GL_FRAMEBUFFER_COMPLETE_EXT
#define GL_FRAMEBUFFER_COMPLETE_EXT 0x8cd5
#endif

typedef void (*gen_framebuffers_fn)(GLsizei, GLuint *);
typedef void (*bind_framebuffer_fn)(GLenum, GLuint);
typedef void (*framebuffer_texture_fn)(GLenum, GLenum, GLenum, GLuint, GLint);
typedef GLenum (*check_framebuffer_fn)(GLenum);
typedef void (*delete_framebuffers_fn)(GLsizei, const GLuint *);

static int failures;

static void check(int ok, const char *what)
{
	printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what);
	if (!ok)
		failures++;
}

static int state_has(const char *needle)
{
	glob_t paths = {0};
	char buf[8192];
	FILE *f;
	size_t n;
	int found = 0;

	if (glob("/sys/kernel/debug/dri/*/wildcat_state", 0, NULL,
		 &paths) || !paths.gl_pathc)
		goto done;
	f = fopen(paths.gl_pathv[0], "r");
	if (!f)
		goto done;
	n = fread(buf, 1, sizeof(buf) - 1, f);
	fclose(f);
	buf[n] = '\0';
	found = strstr(buf, needle) != NULL;
done:
	globfree(&paths);
	return found;
}

static unsigned count_partial(unsigned char *pixels)
{
	unsigned n = 0;

	for (unsigned y = 0; y < HEIGHT; y++)
		for (unsigned x = 0; x < WIDTH; x++) {
			unsigned r = pixels[4 * (y * WIDTH + x)];

			if (r > 8 && r < 247)
				n++;
		}
	return n;
}

static unsigned draw_triangle(unsigned char *pixels, int multisample)
{
	if (multisample)
		glEnable(GL_MULTISAMPLE);
	else
		glDisable(GL_MULTISAMPLE);
	glClearColor(0, 0, 0, 0.25f);
	glClear(GL_COLOR_BUFFER_BIT);
	glColor4f(1, 0, 0, 0.75f);
	glBegin(GL_TRIANGLES);
	glVertex2f(100.2f, 100.2f);
	glVertex2f(540.2f, 100.2f);
	glVertex2f(100.2f, 440.2f);
	glEnd();
	glFinish();
	glReadBuffer(GL_BACK);
	glReadPixels(0, 0, WIDTH, HEIGHT, GL_RGBA, GL_UNSIGNED_BYTE,
		     pixels);
	return count_partial(pixels);
}

/* Probe the GLX multisample window -> ordinary FBO -> same window lifetime.
 * The returned window must retain its previous samples outside a later draw. */
static void fbo_excursion(Display *dpy, Window win, unsigned char *pixels)
{
	gen_framebuffers_fn gen = (gen_framebuffers_fn)
		glXGetProcAddressARB((const GLubyte *)"glGenFramebuffersEXT");
	bind_framebuffer_fn bind = (bind_framebuffer_fn)
		glXGetProcAddressARB((const GLubyte *)"glBindFramebufferEXT");
	framebuffer_texture_fn attach = (framebuffer_texture_fn)
		glXGetProcAddressARB((const GLubyte *)"glFramebufferTexture2DEXT");
	check_framebuffer_fn status = (check_framebuffer_fn)
		glXGetProcAddressARB((const GLubyte *)"glCheckFramebufferStatusEXT");
	delete_framebuffers_fn del = (delete_framebuffers_fn)
		glXGetProcAddressARB((const GLubyte *)"glDeleteFramebuffersEXT");
	GLuint fbo = 0, texture = 0;
	unsigned char before[4], during[4], after[4], outside[4];
	unsigned char corner[64 * 64 * 4];
	unsigned partial_blue = 0, full_blue = 0, nonzero_blue = 0;

	check(gen && bind && attach && status && del,
	      "FBO extension entry points exist");
	if (!gen || !bind || !attach || !status || !del)
		return;
	glReadBuffer(GL_BACK);
	glReadPixels(200, 200, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, before);
	glGenTextures(1, &texture);
	glBindTexture(GL_TEXTURE_2D, texture);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 64, 64, 0,
		     GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	gen(1, &fbo);
	bind(GL_FRAMEBUFFER_EXT, fbo);
	attach(GL_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT,
	       GL_TEXTURE_2D, texture, 0);
	check(status(GL_FRAMEBUFFER_EXT) == GL_FRAMEBUFFER_COMPLETE_EXT,
	      "ordinary 64x64 FBO is complete under the MSAA context");
	glViewport(0, 0, 64, 64);
	glClearColor(0, 1, 0, 0.5f);
	glClear(GL_COLOR_BUFFER_BIT);
	glFinish();
	glReadPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, during);
	check(during[0] < 12 && during[1] > 240 && during[2] < 12,
	      "FBO has its own green colour");
	check(state_has("msaa_active       0"),
	      "MSAA store is released while the FBO is bound");
	bind(GL_FRAMEBUFFER_EXT, 0);
	glViewport(0, 0, WIDTH, HEIGHT);
	glReadBuffer(GL_BACK);
	glFinish();
	glReadPixels(200, 200, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, after);
	check(abs((int)after[0] - (int)before[0]) <= 2 &&
	      abs((int)after[3] - (int)before[3]) <= 2,
	      "window colour and alpha survive the FBO excursion");
	/* Draw into only a corner. Both the old samples and fractional coverage
	 * must survive the transition, whichever implementation owns the store. */
	glColor4f(0, 0, 1, 1);
	glBegin(GL_TRIANGLES);
	glVertex2f(8.2f, 8.2f);
	glVertex2f(40.2f, 8.2f);
	glVertex2f(8.2f, 40.2f);
	glEnd();
	glFinish();
	glReadPixels(0, 0, 64, 64, GL_RGBA, GL_UNSIGNED_BYTE, corner);
	for (unsigned i = 0; i < 64 * 64; i++) {
		unsigned blue = corner[4 * i + 2];

		if (blue > 8)
			nonzero_blue++;
		if (blue > 8 && blue < 247)
			partial_blue++;
		if (blue >= 247)
			full_blue++;
	}
	printf("returned_window_blue nonzero=%u partial=%u full=%u\n",
	       nonzero_blue, partial_blue, full_blue);
	check(partial_blue > 10,
	      "returned window retains fractional MSAA coverage");
	glReadPixels(200, 200, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, outside);
	printf("FBO excursion RGBA before=%u,%u,%u,%u after=%u,%u,%u,%u "
	       "outside=%u,%u,%u,%u\n",
	       before[0], before[1], before[2], before[3],
	       after[0], after[1], after[2], after[3],
	       outside[0], outside[1], outside[2], outside[3]);
	check(abs((int)outside[0] - (int)before[0]) <= 2 &&
	      abs((int)outside[3] - (int)before[3]) <= 2,
	      "old window samples survive a new draw after the FBO");
	check(glGetError() == GL_NO_ERROR, "FBO excursion has no GL error");
	del(1, &fbo);
	glDeleteTextures(1, &texture);
	glXSwapBuffers(dpy, win);
	check(draw_triangle(pixels, 1) > 100,
	      "next back buffer has fractional MSAA coverage");
	check(state_has("msaa_active       1"),
	      "native MSAA store is active at the frame boundary");
}

int main(void)
{
	static int attrs[] = {
		GLX_X_RENDERABLE, True, GLX_DRAWABLE_TYPE, GLX_WINDOW_BIT,
		GLX_RENDER_TYPE, GLX_RGBA_BIT, GLX_DOUBLEBUFFER, True,
		GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8,
		GLX_ALPHA_SIZE, 8, GLX_DEPTH_SIZE, 0, GLX_STENCIL_SIZE, 0,
		GLX_SAMPLE_BUFFERS, 1, GLX_SAMPLES, 4, None
	};
	Display *dpy = NULL;
	GLXFBConfig *configs = NULL;
	XVisualInfo *vi = NULL;
	GLXContext ctx = NULL;
	Colormap cmap = None;
	Window win = None;
	unsigned char *pixels = NULL;
	const char *renderer;
	unsigned plain, ms;
	int nconfigs = 0, sample_buffers = 0, samples = 0;
	int changed_mode = 0;

	if (system("xrandr -s 640x480") != 0) {
		fprintf(stderr, "could not set 640x480 mode\n");
		return 1;
	}
	changed_mode = 1;
	dpy = XOpenDisplay(NULL);
	if (!dpy || DisplayWidth(dpy, DefaultScreen(dpy)) != WIDTH ||
	    DisplayHeight(dpy, DefaultScreen(dpy)) != HEIGHT) {
		check(0, "640x480 scanout is active");
		goto done;
	}
	configs = glXChooseFBConfig(dpy, DefaultScreen(dpy), attrs,
				    &nconfigs);
	check(configs && nconfigs > 0, "an exact 4x RGBA GLX config exists");
	if (!configs || !nconfigs)
		goto done;
	vi = glXGetVisualFromFBConfig(dpy, configs[0]);
	if (!vi) {
		check(0, "4x RGBA visual exists");
		goto done;
	}
	cmap = XCreateColormap(dpy, RootWindow(dpy, vi->screen),
			       vi->visual, AllocNone);
	{
		XSetWindowAttributes wa = {.colormap = cmap};

		win = XCreateWindow(dpy, RootWindow(dpy, vi->screen), 0, 0,
				    WIDTH, HEIGHT, 0, vi->depth, InputOutput,
				    vi->visual, CWColormap, &wa);
	}
	XMapRaised(dpy, win);
	XSync(dpy, False);
	ctx = glXCreateNewContext(dpy, configs[0], GLX_RGBA_TYPE, NULL,
				  True);
	check(ctx && glXMakeCurrent(dpy, win, ctx),
	      "4x RGBA context is current on the native window");
	if (!ctx || glXGetCurrentContext() != ctx)
		goto done;
	renderer = (const char *)glGetString(GL_RENDERER);
	glGetIntegerv(GL_SAMPLE_BUFFERS, &sample_buffers);
	glGetIntegerv(GL_SAMPLES, &samples);
	printf("renderer=%s sample_buffers=%d samples=%d\n",
	       renderer ? renderer : "(null)", sample_buffers, samples);
	check(renderer && strstr(renderer, "native draw submission"),
	      "native draw path is installed");
	check(sample_buffers == 1 && samples == 4,
	      "GL reports one buffer with four samples");
	if (sample_buffers != 1 || samples != 4)
		goto done;
	pixels = malloc((size_t)WIDTH * HEIGHT * 4);
	check(pixels != NULL, "readback buffer allocated");
	if (!pixels)
		goto done;
	glViewport(0, 0, WIDTH, HEIGHT);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrtho(0, WIDTH, 0, HEIGHT, -1, 1);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_STENCIL_TEST);
	glDisable(GL_BLEND);
	glDisable(GL_DITHER);
	plain = draw_triangle(pixels, 0);
	ms = draw_triangle(pixels, 1);
	printf("plain_partial=%u msaa4_alpha_partial=%u\n", plain, ms);
	check(plain == 0 && ms > 100,
	      "4x RGBA resolve adds fractional edge coverage");
	check(glGetError() == GL_NO_ERROR, "draw and readback have no GL error");
	printf("alpha inside=%u outside=%u\n",
	       pixels[4 * (200 * WIDTH + 200) + 3],
	       pixels[4 * (400 * WIDTH + 600) + 3]);
	check(pixels[4 * (200 * WIDTH + 200) + 3] >= 170 &&
	      pixels[4 * (200 * WIDTH + 200) + 3] <= 210 &&
	      pixels[4 * (400 * WIDTH + 600) + 3] >= 45 &&
	      pixels[4 * (400 * WIDTH + 600) + 3] <= 85,
	      "resolved RGBA destination preserves drawn and cleared alpha");
	check(state_has("msaa_active       1") &&
	      state_has("msaa_msctrl       0x800021ef") &&
	      state_has("msaa_store        base_tile"),
	      "kernel owns the 4x RGBA store and selected the exact MSCTRL word");
	if (getenv("GLWCMSAA_FBO"))
		fbo_excursion(dpy, win, pixels);
done:
	free(pixels);
	if (dpy && ctx) {
		glXMakeCurrent(dpy, None, NULL);
		glXDestroyContext(dpy, ctx);
	}
	if (dpy && win)
		XDestroyWindow(dpy, win);
	if (dpy && cmap)
		XFreeColormap(dpy, cmap);
	if (vi)
		XFree(vi);
	if (configs)
		XFree(configs);
	if (dpy)
		XCloseDisplay(dpy);
	if (changed_mode) {
		for (int i = 0; i < 40 && !state_has("msaa_active       0"); i++)
			usleep(50000);
		check(state_has("msaa_active       0") &&
		      state_has("msaa_owner        none"),
		      "context release drops store ownership");
		check(system("xrandr -s 1024x768") == 0,
		      "1024x768 scanout is restored");
	}
	printf("== %s: %d failure(s) ==\n",
	       failures ? "FAIL" : "PASS", failures);
	return failures ? 1 : 0;
}
