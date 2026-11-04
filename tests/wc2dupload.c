// SPDX-License-Identifier: MIT
/*
 * wc2dupload — ABI 1.38 typed host-image upload oracle.
 *
 * Establish a real scanout, submit native-endian XRGB8888 rows with a padded
 * pitch, then compare fresh BAR0 pixels against a computed pattern.  The large
 * arm exceeds the RHEL3 0x17f3c-word envelope and therefore proves whole-row
 * splitting.  The source is overwritten immediately after ioctl return: a
 * passing readback also proves the synchronous source/completion contract.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

#include <xf86drm.h>
#include <xf86drmMode.h>

#include "../wildcat_bar_guard.h"

#include "../wildcat_drm.h"

#define VENDOR_MAX_WORDS 0x17f3cu
#define IMAGE_OVERHEAD_WORDS 22u
#define THRASH_BYTES (4u << 20)

static int fd;
static uint32_t fb_handle;
static unsigned int screen_w, screen_h, stride_px;
static volatile uint8_t *bar0;
static volatile unsigned long *thrash;
static int passes, failures;
/*
 * Set once an upload reports the engine wedged (EIO) or timed out.  From then
 * on BAR0 is never read again: with auto_recover=1 the driver is reprogramming
 * the board's clocks and SDRAM, and a framebuffer read in that window is a bus
 * error that panics the host even from userspace
 * (docs/15-testing-and-instruments.md section 15.13.4).
 */
static int device_lost;

static void check(int condition, const char *what)
{
	printf("  [%s] %s\n", condition ? "PASS" : "FAIL", what);
	if (condition)
		passes++;
	else
		failures++;
}

static uint32_t next_pow2(uint32_t value)
{
	uint32_t result = 1;

	while (result < value)
		result <<= 1;
	return result;
}

static void cache_flush(void)
{
	wc_bar_check();
	volatile unsigned long sum = 0;
	size_t i;

	if (!thrash)
		return;
	for (i = 0; i < THRASH_BYTES / sizeof(*thrash); i++)
		sum += thrash[i];
	(void)sum;
}

static uint32_t pattern(unsigned int x, unsigned int y, unsigned int seed)
{
	uint32_t r = (x * 13u + y * 3u + seed * 17u) & 0xffu;
	uint32_t g = (x * 5u + y * 11u + seed * 29u) & 0xffu;
	uint32_t b = (x * 7u + y * 19u + seed * 43u) & 0xffu;

	return (r << 16) | (g << 8) | b;
}

static void fill_source(uint8_t *source, unsigned int pitch,
			unsigned int width, unsigned int height,
			unsigned int seed)
{
	unsigned int x, y;

	memset(source, 0xa5, (size_t)pitch * height);
	for (y = 0; y < height; y++) {
		uint32_t *row = (uint32_t *)(source + (size_t)y * pitch);

		for (x = 0; x < width; x++)
			row[x] = pattern(x, y, seed);
	}
}

static int verify(unsigned int dst_x, unsigned int dst_y,
		  unsigned int width, unsigned int height, unsigned int seed)
{
	unsigned int x, y, bad = 0;

	if (device_lost) {
		printf("    not verified: the engine is wedged, BAR0 left alone\n");
		return 0;
	}
	cache_flush();
	for (y = 0; y < height; y++) {
		for (x = 0; x < width; x++) {
			size_t off = ((size_t)(dst_y + y) * stride_px +
				      dst_x + x) * 4;
			uint32_t want = pattern(x, y, seed);
			uint8_t wr = (want >> 16) & 0xff;
			uint8_t wg = (want >> 8) & 0xff;
			uint8_t wb = want & 0xff;
			uint8_t gr = bar0[off + 0];
			uint8_t gg = bar0[off + 1];
			uint8_t gb = bar0[off + 2];

			if (gr == wr && gg == wg && gb == wb)
				continue;
			if (bad < 8)
				printf("    mismatch @%u,%u got %02x%02x%02x "
				       "want %02x%02x%02x\n", dst_x + x,
				       dst_y + y, gr, gg, gb, wr, wg, wb);
			bad++;
		}
	}
	printf("    verified %u pixels, mismatches %u\n", width * height,
	       bad);
	return bad == 0;
}

static int do_upload(struct drm_wildcat_2d_upload *request)
{
	int ret = drmIoctl(fd, DRM_IOCTL_WILDCAT_2D_UPLOAD, request);

	if (ret && (errno == EIO || errno == ETIMEDOUT))
		device_lost = 1;
	return ret;
}

static void negative_tests(uint8_t *source, unsigned int pitch,
			   unsigned int y)
{
	struct drm_wildcat_2d_upload request = {
		.handle = fb_handle,
		.dst_x = 8,
		.dst_y = y,
		.w = 8,
		.h = 2,
		.src_pitch = pitch,
		.pixels = (uintptr_t)source,
	};
	struct drm_wildcat_2d_upload bad;

	printf("\n== negative validation ==\n");
	bad = request;
	bad.flags = 1;
	check(do_upload(&bad) != 0, "reject nonzero flags");
	bad = request;
	bad.pad = 1;
	check(do_upload(&bad) != 0, "reject nonzero pad");
	bad = request;
	bad.pixels = 0;
	check(do_upload(&bad) != 0, "reject null source pointer");
	bad = request;
	bad.src_pitch = bad.w * 4 - 1;
	check(do_upload(&bad) != 0, "reject a pitch shorter than one row");
	bad = request;
	bad.handle = 0x0badf00d;
	check(do_upload(&bad) != 0, "reject a non-owned GEM handle");
	bad = request;
	bad.dst_x = screen_w - 4;
	check(do_upload(&bad) != 0, "reject destination beyond scanout");
	bad = request;
	bad.pixels = 1;
	check(do_upload(&bad) != 0, "reject an inaccessible source before submit");
	bad = request;
	bad.pixels = UINT64_MAX - 2;
	check(do_upload(&bad) != 0, "reject source address arithmetic overflow");
}

int main(int argc, char **argv)
{
	const char *card = argc > 1 ? argv[1] : "/dev/dri/card0";
	const char *pci = argc > 2 ? argv[2] : "0003:00:02.0";
	struct drm_wildcat_get_info info = { .size = sizeof(info) };
	drmModeRes *resources;
	drmModeConnector *connector = NULL;
	drmModeModeInfo mode;
	struct drm_mode_create_dumb create = { 0 };
	uint32_t crtc_id, fb_id;
	unsigned int width, height, pitch, small_y;
	uint8_t *source = NULL;
	char path[256];
	long page_size;
	size_t source_bytes, map_bytes;
	int bar_fd, i, ret;
	struct timespec start, end;
	long long elapsed_us;

	fd = open(card, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		perror(card);
		return 1;
	}
	if (drmSetMaster(fd)) {
		perror("drmSetMaster");
		return 1;
	}
	ret = drmIoctl(fd, DRM_IOCTL_WILDCAT_GET_INFO, &info);
	check(ret == 0, "GET_INFO succeeds");
	check(info.abi_major == 1 && info.abi_minor >= 38,
	      "ABI is at least 1.38");
	check(info.features & DRM_WILDCAT_FEATURE_2D_UPLOAD,
	      "FEATURE_2D_UPLOAD is advertised");
	if (ret || !(info.features & DRM_WILDCAT_FEATURE_2D_UPLOAD))
		return 1;

	resources = drmModeGetResources(fd);
	if (!resources) {
		perror("drmModeGetResources");
		return 1;
	}
	for (i = 0; i < resources->count_connectors; i++) {
		connector = drmModeGetConnector(fd, resources->connectors[i]);
		if (connector && connector->connection == DRM_MODE_CONNECTED &&
		    connector->count_modes)
			break;
		drmModeFreeConnector(connector);
		connector = NULL;
	}
	if (!connector) {
		fprintf(stderr, "no connected connector with a mode\n");
		return 1;
	}
	mode = connector->modes[0];
	screen_w = mode.hdisplay;
	screen_h = mode.vdisplay;
	stride_px = next_pow2(screen_w);
	crtc_id = resources->crtcs[0];
	printf("mode %ux%u, hardware stride %u\n", screen_w, screen_h,
	       stride_px);

	create.width = screen_w;
	create.height = screen_h;
	create.bpp = 32;
	if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &create)) {
		perror("CREATE_DUMB");
		return 1;
	}
	fb_handle = create.handle;
	if (drmModeAddFB(fd, screen_w, screen_h, 24, 32, create.pitch,
			 fb_handle, &fb_id) ||
	    drmModeSetCrtc(fd, crtc_id, fb_id, 0, 0, &connector->connector_id,
			   1, &mode)) {
		perror("establish scanout");
		return 1;
	}

	snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/resource0", pci);
	bar_fd = open(path, O_RDWR | O_CLOEXEC);
	if (bar_fd < 0) {
		perror(path);
		return 1;
	}
	map_bytes = (size_t)stride_px * screen_h * 4;
	bar0 = mmap(NULL, map_bytes, PROT_READ, MAP_SHARED, bar_fd, 0);
	if (bar0 == MAP_FAILED) {
		perror("mmap resource0");
		return 1;
	}
	thrash = malloc(THRASH_BYTES);
	if (thrash)
		memset((void *)thrash, 1, THRASH_BYTES);

	width = screen_w < 512 ? screen_w : 512;
	height = screen_h / 2 < 256 ? screen_h / 2 : 256;
	if ((uint64_t)width * height <=
	    VENDOR_MAX_WORDS - IMAGE_OVERHEAD_WORDS) {
		fprintf(stderr, "mode is too small to exercise a split upload\n");
		return 1;
	}
	pitch = width * 4 + 64;
	source_bytes = (size_t)pitch * height;
	page_size = sysconf(_SC_PAGESIZE);
	if (page_size <= 0 || posix_memalign((void **)&source,
					    (size_t)page_size, source_bytes)) {
		fprintf(stderr, "page-aligned source allocation failed\n");
		return 1;
	}
	check(((uintptr_t)source & ((uintptr_t)page_size - 1)) == 0,
	      "userspace source is page-aligned");

	printf("\n== split upload: %ux%u, pitch %u, %zu bytes ==\n",
	       width, height, pitch, source_bytes);
	fill_source(source, pitch, width, height, 7);
	{
		struct drm_wildcat_2d_upload request = {
			.handle = fb_handle,
			.dst_x = 0,
			.dst_y = 0,
			.w = width,
			.h = height,
			.src_pitch = pitch,
			.pixels = (uintptr_t)source,
		};

		clock_gettime(CLOCK_MONOTONIC, &start);
		ret = do_upload(&request);
		clock_gettime(CLOCK_MONOTONIC, &end);
	}
	elapsed_us = (end.tv_sec - start.tv_sec) * 1000000LL +
		     (end.tv_nsec - start.tv_nsec) / 1000;
	printf("    ioctl ret=%d, elapsed=%lld us (%.1f MiB/s)\n", ret,
	       elapsed_us, elapsed_us > 0 ?
	       ((double)width * height * 4 / (1024.0 * 1024.0)) /
	       ((double)elapsed_us / 1000000.0) : 0.0);
	check(ret == 0, "large upload succeeds");
	memset(source, 0, source_bytes);
	check(ret == 0 && verify(0, 0, width, height, 7),
	      "split upload pixels survive immediate source reuse");

	small_y = height + 16;
	printf("\n== odd padded-pitch upload ==\n");
	pitch = 17 * 4 + 28;
	fill_source(source, pitch, 17, 3, 19);
	{
		struct drm_wildcat_2d_upload request = {
			.handle = fb_handle,
			.dst_x = 37,
			.dst_y = small_y,
			.w = 17,
			.h = 3,
			.src_pitch = pitch,
			.pixels = (uintptr_t)source,
		};

		ret = do_upload(&request);
	}
	check(ret == 0, "odd upload succeeds");
	memset(source, 0, (size_t)pitch * 3);
	check(ret == 0 && verify(37, small_y, 17, 3, 19),
	      "odd padded-pitch pixels are exact");

	/*
	 * ABI 1.46: THE UPLOAD MUST LEAVE THE ALPHA PLANE ALONE.  The glass
	 * alpha is GL-readable state on this depth-24 server, and a full-word
	 * 2D write destroying it was the last red test of the GL 1.3 profile
	 * (gl-1.0-polygon-line-aa; docs/12-buffers-and-presentation.md section 12.5).  The
	 * contract is checked directly: snapshot the rect's fourth bytes,
	 * upload twice with two different VARYING source alphas (so a
	 * full-word write cannot match the snapshot by luck), and require the
	 * glass snapshot byte-identical throughout.
	 */
	printf("\n== preserve-alpha upload (ABI 1.46) ==\n");
	{
		unsigned int aw = 40, ah = 8, ax = 64, ay = small_y + 24;
		uint8_t *alpha_before = malloc((size_t)aw * ah);
		unsigned int x, y, pass_no, changed = 0;

		check(alpha_before != NULL, "alpha snapshot allocation");
		cache_flush();
		for (y = 0; !device_lost && y < ah; y++)
			for (x = 0; x < aw; x++)
				alpha_before[y * aw + x] =
					bar0[((size_t)(ay + y) * stride_px +
					      ax + x) * 4 + 3];
		for (pass_no = 0; pass_no < 2; pass_no++) {
			struct drm_wildcat_2d_upload request = {
				.handle = fb_handle,
				.dst_x = ax,
				.dst_y = ay,
				.w = aw,
				.h = ah,
				.src_pitch = aw * 4,
				.pixels = (uintptr_t)source,
			};

			fill_source(source, aw * 4, aw, ah, 31 + pass_no);
			for (y = 0; y < ah; y++) {
				uint32_t *row = (uint32_t *)(source +
					(size_t)y * aw * 4);

				for (x = 0; x < aw; x++)
					row[x] |= (uint32_t)((x * 7u ^ y * 13u ^
						(pass_no * 0x5au)) & 0xffu)
						<< 24;
			}
			ret = do_upload(&request);
			check(ret == 0, pass_no ? "second alpha-laden upload"
						: "first alpha-laden upload");
			check(ret == 0 && verify(ax, ay, aw, ah, 31 + pass_no),
			      "RGB exact under the alpha-laden source");
		}
		cache_flush();
		for (y = 0; !device_lost && y < ah; y++)
			for (x = 0; x < aw; x++)
				if (bar0[((size_t)(ay + y) * stride_px +
					  ax + x) * 4 + 3] !=
				    alpha_before[y * aw + x])
					changed++;
		if (device_lost)
			printf("    alpha not compared: the engine is wedged, BAR0 left alone\n");
		printf("    alpha bytes changed: %u of %u\n", changed,
		       aw * ah);
		check(changed == 0,
		      "the glass alpha plane is untouched by uploads");
		free(alpha_before);
	}

	fill_source(source, pitch, 8, 2, 23);
	negative_tests(source, pitch, small_y + 16);

	printf("\n== summary: %d passed, %d failed ==\n", passes, failures);
	return failures ? 1 : 0;
}
