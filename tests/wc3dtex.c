// SPDX-License-Identifier: MIT
/*
 * Texture gate 1: allocate a texture level, upload texels into the card's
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
 *   R = x & 0xff, G = y & 0xff, B = (x ^ y ^ z) & 0xff,
 *   A = (0xc3 + z) & 0xff
 * A channel swizzle shows up as R/G swapped or A landing in R; a row/column
 * transpose shows up as R and G exchanged; a stride error shows up as a
 * constant offset in x; a byte-swap shows up as A appearing first.
 *
 * Usage: wc3dtex [/dev/dri/card0] [WxH|WxHxD] [mode]
 *   A three-component extent selects the native 3D target, including WxHx1.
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
 *   mode "capacity" -- the strict XVR-1200 capacity gate.  Requires the
 *                  expected 128 MiB framebuffer BAR and 128 MiB mirrored
 *                  texture pool, then fills the texture pool with 256x256
 *                  images.  It additionally decodes every jfb-format address,
 *                  proves exact non-overlapping coverage of both 64 MiB banks,
 *                  and verifies unique upload/readback data from every slot.
 *   mode "chunk" -- the ABI 1.28 multi-segment upload.  Ignores WxH.  Uploads a
 *                  4 MiB map, which is more than one DMA bounce, between two
 *                  small guard textures, and proves the upload is accepted, that
 *                  both neighbours are byte-intact afterwards, and that the
 *                  READBACK of the same map is still refused with EINVAL.  It
 *                  cannot check the big map's contents -- see run_chunk.
 *   mode "formats" -- the ABI 1.92 native texel formats.  Ignores WxH.  Every
 *                  format round-trips at awkward sizes, then maps are read
 *                  back in other formats to show what each stores; see
 *                  run_formats.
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

#define XVR1200_PCI_DEVICE_ID		0x07a2u
#define XVR1200_FRAMEBUFFER_BYTES	(128ull << 20)
#define XVR1200_TEXTURE_BYTES		(128ull << 20)
#define XVR1200_TEXTURE_BANK_DWORDS	0x01000000u
#define TEX_BLOCK_BYTES			2048u
#define TEX_BLOCK_DWORDS			(TEX_BLOCK_BYTES / 4u)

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

static void fill_volume_pattern(uint8_t *p, unsigned w, unsigned h,
				unsigned d)
{
	unsigned x, y, z;

	for (z = 0; z < d; z++) {
		for (y = 0; y < h; y++) {
			for (x = 0; x < w; x++) {
				uint8_t *t = p + ((z * h + y) * w + x) * 4;

				t[0] = (uint8_t)x;
				t[1] = (uint8_t)y;
				t[2] = (uint8_t)(x ^ y ^ z);
				t[3] = (uint8_t)(0xc3u + z);
			}
		}
	}
}

/*
 * Texels one DMA kick can carry: the driver's 2 MiB bounce buffer minus its
 * 0x100 command header and 0x200 close-block tail (WC_TEX_CHUNK_TEXEL_BYTES in
 * wildcat_kms.h).  Userspace is not told this number -- get_info reports the
 * upload CEILING, not the chunk -- so it is duplicated here, and run_chunk
 * cross-checks it against the reported ceiling rather than trusting it blindly.
 */
#define WC3DTEX_BOUNCE_CHUNK_BYTES	((2u << 20) - 0x100u - 0x200u)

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
	/* ABI 1.21 validates target/depth; zero is invalid, not "default". */
	tex.target = DRM_WILDCAT_TEX_TARGET_2D;
	tex.depth = 1;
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
	tex.target = DRM_WILDCAT_TEX_TARGET_2D;
	tex.depth = 1;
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
	tex.target = DRM_WILDCAT_TEX_TARGET_2D;
	tex.depth = 1;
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

/* Decode the exact XVR-1200 format recovered from jfb: bit 31 is the bank and
 * bits 30:0 are a dword offset local to that 64 MiB bank. */
static int xvr1200_tex_logical_address(uint32_t address, uint32_t blocks,
				      uint32_t *logical)
{
	uint32_t local = address & 0x7fffffffu;
	uint64_t end = (uint64_t)local + (uint64_t)blocks * TEX_BLOCK_DWORDS;

	if (local >= XVR1200_TEXTURE_BANK_DWORDS ||
	    end > XVR1200_TEXTURE_BANK_DWORDS ||
	    local % TEX_BLOCK_DWORDS)
		return -1;
	*logical = local + ((address & 0x80000000u) ?
			   XVR1200_TEXTURE_BANK_DWORDS : 0);
	return 0;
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
		    unsigned side, int strict_capacity)
{
	uint64_t pool = info->tex_pool_bytes;
	size_t bytes = (size_t)side * side * 4;
	unsigned want = (unsigned)(pool / bytes);
	struct slot *s;
	uint8_t *src = NULL, *back = NULL;
	uint8_t *covered = NULL;
	unsigned i, live = 0, fails = 0;
	unsigned covered_blocks = 0;
	unsigned total_blocks = (unsigned)(pool / TEX_BLOCK_BYTES);
	uint32_t lowest = 0xffffffffu, highest = 0;
	int saw_bank0 = 0, saw_bank1 = 0;
	int rc = 1;

	if (strict_capacity &&
	    (info->pci_device_id != XVR1200_PCI_DEVICE_ID ||
	     info->num_cougars != 2 ||
	     info->vram_bytes != XVR1200_FRAMEBUFFER_BYTES ||
	     pool != XVR1200_TEXTURE_BYTES)) {
		fprintf(stderr,
			"FAIL: strict XVR-1200 capacity requires PCI %#x, 2 Cougars, "
			"128 MiB framebuffer and 128 MiB mirrored texture; got PCI "
			"%#x, %u Cougars, %llu/%llu bytes\n",
			XVR1200_PCI_DEVICE_ID, info->pci_device_id,
			info->num_cougars,
			(unsigned long long)info->vram_bytes,
			(unsigned long long)pool);
		return 1;
	}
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
	if (strict_capacity)
		covered = calloc(total_blocks, 1);
	if (!s || !src || !back || (strict_capacity && !covered)) {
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
		if (strict_capacity) {
			uint32_t logical, first_block, j;

			if ((uint64_t)s[i].blocks * TEX_BLOCK_BYTES != bytes) {
				fprintf(stderr,
					"FAIL: slot %u has %u blocks (%u bytes), want %zu\n",
					i, s[i].blocks,
					s[i].blocks * TEX_BLOCK_BYTES, bytes);
				fails++;
				break;
			}
			if (xvr1200_tex_logical_address(s[i].address,
							   s[i].blocks,
							   &logical)) {
				fprintf(stderr,
					"FAIL: slot %u has noncanonical/cross-bank address %#x\n",
					i, s[i].address);
				fails++;
				break;
			}
			first_block = logical / TEX_BLOCK_DWORDS;
			if (first_block + s[i].blocks > total_blocks) {
				fprintf(stderr,
					"FAIL: slot %u decodes past the 128 MiB pool\n", i);
				fails++;
				break;
			}
			for (j = 0; j < s[i].blocks; j++) {
				if (covered[first_block + j]) {
					fprintf(stderr,
						"FAIL: slot %u repeats logical block %u\n",
						i, first_block + j);
					fails++;
					break;
				}
				covered[first_block + j] = 1;
				covered_blocks++;
			}
			if (j != s[i].blocks)
				break;
			if (s[i].address & 0x80000000u)
				saw_bank1 = 1;
			else
				saw_bank0 = 1;
		}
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
	if (strict_capacity &&
	    (covered_blocks != total_blocks || !saw_bank0 || !saw_bank1)) {
		fprintf(stderr,
			"FAIL: address coverage is %u/%u blocks, bank0=%s bank1=%s\n",
			covered_blocks, total_blocks,
			saw_bank0 ? "yes" : "no", saw_bank1 ? "yes" : "no");
		fails++;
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
	if (!fails && strict_capacity)
		printf("PASS: strict capacity: 128 MiB framebuffer BAR reported; "
		       "all 128 MiB of mirrored texture RAM covered across both "
		       "64 MiB banks\n");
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
	free(covered);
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

/* ---- ABI 1.28: an upload that does not fit one DMA bounce ---------------- */
/*
 * A map larger than the driver's DMA bounce buffer is uploaded as several
 * PassThrough segments -- the vendor's own split, C3RestoreMap@0002699f -- with
 * the command header and the map address sent once and each further segment
 * carrying only an envelope word and more texels.
 *
 * WHAT THIS GATE CAN AND CANNOT PROVE.  It cannot check the big map's CONTENT,
 * because verifying an upload here means reading it back and a map that needs
 * chunking is by definition past the readback ceiling (the readback lands the
 * whole map in the bounce in one device-to-host transfer, which is what
 * C3SaveMap@000266db does too, so there is no vendor evidence for chunking that
 * direction).  Content is covered end to end by piglit
 * `spec@!opengl 1.1@streaming-texture-leak`, which samples a 1024x1024 texture
 * and probes the result.
 *
 * What it does prove, and what nothing else here covers:
 *
 *   1. a multi-segment upload is ACCEPTED and completes -- no -E2BIG, no DMA
 *      timeout, no wedged engine;
 *   2. the neighbouring allocations on BOTH sides are byte-intact afterwards, so
 *      the chunk arithmetic did not walk off either end of the map.  An
 *      off-by-one in the per-chunk offset or count is exactly the bug that would
 *      otherwise show up as someone else's texture quietly corrupted;
 *   3. the readback of such a map is refused with EINVAL rather than silently
 *      truncated, which is the documented asymmetry and would otherwise be an
 *      undetected behaviour change.
 *
 * The guards are only meaningful if they really are adjacent to the big map, so
 * their addresses are checked and the verdict says which side it actually
 * covered rather than claiming both.
 */
static int run_chunk(int fd, const struct drm_wildcat_get_info *info,
		     uint32_t chunk_bytes)
{
	/* 1024x1024 RGBA8 is 4 MiB: two segments against a 2 MiB bounce, and the
	 * size piglit's streaming-texture-leak actually asks for. */
	struct slot big = { .w = 1024, .h = 1024 };
	struct slot guard[2] = { { .w = 64, .h = 64 }, { .w = 64, .h = 64 } };
	const size_t guard_bytes = 64u * 64u * 4u;
	uint8_t *back = NULL;
	unsigned i, live_guard = 0, fails = 0, adjacent = 0;
	int big_live = 0, rc = 1;
	uint64_t big_bytes = (uint64_t)big.w * big.h * 4u;

	printf("upload ceiling %llu bytes, one bounce chunk %u bytes\n",
	       (unsigned long long)info->max_texture_bytes, chunk_bytes);
	if (info->max_texture_bytes <= chunk_bytes) {
		printf("SKIP: this kernel's upload ceiling is one chunk, so no\n"
		       "      multi-segment upload is possible (pre-ABI 1.28)\n");
		return 0;	/* the suite has no exit code for skip */
	}
	if (big_bytes <= chunk_bytes) {
		fprintf(stderr,
			"FAIL: %llu-byte map fits one %u-byte chunk, so this "
			"gate would not exercise the split at all\n",
			(unsigned long long)big_bytes, chunk_bytes);
		return 1;
	}
	if (big_bytes > info->max_texture_bytes) {
		fprintf(stderr,
			"FAIL: %llu-byte map is above the reported ceiling %llu\n",
			(unsigned long long)big_bytes,
			(unsigned long long)info->max_texture_bytes);
		return 1;
	}

	back = malloc(guard_bytes);
	big.texels = malloc(big_bytes);
	if (!back || !big.texels) {
		fprintf(stderr, "out of memory\n");
		goto out;
	}
	fill_pattern(big.texels, big.w, big.h);

	/*
	 * Order matters: guard, big, guard, so that on a coalesced pool the
	 * best-fit allocator hands out increasing addresses and the big map ends
	 * up BETWEEN the two guards.  Upload the guards first and read them back
	 * last, so anything the big upload wrote outside its own map lands on a
	 * pattern that is already there to be compared against.
	 */
	for (i = 0; i < 2; i++) {
		guard[i].texels = malloc(guard_bytes);
		if (!guard[i].texels) {
			fprintf(stderr, "out of memory\n");
			goto out;
		}
		fill_pattern_tagged(guard[i].texels, guard[i].w, guard[i].h,
				    (uint8_t)(0x5au + i));
		if (i == 1 && slot_alloc(fd, &big)) {
			fprintf(stderr, "FAIL: ALLOC %ux%u: %s\n",
				big.w, big.h, strerror(errno));
			goto out;
		}
		if (i == 1)
			big_live = 1;
		if (slot_alloc(fd, &guard[i])) {
			fprintf(stderr, "FAIL: ALLOC guard %u: %s\n", i,
				strerror(errno));
			goto out;
		}
		live_guard++;
		if (slot_xfer(fd, &guard[i], DRM_WILDCAT_TEX_UPLOAD,
			      guard[i].texels)) {
			fprintf(stderr, "FAIL: UPLOAD guard %u: %s\n", i,
				strerror(errno));
			goto out;
		}
	}
	printf("  guard 0 -> address %#010x, %u blocks\n",
	       guard[0].address, guard[0].blocks);
	printf("  big     -> address %#010x, %u blocks\n",
	       big.address, big.blocks);
	printf("  guard 1 -> address %#010x, %u blocks\n",
	       guard[1].address, guard[1].blocks);
	for (i = 0; i < 2; i++)
		if (slots_overlap(&guard[i], &big)) {
			fprintf(stderr,
				"FAIL: guard %u overlaps the big map -- the "
				"allocator, not the upload\n", i);
			goto out;
		}
	if (guard[0].address + guard[0].blocks * 0x200u == big.address) {
		printf("  guard 0 abuts the map's START (underrun is covered)\n");
		adjacent++;
	}
	if (big.address + big.blocks * 0x200u == guard[1].address) {
		printf("  guard 1 abuts the map's END (overrun is covered)\n");
		adjacent++;
	}

	/* (1) the multi-segment upload itself */
	if (slot_xfer(fd, &big, DRM_WILDCAT_TEX_UPLOAD, big.texels)) {
		fprintf(stderr,
			"FAIL: UPLOAD %ux%u (%llu bytes, %llu segments): %s\n",
			big.w, big.h, (unsigned long long)big_bytes,
			(unsigned long long)((big_bytes + chunk_bytes - 1) /
					     chunk_bytes),
			strerror(errno));
		fails++;
	} else {
		printf("PASS: %llu-byte upload accepted in %llu segment(s)\n",
		       (unsigned long long)big_bytes,
		       (unsigned long long)((big_bytes + chunk_bytes - 1) /
					    chunk_bytes));
	}

	/* (2) the neighbours are untouched */
	for (i = 0; i < 2; i++) {
		memset(back, 0, guard_bytes);
		if (slot_xfer(fd, &guard[i], DRM_WILDCAT_TEX_READBACK, back)) {
			fprintf(stderr, "FAIL: READBACK guard %u: %s\n", i,
				strerror(errno));
			fails++;
			continue;
		}
		if (memcmp(back, guard[i].texels, guard_bytes)) {
			size_t b;

			for (b = 0; b < guard_bytes; b++)
				if (back[b] != guard[i].texels[b])
					break;
			fprintf(stderr,
				"FAIL: guard %u corrupted from byte %zu "
				"(%02x, wanted %02x) -- the chunked upload wrote "
				"outside its map\n",
				i, b, back[b], guard[i].texels[b]);
			fails++;
		} else {
			printf("PASS: guard %u intact after the chunked upload\n",
			       i);
		}
	}
	if (!adjacent)
		printf("NOTE: neither guard ended up adjacent to the map, so "
		       "this run did not actually cover an overrun\n");

	/* (3) the readback of the same map is refused, not truncated */
	{
		uint8_t *sink = malloc(big_bytes);

		if (!sink) {
			fprintf(stderr, "out of memory\n");
			goto out;
		}
		errno = 0;
		if (!slot_xfer(fd, &big, DRM_WILDCAT_TEX_READBACK, sink)) {
			fprintf(stderr,
				"FAIL: READBACK of a %llu-byte map was ACCEPTED; "
				"it cannot be, the bounce holds %u\n",
				(unsigned long long)big_bytes, chunk_bytes);
			fails++;
		} else if (errno != EINVAL) {
			fprintf(stderr,
				"FAIL: READBACK refused with %s, wanted EINVAL\n",
				strerror(errno));
			fails++;
		} else {
			printf("PASS: READBACK of the same map refused (EINVAL), "
			       "which is the documented asymmetry\n");
		}
		free(sink);
	}

	rc = fails ? 1 : 0;
	if (!rc)
		printf("PASS: multi-segment texture upload\n");
out:
	for (i = 0; i < live_guard; i++)
		slot_free(fd, &guard[i]);
	if (big_live)
		slot_free(fd, &big);
	for (i = 0; i < 2; i++)
		free(guard[i].texels);
	free(big.texels);
	free(back);
	return rc;
}

/* ---- ABI 1.92: the native texel formats ----------------------------------- *
 *
 * Mode "formats" ignores WxH.  Part 1 round-trips every format through UPLOAD
 * and READBACK at sizes whose rows are not whole words (1x1, 2x1, 1x2, 3-byte
 * texels), and checks the block footprint against the vendor's tiles: 16x32
 * for a four-byte texture-memory texel, 32x32 for a two-byte one.  Part 2
 * reads maps back in OTHER formats, which READBACK converts to: what an L8
 * upload leaves in alpha, what an A8 upload leaves in luminance, how the
 * 16-bit classes lay out their bits.  Part 2 is a measurement and prints;
 * only part 1 decides PASS.
 */
static const struct {
	const char *name;
	unsigned bytes;		/* host bytes per texel */
	unsigned memory_bytes;	/* texture-memory bytes per texel */
} fmt_info[8] = {
	{ "RGBA8", 4, 4 }, { "RGB5_A1", 2, 2 }, { "RGBA4", 2, 2 },
	{ "LA8", 2, 2 }, { "RGB8", 3, 4 }, { "A8", 1, 2 }, { "L8", 1, 2 },
	{ "I8", 1, 2 },
};

static int fmt_ioctl(int fd, uint32_t op, unsigned format, unsigned w,
		     unsigned h, uint32_t *address, uint32_t *blocks,
		     void *data)
{
	struct drm_wildcat_texture tex = { 0 };

	tex.size = sizeof(tex);
	tex.op = op;
	tex.format = format;
	tex.width = w;
	tex.height = h;
	tex.target = DRM_WILDCAT_TEX_TARGET_2D;
	tex.depth = 1;
	if (op != DRM_WILDCAT_TEX_ALLOC)
		tex.address = *address;
	if (data) {
		tex.data = (uintptr_t)data;
		tex.data_size = (uint64_t)w * h * fmt_info[format].bytes;
	}
	if (tex_ioctl(fd, &tex))
		return -1;
	if (op == DRM_WILDCAT_TEX_ALLOC) {
		*address = tex.address;
		if (blocks)
			*blocks = tex.blocks;
	}
	return 0;
}

static void dump_bytes(const char *what, const uint8_t *p, unsigned n)
{
	unsigned i;

	printf("    %-28s", what);
	for (i = 0; i < n; i++)
		printf(" %02x", p[i]);
	printf("\n");
}

/* Upload `src` (n texels of `format`) into a fresh 4x1 or larger map of that
 * format, then read it back as each format in `as`. */
static void cross_read(int fd, unsigned format, unsigned w, unsigned h,
		       const uint8_t *src, const unsigned *as, unsigned n_as)
{
	uint8_t back[64 * 4];
	uint32_t address = 0;
	char label[64];
	unsigned i;

	if (fmt_ioctl(fd, DRM_WILDCAT_TEX_ALLOC, format, w, h, &address,
		      NULL, NULL)) {
		printf("  %s alloc failed: %s\n", fmt_info[format].name,
		       strerror(errno));
		return;
	}
	printf("  %s map %ux%u:\n", fmt_info[format].name, w, h);
	dump_bytes("uploaded", src, w * h * fmt_info[format].bytes);
	if (fmt_ioctl(fd, DRM_WILDCAT_TEX_UPLOAD, format, w, h, &address,
		      NULL, (void *)src)) {
		printf("    upload failed: %s\n", strerror(errno));
		goto out;
	}
	for (i = 0; i < n_as; i++) {
		memset(back, 0x5a, sizeof(back));
		snprintf(label, sizeof(label), "read as %s",
			 fmt_info[as[i]].name);
		if (fmt_ioctl(fd, DRM_WILDCAT_TEX_READBACK, as[i], w, h,
			      &address, NULL, back)) {
			printf("    %s: %s\n", label, strerror(errno));
			continue;
		}
		dump_bytes(label, back, w * h * fmt_info[as[i]].bytes);
	}
out:
	fmt_ioctl(fd, DRM_WILDCAT_TEX_FREE, format, w, h, &address, NULL,
		  NULL);
}

static int run_formats(int fd, const struct drm_wildcat_get_info *info)
{
	static const unsigned sizes[][2] = {
		{ 64, 64 }, { 32, 32 }, { 16, 16 }, { 8, 8 }, { 4, 4 },
		{ 2, 2 }, { 1, 1 }, { 2, 1 }, { 1, 2 }, { 8, 2 }, { 64, 1 },
		{ 1, 64 }, { 128, 32 },
	};
	uint8_t *src = malloc(128 * 64 * 4), *back = malloc(128 * 64 * 4);
	unsigned f, s, fails = 0, runs = 0;

	if (!src || !back)
		return 1;
	if (!(info->features2 & DRM_WILDCAT_FEATURE2_TEXEL_FORMATS)) {
		fprintf(stderr, "FAIL: FEATURE2_TEXEL_FORMATS absent\n");
		return 1;
	}
	printf("part 1: same-format round trips\n");
	for (f = 0; f < 8; f++) {
		for (s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++) {
			const unsigned w = sizes[s][0], h = sizes[s][1];
			const size_t n = (size_t)w * h * fmt_info[f].bytes;
			const unsigned tile_w = fmt_info[f].memory_bytes == 4 ?
						16u : 32u;
			const uint32_t want_blocks =
				((w + tile_w - 1) / tile_w) * ((h + 31) / 32);
			uint32_t address = 0, blocks = 0;
			size_t i, bad = 0;

			for (i = 0; i < n; i++)
				src[i] = (uint8_t)(i * 7u + (i >> 8) * 13u +
						   f * 29u + 1u);
			memset(back, 0x5a, n);
			runs++;
			if (fmt_ioctl(fd, DRM_WILDCAT_TEX_ALLOC, f, w, h,
				      &address, &blocks, NULL)) {
				printf("FAIL %s %ux%u: alloc %s\n",
				       fmt_info[f].name, w, h, strerror(errno));
				fails++;
				continue;
			}
			if (fmt_ioctl(fd, DRM_WILDCAT_TEX_UPLOAD, f, w, h,
				      &address, NULL, src) ||
			    fmt_ioctl(fd, DRM_WILDCAT_TEX_READBACK, f, w, h,
				      &address, NULL, back)) {
				printf("FAIL %s %ux%u: transfer %s\n",
				       fmt_info[f].name, w, h, strerror(errno));
				fails++;
			} else {
				for (i = 0; i < n; i++)
					bad += src[i] != back[i];
				if (bad || blocks != want_blocks) {
					printf("FAIL %s %ux%u: %zu/%zu bytes differ, "
					       "%u blocks (want %u)\n",
					       fmt_info[f].name, w, h, bad, n,
					       blocks, want_blocks);
					dump_bytes("src", src, n < 16 ? n : 16);
					dump_bytes("back", back, n < 16 ? n : 16);
					fails++;
				}
			}
			if (fmt_ioctl(fd, DRM_WILDCAT_TEX_FREE, f, w, h,
				      &address, NULL, NULL)) {
				printf("FAIL %s %ux%u: free %s\n",
				       fmt_info[f].name, w, h, strerror(errno));
				fails++;
			}
		}
	}
	printf("part 1: %u of %u round trips failed\n", fails, runs);

	printf("part 2: reads in other formats (a measurement)\n");
	{
		static const uint8_t l8[4] = { 0x00, 0x40, 0x80, 0xff };
		static const uint8_t a8[4] = { 0x11, 0x55, 0x99, 0xee };
		static const uint8_t la8[8] = { 0x10, 0x20, 0x30, 0x40,
						0x50, 0x60, 0x70, 0x80 };
		static const uint8_t rgb8[12] = { 0x11, 0x22, 0x33,
						  0x44, 0x55, 0x66,
						  0x77, 0x88, 0x99,
						  0xaa, 0xbb, 0xcc };
		static const uint8_t rgba8[16] = {
			0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
			0x99, 0xaa, 0xbb, 0xcc, 0xff, 0x00, 0x80, 0x01 };
		/* One channel at full scale per texel, written as the
		 * little-endian 16-bit words the ABI defines. */
		static const uint8_t rgb5a1[8] = { 0x1f, 0x00, 0xe0, 0x03,
						   0x00, 0x7c, 0x00, 0x80 };
		static const uint8_t rgba4[8] = { 0x0f, 0x00, 0xf0, 0x00,
						  0x00, 0x0f, 0x00, 0xf0 };
		/* A ramp, to see how a 5-bit and a 4-bit value expand. */
		static const uint8_t rgb5a1_ramp[8] = { 0x01, 0x00, 0x10, 0x00,
							0x1e, 0x00, 0x21, 0x84 };
		static const uint8_t rgba4_ramp[8] = { 0x01, 0x00, 0x08, 0x00,
						       0x0e, 0x00, 0x21, 0x43 };
		static const unsigned all[] = { 0, 3, 4, 5, 6, 7, 1, 2 };

		cross_read(fd, DRM_WILDCAT_TEX_FORMAT_L8, 4, 1, l8, all, 8);
		cross_read(fd, DRM_WILDCAT_TEX_FORMAT_A8, 4, 1, a8, all, 8);
		cross_read(fd, DRM_WILDCAT_TEX_FORMAT_LA8, 4, 1, la8, all, 8);
		cross_read(fd, DRM_WILDCAT_TEX_FORMAT_I8, 4, 1, l8, all, 8);
		cross_read(fd, DRM_WILDCAT_TEX_FORMAT_RGB8, 4, 1, rgb8, all, 8);
		cross_read(fd, DRM_WILDCAT_TEX_FORMAT_RGBA8, 4, 1, rgba8, all,
			   8);
		cross_read(fd, DRM_WILDCAT_TEX_FORMAT_RGB5_A1, 4, 1, rgb5a1,
			   all, 8);
		cross_read(fd, DRM_WILDCAT_TEX_FORMAT_RGB5_A1, 4, 1,
			   rgb5a1_ramp, all, 1);
		cross_read(fd, DRM_WILDCAT_TEX_FORMAT_RGBA4, 4, 1, rgba4, all,
			   8);
		cross_read(fd, DRM_WILDCAT_TEX_FORMAT_RGBA4, 4, 1, rgba4_ramp,
			   all, 1);
	}
	free(src);
	free(back);
	if (fails) {
		printf("FAIL: %u native-format round trips failed\n", fails);
		return 1;
	}
	printf("PASS: every native format round-trips byte-exact at every size\n");
	return 0;
}

int main(int argc, char **argv)
{
	const char *node = argc > 1 ? argv[1] : "/dev/dri/card0";
	const char *dim = argc > 2 ? argv[2] : "32x128";
	const char *mode = argc > 3 ? argv[3] : "full";
	int readback_only = !strcmp(mode, "rb");
	struct drm_wildcat_get_info info = { .size = sizeof(info) };
	struct drm_wildcat_texture tex;
	unsigned width, height, depth = 1;
	int dimensions;
	int volume;
	uint8_t *src, *dst;
	size_t bytes;
	unsigned i, bad = 0, first_bad = 0;
	int fd, ret, rc = 1;

	dimensions = sscanf(dim, "%ux%ux%u", &width, &height, &depth);
	if (dimensions < 2) {
		width = (unsigned)strtoul(dim, NULL, 0);
		height = width;
		depth = 1;
		dimensions = 2;
	}
	volume = dimensions == 3;
	if (!width || (width & (width - 1)) || width > 2048 ||
	    !height || (height & (height - 1)) || height > 2048 ||
	    !depth || (depth & (depth - 1)) || depth > 2048) {
		fprintf(stderr, "extents must be powers of two <= 2048\n");
		return 2;
	}
	if (strcmp(mode, "rb") && strcmp(mode, "full") &&
	    strcmp(mode, "multi") && strcmp(mode, "fill") &&
	    strcmp(mode, "capacity") && strcmp(mode, "chunk") &&
	    strcmp(mode, "formats")) {
		fprintf(stderr,
			"mode must be \"rb\", \"full\", \"multi\", \"fill\", "
			"\"capacity\", \"chunk\" or \"formats\"\n");
		return 2;
	}
	if (volume && strcmp(mode, "rb") && strcmp(mode, "full")) {
		fprintf(stderr, "native 3D extents support only rb or full mode\n");
		return 2;
	}
	bytes = (size_t)width * height * depth * 4;
	printf("mode %s, %ux%ux%u %s RGBA8, %zu bytes\n", mode, width,
	       height, depth, volume ? "3D" : "2D", bytes);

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
	if (!strcmp(mode, "formats")) {
		rc = run_formats(fd, &info);
		goto out_fd;
	}
	/* "chunk" ignores WxH: the split is a property of the bounce buffer, so
	 * the map size has to be chosen against it rather than by the caller. */
	if (!strcmp(mode, "chunk")) {
		rc = run_chunk(fd, &info, WC3DTEX_BOUNCE_CHUNK_BYTES);
		goto out_fd;
	}
	/* "fill" uses WxH as the tile size to fill the whole pool with. */
	if (!strcmp(mode, "fill")) {
		rc = run_fill(fd, &info, width == height ? width : 256u, 0);
		goto out_fd;
	}
	/* Fixed 256x256 tiles make the strict proof 512 transfers and ensure no
	 * allocation can straddle the jfb 64 MiB bank boundary. */
	if (!strcmp(mode, "capacity")) {
		rc = run_fill(fd, &info, 256u, 1);
		goto out_fd;
	}

	src = malloc(bytes);
	dst = malloc(bytes);
	if (!src || !dst) {
		fprintf(stderr, "out of memory\n");
		goto out_free;
	}
	if (volume)
		fill_volume_pattern(src, width, height, depth);
	else
		fill_pattern(src, width, height);
	memset(dst, 0x5a, bytes);

	memset(&tex, 0, sizeof(tex));
	tex.size = sizeof(tex);
	tex.op = DRM_WILDCAT_TEX_ALLOC;
	tex.format = DRM_WILDCAT_TEX_FORMAT_RGBA8;
	tex.width = width;
	tex.height = height;
	tex.target = volume ? DRM_WILDCAT_TEX_TARGET_3D :
			      DRM_WILDCAT_TEX_TARGET_2D;
	tex.depth = depth;
	if (tex_ioctl(fd, &tex)) {
		perror("TEX_ALLOC");
		goto out_free;
	}
	printf("alloc: %ux%ux%u RGBA8 -> address %#x, %u blocks (%u bytes)\n",
	       width, height, depth, tex.address, tex.blocks,
	       tex.blocks * 2048u);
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

		printf("  first mismatch at byte %u (texel %u = x %u y %u z %u, channel %u): "
		       "want %02x got %02x\n",
		       first_bad, texel, texel % width,
		       (texel / width) % height, texel / (width * height),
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
