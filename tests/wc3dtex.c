// SPDX-License-Identifier: MIT
/*
 * P3 texture gate 1: allocate a texture level, upload texels into the card's
 * separate texture address space, read them straight back and compare.
 *
 * No sampling, no binding to a draw, no vertex-format change.  This isolates
 * exactly four things:
 *
 *   1. texture-memory addressing (block size 2048 B, address in 4-byte units),
 *   2. the 0x62 register group (setup control / configuration / base address),
 *   3. the 0x36 upload packet and the 0x42 readback packet,
 *   4. host byte order -- the command stream is supposed to carry the R,G,B,A
 *      byte sequence verbatim, with no swizzle and no swap, on both endians.
 *
 * The pattern is chosen so that every plausible failure is distinguishable
 * rather than just "wrong":
 *   R = x & 0xff, G = y & 0xff, B = (x ^ y) & 0xff, A = 0xc3
 * A channel swizzle shows up as R/G swapped or A landing in R; a row/column
 * transpose shows up as R and G exchanged; a stride error shows up as a
 * constant offset in x; a byte-swap shows up as A appearing first.
 *
 * Usage: wc3dtex [/dev/dri/card0] [WxH] [mode]
 *   mode "rb"   -- ALLOC + READBACK only.  The safest probe: it never writes
 *                  texture memory, so it isolates the 0x62 register group, the
 *                  address binding, the 0x42 packet and the read transport.
 *                  Contents are undefined; the point is that it COMPLETES.
 *   mode "full" -- ALLOC + UPLOAD + READBACK + compare (default).
 * Requires DRM master, so run it from the process that owns the card (i.e.
 * with no X server or other master holding the device).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/ioctl.h>

#include <xf86drm.h>

#include "../wildcat_drm.h"

static int tex_ioctl(int fd, struct drm_wildcat_texture *a)
{
	int ret;

	do {
		ret = ioctl(fd, DRM_IOCTL_WILDCAT_TEXTURE, a);
	} while (ret == -1 && (errno == EINTR || errno == EAGAIN));
	return ret;
}

static void fill_pattern(uint8_t *p, unsigned w, unsigned h)
{
	unsigned x, y;

	for (y = 0; y < h; y++) {
		for (x = 0; x < w; x++) {
			uint8_t *t = p + (y * w + x) * 4;

			t[0] = (uint8_t)x;		/* R */
			t[1] = (uint8_t)y;		/* G */
			t[2] = (uint8_t)(x ^ y);	/* B */
			t[3] = 0xc3;			/* A */
		}
	}
}

int main(int argc, char **argv)
{
	const char *node = argc > 1 ? argv[1] : "/dev/dri/card0";
	const char *dim = argc > 2 ? argv[2] : "32x128";
	const char *mode = argc > 3 ? argv[3] : "full";
	int readback_only = !strcmp(mode, "rb");
	struct drm_wildcat_get_info info = { .size = sizeof(info) };
	struct drm_wildcat_texture tex;
	unsigned width, height;
	uint8_t *src, *dst;
	size_t bytes;
	unsigned i, bad = 0, first_bad = 0;
	int fd, ret, rc = 1;

	if (sscanf(dim, "%ux%u", &width, &height) != 2) {
		width = (unsigned)strtoul(dim, NULL, 0);
		height = width;
	}
	if (!width || (width & (width - 1)) || width > 2048 ||
	    !height || (height & (height - 1)) || height > 2048) {
		fprintf(stderr, "extents must be powers of two <= 2048\n");
		return 2;
	}
	if (strcmp(mode, "rb") && strcmp(mode, "full")) {
		fprintf(stderr, "mode must be \"rb\" or \"full\"\n");
		return 2;
	}
	bytes = (size_t)width * height * 4;
	printf("mode %s, %ux%u RGBA8, %zu bytes\n", mode, width, height, bytes);

	fd = open(node, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		perror(node);
		return 1;
	}
	if (ioctl(fd, DRM_IOCTL_WILDCAT_GET_INFO, &info)) {
		perror("GET_INFO");
		goto out_fd;
	}
	printf("ABI %u.%u features %#llx cougars %u\n",
	       info.abi_major, info.abi_minor,
	       (unsigned long long)info.features, info.num_cougars);
	if (!(info.features & DRM_WILDCAT_FEATURE_TEXTURE)) {
		fprintf(stderr,
			"FAIL: FEATURE_TEXTURE absent (needs ucode=2, two cougars, valid target)\n");
		goto out_fd;
	}

	src = malloc(bytes);
	dst = malloc(bytes);
	if (!src || !dst) {
		fprintf(stderr, "out of memory\n");
		goto out_free;
	}
	fill_pattern(src, width, height);
	memset(dst, 0x5a, bytes);

	memset(&tex, 0, sizeof(tex));
	tex.size = sizeof(tex);
	tex.op = DRM_WILDCAT_TEX_ALLOC;
	tex.format = DRM_WILDCAT_TEX_FORMAT_RGBA8;
	tex.width = width;
	tex.height = height;
	if (tex_ioctl(fd, &tex)) {
		perror("TEX_ALLOC");
		goto out_free;
	}
	printf("alloc: %ux%u RGBA8 -> address %#x, %u blocks (%u bytes)\n",
	       width, height, tex.address, tex.blocks, tex.blocks * 2048u);
	if (tex.blocks * 2048u != bytes)
		printf("note: block footprint %u != image bytes %zu\n",
		       tex.blocks * 2048u, bytes);

	if (!readback_only) {
		tex.op = DRM_WILDCAT_TEX_UPLOAD;
		tex.data = (uintptr_t)src;
		tex.data_size = bytes;
		if (tex_ioctl(fd, &tex)) {
			perror("TEX_UPLOAD");
			goto out_freetex;
		}
		printf("upload: %zu bytes accepted\n", bytes);
	}

	tex.op = DRM_WILDCAT_TEX_READBACK;
	tex.data = (uintptr_t)dst;
	tex.data_size = bytes;
	if (tex_ioctl(fd, &tex)) {
		perror("TEX_READBACK");
		goto out_freetex;
	}

	if (readback_only) {
		printf("readback: completed, %zu bytes returned\n", bytes);
		printf("  dst[0..15] :");
		for (i = 0; i < 16; i++)
			printf(" %02x", dst[i]);
		printf("\n");
		/* The kernel pre-fills its DMA bounce with 0xa5, so an all-0xa5
		 * result means the device returned nothing at all. */
		for (i = 0; i < bytes; i++)
			if (dst[i] != 0xa5)
				break;
		if (i == bytes) {
			printf("FAIL: the block completed but the device wrote nothing\n");
			rc = 1;
		} else {
			printf("PASS: the 0x42 readback block completed and returned data\n");
			rc = 0;
		}
		goto out_freetex;
	}

	for (i = 0; i < bytes; i++) {
		if (src[i] != dst[i]) {
			if (!bad)
				first_bad = i;
			bad++;
		}
	}
	printf("readback: %u/%zu bytes differ\n", bad, bytes);
	printf("  src[0..15] :");
	for (i = 0; i < 16; i++)
		printf(" %02x", src[i]);
	printf("\n  dst[0..15] :");
	for (i = 0; i < 16; i++)
		printf(" %02x", dst[i]);
	printf("\n");
	if (bad) {
		unsigned texel = first_bad / 4;

		printf("  first mismatch at byte %u (texel %u = x %u y %u, channel %u): "
		       "want %02x got %02x\n",
		       first_bad, texel, texel % width, texel / width,
		       first_bad % 4, src[first_bad], dst[first_bad]);
		printf("  last row src:");
		for (i = 0; i < 8; i++)
			printf(" %02x", src[bytes - 32 + i]);
		printf("\n  last row dst:");
		for (i = 0; i < 8; i++)
			printf(" %02x", dst[bytes - 32 + i]);
		printf("\n");
	} else {
		printf("PASS: texture memory round-trip is byte-exact\n");
		rc = 0;
	}

out_freetex:
	tex.op = DRM_WILDCAT_TEX_FREE;
	tex.data = 0;
	tex.data_size = 0;
	ret = tex_ioctl(fd, &tex);
	if (ret)
		perror("TEX_FREE");
out_free:
	free(src);
	free(dst);
out_fd:
	close(fd);
	return rc;
}
