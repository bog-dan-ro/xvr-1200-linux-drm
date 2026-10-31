// SPDX-License-Identifier: MIT
/*
 * glwcaccum -- native-window legacy accumulation-buffer gate.
 *
 * Native operations leave a deferred signed-16 journal in Mesa.  This probe
 * brackets kernel counters and returned pixels, including replay when a
 * negative operand forces software fallback.
 *
 * Run as root with X up:
 *   cd /root/mesa && meson devenv -C b-wildcat \
 *      env WILDCAT_NATIVE=1 DISPLAY=:1 /root/wildcat/probe/glwcaccum
 */
#define _DEFAULT_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <xf86drm.h>

#include "../../wildcat_drm.h"

_Static_assert(sizeof(struct drm_wildcat_accum) == 64,
	       "accumulation ioctl ABI size changed");

#ifndef GLX_SAMPLE_BUFFERS
#define GLX_SAMPLE_BUFFERS              100000
#define GLX_SAMPLES                     100001
#endif

struct accum_counts {
	unsigned clear;
	unsigned load;
	unsigned accum;
	unsigned ret;
	unsigned mult;
	unsigned add;
	unsigned failures;
};

static int failures;
static unsigned width, height;
static char state_path[256];

static void check(int condition, const char *what)
{
	printf("  [%s] %s\n", condition ? "PASS" : "FAIL", what);
	if (!condition)
		failures++;
}

static int fbconfig_attr(Display *dpy, GLXFBConfig config, int attr)
{
	int value = -1;

	if (glXGetFBConfigAttrib(dpy, config, attr, &value) != Success)
		return -1;
	return value;
}

static GLXFBConfig choose_accum_config(Display *dpy, int screen)
{
	GLXFBConfig *configs;
	GLXFBConfig selected = NULL;
	int count = 0;
	int i;

	configs = glXGetFBConfigs(dpy, screen, &count);
	for (i = 0; configs && i < count; i++) {
		if (fbconfig_attr(dpy, configs[i], GLX_X_RENDERABLE) != True ||
		    !(fbconfig_attr(dpy, configs[i], GLX_DRAWABLE_TYPE) &
		      GLX_WINDOW_BIT) ||
		    !(fbconfig_attr(dpy, configs[i], GLX_RENDER_TYPE) &
		      GLX_RGBA_BIT) ||
		    fbconfig_attr(dpy, configs[i], GLX_DOUBLEBUFFER) != True ||
		    fbconfig_attr(dpy, configs[i], GLX_RED_SIZE) != 8 ||
		    fbconfig_attr(dpy, configs[i], GLX_GREEN_SIZE) != 8 ||
		    fbconfig_attr(dpy, configs[i], GLX_BLUE_SIZE) != 8 ||
		    fbconfig_attr(dpy, configs[i], GLX_ALPHA_SIZE) != 0 ||
		    fbconfig_attr(dpy, configs[i], GLX_DEPTH_SIZE) != 0 ||
		    fbconfig_attr(dpy, configs[i], GLX_STENCIL_SIZE) != 0 ||
		    fbconfig_attr(dpy, configs[i], GLX_ACCUM_RED_SIZE) != 16 ||
		    fbconfig_attr(dpy, configs[i], GLX_ACCUM_GREEN_SIZE) != 16 ||
		    fbconfig_attr(dpy, configs[i], GLX_ACCUM_BLUE_SIZE) != 16 ||
		    fbconfig_attr(dpy, configs[i], GLX_ACCUM_ALPHA_SIZE) != 16 ||
		    fbconfig_attr(dpy, configs[i], GLX_SAMPLE_BUFFERS) != 0)
			continue;
		selected = configs[i];
		break;
	}
	if (configs)
		XFree(configs);
	return selected;
}

static int read_text_file(const char *path, char *text, size_t size)
{
	FILE *file;
	size_t used;

	file = fopen(path, "r");
	if (!file)
		return -1;
	used = fread(text, 1, size - 1, file);
	if (ferror(file)) {
		fclose(file);
		return -1;
	}
	text[used] = '\0';
	fclose(file);
	return 0;
}

static int read_accum_counts(struct accum_counts *counts)
{
	char text[16384];
	char *line;
	glob_t paths;
	size_t i;
	int ret;

	if (state_path[0]) {
		if (read_text_file(state_path, text, sizeof(text)) != 0)
			return -1;
		line = strstr(text, "accum_ops");
		if (!line)
			return -1;
		return sscanf(line,
			      "accum_ops clear %u, load %u, accum %u, return %u, "
			      "mult %u, add %u; failures %u",
			      &counts->clear, &counts->load, &counts->accum,
			      &counts->ret, &counts->mult, &counts->add,
			      &counts->failures) == 7 ? 0 : -1;
	}

	memset(&paths, 0, sizeof(paths));
	ret = glob("/sys/kernel/debug/dri/*/wildcat_state", 0, NULL, &paths);
	if (ret != 0)
		return -1;
	ret = -1;
	for (i = 0; i < paths.gl_pathc; i++) {
		if (read_text_file(paths.gl_pathv[i], text, sizeof(text)) != 0)
			continue;
		line = strstr(text, "accum_ops");
		if (!line)
			continue;
		if (sscanf(line,
			   "accum_ops clear %u, load %u, accum %u, return %u, "
			   "mult %u, add %u; failures %u",
			   &counts->clear, &counts->load, &counts->accum,
			   &counts->ret, &counts->mult, &counts->add,
			   &counts->failures) != 7)
			continue;
		snprintf(state_path, sizeof(state_path), "%s", paths.gl_pathv[i]);
		ret = 0;
		break;
	}
	globfree(&paths);
	return ret;
}

static int state_contains(const char *needle)
{
	char text[16384];

	return state_path[0] &&
	       read_text_file(state_path, text, sizeof(text)) == 0 &&
	       strstr(text, needle) != NULL;
}

static void check_contender_excluded(void)
{
	struct drm_wildcat_accum request = {
		.size = sizeof(request),
		.op = DRM_WILDCAT_ACCUM_CLEAR,
		.width = width,
		.height = height,
		.context_cookie = 0x0a10c0de,
	};
	int fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
	int ret = -1;
	int saved_errno = 0;

	if (fd >= 0) {
		errno = 0;
		ret = drmIoctl(fd, DRM_IOCTL_WILDCAT_ACCUM, &request);
		saved_errno = errno;
	}
	printf("contender ACCUM/CLEAR ret=%d errno=%d (%s)\n", ret,
	       saved_errno, saved_errno ? strerror(saved_errno) : "-");
	check(fd >= 0 && ret != 0 && saved_errno == EBUSY,
	      "a second DRM file cannot steal the persistent accumulation store");
	if (fd >= 0)
		close(fd);
}

static void clear_gl_errors(void)
{
	while (glGetError() != GL_NO_ERROR)
		;
}

static void check_gl_error(const char *stage)
{
	GLenum error = glGetError();
	char label[160];

	snprintf(label, sizeof(label), "%s leaves GL error %#x", stage, error);
	check(error == GL_NO_ERROR, label);
	while (glGetError() != GL_NO_ERROR)
		;
}

static unsigned color_byte(float value)
{
	if (value <= 0.0f)
		return 0;
	if (value >= 1.0f)
		return 255;
	return (unsigned)floorf(value * 255.0f + 0.5f);
}

static void check_pixel(unsigned x, unsigned y, float red, float green,
			float blue, unsigned tolerance, const char *what)
{
	GLubyte pixel[4] = {0, 0, 0, 0};
	unsigned expected[3] = {
		color_byte(red), color_byte(green), color_byte(blue),
	};
	unsigned delta[3];
	char label[224];
	GLenum error;

	glFinish();
	glReadPixels((GLint)x, (GLint)y, 1, 1, GL_RGBA,
		     GL_UNSIGNED_BYTE, pixel);
	error = glGetError();
	delta[0] = pixel[0] > expected[0] ? pixel[0] - expected[0] :
					       expected[0] - pixel[0];
	delta[1] = pixel[1] > expected[1] ? pixel[1] - expected[1] :
					       expected[1] - pixel[1];
	delta[2] = pixel[2] > expected[2] ? pixel[2] - expected[2] :
					       expected[2] - pixel[2];
	snprintf(label, sizeof(label),
		 "%s at %u,%u got %u,%u,%u want %u,%u,%u +/- %u",
		 what, x, y, pixel[0], pixel[1], pixel[2],
		 expected[0], expected[1], expected[2], tolerance);
	check(error == GL_NO_ERROR && delta[0] <= tolerance &&
	      delta[1] <= tolerance && delta[2] <= tolerance, label);
}

static void clear_color(float red, float green, float blue)
{
	glDisable(GL_SCISSOR_TEST);
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
	glClearColor(red, green, blue, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
}

static int counts_equal(const struct accum_counts *a,
			const struct accum_counts *b)
{
	return a->clear == b->clear && a->load == b->load &&
	       a->accum == b->accum && a->ret == b->ret &&
	       a->mult == b->mult && a->add == b->add &&
	       a->failures == b->failures;
}

int main(void)
{
	Display *dpy;
	GLXFBConfig config;
	XVisualInfo *visual;
	GLXContext context;
	XSetWindowAttributes attrs;
	Window window;
	const char *renderer;
	struct accum_counts before, no_op_before, no_op_after, after;
	GLint accum_bits[4] = {0, 0, 0, 0};
	unsigned sx, sy, sw, sh;
	unsigned expected_delta[6] = {9, 3, 1, 7, 1, 6};
	unsigned actual_delta[6];
	char label[192];
	int native;

	/* Preserve the last completed hardware stage if the target disappears. */
	setvbuf(stdout, NULL, _IONBF, 0);
	dpy = XOpenDisplay(NULL);
	if (!dpy) {
		fprintf(stderr, "glwcaccum: cannot open DISPLAY (X must be up)\n");
		return 1;
	}
	width = (unsigned)DisplayWidth(dpy, DefaultScreen(dpy));
	height = (unsigned)DisplayHeight(dpy, DefaultScreen(dpy));
	config = choose_accum_config(dpy, DefaultScreen(dpy));
	if (!config) {
		fprintf(stderr, "glwcaccum: no exact XRGB8, non-MSAA visual with "
				"16-bit RGBA accumulation\n");
		return 1;
	}
	visual = glXGetVisualFromFBConfig(dpy, config);
	if (!visual) {
		fprintf(stderr, "glwcaccum: glXGetVisualFromFBConfig failed\n");
		return 1;
	}
	context = glXCreateNewContext(dpy, config, GLX_RGBA_TYPE, NULL, True);
	if (!context) {
		fprintf(stderr, "glwcaccum: glXCreateNewContext failed\n");
		return 1;
	}
	memset(&attrs, 0, sizeof(attrs));
	attrs.colormap = XCreateColormap(dpy, RootWindow(dpy, visual->screen),
				       visual->visual, AllocNone);
	attrs.event_mask = ExposureMask | StructureNotifyMask;
	attrs.override_redirect = True;
	window = XCreateWindow(dpy, RootWindow(dpy, visual->screen), 0, 0,
			       width, height, 0, visual->depth, InputOutput,
			       visual->visual,
			       CWColormap | CWEventMask | CWOverrideRedirect,
			       &attrs);
	XStoreName(dpy, window, "glwcaccum");
	XMapRaised(dpy, window);
	XSync(dpy, False);
	if (!glXMakeContextCurrent(dpy, window, window, context)) {
		fprintf(stderr, "glwcaccum: glXMakeContextCurrent failed\n");
		return 1;
	}

	renderer = (const char *)glGetString(GL_RENDERER);
	glGetIntegerv(GL_ACCUM_RED_BITS, &accum_bits[0]);
	glGetIntegerv(GL_ACCUM_GREEN_BITS, &accum_bits[1]);
	glGetIntegerv(GL_ACCUM_BLUE_BITS, &accum_bits[2]);
	glGetIntegerv(GL_ACCUM_ALPHA_BITS, &accum_bits[3]);
	printf("GL_RENDERER    : %s\n", renderer ? renderer : "(null)");
	printf("window         : %ux%u\n", width, height);
	printf("GL_ACCUM_BITS  : %d/%d/%d/%d\n", accum_bits[0], accum_bits[1],
	       accum_bits[2], accum_bits[3]);
	native = renderer && strstr(renderer, "native draw submission") != NULL;
	check(native, "the native draw path is installed");
	check(accum_bits[0] == 16 && accum_bits[1] == 16 &&
	      accum_bits[2] == 16 && accum_bits[3] == 16,
	      "the selected visual has exact signed-16 RGBA accumulation");
	check(read_accum_counts(&before) == 0,
	      "the kernel accumulation counters are readable");
	if (!native || failures || !state_path[0]) {
		printf("== FAIL: not measuring the native accumulation ABI ==\n");
		return 1;
	}
	printf("wildcat_state : %s\n", state_path);

	glViewport(0, 0, (GLsizei)width, (GLsizei)height);
	glDrawBuffer(GL_BACK);
	glReadBuffer(GL_BACK);
	glDisable(GL_DITHER);
	glDisable(GL_BLEND);
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_STENCIL_TEST);
	clear_gl_errors();

	printf("\n-- A. signed CLEAR and RETURN --\n");
	glClearAccum(0.125f, -0.25f, 0.5f, 0.75f);
	glClear(GL_ACCUM_BUFFER_BIT);
	clear_color(0.85f, 0.70f, 0.65f);
	glAccum(GL_RETURN, 1.0f);
	check_gl_error("CLEAR/RETURN");
	check_pixel(width / 2, height / 2, 0.125f, 0.0f, 0.5f, 4,
		    "signed accumulation clear returns clamped RGB");
	check_contender_excluded();

	printf("\n-- B. LOAD and RETURN --\n");
	clear_color(0.2f, 0.4f, 0.6f);
	glAccum(GL_LOAD, 1.0f);
	clear_color(0.0f, 0.0f, 0.0f);
	glAccum(GL_RETURN, 1.0f);
	check_gl_error("LOAD/RETURN");
	check_pixel(width / 2, height / 2, 0.2f, 0.4f, 0.6f, 4,
		    "LOAD preserves native colour independently of destination");

	printf("\n-- C. LOAD + ACCUM + MULT + ADD + RETURN --\n");
	clear_color(0.4f, 0.2f, 0.6f);
	printf("  stage C LOAD begin\n");
	glAccum(GL_LOAD, 0.5f);
	printf("  stage C ACCUM begin\n");
	glAccum(GL_ACCUM, 0.25f);
	printf("  stage C MULT begin\n");
	glAccum(GL_MULT, 0.5f);
	printf("  stage C ADD begin\n");
	glAccum(GL_ADD, 0.1f);
	clear_color(0.0f, 0.0f, 0.0f);
	printf("  stage C RETURN begin\n");
	glAccum(GL_RETURN, 1.0f);
	check_gl_error("arithmetic chain");
	check_pixel(width / 2, height / 2,
		    0.4f * 0.75f * 0.5f + 0.1f,
		    0.2f * 0.75f * 0.5f + 0.1f,
		    0.6f * 0.75f * 0.5f + 0.1f, 5,
		    "the five-operation arithmetic chain matches GL semantics");

	printf("\n-- D. GL-defined no-ops stay out of the kernel --\n");
	glFinish();
	check(read_accum_counts(&no_op_before) == 0,
	      "read counters before no-op calls");
	glAccum(GL_ADD, 0.0f);
	glAccum(GL_MULT, 1.0f);
	glAccum(GL_ACCUM, 0.0f);
	glFinish();
	check_gl_error("no-op calls");
	check(read_accum_counts(&no_op_after) == 0,
	      "read counters after no-op calls");
	check(counts_equal(&no_op_before, &no_op_after),
	      "ADD 0, MULT 1 and ACCUM 0 emit no native operation");

	printf("\n-- E. bottom-origin scissor placement --\n");
	glDisable(GL_SCISSOR_TEST);
	glClearAccum(0.1f, 0.1f, 0.1f, 1.0f);
	glClear(GL_ACCUM_BUFFER_BIT);
	clear_color(0.6f, 0.6f, 0.6f);
	sx = width / 8;
	sy = height / 8;
	sw = width / 4;
	sh = height / 4;
	glEnable(GL_SCISSOR_TEST);
	glScissor((GLint)sx, (GLint)sy, (GLsizei)sw, (GLsizei)sh);
	glAccum(GL_ADD, 0.2f);
	glAccum(GL_RETURN, 1.0f);
	glDisable(GL_SCISSOR_TEST);
	check_gl_error("scissored ADD/RETURN");
	check_pixel(sx + sw / 2, sy + sh / 2, 0.3f, 0.3f, 0.3f, 5,
		    "lower-left scissor interior is updated");
	check_pixel(sx + sw / 2, height - 1 - (sy + sh / 2),
		    0.6f, 0.6f, 0.6f, 4,
		    "the vertically mirrored rectangle is untouched");
	check_pixel(width * 7 / 8, height / 2, 0.6f, 0.6f, 0.6f, 4,
		    "pixels outside the scissor remain destination colour");

	printf("\n-- F. RETURN colour write mask --\n");
	glClearAccum(0.2f, 0.3f, 0.4f, 0.5f);
	glClear(GL_ACCUM_BUFFER_BIT);
	clear_color(0.8f, 0.7f, 0.6f);
	glColorMask(GL_TRUE, GL_FALSE, GL_TRUE, GL_FALSE);
	glAccum(GL_RETURN, 1.0f);
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
	check_gl_error("masked RETURN");
	check_pixel(width / 2, height / 2, 0.2f, 0.7f, 0.4f, 4,
		    "RETURN writes red/blue and preserves masked green");

	/*
	 * G. A window that is NOT the whole target.
	 *
	 * Every section above runs in a full-screen window, where the
	 * framebuffer's placement in the target is zero and the engine's
	 * accumulation copy -- which is mirrored inside the drawable -- maps
	 * the rectangle onto itself.  BOTH halves of the coordinate mapping
	 * are therefore invisible above, and a driver that got either wrong
	 * still passed every check.  `spec/!opengl 1.1/clear-accum` caught it
	 * in a 400x200 window on ; this section is that witness,
	 * kept where the gate can see it.
	 */
	printf("\n-- G. a sub-window: placement and mirror --\n");
	{
		const unsigned sub_w = 400, sub_h = 200;
		unsigned gx = 40, gy = 30, gw = 120, gh = 60;
		Window sub;

		sub = XCreateWindow(dpy, RootWindow(dpy, visual->screen), 0, 0,
				    sub_w, sub_h, 0, visual->depth, InputOutput,
				    visual->visual,
				    CWColormap | CWEventMask |
				    CWOverrideRedirect, &attrs);
		XStoreName(dpy, sub, "glwcaccum sub-window");
		XMapRaised(dpy, sub);
		XSync(dpy, False);
		if (!glXMakeContextCurrent(dpy, sub, sub, context)) {
			check(0, "a 400x200 window can be made current");
		} else {
			glViewport(0, 0, (GLsizei)sub_w, (GLsizei)sub_h);
			glDrawBuffer(GL_BACK);
			glReadBuffer(GL_BACK);
			clear_gl_errors();

			/* G1: a whole-framebuffer operation -- placement. */
			clear_color(0.8f, 0.1f, 0.2f);
			glClearAccum(0.0f, 1.0f, 0.0f, 0.0f);
			glClear(GL_ACCUM_BUFFER_BIT);
			glAccum(GL_RETURN, 1.0f);
			check_gl_error("sub-window CLEAR/RETURN");
			check_pixel(1, 1, 0.0f, 1.0f, 0.0f, 4,
				    "sub-window RETURN reaches the bottom-left");
			check_pixel(sub_w / 2, sub_h / 2, 0.0f, 1.0f, 0.0f, 4,
				    "sub-window RETURN reaches the centre");
			check_pixel(sub_w - 2, sub_h - 2, 0.0f, 1.0f, 0.0f, 4,
				    "sub-window RETURN reaches the top-right");

			/* G2: a scissored operation -- placement and mirror. */
			clear_color(0.6f, 0.6f, 0.6f);
			glClearAccum(0.1f, 0.1f, 0.1f, 1.0f);
			glClear(GL_ACCUM_BUFFER_BIT);
			glEnable(GL_SCISSOR_TEST);
			glScissor((GLint)gx, (GLint)gy, (GLsizei)gw,
				  (GLsizei)gh);
			glAccum(GL_ADD, 0.2f);
			glAccum(GL_RETURN, 1.0f);
			glDisable(GL_SCISSOR_TEST);
			check_gl_error("sub-window scissored ADD/RETURN");
			check_pixel(gx + gw / 2, gy + gh / 2, 0.3f, 0.3f, 0.3f,
				    5,
				    "sub-window scissor interior is updated");
			check_pixel(gx + gw / 2, sub_h - 1 - (gy + gh / 2),
				    0.6f, 0.6f, 0.6f, 4,
				    "sub-window mirrored rectangle is untouched");
			check_pixel(sub_w - 4, gy + gh / 2, 0.6f, 0.6f, 0.6f, 4,
				    "sub-window pixels outside the scissor keep the destination");
		}
		glXMakeContextCurrent(dpy, window, window, context);
		XDestroyWindow(dpy, sub);
	}

	printf("\n-- H. deferred shadow replay on native-path exit --\n");
	glClearAccum(0.25f, 0.25f, 0.25f, 1.0f);
	glClear(GL_ACCUM_BUFFER_BIT);
	glAccum(GL_ADD, 0.25f);
	glAccum(GL_ADD, -0.125f);
	glAccum(GL_RETURN, 1.0f);
	check_gl_error("negative ADD fallback");
	check_pixel(width / 2, height / 2, 0.375f, 0.375f, 0.375f, 4,
		    "negative ADD starts from replayed CLEAR and positive ADD");

	clear_color(0.6f, 0.4f, 0.2f);
	glAccum(GL_LOAD, 1.0f);
	clear_color(0.0f, 0.0f, 0.0f);
	glAccum(GL_MULT, -0.5f);
	glAccum(GL_ADD, 0.4f);
	glAccum(GL_RETURN, 1.0f);
	check_gl_error("negative MULT fallback");
	check_pixel(width / 2, height / 2, 0.1f, 0.2f, 0.3f, 4,
		    "negative MULT uses LOAD's captured colour after a clear");

	printf("\n-- I. scissored native journal replay --\n");
	glClearAccum(0.1f, 0.1f, 0.1f, 1.0f);
	glClear(GL_ACCUM_BUFFER_BIT);
	glEnable(GL_SCISSOR_TEST);
	glScissor((GLint)sx, (GLint)sy, (GLsizei)sw, (GLsizei)sh);
	glAccum(GL_ADD, 0.2f);
	glAccum(GL_ADD, -0.05f);
	clear_color(0.0f, 0.0f, 0.0f);
	glAccum(GL_RETURN, 1.0f);
	check_gl_error("scissored replay");
	check_pixel(sx + sw / 2, sy + sh / 2, 0.25f, 0.25f, 0.25f, 4,
		    "scissored replay updates the interior");
	check_pixel(width * 7 / 8, height / 2, 0.1f, 0.1f, 0.1f, 4,
		    "scissored replay keeps pixels outside the rectangle");

	printf("\n-- J. software RETURN preserves native destination colour --\n");
	clear_color(0.7f, 0.6f, 0.5f);
	glEnable(GL_SCISSOR_TEST);
	glScissor((GLint)sx, (GLint)sy, (GLsizei)sw, (GLsizei)sh);
	glClearColor(0.9f, 0.2f, 0.1f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	glDisable(GL_SCISSOR_TEST);
	glClearAccum(0.2f, 0.3f, 0.4f, 1.0f);
	glClear(GL_ACCUM_BUFFER_BIT);
	glAccum(GL_ADD, 0.1f);
	glAccum(GL_ADD, -0.05f);
	glEnable(GL_SCISSOR_TEST);
	glScissor((GLint)sx, (GLint)sy, (GLsizei)sw, (GLsizei)sh);
	glColorMask(GL_TRUE, GL_FALSE, GL_TRUE, GL_FALSE);
	glAccum(GL_RETURN, 1.0f);
	glDisable(GL_SCISSOR_TEST);
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
	check_gl_error("partial masked software RETURN");
	check_pixel(sx + sw / 2, sy + sh / 2, 0.25f, 0.2f, 0.45f, 4,
		    "RETURN preserves masked green from native colour");
	check_pixel(width * 7 / 8, height / 2, 0.7f, 0.6f, 0.5f, 4,
		    "RETURN preserves native colour outside its rectangle");

	glClearAccum(0.0f, 0.0f, 0.0f, 0.0f);
	glClear(GL_ACCUM_BUFFER_BIT);

	glFinish();
	check(read_accum_counts(&after) == 0,
	      "read final kernel accumulation counters");
	actual_delta[0] = after.clear - before.clear;
	actual_delta[1] = after.load - before.load;
	actual_delta[2] = after.accum - before.accum;
	actual_delta[3] = after.ret - before.ret;
	actual_delta[4] = after.mult - before.mult;
	actual_delta[5] = after.add - before.add;
	printf("counter delta  : clear %u, load %u, accum %u, return %u, "
	       "mult %u, add %u; failures %u\n",
	       actual_delta[0], actual_delta[1], actual_delta[2],
	       actual_delta[3], actual_delta[4], actual_delta[5],
	       after.failures - before.failures);
	for (unsigned i = 0; i < 6; i++) {
		snprintf(label, sizeof(label),
			 "operation counter %u delta is %u (want %u)",
			 i, actual_delta[i], expected_delta[i]);
		check(actual_delta[i] == expected_delta[i], label);
	}
	check(after.failures == before.failures,
	      "the kernel reports no failed accepted accumulation operation");
	check(state_contains("accum_owner       held\n"),
	      "the live GLX/DRM file owns persistent accumulation state");

	glXMakeContextCurrent(dpy, None, None, NULL);
	glXDestroyContext(dpy, context);
	check(state_contains("accum_owner       none\n"),
	      "destroying the GL context releases accumulation ownership");
	XDestroyWindow(dpy, window);
	XCloseDisplay(dpy);

	printf("\n== %s: %d failure%s ==\n", failures ? "FAIL" : "PASS",
	       failures, failures == 1 ? "" : "s");
	return failures ? 1 : 0;
}
