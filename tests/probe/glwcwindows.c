// SPDX-License-Identifier: MIT
/* Independent DRM files, all live together; check delivery and close/repaint. */
#define _DEFAULT_SOURCE
#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define CLIENTS 12
#define SIDE 96

static int hidden_count(void)
{
	FILE *f = fopen("/sys/kernel/debug/dri/0/wildcat_state", "r");
	char line[160];
	int n = -1;

	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f))
		if (sscanf(line, "hidden_draw_files %d", &n) == 1)
			break;
	fclose(f);
	return n;
}

static unsigned color(int i, int phase)
{
	return ((40 + i * 13 + phase * 7) << 16) |
	       ((210 - i * 11 - phase * 5) << 8) | (70 + i * 9 + phase * 3);
}

static int byte(int fd, char *c, int writing)
{
	ssize_t n;

	do {
		n = writing ? write(fd, c, 1) : read(fd, c, 1);
	} while (n < 0 && errno == EINTR);
	return n == 1;
}

static int child(int i, int command, int reply)
{
	int attrs[] = { GLX_RGBA, GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8,
			GLX_BLUE_SIZE, 8, None };
	Display *d = XOpenDisplay(NULL);
	XVisualInfo *vi;
	XSetWindowAttributes wa = {0};
	GLXContext ctx;
	Window w;
	char c;
	int phase = 0;

	if (!d || !(vi = glXChooseVisual(d, DefaultScreen(d), attrs)))
		return 2;
	wa.override_redirect = True;
	wa.colormap = XCreateColormap(d, RootWindow(d, vi->screen),
				     vi->visual, AllocNone);
	w = XCreateWindow(d, RootWindow(d, vi->screen), 220 + (i % 4) * 180,
			 180 + (i / 4) * 160, SIDE, SIDE, 0, vi->depth,
			 InputOutput, vi->visual, CWColormap | CWOverrideRedirect, &wa);
	XMapRaised(d, w);
	XSync(d, False);
	ctx = glXCreateContext(d, vi, NULL, True);
	if (!ctx || !glXMakeCurrent(d, w, ctx) ||
	    !strstr((const char *)glGetString(GL_RENDERER), "native draw submission"))
		return 2;
	glViewport(0, 0, SIDE, SIDE);
	while (1) {
		unsigned rgb = color(i, phase);

		glClearColor(((rgb >> 16) & 255) / 255.f,
			     ((rgb >> 8) & 255) / 255.f, (rgb & 255) / 255.f, 1.f);
		glClear(GL_COLOR_BUFFER_BIT);
		glColor3ub((rgb >> 16) & 255, (rgb >> 8) & 255, rgb & 255);
		glRectf(-1, -1, 1, 1);
		glFinish();
		XSync(d, False);
		c = glGetError() == GL_NO_ERROR ? 'R' : 'E';
		if (!byte(reply, &c, 1) || c != 'R' || !byte(command, &c, 0))
			return 1;
		if (c == 'Q')
			break;
		phase++;
	}
	glXMakeCurrent(d, None, NULL);
	glXDestroyContext(d, ctx);
	XDestroyWindow(d, w);
	XCloseDisplay(d);
	return 0;
}

static int pixels(Display *d, int first, int phase)
{
	int i, failed = 0;

	XSync(d, False);
	for (i = first; i < CLIENTS; i++) {
		XImage *im = XGetImage(d, DefaultRootWindow(d),
			220 + (i % 4) * 180 + 48, 180 + (i / 4) * 160 + 48,
			1, 1, AllPlanes, ZPixmap);
		unsigned got = im ? XGetPixel(im, 0, 0) & 0xffffff : 0;

		printf("%s client %d phase %d: X=%06x want=%06x\n",
		       got == color(i, phase) ? "PASS" : "FAIL", i + 1,
		       phase, got, color(i, phase));
		failed += got != color(i, phase);
		if (im)
			XDestroyImage(im);
	}
	return failed;
}

int main(void)
{
	int commands[CLIENTS], replies[CLIENTS], i, status, failed = 0;
	pid_t children[CLIENTS];
	Display *d;
	char c;

	setbuf(stdout, NULL);
	if (hidden_count() != 0)
		return 2;
	for (i = 0; i < CLIENTS; i++) {
		int cmd[2], ack[2], j;

		if (pipe(cmd) || pipe(ack))
			return 2;
		children[i] = fork();
		if (children[i] < 0)
			return 2;
		if (!children[i]) {
			for (j = 0; j < i; j++) {
				close(commands[j]);
				close(replies[j]);
			}
			close(cmd[1]);
			close(ack[0]);
			exit(child(i, cmd[0], ack[1]));
		}
		close(cmd[0]);
		close(ack[1]);
		commands[i] = cmd[1];
		replies[i] = ack[0];
		if (!byte(replies[i], &c, 0) || c != 'R')
			return 1;
	}
	printf("%s 12 independent hidden files: %d\n",
	       hidden_count() == CLIENTS ? "PASS" : "FAIL", hidden_count());
	failed += hidden_count() != CLIENTS;
	d = XOpenDisplay(NULL);
	if (!d)
		return 2;
	failed += pixels(d, 0, 0);
	c = 'Q';
	byte(commands[0], &c, 1);
	waitpid(children[0], &status, 0);
	failed += !WIFEXITED(status) || WEXITSTATUS(status);
	printf("%s first exit retains 11 files: %d\n",
	       hidden_count() == CLIENTS - 1 ? "PASS" : "FAIL", hidden_count());
	failed += hidden_count() != CLIENTS - 1;
	for (i = 1; i < CLIENTS; i++) {
		c = 'D';
		byte(commands[i], &c, 1);
		failed += !byte(replies[i], &c, 0) || c != 'R';
	}
	failed += pixels(d, 1, 1);
	for (i = 1; i < CLIENTS; i++) {
		c = 'Q';
		byte(commands[i], &c, 1);
		waitpid(children[i], &status, 0);
		failed += !WIFEXITED(status) || WEXITSTATUS(status);
	}
	failed += hidden_count() != 0;
	XCloseDisplay(d);
	printf("== %s: %d failure(s); hidden files after close=%d ==\n",
	       failed ? "FAIL" : "PASS", failed, hidden_count());
	return !!failed;
}
