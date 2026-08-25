// SPDX-License-Identifier: MIT
/*
 * Hardware VRT and legacy page-flip probe for wildcat_kms.
 *
 * It first waits for real DRM vblanks, then alternates two dumb framebuffers
 * through DRM_MODE_PAGE_FLIP_EVENT and finally flips back to the original fb.
 *
 *   cc -O2 -Wall -Wextra -I/usr/include/libdrm -o wcvblank wcvblank.c -ldrm
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <xf86drm.h>
#include <xf86drmMode.h>

#define VBLANK_WAITS 120
#define PAGE_FLIPS 60
#define ENGINE_DEBUGFS "/sys/kernel/debug/dri/0/wildcat_engine"

struct dumb_fb {
	uint32_t handle;
	uint32_t fb_id;
	uint32_t pitch;
	uint64_t size;
	void *map;
};

struct flip_state {
	int done;
	unsigned int frame;
};

static double elapsed(const struct timespec *a, const struct timespec *b)
{
	return (double)(b->tv_sec - a->tv_sec) +
	       (double)(b->tv_nsec - a->tv_nsec) / 1000000000.0;
}

static int read_scanout_queries(unsigned int *queries)
{
	char line[256];
	FILE *file = fopen(ENGINE_DEBUGFS, "r");

	if (!file) {
		perror(ENGINE_DEBUGFS);
		return -1;
	}
	while (fgets(line, sizeof(line), file)) {
		if (sscanf(line, "scanout_timestamp %u queries", queries) == 1) {
			fclose(file);
			return 0;
		}
	}
	fclose(file);
	fprintf(stderr, "scanout_timestamp line missing from %s\n",
		ENGINE_DEBUGFS);
	return -1;
}

static void page_flip_handler(int fd, unsigned int frame,
			      unsigned int sec, unsigned int usec, void *data)
{
	struct flip_state *state = data;

	(void)fd;
	(void)sec;
	(void)usec;
	state->frame = frame;
	state->done = 1;
}

static int wait_flip(int fd, struct flip_state *state)
{
	drmEventContext event = {
		.version = DRM_EVENT_CONTEXT_VERSION,
		.page_flip_handler = page_flip_handler,
	};
	struct pollfd pfd = { .fd = fd, .events = POLLIN };

	while (!state->done) {
		int ret = poll(&pfd, 1, 1000);

		if (ret < 0 && errno == EINTR)
			continue;
		if (ret <= 0) {
			fprintf(stderr, "page-flip event %s\n",
				ret ? strerror(errno) : "timed out");
			return -1;
		}
		if (drmHandleEvent(fd, &event)) {
			perror("drmHandleEvent");
			return -1;
		}
	}
	return 0;
}

static int make_fb(int fd, uint32_t width, uint32_t height, uint32_t color,
		   struct dumb_fb *fb)
{
	struct drm_mode_create_dumb create = {
		.width = width,
		.height = height,
		.bpp = 32,
	};
	struct drm_mode_map_dumb map = { 0 };
	uint32_t x, y;

	if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &create)) {
		perror("DRM_IOCTL_MODE_CREATE_DUMB");
		return -1;
	}
	fb->handle = create.handle;
	fb->pitch = create.pitch;
	fb->size = create.size;
	if (drmModeAddFB(fd, width, height, 24, 32, fb->pitch, fb->handle,
			 &fb->fb_id)) {
		perror("drmModeAddFB");
		return -1;
	}
	map.handle = fb->handle;
	if (drmIoctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &map)) {
		perror("DRM_IOCTL_MODE_MAP_DUMB");
		return -1;
	}
	fb->map = mmap(NULL, fb->size, PROT_READ | PROT_WRITE, MAP_SHARED,
		       fd, map.offset);
	if (fb->map == MAP_FAILED) {
		fb->map = NULL;
		perror("mmap dumb fb");
		return -1;
	}
	for (y = 0; y < height; y++) {
		uint32_t *row = (uint32_t *)((uint8_t *)fb->map + y * fb->pitch);

		for (x = 0; x < width; x++)
			row[x] = color ^ (((x ^ y) & 0x20) ? 0x00101010 : 0);
	}
	return 0;
}

static void destroy_fb(int fd, struct dumb_fb *fb)
{
	struct drm_mode_destroy_dumb destroy = { .handle = fb->handle };

	if (fb->map)
		munmap(fb->map, fb->size);
	if (fb->fb_id)
		drmModeRmFB(fd, fb->fb_id);
	if (fb->handle)
		drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy);
}

int main(int argc, char **argv)
{
	const char *node = argc > 1 ? argv[1] : "/dev/dri/card0";
	struct dumb_fb fb[2] = { 0 };
	drmModeCrtc *crtc = NULL;
	drmModeRes *res = NULL;
	struct timespec t0, t1;
	drmVBlank vbl = { 0 };
	unsigned int previous = 0;
	unsigned int scanout_before, scanout_after;
	double seconds, hz;
	int fd, i, ret = 1;
	int master = 0;

	fd = open(node, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		perror(node);
		return 1;
	}
	if (read_scanout_queries(&scanout_before))
		goto out;

	clock_gettime(CLOCK_MONOTONIC, &t0);
	for (i = 0; i < VBLANK_WAITS; i++) {
		memset(&vbl, 0, sizeof(vbl));
		vbl.request.type = DRM_VBLANK_RELATIVE;
		vbl.request.sequence = 1;
		if (drmWaitVBlank(fd, &vbl)) {
			perror("drmWaitVBlank");
			goto out;
		}
		if (i && (uint32_t)(vbl.reply.sequence - previous) != 1) {
			fprintf(stderr, "non-consecutive vblank: %u -> %u\n",
				previous, vbl.reply.sequence);
			goto out;
		}
		previous = vbl.reply.sequence;
	}
	clock_gettime(CLOCK_MONOTONIC, &t1);
	seconds = elapsed(&t0, &t1);
	hz = VBLANK_WAITS / seconds;
	if (hz < 40.0 || hz > 100.0) {
		fprintf(stderr, "implausible VRT rate %.3f Hz\n", hz);
		goto out;
	}
	printf("PASS: %d consecutive hardware vblanks in %.3fs (%.3f Hz), last %u\n",
	       VBLANK_WAITS, seconds, hz, previous);
	if (read_scanout_queries(&scanout_after))
		goto out;
	if ((uint32_t)(scanout_after - scanout_before) < VBLANK_WAITS - 1) {
		fprintf(stderr,
			"scanout timestamp: %u queries across %u VRT waits\n",
			(uint32_t)(scanout_after - scanout_before), VBLANK_WAITS);
		goto out;
	}
	printf("PASS: CG_FRMLN scanout callback served %u precise timestamp queries\n",
	       (uint32_t)(scanout_after - scanout_before));
	if (argc > 2 && !strcmp(argv[2], "vblank")) {
		ret = 0;
		goto out;
	}

	if (drmSetMaster(fd)) {
		perror("drmSetMaster");
		goto out;
	}
	master = 1;
	res = drmModeGetResources(fd);
	if (!res) {
		perror("drmModeGetResources");
		goto out;
	}
	for (i = 0; i < res->count_crtcs; i++) {
		crtc = drmModeGetCrtc(fd, res->crtcs[i]);
		if (crtc && crtc->mode_valid && crtc->buffer_id)
			break;
		drmModeFreeCrtc(crtc);
		crtc = NULL;
	}
	if (!crtc) {
		fprintf(stderr, "no active CRTC\n");
		goto out;
	}
	if (make_fb(fd, crtc->width, crtc->height, 0x00c02020, &fb[0]) ||
	    make_fb(fd, crtc->width, crtc->height, 0x002040c0, &fb[1]))
		goto out;

	clock_gettime(CLOCK_MONOTONIC, &t0);
	for (i = 0; i < PAGE_FLIPS; i++) {
		struct flip_state state = { 0 };
		unsigned int old_frame = previous;

		if (drmModePageFlip(fd, crtc->crtc_id, fb[i & 1].fb_id,
				    DRM_MODE_PAGE_FLIP_EVENT, &state)) {
			perror("drmModePageFlip");
			goto restore;
		}
		if (wait_flip(fd, &state))
			goto restore;
		previous = state.frame;
		if (i && (uint32_t)(previous - old_frame) == 0) {
			fprintf(stderr, "page-flip event frame did not advance\n");
			goto restore;
		}
	}
	clock_gettime(CLOCK_MONOTONIC, &t1);
	seconds = elapsed(&t0, &t1);
	printf("PASS: %d page-flip events in %.3fs (%.3f flips/s), last %u\n",
	       PAGE_FLIPS, seconds, PAGE_FLIPS / seconds, previous);
	ret = 0;

restore:
	{
		struct flip_state state = { 0 };

		if (drmModePageFlip(fd, crtc->crtc_id, crtc->buffer_id,
				    DRM_MODE_PAGE_FLIP_EVENT, &state) ||
		    wait_flip(fd, &state)) {
			fprintf(stderr, "failed to restore original framebuffer\n");
			ret = 1;
		}
	}
out:
	destroy_fb(fd, &fb[1]);
	destroy_fb(fd, &fb[0]);
	drmModeFreeCrtc(crtc);
	drmModeFreeResources(res);
	if (master)
		drmDropMaster(fd);
	close(fd);
	return ret;
}
