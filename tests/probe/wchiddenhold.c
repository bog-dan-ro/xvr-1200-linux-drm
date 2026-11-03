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
 * The --exclusive arm holds presentation from another DRM file for the occlusion
 * competing-client witness (docs/12-buffers-and-presentation.md section 12.10.5).
 * The --target arm checks that a second file cannot clear the first file's
 * private pbuffer reservation or issue the legacy display clear while that
 * target is active; it releases the target before returning.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <xf86drm.h>

#include "../../wildcat_drm.h"

#define MAX_HOLDERS 64

static int request(int fd, int enable, int hidden)
{
	struct drm_wildcat_submit submit = {
		.size = sizeof(submit),
		.op = DRM_WILDCAT_SUBMIT_DOUBLE_BUFFER,
		.flags = enable ? DRM_WILDCAT_DOUBLE_BUFFER_ENABLE |
			(hidden ? DRM_WILDCAT_DOUBLE_BUFFER_HIDDEN : 0) : 0,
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

static int target_request(int fd, int offscreen)
{
	struct drm_wildcat_target target = {
		.size = sizeof(target),
		.op = offscreen ? DRM_WILDCAT_TARGET_OFFSCREEN :
			DRM_WILDCAT_TARGET_DISPLAY,
		.width = offscreen ? 128 : 0,
		.height = offscreen ? 128 : 0,
	};

	return drmIoctl(fd, DRM_IOCTL_WILDCAT_TARGET, &target);
}

int main(int argc, char **argv)
{
	int fds[MAX_HOLDERS];
	int count = 0, i, acquired = 0, result = 0;
	int accum_mode = argc == 2 && !strcmp(argv[1], "--accum");
	int exclusive_mode = argc == 2 && !strcmp(argv[1], "--exclusive");
	int target_mode = argc == 2 && !strcmp(argv[1], "--target");
	char input;

	if (argc != 2 || (!accum_mode && !exclusive_mode && !target_mode &&
	    (sscanf(argv[1], "%d", &count) != 1 ||
	     count < 1 || count > MAX_HOLDERS))) {
		fprintf(stderr, "usage: %s <1..64|--accum|--exclusive|--target>\n",
			argv[0]);
		return 2;
	}
	if (target_mode) {
		struct drm_wildcat_clear clear = {
			.size = sizeof(clear),
			.buffers = DRM_WILDCAT_CLEAR_COLOR,
			.color = 0xff204060,
		};
		struct drm_wildcat_submit legacy_clear = {
			.size = sizeof(legacy_clear),
			.op = DRM_WILDCAT_SUBMIT_CLEAR,
			.clear_color = 0x00204060,
		};
		int contender;

		fds[0] = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
		if (fds[0] < 0 || target_request(fds[0], 1)) {
			fprintf(stderr, "private target owner: %s\n",
				strerror(errno));
			if (fds[0] >= 0)
				close(fds[0]);
			return 1;
		}
		contender = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
		if (contender < 0 ||
		    drmIoctl(contender, DRM_IOCTL_WILDCAT_CLEAR, &clear) != -1 ||
		    errno != EBUSY) {
			fprintf(stderr, "competing private CLEAR was not denied: %s\n",
				strerror(errno));
			result = 1;
		} else {
			puts("PASS competing private CLEAR denied EBUSY");
		}
		if (contender >= 0 &&
		    (drmIoctl(contender, DRM_IOCTL_WILDCAT_SUBMIT,
			      &legacy_clear) != -1 || errno != EBUSY)) {
			fprintf(stderr, "private-target legacy CLEAR was not denied: %s\n",
				strerror(errno));
			result = 1;
		} else if (contender >= 0) {
			puts("PASS private-target legacy CLEAR denied EBUSY");
		}
		if (contender >= 0)
			close(contender);
		if (target_request(fds[0], 0)) {
			fprintf(stderr, "private target release: %s\n",
				strerror(errno));
			result = 1;
		}
		close(fds[0]);
		return result;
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
	if (exclusive_mode) {
		struct drm_wildcat_copy copy = {
			.size = sizeof(copy),
			.src_x = 0, .src_y = 0,
			.dst_x = 1, .dst_y = 0,
			.width = 1, .height = 1,
		};
		struct drm_wildcat_submit legacy_clear = {
			.size = sizeof(legacy_clear),
			.op = DRM_WILDCAT_SUBMIT_CLEAR,
			.clear_color = 0x00ff00,
		};
		struct drm_wildcat_target target = {
			.size = sizeof(target),
			.op = DRM_WILDCAT_TARGET_DISPLAY,
		};
		int contender;

		fds[0] = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
		if (fds[0] < 0 || request(fds[0], 1, 0)) {
			fprintf(stderr, "exclusive owner: %s\n", strerror(errno));
			if (fds[0] >= 0)
				close(fds[0]);
			return 1;
		}
		contender = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
		if (contender < 0 ||
		    request(contender, 1, 1) != -1 || errno != EBUSY) {
			fprintf(stderr, "competing hidden claim was not denied: %s\n",
				strerror(errno));
			result = 1;
		} else {
			puts("PASS competing hidden claim denied EBUSY");
		}
		if (contender >= 0 &&
		    (drmIoctl(contender, DRM_IOCTL_WILDCAT_COPY, &copy) != -1 ||
		     errno != EBUSY)) {
			fprintf(stderr, "competing COPY was not denied: %s\n",
				strerror(errno));
			result = 1;
		} else if (contender >= 0) {
			puts("PASS competing COPY denied EBUSY");
		}
		if (contender >= 0 &&
		    (drmIoctl(contender, DRM_IOCTL_WILDCAT_SUBMIT,
			      &legacy_clear) != -1 || errno != EBUSY)) {
			fprintf(stderr, "competing legacy CLEAR was not denied: %s\n",
				strerror(errno));
			result = 1;
		} else if (contender >= 0) {
			puts("PASS competing legacy CLEAR denied EBUSY");
		}
		if (contender >= 0 &&
		    (drmIoctl(contender, DRM_IOCTL_WILDCAT_TARGET,
			      &target) != -1 || errno != EBUSY)) {
			fprintf(stderr, "competing TARGET was not denied: %s\n",
				strerror(errno));
			result = 1;
		} else if (contender >= 0) {
			puts("PASS competing TARGET denied EBUSY");
		}
		if (contender >= 0)
			close(contender);
		printf("READY exclusive owner=1\n");
		fflush(stdout);
		while (read(STDIN_FILENO, &input, 1) < 0 && errno == EINTR)
			;
		if (request(fds[0], 0, 0)) {
			fprintf(stderr, "exclusive release: %s\n", strerror(errno));
			result = 1;
		}
		close(fds[0]);
		return result;
	}
	for (i = 0; i < count; i++) {
		fds[i] = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
		if (fds[i] < 0 || request(fds[i], 1, 1)) {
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
		if (request(fds[i], 0, 1)) {
			fprintf(stderr, "hidden release %d: %s\n", i + 1,
				strerror(errno));
			result = 1;
		}
		close(fds[i]);
	}
	return result;
}
