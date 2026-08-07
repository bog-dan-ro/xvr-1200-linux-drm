// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "../wildcat_drm.h"

_Static_assert(sizeof(struct drm_wildcat_get_info) == 80,
	       "unexpected Wildcat UAPI layout");

int main(int argc, char **argv)
{
	const char *path = argc > 1 ? argv[1] : "/dev/dri/card0";
	struct drm_wildcat_get_info info = {
		.size = sizeof(info),
	};
	int fd;

	fd = open(path, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		fprintf(stderr, "open %s: %s\n", path, strerror(errno));
		return 1;
	}
	if (ioctl(fd, DRM_IOCTL_WILDCAT_GET_INFO, &info) < 0) {
		fprintf(stderr, "WILDCAT_GET_INFO: %s\n", strerror(errno));
		close(fd);
		return 1;
	}
	close(fd);

	printf("abi=%u.%u pci=%04x subsystem=%04x:%04x cougars=%u "
	       "firmware=%u version=0x%x resident=%u/%u features=0x%" PRIx64
	       " vram=%" PRIu64 " maxtex=%u texpool=%" PRIu64 "\n",
	       info.abi_major, info.abi_minor, info.pci_device_id,
	       info.pci_subsystem_vendor, info.pci_subsystem_device,
	       info.num_cougars, info.firmware_mode, info.firmware_version,
	       info.resident_group_a, info.resident_group_b,
	       (uint64_t)info.features, (uint64_t)info.vram_bytes,
	       info.max_texture_bytes, (uint64_t)info.tex_pool_bytes);

	return info.abi_major == DRM_WILDCAT_ABI_MAJOR ? 0 : 2;
}
