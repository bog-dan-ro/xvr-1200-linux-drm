// SPDX-License-Identifier: MIT
/*
 * GLX 1.3 pbuffer gate for the ABI 1.36 kernel-owned offscreen target.
 *
 * Unlike an FBO, a GLX pbuffer is a window-system drawable.  Its allocation
 * passes through the DRI3 loader, so this test separately proves that Mesa
 * classifies it as offscreen, owns TARGET/OFFSCREEN for the context's DRM file,
 * renders through the geometry engine, and reads the pbuffer pixels back.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <xf86drm.h>

#include "../../wildcat_drm.h"

#define PBUFFER_W 256
#define PBUFFER_H 128

static int failures;

static void check(int condition, const char *what)
{
	printf("  [%s] %s\n", condition ? "PASS" : "FAIL", what);
	if (!condition)
		failures++;
}

static int near_rgb(const uint8_t pixel[4], int r, int g, int b)
{
	return abs((int)pixel[0] - r) <= 3 &&
	       abs((int)pixel[1] - g) <= 3 &&
	       abs((int)pixel[2] - b) <= 3;
}

static void check_target_owner(void)
{
	struct drm_wildcat_target target = {
		.size = sizeof(target),
		.op = DRM_WILDCAT_TARGET_DISPLAY,
	};
	int contender = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
	int ret = 0, saved_errno = 0;

	if (contender >= 0) {
		errno = 0;
		ret = drmIoctl(contender, DRM_IOCTL_WILDCAT_TARGET, &target);
		saved_errno = errno;
	}
	printf("contender TARGET/DISPLAY ret=%d errno=%d (%s)\n", ret,
	       saved_errno, saved_errno ? strerror(saved_errno) : "-");
	check(contender >= 0 && ret != 0 && saved_errno == EBUSY,
	      "the GLX pbuffer owns a kernel offscreen target");
	if (contender >= 0)
		close(contender);
}

static void draw_triangle(void)
{
	glBegin(GL_TRIANGLES);
	glColor3ub(0xd0, 0x50, 0xa0);
	glVertex2f(-0.8f, -0.8f);
	glVertex2f(0.8f, -0.8f);
	glVertex2f(0.0f, 0.8f);
	glEnd();
}

int main(void)
{
	static const int fb_attribs[] = {
		GLX_X_RENDERABLE, True,
		GLX_DRAWABLE_TYPE, GLX_PBUFFER_BIT,
		GLX_RENDER_TYPE, GLX_RGBA_BIT,
		GLX_RED_SIZE, 8,
		GLX_GREEN_SIZE, 8,
		GLX_BLUE_SIZE, 8,
		GLX_ALPHA_SIZE, 8,
		GLX_DOUBLEBUFFER, False,
		None,
	};
	static const int pb_attribs[] = {
		GLX_PBUFFER_WIDTH, PBUFFER_W,
		GLX_PBUFFER_HEIGHT, PBUFFER_H,
		GLX_PRESERVED_CONTENTS, True,
		None,
	};
	Display *display = XOpenDisplay(NULL);
	GLXFBConfig *configs;
	GLXContext context;
	GLXPbuffer pbuffer;
	uint8_t centre[4] = { 0 }, corner[4] = { 0 };
	unsigned width = 0, height = 0;
	GLenum error;
	int count = 0;

	if (!display) {
		fprintf(stderr, "XOpenDisplay failed for DISPLAY=%s\n",
			getenv("DISPLAY") ? getenv("DISPLAY") : "(unset)");
		return 1;
	}
	configs = glXChooseFBConfig(display, DefaultScreen(display),
				    fb_attribs, &count);
	if (!configs || count < 1) {
		fprintf(stderr, "no RGBA GLX pbuffer FBConfig\n");
		return 1;
	}
	context = glXCreateNewContext(display, configs[0], GLX_RGBA_TYPE,
				      NULL, True);
	if (!context) {
		fprintf(stderr, "glXCreateNewContext failed\n");
		return 1;
	}
	pbuffer = glXCreatePbuffer(display, configs[0], pb_attribs);
	XFree(configs);
	if (!pbuffer) {
		fprintf(stderr, "glXCreatePbuffer failed\n");
		return 1;
	}
	if (!glXMakeContextCurrent(display, pbuffer, pbuffer, context)) {
		fprintf(stderr, "glXMakeContextCurrent(pbuffer) failed\n");
		return 1;
	}
	glXQueryDrawable(display, pbuffer, GLX_WIDTH, &width);
	glXQueryDrawable(display, pbuffer, GLX_HEIGHT, &height);
	printf("renderer=%s version=%s pbuffer=%ux%u direct=%d\n",
	       glGetString(GL_RENDERER), glGetString(GL_VERSION), width, height,
	       glXIsDirect(display, context));
	check(width == PBUFFER_W && height == PBUFFER_H,
	      "GLX created the requested pbuffer extent");

	glViewport(0, 0, PBUFFER_W, PBUFFER_H);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glDisable(GL_TEXTURE_2D);
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_BLEND);
	glClearColor(16.0f / 255.0f, 48.0f / 255.0f,
		     80.0f / 255.0f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	draw_triangle();
	glFinish();
	check_target_owner();
	glReadPixels(PBUFFER_W / 2, PBUFFER_H / 2, 1, 1,
		     GL_RGBA, GL_UNSIGNED_BYTE, centre);
	glReadPixels(4, 4, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, corner);
	error = glGetError();
	printf("centre=%02x%02x%02x%02x corner=%02x%02x%02x%02x "
	       "gl_error=%#x\n", centre[0], centre[1], centre[2], centre[3],
	       corner[0], corner[1], corner[2], corner[3], error);
	check(error == GL_NO_ERROR, "pbuffer draw and readback have no GL error");
	check(near_rgb(centre, 0xd0, 0x50, 0xa0),
	      "pbuffer centre contains the native triangle");
	check(near_rgb(corner, 0x10, 0x30, 0x50),
	      "pbuffer corner contains the native clear");

	glXMakeContextCurrent(display, None, None, NULL);
	glXDestroyPbuffer(display, pbuffer);
	glXDestroyContext(display, context);
	XCloseDisplay(display);
	printf("== %s: %d failure(s) ==\n",
	       failures ? "FAIL" : "PASS", failures);
	return failures ? 1 : 0;
}
