// SPDX-License-Identifier: MIT
/*
 * DRM_IOCTL_WILDCAT_ZS_WRITE (ABI 1.69) through the ioctl, checked against
 * DRM_IOCTL_WILDCAT_READBACK with DRM_WILDCAT_READBACK_DEPTH -- the pair the
 * Mesa push-back relies on: a readback handed straight back must write the
 * plane unchanged, and a write must read back exactly.
 *
 *   1. the display target: a strided 300x150 rectangle at (123,77), read back
 *      with a 16-sample margin that must not change;
 *   2. the round trip: read a 257x61 rectangle, write it back, read it again;
 *   3. an explicit OFFSCREEN target (a private reservation; depth is still the
 *      device-global plane) -- the case a windowed or render-node client hits;
 *   4. the refusals: bad flags, pad, size, bounds and a short buffer.
 *
 * Needs DRM master, so X must be down.  Build on the Blade:
 *   cc -O2 -Wall -Wextra -I/usr/include/libdrm -o wczswrite wczswrite.c -ldrm
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <xf86drm.h>

#include "../../wildcat_drm.h"

static int failures;

static void check(int ok, const char *what)
{
	printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
	if (!ok)
		failures++;
}

static int zs_write(int fd, uint32_t flags, uint32_t x, uint32_t y,
		    uint32_t w, uint32_t h, uint32_t stride,
		    const uint32_t *data, uint64_t data_size)
{
	struct drm_wildcat_zs_write a = {
		.size = sizeof(a), .flags = flags, .x = x, .y = y,
		.width = w, .height = h, .stride = stride,
		.data = (uintptr_t)data, .data_size = data_size,
	};

	return drmIoctl(fd, DRM_IOCTL_WILDCAT_ZS_WRITE, &a) ? -errno : 0;
}

static int read_depth(int fd, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
		      uint32_t *out)
{
	struct drm_wildcat_readback a = {
		.size = sizeof(a), .flags = DRM_WILDCAT_READBACK_DEPTH,
		.x = x, .y = y, .width = w, .height = h,
		.data = (uintptr_t)out, .data_size = (uint64_t)w * h * 4,
	};

	return drmIoctl(fd, DRM_IOCTL_WILDCAT_READBACK, &a) ? -errno : 0;
}

static int read_stencil(int fd, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
			uint32_t *out)
{
	struct drm_wildcat_readback a = {
		.size = sizeof(a), .flags = DRM_WILDCAT_READBACK_STENCIL,
		.x = x, .y = y, .width = w, .height = h,
		.data = (uintptr_t)out, .data_size = (uint64_t)w * h * 4,
	};

	return drmIoctl(fd, DRM_IOCTL_WILDCAT_READBACK, &a) ? -errno : 0;
}

static void stencil_write_and_check(int fd)
{
	uint32_t src[32], before[60], after[60], z_before[60], z_after[60];
	unsigned x, y, bad_inside = 0, bad_outside = 0, bad_depth = 0;
	int ret;

	for (y = 0; y < 4; y++)
		for (x = 0; x < 8; x++)
			src[y * 8 + x] = (x * 17 + y * 29 + 3) & 0xff;
	ret = read_stencil(fd, 99, 99, 10, 6, before);
	if (!ret)
		ret = read_depth(fd, 99, 99, 10, 6, z_before);
	if (!ret)
		ret = zs_write(fd, DRM_WILDCAT_ZS_WRITE_STENCIL,
			       100, 100, 8, 4, 0, src, sizeof(src));
	if (!ret)
		ret = read_stencil(fd, 99, 99, 10, 6, after);
	if (!ret)
		ret = read_depth(fd, 99, 99, 10, 6, z_after);
	check(!ret, "stencil write/read ioctls complete");
	if (ret)
		return;
	for (y = 0; y < 6; y++) {
		for (x = 0; x < 10; x++) {
			unsigned i = y * 10 + x;

			if (x && x < 9 && y && y < 5) {
				if (after[i] != src[(y - 1) * 8 + x - 1])
					bad_inside++;
			} else if (after[i] != before[i]) {
				bad_outside++;
			}
			if (z_after[i] != z_before[i])
				bad_depth++;
		}
	}
	printf("  stencil mismatches: inside %u outside %u depth %u; first %08x expected %08x\n",
	       bad_inside, bad_outside, bad_depth, after[11], src[0]);
	check(!bad_inside && !bad_outside && !bad_depth,
	      "stencil values, outside guard, and depth preservation");
}

static int target(int fd, int offscreen, uint32_t w, uint32_t h)
{
	struct drm_wildcat_target a = {
		.size = sizeof(a),
		.op = offscreen ? DRM_WILDCAT_TARGET_OFFSCREEN :
				  DRM_WILDCAT_TARGET_DISPLAY,
		.width = offscreen ? w : 0, .height = offscreen ? h : 0,
	};

	return drmIoctl(fd, DRM_IOCTL_WILDCAT_TARGET, &a) ? -errno : 0;
}

/* A distinct 24-bit depth word per (x, y, seed), low byte 0. */
static uint32_t word(uint32_t x, uint32_t y, uint32_t seed)
{
	uint32_t v = (x * 2654435761u) ^ (y * 40503u) ^ (seed * 97u);

	return (v ^ (v >> 13)) << 8;
}

/*
 * Write w x h at (x, y) with `pad` extra samples per source row, then read
 * back the rectangle plus `margin` on each side and compare with `before`.
 */
static int write_and_check(int fd, const char *name, uint32_t tw, uint32_t th,
			   uint32_t x, uint32_t y, uint32_t w, uint32_t h,
			   uint32_t pad, uint32_t margin, uint32_t seed)
{
	uint32_t sx = x - margin, sy = y - margin;
	uint32_t ww = w + 2 * margin, wh = h + 2 * margin;
	uint32_t stride = w + pad, bad_in = 0, bad_out = 0, i, j;
	uint32_t *src = calloc((size_t)stride * h, 4);
	uint32_t *before = calloc((size_t)ww * wh, 4);
	uint32_t *after = calloc((size_t)ww * wh, 4);
	char what[160];
	int ret;

	if (!src || !before || !after || x < margin || y < margin ||
	    x + w + margin > tw || y + h + margin > th) {
		check(0, "test geometry");
		return -1;
	}
	for (i = 0; i < h; i++)
		for (j = 0; j < stride; j++)
			src[(size_t)i * stride + j] =
				j < w ? word(x + j, y + i, seed) : 0xdead0000u;
	ret = read_depth(fd, sx, sy, ww, wh, before);
	if (!ret)
		ret = zs_write(fd, DRM_WILDCAT_ZS_WRITE_DEPTH, x, y, w, h,
			       stride * 4, src, (uint64_t)stride * 4 * h);
	if (!ret)
		ret = read_depth(fd, sx, sy, ww, wh, after);
	snprintf(what, sizeof(what), "%s: ioctls (%d)", name, ret);
	check(!ret, what);
	if (ret)
		goto out;
	for (i = 0; i < wh; i++) {
		for (j = 0; j < ww; j++) {
			int in = i >= margin && i < margin + h &&
				 j >= margin && j < margin + w;
			uint32_t got = after[(size_t)i * ww + j];
			uint32_t want = in ?
				src[(size_t)(i - margin) * stride + j - margin] :
				before[(size_t)i * ww + j];

			if (got != want) {
				if (in)
					bad_in++;
				else
					bad_out++;
			}
		}
	}
	snprintf(what, sizeof(what),
		 "%s: %ux%u at (%u,%u), stride %u: %u of %u inside wrong, %u of %u in the margin changed",
		 name, w, h, x, y, stride * 4, bad_in, w * h, bad_out,
		 ww * wh - w * h);
	check(!bad_in && !bad_out, what);
out:
	free(after);
	free(before);
	free(src);
	return ret;
}

int main(int argc, char **argv)
{
	const char *dev = argc > 1 ? argv[1] : "/dev/dri/card0";
	struct drm_wildcat_get_info info = { .size = sizeof(info) };
	uint32_t *a, *b, w = 1920, h = 1080, one = 0, i, diff = 0;
	int fd, ret;

	fd = open(dev, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		perror(dev);
		return 2;
	}
	if (drmSetMaster(fd))
		fprintf(stderr, "warning: not DRM master (%s)\n", strerror(errno));
	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_GET_INFO, &info)) {
		perror("GET_INFO");
		return 2;
	}
	printf("ABI %u.%u, features %#llx\n", info.abi_major, info.abi_minor,
	       (unsigned long long)info.features);
	check(!!(info.features & DRM_WILDCAT_FEATURE_ZS_WRITE),
	      "DRM_WILDCAT_FEATURE_ZS_WRITE advertised");
	if (!(info.features & DRM_WILDCAT_FEATURE_ZS_WRITE))
		return 1;
	if (getenv("WC_STENCIL_WRITE_TEST")) {
		check(info.abi_minor >= 101, "ABI 1.101 stencil write");
		stencil_write_and_check(fd);
		return failures ? 1 : 0;
	}

	/* 1. The display target. */
	write_and_check(fd, "display", w, h, 123, 77, 300, 150, 5, 16, 1);

	/* 2. The round trip the push-back does. */
	a = calloc(257 * 61, 4);
	b = calloc(257 * 61, 4);
	if (!a || !b)
		return 2;
	ret = read_depth(fd, 600, 400, 257, 61, a);
	if (!ret)
		ret = zs_write(fd, DRM_WILDCAT_ZS_WRITE_DEPTH, 600, 400, 257, 61,
			       0, a, 257 * 61 * 4);
	if (!ret)
		ret = read_depth(fd, 600, 400, 257, 61, b);
	for (i = 0; !ret && i < 257 * 61; i++)
		if (a[i] != b[i])
			diff++;
	printf("  round trip: first word %08x\n", a[0]);
	check(!ret && !diff, "round trip: readback -> ZS_WRITE -> readback is the identity");

	/* 4. The refusals, on the display target. */
	check(zs_write(fd, 0, 0, 0, 1, 1, 0, &one, 4) == -EINVAL,
	      "flags 0 refused (EINVAL)");
	check(zs_write(fd, DRM_WILDCAT_ZS_WRITE_DEPTH | 4, 0, 0, 1, 1, 0,
		       &one, 4) == -EINVAL, "unknown flag refused (EINVAL)");
	check(zs_write(fd, DRM_WILDCAT_ZS_WRITE_DEPTH, w - 1, 0, 2, 1, 0,
		       a, 8) == -EINVAL, "right edge overrun refused (EINVAL)");
	check(zs_write(fd, DRM_WILDCAT_ZS_WRITE_DEPTH, 0, h, 1, 1, 0,
		       &one, 4) == -EINVAL, "row past the bottom refused (EINVAL)");
	check(zs_write(fd, DRM_WILDCAT_ZS_WRITE_DEPTH, 0, 0, 4, 4, 0,
		       a, 60) == -EINVAL, "short buffer refused (EINVAL)");
	check(zs_write(fd, DRM_WILDCAT_ZS_WRITE_DEPTH, 0, 0, 4, 4, 12,
		       a, 256) == -EINVAL, "stride below width refused (EINVAL)");
	check(zs_write(fd, DRM_WILDCAT_ZS_WRITE_DEPTH, 0, 0, 0, 1, 0,
		       &one, 4) == -EINVAL, "empty rectangle refused (EINVAL)");

	/* 3. An explicit offscreen target. */
	ret = target(fd, 1, 320, 240);
	check(!ret, "OFFSCREEN 320x240 bound");
	if (!ret) {
		write_and_check(fd, "offscreen", 320, 240, 20, 30, 200, 100, 0,
				8, 2);
		check(zs_write(fd, DRM_WILDCAT_ZS_WRITE_DEPTH, 300, 0, 32, 1,
			       0, a, 128) == -EINVAL,
		      "offscreen: a write past the target's own edge refused (EINVAL)");
		check(!target(fd, 0, 0, 0), "display target restored");
	}
	free(b);
	free(a);
	printf("%s: %d failure(s)\n", failures ? "FAIL" : "PASS", failures);
	return failures ? 1 : 0;
}
