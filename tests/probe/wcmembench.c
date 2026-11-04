// SPDX-License-Identifier: MIT
/*
 * wcmembench -- XVR-1200 GPU-memory capacity preflight and transfer benchmark.
 *
 * This deliberately lives under tests/probe/: BAR0 and BAR2 are not ordinary
 * RAM and the display-list BAR is not a supported Linux submission backend.
 * Run only on an idle Blade, with X stopped, under benchlock.sh.
 *
 * Nothing is timed until the following correctness gate passes:
 *
 *   - all 32 MiB of BAR2 (display-list SDRAM) are filled with an
 *     address-dependent pattern, read back byte-exact, and restored;
 *   - jfb's 0x58/0x59 engine transfer writes, reads, and restores every word
 *     in one alias-free 16 MiB address period in each of four engine regions
 *     on both Cougars: the full 128 MiB physical framebuffer;
 *   - distinct 1 MiB textures in bank 0 and bank 1 upload/read back byte-exact
 *     without aliasing.  The full 128 MiB texture-capacity proof remains
 *     wc3dtex's strict capacity/fill gate; this program only places the two
 *     timed endpoints after that already-proved bank boundary.
 *
 * BAR2 timings are userspace memcpy to/from the PCI resource mapping.
 * Framebuffer and texture timings are the real engine-transfer ioctls and
 * therefore
 * include the driver's bounce copy, GPU DMA packet, completion wait, and (for
 * readback) copy back to userspace.  Payload bytes are counted once.
 *
 * Build on the Blade:
 *   gcc -O2 -Wall -Wextra -I/usr/include/libdrm \
 *       -o wcmembench tests/probe/wcmembench.c -ldrm
 *
 * Run:
 *   wcmembench --fb-smoke-only
 *   wcmembench --validate-only
 *   wcmembench -r 3 -t 10
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <sys/ioctl.h>
#include <sys/mman.h>

#include <xf86drm.h>

#include "../../wildcat_bar_guard.h"

#include "../../wildcat_drm.h"

#define XVR1200_PCI_DEVICE_ID		0x07a2u
#define XVR1200_FB_BYTES		(128ull << 20)
#define XVR1200_DB_BYTES		(32ull << 20)
#define XVR1200_TEX_BYTES		(128ull << 20)
#define WINDOW_BYTES			(2u << 20)
#define TEX_W				1024u
#define TEX_H				256u
#define TEX_BYTES			((size_t)TEX_W * TEX_H * 4u)
#define TEX_SLOTS_TO_BANK1		65u
#define FB_MIN_WORDS			0x00000200u
#define FB_CHUNK_WORDS			0x00002000u
#define FB_WORD_ALIGNMENT		0x00000800u
#define FB_ENGINE_REGIONS		4u
#define MAX_REPS			31

static int repetitions = 3;
static double min_seconds = 10.0;
static int validate_only;
static int fb_smoke_only;
static uint32_t fb_smoke_offset = UINT32_MAX;
static uint32_t fb_smoke_words = FB_MIN_WORDS;
static volatile uint32_t checksum_sink;
static uint8_t *cache_buffer;
static size_t cache_buffer_bytes = 16u << 20;

static sigjmp_buf fault_env;
static volatile sig_atomic_t fault_armed;
static volatile sig_atomic_t fault_signal;

struct mapped_region {
	const char *name;
	const char *path;
	uint8_t *map;
	size_t bytes;
	uint8_t *snapshot;
	uint8_t *pattern;
	uint8_t *verify;
	int snapshot_valid;
};

struct tex_slot {
	uint32_t address;
	uint32_t blocks;
};

static double now_seconds(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec / 1000000000.0;
}

static void fault_handler(int sig)
{
	fault_signal = sig;
	if (fault_armed)
		siglongjmp(fault_env, 1);
	_exit(128 + sig);
}

static int guarded_memcpy(void *dst, const void *src, size_t bytes)
{
	wc_bar_check();
	fault_signal = 0;
	if (sigsetjmp(fault_env, 1)) {
		fault_armed = 0;
		errno = EFAULT;
		return -1;
	}
	fault_armed = 1;
	memcpy(dst, src, bytes);
	__sync_synchronize();
	fault_armed = 0;
	return 0;
}

static void evict_cpu_cache(void)
{
	size_t i;
	uint32_t v = checksum_sink + 1u;

	for (i = 0; i < cache_buffer_bytes; i += 64) {
		cache_buffer[i] = (uint8_t)(cache_buffer[i] + v);
		v = v * 1664525u + 1013904223u;
	}
	checksum_sink ^= v;
}

/* An invertible 32-bit permutation: different word offsets cannot collide. */
static uint32_t pattern_word(uint32_t index, uint32_t salt)
{
	uint32_t x = index ^ salt;

	x ^= x >> 16;
	x *= 0x7feb352du;
	x ^= x >> 15;
	x *= 0x846ca68bu;
	x ^= x >> 16;
	return x;
}

static void make_pattern(uint8_t *p, size_t bytes, uint32_t salt)
{
	uint32_t *w = (uint32_t *)p;
	size_t i;

	for (i = 0; i < bytes / 4; i++)
		w[i] = pattern_word((uint32_t)i, salt);
}

static size_t first_difference(const uint8_t *a, const uint8_t *b,
			       size_t bytes)
{
	size_t i;

	for (i = 0; i < bytes; i++)
		if (a[i] != b[i])
			return i;
	return bytes;
}

static size_t report_differences(const char *name, const uint8_t *want,
				 const uint8_t *got, size_t bytes)
{
	size_t i, count = 0;

	for (i = 0; i < bytes; i++) {
		if (want[i] == got[i])
			continue;
		if (count < 16)
			fprintf(stderr,
				"  mismatch[%zu] at %#zx: want %02x got %02x\n",
				count, i, want[i], got[i]);
		count++;
	}
	if (count)
		fprintf(stderr, "FAIL: %s has %zu differing byte(s) of %zu\n",
			name, count, bytes);
	return count;
}

static int map_region(struct mapped_region *r, size_t expected)
{
	off_t end;
	int fd;

	fd = open(r->path, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		perror(r->path);
		return -1;
	}
	end = lseek(fd, 0, SEEK_END);
	if (end < 0) {
		perror("resource size");
		close(fd);
		return -1;
	}
	r->bytes = (size_t)end;
	if (r->bytes != expected) {
		fprintf(stderr, "FAIL: %s is %zu bytes, expected %zu\n",
			r->name, r->bytes, expected);
		close(fd);
		return -1;
	}
	r->map = mmap(NULL, r->bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	close(fd);
	if (r->map == MAP_FAILED) {
		r->map = NULL;
		perror(r->path);
		return -1;
	}
	if (posix_memalign((void **)&r->snapshot, 64, r->bytes) ||
	    posix_memalign((void **)&r->pattern, 64, r->bytes) ||
	    posix_memalign((void **)&r->verify, 64, r->bytes)) {
		fprintf(stderr, "out of memory for %s preservation buffers\n", r->name);
		return -1;
	}
	return 0;
}

static int restore_region(struct mapped_region *r, int verify)
{
	size_t bad;

	if (!r->map || !r->snapshot_valid)
		return 0;
	if (guarded_memcpy(r->map, r->snapshot, r->bytes)) {
		fprintf(stderr, "FAIL: fault %d restoring %s\n",
			fault_signal, r->name);
		return -1;
	}
	if (!verify)
		return 0;
	evict_cpu_cache();
	/* This host can return one stale prefetched BAR0 line on the first access
	 * after an engine/CPU write.  Every promoted BAR0 verdict reads twice from
	 * the same mapping and trusts the second pass; preserve that proved rule. */
	if (guarded_memcpy(r->verify, r->map, r->bytes) ||
	    guarded_memcpy(r->verify, r->map, r->bytes)) {
		fprintf(stderr, "FAIL: fault %d verifying %s restore\n",
			fault_signal, r->name);
		return -1;
	}
	bad = first_difference(r->snapshot, r->verify, r->bytes);
	if (bad != r->bytes) {
		fprintf(stderr,
			"FAIL: %s restore differs at byte %#zx: saved %02x got %02x\n",
			r->name, bad, r->snapshot[bad], r->verify[bad]);
		return -1;
	}
	printf("PASS restore: %s returned byte-exact to its original contents\n",
	       r->name);
	return 0;
}

static void unmap_region(struct mapped_region *r)
{
	if (r->map) {
		restore_region(r, 0);
		munmap(r->map, r->bytes);
	}
	free(r->snapshot);
	free(r->pattern);
	free(r->verify);
	memset(r, 0, sizeof(*r));
}

static int capacity_check(struct mapped_region *r, uint32_t salt)
{
	size_t bad;

	printf("\n== capacity preflight: %s (%zu MiB) ==\n",
	       r->name, r->bytes >> 20);
	printf("snapshotting every byte before the destructive alias test...\n");
	if (guarded_memcpy(r->snapshot, r->map, r->bytes)) {
		fprintf(stderr, "FAIL: fault %d snapshotting %s\n",
			fault_signal, r->name);
		return -1;
	}
	r->snapshot_valid = 1;
	make_pattern(r->pattern, r->bytes, salt);
	printf("writing a unique full-span pattern...\n");
	if (guarded_memcpy(r->map, r->pattern, r->bytes)) {
		fprintf(stderr, "FAIL: fault %d writing %s\n",
			fault_signal, r->name);
		restore_region(r, 0);
		return -1;
	}
	evict_cpu_cache();
	printf("double-reading and checking the full span for truncation or aliases...\n");
	if (guarded_memcpy(r->verify, r->map, r->bytes) ||
	    guarded_memcpy(r->verify, r->map, r->bytes)) {
		fprintf(stderr, "FAIL: fault %d reading %s\n",
			fault_signal, r->name);
		restore_region(r, 0);
		return -1;
	}
	bad = first_difference(r->pattern, r->verify, r->bytes);
	if (bad != r->bytes) {
		report_differences(r->name, r->pattern, r->verify, r->bytes);
		restore_region(r, 1);
		return -1;
	}
	printf("PASS capacity: every byte of %s is independently usable (%zu MiB)\n",
	       r->name, r->bytes >> 20);
	return restore_region(r, 1);
}

static int compare_double(const void *ap, const void *bp)
{
	double a = *(const double *)ap;
	double b = *(const double *)bp;

	return (a > b) - (a < b);
}

static void report_rates(const char *name, const char *direction,
			 const double *rates)
{
	double sorted[MAX_REPS], lo, hi, median;

	memcpy(sorted, rates, repetitions * sizeof(*rates));
	qsort(sorted, repetitions, sizeof(*sorted), compare_double);
	lo = sorted[0];
	hi = sorted[repetitions - 1];
	median = sorted[repetitions / 2];
	printf("RESULT %-28s %-8s median %9.2f MB/s  spread %5.1f%%\n",
	       name, direction, median,
	       median ? (hi - lo) * 100.0 / median : 0.0);
}

static int bench_bar_direction(const char *name, uint8_t *device,
			       uint8_t *ram, size_t bytes, int upload)
{
	double rates[MAX_REPS];
	int rep;

	for (rep = 0; rep < repetitions; rep++) {
		double start, elapsed;
		uint64_t iterations = 0;

		evict_cpu_cache();
		start = now_seconds();
		do {
			if (guarded_memcpy(upload ? (void *)device : (void *)ram,
					   upload ? (const void *)ram :
						    (const void *)device,
					   bytes)) {
				fprintf(stderr, "FAIL: signal %d during %s %s\n",
					fault_signal, name,
					upload ? "upload" : "download");
				return -1;
			}
			iterations++;
			elapsed = now_seconds() - start;
		} while (elapsed < min_seconds);
		checksum_sink ^= upload ? device[(rep * 4099u) % bytes] :
					  ram[(rep * 4099u) % bytes];
		rates[rep] = (double)iterations * (double)bytes / elapsed / 1000000.0;
		printf("  %-28s %-8s rep %d: %5llu x %zu KiB in %7.3f s"
		       " = %9.2f MB/s\n",
		       name, upload ? "upload" : "download", rep,
		       (unsigned long long)iterations, bytes >> 10, elapsed,
		       rates[rep]);
	}
	report_rates(name, upload ? "upload" : "download", rates);
	return 0;
}

static int bench_bar_windows(struct mapped_region *r, const size_t *offsets,
			     size_t count)
{
	uint8_t *ram;
	size_t i;
	int rc = -1;

	ram = aligned_alloc(64, WINDOW_BYTES);
	if (!ram) {
		fprintf(stderr, "out of memory for BAR benchmark buffer\n");
		return -1;
	}
	printf("\n== timed transfers: %s ==\n", r->name);
	for (i = 0; i < count; i++) {
		char label[80];
		size_t off = offsets[i];

		if (off + WINDOW_BYTES > r->bytes) {
			fprintf(stderr, "invalid %s window offset %#zx\n", r->name, off);
			goto out;
		}
		memcpy(ram, r->pattern + off, WINDOW_BYTES);
		snprintf(label, sizeof(label), "%s +%zuMiB", r->name, off >> 20);
		if (bench_bar_direction(label, r->map + off, ram,
					WINDOW_BYTES, 1) ||
		    bench_bar_direction(label, r->map + off, ram,
					WINDOW_BYTES, 0))
			goto out;
	}
	rc = restore_region(r, 1);
out:
	free(ram);
	return rc;
}

static int fb_xfer(int fd, uint32_t op, uint32_t cougar, uint32_t region,
		   uint32_t word_offset, uint32_t word_count, uint32_t *data)
{
	struct drm_wildcat_fb_transfer t = {
		.size = sizeof(t),
		.op = op,
		.cougar = cougar,
		.region = region,
		.word_offset = word_offset,
		.word_count = word_count,
		.data = (uintptr_t)data,
		.data_size = (uint64_t)word_count * 4u,
	};
	int rc;

	do {
		rc = ioctl(fd, DRM_IOCTL_WILDCAT_FB_TRANSFER, &t);
	} while (rc < 0 && (errno == EINTR || errno == EAGAIN));
	return rc;
}

struct fb_layout {
	uint32_t first_word;
	uint32_t region_words;
	size_t total_words;
};

static int fb_query(int fd, struct fb_layout *layout)
{
	struct drm_wildcat_fb_transfer t = {
		.size = sizeof(t),
		.op = DRM_WILDCAT_FB_QUERY,
	};
	uint64_t expected;

	if (ioctl(fd, DRM_IOCTL_WILDCAT_FB_TRANSFER, &t))
		return -1;
	expected = (uint64_t)t.word_count * FB_ENGINE_REGIONS * 4u * 2u;
	if (!t.word_count || (t.word_offset & (FB_WORD_ALIGNMENT - 1u)) ||
	    (t.word_count & (FB_MIN_WORDS - 1u)) ||
	    t.data_size != expected) {
		errno = EPROTO;
		return -1;
	}
	layout->first_word = t.word_offset;
	layout->region_words = t.word_count;
	layout->total_words = (size_t)t.word_count * FB_ENGINE_REGIONS * 2u;
	return 0;
}

static size_t fb_snapshot_index(const struct fb_layout *layout,
				uint32_t cougar, uint32_t region,
				uint32_t word_offset)
{
	return ((size_t)cougar * FB_ENGINE_REGIONS + region) *
	       layout->region_words + word_offset - layout->first_word;
}

static uint32_t fb_chunk_words(const struct fb_layout *layout,
			       uint32_t word_offset)
{
	uint32_t count = layout->first_word + layout->region_words -
			 word_offset;
	uint32_t window = 0x10000u - (word_offset & 0xffffu);

	if (count > FB_CHUNK_WORDS)
		count = FB_CHUNK_WORDS;
	if (count > window)
		count = window;
	return count;
}

static void make_fb_pattern(uint32_t *p, uint32_t count, size_t state_word)
{
	uint32_t i;

	for (i = 0; i < count; i++)
		p[i] = pattern_word((uint32_t)(state_word + i), 0x66626d65u);
}

static int restore_framebuffer(int fd, const struct fb_layout *layout,
			       const uint32_t *snapshot, int verify)
{
	uint32_t *back = NULL;
	uint32_t cougar, region, offset;
	int rc = -1;

	back = aligned_alloc(64, (size_t)FB_CHUNK_WORDS * 4u);
	if (!back)
		return -1;
	for (cougar = 0; cougar < 2; cougar++) {
		for (region = 0; region < FB_ENGINE_REGIONS; region++) {
			for (offset = layout->first_word;
			     offset < layout->first_word + layout->region_words; ) {
				uint32_t count = fb_chunk_words(layout, offset);
				size_t index = fb_snapshot_index(layout, cougar,
								 region, offset);

				if (fb_xfer(fd, DRM_WILDCAT_FB_UPLOAD, cougar,
					    region, offset, count,
					    (uint32_t *)snapshot + index)) {
					perror("framebuffer restore upload");
					goto out;
				}
				offset += count;
			}
		}
	}
	if (!verify) {
		rc = 0;
		goto out;
	}
	for (cougar = 0; cougar < 2; cougar++) {
		for (region = 0; region < FB_ENGINE_REGIONS; region++) {
			for (offset = layout->first_word;
			     offset < layout->first_word + layout->region_words; ) {
				uint32_t count = fb_chunk_words(layout, offset);
				size_t index = fb_snapshot_index(layout, cougar,
								 region, offset);
				size_t bad;

				if (fb_xfer(fd, DRM_WILDCAT_FB_READBACK, cougar,
					    region, offset, count, back)) {
					perror("framebuffer restore readback");
					goto out;
				}
				bad = first_difference((const uint8_t *)snapshot +
						       index * 4u,
						       (const uint8_t *)back,
						       (size_t)count * 4u);
				if (bad != (size_t)count * 4u) {
					fprintf(stderr,
						"FAIL: framebuffer restore c%u/r%u/%#x differs at byte %#zx\n",
						cougar, region, offset, bad);
					goto out;
				}
				offset += count;
			}
		}
	}
	printf("PASS restore: complete jfb framebuffer state returned byte-exact\n");
	rc = 0;
out:
	free(back);
	return rc;
}

static int bench_fb_direction(int fd, const char *name, uint32_t cougar,
			      uint32_t region, uint32_t word_offset,
			      uint32_t *data, int upload)
{
	double rates[MAX_REPS];
	int rep;

	for (rep = 0; rep < repetitions; rep++) {
		double start, elapsed;
		uint64_t iterations = 0;

		evict_cpu_cache();
		start = now_seconds();
		do {
			if (fb_xfer(fd,
				    upload ? DRM_WILDCAT_FB_UPLOAD :
					     DRM_WILDCAT_FB_READBACK,
				    cougar, region, word_offset,
				    FB_CHUNK_WORDS, data)) {
				perror(upload ? "FB_UPLOAD" : "FB_READBACK");
				return -1;
			}
			iterations++;
			elapsed = now_seconds() - start;
		} while (elapsed < min_seconds);
		checksum_sink ^= data[(rep * 4099u) % FB_CHUNK_WORDS];
		rates[rep] = (double)iterations * FB_CHUNK_WORDS * 4.0 /
			     elapsed / 1000000.0;
		printf("  %-28s %-8s rep %d: %5llu x %zu KiB in %7.3f s"
		       " = %9.2f MB/s\n",
		       name, upload ? "upload" : "download", rep,
		       (unsigned long long)iterations,
		       ((size_t)FB_CHUNK_WORDS * 4u) >> 10, elapsed,
		       rates[rep]);
	}
	report_rates(name, upload ? "upload" : "download", rates);
	return 0;
}

static int fb_route_matrix_probe(int fd, const struct fb_layout *layout,
				 uint32_t word_offset, uint32_t *work,
				 uint32_t *back)
{
	uint32_t *original;
	uint32_t cougar, region, source_cougar, source_region;
	int writes_started = 0, rc = -1;

	original = aligned_alloc(64, 2u * FB_ENGINE_REGIONS *
				 FB_MIN_WORDS * sizeof(*original));
	if (!original)
		return -1;
	for (cougar = 0; cougar < 2; cougar++) {
		for (region = 0; region < FB_ENGINE_REGIONS; region++) {
			size_t slot = (size_t)(cougar * FB_ENGINE_REGIONS + region) *
				      FB_MIN_WORDS;

			if (fb_xfer(fd, DRM_WILDCAT_FB_READBACK, cougar, region,
				    word_offset, FB_MIN_WORDS, original + slot)) {
				perror("framebuffer route-matrix snapshot");
				goto out;
			}
		}
	}
	for (cougar = 0; cougar < 2; cougar++) {
		for (region = 0; region < FB_ENGINE_REGIONS; region++) {
			make_fb_pattern(work, FB_MIN_WORDS,
					fb_snapshot_index(layout, cougar, region,
							  word_offset));
			writes_started = 1;
			if (fb_xfer(fd, DRM_WILDCAT_FB_UPLOAD, cougar, region,
				    word_offset, FB_MIN_WORDS, work)) {
				perror("framebuffer route-matrix upload");
				goto restore;
			}
		}
	}
	printf("simultaneous route map at word %#x:\n", word_offset);
	for (cougar = 0; cougar < 2; cougar++) {
		for (region = 0; region < FB_ENGINE_REGIONS; region++) {
			int source = -1;

			if (fb_xfer(fd, DRM_WILDCAT_FB_READBACK, cougar, region,
				    word_offset, FB_MIN_WORDS, back)) {
				perror("framebuffer route-matrix readback");
				goto restore;
			}
			for (source_cougar = 0; source_cougar < 2;
			     source_cougar++) {
				for (source_region = 0;
				     source_region < FB_ENGINE_REGIONS;
				     source_region++) {
					make_fb_pattern(work, FB_MIN_WORDS,
						fb_snapshot_index(layout,
							source_cougar,
							source_region,
							word_offset));
					if (first_difference((uint8_t *)work,
							     (uint8_t *)back,
							     (size_t)FB_MIN_WORDS * 4u) ==
							     (size_t)FB_MIN_WORDS * 4u)
						source = source_cougar *
							 FB_ENGINE_REGIONS +
							 source_region;
				}
			}
			if (source < 0)
				printf("  C%u/R%u <- unknown\n", cougar, region);
			else
				printf("  C%u/R%u <- C%d/R%d\n", cougar, region,
				       source / FB_ENGINE_REGIONS,
				       source % FB_ENGINE_REGIONS);
		}
	}
	rc = 0;
restore:
	if (writes_started) {
		for (cougar = 0; cougar < 2; cougar++) {
			for (region = 0; region < FB_ENGINE_REGIONS; region++) {
				size_t slot =
					(size_t)(cougar * FB_ENGINE_REGIONS + region) *
					FB_MIN_WORDS;

				if (fb_xfer(fd, DRM_WILDCAT_FB_UPLOAD, cougar,
					    region, word_offset, FB_MIN_WORDS,
					    original + slot)) {
					perror("framebuffer route-matrix restore");
					rc = -1;
				}
			}
		}
	}
out:
	free(original);
	return rc;
}

static int framebuffer_check_and_bench(int fd,
				       const struct drm_wildcat_get_info *info)
{
	struct fb_layout layout;
	uint32_t *snapshot = NULL, *work = NULL, *back = NULL;
	uint32_t *smoke_original = NULL;
	uint32_t cougar, region, offset;
	uint32_t smoke_cougar = 0, smoke_region = 0, smoke_offset;
	uint64_t state_bytes;
	int smoke_saved = 0, snapshot_complete = 0, rc = -1;

	if (!(info->features & DRM_WILDCAT_FEATURE_FB_TRANSFER)) {
		fprintf(stderr, "FAIL: engine framebuffer transfer feature absent\n");
		return -1;
	}
	if (fb_query(fd, &layout)) {
		perror("framebuffer QUERY");
		return -1;
	}
	state_bytes = (uint64_t)layout.total_words * sizeof(uint32_t);
	work = aligned_alloc(64, (size_t)FB_CHUNK_WORDS * 4u);
	back = aligned_alloc(64, (size_t)FB_CHUNK_WORDS * 4u);
	smoke_original = aligned_alloc(64, (size_t)FB_CHUNK_WORDS * 4u);
	if (!work || !back || !smoke_original) {
		fprintf(stderr, "out of memory for framebuffer engine preflight\n");
		goto out;
	}

	printf("\n== framebuffer PM-engine smoke: producer-valid 8 KiB allocation in every engine region ==\n");
	printf("QUERY: first=%#x words/region=%#x physical=%.3f MiB\n",
	       layout.first_word, layout.region_words,
	       (double)state_bytes / (1024.0 * 1024.0));
	/* Default to the first producer-valid word in the rotated physical period;
	 * a diagnostic override is accepted only when the whole transfer remains
	 * inside that period. */
	smoke_offset = fb_smoke_offset == UINT32_MAX ?
		       layout.first_word : fb_smoke_offset;
	if (smoke_offset < layout.first_word ||
	    smoke_offset + fb_smoke_words >
	    layout.first_word + layout.region_words)
		smoke_offset = layout.first_word;
	for (smoke_cougar = 0; smoke_cougar < 2; smoke_cougar++) {
		for (smoke_region = 0; smoke_region < FB_ENGINE_REGIONS;
		     smoke_region++) {
			if (fb_xfer(fd, DRM_WILDCAT_FB_READBACK,
				    smoke_cougar, smoke_region, smoke_offset,
				    fb_smoke_words, smoke_original)) {
				perror("framebuffer smoke snapshot");
				goto out;
			}
			smoke_saved = 1;
			make_fb_pattern(work, fb_smoke_words,
					fb_snapshot_index(&layout, smoke_cougar,
							  smoke_region,
							  smoke_offset));
			if (fb_xfer(fd, DRM_WILDCAT_FB_UPLOAD,
				    smoke_cougar, smoke_region, smoke_offset,
				    fb_smoke_words, work) ||
			    fb_xfer(fd, DRM_WILDCAT_FB_READBACK,
				    smoke_cougar, smoke_region, smoke_offset,
				    fb_smoke_words, back) ||
			    first_difference((uint8_t *)work, (uint8_t *)back,
					     (size_t)fb_smoke_words * 4u) !=
					     (size_t)fb_smoke_words * 4u) {
				fprintf(stderr,
					"FAIL: framebuffer smoke round trip C%u/R%u\n",
					smoke_cougar, smoke_region);
				goto out;
			}
			if (fb_xfer(fd, DRM_WILDCAT_FB_UPLOAD,
				    smoke_cougar, smoke_region, smoke_offset,
				    fb_smoke_words, smoke_original) ||
			    fb_xfer(fd, DRM_WILDCAT_FB_READBACK,
				    smoke_cougar, smoke_region, smoke_offset,
				    fb_smoke_words, back) ||
			    first_difference((uint8_t *)smoke_original,
					     (uint8_t *)back,
					     (size_t)fb_smoke_words * 4u) !=
					     (size_t)fb_smoke_words * 4u) {
				fprintf(stderr,
					"FAIL: framebuffer smoke restore C%u/R%u\n",
					smoke_cougar, smoke_region);
				goto out;
			}
			smoke_saved = 0;
			printf("PASS smoke: C%u/R%u/%#x (%u words) restored byte-exact\n",
			       smoke_cougar, smoke_region, smoke_offset,
			       fb_smoke_words);
		}
	}
	if (fb_route_matrix_probe(fd, &layout, smoke_offset, work, back))
		goto out;
	if (fb_smoke_only) {
		rc = 0;
		goto out;
	}

	snapshot = aligned_alloc(64, layout.total_words * sizeof(*snapshot));
	if (!snapshot) {
		fprintf(stderr, "out of memory for %.3f MiB framebuffer snapshot\n",
			(double)state_bytes / (1024.0 * 1024.0));
		goto out;
	}

	printf("\n== capacity preflight: complete alias-free framebuffer period ==\n");
	printf("snapshotting %.3f MiB of Cougar/region state through opcode 0x59...\n",
	       (double)state_bytes / (1024.0 * 1024.0));
	for (cougar = 0; cougar < 2; cougar++) {
		for (region = 0; region < FB_ENGINE_REGIONS; region++) {
			for (offset = layout.first_word;
			     offset < layout.first_word + layout.region_words; ) {
				uint32_t count = fb_chunk_words(&layout, offset);
				size_t index = fb_snapshot_index(&layout, cougar,
								 region, offset);

				if (fb_xfer(fd, DRM_WILDCAT_FB_READBACK, cougar,
					    region, offset, count,
					    snapshot + index)) {
					perror("framebuffer snapshot");
					goto out;
				}
				offset += count;
			}
		}
	}
	snapshot_complete = 1;
	printf("writing a unique address-dependent pattern through opcode 0x58...\n");
	for (cougar = 0; cougar < 2; cougar++) {
		for (region = 0; region < FB_ENGINE_REGIONS; region++) {
			for (offset = layout.first_word;
			     offset < layout.first_word + layout.region_words; ) {
				uint32_t count = fb_chunk_words(&layout, offset);
				size_t index = fb_snapshot_index(&layout, cougar,
								 region, offset);

				make_fb_pattern(work, count, index);
				if (fb_xfer(fd, DRM_WILDCAT_FB_UPLOAD, cougar,
					    region, offset, count, work)) {
					perror("framebuffer pattern upload");
					goto out;
				}
				offset += count;
			}
		}
	}
	printf("reading every Cougar/region back and checking independence...\n");
	for (cougar = 0; cougar < 2; cougar++) {
		for (region = 0; region < FB_ENGINE_REGIONS; region++) {
			for (offset = layout.first_word;
			     offset < layout.first_word + layout.region_words; ) {
				uint32_t count = fb_chunk_words(&layout, offset);
				size_t index = fb_snapshot_index(&layout, cougar,
								 region, offset);
				size_t bad;

				make_fb_pattern(work, count, index);
				if (fb_xfer(fd, DRM_WILDCAT_FB_READBACK, cougar,
					    region, offset, count, back)) {
					perror("framebuffer pattern readback");
					goto out;
				}
				bad = first_difference((uint8_t *)work,
						       (uint8_t *)back,
						       (size_t)count * 4u);
				if (bad != (size_t)count * 4u) {
					fprintf(stderr,
						"FAIL: framebuffer c%u/r%u/%#x differs at byte %#zx\n",
						cougar, region, offset, bad);
					goto out;
				}
				offset += count;
			}
		}
	}
	printf("PASS capacity: every word of the %.3f MiB physical framebuffer is independently usable\n",
	       (double)state_bytes / (1024.0 * 1024.0));
	if (restore_framebuffer(fd, &layout, snapshot, 1))
		goto out;
	if (validate_only) {
		rc = 0;
		goto out;
	}

	printf("\n== timed transfers: framebuffer engine regions ==\n");
	for (cougar = 0; cougar < 2; cougar++) {
		for (region = 0; region < FB_ENGINE_REGIONS; region++) {
			char label[80];
			size_t index = fb_snapshot_index(&layout, cougar, region,
							 layout.first_word);
			size_t bad;

			make_fb_pattern(work, FB_CHUNK_WORDS, index);
			snprintf(label, sizeof(label), "framebuffer C%u region%u",
				 cougar, region);
			if (bench_fb_direction(fd, label, cougar, region,
					       layout.first_word, work, 1) ||
			    bench_fb_direction(fd, label, cougar, region,
					       layout.first_word, back, 0))
				goto out;
			bad = first_difference((uint8_t *)work, (uint8_t *)back,
					       (size_t)FB_CHUNK_WORDS * 4u);
			if (bad != (size_t)FB_CHUNK_WORDS * 4u) {
				fprintf(stderr,
					"FAIL: timed %s download differs at %#zx\n",
					label, bad);
				goto out;
			}
			if (fb_xfer(fd, DRM_WILDCAT_FB_UPLOAD, cougar, region,
				    layout.first_word, FB_CHUNK_WORDS,
				    snapshot + index)) {
				perror("timed framebuffer restore");
				goto out;
			}
		}
	}
	rc = 0;
out:
	if (snapshot_complete && rc)
		restore_framebuffer(fd, &layout, snapshot, 1);
	if (smoke_saved)
		fb_xfer(fd, DRM_WILDCAT_FB_UPLOAD, smoke_cougar,
			smoke_region, smoke_offset, fb_smoke_words,
			smoke_original);
	free(snapshot);
	free(work);
	free(back);
	free(smoke_original);
	return rc;
}

static int tex_ioctl_retry(int fd, struct drm_wildcat_texture *t)
{
	int rc;

	do {
		rc = ioctl(fd, DRM_IOCTL_WILDCAT_TEXTURE, t);
	} while (rc < 0 && (errno == EINTR || errno == EAGAIN));
	return rc;
}

static int tex_alloc(int fd, struct tex_slot *s)
{
	struct drm_wildcat_texture t = {
		.size = sizeof(t),
		.op = DRM_WILDCAT_TEX_ALLOC,
		.format = DRM_WILDCAT_TEX_FORMAT_RGBA8,
		.width = TEX_W,
		.height = TEX_H,
		/* ABI 1.21 added target/depth and validates both.  A zeroed
		 * target is not "unspecified", it is invalid, so every caller
		 * must say 2D/depth 1 explicitly or ALLOC returns -EINVAL. */
		.target = DRM_WILDCAT_TEX_TARGET_2D,
		.depth = 1,
	};

	if (tex_ioctl_retry(fd, &t))
		return -1;
	s->address = t.address;
	s->blocks = t.blocks;
	return 0;
}

static int tex_free(int fd, const struct tex_slot *s)
{
	struct drm_wildcat_texture t = {
		.size = sizeof(t),
		.op = DRM_WILDCAT_TEX_FREE,
		.format = DRM_WILDCAT_TEX_FORMAT_RGBA8,
		.width = TEX_W,
		.height = TEX_H,
		.address = s->address,
		.target = DRM_WILDCAT_TEX_TARGET_2D,
		.depth = 1,
	};

	return tex_ioctl_retry(fd, &t);
}

static int tex_xfer(int fd, const struct tex_slot *s, uint32_t op, void *data)
{
	struct drm_wildcat_texture t = {
		.size = sizeof(t),
		.op = op,
		.format = DRM_WILDCAT_TEX_FORMAT_RGBA8,
		.width = TEX_W,
		.height = TEX_H,
		.address = s->address,
		.data = (uintptr_t)data,
		.data_size = TEX_BYTES,
		.target = DRM_WILDCAT_TEX_TARGET_2D,
		.depth = 1,
	};

	return tex_ioctl_retry(fd, &t);
}

static int bench_tex_direction(int fd, const char *name,
			       const struct tex_slot *slot, uint8_t *data,
			       int upload)
{
	double rates[MAX_REPS];
	int rep;

	for (rep = 0; rep < repetitions; rep++) {
		double start, elapsed;
		uint64_t iterations = 0;

		evict_cpu_cache();
		start = now_seconds();
		do {
			if (tex_xfer(fd, slot,
				     upload ? DRM_WILDCAT_TEX_UPLOAD :
					      DRM_WILDCAT_TEX_READBACK,
				     data)) {
				perror(upload ? "TEX_UPLOAD" : "TEX_READBACK");
				return -1;
			}
			iterations++;
			elapsed = now_seconds() - start;
		} while (elapsed < min_seconds);
		checksum_sink ^= data[(rep * 4099u) % TEX_BYTES];
		rates[rep] = (double)iterations * (double)TEX_BYTES /
			     elapsed / 1000000.0;
		printf("  %-28s %-8s rep %d: %5llu x %zu KiB in %7.3f s"
		       " = %9.2f MB/s\n",
		       name, upload ? "upload" : "download", rep,
		       (unsigned long long)iterations, TEX_BYTES >> 10, elapsed,
		       rates[rep]);
	}
	report_rates(name, upload ? "upload" : "download", rates);
	return 0;
}

static int texture_check_and_bench(int fd,
				   const struct drm_wildcat_get_info *info)
{
	struct tex_slot slots[TEX_SLOTS_TO_BANK1] = { 0 };
	uint8_t *bank0 = NULL, *bank1 = NULL, *back = NULL;
	unsigned allocated = 0, i;
	size_t bad;
	int rc = -1;

	if (!(info->features & DRM_WILDCAT_FEATURE_TEXTURE) ||
	    info->tex_pool_bytes != XVR1200_TEX_BYTES ||
	    info->max_texture_bytes < TEX_BYTES) {
		fprintf(stderr,
			"FAIL: texture benchmark needs the 128 MiB pool and a 1 MiB transfer limit\n");
		return -1;
	}
	bank0 = aligned_alloc(64, TEX_BYTES);
	bank1 = aligned_alloc(64, TEX_BYTES);
	back = aligned_alloc(64, TEX_BYTES);
	if (!bank0 || !bank1 || !back) {
		fprintf(stderr, "out of memory for texture benchmark\n");
		goto out;
	}
	make_pattern(bank0, TEX_BYTES, 0x74657830u);
	make_pattern(bank1, TEX_BYTES, 0x74657831u);

	printf("\n== texture bank-boundary preflight ==\n");
	for (i = 0; i < TEX_SLOTS_TO_BANK1; i++) {
		if (tex_alloc(fd, &slots[i])) {
			perror("TEX_ALLOC");
			goto out;
		}
		allocated++;
	}
	printf("bank-0 endpoint %#x; bank-1 endpoint %#x after %u MiB held\n",
	       slots[0].address, slots[64].address, 64u);
	if ((slots[0].address & 0x80000000u) ||
	    !(slots[64].address & 0x80000000u) ||
	    (slots[64].address & 0x7fffffffu)) {
		fprintf(stderr, "FAIL: allocations did not straddle the canonical bank boundary\n");
		goto out;
	}
	if (tex_xfer(fd, &slots[0], DRM_WILDCAT_TEX_UPLOAD, bank0) ||
	    tex_xfer(fd, &slots[64], DRM_WILDCAT_TEX_UPLOAD, bank1)) {
		perror("texture preflight upload");
		goto out;
	}
	memset(back, 0, TEX_BYTES);
	if (tex_xfer(fd, &slots[0], DRM_WILDCAT_TEX_READBACK, back)) {
		perror("texture bank0 preflight readback");
		goto out;
	}
	bad = first_difference(bank0, back, TEX_BYTES);
	if (bad != TEX_BYTES) {
		fprintf(stderr, "FAIL: texture bank0 differs at byte %#zx\n", bad);
		goto out;
	}
	memset(back, 0, TEX_BYTES);
	if (tex_xfer(fd, &slots[64], DRM_WILDCAT_TEX_READBACK, back)) {
		perror("texture bank1 preflight readback");
		goto out;
	}
	bad = first_difference(bank1, back, TEX_BYTES);
	if (bad != TEX_BYTES) {
		fprintf(stderr, "FAIL: texture bank1 differs at byte %#zx\n", bad);
		goto out;
	}
	printf("PASS texture preflight: bank 0 and bank 1 are byte-exact and independent\n");
	if (validate_only) {
		rc = 0;
		goto out;
	}

	printf("\n== timed transfers: mirrored texture RAM ==\n");
	if (bench_tex_direction(fd, "texture bank0 +0MiB", &slots[0],
				bank0, 1) ||
	    bench_tex_direction(fd, "texture bank0 +0MiB", &slots[0],
				back, 0) ||
	    bench_tex_direction(fd, "texture bank1 +64MiB", &slots[64],
				bank1, 1) ||
	    bench_tex_direction(fd, "texture bank1 +64MiB", &slots[64],
				back, 0))
		goto out;
	/* Timed downloads must still have returned the most recently uploaded
	 * bank-1 pattern, not merely completed. */
	bad = first_difference(bank1, back, TEX_BYTES);
	if (bad != TEX_BYTES) {
		fprintf(stderr, "FAIL: timed texture bank1 download differs at %#zx\n", bad);
		goto out;
	}
	rc = 0;
out:
	for (i = allocated; i-- > 0; )
		if (tex_free(fd, &slots[i]))
			perror("TEX_FREE");
	free(bank0);
	free(bank1);
	free(back);
	return rc;
}

static void usage(const char *p)
{
	fprintf(stderr,
		"usage: %s [-r repetitions] [-t minimum-seconds] [--fb-smoke-only] [--fb-smoke-offset word] [--fb-smoke-words count] [--validate-only] [drm-node]\n",
		p);
}

int main(int argc, char **argv)
{
	const char *node = "/dev/dri/card0";
	const size_t db_offsets[] = { 0, 15u << 20, 30u << 20 };
	struct mapped_region db = {
		.name = "display-list BAR2",
		.path = "/sys/class/drm/card0/device/resource2",
	};
	struct drm_wildcat_get_info info = { .size = sizeof(info) };
	struct sigaction sa;
	int fd = -1, i, rc = 1;

	setvbuf(stdout, NULL, _IOLBF, 0);
	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-r") && i + 1 < argc)
			repetitions = atoi(argv[++i]);
		else if (!strcmp(argv[i], "-t") && i + 1 < argc)
			min_seconds = strtod(argv[++i], NULL);
		else if (!strcmp(argv[i], "--validate-only"))
			validate_only = 1;
		else if (!strcmp(argv[i], "--fb-smoke-only"))
			fb_smoke_only = 1;
		else if (!strcmp(argv[i], "--fb-smoke-offset") && i + 1 < argc) {
			char *end;
			unsigned long value = strtoul(argv[++i], &end, 0);

			if (*end || value > UINT32_MAX) {
				usage(argv[0]);
				return 2;
			}
			fb_smoke_offset = (uint32_t)value;
		}
		else if (!strcmp(argv[i], "--fb-smoke-words") && i + 1 < argc) {
			char *end;
			unsigned long value = strtoul(argv[++i], &end, 0);

			if (*end || value < FB_MIN_WORDS ||
			    value > FB_CHUNK_WORDS ||
			    (value & (FB_MIN_WORDS - 1u))) {
				usage(argv[0]);
				return 2;
			}
			fb_smoke_words = (uint32_t)value;
		}
		else if (argv[i][0] != '-')
			node = argv[i];
		else {
			usage(argv[0]);
			return 2;
		}
	}
	if (repetitions < 1 || repetitions > MAX_REPS || min_seconds <= 0.0) {
		usage(argv[0]);
		return 2;
	}
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = fault_handler;
	sigemptyset(&sa.sa_mask);
	sigaction(SIGBUS, &sa, NULL);
	sigaction(SIGSEGV, &sa, NULL);
	cache_buffer = aligned_alloc(64, cache_buffer_bytes);
	if (!cache_buffer) {
		fprintf(stderr, "out of memory for cache-eviction buffer\n");
		return 1;
	}

	fd = open(node, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		perror(node);
		goto out;
	}
	if (ioctl(fd, DRM_IOCTL_WILDCAT_GET_INFO, &info)) {
		perror("GET_INFO");
		goto out;
	}
	if (drmSetMaster(fd)) {
		perror("drmSetMaster");
		goto out;
	}
	printf("wcmembench -- XVR-1200 memory-region transfer benchmark\n");
	printf("mode=%s reps=%d min_time=%.1fs payload bytes counted once\n",
	       fb_smoke_only ? "framebuffer smoke only" :
	       validate_only ? "validation only" : "validation then timing",
	       repetitions, min_seconds);
	printf("ABI %u.%u PCI %#x cougars %u features %#llx\n",
	       info.abi_major, info.abi_minor, info.pci_device_id,
	       info.num_cougars, (unsigned long long)info.features);
	printf("reported: framebuffer %llu MiB, logical mirrored texture %llu MiB"
	       " (%llu MiB physical across two Cougars)\n",
	       (unsigned long long)(info.vram_bytes >> 20),
	       (unsigned long long)(info.tex_pool_bytes >> 20),
	       (unsigned long long)((info.tex_pool_bytes * info.num_cougars) >> 20));
	if (info.pci_device_id != XVR1200_PCI_DEVICE_ID ||
	    info.num_cougars != 2 || info.vram_bytes != XVR1200_FB_BYTES ||
	    info.tex_pool_bytes != XVR1200_TEX_BYTES) {
		fprintf(stderr, "FAIL: this strict benchmark requires an XVR-1200 with full capacities\n");
		goto out;
	}
	if (fb_smoke_only) {
		if (framebuffer_check_and_bench(fd, &info))
			goto out;
		printf("\nPASS: bounded framebuffer PM-engine smoke completed and restored\n");
		rc = 0;
		goto out;
	}
	if (map_region(&db, XVR1200_DB_BYTES) ||
	    capacity_check(&db, 0x64626d65u))
		goto out;
	if (framebuffer_check_and_bench(fd, &info))
		goto out;
	if (texture_check_and_bench(fd, &info))
		goto out;
	if (!validate_only &&
	    bench_bar_windows(&db, db_offsets,
			      sizeof(db_offsets) / sizeof(db_offsets[0])))
		goto out;
	printf("\nPASS: every capacity preflight and requested transfer benchmark completed\n");
	rc = 0;
out:
	unmap_region(&db);
	if (fd >= 0)
		close(fd);
	free(cache_buffer);
	return rc;
}
