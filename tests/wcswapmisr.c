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

#define DRM_WILDCAT_SUBMIT_CLEAR	2
#define DRM_WILDCAT_SUBMIT_SWAP		3
#define DRM_WILDCAT_SUBMIT_DOUBLE_BUFFER 5
#define DRM_WILDCAT_DOUBLE_BUFFER_ENABLE (1u << 0)

#define DRM_WILDCAT_WAIT_RENDER		(1u << 0)

/* Mirrors struct drm_wildcat_submit exactly; keep in step with wildcat_drm.h. */
struct drm_wildcat_submit {
	__u32 size;
	__u32 flags;
	__u32 op;
	__u32 command_handle;
	__u32 command_offset;
	__u32 command_words;
	__u32 num_entries;
	__u32 clear_color;
	__u64 entries;
	__u64 out_sequence;
};

struct drm_wildcat_wait {
	__u32 size;
	__u32 flags;
	__u64 sequence;
	__u64 timeout_ns;
};

#define DRM_IOCTL_WILDCAT_SUBMIT  DRM_IOWR(DRM_COMMAND_BASE + 0x02, \
					   struct drm_wildcat_submit)
#define DRM_IOCTL_WILDCAT_WAIT	  DRM_IOWR(DRM_COMMAND_BASE + 0x03, \
					   struct drm_wildcat_wait)

_Static_assert(sizeof(struct drm_wildcat_submit) == 48,
	       "submit mirror drifted from wildcat_drm.h");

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
static int nsigs;

static void note_sig(uint32_t v)
{
	int i;

	for (i = 0; i < nsigs; i++)
		if (sigs[i] == v)
			return;
	if (nsigs < MAX_SIGS)
		sigs[nsigs++] = v;
}

/* Read the four signatures the debugfs file reports, recording each. */
static int sample_misr(const char *path)
{
	char line[128];
	FILE *f = fopen(path, "r");

	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f)) {
		unsigned int v;

		if (sscanf(line, "misr[%*d] %x", &v) == 1)
			note_sig(v);
	}
	fclose(f);
	return 0;
}

/* Set once, before the swap thread starts; read-only thereafter. */
static volatile time_t deadline;
static volatile unsigned long swaps_done;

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
	if (pthread_create(&swapper, NULL, swap_thread, &interval_ms)) {
		perror("pthread_create");
		return 1;
	}
	while (time(NULL) < deadline)
		sample_misr(misr);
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
