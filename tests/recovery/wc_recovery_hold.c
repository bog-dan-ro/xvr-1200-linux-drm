// SPDX-License-Identifier: MIT
/* Hold one texture allocation while another client induces a DMA wedge.
 * Build on Blade: cc -O2 -Wall -Wextra -I/usr/include/libdrm \
 *   -o wc_recovery_hold wc_recovery_hold.c -ldrm
 * Run on an otherwise idle card; press Enter to release and close. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>
#include <xf86drm.h>
#include "../../wildcat_drm.h"

int main(void)
{
	struct drm_wildcat_texture texture = {
		.size = sizeof(texture),
		.op = DRM_WILDCAT_TEX_ALLOC,
		.target = DRM_WILDCAT_TEX_TARGET_2D,
		.format = DRM_WILDCAT_TEX_FORMAT_RGBA8,
		.width = 16, .height = 16, .depth = 1,
	};
	int fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
	char release;

	if (fd < 0 || drmIoctl(fd, DRM_IOCTL_WILDCAT_TEXTURE, &texture)) {
		perror("texture allocation");
		if (fd >= 0)
			close(fd);
		return 1;
	}
	/* Let the other test client establish its scanout. */
	if (drmDropMaster(fd)) {
		perror("drop master");
		close(fd);
		return 1;
	}
	printf("READY texture address=%08x blocks=%u; Enter releases it\n",
	       texture.address, texture.blocks);
	fflush(stdout);
	while (read(STDIN_FILENO, &release, 1) < 0 && errno == EINTR)
		;
	/* postclose owns the release even while the device is wedged. */
	close(fd);
	puts("CLOSED texture owner");
	return 0;
}
