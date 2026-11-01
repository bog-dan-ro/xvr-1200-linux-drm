// SPDX-License-Identifier: MIT
/* Direct DRM pixel-path experiment: ordered READBACK and native COPY.
 * Run only on an idle engine. A failed engine ioctl stops the experiment.
 * The explicit offscreen target keeps the display image out of the test.
 */
#define _GNU_SOURCE
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <xf86drm.h>
#include "../../wildcat_drm.h"
#include "../../wildcat_3d_client.h"

#define SMALL 256u
#define BIG_W 1024u
#define BIG_H 768u
#define WORDS 4096u

static int fd;
static int failures;
static uint32_t command[WORDS], command_le[WORDS];
static struct wc3c_entry entries[WC3C_MAX_ENTRIES];
static struct wc3c_stream stream = {
	.words = command, .capacity = WORDS,
	.entries = entries, .entry_capacity = WC3C_MAX_ENTRIES,
};

static void draw_pattern(void);

static void fail(const char *step)
{
	fprintf(stderr, "STOP: %s: %s (%d); inspect engine before retry\n",
		step, strerror(errno), errno);
	exit(2);
}

static void target(unsigned w, unsigned h)
{
	struct drm_wildcat_target t = {
		.size = sizeof(t), .op = DRM_WILDCAT_TARGET_OFFSCREEN,
		.width = w, .height = h,
	};
	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_TARGET, &t)) fail("TARGET");
}

static void clear(unsigned buffers, uint32_t colour, uint32_t depth)
{
	struct drm_wildcat_clear c = {
		.size = sizeof(c), .buffers = buffers,
		.color = colour, .depth = depth,
	};
	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_CLEAR, &c)) fail("CLEAR");
}

static void readback(unsigned w, unsigned h, unsigned flags, uint32_t *pixels)
{
	struct drm_wildcat_readback r = {
		.size = sizeof(r), .flags = flags, .width = w, .height = h,
		.stride = w * 4, .data = (uintptr_t)pixels,
		.data_size = (uint64_t)w * h * 4,
	};
	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_READBACK, &r)) fail("READBACK");
}

static void copy_rect(unsigned sx, unsigned sy, unsigned dx, unsigned dy,
		      unsigned w, unsigned h)
{
	struct drm_wildcat_copy c = {
		.size = sizeof(c), .src_x = sx, .src_y = sy,
		.dst_x = dx, .dst_y = dy, .width = w, .height = h,
	};
	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_COPY, &c)) fail("COPY");
}

static void copy_zoom_2x_right(void)
{
	uint32_t *before = malloc(SMALL * SMALL * 4);
	uint32_t *after = malloc(SMALL * SMALL * 4);
	unsigned x, y, mismatches = 0;
	struct drm_wildcat_copy c = {
		.size = sizeof(c), .src_x = 48, .src_y = 48,
		.dst_x = 64, .dst_y = 48, .width = 64, .height = 64,
		.zoom_x = 0x00100000u, .zoom_y = 0x00080000u,
	};

	if (!before || !after) fail("alloc zoom");
	draw_pattern();
	readback(SMALL, SMALL, 0, before);
	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_COPY, &c)) fail("COPY zoom overlap");
	readback(SMALL, SMALL, 0, after);
	for (y = 0; y < SMALL; y++)
		for (x = 0; x < SMALL; x++) {
			uint32_t want = before[y * SMALL + x];
			if (x >= 64 && x < 192 && y >= 48 && y < 112)
				want = before[y * SMALL + 48 + (x - 64) / 2];
			if ((after[y * SMALL + x] & 0xffffff) !=
			    (want & 0xffffff)) {
				if (mismatches < 8)
					printf("  zoom mismatch (%u,%u): got %06x want %06x\n",
					       x, y, after[y * SMALL + x] & 0xffffff,
					       want & 0xffffff);
				mismatches++;
			}
		}
	printf("zoom overlap 2x right: %s, %u mismatches\n",
	       mismatches ? "FAIL" : "PASS", mismatches);
	free(before); free(after);
	if (mismatches) failures++;
}

static void copy_zoom_negative(int both)
{
	uint32_t *before = malloc(SMALL * SMALL * 4);
	uint32_t *after = malloc(SMALL * SMALL * 4);
	unsigned x, y, h = both ? 64 : 32, mismatches = 0, changed = 0;
	unsigned cminx = SMALL, cminy = SMALL, cmaxx = 0, cmaxy = 0;
	struct drm_wildcat_copy c = {
		.size = sizeof(c), .src_x = 64, .src_y = 64,
		.dst_x = 150, .dst_y = 150, .width = 32, .height = 32,
		.zoom_x = (uint32_t)-0x00100000,
		.zoom_y = both ? (uint32_t)-0x00100000 : 0x00080000u,
	};

	if (!before || !after) fail("alloc negative zoom");
	draw_pattern();
	readback(SMALL, SMALL, 0, before);
	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_COPY, &c)) fail("COPY negative zoom");
	readback(SMALL, SMALL, 0, after);
	for (y = 0; y < SMALL; y++)
		for (x = 0; x < SMALL; x++) {
			uint32_t want = before[y * SMALL + x];
			if (x >= 150 && x < 214 && y >= 150 && y < 150 + h) {
				unsigned sx = 64 + 31 - (x - 150) / 2;
				unsigned sy = both ? 64 + 31 - (y - 150) / 2 :
						     64 + y - 150;
				want = before[sy * SMALL + sx];
			}
			if ((after[y * SMALL + x] & 0xffffff) !=
			    (want & 0xffffff)) {
				if (mismatches < 8)
					printf("  negative zoom mismatch (%u,%u): got %06x want %06x\n",
					       x, y, after[y * SMALL + x] & 0xffffff,
					       want & 0xffffff);
				mismatches++;
			}
			if ((after[y * SMALL + x] & 0xffffff) !=
			    (before[y * SMALL + x] & 0xffffff)) {
				changed++;
				if (x < cminx) cminx = x;
				if (y < cminy) cminy = y;
				if (x > cmaxx) cmaxx = x;
				if (y > cmaxy) cmaxy = y;
			}
		}
	printf("negative zoom %s: %s, %u mismatches\n",
	       both ? "XY" : "X", mismatches ? "FAIL" : "PASS", mismatches);
	printf("  changed %u pixels, bbox (%u,%u)-(%u,%u)\n",
	       changed, cminx, cminy, cmaxx, cmaxy);
	free(before); free(after);
	if (mismatches) failures++;
}

static void quad(unsigned x0, unsigned y0, unsigned x1, unsigned y1,
		 float r, float g, float b)
{
	float l = 2.0f * x0 / SMALL - 1.0f;
	float rt = 2.0f * x1 / SMALL - 1.0f;
	float t = 1.0f - 2.0f * y0 / SMALL;
	float bt = 1.0f - 2.0f * y1 / SMALL;
	float v[] = {
		r,g,b, l,t,0, r,g,b, rt,t,0, r,g,b, rt,bt,0,
		r,g,b, l,t,0, r,g,b, rt,bt,0, r,g,b, l,bt,0,
	};
	wc3c_emit_triangles(&stream, v, 6);
}

static void draw_pattern(void)
{
	struct wc3c_fragment_state frag = {0};
	struct drm_wildcat_submit draw = {
		.size = sizeof(draw), .op = DRM_WILDCAT_SUBMIT_DRAW,
	};
	struct drm_wildcat_submit finish = {
		.size = sizeof(finish), .op = DRM_WILDCAT_SUBMIT_FINISH,
	};
	unsigned i;

	clear(DRM_WILDCAT_CLEAR_COLOR, 0x00101010, 0);
	frag.depth_func = 7;
	frag.alpha_func = 7;
	frag.blend_func = WC3C_BLEND_ADD;
	frag.src_rgb = frag.src_alpha = WC3C_BLEND_ONE;
	frag.dst_rgb = frag.dst_alpha = WC3C_BLEND_ZERO;
	stream.count = stream.entry_count = stream.failed = 0;
	if (wc3c_emit_state_block(&stream, SMALL, SMALL)) {
		errno = EINVAL; fail("build state");
	}
	wc3c_emit_fragment_state(&stream, &frag);
	/* Different colours in both axes expose premature overlap writes. */
	for (i = 0; i < 4; i++) {
		quad(48 + 32*i, 48, 80 + 32*i, 176,
		     i & 1 ? 1.0f : 0.0f, i & 2 ? 1.0f : 0.0f, 0.0f);
		quad(48, 48 + 32*i, 176, 80 + 32*i,
		     0.0f, i & 1 ? 1.0f : 0.0f, i & 2 ? 1.0f : 0.0f);
	}
	/* Four independently coloured quadrants for negative-axis checks. */
	quad(64, 64, 80, 80, 1.0f, 0.0f, 0.0f);
	quad(80, 64, 96, 80, 0.0f, 1.0f, 0.0f);
	quad(64, 80, 80, 96, 0.0f, 0.0f, 1.0f);
	quad(80, 80, 96, 96, 1.0f, 1.0f, 0.0f);
	wc3c_emit_flush_trailer(&stream);
	if (stream.failed) { errno = EINVAL; fail("build pattern"); }
	for (i = 0; i < stream.count; i++) command_le[i] = htole32(command[i]);
	draw.commands = (uintptr_t)command_le;
	draw.command_words = stream.count;
	draw.entries = (uintptr_t)entries;
	draw.num_entries = stream.entry_count;
	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &draw)) fail("DRAW");
	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &finish)) fail("FINISH");
}

static void copy_case(const char *name, unsigned sx, unsigned sy,
		      unsigned dx, unsigned dy, unsigned w, unsigned h,
		      uint32_t *before, uint32_t *after, uint32_t *model)
{
	unsigned x, y, mismatch = 0, nonuniform = 0;
	unsigned minx = SMALL, miny = SMALL, maxx = 0, maxy = 0;
	unsigned cminx = SMALL, cminy = SMALL, cmaxx = 0, cmaxy = 0, changed = 0;

	draw_pattern();
	readback(SMALL, SMALL, 0, before);
	memcpy(model, before, SMALL * SMALL * 4);
	for (y = 0; y < h; y++)
		for (x = 0; x < w; x++)
			model[(dy+y)*SMALL + dx+x] = before[(sy+y)*SMALL + sx+x];
	copy_rect(sx, sy, dx, dy, w, h);
	readback(SMALL, SMALL, 0, after);
	for (y = 0; y < SMALL; y++)
		for (x = 0; x < SMALL; x++) {
			uint32_t p = after[y*SMALL+x] & 0xffffff;
			if (p != (model[y*SMALL+x] & 0xffffff)) {
				if (mismatch < 8)
					printf("  mismatch (%u,%u): got %06x want %06x\n",
					       x, y, p, model[y*SMALL+x] & 0xffffff);
				mismatch++;
			}
			if (p != (before[y*SMALL+x] & 0xffffff)) {
				changed++;
				if (x < cminx) cminx = x;
				if (y < cminy) cminy = y;
				if (x > cmaxx) cmaxx = x;
				if (y > cmaxy) cmaxy = y;
			}
			if (p != 0x101010) {
				nonuniform++;
				if (x < minx) minx = x;
				if (y < miny) miny = y;
				if (x > maxx) maxx = x;
				if (y > maxy) maxy = y;
			}
		}
	printf("%s: %s, %u mismatches, %u non-background pixels, bbox (%u,%u)-(%u,%u)\n",
	       name, mismatch || nonuniform < 1000 ? "FAIL" : "PASS",
	       mismatch, nonuniform, minx, miny, maxx, maxy);
	printf("  changed %u pixels, bbox (%u,%u)-(%u,%u)\n",
	       changed, cminx, cminy, cmaxx, cmaxy);
	if (mismatch || nonuniform < 1000) failures++;
}

static double seconds(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static void bench(unsigned w, unsigned h, unsigned flags, uint32_t *buf)
{
	unsigned i, n = 5;
	double start, elapsed;

	readback(w, h, flags, buf); /* warm up */
	start = seconds();
	for (i = 0; i < n; i++) readback(w, h, flags, buf);
	elapsed = seconds() - start;
	printf("READBACK %s %ux%u %u bytes: %.3f ms/call, %.2f MiB/s\n",
	       flags ? "depth" : "colour", w, h, w*h*4,
	       1000.0 * elapsed/n, (double)w*h*4*n/elapsed/1048576.0);
}

int main(void)
{
	struct drm_wildcat_get_info info = { .size = sizeof(info) };
	uint32_t *before, *after, *model, *large;

	fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
	if (fd < 0) fail("open card0");
	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_GET_INFO, &info)) fail("GET_INFO");
	printf("ABI %u.%u\n", info.abi_major, info.abi_minor);
	before = malloc(SMALL*SMALL*4);
	after = malloc(SMALL*SMALL*4);
	model = malloc(SMALL*SMALL*4);
	large = malloc(BIG_W*BIG_H*4);
	if (!before || !after || !model || !large) fail("alloc");
	target(SMALL, SMALL);
	if (getenv("WC_ZOOM_PROBE")) {
		if (!strcmp(getenv("WC_ZOOM_PROBE"), "negx"))
			copy_zoom_negative(0);
		else if (!strcmp(getenv("WC_ZOOM_PROBE"), "negboth"))
			copy_zoom_negative(1);
		else
			copy_zoom_2x_right();
		return failures ? 1 : 0;
	}
	copy_case("disjoint", 48,48, 184,184, 48,48, before,after,model);
	copy_case("down (0x8)", 48,48, 48,64, 128,112, before,after,model);
	copy_case("up (0x2)", 48,64, 48,48, 128,112, before,after,model);
	copy_case("left (0x2)", 64,48, 48,48, 112,128, before,after,model);
	copy_case("right (0x7)", 48,48, 64,48, 112,128, before,after,model);
	copy_case("odd up (0x2)", 48,64, 48,48, 111,109, before,after,model);
	copy_case("odd right (0x7)", 48,48, 64,48, 111,109, before,after,model);
	target(BIG_W, BIG_H);
	clear(DRM_WILDCAT_CLEAR_COLOR | DRM_WILDCAT_CLEAR_DEPTH,
	      0x003957b2, 0x80000000);
	bench(128,128,0,large);
	bench(256,256,0,large);
	bench(512,512,0,large);
	bench(BIG_W,BIG_H,0,large);
	bench(128,128,DRM_WILDCAT_READBACK_DEPTH,large);
	bench(256,256,DRM_WILDCAT_READBACK_DEPTH,large);
	bench(512,512,DRM_WILDCAT_READBACK_DEPTH,large);
	bench(BIG_W,BIG_H,DRM_WILDCAT_READBACK_DEPTH,large);
	printf("%s: copy and readback probes complete, %d copy failures\n",
	       failures ? "FAIL" : "PASS", failures);
	close(fd);
	free(before); free(after); free(model); free(large);
	return failures ? 1 : 0;
}
