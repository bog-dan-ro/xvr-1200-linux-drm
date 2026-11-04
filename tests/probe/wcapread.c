// SPDX-License-Identifier: MIT
/*
 * wcapread -- why do two aperture-read benchmarks disagree?
 *
 * wcreadbench reports 11.7 MB/s pulling the scanout image out of BAR0 with
 * memcpy; wcasibench's vram-rd domain reports 6.6 MB/s.  They differ in three
 * ways at once: the mapping's protection (PROT_READ vs PROT_READ|PROT_WRITE),
 * the offset read (0 vs +64 MB), and the transfer size (one row at a time vs
 * one large block).  This varies them one at a time.
 *
 * READ ONLY.  It never maps the aperture writable and never writes to it, so
 * it is safe to run against a live scanout.
 *
 * Build on the blade:
 *   gcc -O2 -Wall -Wextra -o wcapread wcapread.c
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <sys/mman.h>

#include "../../wildcat_bar_guard.h"

static const char *PATH = "/sys/class/drm/card0/device/resource0";

static double now_s(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

/*
 * `prot` is the mapping protection to request, `off` the byte offset into the
 * aperture, `chunk` the size of each individual memcpy, `total` the bytes per
 * pass.  Repeats for at least min_s and reports the median of `reps`.
 */
static void run(const char *what, int prot, size_t off, size_t chunk,
		size_t total, int reps, double min_s)
{
	size_t map_len = off + total + 4096;
	uint8_t *dst, *bar;
	double best = 1e30, worst = 0, med = 0, t[16];
	int fd, i, j;

	if (reps > 16)
		reps = 16;
	/* A PROT_WRITE mapping needs a writable fd; we still never store. */
	fd = open(PATH, (prot & PROT_WRITE) ? O_RDWR : O_RDONLY);
	if (fd < 0) {
		printf("  %-46s open failed\n", what);
		return;
	}
	bar = mmap(NULL, map_len, prot, MAP_SHARED, fd, 0);
	close(fd);
	if (bar == MAP_FAILED) {
		printf("  %-46s mmap failed (prot %d)\n", what, prot);
		return;
	}
	dst = malloc(total);
	if (!dst) {
		munmap(bar, map_len);
		return;
	}
	memcpy(dst, bar + off, chunk);		/* warm */
	for (i = 0; i < reps; i++) {
		wc_bar_check();
		double t0 = now_s(), dt;
		unsigned long iters = 0;

		do {
			size_t done;

			for (done = 0; done < total; done += chunk) {
				size_t n = chunk;

				if (done + n > total)	/* chunk need not divide total */
					n = total - done;
				memcpy(dst + done, bar + off + done, n);
			}
			iters++;
			dt = now_s() - t0;
		} while (dt < min_s);
		t[i] = dt / iters;
		if (t[i] < best)
			best = t[i];
		if (t[i] > worst)
			worst = t[i];
	}
	for (i = 0; i < reps; i++) {		/* median by counting */
		int lower = 0;

		for (j = 0; j < reps; j++)
			if (t[j] < t[i])
				lower++;
		if (lower == reps / 2)
			med = t[i];
	}
	printf("  %-46s %8.2f ms  %6.2f MB/s  (spread %.1f%%)\n", what,
	       med * 1e3, total / med / 1e6, 100.0 * (worst - best) / med);
	free(dst);
	munmap(bar, map_len);
}

int main(int argc, char **argv)
{
	size_t total = 320u << 10;		/* 320 KiB per pass */
	int sweep = argc > 1 && !strcmp(argv[1], "sweep");
	int reps = (argc > 1 + sweep) ? atoi(argv[1 + sweep]) : 5;
	double min_s = (argc > 2 + sweep) ? atof(argv[2 + sweep]) : 1.0;

	printf("aperture read, %zu KiB per pass, %d reps of >=%.1fs, "
	       "READ-ONLY mappings\n\n", total >> 10, reps, min_s);

	if (sweep) {
		/*
		 * Where does the aperture change speed?  img0 is at 0 and img1
		 * at 0x870000, so everything from ~0x1100000 up is past both
		 * scanout images.  Read-only, so this is safe at any offset.
		 */
		static const size_t offs[] = {
			0, 4u << 20, 8u << 20, 12u << 20, 16u << 20,
			17u << 20, 18u << 20, 20u << 20, 24u << 20,
			28u << 20, 30u << 20, 31u << 20, 32u << 20,
			33u << 20, 40u << 20, 48u << 20, 64u << 20,
			96u << 20, 120u << 20,
		};
		unsigned k;

		printf("offset sweep:\n");
		for (k = 0; k < sizeof(offs) / sizeof(offs[0]); k++) {
			char label[64];

			snprintf(label, sizeof(label), "offset +%zu MiB (0x%zx)",
				 offs[k] >> 20, offs[k]);
			run(label, PROT_READ, offs[k], total, total, reps,
			    min_s);
		}
		return 0;
	}

	printf("vary the offset (PROT_READ, one big memcpy):\n");
	run("offset 0 (the scanout image)", PROT_READ, 0, total, total,
	    reps, min_s);
	run("offset +64 MB (what wcasibench used)", PROT_READ, 64u << 20,
	    total, total, reps, min_s);

	printf("\nvary the protection (one big memcpy; still never stores):\n");
	run("offset 0,      PROT_READ", PROT_READ, 0, total, total, reps,
	    min_s);
	run("offset 0,      PROT_READ|PROT_WRITE", PROT_READ | PROT_WRITE, 0,
	    total, total, reps, min_s);
	run("offset +64 MB, PROT_READ", PROT_READ, 64u << 20, total, total,
	    reps, min_s);
	run("offset +64 MB, PROT_READ|PROT_WRITE", PROT_READ | PROT_WRITE,
	    64u << 20, total, total, reps, min_s);

	printf("\nvary the chunk size (PROT_READ, offset 0):\n");
	run("7680 B per memcpy (wcreadbench's row)", PROT_READ, 0, 7680,
	    total, reps, min_s);
	run("320 KiB per memcpy", PROT_READ, 0, total, total, reps, min_s);
	run("64 B per memcpy", PROT_READ, 0, 64, total, reps, min_s);
	run("8 B per memcpy", PROT_READ, 0, 8, total, reps, min_s);

	return 0;
}
