// SPDX-License-Identifier: GPL-2.0
/*
 * wcswapmisr — is the double-buffer display switch atomic with respect to
 * scanout?
 *
 * Why this exists: a BAR0 grab reads an IMAGE plane's *memory*, which says
 * nothing about what the display is sourcing, and buffer selection on this
 * hardware is a control-plane FILL rather than a readable register.  So the one
 * failure mode that memory grabs cannot see is a switch that lands mid-scanout,
 * leaving part of the screen sourcing the old plane — which is now the draw
 * target and is being overwritten.  That shows up as the last-drawn content
 * (menu text, in ioquake3) flickering.
 *
 * Method: fill the two buffers with two very different solid colours and swap
 * continuously.  Meanwhile read the frame-signature register (MISR) from
 * debugfs.  With an atomic switch every scanned-out frame is wholly one colour
 * or wholly the other, so the MISR takes exactly TWO distinct values.  A third
 * value is a frame composed of both — i.e. a non-atomic switch.
 *
 *   gcc -O2 -I/usr/include/libdrm -o wcswapmisr wcswapmisr.c -ldrm -lpthread
 *   ./wcswapmisr [seconds] [ms-per-swap] [/dev/dri/card0] [misr-debugfs-path]
 *
 * Self-asserting: it samples the MISR itself and FAILs if more than two
 * distinct signatures appear.  Requires debugfs mounted and root.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include "../wildcat_drm.h"

static int fd;

/*
 * `render` picks the boundary: WAIT_RENDER only advances once something has
 * published the render-finished point, which CLEAR alone never does (only
 * FINISH and SWAP do).  Waiting for RENDER after a bare CLEAR therefore times
 * out — use the source-consumed point there and the render point after SWAP.
 */
static int wait_seq(uint64_t seq, int render)
{
	struct drm_wildcat_wait w = { .size = sizeof(w),
		.flags = render ? DRM_WILDCAT_WAIT_RENDER : 0, .sequence = seq,
		.timeout_ns = 1000000000ULL };

	return drmIoctl(fd, DRM_IOCTL_WILDCAT_WAIT, &w);
}

static int clear_swap(uint32_t colour)
{
	struct drm_wildcat_submit c = { .size = sizeof(c),
		.op = DRM_WILDCAT_SUBMIT_CLEAR, .clear_color = colour };
	struct drm_wildcat_submit s = { .size = sizeof(s),
		.op = DRM_WILDCAT_SUBMIT_SWAP };

	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &c)) {
		perror("CLEAR");
		return -1;
	}
	if (wait_seq(c.out_sequence, 0))
		perror("WAIT after CLEAR");
	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &s)) {
		perror("SWAP");
		return -1;
	}
	if (wait_seq(s.out_sequence, 1))
		perror("WAIT|RENDER after SWAP");
	return 0;
}

/*
 * Collect the distinct frame signatures seen so far.  Two solid colours and an
 * atomic switch can only ever produce two.
 */
#define MAX_SIGS 32
static uint32_t sigs[MAX_SIGS];
static uint64_t sig_first_ns[MAX_SIGS];
static unsigned long sig_first_swaps[MAX_SIGS];
static int nsigs;
static uint32_t baseline_sigs[4];
static int nbaseline;
static unsigned int baseline_skipped;
static int collecting_baseline;
static int first_test_read;
static volatile unsigned long swaps_done;
static uint64_t trace_start_ns;

static uint64_t monotonic_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
}

static void note_sig(uint32_t v)
{
	int i;

	if (collecting_baseline) {
		for (i = 0; i < nbaseline; i++)
			if (baseline_sigs[i] == v)
				return;
		if (nbaseline < 4)
			baseline_sigs[nbaseline++] = v;
		return;
	}
	/* The first debugfs read returns four latched frames.  It can include
	 * a frame scanned out before the first red/blue swap, even though the
	 * read completes after two swaps.  Count it only if it appears again
	 * after this first read; that remains evidence of a real bad frame. */
	if (first_test_read)
		for (i = 0; i < nbaseline; i++)
			if (baseline_sigs[i] == v) {
				baseline_skipped++;
				return;
			}
	for (i = 0; i < nsigs; i++)
		if (sigs[i] == v)
			return;
	if (nsigs < MAX_SIGS) {
		sigs[nsigs] = v;
		sig_first_ns[nsigs] = monotonic_ns() - trace_start_ns;
		sig_first_swaps[nsigs] = swaps_done;
		nsigs++;
	}
}

/*
 * The 30-bit signature field, NOT the raw register.
 *
 * jfb_get_misr@0x00123210 in /solaris9/jfb gates on bit 31 (VALID) and copies
 * out exactly `v & 0x3fffffff` (`sethi %hi(0x3ffffc00),g4; add g4,0x3ff,g4;
 * and g5,g4,g4` at 0x001234d0/0x001234ec/0x001234f0).  Bit 30 is discarded by
 * the vendor without comment and its meaning is unknown, so a raw comparison
 * here could count one frame twice — this test FAILs on a third distinct value,
 * which is exactly the shape a status/toggle bit would break.  tests/wcreg.c
 * has always printed the masked field; this file used to compare the raw word.
 * Both now use the vendor's mask, so they cannot disagree again.
 */
#define MISR_SIG_MASK	0x3fffffffu
#define MISR_VALID	0x80000000u

/* Read the four signatures the debugfs file reports, recording each. */
static int sample_misr(const char *path)
{
	char line[192];
	FILE *f = fopen(path, "r");

	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f)) {
		unsigned int raw, sig;
		char *p;

		if (sscanf(line, "misr[%*d] %x", &raw) != 1)
			continue;
		/*
		 * An unlatched word is not a signature.  The vendor refuses to
		 * report one at all — jfb_get_misr tests bit 31 at 0x001234c4
		 * and returns 4 instead of copying anything out — and counting
		 * it here would be a spurious third distinct value, which is
		 * exactly what this test FAILs on.
		 */
		if (!(raw & MISR_VALID))
			continue;
		/* Prefer the kernel's own masked field when it prints one; fall
		 * back to masking the raw word so an older module still works. */
		p = strstr(line, "sig=");
		if (!p || sscanf(p, "sig=%x", &sig) != 1)
			sig = raw;
		note_sig(sig & MISR_SIG_MASK);
	}
	fclose(f);
	return 0;
}

/* Set once, before the swap thread starts; read-only thereafter. */
static volatile time_t deadline;

static void *swap_thread(void *arg)
{
	int interval_ms = *(int *)arg;
	uint32_t colour = 0x00ff0000;	/* red, then blue */

	while (time(NULL) < deadline) {
		if (clear_swap(colour))
			break;
		colour = (colour == 0x00ff0000) ? 0x000000ff : 0x00ff0000;
		swaps_done++;
		usleep(interval_ms * 1000);
	}
	return NULL;
}

int main(int argc, char **argv)
{
	int seconds = argc > 1 ? atoi(argv[1]) : 20;
	/*
	 * Swap interval in ms.  This MUST be longer than a refresh period or the
	 * experiment proves nothing: with several swaps inside one scanned-out
	 * frame, mixed frames are expected even from a perfectly atomic switch.
	 * At 100 ms (~10 swaps/s against a ~60-76 Hz refresh) most frames contain
	 * no switch at all, so an atomic switch yields exactly TWO signatures.
	 */
	int interval_ms = argc > 2 ? atoi(argv[2]) : 100;
	const char *card = argc > 3 ? argv[3] : "/dev/dri/card0";
	const char *misr = argc > 4 ? argv[4] :
		"/sys/kernel/debug/dri/0/wildcat_misr";
	struct drm_wildcat_submit db = { .size = sizeof(db),
		.op = DRM_WILDCAT_SUBMIT_DOUBLE_BUFFER,
		.flags = DRM_WILDCAT_DOUBLE_BUFFER_ENABLE };
	unsigned long n = 0;
	pthread_t swapper;
	int i;

	fd = open(card, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		perror("open card");
		return 1;
	}
	drmSetMaster(fd);
	/* Establish the old scanout's signatures before the first test swap.
	 * A mixed frame during the test cannot have existed in this baseline. */
	collecting_baseline = 1;
	sample_misr(misr);
	collecting_baseline = 0;

	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &db)) {
		perror("SUBMIT/DOUBLE_BUFFER enable");
		return 1;
	}
	printf("double buffering enabled; swapping two solid colours for %d s "
	       "at %d ms/swap\n", seconds, interval_ms);
	printf("read /sys/kernel/debug/dri/0/wildcat_misr in parallel\n");
	fflush(stdout);

	/*
	 * Swap on a thread, sample on the main thread.
	 *
	 * This has to be concurrent.  Arming the MISR waits for the next vblank,
	 * so a sample taken after a swap *returns* measures the FOLLOWING frame --
	 * a clean one.  The mixed frame is the one already being scanned out when
	 * the switch lands, so only a measurement window that the swap falls
	 * inside can ever see it.  Both single-threaded orderings tried before this
	 * (sample-after-swap, and continuous sampling with a swap timer) stayed in
	 * lockstep -- the swap always landed between windows -- and PASSED with the
	 * bug present.  A test that cannot fail is worthless, so the phase has to
	 * be genuinely independent.
	 */
	deadline = time(NULL) + seconds;
	trace_start_ns = monotonic_ns();
	if (pthread_create(&swapper, NULL, swap_thread, &interval_ms)) {
		perror("pthread_create");
		return 1;
	}
	first_test_read = 1;
	while (time(NULL) < deadline) {
		sample_misr(misr);
		first_test_read = 0;
	}
	pthread_join(swapper, NULL);
	n = swaps_done;

	/* Leave the display single-buffered again so the console comes back on
	 * the plane the rest of the world expects.  Do this before reporting, so
	 * a FAIL still restores the display. */
	db.flags = 0;
	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &db))
		perror("SUBMIT/DOUBLE_BUFFER disable");

	printf("%lu swaps, %d distinct frame signature(s):", n, nsigs);
	for (i = 0; i < nsigs; i++)
		printf(" %08x", sigs[i]);
	printf("\n");
	if (getenv("WCSWAPMISR_TRACE")) {
		printf("pre-swap signature(s):");
		for (i = 0; i < nbaseline; i++)
			printf(" %08x", baseline_sigs[i]);
		printf("; ignored %u matching slot(s) on the first read\n",
		       baseline_skipped);
	}
	if (getenv("WCSWAPMISR_TRACE"))
		for (i = 0; i < nsigs; i++)
			printf("signature %08x first read at +%llu us after %lu completed swaps\n",
			       sigs[i],
			       (unsigned long long)(sig_first_ns[i] / 1000),
			       sig_first_swaps[i]);

	if (nsigs == 0) {
		printf("SKIP: no signature could be read from %s\n", misr);
		return 77;
	}
	if (nsigs > 2) {
		printf("FAIL: %d signatures means %d scanned-out frame(s) mixed "
		       "both planes -- the display switch is not atomic with "
		       "respect to scanout (swap_vblank off or ineffective)\n",
		       nsigs, nsigs - 2);
		return 1;
	}
	printf("PASS: every scanned-out frame was wholly one plane -- the "
	       "display switch is atomic\n");
	return 0;
}
