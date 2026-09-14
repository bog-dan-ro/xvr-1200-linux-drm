// SPDX-License-Identifier: MIT
/* Small, X-independent hardware staging probe for the typed accumulation ABI. */
#define _DEFAULT_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <xf86drm.h>

#include "../../wildcat_drm.h"

#define STATE_PATH "/sys/kernel/debug/dri/0/wildcat_state"
#define ACCUM_COOKIE 0x0a10c1eau

_Static_assert(sizeof(struct drm_wildcat_accum) == 64,
	       "accumulation ioctl ABI size changed");

struct accum_counts {
	unsigned clear;
	unsigned load;
	unsigned accum;
	unsigned ret;
	unsigned mult;
	unsigned add;
	unsigned failures;
};

static int read_counts(struct accum_counts *counts, char *state, size_t size)
{
	FILE *file;
	char *line;
	size_t used;

	file = fopen(STATE_PATH, "r");
	if (!file)
		return -1;
	used = fread(state, 1, size - 1, file);
	if (ferror(file)) {
		fclose(file);
		return -1;
	}
	state[used] = '\0';
	fclose(file);
	line = strstr(state, "accum_ops");
	if (!line)
		return -1;
	return sscanf(line,
		      "accum_ops clear %u, load %u, accum %u, return %u, "
		      "mult %u, add %u; failures %u",
		      &counts->clear, &counts->load, &counts->accum,
		      &counts->ret, &counts->mult, &counts->add,
		      &counts->failures) == 7 ? 0 : -1;
}

static int submit(int fd, unsigned int op, float factor,
		  unsigned int width, unsigned int height)
{
	struct drm_wildcat_accum request = {
		.size = sizeof(request),
		.op = op,
		.width = width,
		.height = height,
		.context_cookie = ACCUM_COOKIE,
	};
	int ret;

	if (op == DRM_WILDCAT_ACCUM_CLEAR) {
		request.clear_red = 4096;
		request.clear_green = -8192;
		request.clear_blue = 16384;
		request.clear_alpha = 24575;
	} else {
		memcpy(&request.factor_bits, &factor, sizeof(factor));
	}
	if (op == DRM_WILDCAT_ACCUM_RETURN)
		request.color_mask = 0xffffffffu;
	printf("stage op=%u rect=%ux%u+0+0 begin\n", op, width, height);
	errno = 0;
	ret = drmIoctl(fd, DRM_IOCTL_WILDCAT_ACCUM, &request);
	printf("stage op=%u ret=%d errno=%d (%s) sequence=%llu\n", op, ret,
	       errno, errno ? strerror(errno) : "-",
	       (unsigned long long)request.out_sequence);
	return ret;
}

static int release(int fd)
{
	struct drm_wildcat_accum request = {
		.size = sizeof(request),
		.flags = DRM_WILDCAT_ACCUM_RELEASE,
		.context_cookie = ACCUM_COOKIE,
	};

	return drmIoctl(fd, DRM_IOCTL_WILDCAT_ACCUM, &request);
}

int main(int argc, char **argv)
{
	struct accum_counts before, after, delta, expected = { 0 };
	char state[16384];
	unsigned int width = 1, height = 1, selected_op;
	float factor = 0.0f;
	int fd, ret = 1;

	setvbuf(stdout, NULL, _IONBF, 0);
	if (argc < 2) {
		fprintf(stderr,
			"usage: %s clear|load|accum|return|mult|add [width height]\n",
			argv[0]);
		return 2;
	}
	if (!strcmp(argv[1], "clear")) {
		selected_op = DRM_WILDCAT_ACCUM_CLEAR;
	} else if (!strcmp(argv[1], "load")) {
		selected_op = DRM_WILDCAT_ACCUM_LOAD;
		factor = 0.5f * 0.50194544f;
	} else if (!strcmp(argv[1], "accum")) {
		selected_op = DRM_WILDCAT_ACCUM_ACCUM;
		factor = 0.25f * 0.50194544f;
	} else if (!strcmp(argv[1], "return")) {
		selected_op = DRM_WILDCAT_ACCUM_RETURN;
		factor = 1.0f * 1.9922483f;
	} else if (!strcmp(argv[1], "mult")) {
		selected_op = DRM_WILDCAT_ACCUM_MULT;
		factor = 0.5f;
	} else if (!strcmp(argv[1], "add")) {
		selected_op = DRM_WILDCAT_ACCUM_ADD;
		factor = 0.1f * 127.99609f;
	} else {
		fprintf(stderr, "unknown operation: %s\n", argv[1]);
		return 2;
	}
	if (argc == 4) {
		width = (unsigned int)strtoul(argv[2], NULL, 0);
		height = (unsigned int)strtoul(argv[3], NULL, 0);
	}
	if (!width || !height) {
		fprintf(stderr, "width and height must be nonzero\n");
		return 2;
	}
	if (read_counts(&before, state, sizeof(state))) {
		perror("read " STATE_PATH);
		return 1;
	}
	fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		perror("open /dev/dri/card0");
		return 1;
	}
	if (submit(fd, DRM_WILDCAT_ACCUM_CLEAR, 0.0f, width, height))
		goto out;
	if (selected_op != DRM_WILDCAT_ACCUM_CLEAR &&
	    submit(fd, selected_op, factor, width, height))
		goto out;
	if (read_counts(&after, state, sizeof(state)))
		goto out;
	delta.clear = after.clear - before.clear;
	delta.load = after.load - before.load;
	delta.accum = after.accum - before.accum;
	delta.ret = after.ret - before.ret;
	delta.mult = after.mult - before.mult;
	delta.add = after.add - before.add;
	delta.failures = after.failures - before.failures;
	expected.clear = 1;
	if (selected_op == DRM_WILDCAT_ACCUM_LOAD)
		expected.load = 1;
	else if (selected_op == DRM_WILDCAT_ACCUM_ACCUM)
		expected.accum = 1;
	else if (selected_op == DRM_WILDCAT_ACCUM_RETURN)
		expected.ret = 1;
	else if (selected_op == DRM_WILDCAT_ACCUM_MULT)
		expected.mult = 1;
	else if (selected_op == DRM_WILDCAT_ACCUM_ADD)
		expected.add = 1;
	printf("delta clear=%u load=%u accum=%u return=%u mult=%u add=%u "
	       "failures=%u owner=%s\n", delta.clear, delta.load,
	       delta.accum, delta.ret, delta.mult, delta.add, delta.failures,
	       strstr(state, "accum_owner       held\n") ? "held" : "wrong");
	if (memcmp(&delta, &expected, sizeof(delta)) ||
	    !strstr(state, "accum_owner       held\n"))
		goto out;
	ret = 0;
out:
	if (release(fd) && !ret)
		ret = 1;
	close(fd);
	if (read_counts(&after, state, sizeof(state)) ||
	    !strstr(state, "accum_owner       none\n"))
		ret = 1;
	printf("== %s: raw accumulation %s stage ==\n", ret ? "FAIL" : "PASS",
	       argv[1]);
	return ret;
}
