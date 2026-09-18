// SPDX-License-Identifier: MIT
/*
 * Pin the pre-allocation Wildcat render-node trust boundary.
 *
 * GET_INFO is deliberately render-safe.  KMS discovery, dumb allocation and
 * native submission must remain unavailable through a render fd; a future
 * file-owned GEM/target ABI is added beside these checks, never by weakening
 * them.  This test does not open the primary node or use DRM authentication.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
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
	drmModeRes *resources;
	int fd, ret, error;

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
	    info.abi_major == DRM_WILDCAT_ABI_MAJOR)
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

	errno = 0;
	ret = drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &submit);
	error = errno;
	expect_denied(ret, error, "native submission");

	close(fd);
	printf("SUMMARY: %d failure(s); no primary node or authentication used\n",
	       failures);
	return failures ? 1 : 0;
}
