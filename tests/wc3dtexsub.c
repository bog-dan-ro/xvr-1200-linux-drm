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
 * ABI 1.70 adds the other axis (`rect`): cols != 0 sends the width word as
 * cols << 16 | x, and a row stride lets the client hand over rows that sit
 * inside a wider image.  Those cases classify every TEXEL, not every row, so
 * a column offset that is ignored, an extent that is ignored and a stride
 * that is misread each show up as their own verdict.  They need the module's
 * tex_rect=1.
 *
 *   usage: wc3dtexsub [node] [prefix|band|rect|all]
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

/*
 * Load Q into columns [x, x + cols) of rows [y, y + rows), from rows `stride`
 * bytes apart (0 = packed) whose gaps hold a poison word, then compare every
 * texel of the map with P outside the rectangle and Q inside it.
 */
static void run_rect(uint32_t address, uint32_t x, uint32_t y, uint32_t cols,
		     uint32_t rows, uint32_t stride)
{
	const uint32_t pitch = stride ? stride / 4 : cols;
	uint32_t *src = calloc((size_t)pitch * rows, 4);
	uint32_t *map = malloc((size_t)W * H * 4);
	struct drm_wildcat_texture t = {
		.size = sizeof(t),
		.op = DRM_WILDCAT_TEX_UPLOAD,
		.format = DRM_WILDCAT_TEX_FORMAT_RGBA8,
		.target = DRM_WILDCAT_TEX_TARGET_2D,
		.width = W,
		.height = H,
		.depth = 1,
		.address = address,
		.x = x,
		.y = y,
		.cols = cols,
		.rows = rows,
		.stride = stride,
	};
	unsigned wrong_in = 0, wrong_out = 0, at_origin = 0;
	char got[H + 1];
	int ret;

	printf("== rect x=%u y=%u cols=%u rows=%u stride=%u\n", x, y, cols, rows,
	       stride);
	if (!src || !map) {
		failures++;
		goto out;
	}
	ret = upload(address, 0, 0, 0x50);
	if (!ret)
		ret = classify(address, got);
	if (ret || strspn(got, "P") != H) {
		printf("  FAIL: the whole-map load of P did not read back\n");
		failures++;
		goto out;
	}
	for (unsigned r = 0; r < rows; r++)
		for (unsigned c = 0; c < pitch; c++)
			src[r * pitch + c] = c < cols ? texel(0x51, x + c, y + r) :
							0xdeadbeefu;
	t.data = (uintptr_t)src;
	t.data_size = stride ? (uint64_t)stride * (rows - 1) + cols * 4 :
			       (uint64_t)cols * rows * 4;
	ret = tex_op(&t);
	printf("  rect upload: %s\n", ret ? strerror(-ret) : "accepted");
	if (ret) {
		failures++;
		goto out;
	}
	t.op = DRM_WILDCAT_TEX_READBACK;
	t.x = t.y = t.cols = t.rows = t.stride = 0;
	t.data = (uintptr_t)map;
	t.data_size = (uint64_t)W * H * 4;
	ret = tex_op(&t);
	if (ret) {
		printf("  FAIL: readback: %s\n", strerror(-ret));
		failures++;
		goto out;
	}
	for (unsigned ty = 0; ty < H; ty++) {
		for (unsigned tx = 0; tx < W; tx++) {
			const int in = tx >= x && tx < x + cols && ty >= y &&
				       ty < y + rows;
			const uint32_t v = map[ty * W + tx];

			if (in && v != texel(0x51, tx, ty))
				wrong_in++;
			if (!in && v != texel(0x50, tx, ty)) {
				wrong_out++;
				if ((v >> 24) == 0x51 && tx < cols)
					at_origin++;
			}
		}
	}
	if (!wrong_in && !wrong_out) {
		printf("  PASS: exactly the %ux%u rectangle at (%u,%u) changed\n",
		       cols, rows, x, y);
		goto out;
	}
	failures++;
	printf("  FAIL: %u of %u texels inside wrong, %u outside changed%s\n",
	       wrong_in, cols * rows, wrong_out,
	       at_origin ? " -- Q landed at column 0: the x origin is ignored" :
	       "");
	printf("  texel (%u,%u) = %08x, want %08x\n", x, y, map[y * W + x],
	       texel(0x51, x, y));
out:
	free(map);
	free(src);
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
	if (!strcmp(which, "rect") || !strcmp(which, "all")) {
		run_rect(address, 0, 0, W, 4, W * 4 + 16);	/* stride only */
		run_rect(address, 5, 9, 7, 3, 0);		/* packed, odd */
		run_rect(address, 16, 20, 32, 10, 64 * 4);	/* inside a wider image */
		run_rect(address, W - 1, H - 2, 1, 2, 12);	/* last column */
		run_rect(address, 33, 0, 31, H, 0);		/* full height */
	}
	t.op = DRM_WILDCAT_TEX_FREE;
	(void)tex_op(&t);
	close(fd);
	printf("\n%s: %d failure(s)\n", failures ? "FAIL" : "PASS", failures);
	return failures ? 1 : 0;
}
