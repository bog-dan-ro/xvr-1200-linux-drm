/* SPDX-License-Identifier: MIT */
/*
 * Compare an X11 window's server-side pixels with the Wildcat IMAGE0 aperture.
 * This is intended for checking a live xterm rather than replacing its content
 * with the synthetic full-screen pattern used by x11scancheck.
 *
 *   gcc -O2 -Wall -Wextra -o x11windowcheck x11windowcheck.c -lX11
 *   DISPLAY=:0 ./x11windowcheck [window-name-substring]
 */
#include <X11/Xlib.h>
#include <X11/Xutil.h>

#include <endian.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "../../wildcat_bar_guard.h"

#define WC_RESOURCE0 "/sys/bus/pci/devices/0003:00:02.0/resource0"
#define WC_HW_STRIDE 2048u

static uint32_t xrgb_to_rlow(uint32_t pixel)
{
	return (pixel & 0xff00ff00u) | ((pixel >> 16) & 0xffu) |
	       ((pixel & 0xffu) << 16);
}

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

int main(int argc, char **argv)
{
	const char *needle = argc > 1 ? argv[1] : "xterm";
	Display *display = XOpenDisplay(NULL);
	XWindowAttributes attrs;
	Window root, window, child;
	XImage *image;
	volatile uint32_t *bar;
	FILE *ppm, *bar_ppm;
	unsigned int bad = 0, checked = 0, x, y;
	unsigned int min_x, min_y, max_x = 0, max_y = 0;
	size_t bar_len;
	int screen, root_x, root_y, fd;
	char *name = NULL;

	if (!display) {
		fprintf(stderr, "cannot open DISPLAY\n");
		return 2;
	}
	screen = DefaultScreen(display);
	root = RootWindow(display, screen);
	window = find_named_window(display, root, needle);
	if (window == None) {
		fprintf(stderr, "cannot find a window containing '%s'\n", needle);
		return 2;
	}
	if (!XGetWindowAttributes(display, window, &attrs) ||
	    attrs.map_state != IsViewable || attrs.width <= 0 || attrs.height <= 0) {
		fprintf(stderr, "matching window is not viewable\n");
		return 2;
	}
	if (!XTranslateCoordinates(display, window, root, 0, 0,
				   &root_x, &root_y, &child)) {
		fprintf(stderr, "cannot translate window coordinates\n");
		return 2;
	}
	XFetchName(display, window, &name);
	printf("window 0x%lx '%s': %dx%d at root %d,%d depth %d\n",
	       window, name ? name : "", attrs.width, attrs.height,
	       root_x, root_y, attrs.depth);
	if (name)
		XFree(name);
	if (attrs.depth != 24 || root_x < 0 || root_y < 0 ||
	    root_x + attrs.width > DisplayWidth(display, screen) ||
	    root_y + attrs.height > DisplayHeight(display, screen)) {
		fprintf(stderr, "unsupported or partly off-screen window\n");
		return 2;
	}

	XSync(display, False);
	image = XGetImage(display, window, 0, 0, attrs.width, attrs.height,
			  AllPlanes, ZPixmap);
	if (!image) {
		fprintf(stderr, "XGetImage failed\n");
		return 2;
	}
	ppm = fopen("/tmp/x11windowcheck.ppm", "wb");
	if (!ppm) {
		perror("fopen /tmp/x11windowcheck.ppm");
		return 2;
	}
	fprintf(ppm, "P6\n%d %d\n255\n", attrs.width, attrs.height);
	for (y = 0; y < (unsigned int)attrs.height; y++) {
		for (x = 0; x < (unsigned int)attrs.width; x++) {
			uint32_t pixel = XGetPixel(image, x, y);
			unsigned char rgb[3] = {
				pixel >> 16, pixel >> 8, pixel
			};

			fwrite(rgb, sizeof(rgb), 1, ppm);
		}
	}
	fclose(ppm);
	printf("wrote /tmp/x11windowcheck.ppm\n");
	fd = open(WC_RESOURCE0, O_RDONLY | O_SYNC);
	if (fd < 0) {
		perror("open " WC_RESOURCE0);
		return 2;
	}
	bar_len = (size_t)WC_HW_STRIDE * DisplayHeight(display, screen) * 4;
	bar = mmap(NULL, bar_len, PROT_READ, MAP_SHARED, fd, 0);
	if (bar == MAP_FAILED) {
		perror("mmap " WC_RESOURCE0);
		return 2;
	}
	bar_ppm = fopen("/tmp/x11windowcheck-bar.ppm", "wb");
	if (!bar_ppm) {
		perror("fopen /tmp/x11windowcheck-bar.ppm");
		return 2;
	}
	fprintf(bar_ppm, "P6\n%d %d\n255\n", attrs.width, attrs.height);
	min_x = attrs.width;
	min_y = attrs.height;

	for (y = 0; y < (unsigned int)attrs.height; y++) {
		wc_bar_check();
		for (x = 0; x < (unsigned int)attrs.width; x++) {
			uint32_t source = XGetPixel(image, x, y);
			uint32_t got = le32toh(bar[(size_t)(root_y + y) *
						 WC_HW_STRIDE + root_x + x]);
			uint32_t want = xrgb_to_rlow(source);
			unsigned char rgb[3] = {
				got & 0xff, got >> 8, got >> 16
			};

			fwrite(rgb, sizeof(rgb), 1, bar_ppm);

			checked++;
			if (got == want)
				continue;
			if (bad < 30)
				fprintf(stderr,
					"mismatch window %u,%u (root %u,%u): source=%08x got=%08x want=%08x\n",
					x, y, root_x + x, root_y + y,
					source, got, want);
			if (x < min_x)
				min_x = x;
			if (y < min_y)
				min_y = y;
			if (x > max_x)
				max_x = x;
			if (y > max_y)
				max_y = y;
			bad++;
		}
	}
	fclose(bar_ppm);
	printf("checked %u pixels, mismatches %u\n", checked, bad);
	if (bad)
		printf("mismatch bounds: window %u,%u through %u,%u\n",
		       min_x, min_y, max_x, max_y);

	munmap((void *)bar, bar_len);
	close(fd);
	XDestroyImage(image);
	XCloseDisplay(display);
	return bad ? 1 : 0;
}
