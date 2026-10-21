// SPDX-License-Identifier: MIT
/* Direct ABI 1.99 hardware mipmap probe.  No framebuffer or GL state needed. */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "../../wildcat_drm.h"

static int transfer(int fd, struct drm_wildcat_texture *t, uint32_t op,
		    void *data)
{
	t->op = op;
	t->data = op == DRM_WILDCAT_TEX_FREE ? 0 : (uintptr_t)data;
	t->data_size = op == DRM_WILDCAT_TEX_FREE ? 0 :
			      (uint64_t)t->width * t->height * 4;
	return ioctl(fd, DRM_IOCTL_WILDCAT_TEXTURE, t);
}

int main(int argc, char **argv)
{
	struct drm_wildcat_texture t[3] = { { 0 } };
	struct drm_wildcat_mipmap m = { 0 };
	uint8_t src[4 * 4 * 4], dst[2 * 2 * 4], guard[4 * 4 * 4];
	const char *node = argc > 1 ? argv[1] : "/dev/dri/renderD128";
	unsigned i, n = 0;
	int fd, rc = 1;

	fd = open(node, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		perror(node);
		return 1;
	}
	for (i = 0; i < 3; i++) {
		t[i].size = sizeof(t[i]);
		t[i].op = DRM_WILDCAT_TEX_ALLOC;
		t[i].format = DRM_WILDCAT_TEX_FORMAT_RGBA8;
		t[i].width = i == 1 ? 2 : 4;
		t[i].height = i == 1 ? 2 : 4;
		t[i].depth = 1;
		t[i].target = DRM_WILDCAT_TEX_TARGET_2D;
		t[i].level = i == 1 ? 1 : 0;
		if (ioctl(fd, DRM_IOCTL_WILDCAT_TEXTURE, &t[i])) {
			perror("ALLOC");
			goto out;
		}
		t[i].level = 0;
		n++;
	}
	for (i = 0; i < sizeof(src); i += 4) {
		src[i] = 0x22;
		src[i + 1] = 0x55;
		src[i + 2] = 0x99;
		src[i + 3] = 0xcc;
	}
	memset(guard, 0x7b, sizeof(guard));
	if (transfer(fd, &t[0], DRM_WILDCAT_TEX_UPLOAD, src) ||
	    transfer(fd, &t[2], DRM_WILDCAT_TEX_UPLOAD, guard)) {
		perror("UPLOAD");
		goto out;
	}
	m.size = sizeof(m);
	m.width = 4;
	m.height = 4;
	m.levels = 2;
	m.address[0] = t[0].address;
	m.address[1] = t[1].address;
	if (ioctl(fd, DRM_IOCTL_WILDCAT_MIPMAP, &m)) {
		perror("MIPMAP");
		goto out;
	}
	if (transfer(fd, &t[1], DRM_WILDCAT_TEX_READBACK, dst)) {
		perror("READBACK mip");
		goto out;
	}
	for (i = 0; i < sizeof(dst); i++) {
		if (dst[i] != src[i % 4]) {
			fprintf(stderr, "mip byte %u: %02x expected %02x\n",
				i, dst[i], src[i % 4]);
			goto out;
		}
	}
	for (unsigned y = 0; y < 4; y++)
		for (unsigned x = 0; x < 4; x++) {
			uint8_t *p = src + (y * 4 + x) * 4;
			p[0] = 20 * x;
			p[1] = 20 * y;
			p[2] = 20 * (x + y);
			p[3] = 200;
		}
	if (transfer(fd, &t[0], DRM_WILDCAT_TEX_UPLOAD, src) ||
	    ioctl(fd, DRM_IOCTL_WILDCAT_MIPMAP, &m) ||
	    transfer(fd, &t[1], DRM_WILDCAT_TEX_READBACK, dst)) {
		perror("pattern mipmap");
		goto out;
	}
	for (i = 0; i < 4; i++) {
		const uint8_t *p = dst + i * 4;
		const uint8_t want[4] = {
			10 + 40 * (i & 1), 10 + 40 * (i >> 1),
			20 + 40 * ((i & 1) + (i >> 1)), 200
		};
		printf("mip %u: %u %u %u %u\n", i,
		       p[0], p[1], p[2], p[3]);
		if (memcmp(p, want, sizeof(want))) {
			fprintf(stderr, "box-filter mismatch at texel %u\n", i);
			goto out;
		}
	}
	memset(src, 0, sizeof(src));
	if (transfer(fd, &t[2], DRM_WILDCAT_TEX_READBACK, src) ||
	    memcmp(src, guard, sizeof(guard))) {
		fprintf(stderr, "guard texture changed (errno=%d)\n", errno);
		goto out;
	}
	printf("PASS: 4x4 RGBA8 -> 2x2 hardware mip exact; neighbour intact\n");
	rc = 0;
out:
	while (n) {
		n--;
		if (transfer(fd, &t[n], DRM_WILDCAT_TEX_FREE, NULL))
			perror("FREE");
	}
	close(fd);
	return rc;
}
