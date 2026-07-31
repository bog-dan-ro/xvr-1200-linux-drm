/* SPDX-License-Identifier: MIT */
/*
 * Exercise the live xterm glyph/erase path through XTEST.  This reproduces
 * the rapid type/backspace sequence which exposed stale glyphs on Wildcat
 * scanout without executing anything in the terminal's shell.
 *
 *   gcc -O2 -Wall -Wextra -o x11typestress x11typestress.c -lXtst -lX11
 *   DISPLAY=:0 ./x11typestress [rounds] [columns] [window-name-substring]
 */
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/XTest.h>
#include <X11/keysym.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static Window find_named_window(Display *display, Window parent,
				const char *needle)
{
	Window root, parent_ret, *children = NULL, found = None;
	unsigned int nchildren = 0, i;

	if (!XQueryTree(display, parent, &root, &parent_ret, &children,
			&nchildren))
		return None;
	for (i = 0; i < nchildren && found == None; i++) {
		char *name = NULL;
		XClassHint class = { 0 };

		if (XFetchName(display, children[i], &name) && name) {
			if (strstr(name, needle))
				found = children[i];
			XFree(name);
		}
		if (found == None && XGetClassHint(display, children[i], &class)) {
			if ((class.res_name && strstr(class.res_name, needle)) ||
			    (class.res_class && strstr(class.res_class, needle)))
				found = children[i];
			if (class.res_name)
				XFree(class.res_name);
			if (class.res_class)
				XFree(class.res_class);
		}
		if (found == None)
			found = find_named_window(display, children[i], needle);
	}
	if (children)
		XFree(children);
	return found;
}

static void tap_key(Display *display, KeySym keysym)
{
	KeyCode keycode = XKeysymToKeycode(display, keysym);

	if (!keycode) {
		fprintf(stderr, "no keycode for keysym 0x%lx\n", keysym);
		exit(2);
	}
	XTestFakeKeyEvent(display, keycode, True, CurrentTime);
	XTestFakeKeyEvent(display, keycode, False, CurrentTime);
}

static void clear_input_line(Display *display)
{
	KeyCode control = XKeysymToKeycode(display, XK_Control_L);

	XTestFakeKeyEvent(display, control, True, CurrentTime);
	tap_key(display, XK_u);
	XTestFakeKeyEvent(display, control, False, CurrentTime);
}

int main(int argc, char **argv)
{
	static const char alphabet[] = "wildcat0123456789abcdef";
	unsigned int rounds = argc > 1 ? strtoul(argv[1], NULL, 0) : 200;
	unsigned int columns = argc > 2 ? strtoul(argv[2], NULL, 0) : 64;
	const char *needle = argc > 3 ? argv[3] : "xterm";
	Display *display = XOpenDisplay(NULL);
	Window window;
	unsigned int round, column;

	if (!display) {
		fprintf(stderr, "cannot open DISPLAY\n");
		return 2;
	}
	window = find_named_window(display, DefaultRootWindow(display), needle);
	if (window == None) {
		fprintf(stderr, "cannot find a window containing '%s'\n", needle);
		return 2;
	}

	XRaiseWindow(display, window);
	XSetInputFocus(display, window, RevertToParent, CurrentTime);
	clear_input_line(display);
	XFlush(display);
	usleep(20000);

	for (round = 0; round < rounds; round++) {
		for (column = 0; column < columns; column++) {
			tap_key(display,
				alphabet[(round + column) % (sizeof(alphabet) - 1)]);
			XFlush(display);
			usleep(500);
		}
		for (column = 0; column < columns; column++) {
			tap_key(display, XK_BackSpace);
			XFlush(display);
			usleep(500);
		}
	}

	clear_input_line(display);
	for (column = 0; column < sizeof("wildcattypestresspass") - 1; column++)
		tap_key(display, "wildcattypestresspass"[column]);
	XSync(display, False);
	usleep(250000);
	printf("typed/backspaced %u glyphs; final marker left unexecuted\n",
	       rounds * columns * 2);
	XCloseDisplay(display);
	return 0;
}
