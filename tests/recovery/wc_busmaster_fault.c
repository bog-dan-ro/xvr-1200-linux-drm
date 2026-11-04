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
	static uint32_t handle;
	const char *op = getenv("WC_FAULT_OP");
	unsigned long match = 0;
	const uint8_t command[2] = { 2, 0 };
	int config, ret;

	if (!real_ioctl)
		real_ioctl = dlsym(RTLD_NEXT, "drmIoctl");
	if (!real_ioctl)
		_exit(125);
	if (request == DRM_IOCTL_MODE_CREATE_DUMB) {
		ret = real_ioctl(fd, request, arg);
		if (!ret)
			handle = ((struct drm_mode_create_dumb *)arg)->handle;
		return ret;
	}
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
		/* Small CLEAR/FILL requests can use PIO and do not need PCI bus
		 * mastering. Make their loss notification real with a bounded
		 * upload to the already established scanout before returning. */
		if (request != DRM_IOCTL_WILDCAT_2D_UPLOAD) {
			uint32_t pixel = 0;
			struct drm_wildcat_2d_upload upload = {
				.handle = handle, .w = 1, .h = 1,
				.src_pitch = 4, .pixels = (uintptr_t)&pixel,
			};

			ret = real_ioctl(fd, DRM_IOCTL_WILDCAT_2D_UPLOAD, &upload);
			if (ret)
				return ret;
		}
	}
	return real_ioctl(fd, request, arg);
}
