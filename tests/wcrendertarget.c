// SPDX-License-Identifier: MIT
/* ABI 1.57 render-node target ownership and serialization regression. */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <xf86drm.h>

#include "../wildcat_drm.h"

static int failures;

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
	      "GET_INFO advertises serialized render targets");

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

	errno = 0;
	ret = drmIoctl(fd2, DRM_IOCTL_WILDCAT_RENDER_TARGET, &(struct drm_wildcat_render_target) {
		.size = sizeof(struct drm_wildcat_render_target),
		.op = DRM_WILDCAT_RENDER_TARGET_BIND,
		.cookie = contender,
	});
	error = errno;
	expect_error(ret, error, EBUSY, "second file cannot steal private VRAM");

	errno = 0;
	ret = drmIoctl(fd, DRM_IOCTL_WILDCAT_TARGET, &display);
	error = errno;
	expect_error(ret, error, EACCES, "render node cannot select display target");

	check(!drmIoctl(fd, DRM_IOCTL_WILDCAT_CLEAR, &clear) &&
	      clear.out_sequence,
	      "colour-only work queued on owned target");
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
	close(fd);
	fd = -1;
	check(!target_op(fd2, DRM_WILDCAT_RENDER_TARGET_BIND,
			 contender, 0, 0, NULL),
	      "close releases a bound target for the second file");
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
