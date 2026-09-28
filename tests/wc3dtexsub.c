/*
 * wc3dtexsub -- probe: load a band of rows of a 2D texture map.
 *
 * DRM_WILDCAT_TEX_UPLOAD with rows != 0 sends the vendor RGBA8 load command
 * with its height word as rows << 16 | y, the (extent << 16) | origin packing
 * of the sibling copy command 0x37.  If the engine honours it, only rows
 * [y, y + rows) of the map change: that is what lets a driver upload what a
 * client damaged instead of the whole padded texture on every change.
 *
 * Each case first loads a pattern P over the whole map, then a pattern Q into
 * the band, and reads the map back.  Every texel is unique, so a row is
 * classified exactly: P (untouched), Q (loaded) or neither.  The verdicts
 * distinguish "band honoured", "origin ignored" (Q lands at row 0) and "extent
 * ignored" (the whole map changes).
 *
 *   usage: wc3dtexsub [node] [prefix|band|all]
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <xf86drm.h>

#include "../wildcat_drm.h"

#define W 64
#define H 64

static int fd, failures;

static uint32_t texel(uint32_t tag, unsigned x, unsigned y)
{
	return (tag << 24) | (y << 12) | x;
}

static int tex_op(struct drm_wildcat_texture *t)
{
	return drmIoctl(fd, DRM_IOCTL_WILDCAT_TEXTURE, t) ? -errno : 0;
}

static int upload(uint32_t address, uint32_t y, uint32_t rows, uint32_t tag)
{
	uint32_t n = rows ? rows : H;
	uint32_t *texels = malloc((size_t)W * n * 4);
	struct drm_wildcat_texture t = {
		.size = sizeof(t),
		.op = DRM_WILDCAT_TEX_UPLOAD,
		.format = DRM_WILDCAT_TEX_FORMAT_RGBA8,
		.target = DRM_WILDCAT_TEX_TARGET_2D,
		.width = W,
		.height = H,
		.depth = 1,
		.address = address,
		.y = y,
		.rows = rows,
	};
	int ret;

	if (!texels)
		return -ENOMEM;
	for (unsigned r = 0; r < n; r++)
		for (unsigned x = 0; x < W; x++)
			texels[r * W + x] = texel(tag, x, (rows ? y : 0) + r);
	t.data = (uintptr_t)texels;
	t.data_size = (uint64_t)W * n * 4;
	ret = tex_op(&t);
	free(texels);
	return ret;
}

/* Returns, per row, 'P' or 'Q' when every texel is that pattern's, else '?'. */
static int classify(uint32_t address, char *rows_out)
{
	uint32_t *texels = malloc((size_t)W * H * 4);
	struct drm_wildcat_texture t = {
		.size = sizeof(t),
		.op = DRM_WILDCAT_TEX_READBACK,
		.format = DRM_WILDCAT_TEX_FORMAT_RGBA8,
		.target = DRM_WILDCAT_TEX_TARGET_2D,
		.width = W,
		.height = H,
		.depth = 1,
		.address = address,
	};
	int ret;

	if (!texels)
		return -ENOMEM;
	t.data = (uintptr_t)texels;
	t.data_size = (uint64_t)W * H * 4;
	ret = tex_op(&t);
	if (!ret) {
		for (unsigned y = 0; y < H; y++) {
			unsigned p = 0, q = 0;

			for (unsigned x = 0; x < W; x++) {
				p += texels[y * W + x] == texel(0x50, x, y);
				q += texels[y * W + x] == texel(0x51, x, y);
			}
			rows_out[y] = p == W ? 'P' : q == W ? 'Q' : '?';
		}
		rows_out[H] = 0;
	}
	free(texels);
	return ret;
}

static void run_case(uint32_t address, uint32_t y, uint32_t rows)
{
	char got[H + 1], want[H + 1];
	int ret;

	printf("== band y=%u rows=%u\n", y, rows);
	ret = upload(address, 0, 0, 0x50);
	if (!ret)
		ret = classify(address, got);
	if (ret || strspn(got, "P") != H) {
		printf("  FAIL: the whole-map load of P did not read back (%s)\n",
		       ret ? strerror(-ret) : got);
		failures++;
		return;
	}
	ret = upload(address, y, rows, 0x51);
	printf("  band upload: %s\n", ret ? strerror(-ret) : "accepted");
	if (ret) {
		failures++;
		return;
	}
	ret = classify(address, got);
	if (ret) {
		printf("  FAIL: readback: %s\n", strerror(-ret));
		failures++;
		return;
	}
	for (unsigned r = 0; r < H; r++)
		want[r] = r >= y && r < y + rows ? 'Q' : 'P';
	want[H] = 0;
	printf("  rows: %s\n  want: %s\n", got, want);
	if (!strcmp(got, want)) {
		printf("  PASS: exactly rows %u..%u changed\n", y, y + rows - 1);
		return;
	}
	failures++;
	if (y && !strncmp(got, "QQQQ", rows < 4 ? rows : 4))
		printf("  FAIL: the band landed at row 0 -- the origin is ignored\n");
	else if (!strchr(got, 'P'))
		printf("  FAIL: the whole map changed -- the extent is ignored\n");
	else
		printf("  FAIL: an unexpected row pattern\n");
}

int main(int argc, char **argv)
{
	const char *node = argc > 1 ? argv[1] : "/dev/dri/renderD128";
	const char *which = argc > 2 ? argv[2] : "all";
	struct drm_wildcat_texture t = {
		.size = sizeof(t),
		.op = DRM_WILDCAT_TEX_ALLOC,
		.format = DRM_WILDCAT_TEX_FORMAT_RGBA8,
		.target = DRM_WILDCAT_TEX_TARGET_2D,
		.width = W,
		.height = H,
		.depth = 1,
	};
	uint32_t address;

	fd = open(node, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		perror(node);
		return 1;
	}
	if (tex_op(&t)) {
		perror("TEX_ALLOC");
		return 1;
	}
	address = t.address;
	if (!strcmp(which, "prefix") || !strcmp(which, "all"))
		run_case(address, 0, 16);
	if (!strcmp(which, "band") || !strcmp(which, "all")) {
		run_case(address, 24, 8);
		run_case(address, H - 1, 1);
		run_case(address, 5, 27);
	}
	t.op = DRM_WILDCAT_TEX_FREE;
	(void)tex_op(&t);
	close(fd);
	printf("\n%s: %d failure(s)\n", failures ? "FAIL" : "PASS", failures);
	return failures ? 1 : 0;
}
