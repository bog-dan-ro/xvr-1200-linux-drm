// SPDX-License-Identifier: MIT
/* Master-owned X11 permissions: no raw BAR mappings or guessed addresses. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <xf86drm.h>
#include "../wildcat_drm.h"

static int failures;

static void check(int ok, const char *name)
{
	printf("%s %s\n", ok ? "PASS" : "FAIL", name);
	failures += !ok;
}

static int control(int fd, unsigned op, unsigned target, unsigned cookie,
		   unsigned *out)
{
	struct drm_wildcat_x11 req = {
		.size = sizeof(req), .op = op, .client_fd = target, .cookie = cookie,
	};
	int ret = drmIoctl(fd, DRM_IOCTL_WILDCAT_X11, &req);

	if (!ret && out)
		*out = op == DRM_WILDCAT_X11_REGISTER ? req.cookie : req.flags;
	return ret;
}

static int buffering(int fd, int enable)
{
	struct drm_wildcat_submit req = {
		.size = sizeof(req), .op = DRM_WILDCAT_SUBMIT_DOUBLE_BUFFER,
		.flags = enable ? DRM_WILDCAT_DOUBLE_BUFFER_ENABLE : 0,
	};

	return drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &req);
}

int main(void)
{
	int master = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
	int client = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
	int other = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
	int plain = open("/dev/null", O_RDONLY | O_CLOEXEC);
	unsigned cookie = 0, flags = 0;
	drm_magic_t magic;
	struct drm_wildcat_submit front = {
		.size = sizeof(front), .op = DRM_WILDCAT_SUBMIT_DRAW,
		.flags = DRM_WILDCAT_SUBMIT_X11_FRONT,
	};

	if (master < 0 || client < 0 || other < 0 || plain < 0 ||
	    drmSetMaster(master)) {
		perror("requires an idle DRM master (X/compositor down)");
		return 2;
	}
	if (drmGetMagic(client, &magic) || drmAuthMagic(master, magic) ||
	    drmGetMagic(other, &magic) || drmAuthMagic(master, magic))
		return 2;
	check(!control(master, DRM_WILDCAT_X11_REGISTER, client, 0, &cookie) && cookie,
	      "master registers its own client fd");
	check(control(master, DRM_WILDCAT_X11_REGISTER, plain, 0, NULL) == -1 &&
	      errno == EINVAL, "non-DRM fd rejected");
	check(control(client, DRM_WILDCAT_X11_GRANT, 0, cookie, NULL) == -1 &&
	      errno == EACCES, "renderer cannot grant itself fullscreen");
	check(buffering(client, 1) == -1 && errno == EACCES,
	      "registered renderer cannot claim ungranted display");
	check(control(other, DRM_WILDCAT_X11_QUERY, 0, cookie, NULL) == -1 &&
	      errno == EACCES, "non-master cannot query another file");
	check(drmIoctl(client, DRM_IOCTL_WILDCAT_SUBMIT, &front) == -1 &&
	      errno == EACCES, "renderer cannot select X's IMAGE0 draw flag");
	check(!control(master, DRM_WILDCAT_X11_GRANT, 0, cookie, NULL),
	      "master grants fullscreen permission");
	check(!buffering(client, 1), "granted renderer acquires exclusive buffering");
	check(!control(client, DRM_WILDCAT_X11_QUERY, 0, 0, &flags) &&
	      flags == (DRM_WILDCAT_X11_REGISTERED | DRM_WILDCAT_X11_GRANTED |
			DRM_WILDCAT_X11_EXCLUSIVE), "self query reports actual owner");
	check(!control(master, DRM_WILDCAT_X11_REVOKE, 0, cookie, NULL),
	      "master revokes exclusive buffering");
	check(!control(client, DRM_WILDCAT_X11_QUERY, 0, 0, &flags) &&
	      flags == DRM_WILDCAT_X11_REGISTERED, "revoke removes permission and owner");
	check(!control(master, DRM_WILDCAT_X11_GRANT, 0, cookie, NULL) &&
	      !buffering(client, 1), "renderer reacquires after a new grant");
	check(!drmDropMaster(master), "master drops display");
	check(!control(client, DRM_WILDCAT_X11_QUERY, 0, 0, &flags) &&
	      flags == DRM_WILDCAT_X11_REGISTERED, "master loss revokes permission and owner");
	check(!drmSetMaster(master), "master reacquired for stale-cookie check");
	check(control(master, DRM_WILDCAT_X11_GRANT, 0, cookie, NULL) == -1 &&
	      errno == ENOENT, "old master cookie cannot revive a revoked connection");
	close(client);
	close(other);
	close(plain);
	close(master);
	printf("== %s: %d failure(s) ==\n", failures ? "FAIL" : "PASS", failures);
	return !!failures;
}
