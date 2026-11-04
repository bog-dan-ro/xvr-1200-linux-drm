// SPDX-License-Identifier: MIT
/*
 * Grab what is actually on the glass, straight out of BAR0, as a PPM.
 *
 * This exists because there was no trustworthy way to SEE a frame.  ioquake3's
 * own `screenshot` goes through glReadPixels with GL_RGB, which st/mesa routes
 * via a staging blit, so it never reaches this driver's readback hook and comes
 * back solid black -- for an in-game frame that was demonstrably on the screen.
 * Anything concluded from that image would have been wrong.
 *
 * The 32bpp IMAGE planes live at the start of BAR0 and are plain linear
 * XRGB8888 at the hardware stride, so reading them needs no engine operation at
 * all: mmap the aperture and copy. A healthy GL client can cause a torn sample.
 * The RAM-only health guard refuses a wedge/recovery and checks every row;
 * never run a recovery experiment concurrently with a BAR-reading tool.
 *
 *   wcfbgrab [out.ppm] [WxH] [image]
 *     image 0 = IMAGE0 (BAR0 + 0), image 1 = IMAGE1 (BAR0 + next_pow2(W)*H*4).
 *     A double-buffered GL client draws into one and displays the other, and
 *     which is which alternates every swap -- so grab both and look at both.
 *
 * The aperture holds the hardware's red-low permutation (bytes R,G,B,X in
 * ascending address order) as little-endian words, which is the same convention
 * wildcat_readback_ioctl undoes; this writes the bytes in that ascending order
 * straight out, which is exactly PPM's R,G,B.
 */
#define _GNU_SOURCE
#include <endian.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/mman.h>

#include "../../wildcat_bar_guard.h"

#define RES0 "/sys/bus/pci/devices/0003:00:02.0/resource0"

static unsigned next_pow2(unsigned v)
{
	unsigned n = 1;

	while (n < v)
		n <<= 1;
	return n;
}

int main(int argc, char **argv)
{
	const char *out = argc > 1 ? argv[1] : "fb.ppm";
	const char *dim = argc > 2 ? argv[2] : "1280x1024";
	unsigned image = argc > 3 ? (unsigned)strtoul(argv[3], NULL, 0) : 0;
	unsigned w, h, stride_px, x, y;
	size_t span, base, map_len;
	uint8_t *px, *row;
	FILE *f;
	int fd;

	if (sscanf(dim, "%ux%u", &w, &h) != 2 || !w || !h || w > 4096 ||
	    h > 4096) {
		fprintf(stderr, "usage: %s [out.ppm] [WxH] [image 0|1]\n",
			argv[0]);
		return 2;
	}
	stride_px = next_pow2(w);
	span = (size_t)stride_px * h * 4;
	base = image ? span : 0;		/* wildcat_modeset.c: img1 = img0 + imgspan */
	map_len = base + span;

	fd = open(RES0, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		perror(RES0);
		return 1;
	}
	px = mmap(NULL, map_len, PROT_READ, MAP_SHARED, fd, 0);
	close(fd);
	if (px == MAP_FAILED) {
		perror("mmap BAR0");
		return 1;
	}

	f = fopen(out, "wb");
	if (!f) {
		perror(out);
		munmap(px, map_len);
		return 1;
	}
	fprintf(f, "P6\n%u %u\n255\n", w, h);
	row = malloc((size_t)w * 3);
	if (!row) {
		fprintf(stderr, "out of memory\n");
		fclose(f);
		munmap(px, map_len);
		return 1;
	}
	for (y = 0; y < h; y++) {
		wc_bar_check();
		const volatile uint32_t *src = (const volatile uint32_t *)
			(px + base + (size_t)y * stride_px * 4);
		uint32_t pixel;

		/* The aperture can return an old prefetched row after engine
		 * writes. Match the promoted BAR0 oracles: prime at x=0 and
		 * discard the first access before taking each pixel's word. */
		(void)src[0];

		for (x = 0; x < w; x++) {
			(void)src[x];
			pixel = le32toh(src[x]);
			row[x * 3 + 0] = pixel;
			row[x * 3 + 1] = pixel >> 8;
			row[x * 3 + 2] = pixel >> 16;
		}
		fwrite(row, 1, (size_t)w * 3, f);
	}
	free(row);
	fclose(f);
	munmap(px, map_len);
	printf("wrote %s: %ux%u from IMAGE%u (stride %u px)\n", out, w, h, image,
	       stride_px);
	return 0;
}
