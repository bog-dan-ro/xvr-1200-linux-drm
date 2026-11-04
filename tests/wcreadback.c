// SPDX-License-Identifier: MIT
/*
 * Render-target readback (ABI 1.11).
 *
 * glReadPixels currently returns whatever the software rasterizer left in its
 * own copy of the buffer, because nothing ever moves the hardware's rendered
 * pixels back into it.  DRM_IOCTL_WILDCAT_READBACK is that missing move.
 *
 * This gate proves the ioctl alone, with no GL involved: CLEAR to a known
 * colour through the engine, read the result back, and require every pixel to
 * match -- then cross-check the same rectangle against the BAR0 aperture the
 * other probes read, so a readback that silently returned a constant or read
 * the wrong place cannot pass.  A second clear to a different colour rules out
 * a stale first answer.
 *
 * Build on the blade:
 *   gcc -O2 -Wall -I/usr/include/libdrm -o wcreadback tests/wcreadback.c -ldrm
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/mman.h>

#include <xf86drm.h>
#include <xf86drmMode.h>

#include "../wildcat_bar_guard.h"

#include "../wildcat_drm.h"

#define RB_X 64
#define RB_Y 32
#define RB_W 128
#define RB_H 16

static int failures;

static void check(int condition, const char *what)
{
	printf("  [%s] %s\n", condition ? "PASS" : "FAIL", what);
	if (!condition)
		failures++;
}

static unsigned next_pow2(unsigned v)
{
	unsigned r = 1;

	while (r < v) r <<= 1;
	return r;
}

static int do_clear(int fd, uint32_t color)
{
	struct drm_wildcat_clear req = {
		.size = sizeof(req),
		.buffers = DRM_WILDCAT_CLEAR_COLOR,
		.color = color,
	};

	return drmIoctl(fd, DRM_IOCTL_WILDCAT_CLEAR, &req) ? errno : 0;
}

static int do_readback(int fd, uint32_t *out)
{
	struct drm_wildcat_readback req = {
		.size = sizeof(req),
		.x = RB_X, .y = RB_Y, .width = RB_W, .height = RB_H,
		.stride = RB_W * 4,
		.data = (uintptr_t)out,
		.data_size = (uint64_t)RB_W * RB_H * 4,
	};

	return drmIoctl(fd, DRM_IOCTL_WILDCAT_READBACK, &req) ? errno : 0;
}

/* The same rectangle, straight out of the BAR0 aperture. */
static int read_aperture(uint32_t *out, unsigned screen_w, unsigned screen_h)
{
	wc_bar_check();
	const char *path = "/sys/class/drm/card0/device/resource0";
	unsigned stride = next_pow2(screen_w);
	size_t map_size = (size_t)stride * screen_h * 4;
	volatile const uint8_t *bar;
	int bar_fd = open(path, O_RDONLY);
	unsigned x, y;

	if (bar_fd < 0) { perror(path); return 0; }
	bar = mmap(NULL, map_size, PROT_READ, MAP_SHARED, bar_fd, 0);
	close(bar_fd);
	if (bar == MAP_FAILED) { perror("mmap resource0"); return 0; }
	for (y = 0; y < RB_H; y++)
		for (x = 0; x < RB_W; x++) {
			size_t off = ((size_t)(RB_Y + y) * stride +
				      (RB_X + x)) * 4;

			out[y * RB_W + x] = (uint32_t)bar[off] |
					    (uint32_t)bar[off + 1] << 8 |
					    (uint32_t)bar[off + 2] << 16;
		}
	munmap((void *)bar, map_size);
	return 1;
}

/* The aperture is red-low (R,G,B,X ascending); the ioctl returns canonical
 * XRGB8888.  Compare like for like. */
static uint32_t aperture_to_xrgb(uint32_t v)
{
	return ((v & 0xff) << 16) | (v & 0xff00) | ((v >> 16) & 0xff);
}

static int all_equal(const uint32_t *p, unsigned n, uint32_t want)
{
	unsigned i;

	for (i = 0; i < n; i++)
		if ((p[i] & 0xffffff) != (want & 0xffffff))
			return 0;
	return 1;
}

int main(int argc, char **argv)
{
	const char *node = argc > 1 ? argv[1] : "/dev/dri/card0";
	struct drm_wildcat_get_info info = { .size = sizeof(info) };
	uint32_t *pix, *ap;
	unsigned n = RB_W * RB_H, i;
	drmModeRes *res;
	unsigned screen_w = 0, screen_h = 0;
	int fd, rc;

	fd = open(node, O_RDWR | O_CLOEXEC);
	if (fd < 0) { perror(node); return 1; }
	if (drmSetMaster(fd) && errno != EINVAL && errno != EACCES)
		perror("drmSetMaster");
	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_GET_INFO, &info)) {
		perror("GET_INFO");
		return 1;
	}
	printf("abi=%u.%u features=0x%llx\n", info.abi_major, info.abi_minor,
	       (unsigned long long)info.features);
	if (!(info.features & DRM_WILDCAT_FEATURE_READBACK)) {
		fprintf(stderr, "kernel does not advertise READBACK; load with "
			"truecolor=1 display_target=1\n");
		return 1;
	}

	res = drmModeGetResources(fd);
	if (res) {
		for (i = 0; i < (unsigned)res->count_crtcs && !screen_w; i++) {
			drmModeCrtc *c = drmModeGetCrtc(fd, res->crtcs[i]);

			if (c && c->mode_valid) {
				screen_w = c->mode.hdisplay;
				screen_h = c->mode.vdisplay;
			}
			if (c)
				drmModeFreeCrtc(c);
		}
		drmModeFreeResources(res);
	}
	if (!screen_w) { fprintf(stderr, "no active CRTC mode\n"); return 1; }
	printf("scanout=%ux%u, reading %ux%u at %u,%u\n",
	       screen_w, screen_h, RB_W, RB_H, RB_X, RB_Y);

	pix = malloc(n * 4);
	ap = malloc(n * 4);
	if (!pix || !ap) { fprintf(stderr, "out of memory\n"); return 1; }

	printf("\n== readback returns what the engine just drew ==\n");
	rc = do_clear(fd, 0x00204060);
	check(rc == 0, "engine CLEAR to 204060 completes");
	rc = do_readback(fd, pix);
	printf("  readback: %s; first pixel %06x\n",
	       rc ? strerror(rc) : "accepted", pix[0] & 0xffffff);
	check(rc == 0, "READBACK completes");
	check(all_equal(pix, n, 0x204060),
	      "every pixel read back is the colour just cleared");

	/* A second, different colour: a readback that cached or returned a
	 * constant would still say 204060 here. */
	printf("\n== a second clear is seen, not a stale answer ==\n");
	rc = do_clear(fd, 0x00c08040);
	check(rc == 0, "engine CLEAR to c08040 completes");
	rc = do_readback(fd, pix);
	check(rc == 0, "second READBACK completes");
	check(all_equal(pix, n, 0xc08040),
	      "the readback follows the second clear");

	printf("\n== it reads the right place ==\n");
	if (read_aperture(ap, screen_w, screen_h)) {
		unsigned mismatches = 0;

		for (i = 0; i < n; i++)
			if ((pix[i] & 0xffffff) !=
			    (aperture_to_xrgb(ap[i]) & 0xffffff))
				mismatches++;
		printf("  aperture first pixel %06x (as XRGB), readback %06x, "
		       "%u/%u differ\n", aperture_to_xrgb(ap[0]) & 0xffffff,
		       pix[0] & 0xffffff, mismatches, n);
		check(mismatches == 0,
		      "the readback matches the BAR0 aperture pixel for pixel");
	} else {
		failures++;
	}

	printf("\n== bounds are enforced ==\n");
	{
		struct drm_wildcat_readback req = {
			.size = sizeof(req),
			.x = screen_w - 4, .y = 0, .width = 64, .height = 1,
			.stride = 64 * 4,
			.data = (uintptr_t)pix,
			.data_size = 64 * 4,
		};
		rc = drmIoctl(fd, DRM_IOCTL_WILDCAT_READBACK, &req) ? errno : 0;
		printf("  a rectangle running off the right edge: %s\n",
		       rc ? strerror(rc) : "accepted");
		check(rc == EINVAL, "a rectangle past the edge is refused");

		req.x = 0; req.width = RB_W; req.data_size = 4;
		rc = drmIoctl(fd, DRM_IOCTL_WILDCAT_READBACK, &req) ? errno : 0;
		printf("  a too-small destination buffer: %s\n",
		       rc ? strerror(rc) : "accepted");
		check(rc == EINVAL, "a short destination buffer is refused");
	}

	printf("\n== %s: %d failure(s) ==\n", failures ? "FAIL" : "PASS",
	       failures);
	free(pix);
	free(ap);
	close(fd);
	return failures ? 1 : 0;
}
