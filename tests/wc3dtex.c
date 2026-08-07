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
 *   mode "fill"  -- fill the ENTIRE pool with WxW textures, upload a distinct
 *                  seeded pattern into each, and read every one back
 *                  high-address-first.  This is what proves the whole pool is
 *                  really usable rather than merely accounted for: an address
 *                  bit the hardware ignores would make two allocations alias,
 *                  and the seeds make that a mismatch instead of a plausible
 *                  read.
 *   mode "multi" -- the ABI 1.15 multi-slot allocator.  Ignores WxH.  Holds
 *                  several textures of mixed sizes at once, proves their
 *                  address ranges do not overlap, and proves each one's texels
 *                  survive the others' uploads -- which is what an allocator
 *                  bug would break.  Then it exhausts the pool exactly, checks
 *                  the overflow is refused, frees everything and allocates
 *                  again, which is what a broken coalesce would break.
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

static void fill_pattern_tagged(uint8_t *p, unsigned w, unsigned h, uint8_t tag)
{
	unsigned x, y;

	for (y = 0; y < h; y++) {
		for (x = 0; x < w; x++) {
			uint8_t *t = p + (y * w + x) * 4;

			t[0] = (uint8_t)x;		/* R */
			t[1] = (uint8_t)y;		/* G */
			t[2] = (uint8_t)(x ^ y);	/* B */
			t[3] = tag;			/* A: which texture wrote this */
		}
	}
}

/* Every channel carries the slot index, so two allocations that ALIAS -- which is
 * what a hardware address-bit limit would look like near the top of the pool --
 * cannot look like a correct read of either one. */
static void fill_pattern_seeded(uint8_t *p, unsigned w, unsigned h, unsigned seed)
{
	unsigned x, y;

	for (y = 0; y < h; y++) {
		for (x = 0; x < w; x++) {
			uint8_t *t = p + (y * w + x) * 4;

			t[0] = (uint8_t)(x + seed);
			t[1] = (uint8_t)(y + seed * 3u);
			t[2] = (uint8_t)((x ^ y) + seed * 7u);
			t[3] = (uint8_t)(0x40u + (seed & 0x3fu));
		}
	}
}

static void fill_pattern(uint8_t *p, unsigned w, unsigned h)
{
	fill_pattern_tagged(p, w, h, 0xc3);
}

/* ---- ABI 1.15: several textures resident at once ------------------------- */

struct slot {
	unsigned w, h;
	uint32_t address;
	uint32_t blocks;
	uint8_t *texels;
};

static int slot_alloc(int fd, struct slot *s)
{
	struct drm_wildcat_texture tex = { 0 };

	tex.size = sizeof(tex);
	tex.op = DRM_WILDCAT_TEX_ALLOC;
	tex.format = DRM_WILDCAT_TEX_FORMAT_RGBA8;
	tex.width = s->w;
	tex.height = s->h;
	if (tex_ioctl(fd, &tex))
		return -1;
	s->address = tex.address;
	s->blocks = tex.blocks;
	return 0;
}

static int slot_free(int fd, const struct slot *s)
{
	struct drm_wildcat_texture tex = { 0 };

	tex.size = sizeof(tex);
	tex.op = DRM_WILDCAT_TEX_FREE;
	tex.format = DRM_WILDCAT_TEX_FORMAT_RGBA8;
	tex.width = s->w;
	tex.height = s->h;
	tex.address = s->address;
	return tex_ioctl(fd, &tex);
}

static int slot_xfer(int fd, const struct slot *s, uint32_t op, void *data)
{
	struct drm_wildcat_texture tex = { 0 };

	tex.size = sizeof(tex);
	tex.op = op;
	tex.format = DRM_WILDCAT_TEX_FORMAT_RGBA8;
	tex.width = s->w;
	tex.height = s->h;
	tex.address = s->address;
	tex.data = (uintptr_t)data;
	tex.data_size = (uint64_t)s->w * s->h * 4;
	return tex_ioctl(fd, &tex);
}

/* One block is 2048 bytes and `address` counts 4-byte units, so a slot occupies
 * [address, address + blocks * 0x200) in the address space the sampler sees. */
static int slots_overlap(const struct slot *a, const struct slot *b)
{
	uint32_t a0 = a->address, a1 = a0 + a->blocks * 0x200u;
	uint32_t b0 = b->address, b1 = b0 + b->blocks * 0x200u;

	return a0 < b1 && b0 < a1;
}

/*
 * Fill the WHOLE pool, then prove every byte of it came back.
 *
 * This is the test that answers "can we actually use all that texture memory".
 * Filling it and getting ENOSPC only proves the allocator's bookkeeping; it says
 * nothing about whether the hardware honours an address near the top of the
 * span.  If it silently dropped high address bits, allocations would alias and
 * the seeded patterns would come back as each other's.
 *
 * Uploads are done low-to-high and read back HIGH-TO-LOW on purpose: with
 * aliasing, the last writer wins, so reversing the order means an alias shows up
 * as a mismatch rather than being masked by a convenient write order.
 */
static int run_fill(int fd, const struct drm_wildcat_get_info *info,
		    unsigned side)
{
	uint64_t pool = info->tex_pool_bytes;
	size_t bytes = (size_t)side * side * 4;
	unsigned want = (unsigned)(pool / bytes);
	struct slot *s;
	uint8_t *src = NULL, *back = NULL;
	unsigned i, live = 0, fails = 0;
	uint32_t lowest = 0xffffffffu, highest = 0;
	int rc = 1;

	if (!pool || !want) {
		fprintf(stderr, "FAIL: pool %llu cannot hold a %ux%u texture\n",
			(unsigned long long)pool, side, side);
		return 1;
	}
	printf("filling %llu bytes of pool with %ux%u textures (%zu KiB each, "
	       "expect %u)\n", (unsigned long long)pool, side, side,
	       bytes >> 10, want);

	s = calloc(want, sizeof(*s));
	src = malloc(bytes);
	back = malloc(bytes);
	if (!s || !src || !back) {
		fprintf(stderr, "out of memory\n");
		goto out;
	}

	for (i = 0; i < want; i++) {
		s[i].w = s[i].h = side;
		if (slot_alloc(fd, &s[i])) {
			fprintf(stderr,
				"FAIL: only %u of %u allocations fit (%s)\n",
				i, want, strerror(errno));
			fails++;
			break;
		}
		live++;
		if (s[i].address < lowest)
			lowest = s[i].address;
		if (s[i].address > highest)
			highest = s[i].address;
		fill_pattern_seeded(src, side, side, i);
		if (slot_xfer(fd, &s[i], DRM_WILDCAT_TEX_UPLOAD, src)) {
			fprintf(stderr, "FAIL: UPLOAD %u @%#x: %s\n", i,
				s[i].address, strerror(errno));
			fails++;
			break;
		}
	}
	printf("allocated and uploaded %u textures, addresses %#x..%#x "
	       "(%llu KiB of texels)\n", live, lowest, highest,
	       (unsigned long long)((uint64_t)live * bytes >> 10));
	if (live == want) {
		struct slot over = { .w = side, .h = side };

		if (!slot_alloc(fd, &over)) {
			fprintf(stderr, "FAIL: the pool took one too many\n");
			slot_free(fd, &over);
			fails++;
		} else if (errno != ENOSPC) {
			fprintf(stderr, "FAIL: pool-full gave %s, want ENOSPC\n",
				strerror(errno));
			fails++;
		}
	}

	/* High to low: see the comment above. */
	for (i = live; i-- > 0; ) {
		fill_pattern_seeded(src, side, side, i);
		memset(back, 0x5a, bytes);
		if (slot_xfer(fd, &s[i], DRM_WILDCAT_TEX_READBACK, back)) {
			fprintf(stderr, "FAIL: READBACK %u @%#x: %s\n", i,
				s[i].address, strerror(errno));
			fails++;
			break;
		}
		if (memcmp(back, src, bytes)) {
			size_t k;

			for (k = 0; k < bytes && back[k] == src[k]; k++)
				;
			fprintf(stderr,
				"FAIL: slot %u @%#x differs at byte %zu: want "
				"%02x got %02x\n", i, s[i].address, k, src[k],
				back[k]);
			fails++;
			if (fails > 4)
				break;
		}
	}
	if (!fails)
		printf("PASS: all %u textures across %#x..%#x read back "
		       "byte-exact -- the whole pool is usable\n", live, lowest,
		       highest);
	rc = fails ? 1 : 0;
out:
	for (i = 0; i < live; i++)
		slot_free(fd, &s[i]);
	free(s);
	free(src);
	free(back);
	return rc;
}

#define MULTI_SLOTS 8

static int run_multi(int fd, const struct drm_wildcat_get_info *info)
{
	/* Mixed footprints: 1, 8, 8, 8, 128, 2, 32 and 4 blocks, so the
	 * allocator has to split and best-fit rather than hand out one stride. */
	static const struct { unsigned w, h; } shapes[MULTI_SLOTS] = {
		{ 16, 16 }, { 32, 128 }, { 64, 64 }, { 128, 32 },
		{ 256, 256 }, { 32, 32 }, { 128, 128 }, { 64, 32 },
	};
	struct slot s[MULTI_SLOTS] = { 0 };
	uint8_t *back = NULL;
	unsigned i, j, live = 0, fails = 0;
	uint64_t pool = info->tex_pool_bytes;
	unsigned big_slots;
	struct slot *big = NULL;
	int rc = 1;

	printf("pool %llu bytes (%llu blocks)\n", (unsigned long long)pool,
	       (unsigned long long)(pool >> 11));
	if (!pool) {
		fprintf(stderr,
			"FAIL: tex_pool_bytes is 0 -- pre-1.15 kernel or no pool\n");
		return 1;
	}

	/* --- several resident at once, each one's texels intact --- */
	for (i = 0; i < MULTI_SLOTS; i++) {
		s[i].w = shapes[i].w;
		s[i].h = shapes[i].h;
		if (slot_alloc(fd, &s[i])) {
			fprintf(stderr, "FAIL: ALLOC %u (%ux%u): %s\n", i,
				s[i].w, s[i].h, strerror(errno));
			goto out;
		}
		live++;
		printf("  slot %u %4ux%-4u -> address %#010x, %3u blocks\n", i,
		       s[i].w, s[i].h, s[i].address, s[i].blocks);
	}
	for (i = 0; i < live; i++)
		for (j = i + 1; j < live; j++)
			if (slots_overlap(&s[i], &s[j])) {
				fprintf(stderr,
					"FAIL: slots %u and %u overlap\n", i, j);
				fails++;
			}

	for (i = 0; i < live; i++) {
		size_t bytes = (size_t)s[i].w * s[i].h * 4;

		s[i].texels = malloc(bytes);
		if (!s[i].texels) {
			fprintf(stderr, "out of memory\n");
			goto out;
		}
		/* A distinct alpha tag per slot: if slot i's upload lands in
		 * slot j's blocks, j reads back i's tag. */
		fill_pattern_tagged(s[i].texels, s[i].w, s[i].h,
				    (uint8_t)(0xc0 + i));
		if (slot_xfer(fd, &s[i], DRM_WILDCAT_TEX_UPLOAD, s[i].texels)) {
			fprintf(stderr, "FAIL: UPLOAD %u: %s\n", i,
				strerror(errno));
			goto out;
		}
	}
	/* Read back only AFTER every upload: that is what makes this a test of
	 * residency rather than of one round trip. */
	for (i = 0; i < live; i++) {
		size_t bytes = (size_t)s[i].w * s[i].h * 4;

		back = malloc(bytes);
		if (!back) {
			fprintf(stderr, "out of memory\n");
			goto out;
		}
		memset(back, 0x5a, bytes);
		if (slot_xfer(fd, &s[i], DRM_WILDCAT_TEX_READBACK, back)) {
			fprintf(stderr, "FAIL: READBACK %u: %s\n", i,
				strerror(errno));
			free(back);
			back = NULL;
			goto out;
		}
		if (memcmp(back, s[i].texels, bytes)) {
			size_t k;

			for (k = 0; k < bytes && back[k] == s[i].texels[k]; k++)
				;
			fprintf(stderr,
				"FAIL: slot %u (%ux%u @ %#x) differs at byte %zu: "
				"want %02x got %02x\n", i, s[i].w, s[i].h,
				s[i].address, k, s[i].texels[k], back[k]);
			fails++;
		}
		free(back);
		back = NULL;
	}
	if (!fails)
		printf("PASS: %u textures resident at once, none overwrote another\n",
		       live);

	for (i = 0; i < live; i++)
		if (slot_free(fd, &s[i])) {
			fprintf(stderr, "FAIL: FREE %u: %s\n", i,
				strerror(errno));
			fails++;
		}
	live = 0;

	/* --- exhaust the pool exactly, then recover it ---
	 * 256x256 is 128 blocks, so this fills the pool in whole units and the
	 * refusal below is a real "pool full", not a rounding artefact. */
	big_slots = (unsigned)(pool / (256u * 256u * 4u));
	if (big_slots > 1024)
		big_slots = 1024;		/* WC_TEX_MAX_ALLOCS */
	big = calloc(big_slots, sizeof(*big));
	if (!big) {
		fprintf(stderr, "out of memory\n");
		goto out;
	}
	for (i = 0; i < big_slots; i++) {
		big[i].w = big[i].h = 256;
		if (slot_alloc(fd, &big[i])) {
			fprintf(stderr,
				"FAIL: ALLOC %u of %u 256x256 textures: %s\n",
				i, big_slots, strerror(errno));
			big_slots = i;
			fails++;
			break;
		}
	}
	if (i == big_slots) {
		struct slot over = { .w = 256, .h = 256 };

		if (!slot_alloc(fd, &over)) {
			fprintf(stderr,
				"FAIL: allocation %u succeeded with the pool full\n",
				big_slots + 1);
			slot_free(fd, &over);
			fails++;
		} else if (errno != ENOSPC) {
			fprintf(stderr,
				"FAIL: pool-full ALLOC gave %s, wanted ENOSPC\n",
				strerror(errno));
			fails++;
		} else {
			printf("PASS: %u x 256x256 fills the pool; the next is ENOSPC\n",
			       big_slots);
		}
	}
	for (i = 0; i < big_slots; i++)
		if (slot_free(fd, &big[i])) {
			fprintf(stderr, "FAIL: FREE big %u: %s\n", i,
				strerror(errno));
			fails++;
		}
	/* If freeing did not coalesce the pool back into one extent, this
	 * second full round cannot fit. */
	for (i = 0; i < big_slots; i++)
		if (slot_alloc(fd, &big[i])) {
			fprintf(stderr,
				"FAIL: after freeing, ALLOC %u of %u failed: %s "
				"(the free list did not coalesce)\n",
				i, big_slots, strerror(errno));
			big_slots = i;
			fails++;
			break;
		}
	if (i == big_slots && big_slots)
		printf("PASS: the pool refilled after being freed (coalesce works)\n");
	for (i = 0; i < big_slots; i++)
		slot_free(fd, &big[i]);

	rc = fails ? 1 : 0;
	if (!rc)
		printf("PASS: multi-slot texture residency\n");
out:
	free(big);
	for (i = 0; i < live; i++)
		slot_free(fd, &s[i]);
	for (i = 0; i < MULTI_SLOTS; i++)
		free(s[i].texels);
	return rc;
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
	if (strcmp(mode, "rb") && strcmp(mode, "full") &&
	    strcmp(mode, "multi") && strcmp(mode, "fill")) {
		fprintf(stderr,
			"mode must be \"rb\", \"full\", \"multi\" or \"fill\"\n");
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

	if (!strcmp(mode, "multi")) {
		rc = run_multi(fd, &info);
		goto out_fd;
	}
	/* "fill" uses WxH as the tile size to fill the whole pool with. */
	if (!strcmp(mode, "fill")) {
		rc = run_fill(fd, &info, width == height ? width : 256u);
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
