// SPDX-License-Identifier: MIT
/* Render-node ownership and isolation across interleaved targets. */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <xf86drm.h>

#include "../wildcat_drm.h"

static int failures;
static uint32_t bind_flags;

static void check(int condition, const char *what)
{
	printf("%s %s\n", condition ? "PASS" : "FAIL", what);
	if (!condition)
		failures++;
}

static int target_op(int fd, uint32_t op, uint32_t cookie,
		     uint32_t width, uint32_t height, uint32_t *out_cookie)
{
	struct drm_wildcat_render_target target = {
		.size = sizeof(target),
		.op = op,
		.flags = op == DRM_WILDCAT_RENDER_TARGET_BIND ? bind_flags : 0,
		.cookie = cookie,
		.width = width,
		.height = height,
	};
	int ret;

	ret = drmIoctl(fd, DRM_IOCTL_WILDCAT_RENDER_TARGET, &target);
	if (!ret && out_cookie)
		*out_cookie = target.cookie;
	return ret;
}

static void expect_error(int ret, int error, int expected, const char *what)
{
	check(ret == -1 && error == expected, what);
}

static int read_pixel(int fd, uint32_t flags, uint32_t mask, uint32_t expected)
{
	uint32_t pixel = 0;
	struct drm_wildcat_readback rb = {
		.size = sizeof(rb), .flags = flags, .x = 7, .y = 11,
		.width = 1, .height = 1, .data_size = sizeof(pixel),
		.data = (uintptr_t)&pixel,
	};

	return !drmIoctl(fd, DRM_IOCTL_WILDCAT_READBACK, &rb) &&
	       (pixel & mask) == expected;
}

static void expect_pixel(int fd, uint32_t color, uint32_t depth,
			 uint32_t stencil, const char *what)
{
	int rgb = read_pixel(fd, 0, 0xffffff, color);
	int z = read_pixel(fd, DRM_WILDCAT_READBACK_DEPTH, UINT32_MAX, depth);
	int s = read_pixel(fd, DRM_WILDCAT_READBACK_STENCIL, UINT32_MAX, stencil);

	if (!rgb || !z || !s)
		printf("  match RGB=%d depth=%d stencil=%d\n", rgb, z, s);
	check(rgb && z && s, what);
}

int main(int argc, char **argv)
{
	const char *path = argc > 1 ? argv[1] : "/dev/dri/renderD128";
	struct drm_wildcat_get_info info = { .size = sizeof(info) };
	struct drm_wildcat_target display = {
		.size = sizeof(display),
		.op = DRM_WILDCAT_TARGET_DISPLAY,
	};
	struct drm_wildcat_clear clear = {
		.size = sizeof(clear),
		.buffers = DRM_WILDCAT_CLEAR_COLOR,
		.color = 0x0013579b,
	};
	uint32_t first = 0, second = 0, contender = 0;
	int independent;
	int fd = -1, fd2 = -1, ret, error;

	fd = open(path, O_RDWR | O_CLOEXEC);
	fd2 = open(path, O_RDWR | O_CLOEXEC);
	if (fd < 0 || fd2 < 0) {
		perror("open render node twice");
		return 1;
	}
	check(drmGetNodeTypeFromFd(fd) == DRM_NODE_RENDER &&
	      drmGetNodeTypeFromFd(fd2) == DRM_NODE_RENDER,
	      "two independent render-node files");
	check(!drmIoctl(fd, DRM_IOCTL_WILDCAT_GET_INFO, &info) &&
	      info.abi_major == DRM_WILDCAT_ABI_MAJOR &&
	      info.abi_minor >= 57 &&
	      (info.features & DRM_WILDCAT_FEATURE_RENDER_TARGET),
	      "GET_INFO advertises render targets");
	independent = info.abi_minor >= 118;

	errno = 0;
	ret = target_op(fd, DRM_WILDCAT_RENDER_TARGET_CREATE, 0,
			0x10000, 0x10000, NULL);
	error = errno;
	expect_error(ret, error, EINVAL, "excessive target dimensions rejected");
	errno = 0;
	ret = target_op(fd, DRM_WILDCAT_RENDER_TARGET_CREATE, 0,
			UINT32_MAX, 2, NULL);
	error = errno;
	expect_error(ret, error, EINVAL, "overflow-shaped target rejected");

	check(!target_op(fd, DRM_WILDCAT_RENDER_TARGET_CREATE, 0,
			 127, 73, &first) && first,
	      "first odd-sized colour target created");
	check(!target_op(fd, DRM_WILDCAT_RENDER_TARGET_CREATE, 0,
			 65, 33, &second) && second && second != first,
	      "second colour target created with distinct cookie");
	check(!target_op(fd2, DRM_WILDCAT_RENDER_TARGET_CREATE, 0,
			 31, 19, &contender) && contender,
	      "second file creates its own target");

	errno = 0;
	ret = target_op(fd2, DRM_WILDCAT_RENDER_TARGET_BIND, first, 0, 0, NULL);
	error = errno;
	expect_error(ret, error, EACCES, "foreign target cookie rejected");
	check(!target_op(fd, DRM_WILDCAT_RENDER_TARGET_BIND, first, 0, 0, NULL),
	      "owner binds first target");
	if (independent) {
		bind_flags = DRM_WILDCAT_RENDER_TARGET_SHARED;
		ret = target_op(fd2, DRM_WILDCAT_RENDER_TARGET_BIND, contender, 0, 0, NULL);
		error = errno;
		expect_error(ret, error, EBUSY, "unflagged binding stays exclusive");
		check(!target_op(fd, DRM_WILDCAT_RENDER_TARGET_BIND, first, 0, 0, NULL),
		      "first file opts into sharing");
	}

	errno = 0;
	ret = target_op(fd2, DRM_WILDCAT_RENDER_TARGET_BIND, contender, 0, 0, NULL);
	error = errno;
	if (independent)
		check(!ret, "second file binds its own target beside the first");
	else
		expect_error(ret, error, EBUSY, "second file cannot replace the serialized binding");

	errno = 0;
	ret = drmIoctl(fd, DRM_IOCTL_WILDCAT_TARGET, &display);
	error = errno;
	expect_error(ret, error, EACCES, "render node cannot select display target");

	check(!drmIoctl(fd, DRM_IOCTL_WILDCAT_CLEAR, &clear) &&
	      clear.out_sequence,
	      "colour-only work queued on owned target");
	if (independent) {
		struct drm_wildcat_clear other_clear = {
			.size = sizeof(other_clear),
			.buffers = DRM_WILDCAT_CLEAR_COLOR | DRM_WILDCAT_CLEAR_DEPTH |
				   DRM_WILDCAT_CLEAR_STENCIL,
			.color = 0x00be3197, .depth = 0x77777777,
			.stencil = 0x29, .stencil_mask = 0xff,
		};

		expect_pixel(fd2, 0, 0xffffff00, 0, "new target starts cleared");
		check(!drmIoctl(fd2, DRM_IOCTL_WILDCAT_CLEAR, &other_clear) &&
		      other_clear.out_sequence, "second file clears all attachments");
		expect_pixel(fd, 0x13579b, 0xffffff00, 0,
			     "second client's clear preserves the first target");
		expect_pixel(fd2, 0xbe3197, 0x77777700, 0x29,
			     "second target retains its colour, depth and stencil");
	}
	check(!target_op(fd, DRM_WILDCAT_RENDER_TARGET_BIND, second, 0, 0, NULL),
	      "target switch drains queued work and binds second target");

	errno = 0;
	ret = target_op(fd, DRM_WILDCAT_RENDER_TARGET_DESTROY, second, 0, 0, NULL);
	error = errno;
	expect_error(ret, error, EBUSY, "bound target cannot be destroyed");
	check(!target_op(fd, DRM_WILDCAT_RENDER_TARGET_UNBIND, second, 0, 0, NULL),
	      "owner unbinds target");
	check(!target_op(fd, DRM_WILDCAT_RENDER_TARGET_DESTROY, second, 0, 0, NULL),
	      "unbound target destroyed");
	errno = 0;
	ret = target_op(fd, DRM_WILDCAT_RENDER_TARGET_BIND, second, 0, 0, NULL);
	error = errno;
	expect_error(ret, error, ENOENT, "freed target cookie rejected");

	check(!target_op(fd, DRM_WILDCAT_RENDER_TARGET_BIND, first, 0, 0, NULL),
	      "first target rebound before owner close");
	if (independent)
		check(!drmIoctl(fd, DRM_IOCTL_WILDCAT_CLEAR, &clear),
		      "first file queues work before closing");
	close(fd);
	fd = -1;
	check(!target_op(fd2, DRM_WILDCAT_RENDER_TARGET_BIND,
			 contender, 0, 0, NULL),
	      "second file can bind after the first closes");
	if (independent) {
		expect_pixel(fd2, 0xbe3197, 0x77777700, 0x29,
			     "close leaves the second target intact");
		fd = open(path, O_RDWR | O_CLOEXEC);
		check(fd >= 0 && !target_op(fd, DRM_WILDCAT_RENDER_TARGET_CREATE,
					   0, 127, 73, &first) &&
		      !target_op(fd, DRM_WILDCAT_RENDER_TARGET_BIND, first, 0, 0, NULL),
		      "a new file reuses the released extent");
		if (fd >= 0) {
			expect_pixel(fd, 0, 0xffffff00, 0, "reused extent has fresh attachments");
			close(fd);
		}
	}
	check(!target_op(fd2, DRM_WILDCAT_RENDER_TARGET_UNBIND,
			 contender, 0, 0, NULL) &&
	      !target_op(fd2, DRM_WILDCAT_RENDER_TARGET_DESTROY,
			 contender, 0, 0, NULL),
	      "second file unbinds and destroys its target");

	close(fd2);
	printf("SUMMARY: %d failure(s); render nodes used no primary/auth path\n",
	       failures);
	return failures ? 1 : 0;
}
