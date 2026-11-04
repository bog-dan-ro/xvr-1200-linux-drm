// SPDX-License-Identifier: MIT
/*
 * How expensive is reading the render target back?
 *
 * This is the number the GLX render-target decision turns on.  Option B
 * (readback into the client's DRI3 buffer) pays one full-surface readback per
 * presented frame, on top of the copy X's Present already does; option A
 * (render straight into the scanout) pays neither.  So the readback rate is
 * the penalty B carries, and it is measurable today because the ioctl exists.
 *
 * Also times the same bytes pulled straight from the BAR0 aperture in
 * userspace, and an engine CLEAR, so the readback can be attributed: if the
 * two copies match, the cost is the uncached PCI read and no software change
 * will move it.
 *
 * Build and run on the blade:
 *   gcc -O2 -Wall -I/usr/include/libdrm -o wcreadbench tests/probe/wcreadbench.c -ldrm
 *   ./wcreadbench            # or: perf stat ./wcreadbench
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <sys/mman.h>

#include <xf86drm.h>
#include <xf86drmMode.h>

#include "../../wildcat_bar_guard.h"

#include "../../wildcat_drm.h"

static int fd;

static double now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

static int readback(uint32_t x, uint32_t y, uint32_t w, uint32_t h, void *dst)
{
	struct drm_wildcat_readback req = {
		.size = sizeof(req),
		.x = x, .y = y, .width = w, .height = h,
		.stride = w * 4,
		.data = (uintptr_t)dst,
		.data_size = (uint64_t)w * h * 4,
	};

	return drmIoctl(fd, DRM_IOCTL_WILDCAT_READBACK, &req) ? errno : 0;
}

static int do_clear(uint32_t color)
{
	struct drm_wildcat_clear req = {
		.size = sizeof(req),
		.buffers = DRM_WILDCAT_CLEAR_COLOR,
		.color = color,
	};

	return drmIoctl(fd, DRM_IOCTL_WILDCAT_CLEAR, &req) ? errno : 0;
}

static void report(const char *what, double ms, uint64_t bytes, unsigned iter)
{
	double per = ms / iter;

	printf("  %-34s %8.2f ms/op  %7.1f MB/s  %6.1f fps-equivalent\n",
	       what, per, bytes / (per / 1000.0) / (1024.0 * 1024.0),
	       1000.0 / per);
}

int main(int argc, char **argv)
{
	const char *node = argc > 1 ? argv[1] : "/dev/dri/card0";
	unsigned iter = argc > 2 ? (unsigned)atoi(argv[2]) : 10;
	struct drm_wildcat_get_info info = { .size = sizeof(info) };
	unsigned W = 0, H = 0, i;
	uint32_t *dst;
	drmModeRes *res;
	double t0;

	fd = open(node, O_RDWR | O_CLOEXEC);
	if (fd < 0) { perror(node); return 1; }
	if (drmSetMaster(fd) && errno != EINVAL && errno != EACCES)
		perror("drmSetMaster");
	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_GET_INFO, &info)) {
		perror("GET_INFO"); return 1;
	}
	if (!(info.features & DRM_WILDCAT_FEATURE_READBACK)) {
		fprintf(stderr, "no READBACK feature\n"); return 1;
	}
	res = drmModeGetResources(fd);
	if (res) {
		for (i = 0; i < (unsigned)res->count_crtcs && !W; i++) {
			drmModeCrtc *c = drmModeGetCrtc(fd, res->crtcs[i]);

			if (c && c->mode_valid) { W = c->mode.hdisplay; H = c->mode.vdisplay; }
			if (c) drmModeFreeCrtc(c);
		}
		drmModeFreeResources(res);
	}
	if (!W) { fprintf(stderr, "no active CRTC mode\n"); return 1; }
	printf("scanout %ux%u, %u iterations\n\n", W, H, iter);

	dst = malloc((size_t)W * H * 4);
	if (!dst) { fprintf(stderr, "out of memory\n"); return 1; }

	printf("readback ioctl:\n");
	readback(0, 0, W, H, dst);			/* warm */
	t0 = now_ms();
	for (i = 0; i < iter; i++)
		if (readback(0, 0, W, H, dst)) { perror("readback"); return 1; }
	report("full screen", now_ms() - t0, (uint64_t)W * H * 4, iter);

	t0 = now_ms();
	for (i = 0; i < iter; i++)
		readback(0, 0, 640, 480, dst);
	report("640x480 window", now_ms() - t0, 640ULL * 480 * 4, iter);

	t0 = now_ms();
	for (i = 0; i < iter; i++)
		readback(0, 0, 320, 240, dst);
	report("320x240 window", now_ms() - t0, 320ULL * 240 * 4, iter);

	/* The same bytes, pulled straight from the aperture in userspace: if
	 * this matches, the cost is the uncached PCI read itself. */
	{
		const char *path = "/sys/class/drm/card0/device/resource0";
		unsigned stride = 1; size_t map_size;
		volatile const uint8_t *bar;
		int bfd;

		while (stride < W) stride <<= 1;
		map_size = (size_t)stride * H * 4;
		bfd = open(path, O_RDONLY);
		if (bfd >= 0) {
			bar = mmap(NULL, map_size, PROT_READ, MAP_SHARED, bfd, 0);
			close(bfd);
			if (bar != MAP_FAILED) {
				printf("\nuserspace aperture copy (same bytes):\n");
				memcpy(dst, (const void *)bar, (size_t)W * 4);
				t0 = now_ms();
				for (i = 0; i < iter; i++) {
					wc_bar_check();
					unsigned y;

					for (y = 0; y < H; y++)
						memcpy(dst + (size_t)y * W,
						       (const void *)(bar + (size_t)y * stride * 4),
						       (size_t)W * 4);
				}
				report("full screen, mmap memcpy",
				       now_ms() - t0, (uint64_t)W * H * 4, iter);
				munmap((void *)bar, map_size);
			}
		}
	}

	printf("\nfor reference:\n");
	do_clear(0x00204060);
	t0 = now_ms();
	for (i = 0; i < iter; i++)
		do_clear(0x00204060);
	report("engine CLEAR (full screen)", now_ms() - t0,
	       (uint64_t)W * H * 4, iter);

	free(dst);
	close(fd);
	return 0;
}
