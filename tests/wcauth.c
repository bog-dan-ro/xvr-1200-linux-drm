// SPDX-License-Identifier: MIT
/*
 * Submission permission gate.
 *
 * Direct-rendering GL under X needs a client that is NOT the DRM master to
 * reach the engine: the X server holds master, so DRM_MASTER on the
 * submission ioctls rejects every draw with -EACCES.  Submission is therefore
 * DRM_AUTH -- the classic DRI2 permission -- which admits an authenticated
 * primary client while still excluding render nodes.
 *
 * This checks all three of those properties directly, with no X server and no
 * GL involved:
 *
 *   1. a second primary fd really is not master (the premise of the test);
 *   2. that non-master fd can WAIT and CLEAR;
 *   3. a render-node fd still cannot, and neither can it CREATE_DUMB.
 *
 * Under the old DRM_MASTER flags step 2 fails with EACCES, which is exactly
 * the regression this guards.
 *
 * Note DRM core marks any CAP_SYS_ADMIN opener authenticated "for
 * compatibility" (drivers/gpu/drm/drm_file.c), so running this as root
 * exercises the authenticated-but-not-master case without needing a second
 * process to run drmAuthMagic.  An unprivileged client would additionally
 * need the X server's drmAuthMagic handshake, which is the DDX's job.
 *
 * Build on the blade:
 *   gcc -O2 -Wall -I/usr/include/libdrm -o wcauth tests/wcauth.c -ldrm
 */
#define _GNU_SOURCE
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
	printf("  [%s] %s\n", condition ? "PASS" : "FAIL", what);
	if (!condition)
		failures++;
}

/* Returns 0 on success, else the positive errno. */
static int try_wait(int fd)
{
	struct drm_wildcat_wait req = {
		.size = sizeof(req),
		.flags = 0,
		.sequence = 0,		/* long consumed; a poll, never a stall */
		.timeout_ns = 0,
	};

	return drmIoctl(fd, DRM_IOCTL_WILDCAT_WAIT, &req) ? errno : 0;
}

static int try_clear(int fd, uint32_t color)
{
	struct drm_wildcat_clear req = {
		.size = sizeof(req),
		.buffers = DRM_WILDCAT_CLEAR_COLOR,
		.color = color,
	};

	return drmIoctl(fd, DRM_IOCTL_WILDCAT_CLEAR, &req) ? errno : 0;
}

static int try_create_dumb(int fd)
{
	struct drm_mode_create_dumb creq = {
		.width = 64, .height = 1, .bpp = 32,
	};

	if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq))
		return errno;
	struct drm_mode_destroy_dumb dreq = { .handle = creq.handle };

	drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
	return 0;
}

int main(int argc, char **argv)
{
	const char *primary = argc > 1 ? argv[1] : "/dev/dri/card0";
	const char *render = argc > 2 ? argv[2] : "/dev/dri/renderD128";
	struct drm_wildcat_get_info info = { .size = sizeof(info) };
	int fd_master, fd_client, fd_render;
	int rc;

	fd_master = open(primary, O_RDWR | O_CLOEXEC);
	if (fd_master < 0) { perror(primary); return 1; }
	/* First opener of an unused primary node becomes master. */
	if (drmSetMaster(fd_master) && errno != EINVAL && errno != EACCES)
		perror("drmSetMaster");

	if (drmIoctl(fd_master, DRM_IOCTL_WILDCAT_GET_INFO, &info)) {
		perror("GET_INFO");
		return 1;
	}
	printf("abi=%u.%u features=0x%llx\n", info.abi_major, info.abi_minor,
	       (unsigned long long)info.features);
	if (!(info.features & DRM_WILDCAT_FEATURE_SUBMIT)) {
		fprintf(stderr, "SUBMIT is not advertised; load with "
			"ucode=2 display_target=1 and a valid mode\n");
		return 1;
	}

	fd_client = open(primary, O_RDWR | O_CLOEXEC);
	if (fd_client < 0) { perror(primary); return 1; }

	printf("\n== premise: the second primary fd is not master ==\n");
	check(drmIsMaster(fd_master), "the first fd holds master");
	check(!drmIsMaster(fd_client), "the second fd does NOT hold master");

	printf("\n== an authenticated non-master client reaches the engine ==\n");
	rc = try_wait(fd_client);
	printf("  WAIT  on the non-master fd: %s\n",
	       rc ? strerror(rc) : "accepted");
	check(rc != EACCES,
	      "WAIT is not rejected for lack of master (DRM_AUTH, not DRM_MASTER)");
	rc = try_clear(fd_client, 0x00204060);
	printf("  CLEAR on the non-master fd: %s\n",
	       rc ? strerror(rc) : "accepted");
	check(rc == 0, "CLEAR from a non-master client completes");

	printf("\n== render nodes stay excluded ==\n");
	fd_render = open(render, O_RDWR | O_CLOEXEC);
	if (fd_render < 0) {
		printf("  [SKIP] %s: %s\n", render, strerror(errno));
	} else {
		rc = try_wait(fd_render);
		printf("  WAIT  on the render fd: %s\n",
		       rc ? strerror(rc) : "accepted");
		check(rc == EACCES, "WAIT is refused on a render node");
		rc = try_clear(fd_render, 0x00204060);
		printf("  CLEAR on the render fd: %s\n",
		       rc ? strerror(rc) : "accepted");
		check(rc == EACCES, "CLEAR is refused on a render node");
		rc = try_create_dumb(fd_render);
		printf("  CREATE_DUMB on the render fd: %s\n",
		       rc ? strerror(rc) : "accepted");
		check(rc != 0,
		      "CREATE_DUMB is refused on a render node (why DRI3 must "
		      "hand out a primary fd, not a render fd)");
		close(fd_render);
	}

	printf("\n== the master fd is unaffected ==\n");
	rc = try_clear(fd_master, 0x00204060);
	printf("  CLEAR on the master fd: %s\n", rc ? strerror(rc) : "accepted");
	check(rc == 0, "CLEAR from the master still completes");

	printf("\n== %s: %d failure(s) ==\n", failures ? "FAIL" : "PASS",
	       failures);
	close(fd_client);
	close(fd_master);
	return failures ? 1 : 0;
}
