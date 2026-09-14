// SPDX-License-Identifier: MIT
/* Windowed GL delivery probe for hidden-image resource failures.
 *
 * Run under WILDCAT_NATIVE=1 on an isolated 1024x768 X desktop.  Place the
 * window away from the hardware's top-left render band.  The raw-ioctl
 * wchiddenhold fixture can fill all eight hidden slots before this starts.
 * glReadPixels alone is insufficient: a native draw refused by the kernel
 * can still appear to pass when Mesa reads an older shadow.  XGetImage of
 * the actual X window checks that both a full clear and a partial draw were
 * delivered to the client.  The runner checks BAR0 outside the window.
 */
#define _DEFAULT_SOURCE
#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define W 128
#define H 128
#define TOL 10

static int fails;

static int hidden_count(void)
{
	FILE *file = fopen("/sys/kernel/debug/dri/0/wildcat_state", "r");
	char line[160];
	int count = -1;

	if (!file)
		return -1;
	while (fgets(line, sizeof(line), file))
		if (sscanf(line, "hidden_draw_files %d", &count) == 1)
			break;
	fclose(file);
	return count;
}

static void check(int ok, const char *name)
{
	printf("  [%s] %s\n", ok ? "PASS" : "FAIL", name);
	if (!ok)
		fails++;
}

static unsigned channel(unsigned long pixel, unsigned long mask)
{
	unsigned shift = 0;

	if (!mask)
		return 0;
	while (!(mask & 1)) {
		mask >>= 1;
		shift++;
	}
	return ((pixel >> shift) & mask) * 255 / mask;
}

static void check_x_pixel(Display *dpy, Window win, XVisualInfo *vi,
			  int x, int y, const unsigned char want[3],
			  const char *name)
{
	XImage *img = XGetImage(dpy, win, x, y, 1, 1, AllPlanes, ZPixmap);
	unsigned got[3] = {0};
	char label[180];
	int ok = 0;

	if (img) {
		unsigned long pixel = XGetPixel(img, 0, 0);

		got[0] = channel(pixel, vi->red_mask);
		got[1] = channel(pixel, vi->green_mask);
		got[2] = channel(pixel, vi->blue_mask);
		ok = abs((int)got[0] - want[0]) <= TOL &&
		     abs((int)got[1] - want[1]) <= TOL &&
		     abs((int)got[2] - want[2]) <= TOL;
		XDestroyImage(img);
	}
	snprintf(label, sizeof(label), "%s: X got %u/%u/%u want %u/%u/%u",
		 name, got[0], got[1], got[2], want[0], want[1], want[2]);
	check(ok, label);
}

static void check_gl_pixel(int x, int y, const unsigned char want[3],
			   const char *name)
{
	unsigned char got[4] = {0};
	char label[180];

	glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, got);
	snprintf(label, sizeof(label), "%s: GL got %u/%u/%u want %u/%u/%u",
		 name, got[0], got[1], got[2], want[0], want[1], want[2]);
	check(abs((int)got[0] - want[0]) <= TOL &&
	      abs((int)got[1] - want[1]) <= TOL &&
	      abs((int)got[2] - want[2]) <= TOL, label);
}

int main(int argc, char **argv)
{
	static const unsigned char clear[3] = {37, 183, 222};
	static const unsigned char quad[3] = {229, 63, 24};
	static const unsigned char retry_clear[3] = {85, 40, 177};
	static const unsigned char retry_quad[3] = {244, 200, 31};
	static const unsigned char reacquired[3] = {141, 92, 203};
	static const unsigned char reacquired_quad[3] = {64, 215, 109};
	int attrs[] = {GLX_RGBA, GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8,
		       GLX_BLUE_SIZE, 8, None};
	Display *dpy = XOpenDisplay(NULL);
	XVisualInfo *vi;
	XSetWindowAttributes wa = {0};
	GLXContext ctx;
	Window win;
	const char *renderer;
	int hold_repaint = argc == 2 && !strcmp(argv[1], "--hold-repaint");
	int two_contexts = argc == 2 && !strcmp(argv[1], "--two-contexts");

	if (argc > 2 || (argc == 2 && !hold_repaint && !two_contexts)) {
		fprintf(stderr, "usage: %s [--hold-repaint|--two-contexts]\n",
			argv[0]);
		return 2;
	}

	if (!dpy) {
		fprintf(stderr, "glwchidden: no X display\n");
		return 2;
	}
	check(DisplayWidth(dpy, DefaultScreen(dpy)) == 1024 &&
	      DisplayHeight(dpy, DefaultScreen(dpy)) == 768,
	      "controlled 1024x768 desktop");
	vi = glXChooseVisual(dpy, DefaultScreen(dpy), attrs);
	if (!vi) {
		fprintf(stderr, "glwchidden: no single-buffered visual\n");
		return 2;
	}
	ctx = glXCreateContext(dpy, vi, NULL, True);
	wa.colormap = XCreateColormap(dpy, RootWindow(dpy, vi->screen),
				     vi->visual, AllocNone);
	wa.override_redirect = True;
	win = XCreateWindow(dpy, RootWindow(dpy, vi->screen), 330, 420,
			    W, H, 0, vi->depth, InputOutput, vi->visual,
			    CWColormap | CWOverrideRedirect, &wa);
	XMapRaised(dpy, win);
	XSync(dpy, False);
	if (!ctx || !glXMakeCurrent(dpy, win, ctx)) {
		fprintf(stderr, "glwchidden: GLX context/window failed\n");
		return 2;
	}
	renderer = (const char *)glGetString(GL_RENDERER);
	printf("renderer=%s direct=%d\n", renderer ? renderer : "(null)",
	       glXIsDirect(dpy, ctx));
	check(renderer && strstr(renderer, "native draw submission") &&
	      glXIsDirect(dpy, ctx), "native Wildcat context selected");

	glViewport(0, 0, W, H);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrtho(0, W, 0, H, -1, 1);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glDisable(GL_DITHER);
	glClearColor(clear[0] / 255.0f, clear[1] / 255.0f,
		     clear[2] / 255.0f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	glFinish();
	XSync(dpy, False);
	check_gl_pixel(80, 80, clear, "clear readback");
	check_x_pixel(dpy, win, vi, 80, 80, clear, "clear delivered");

	glColor3ub(quad[0], quad[1], quad[2]);
	glRecti(0, 0, 64, 64);
	glFinish();
	XSync(dpy, False);
	check_gl_pixel(20, 20, quad, "quad readback");
	check_x_pixel(dpy, win, vi, 20, H - 1 - 20, quad,
		      "quad delivered");
	check_x_pixel(dpy, win, vi, 80, 80, clear,
		      "clear outside quad retained");
	if (hold_repaint) {
		/* The controller releases all eight external holders while this
		 * context remains bound, then sends one byte.  A stale per-context
		 * failure latch would let this next native clear hit IMAGE0. */
		printf("READY first draw complete; release holders now\n");
		fflush(stdout);
		if (getchar() == EOF) {
			fprintf(stderr, "glwchidden: no repaint command\n");
			return 2;
		}
		glClearColor(retry_clear[0] / 255.0f,
			     retry_clear[1] / 255.0f,
			     retry_clear[2] / 255.0f, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT);
		glColor3ub(retry_quad[0], retry_quad[1], retry_quad[2]);
		glRecti(0, 0, 64, 64);
		glFinish();
		XSync(dpy, False);
		check_gl_pixel(20, 20, retry_quad, "repaint quad readback");
		check_x_pixel(dpy, win, vi, 20, H - 1 - 20, retry_quad,
			      "repaint quad delivered");
		check_x_pixel(dpy, win, vi, 80, 80, retry_clear,
			      "repaint clear delivered");
		printf("READY software repaint complete; switch drawable now\n");
		fflush(stdout);
		if (getchar() == EOF) {
			fprintf(stderr, "glwchidden: no drawable-switch command\n");
			return 2;
		}
		/* A second drawable on the SAME context forces a new framebuffer
		 * bind.  The temporary ENOSPC/EBUSY must not have permanently
		 * disabled hidden acquisition. */
		glXMakeCurrent(dpy, None, NULL);
		XDestroyWindow(dpy, win);
		win = XCreateWindow(dpy, RootWindow(dpy, vi->screen), 550, 420,
				    W, H, 0, vi->depth, InputOutput, vi->visual,
				    CWColormap | CWOverrideRedirect, &wa);
		XMapRaised(dpy, win);
		XSync(dpy, False);
		if (!glXMakeCurrent(dpy, win, ctx)) {
			fprintf(stderr, "glwchidden: drawable rebind failed\n");
			return 2;
		}
		glViewport(0, 0, W, H);
		glClearColor(reacquired[0] / 255.0f,
			     reacquired[1] / 255.0f,
			     reacquired[2] / 255.0f, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT);
		glColor3ub(reacquired_quad[0], reacquired_quad[1],
			    reacquired_quad[2]);
		glRecti(0, 0, 64, 64);
		glFinish();
		XSync(dpy, False);
		check(hidden_count() == 1,
		      "same context reacquires one hidden slot on new drawable");
		check_gl_pixel(80, 80, reacquired,
			       "reacquired drawable readback");
		check_x_pixel(dpy, win, vi, 80, 80, reacquired,
			      "reacquired drawable delivered");
		check_gl_pixel(20, 20, reacquired_quad,
			       "reacquired quad readback");
		check_x_pixel(dpy, win, vi, 20, H - 1 - 20,
			      reacquired_quad, "reacquired quad delivered");
	}
	if (two_contexts) {
		static const unsigned char second[3] = {12, 132, 61};
		static const unsigned char after_destroy[3] = {201, 33, 211};
		GLXContext other = glXCreateContext(dpy, vi, NULL, True);
		Window other_win = XCreateWindow(
			dpy, RootWindow(dpy, vi->screen), 550, 420,
			W, H, 0, vi->depth, InputOutput, vi->visual,
			CWColormap | CWOverrideRedirect, &wa);

		XMapRaised(dpy, other_win);
		XSync(dpy, False);
		if (!other || !glXMakeCurrent(dpy, other_win, other)) {
			fprintf(stderr, "glwchidden: second GLX context failed\n");
			return 2;
		}
		glViewport(0, 0, W, H);
		glClearColor(second[0] / 255.0f, second[1] / 255.0f,
			     second[2] / 255.0f, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT);
		glFinish();
		XSync(dpy, False);
		check_x_pixel(dpy, other_win, vi, 80, 80, second,
			      "second context delivered");
		check(hidden_count() == 1,
		      "two contexts share one kernel hidden file");

		glXDestroyContext(dpy, ctx);
		ctx = NULL;
		XDestroyWindow(dpy, win);
		win = None;
		check(hidden_count() == 1,
		      "first context exit retains second context's lease");
		glClearColor(after_destroy[0] / 255.0f,
			     after_destroy[1] / 255.0f,
			     after_destroy[2] / 255.0f, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT);
		glFinish();
		XSync(dpy, False);
		check_gl_pixel(80, 80, after_destroy,
			       "second context after first exit readback");
		check_x_pixel(dpy, other_win, vi, 80, 80, after_destroy,
			      "second context after first exit delivered");
		glXMakeCurrent(dpy, None, NULL);
		glXDestroyContext(dpy, other);
		XDestroyWindow(dpy, other_win);
		XSync(dpy, False);
		check(hidden_count() == 0,
		      "last context exit releases kernel hidden file");
		XCloseDisplay(dpy);
		printf("== %s: %d failure(s) ==\n", fails ? "FAIL" : "PASS", fails);
		return fails ? 1 : 0;
	}

	glXMakeCurrent(dpy, None, NULL);
	glXDestroyContext(dpy, ctx);
	XDestroyWindow(dpy, win);
	XSync(dpy, False);
	XCloseDisplay(dpy);
	printf("== %s: %d failure(s) ==\n", fails ? "FAIL" : "PASS", fails);
	return fails ? 1 : 0;
}
