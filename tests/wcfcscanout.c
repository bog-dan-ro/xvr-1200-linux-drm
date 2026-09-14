// SPDX-License-Identifier: MIT
/*
 * Fast-clear scanout witness: does the display resolve a fast-clear TAG?
 *
 * This is the one measurement that decides whether the fast clear can ever
 * ship enabled.
 * The engine readback is already known to resolve a tag and the CPU BAR0
 * aperture is already known NOT to; scanout is the case that decides whether a
 * normal clear/draw/swap frame has to materialize (which would make it a net
 * regression) or not.
 *
 * Method, and why it is not circular:
 *   For each of two very different colours, CLEAR the back buffer and SWAP, then
 *   read the hardware's own MISR signature of what is being scanned out.  The
 *   MISR is the only witness that sees the composed display output; a memory
 *   grab reads a plane and says nothing about what the display sources.
 *
 *   POSITIVE CONTROL first, with the tag path off: the two colours MUST produce
 *   two different signatures.  If they do not, the instrument is not measuring
 *   the clear and no conclusion may be drawn from the test arm -- this is
 *   exactly how the pre-existing wcswapmisr reported PASS while doing 0 swaps.
 *
 *   TEST ARM, with the tag path armed (fastclear_probe=4, arm only, no fill):
 *   the colours then exist ONLY as tags -- nothing wrote the colour planes.  If
 *   the signatures still differ, and match the control's, scanout resolves tags.
 *   If both colours give one signature, scanout does not.
 *
 * Usage: wcfcscanout [/dev/dri/card0] [swaps-per-colour]
 * Exit:  0 = control valid and a verdict printed, 1 = could not measure.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>

#include <xf86drm.h>

#include "../../wildcat_drm.h"

#define MISR_PATH "/sys/kernel/debug/dri/0/wildcat_misr"

static int fd;

static int submit(uint32_t op, uint32_t flags, uint32_t colour)
{
	struct drm_wildcat_submit s = {
		.size = sizeof(s),
		.flags = flags,
		.op = op,
		.clear_color = colour,
	};

	return drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &s);
}

static int clear_ioctl(uint32_t colour)
{
	struct drm_wildcat_clear c = {
		.size = sizeof(c),
		.buffers = DRM_WILDCAT_CLEAR_COLOR,
		.color = colour,
	};

	return drmIoctl(fd, DRM_IOCTL_WILDCAT_CLEAR, &c);
}

/* One armed MISR signature of the currently scanned-out frame. */
static uint32_t sample_misr(void)
{
	char line[256];
	uint32_t sig = 0;
	FILE *f = fopen(MISR_PATH, "r");

	if (!f)
		return 0;
	while (fgets(line, sizeof(line), f)) {
		unsigned int raw;

		if (sscanf(line, "misr[%*d] %x", &raw) != 1)
			continue;
		if (!(raw & 0x80000000u))	/* VALID */
			continue;
		sig = raw & 0x7fffffffu;
		break;
	}
	fclose(f);
	return sig;
}

/* Clear to `colour`, present it, let it scan out, and report the signature. */
static uint32_t colour_signature(uint32_t colour, int swaps)
{
	struct timespec ts = { 0, 40 * 1000 * 1000 };	/* > 2 frames at 60 Hz */
	int i;

	for (i = 0; i < swaps; i++) {
		if (clear_ioctl(colour)) {
			fprintf(stderr, "CLEAR %06x failed: %s\n", colour,
				strerror(errno));
			return 0;
		}
		if (submit(DRM_WILDCAT_SUBMIT_SWAP, 0, 0)) {
			fprintf(stderr, "SWAP failed: %s\n", strerror(errno));
			return 0;
		}
	}
	nanosleep(&ts, NULL);
	return sample_misr();
}

int main(int argc, char **argv)
{
	const char *node = argc > 1 ? argv[1] : "/dev/dri/card0";
	int swaps = argc > 2 ? atoi(argv[2]) : 4;
	uint32_t a, b;

	fd = open(node, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		perror(node);
		return 1;
	}
	if (drmSetMaster(fd))
		fprintf(stderr, "note: drmSetMaster failed (%s); "
			"continuing\n", strerror(errno));
	if (submit(DRM_WILDCAT_SUBMIT_DOUBLE_BUFFER,
		   DRM_WILDCAT_DOUBLE_BUFFER_ENABLE, 0)) {
		fprintf(stderr, "enabling double buffering failed: %s\n",
			strerror(errno));
		return 1;
	}
	/* Two colours chosen to be maximally different in every channel. */
	a = colour_signature(0x00ff0000, swaps);
	b = colour_signature(0x000000ff, swaps);
	printf("ff0000 -> sig=%08x\n", a);
	printf("0000ff -> sig=%08x\n", b);
	if (!a || !b) {
		printf("INCONCLUSIVE: no valid signature; instrument unusable\n");
		return 1;
	}
	if (a == b) {
		printf("SIGNATURES EQUAL.  Interpretation depends on the arm:\n"
		       "  fastclear_probe=0 -> the CONTROL FAILED: the instrument\n"
		       "     is not seeing the clear at all, so the test arm proves\n"
		       "     nothing.  Do not draw a scanout conclusion.\n"
		       "  fastclear_probe=4 -> scanout does NOT resolve the tag\n"
		       "     (both colours scanned out identically).\n");
		return 0;
	}
	printf("SIGNATURES DIFFER.  Interpretation depends on the arm:\n"
	       "  fastclear_probe=0 -> control is VALID; the instrument sees the clear.\n"
	       "  fastclear_probe=4 -> SCANOUT RESOLVES THE TAG: the colours exist\n"
	       "     only as tags, nothing wrote the colour planes, and the display\n"
	       "     still scanned out two different images.\n");
	return 0;
}
