// SPDX-License-Identifier: MIT
/*
 * Direct ABI 1.33 polygon-stipple gate for the XVR-1200 display target.
 *
 * This is the HARDWARE rule, tested without Mesa, GL or a window system: one
 * full-surface white quad per cycle over a black clear, one stipple mask, and
 * the pixels read straight out of BAR0.
 *
 * WHY IT EXISTS SEPARATELY FROM THE TWO GL TESTS.  `tests/probe/glwcstipple` and
 * `tests/piglit/wc-polygon-stipple` both check GL's rule -- "fragment (x,y) is
 * drawn iff bit (x mod 32, y mod 32) is set, in window coordinates" -- which is
 * the composition of the hardware's rule with st/mesa's own row inversion and
 * with the framebuffer's placement in the scanout target.  Three transforms,
 * one verdict.  If the answer is wrong, they cannot say which one moved, and if
 * two of them are wrong in opposite directions they say nothing at all.  This
 * test pins the bottom one on its own:
 *
 *     stipple word u is applied at the device rows whose BOTTOM-ORIGIN index d
 *     satisfies (d mod 32) == u, and bit b of that word is the pixel at
 *     x mod 32 == b.  A set bit DRAWS.
 *
 * Bottom-origin device space is the same one this driver already uses for
 * culling and the scissor.  BAR0 is scanned out top-origin, so for the 1280x1024
 * target here `d = H - 1 - sy` and, since 1023 = 31 (mod 32),
 *
 *     word u lights the scanout rows sy with sy mod 32 == (31 - u) mod 32.
 *
 * That relation is what `wildcat_cs_set_polygon_stipple` in the Mesa driver is
 * derived from; this test is what stops it becoming folklore.  It also covers
 * the kernel's CMD_STATE_POLYSTIPPLE validator arm, including two frames that
 * must be REFUSED, which nothing else exercises.
 *
 * Run only with:
 *   display_target=1 double_buffer=0 pbuffer_clear=0
 *
 * docs/10-fragment-pipeline.md section 10.12
 */
#define _GNU_SOURCE
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/mman.h>

#include <xf86drm.h>
#include <xf86drmMode.h>

#include "../wildcat_bar_guard.h"

#include "../wildcat_drm.h"
#include "../wildcat_3d_client.h"

#define W 1280
#define H 1024
#define TILE 32
#define COMMAND_WORDS 4096

static int fd;
static uint32_t fb_id;
static uint32_t fb_handle;
static unsigned stride_px;
static volatile const uint8_t *bar0;
static size_t bar0_size;
static int failures;

static uint32_t command[COMMAND_WORDS];
static struct wc3c_entry entries[WC3C_MAX_ENTRIES];
static struct wc3c_stream stream = {
	.words = command,
	.capacity = COMMAND_WORDS,
	.entries = entries,
	.entry_capacity = WC3C_MAX_ENTRIES,
};

static void check(int condition, const char *what)
{
	printf("  [%s] %s\n", condition ? "PASS" : "FAIL", what);
	if (!condition)
		failures++;
}

static unsigned next_pow2(unsigned value)
{
	unsigned result = 1;

	while (result < value)
		result <<= 1;
	return result;
}

static int require_parameter(const char *name, const char *expected)
{
	char path[160];
	char value[32] = { 0 };
	FILE *file;

	snprintf(path, sizeof(path), "/sys/module/wildcat_kms/parameters/%s",
		 name);
	file = fopen(path, "r");
	if (!file) {
		perror(path);
		return 0;
	}
	if (!fgets(value, sizeof(value), file)) {
		perror(path);
		fclose(file);
		return 0;
	}
	fclose(file);
	value[strcspn(value, "\n")] = '\0';
	if (strcmp(value, expected)) {
		fprintf(stderr, "%s=%s, required %s\n", name, value, expected);
		return 0;
	}
	return 1;
}

static int do_modeset(void)
{
	struct drm_mode_create_dumb creq = { 0 };
	drmModeRes *res = drmModeGetResources(fd);
	drmModeConnector *conn = NULL;
	drmModeModeInfo mode;
	int i;
	int index = -1;
	int ret = 1;

	if (!res) {
		perror("GetResources");
		return 1;
	}
	for (i = 0; i < res->count_connectors && !conn; i++) {
		drmModeConnector *candidate =
			drmModeGetConnector(fd, res->connectors[i]);

		if (candidate &&
		    candidate->connection == DRM_MODE_CONNECTED &&
		    candidate->count_modes)
			conn = candidate;
		else if (candidate)
			drmModeFreeConnector(candidate);
	}
	if (!conn || !res->count_crtcs) {
		fprintf(stderr, "no connected connector with a mode\n");
		goto out;
	}
	for (i = 0; i < conn->count_modes; i++)
		if (conn->modes[i].hdisplay == W &&
		    conn->modes[i].vdisplay == H) {
			index = i;
			break;
		}
	if (index < 0) {
		fprintf(stderr, "required mode %ux%u is unavailable\n", W, H);
		goto out;
	}

	mode = conn->modes[index];
	creq.width = W;
	creq.height = H;
	creq.bpp = 32;
	if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq)) {
		perror("CREATE_DUMB");
		goto out;
	}
	fb_handle = creq.handle;
	if (drmModeAddFB(fd, W, H, 24, 32, creq.pitch, fb_handle, &fb_id)) {
		perror("AddFB");
		goto out;
	}
	if (drmModeSetCrtc(fd, res->crtcs[0], fb_id, 0, 0,
			   &conn->connector_id, 1, &mode)) {
		perror("SetCrtc");
		goto out;
	}
	printf("modeset=%ux%u@%u crtc=%u connector=%u\n",
	       W, H, mode.vrefresh, res->crtcs[0], conn->connector_id);
	ret = 0;
out:
	if (conn)
		drmModeFreeConnector(conn);
	drmModeFreeResources(res);
	return ret;
}

static void undo_modeset(void)
{
	if (fb_id)
		drmModeRmFB(fd, fb_id);
	if (fb_handle) {
		struct drm_mode_destroy_dumb dreq = {
			.handle = fb_handle,
		};

		drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
	}
}

static int map_bar0(void)
{
	const char *path = "/sys/class/drm/card0/device/resource0";
	int bar_fd = open(path, O_RDONLY);

	if (bar_fd < 0) {
		perror(path);
		return 1;
	}
	stride_px = next_pow2(W);
	bar0_size = (size_t)stride_px * H * 4;
	bar0 = mmap(NULL, bar0_size, PROT_READ, MAP_SHARED, bar_fd, 0);
	close(bar_fd);
	if (bar0 == MAP_FAILED) {
		bar0 = NULL;
		perror("mmap resource0");
		return 1;
	}
	return 0;
}

/* White was drawn here?  The clear is black and the quad is white, so one
 * channel decides it and there is no halfway value to argue about. */
static int lit(unsigned x, unsigned sy)
{
	wc_bar_check();
	return bar0[((size_t)sy * stride_px + x) * 4] > 0x7f;
}

static uint32_t command_le[COMMAND_WORDS];

static const void *pack_command_le(void)
{
	unsigned i;

	for (i = 0; i < stream.count; i++)
		command_le[i] = htole32(command[i]);
	return command_le;
}

static int wait_sequence(uint64_t sequence, uint32_t flags)
{
	struct drm_wildcat_wait wait = {
		.size = sizeof(wait),
		.flags = flags,
		.sequence = sequence,
		.timeout_ns = 1000000000ULL,
	};

	return drmIoctl(fd, DRM_IOCTL_WILDCAT_WAIT, &wait);
}

static int clear_color(uint64_t *sequence)
{
	struct drm_wildcat_clear clear = {
		.size = sizeof(clear),
		.buffers = DRM_WILDCAT_CLEAR_COLOR,
		.color = 0x00000000,
	};

	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_CLEAR, &clear))
		return -1;
	*sequence = clear.out_sequence;
	return wait_sequence(clear.out_sequence, 0);
}

static int submit_draw(uint64_t *sequence)
{
	struct drm_wildcat_submit submit = {
		.size = sizeof(submit),
		.op = DRM_WILDCAT_SUBMIT_DRAW,
		.commands = (uintptr_t)pack_command_le(),
		.command_words = stream.count,
		.num_entries = stream.entry_count,
		.entries = (uintptr_t)entries,
	};

	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &submit))
		return -1;
	*sequence = submit.out_sequence;
	return wait_sequence(submit.out_sequence, 0);
}

static int finish_draw(uint64_t draw_sequence)
{
	struct drm_wildcat_submit submit = {
		.size = sizeof(submit),
		.op = DRM_WILDCAT_SUBMIT_FINISH,
	};

	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &submit))
		return -1;
	if (submit.out_sequence < draw_sequence) {
		errno = EIO;
		return -1;
	}
	return wait_sequence(submit.out_sequence, DRM_WILDCAT_WAIT_RENDER);
}

/* Two triangles covering the whole clip volume, white. */
static void emit_full_quad(void)
{
	static const float vertices[6 * WC3C_FLOATS_PER_VERTEX] = {
		1.0f, 1.0f, 1.0f, -1.0f, -1.0f, 0.0f,
		1.0f, 1.0f, 1.0f,  1.0f, -1.0f, 0.0f,
		1.0f, 1.0f, 1.0f,  1.0f,  1.0f, 0.0f,
		1.0f, 1.0f, 1.0f, -1.0f, -1.0f, 0.0f,
		1.0f, 1.0f, 1.0f,  1.0f,  1.0f, 0.0f,
		1.0f, 1.0f, 1.0f, -1.0f,  1.0f, 0.0f,
	};

	wc3c_emit_triangles(&stream, vertices, 6);
}

/*
 * `mask` is already the WIRE form -- bit b of word u is the pixel at
 * x mod 32 == b -- because that is the layer under test.  Converting from some
 * other convention here would put the thing being measured on both sides of the
 * comparison.
 */
static int build_draw(const uint32_t mask[TILE], int enabled, int prev_enabled)
{
	struct wc3c_polygon_stipple_state stip;

	memset(&stip, 0, sizeof(stip));
	stip.enabled = enabled;
	stip.prev_enabled = prev_enabled;
	if (mask)
		memcpy(stip.mask, mask, sizeof(stip.mask));

	if (wc3c_emit_state_block(&stream, W, H))
		return 1;
	wc3c_emit_polygon_stipple_state(&stream, &stip,
		(const struct wc3c_polygon_offset_state *)0);
	emit_full_quad();
	wc3c_emit_flush_trailer(&stream);
	return stream.failed;
}

static int draw_with(const uint32_t mask[TILE], int enabled, int prev_enabled)
{
	uint64_t sequence = 0;

	if (clear_color(&sequence))
		return -1;
	if (build_draw(mask, enabled, prev_enabled)) {
		fprintf(stderr, "command build failed\n");
		return -1;
	}
	if (submit_draw(&sequence))
		return -1;
	return finish_draw(sequence);
}

/*
 * The rule under test, spelled once: BAR0 is top-origin, device space is
 * bottom-origin, H-1 = 1023 = 31 (mod 32).
 */
static unsigned word_for_scanout_row(unsigned sy)
{
	return (H - 1u - sy) & (TILE - 1u);
}

/* Which stipple words the lit scanout rows of one tile correspond to. */
static uint32_t lit_words(unsigned x, unsigned sy0)
{
	uint32_t m = 0;
	unsigned i;

	for (i = 0; i < TILE; i++)
		if (lit(x, sy0 + i))
			m |= 1u << word_for_scanout_row(sy0 + i);
	return m;
}

static uint32_t lit_bits(unsigned x0, unsigned sy)
{
	uint32_t m = 0;
	unsigned i;

	for (i = 0; i < TILE; i++)
		if (lit(x0 + i, sy))
			m |= 1u << i;
	return m;
}

/*
 * A frame the kernel must REFUSE.  Nothing else covers the new validator arm,
 * and a validator that accepts a malformed frame is how a wrong register value
 * reaches the engine.
 */
static int expect_refused(const char *what, unsigned entry_type,
			  unsigned word_index, uint32_t value)
{
	struct drm_wildcat_submit submit;
	uint32_t saved;
	unsigned i;
	int ret;
	int saved_errno;
	uint32_t mask[TILE];

	for (i = 0; i < TILE; i++)
		mask[i] = 0xaaaaaaaau;
	if (build_draw(mask, 1, 0))
		return 1;
	for (i = 0; i < stream.entry_count; i++)
		if (entries[i].type == entry_type)
			break;
	if (i == stream.entry_count) {
		check(0, "the frame under test was emitted at all");
		return 1;
	}
	saved = command[entries[i].offset_words + word_index];
	command[entries[i].offset_words + word_index] = value;

	memset(&submit, 0, sizeof(submit));
	submit.size = sizeof(submit);
	submit.op = DRM_WILDCAT_SUBMIT_DRAW;
	submit.commands = (uintptr_t)pack_command_le();
	submit.command_words = stream.count;
	submit.num_entries = stream.entry_count;
	submit.entries = (uintptr_t)entries;
	ret = drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &submit);
	saved_errno = errno;
	command[entries[i].offset_words + word_index] = saved;

	check(ret && saved_errno == EINVAL, what);
	return 0;
}

static int run_hardware(void)
{
	uint32_t mask[TILE];
	unsigned i;
	int ok;

	/* Control 1: all ones is not a stipple -- the emitter sends nothing and
	 * the whole quad must be drawn.  A control that cannot fake a pass. */
	for (i = 0; i < TILE; i++)
		mask[i] = 0xffffffffu;
	if (draw_with(mask, 1, 0))
		goto engine_failed;
	ok = 1;
	for (i = 0; i < TILE; i++)
		if (!lit(W / 2, H / 2 + i) || !lit(W / 2 + i, H / 2))
			ok = 0;
	check(ok, "an all-ones mask draws every fragment");

	/* Control 2: all zeros draws nothing at all. */
	for (i = 0; i < TILE; i++)
		mask[i] = 0;
	if (draw_with(mask, 1, 1))
		goto engine_failed;
	ok = 1;
	for (i = 0; i < TILE; i++)
		if (lit(W / 2, H / 2 + i) || lit(W / 2 + i, H / 2))
			ok = 0;
	check(ok, "an all-zeros mask draws nothing");

	/* The ROW rule: one word at a time. */
	for (i = 0; i < 4; i++) {
		static const unsigned probe[4] = { 0, 1, 17, 31 };
		const unsigned u = probe[i];
		uint32_t got;
		char label[128];

		memset(mask, 0, sizeof(mask));
		mask[u] = 0xffffffffu;
		if (draw_with(mask, 1, 1))
			goto engine_failed;
		got = lit_words(W / 2, H / 2);
		snprintf(label, sizeof(label),
			 "word %2u lights word set 0x%08x (want 0x%08x)",
			 u, got, 1u << u);
		check(got == (1u << u), label);
	}

	/* The BIT rule: one column at a time. */
	for (i = 0; i < 4; i++) {
		static const unsigned probe[4] = { 0, 1, 17, 31 };
		const unsigned b = probe[i];
		unsigned j;
		uint32_t got;
		char label[128];

		for (j = 0; j < TILE; j++)
			mask[j] = 1u << b;
		if (draw_with(mask, 1, 1))
			goto engine_failed;
		got = lit_bits((W / 2) & ~(TILE - 1u), H / 2);
		snprintf(label, sizeof(label),
			 "bit  %2u lights column set 0x%08x (want 0x%08x)",
			 b, got, 1u << b);
		check(got == (1u << b), label);
	}

	/* A whole asymmetric pattern, over four tiles. */
	{
		uint32_t s = 0x2545f491u;
		unsigned x0 = (W / 2) & ~(TILE - 1u);
		unsigned y0 = (H / 2) & ~(TILE - 1u);
		unsigned bad = 0;

		for (i = 0; i < TILE; i++) {
			s ^= s << 13;
			s ^= s >> 17;
			s ^= s << 5;
			mask[i] = s;
		}
		if (draw_with(mask, 1, 1))
			goto engine_failed;
		for (i = 0; i < 2 * TILE; i++) {
			unsigned j;

			for (j = 0; j < 2 * TILE; j++) {
				unsigned sy = y0 + i;
				unsigned x = x0 + j;
				int want = (mask[word_for_scanout_row(sy)] >>
					    (x & (TILE - 1u))) & 1;

				if (lit(x, sy) != want && bad++ < 6)
					printf("      (%4u,%4u): drew %d, "
					       "rule says %d [word %u bit %u]\n",
					       x, sy, lit(x, sy), want,
					       word_for_scanout_row(sy),
					       x & (TILE - 1u));
			}
		}
		check(!bad, "a 32x32 pattern lands where the hardware rule says");
	}

	/* The live -> dead transition has to reach register 7, because it
	 * persists across submissions. */
	if (draw_with((const uint32_t *)0, 0, 1))
		goto engine_failed;
	ok = 1;
	for (i = 0; i < TILE; i++)
		if (!lit(W / 2, H / 2 + i) || !lit(W / 2 + i, H / 2))
			ok = 0;
	check(ok, "the disable transition draws every fragment again");
	return 0;

engine_failed:
	fprintf(stderr,
		"CLEAR/DRAW/FINISH failed (%s): sync and REBOOT before another engine operation\n",
		strerror(errno));
	return errno == EINVAL || errno == EOPNOTSUPP ? 3 : 2;
}

static int run_negative(void)
{
	/* Word 6 is the polygon raster mode.  Arming the unit is only legal
	 * together with the mask, and the mask only with the enable. */
	if (expect_refused("a stipple frame with the enable bit cleared is refused",
			   DRM_WILDCAT_CMD_STATE_POLYSTIPPLE, 6, 0x00000000))
		return 1;
	if (expect_refused("a stipple frame with an unknown raster-mode bit is refused",
			   DRM_WILDCAT_CMD_STATE_POLYSTIPPLE, 6, 0x400ffc01))
		return 1;
	if (expect_refused("polygon smooth needs both vendor bits",
			   DRM_WILDCAT_CMD_STATE_POLYSTIPPLE, 6, 0xc00ffc00))
		return 1;
	/* Word 7 is the bulk opcode. */
	if (expect_refused("a stipple frame whose bulk opcode is not 0x67 is refused",
			   DRM_WILDCAT_CMD_STATE_POLYSTIPPLE, 7, 0x68000000))
		return 1;
	return 0;
}

int main(int argc, char **argv)
{
	const char *path = argc > 1 ? argv[1] : "/dev/dri/card0";
	const char *mode = argc > 2 ? argv[2] : "all";
	struct drm_wildcat_get_info info = {
		.size = sizeof(info),
	};
	int ret = 0;

	if (strcmp(mode, "all") && strcmp(mode, "negative-only") &&
	    strcmp(mode, "hardware-only")) {
		fprintf(stderr,
			"usage: %s [/dev/dri/card0] [all|negative-only|hardware-only]\n",
			argv[0]);
		return 1;
	}
	if (!require_parameter("display_target", "1") ||
	    !require_parameter("double_buffer", "N") ||
	    !require_parameter("pbuffer_clear", "0"))
		return 1;

	fd = open(path, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		perror(path);
		return 1;
	}
	if (drmSetMaster(fd) && errno != EINVAL && errno != EACCES)
		perror("drmSetMaster");
	if (do_modeset())
		return 1;
	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_GET_INFO, &info)) {
		perror("GET_INFO");
		return 1;
	}
	printf("ABI=%u.%u features=%#llx\n", info.abi_major, info.abi_minor,
	       (unsigned long long)info.features);
	check(info.abi_major == 1 && info.abi_minor >= 33,
	      "ABI 1.33 polygon stipple is advertised");
	check((info.features & DRM_WILDCAT_FEATURE_POLY_STIPPLE) != 0,
	      "DRM_WILDCAT_FEATURE_POLY_STIPPLE is set");
	if (failures || map_bar0())
		return 1;

	if (strcmp(mode, "hardware-only")) {
		printf("\n== validator-only negative gate ==\n");
		ret = run_negative();
	}
	if (!ret && strcmp(mode, "negative-only")) {
		printf("\n== hardware gate ==\n");
		ret = run_hardware();
	}

	printf("\n== %s: %d failure(s) ==\n",
	       failures || ret ? "FAIL" : "PASS", failures);
	munmap((void *)bar0, bar0_size);
	undo_modeset();
	close(fd);
	return ret ? ret : failures ? 1 : 0;
}
