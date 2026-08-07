// SPDX-License-Identifier: MIT
/*
 * Can an authenticated NON-MASTER client reach the scanout buffer object?
 *
 * That is the gate for backing a DRI3 colour buffer with the scanout (option A
 * step 2).  A GL client under X is exactly this: authenticated, not master.
 *
 * ANSWER: no.  drm_mode_getfb() hands out the GEM handle only to the current
 * master OR to CAP_SYS_ADMIN, so the scanout BO cannot be reached this way and
 * step 2 needs either new uAPI or an export routed through X.
 *
 * ⚠ Run it with DROP_PRIV=1.  As root the answer is the opposite and WRONG:
 * root has CAP_SYS_ADMIN, drmModeGetFB returns a handle, and prime export
 * succeeds -- a false positive that says "no new uAPI needed".  Every probe on
 * this box runs as root, so this one drops to uid 65534 after opening the node
 * (the capability is checked at ioctl time, not at open time).
 *
 * Build and run on the blade, with X holding master:
 *   cc -O2 -Wall -Wextra -o wcscanoutbo wcscanoutbo.c \
 *      $(pkg-config --cflags --libs libdrm)
 *   DROP_PRIV=1 ./wcscanoutbo
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/types.h>
#include <stdlib.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

int main(int argc, char **argv)
{
	const char *path = argc > 1 ? argv[1] : "/dev/dri/card0";
	int fd = open(path, O_RDWR | O_CLOEXEC);
	drmModeRes *res;
	uint32_t fb_id = 0;
	drmModeFB *fb;
	int prime_fd = -1;

	if (fd < 0) { perror(path); return 1; }
	printf("master? %s\n", drmSetMaster(fd) == 0 ? "yes (took it)" :
	       "no (good - this is the GLX client's situation)");

	/* Drop root AFTER opening the node: drm_mode_getfb hands out the GEM
	 * handle to current-master OR CAP_SYS_ADMIN, and the capability is
	 * checked at ioctl time.  A real GL client is neither. */
	if (getenv("DROP_PRIV")) {
		if (setresgid(65534, 65534, 65534) || setresuid(65534, 65534, 65534)) {
			perror("setres[ug]id");
			return 1;
		}
		printf("dropped to uid=%d (no CAP_SYS_ADMIN)\n", (int)getuid());
	}

	res = drmModeGetResources(fd);
	if (!res) { perror("drmModeGetResources"); return 1; }
	for (int i = 0; i < res->count_crtcs && !fb_id; i++) {
		drmModeCrtc *c = drmModeGetCrtc(fd, res->crtcs[i]);
		if (c) {
			if (c->mode_valid && c->buffer_id) fb_id = c->buffer_id;
			drmModeFreeCrtc(c);
		}
	}
	drmModeFreeResources(res);
	printf("scanout fb_id = %u\n", fb_id);
	if (!fb_id) { fprintf(stderr, "no active fb\n"); return 1; }

	fb = drmModeGetFB(fd, fb_id);
	if (!fb) {
		printf("drmModeGetFB: FAILED (%s)\n", strerror(errno));
		return 1;
	}
	printf("drmModeGetFB: %ux%u pitch=%u bpp=%u handle=%u\n",
	       fb->width, fb->height, fb->pitch, fb->bpp, fb->handle);
	if (!fb->handle) {
		printf("VERDICT: no GEM handle (kernel withholds it from "
		       "non-master) -- new uAPI needed\n");
		return 2;
	}
	if (drmPrimeHandleToFD(fd, fb->handle, DRM_CLOEXEC | DRM_RDWR,
			       &prime_fd)) {
		printf("drmPrimeHandleToFD: FAILED (%s)\n", strerror(errno));
		return 3;
	}
	printf("prime fd = %d\n", prime_fd);
	printf("VERDICT: the scanout BO IS reachable without new uAPI\n");
	return 0;
}
