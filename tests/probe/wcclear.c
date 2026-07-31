// SPDX-License-Identifier: MIT
/*
 * Diagnostic: issue one DRM_IOCTL_WILDCAT_CLEAR against the CURRENT mode,
 * without modesetting anything.
 *
 * Written to isolate the "wc3ddepth corrupts the display until reboot" bug: if
 * a 3D clear at the live geometry restores the 2D path, then the corruption is
 * stale per-operation raster state that 2D inherits rather than establishes.
 *
 * Usage: wcclear [/dev/dri/card0] [color_xrgb]
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>

#include <xf86drm.h>

#include "../../wildcat_drm.h"

int main(int argc, char **argv)
{
	const char *node = argc > 1 ? argv[1] : "/dev/dri/card0";
	uint32_t color = argc > 2 ? (uint32_t)strtoul(argv[2], NULL, 0) : 0x00204060;
	struct drm_wildcat_clear req = {
		.size = sizeof(req),
		.buffers = DRM_WILDCAT_CLEAR_COLOR,
		.color = color,
	};
	int fd = open(node, O_RDWR | O_CLOEXEC);

	if (fd < 0) {
		perror(node);
		return 1;
	}
	if (ioctl(fd, DRM_IOCTL_WILDCAT_CLEAR, &req)) {
		fprintf(stderr, "CLEAR failed: %s\n", strerror(errno));
		close(fd);
		return 1;
	}
	printf("CLEAR color %06x ok, sequence=%llu\n", color,
	       (unsigned long long)req.out_sequence);
	close(fd);
	return 0;
}
