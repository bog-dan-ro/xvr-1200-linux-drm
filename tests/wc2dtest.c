// SPDX-License-Identifier: MIT
/*
 * wc2dtest — real-client validator for DRM_IOCTL_WILDCAT_2D (hardware 2D accel).
 *
 * A libdrm KMS client (DRM master) that establishes a live scanout, issues
 * engine FILL and overlap-safe COPY ops through the wildcat 2D ioctl, and
 * verifies the results by reading the IMAGE0 plane back over the BAR0 aperture
 * with guard patterns (NOT visual inspection). Also exercises the negative /
 * boundary / ordering paths. Root + a free CRTC required.
 *
 * Build on the target:
 *   gcc -O2 -I/usr/include/libdrm -o wc2dtest wc2dtest.c -ldrm
 * Run (as root, on a VT with no compositor holding the CRTC):
 *   ./wc2dtest [/dev/dri/card0] [0003:00:02.0]
 *
 * The op draws directly into the scanned-out IMAGE0 (no CPU shadow flush after),
 * so what we read back over BAR0 is exactly what the Cougar 2D engine wrote.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include "../wildcat_bar_guard.h"

/* --- UAPI (mirror of drm-wildcat/wildcat_drm.h) --- */
#define DRM_WILDCAT_2D_FILL 1
#define DRM_WILDCAT_2D_COPY 2
struct drm_wildcat_2d {
	uint32_t op, handle, flags, color;
	uint32_t dst_x, dst_y, w, h, src_x, src_y, pad;
};
#define DRM_WILDCAT_2D 0x01
#define DRM_IOCTL_WILDCAT_2D DRM_IOW(DRM_COMMAND_BASE + DRM_WILDCAT_2D, struct drm_wildcat_2d)

static int fd;
static volatile uint8_t *bar0;		/* IMAGE0 = BAR0 + 0 */
static uint32_t fb_handle;
static unsigned W, H, STRIDE_PX;	/* mode + hw stride (next_pow2(W)) */
static int pass_count, fail_count;

/* BAR0 is a cacheable (prefetchable) mapping; the engine writes VRAM behind the
 * CPU's back. Evict stale lines by reading a buffer larger than L2 (1 MB on
 * UltraSPARC IIIi) so each subsequent BAR0 read reloads current VRAM. */
#define THRASH_BYTES (4u << 20)
static volatile long *thrash;
static void cache_init(void)
{
	thrash = malloc(THRASH_BYTES);
	if (thrash) memset((void *)thrash, 1, THRASH_BYTES);
}
static void cache_flush(void)
{
	wc_bar_check();
	volatile long s = 0;
	unsigned i;
	if (!thrash) return;
	for (i = 0; i < THRASH_BYTES / sizeof(long); i++)
		s += thrash[i];
	(void)s;
}

static uint32_t next_pow2(uint32_t v)
{
	uint32_t p = 1;
	while (p < v) p <<= 1;
	return p;
}

/* Hand out non-overlapping tiles so every readback region is unique (no cache
 * line — 16 px within a row — is ever read twice). 160x112 grid cells. */
static unsigned alloc_x = 16, alloc_y = 16;
static void alloc_tile(unsigned *x, unsigned *y)
{
	if (alloc_x + 160 > W - 8) { alloc_x = 16; alloc_y += 112; }
	*x = alloc_x; *y = alloc_y; alloc_x += 160;
}

/* IMAGE0 stores pixels little-endian, red-low: memory bytes [R,G,B,X]. Read the
 * 3 colour bytes of pixel (x,y) directly — endian-independent. */
static void bar_rgb(unsigned x, unsigned y, uint8_t *r, uint8_t *g, uint8_t *b)
{
	size_t off = ((size_t)y * STRIDE_PX + x) * 4;
	*r = bar0[off + 0];
	*g = bar0[off + 1];
	*b = bar0[off + 2];
}

static int do_2d(struct drm_wildcat_2d *a)
{
	return drmIoctl(fd, DRM_IOCTL_WILDCAT_2D, a);
}

static void check(int cond, const char *what)
{
	printf("  [%s] %s\n", cond ? "PASS" : "FAIL", what);
	if (cond) pass_count++; else fail_count++;
}

/* Fill a rect with canonical XRGB C, then verify every corner + centre. */
static void test_fill(unsigned x, unsigned y, unsigned w, unsigned h,
		      uint32_t c, const char *name)
{
	struct drm_wildcat_2d a = { .op = DRM_WILDCAT_2D_FILL, .handle = fb_handle,
		.color = c, .dst_x = x, .dst_y = y, .w = w, .h = h };
	uint8_t er = (c >> 16) & 0xff, eg = (c >> 8) & 0xff, eb = c & 0xff;
	int ret = do_2d(&a), ok = (ret == 0);
	unsigned px[3] = { x, x + w / 2, x + w - 1 }, py[3] = { y, y + h / 2, y + h - 1 };
	cache_flush();
	for (int i = 0; ok && i < 3; i++)
		for (int j = 0; j < 3; j++) {
			uint8_t r, g, b;
			bar_rgb(px[i], py[j], &r, &g, &b);
			if (r != er || g != eg || b != eb) {
				printf("    mismatch @%u,%u got %02x%02x%02x want %02x%02x%02x\n",
				       px[i], py[j], r, g, b, er, eg, eb);
				ok = 0;
			}
		}
	printf("  fill %s (%u,%u %ux%u #%06x) ret %d\n", name, x, y, w, h, c & 0xffffff, ret);
	check(ok, name);
}

/* The engine writes VRAM behind the host bridge's prefetchable-BAR read cache,
 * which returns STALE data on a *re-read* of a region (the CPU-side thrash does
 * NOT evict it; only a first/fresh read of a region is coherent — the same
 * reason geomprobe/x11scancheck read each region exactly once). So this
 * validator NEVER re-reads: it reads each verification region exactly once and
 * compares against a COMPUTED expected value, and every readback region uses a
 * unique Y band (cache lines live within a row, so distinct rows never alias).
 *
 * Per-row guard colour used by copy tests: a non-uniform pattern so a mis-scan
 * (wrong direction/stride) cannot masquerade as a pass. */
static uint32_t row_color(unsigned r)
{
	return ((r * 7 + 0x10) & 0xff) << 16 |
	       ((r * 13 + 0x20) & 0xff) << 8 | ((r * 3 + 0x30) & 0xff);
}

/* Paint src with the per-row guard pattern via engine fills (write-only). */
static void paint_rows(unsigned x, unsigned y, unsigned w, unsigned h)
{
	for (unsigned r = 0; r < h; r++) {
		struct drm_wildcat_2d a = { .op = DRM_WILDCAT_2D_FILL,
			.handle = fb_handle, .color = row_color(r),
			.dst_x = x, .dst_y = y + r, .w = w, .h = 1 };
		do_2d(&a);
	}
}

/* Read the destination region ONCE and compare each pixel against the known
 * guard pattern (row r must equal row_color(r)). Fresh region => coherent. */
static int verify_pattern(unsigned dx, unsigned dy, unsigned w, unsigned h)
{
	cache_flush();
	for (unsigned r = 0; r < h; r++) {
		uint8_t er = (row_color(r) >> 16) & 0xff, eg = (row_color(r) >> 8) & 0xff,
			eb = row_color(r) & 0xff;
		for (unsigned c = 0; c < w; c++) {
			uint8_t gr, gg, gb;
			bar_rgb(dx + c, dy + r, &gr, &gg, &gb);
			if (gr != er || gg != eg || gb != eb) {
				printf("    copy mismatch @dst r=%u c=%u got %02x%02x%02x want %02x%02x%02x\n",
				       r, c, gr, gg, gb, er, eg, eb);
				return 0;
			}
		}
	}
	return 1;
}

/* Disjoint copy: paint a fresh src band, copy to a fresh dst band, verify dst
 * against the computed pattern (src is never read back). */
static void test_copy(unsigned sx, unsigned sy, unsigned dx, unsigned dy,
		      unsigned w, unsigned h, const char *name)
{
	struct drm_wildcat_2d a = { .op = DRM_WILDCAT_2D_COPY, .handle = fb_handle,
		.dst_x = dx, .dst_y = dy, .w = w, .h = h, .src_x = sx, .src_y = sy };
	int ret;
	paint_rows(sx, sy, w, h);
	ret = do_2d(&a);
	printf("  copy %s (src %u,%u -> dst %u,%u  %ux%u) ret %d\n",
	       name, sx, sy, dx, dy, w, h, ret);
	check(ret == 0 && verify_pattern(dx, dy, w, h), name);
}

/* Overlap copy: paint a fresh base band, copy it shifted so src/dst overlap,
 * verify the MOVED block against the computed pattern (read once, fresh). Each
 * call must use a base band that no earlier readback has touched. */
static void test_overlap(unsigned bx, unsigned by, int shx, int shy,
			 const char *name)
{
	unsigned w = 128, h = 96;
	struct drm_wildcat_2d a = { .op = DRM_WILDCAT_2D_COPY, .handle = fb_handle,
		.dst_x = bx + shx, .dst_y = by + shy, .w = w, .h = h,
		.src_x = bx, .src_y = by };
	int ret;
	paint_rows(bx, by, w, h);
	ret = do_2d(&a);
	printf("  overlap-copy %s (base %u,%u shift %d,%d) ret %d\n",
	       name, bx, by, shx, shy, ret);
	check(ret == 0 && verify_pattern(bx + shx, by + shy, w, h), name);
}

static void test_negative(void)
{
	struct drm_wildcat_2d a;
	printf("negative / boundary validation (all must be rejected):\n");
#define NEG(desc, ...) do { a = (struct drm_wildcat_2d){ __VA_ARGS__ }; \
	int r = do_2d(&a); check(r != 0, desc " -> " #__VA_ARGS__ " (err "), (void)r; \
	printf("      errno path ret=%d\n", r); } while (0)
	a = (struct drm_wildcat_2d){ .op = 99, .handle = fb_handle, .w = 8, .h = 8 };
	check(do_2d(&a) != 0, "reject bad op");
	a = (struct drm_wildcat_2d){ .op = DRM_WILDCAT_2D_FILL, .handle = fb_handle, .flags = 1, .w = 8, .h = 8 };
	check(do_2d(&a) != 0, "reject nonzero flags");
	a = (struct drm_wildcat_2d){ .op = DRM_WILDCAT_2D_FILL, .handle = fb_handle, .pad = 1, .w = 8, .h = 8 };
	check(do_2d(&a) != 0, "reject nonzero pad");
	a = (struct drm_wildcat_2d){ .op = DRM_WILDCAT_2D_FILL, .handle = fb_handle, .w = 0, .h = 8 };
	check(do_2d(&a) != 0, "reject zero width");
	a = (struct drm_wildcat_2d){ .op = DRM_WILDCAT_2D_FILL, .handle = fb_handle, .w = 8, .h = 0 };
	check(do_2d(&a) != 0, "reject zero height");
	a = (struct drm_wildcat_2d){ .op = DRM_WILDCAT_2D_FILL, .handle = fb_handle, .dst_x = W, .w = 8, .h = 8 };
	check(do_2d(&a) != 0, "reject x out of bounds");
	a = (struct drm_wildcat_2d){ .op = DRM_WILDCAT_2D_FILL, .handle = fb_handle, .dst_x = W - 4, .w = 8, .h = 8 };
	check(do_2d(&a) != 0, "reject x+w overflow of width");
	a = (struct drm_wildcat_2d){ .op = DRM_WILDCAT_2D_FILL, .handle = fb_handle, .w = 0xfffffff0, .h = 8 };
	check(do_2d(&a) != 0, "reject huge width (arith overflow)");
	a = (struct drm_wildcat_2d){ .op = DRM_WILDCAT_2D_FILL, .handle = fb_handle, .color = 1, .src_x = 1, .w = 8, .h = 8 };
	check(do_2d(&a) != 0, "reject src set on FILL");
	a = (struct drm_wildcat_2d){ .op = DRM_WILDCAT_2D_COPY, .handle = fb_handle, .color = 1, .w = 8, .h = 8 };
	check(do_2d(&a) != 0, "reject color set on COPY");
	a = (struct drm_wildcat_2d){ .op = DRM_WILDCAT_2D_FILL, .handle = 0x0badf00d, .w = 8, .h = 8 };
	check(do_2d(&a) != 0, "reject invalid GEM handle");
#undef NEG
}

int main(int argc, char **argv)
{
	const char *card = argc > 1 ? argv[1] : "/dev/dri/card0";
	const char *pci = argc > 2 ? argv[2] : "0003:00:02.0";
	char path[256];
	drmModeRes *res;
	drmModeConnector *conn = NULL;
	drmModeModeInfo mode;
	struct drm_mode_create_dumb creq = { 0 };
	uint32_t crtc_id;
	int i, bar_fd;
	size_t map = 0;

	fd = open(card, O_RDWR | O_CLOEXEC);
	if (fd < 0) { perror("open card"); return 1; }
	drmSetMaster(fd);

	res = drmModeGetResources(fd);
	if (!res) { perror("GetResources"); return 1; }
	for (i = 0; i < res->count_connectors; i++) {
		conn = drmModeGetConnector(fd, res->connectors[i]);
		if (conn && conn->connection == DRM_MODE_CONNECTED && conn->count_modes)
			break;
		drmModeFreeConnector(conn); conn = NULL;
	}
	if (!conn) { fprintf(stderr, "no connected connector with modes\n"); return 1; }
	mode = conn->modes[0];
	W = mode.hdisplay; H = mode.vdisplay; STRIDE_PX = next_pow2(W);
	crtc_id = res->crtcs[0];
	printf("mode %ux%u, hw stride %u px, crtc %u, connector %u\n",
	       W, H, STRIDE_PX, crtc_id, conn->connector_id);

	/* dumb XRGB8888 fb at the mode size, become the scanout */
	creq.width = W; creq.height = H; creq.bpp = 32;
	if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq)) { perror("CREATE_DUMB"); return 1; }
	fb_handle = creq.handle;
	{
		uint32_t fb_id;
		if (drmModeAddFB(fd, W, H, 24, 32, creq.pitch, fb_handle, &fb_id)) {
			perror("AddFB"); return 1;
		}
		if (drmModeSetCrtc(fd, crtc_id, fb_id, 0, 0,
				   &conn->connector_id, 1, &mode)) {
			perror("SetCrtc"); return 1;
		}
	}

	/* Map BAR0 (IMAGE0 at offset 0) for readback via the sysfs PCI resource
	 * (kernel-managed, safe on sparc64 — /dev/mem at a raw PCI phys address
	 * bus-errors and panics this box). BAR0 is PREFETCHABLE so this mapping is
	 * CACHEABLE: after the engine writes VRAM directly, the CPU can hold stale
	 * cache lines. cache_flush() (below) evicts them by thrashing a buffer
	 * larger than L2 before every readback, so each verify reloads from VRAM. */
	snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/resource0", pci);
	bar_fd = open(path, O_RDWR);
	if (bar_fd < 0) { perror(path); return 1; }
	map = (size_t)STRIDE_PX * H * 4;
	if (map > 0x01e00000) map = 0x01e00000;		/* CPU-decodable window */
	bar0 = mmap(NULL, map, PROT_READ, MAP_SHARED, bar_fd, 0);
	if (bar0 == MAP_FAILED) { perror("mmap resource0"); return 1; }
	cache_init();

	/* Every readback region below is UNIQUE (distinct rows/cache lines): the
	 * host bridge caches prefetchable-BAR reads and returns stale data on a
	 * re-read, so we read each region exactly once. Fill tiles come from the
	 * top-band allocator (y<=224); copies/overlaps/ordering live in dedicated
	 * lower bands with write-only source strips that no readback touches. */
	printf("\n== solid fill ==\n");
	{	/* full-frame clear (setup), verified at one fresh tile */
		struct drm_wildcat_2d a = { .op = DRM_WILDCAT_2D_FILL, .handle = fb_handle,
			.color = 0x00202020, .w = W, .h = H };
		unsigned tx, ty; uint8_t r, g, b;
		int ret = do_2d(&a);
		alloc_tile(&tx, &ty); cache_flush(); bar_rgb(tx + 8, ty + 8, &r, &g, &b);
		printf("  full-frame clear ret %d sample %02x%02x%02x\n", ret, r, g, b);
		check(ret == 0 && r == 0x20 && g == 0x20 && b == 0x20, "full-frame clear");
	}
	{ unsigned x, y; alloc_tile(&x, &y); test_fill(x, y, 128, 96, 0x00ff0000, "red rect"); }
	{ unsigned x, y; alloc_tile(&x, &y); test_fill(x, y, 128, 96, 0x0000ff00, "green rect"); }
	{ unsigned x, y; alloc_tile(&x, &y); test_fill(x, y, 128, 96, 0x000000ff, "blue rect"); }
	{ unsigned x, y; alloc_tile(&x, &y); test_fill(x, y, 1, 1, 0x00ffffff, "1x1 white"); }
	{ unsigned x, y; alloc_tile(&x, &y); test_fill(x, y, 3, 7, 0x00ffff00, "odd 3x7 yellow"); }
	{ unsigned x, y; alloc_tile(&x, &y); test_fill(x, y, 17, 3, 0x00123456, "odd 17x3"); }
	test_fill(W - 8, H - 8, 8, 8, 0x00ff00ff, "bottom-right boundary");
	test_fill(0, 920, W, 1, 0x0012ab34, "full-width 1px line");

	printf("\n== disjoint screen->screen copy ==\n");
	test_copy(200, 760, 200, 900, 128, 96, "down (dir10)");   /* dst below src */
	test_copy(500, 900, 500, 760, 128, 96, "up (dir0)");      /* dst above src */
	test_copy(900, 760, 1100, 760, 128, 96, "right same-row (dir5)");
	test_copy(1400, 760, 1410, 780, 5, 5, "tiny 5x5");

	printf("\n== overlap-safe copy (every shift direction, src/dst overlap) ==\n");
	test_overlap(200, 300, 40, 40, "down-right");
	test_overlap(600, 300, -40, 40, "down-left");
	test_overlap(1000, 300, 40, -40, "up-right");
	test_overlap(1400, 300, -40, -40, "up-left");
	test_overlap(200, 560, 40, 0, "right same-row");
	test_overlap(600, 560, -40, 0, "left same-row");
	test_overlap(1000, 560, 0, 40, "straight down");
	test_overlap(1400, 560, 0, -40, "straight up");

	printf("\n== ordering: fill then copy sees the fill (serialized) ==\n");
	{
		struct drm_wildcat_2d f = { .op = DRM_WILDCAT_2D_FILL, .handle = fb_handle,
			.color = 0x00abcdef, .dst_x = 700, .dst_y = 900, .w = 100, .h = 60 };
		struct drm_wildcat_2d c = { .op = DRM_WILDCAT_2D_COPY, .handle = fb_handle,
			.dst_x = 850, .dst_y = 900, .w = 100, .h = 60, .src_x = 700, .src_y = 900 };
		uint8_t r, g, b;
		int rf = do_2d(&f), rc = do_2d(&c);
		cache_flush(); bar_rgb(900, 930, &r, &g, &b);
		printf("  fill+copy ret %d/%d, dst %02x%02x%02x\n", rf, rc, r, g, b);
		check(rf == 0 && rc == 0 && r == 0xab && g == 0xcd && b == 0xef,
		      "copy after fill observes filled pixels");
	}

	printf("\n");
	test_negative();

	printf("\n== summary: %d passed, %d failed ==\n", pass_count, fail_count);
	munmap((void *)bar0, map);
	drmModeFreeConnector(conn);
	drmModeFreeResources(res);
	close(fd);
	return fail_count ? 1 : 0;
}
