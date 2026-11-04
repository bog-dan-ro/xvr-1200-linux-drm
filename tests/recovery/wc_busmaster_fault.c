// SPDX-License-Identifier: MIT
/* LD_PRELOAD lab helper: disable bus mastering at the first engine ioctl,
 * after KMS setup and user BAR mappings exist. Never use in ordinary gates.
 * cc -shared -fPIC -O2 -Wall -Wextra -I/usr/include/libdrm \
 *    -o wc_busmaster_fault.so wc_busmaster_fault.c -ldl
 * WC_FAULT_OP=2d|upload|submit LD_PRELOAD=... <BAR oracle>
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <xf86drm.h>
#include "../../wildcat_drm.h"

int drmIoctl(int fd, unsigned long request, void *arg)
{
	static int (*real_ioctl)(int, unsigned long, void *);
	static int injected;
	const char *op = getenv("WC_FAULT_OP");
	unsigned long match = 0;
	const uint8_t command[2] = { 2, 0 };
	int config;

	if (!real_ioctl)
		real_ioctl = dlsym(RTLD_NEXT, "drmIoctl");
	if (!real_ioctl)
		_exit(125);
	if (op && !strcmp(op, "2d"))
		match = DRM_IOCTL_WILDCAT_2D;
	else if (op && !strcmp(op, "upload"))
		match = DRM_IOCTL_WILDCAT_2D_UPLOAD;
	else if (op && !strcmp(op, "submit"))
		match = DRM_IOCTL_WILDCAT_SUBMIT;
	if (!injected && match && request == match) {
		config = open("/sys/bus/pci/devices/0003:00:02.0/config",
			      O_WRONLY | O_CLOEXEC);
		if (config < 0 || pwrite(config, command, sizeof(command), 4) != 2)
			_exit(125);
		close(config);
		injected = 1;
		fputs("FAULT: bus mastering disabled before engine ioctl\n", stderr);
	}
	return real_ioctl(fd, request, arg);
}
