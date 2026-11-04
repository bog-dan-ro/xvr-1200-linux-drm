// SPDX-License-Identifier: MIT
/* Device loss must exit before touching even a PROT_NONE fake aperture. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

static const char *report = "wedged 0\nrecovering 0\nrecovery_attempts 0\n";

static FILE *health_file(const char *path, const char *mode)
{
	(void)path;
	(void)mode;
	if (!report) {
		errno = ENOENT;
		return NULL;
	}
	return fmemopen((void *)report, strlen(report), "r");
}

#define fopen health_file
#include "../wildcat_bar_guard.h"
#undef fopen

static volatile unsigned char *aperture;

static void fault_case(unsigned int which)
{
	wc_bar_check();
	switch (which) {
	case 0:
		errno = EIO;
		wc_bar_ioctl_result(-1);
		break;
	case 1:
		errno = ETIMEDOUT;
		wc_bar_ioctl_result(-1);
		break;
	case 2:
		report = "wedged 1\nrecovering 0\nrecovery_attempts 0\n";
		break;
	case 3:
		report = "wedged 0\nrecovering 1\nrecovery_attempts 0\n";
		break;
	case 4:
		report = "wedged 0\nrecovering 0\nrecovery_attempts 1\n";
		break;
	case 5:
		report = NULL;
		break;
	default:
		report = "unknown report\n";
	}
	wc_bar_check();
	(void)*aperture;
	_exit(2);
}

int main(void)
{
	unsigned int i;
	int status;
	pid_t child;

	aperture = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS,
			-1, 0);
	if (aperture == MAP_FAILED)
		return 1;
	for (i = 0; i < 7; i++) {
		fflush(NULL);
		child = fork();
		if (child < 0)
			return 1;
		if (!child)
			fault_case(i);
		if (waitpid(child, &status, 0) != child ||
		    !WIFEXITED(status) || WEXITSTATUS(status) != EXIT_FAILURE) {
			fprintf(stderr, "FAIL: guard case %u reached the aperture\n", i);
			return 1;
		}
	}
	errno = EINVAL;
	if (wc_bar_ioctl_result(-1) != -1 || errno != EINVAL)
		return 1;
	errno = EBUSY;
	wc_bar_check();
	if (errno != EBUSY)
		return 1;
	munmap((void *)aperture, 4096);
	puts("PASS: 7 device-loss cases stop before BAR access; validation errno preserved");
	return 0;
}
