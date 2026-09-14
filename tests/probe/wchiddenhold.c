// SPDX-License-Identifier: MIT
/* Hold independent DRM files in the ABI 1.55 hidden-draw table.
 *
 * This is a bounded resource-exhaustion fixture, not a rendering client.
 * It keeps count authenticated primary-node files open until stdin closes,
 * then explicitly releases each request before closing the files.  The
 * kernel's postclose path also covers an interrupted fixture.
 *
 * Build on the Blade: cc -O2 -Wall -Wextra -Werror -I/usr/include/libdrm \
 *     -o wchiddenhold wchiddenhold.c -ldrm
 * Run with a dedicated X desktop: wchiddenhold 8 < control.fifo
 * The --accum arm holds a different DRM file's accumulation ownership so
 * a windowed client's hidden acquisition deterministically gets EBUSY.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <xf86drm.h>

#include "../../wildcat_drm.h"

#define MAX_HOLDERS 8

static int request(int fd, int enable)
{
	struct drm_wildcat_submit submit = {
		.size = sizeof(submit),
		.op = DRM_WILDCAT_SUBMIT_DOUBLE_BUFFER,
		.flags = enable ? DRM_WILDCAT_DOUBLE_BUFFER_ENABLE |
			DRM_WILDCAT_DOUBLE_BUFFER_HIDDEN : 0,
	};

	return drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &submit);
}

static int accum_request(int fd, int release)
{
	struct drm_wildcat_accum accum = {
		.size = sizeof(accum),
		.op = DRM_WILDCAT_ACCUM_CLEAR,
		.flags = release ? DRM_WILDCAT_ACCUM_RELEASE : 0,
		.width = release ? 0 : 128,
		.height = release ? 0 : 128,
		.context_cookie = 0xc1000001,
	};

	return drmIoctl(fd, DRM_IOCTL_WILDCAT_ACCUM, &accum);
}

int main(int argc, char **argv)
{
	int fds[MAX_HOLDERS];
	int count = 0, i, acquired = 0, result = 0;
	int accum_mode = argc == 2 && !strcmp(argv[1], "--accum");
	char input;

	if (argc != 2 || (!accum_mode &&
	    (sscanf(argv[1], "%d", &count) != 1 ||
	     count < 1 || count > MAX_HOLDERS))) {
		fprintf(stderr, "usage: %s <1..8|--accum>\n", argv[0]);
		return 2;
	}
	if (accum_mode) {
		fds[0] = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
		if (fds[0] < 0 || accum_request(fds[0], 0)) {
			fprintf(stderr, "accum owner: %s\n", strerror(errno));
			if (fds[0] >= 0)
				close(fds[0]);
			return 1;
		}
		printf("READY accum owner=1\n");
		fflush(stdout);
		while (read(STDIN_FILENO, &input, 1) < 0 && errno == EINTR)
			;
		if (accum_request(fds[0], 1)) {
			fprintf(stderr, "accum release: %s\n", strerror(errno));
			result = 1;
		}
		close(fds[0]);
		return result;
	}
	for (i = 0; i < count; i++) {
		fds[i] = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
		if (fds[i] < 0 || request(fds[i], 1)) {
			fprintf(stderr, "hidden holder %d: %s\n", i + 1,
				strerror(errno));
			if (fds[i] >= 0)
				close(fds[i]);
			result = 1;
			goto release;
		}
		acquired++;
	}
	printf("READY hidden holders=%d\n", acquired);
	fflush(stdout);
	while (read(STDIN_FILENO, &input, 1) < 0 && errno == EINTR)
		;

release:
	for (i = acquired - 1; i >= 0; i--) {
		if (request(fds[i], 0)) {
			fprintf(stderr, "hidden release %d: %s\n", i + 1,
				strerror(errno));
			result = 1;
		}
		close(fds[i]);
	}
	return result;
}
