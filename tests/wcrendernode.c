// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
/*
 * Pin the Wildcat render-node trust boundary and its allocation-only ABI.
 *
 * GET_INFO is deliberately render-safe.  KMS discovery and dumb allocation
 * remain unavailable through a render fd.  The positive path here is file-owned
 * shmem GEM create/map and standard PRIME sharing.  This test does not open the
 * primary node or use DRM authentication.
 *
 * ABI 1.58 moved one line of this boundary on purpose: a render fd may now
 * submit, but only DRAW and FINISH, and only into a target it owns and has
 * bound.  The presenting and device-global ops stay refused, and those are
 * asserted here so the ones that must never open cannot drift open unnoticed.
 * The ownership half is tests/wcrendersubmit.c.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <xf86drm.h>
#include <xf86drmMode.h>

#include "../wildcat_drm.h"

static int failures;

static void pass(const char *what)
{
	printf("PASS: %s\n", what);
}

static void fail(const char *what)
{
	fprintf(stderr, "FAIL: %s\n", what);
	failures++;
}

static void expect_denied(int ret, int error, const char *what)
{
	if (ret) {
		printf("PASS: %s rejected: %s (%d)\n", what,
		       strerror(error), error);
		return;
	}
	fail(what);
}

static int close_handle(int fd, uint32_t handle)
{
	struct drm_gem_close close = { .handle = handle };

	return drmIoctl(fd, DRM_IOCTL_GEM_CLOSE, &close);
}

static void fill_xr24(unsigned char *pixels, unsigned char *expected,
		      uint32_t width, uint32_t height, uint32_t stride)
{
	uint32_t x, y;

	memset(expected, 0x5a, (size_t)stride * height);
	for (y = 0; y < height; y++) {
		for (x = 0; x < width; x++) {
			unsigned char *p = expected + (size_t)y * stride + x * 4;

			/* Canonical DRM_FORMAT_XRGB8888 bytes: B, G, R, X. */
			p[0] = (unsigned char)(x * 3 + y);
			p[1] = (unsigned char)(x + y * 5);
			p[2] = (unsigned char)(x * 7 + y * 11);
			p[3] = 0xff;
		}
	}
	memcpy(pixels, expected, (size_t)stride * height);
}

int main(int argc, char **argv)
{
	const char *path = argc > 1 ? argv[1] : "/dev/dri/renderD128";
	struct drm_wildcat_get_info info = { .size = sizeof(info) };
	struct drm_mode_create_dumb dumb = {
		.width = 17,
		.height = 9,
		.bpp = 32,
	};
	struct drm_wildcat_submit submit = {
		.size = sizeof(submit),
		.op = DRM_WILDCAT_SUBMIT_FINISH,
	};
	const uint32_t width = 127, height = 73;
	const uint32_t stride = (width * 4 + 63) & ~63u;
	struct drm_wildcat_gem_create create = {
		.size = (uint64_t)stride * height,
	};
	struct drm_wildcat_gem_mmap_offset map = { 0 };
	struct drm_wildcat_gem_create oversized = {
		.size = DRM_WILDCAT_RENDER_GEM_MAX_BYTES + 1,
	};
	drmModeRes *resources;
	unsigned char *pixels = MAP_FAILED, *expected = NULL;
	uint32_t imported_handle = 0;
	int fd, fd2 = -1, prime_fd = -1, ret, error;

	fd = open(path, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		perror(path);
		return 1;
	}
	if (drmGetNodeTypeFromFd(fd) == DRM_NODE_RENDER)
		pass("fd is a render node");
	else
		fail("fd is not a render node");

	if (!drmIoctl(fd, DRM_IOCTL_WILDCAT_GET_INFO, &info) &&
	    info.abi_major == DRM_WILDCAT_ABI_MAJOR &&
	    info.abi_minor >= 56 &&
	    (info.features & DRM_WILDCAT_FEATURE_RENDER_GEM))
		pass("GET_INFO is render-safe");
	else
		fail("GET_INFO failed on render node");

	errno = 0;
	resources = drmModeGetResources(fd);
	error = errno;
	if (resources) {
		drmModeFreeResources(resources);
		fail("KMS resource discovery unexpectedly succeeded");
	} else {
		printf("PASS: KMS resource discovery rejected: %s (%d)\n",
		       strerror(error), error);
	}

	errno = 0;
	ret = drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &dumb);
	error = errno;
	expect_denied(ret, error, "dumb-buffer allocation");

	/*
	 * ABI 1.58: FINISH is reachable -- it drains and publishes a sequence
	 * and has no destination.  What must stay shut is everything that can
	 * reach the screen or the device-global buffering policy.
	 */
	ret = drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &submit);
	if (ret)
		fail("FINISH submission rejected on a render node");
	else
		printf("PASS: FINISH submission accepted (ABI 1.58)\n");

	/*
	 * ABI 1.59: READBACK is reachable from a render node, but ONLY for a
	 * target it bound itself.  Nothing is bound here, so the shared target
	 * is what a successful read would return -- and that is the screen.
	 * This asserts the refusal, which is the whole reason the ioctl could
	 * be opened at all.
	 */
	{
		struct drm_wildcat_readback readback = {0};
		uint32_t pixels[4];

		readback.size = sizeof(readback);
		readback.x = 0;
		readback.y = 0;
		readback.width = 2;
		readback.height = 2;
		readback.data = (uintptr_t)pixels;
		readback.data_size = sizeof(pixels);
		errno = 0;
		ret = drmIoctl(fd, DRM_IOCTL_WILDCAT_READBACK, &readback);
		error = errno;
		if (!ret)
			fail("READBACK of the shared target succeeded on a "
			     "render node -- that is screen capture");
		else if (error != EACCES)
			fail("READBACK without a bound target refused, but not "
			     "with EACCES");
		else
			printf("PASS: READBACK without a bound target refused: "
			       "%s (%d) (ABI 1.59)\n", strerror(error), error);
	}

	submit.op = DRM_WILDCAT_SUBMIT_SWAP;
	errno = 0;
	ret = drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &submit);
	error = errno;
	expect_denied(ret, error, "SWAP submission (a render node never presents)");

	submit.op = DRM_WILDCAT_SUBMIT_CLEAR;
	errno = 0;
	ret = drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &submit);
	error = errno;
	expect_denied(ret, error, "SUBMIT_CLEAR (it reaches the ungated 2D engine)");

	submit.op = DRM_WILDCAT_SUBMIT_DOUBLE_BUFFER;
	submit.flags = DRM_WILDCAT_DOUBLE_BUFFER_ENABLE;
	errno = 0;
	ret = drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &submit);
	error = errno;
	expect_denied(ret, error, "DOUBLE_BUFFER (scanout buffering is device-global)");
	submit.op = DRM_WILDCAT_SUBMIT_FINISH;
	submit.flags = 0;

	errno = 0;
	ret = drmIoctl(fd, DRM_IOCTL_WILDCAT_GEM_CREATE, &oversized);
	error = errno;
	expect_denied(ret, error, "oversized render GEM allocation");

	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_GEM_CREATE, &create)) {
		fail("render GEM allocation");
		goto out;
	}
	pass("render GEM allocation");
	map.handle = create.handle;
	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_GEM_MMAP_OFFSET, &map)) {
		fail("render GEM mmap offset");
		goto out;
	}
	pixels = mmap(NULL, create.size, PROT_READ | PROT_WRITE, MAP_SHARED,
		      fd, (off_t)map.offset);
	if (pixels == MAP_FAILED) {
		fail("render GEM mmap");
		goto out;
	}
	expected = malloc(create.size);
	if (!expected) {
		fail("XR24 expected-buffer allocation");
		goto out;
	}
	fill_xr24(pixels, expected, width, height, stride);
	munmap(pixels, create.size);
	pixels = MAP_FAILED;
	pass("mapped XR24 fill");

	if (drmPrimeHandleToFD(fd, create.handle, DRM_CLOEXEC | DRM_RDWR,
			       &prime_fd)) {
		fail("PRIME export from render node");
		goto out;
	}
	pass("PRIME export from render node");
	if (close_handle(fd, create.handle)) {
		fail("close exporting GEM handle");
		goto out;
	}
	create.handle = 0;

	fd2 = open(path, O_RDWR | O_CLOEXEC);
	if (fd2 < 0 || drmGetNodeTypeFromFd(fd2) != DRM_NODE_RENDER) {
		fail("second independent render-node file");
		goto out;
	}
	if (drmPrimeFDToHandle(fd2, prime_fd, &imported_handle)) {
		fail("PRIME import on second render-node file");
		goto out;
	}
	pass("PRIME import on second render-node file");
	map.handle = imported_handle;
	map.flags = 0;
	map.offset = 0;
	if (drmIoctl(fd2, DRM_IOCTL_WILDCAT_GEM_MMAP_OFFSET, &map)) {
		fail("imported GEM mmap offset");
		goto out;
	}
	pixels = mmap(NULL, create.size, PROT_READ, MAP_SHARED, fd2,
		      (off_t)map.offset);
	if (pixels == MAP_FAILED) {
		fail("imported GEM mmap");
		goto out;
	}
	if (!memcmp(pixels, expected, create.size))
		pass("XR24 bytes survive PRIME export/import exactly");
	else
		fail("XR24 bytes changed across PRIME export/import");

out:
	if (pixels != MAP_FAILED)
		munmap(pixels, create.size);
	if (imported_handle)
		close_handle(fd2, imported_handle);
	if (prime_fd >= 0)
		close(prime_fd);
	if (fd2 >= 0)
		close(fd2);
	if (create.handle)
		close_handle(fd, create.handle);
	free(expected);

	close(fd);
	printf("SUMMARY: %d failure(s); no primary node or authentication used\n",
	       failures);
	return failures ? 1 : 0;
}
