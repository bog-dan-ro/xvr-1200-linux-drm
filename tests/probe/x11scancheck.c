/* SPDX-License-Identifier: MIT */
/*
 * X11 scanout integrity test for wildcat_kms.
 *
 * Draw deterministic full frames followed by glyph-sized updates, then read
 * IMAGE0 through PCI BAR0 and compare it with the pixels submitted to Xorg.
 * Run as root while the modesetting DDX owns the display:
 *
 *   gcc -O2 -Wall -Wextra -o x11scancheck x11scancheck.c -lX11
 *   DISPLAY=:0 ./x11scancheck [full_frames] [small_updates]
 */
#include <X11/Xlib.h>
#include <X11/Xutil.h>

#include <endian.h>
#include <errno.h>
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

static uint32_t test_pixel(unsigned int x, unsigned int y, unsigned int phase)
{
	uint32_t r = (x * 13u + y * 3u + phase * 17u) & 0xffu;
	uint32_t g = (x * 5u + y * 11u + phase * 29u) & 0xffu;
	uint32_t b = (x * 7u + y * 19u + phase * 43u) & 0xffu;

	return (r << 16) | (g << 8) | b;
}

/* The Wildcat IMAGE plane is red-low: convert native 0x00RRGGBB to the
 * little-endian aperture word used by wildcat_kms. */
static uint32_t xrgb_to_rlow(uint32_t pixel)
{
	return (pixel & 0xff00ff00u) | ((pixel >> 16) & 0xffu) |
	       ((pixel & 0xffu) << 16);
}

static void image_set_pixel(XImage *image, unsigned int x, unsigned int y,
			    uint32_t pixel)
{
	uint32_t *row = (uint32_t *)(image->data + (size_t)y * image->bytes_per_line);

	row[x] = pixel;
}

static uint32_t image_get_pixel(const XImage *image, unsigned int x,
				unsigned int y)
{
	const uint32_t *row = (const uint32_t *)(image->data +
					       (size_t)y * image->bytes_per_line);

	return row[x];
}

static unsigned int compare_bar(const volatile uint32_t *bar, const XImage *image,
				unsigned int width, unsigned int height,
				unsigned int step, const char *stage)
{
	wc_bar_check();
	unsigned int bad = 0, checked = 0, x, y;

	for (y = 0; y < height; y += step) {
		for (x = 0; x < width; x += step) {
			uint32_t source = image_get_pixel(image, x, y);
			uint32_t got = le32toh(bar[(size_t)y * WC_HW_STRIDE + x]);
			uint32_t want = xrgb_to_rlow(source);

			checked++;
			/* XRGB8888's high byte is unused.  Xorg's depth-24 image
			 * commonly leaves it zero while the Wildcat image-write path
			 * stores it as 0xff; compare the three colour bytes only. */
			if ((got & 0x00ffffffu) == (want & 0x00ffffffu))
				continue;
			if (bad < 20)
				fprintf(stderr,
					"%s mismatch @%u,%u: source=%08x got=%08x want=%08x\n",
					stage, x, y, source, got, want);
			bad++;
		}
	}
	printf("%s: checked %u pixels, mismatches %u\n", stage, checked, bad);
	return bad;
}

int main(int argc, char **argv)
{
	unsigned int frames = argc > 1 ? strtoul(argv[1], NULL, 0) : 8;
	unsigned int updates = argc > 2 ? strtoul(argv[2], NULL, 0) : 1000;
	Display *display;
	Window root, window;
	XSetWindowAttributes attrs = { .override_redirect = True };
	XImage *image;
	GC gc;
	volatile uint32_t *bar;
	unsigned int width, height, depth, phase, n;
	size_t bar_len;
	int screen, fd;
	unsigned int bad = 0;

	display = XOpenDisplay(NULL);
	if (!display) {
		fprintf(stderr, "cannot open DISPLAY\n");
		return 2;
	}
	screen = DefaultScreen(display);
	root = RootWindow(display, screen);
	width = DisplayWidth(display, screen);
	height = DisplayHeight(display, screen);
	depth = DefaultDepth(display, screen);
	if (width > WC_HW_STRIDE || depth != 24) {
		fprintf(stderr, "unsupported display %ux%u depth %u\n",
			width, height, depth);
		return 2;
	}

	window = XCreateWindow(display, root, 0, 0, width, height, 0, depth,
			       InputOutput, DefaultVisual(display, screen),
			       CWOverrideRedirect, &attrs);
	XMapRaised(display, window);
	gc = XCreateGC(display, window, 0, NULL);
	image = XCreateImage(display, DefaultVisual(display, screen), depth,
			     ZPixmap, 0, NULL, width, height, 32, 0);
	if (!image || image->bits_per_pixel != 32) {
		fprintf(stderr, "XImage is not 32bpp\n");
		return 2;
	}
	image->data = calloc(height, image->bytes_per_line);
	if (!image->data) {
		perror("calloc image");
		return 2;
	}
	printf("X image %ux%u: depth=%u bpp=%d byte_order=%s stride=%d\n",
		width, height, depth, image->bits_per_pixel,
		image->byte_order == MSBFirst ? "MSBFirst" : "LSBFirst",
		image->bytes_per_line);

	fd = open(WC_RESOURCE0, O_RDONLY | O_SYNC);
	if (fd < 0) {
		perror("open " WC_RESOURCE0);
		return 2;
	}
	bar_len = (size_t)WC_HW_STRIDE * height * 4;
	bar = mmap(NULL, bar_len, PROT_READ, MAP_SHARED, fd, 0);
	if (bar == MAP_FAILED) {
		perror("mmap " WC_RESOURCE0);
		return 2;
	}

	for (phase = 1; phase <= frames; phase++) {
		unsigned int x, y;

		for (y = 0; y < height; y++)
			for (x = 0; x < width; x++)
				image_set_pixel(image, x, y, test_pixel(x, y, phase));
		XPutImage(display, window, gc, image, 0, 0, 0, 0, width, height);
		XSync(display, False);
		usleep(400000);
		bad += compare_bar(bar, image, width, height, 31, "full-frame");
	}

	/* Hammer the DirtyFB path with glyph-sized, distinct updates. */
	for (n = 0; n < updates; n++) {
		unsigned int x0 = (n * 37u) % (width - 8u);
		unsigned int y0 = (n * 53u) % (height - 16u);
		unsigned int x, y;

		phase++;
		for (y = y0; y < y0 + 16; y++)
			for (x = x0; x < x0 + 8; x++)
				image_set_pixel(image, x, y, test_pixel(x, y, phase));
		XPutImage(display, window, gc, image, x0, y0, x0, y0, 8, 16);
		if ((n % 50u) == 49u)
			XSync(display, False);
	}
	XSync(display, False);
	usleep(1500000);
	bad += compare_bar(bar, image, width, height, 1, "glyph-updates");

	/* Cursor-only commits must not repaint or disturb the primary plane. */
	for (n = 0; n < 2000; n++) {
		XWarpPointer(display, None, window, 0, 0, 0, 0,
			     (n * 47u) % width, (n * 71u) % height);
		if ((n % 50u) == 49u)
			XSync(display, False);
	}
	XSync(display, False);
	usleep(500000);
	bad += compare_bar(bar, image, width, height, 8, "cursor-only");

	munmap((void *)bar, bar_len);
	close(fd);
	XDestroyImage(image);
	XFreeGC(display, gc);
	XDestroyWindow(display, window);
	XCloseDisplay(display);
	printf("RESULT: %s (%u mismatches)\n", bad ? "FAIL" : "PASS", bad);
	return bad ? 1 : 0;
}
