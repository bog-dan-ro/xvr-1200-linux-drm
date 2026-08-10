// SPDX-License-Identifier: MIT
/*
 * Direct ABI 1.5 depth-test and typed-clear gate for the XVR-1200 display
 * target.
 *
 * Each cycle draws one red triangle with GL_ALWAYS and depth writes enabled,
 * then draws the same triangle with GL_LESS.  A farther blue challenger must
 * be rejected; a nearer green challenger must replace red.  The first request
 * deliberately sets one forbidden alpha bit and must be rejected by the
 * kernel before any engine operation.
 *
 * Run only with:
 *   display_target=1 double_buffer=0 pbuffer_clear=0
 *
 * Each cycle uses DRM_IOCTL_WILDCAT_CLEAR to initialize both color and depth;
 * no debug clear is hidden in DRAW.  The gate also proves a half-range
 * depth-only clear leaves color unchanged.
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

#include "../wildcat_drm.h"
#include "../wildcat_3d_client.h"

#define W 1280
#define H 1024
#define COMMAND_WORDS 4096
#define SAMPLE_COUNT 9

struct sample_point {
	unsigned x;
	unsigned y;
};

static const struct sample_point samples[SAMPLE_COUNT] = {
	{ W / 2, H / 2 },
	{ W / 2 - 40, H / 2 },
	{ W / 2 + 40, H / 2 },
	{ W / 2, H / 2 - 50 },
	{ W / 2, H / 2 + 50 },
	{ 20, 16 },
	{ W - 8, 16 },
	{ 20, H - 8 },
	{ W - 8, H - 8 },
};

static int fd;
static uint32_t fb_id;
static uint32_t fb_handle;
static unsigned stride_px;
static volatile const uint8_t *bar0;
static size_t bar0_size;
static size_t depth_offset;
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
	size_t image_span;
	size_t overlay_span;
	int bar_fd = open(path, O_RDONLY);

	if (bar_fd < 0) {
		perror(path);
		return 1;
	}
	stride_px = next_pow2(W);
	image_span = (size_t)stride_px * H * 4;
	overlay_span = (size_t)stride_px * H;
	depth_offset = 2 * image_span + 2 * overlay_span;
	bar0_size = depth_offset + image_span;
	bar0 = mmap(NULL, bar0_size, PROT_READ, MAP_SHARED, bar_fd, 0);
	close(bar_fd);
	if (bar0 == MAP_FAILED) {
		bar0 = NULL;
		perror("mmap resource0");
		return 1;
	}
	return 0;
}

static void read_rgb(unsigned x, unsigned y,
		     uint8_t *red, uint8_t *green, uint8_t *blue)
{
	size_t offset = ((size_t)y * stride_px + x) * 4;

	*red = bar0[offset];
	*green = bar0[offset + 1];
	*blue = bar0[offset + 2];
}

static void print_depth_raw(unsigned x, unsigned y, const char *name)
{
	size_t offset = depth_offset + ((size_t)y * stride_px + x) * 4;

	printf("  depth %-7s (%4u,%4u) off %#zx = %02x/%02x/%02x/%02x\n",
	       name, x, y, offset, bar0[offset], bar0[offset + 1],
	       bar0[offset + 2], bar0[offset + 3]);
}

static uint32_t read_depth_raw(unsigned x, unsigned y)
{
	size_t offset = depth_offset + ((size_t)y * stride_px + x) * 4;

	return (uint32_t)bar0[offset] |
	       (uint32_t)bar0[offset + 1] << 8 |
	       (uint32_t)bar0[offset + 2] << 16 |
	       (uint32_t)bar0[offset + 3] << 24;
}

static void emit_depth_state(unsigned function, int write, int enabled)
{
	wc3c_begin(&stream, DRM_WILDCAT_CMD_STATE_DEPTH);
	wc3c_put(&stream, 0x00400008);
	wc3c_put(&stream, 0x5b000002);
	wc3c_put(&stream, 0x5a000000);
	wc3c_put(&stream, 0x53000000);
	wc3c_put(&stream, 0x54ff00ff);
	wc3c_put(&stream, 0x63000080);
	wc3c_put(&stream, (write ? 0x80000000 : 0) |
			 ((function & 7) << 16));
	wc3c_put(&stream, 0x61000001);
	wc3c_put(&stream, 0x80201000 |
			 (enabled ? 0x02000000 : 0));
	wc3c_put(&stream, 0x00400002);
	wc3c_put(&stream, 0x5a000001);
	wc3c_put(&stream, 0x5b000001);
	wc3c_end(&stream);
}

/*
 * __CGValidateFragmentRegisters maps an effective depth test to
 * dwEnableFlags bit 1.  RHEL3 __TC3ValidateFunctions consumes that bit by
 * changing the unlit/untextured FILL vertex-mode base from 0x20004300 to
 * 0x20004b00.  This is an output-format change, not part of the fragment
 * compare register itself: without it colour is produced but no triangle
 * depth reaches the resolver.
 */
static void emit_depth_vertex_modes(void)
{
	wc3c_begin(&stream, DRM_WILDCAT_CMD_STATE_VMODES);
	wc3c_put(&stream, 0x1080b005);
	wc3c_put(&stream, 0x20004b02);
	wc3c_put(&stream, 0x20004b02);
	wc3c_put(&stream, 0x20004b02);
	wc3c_put(&stream, 0x20004b02);
	wc3c_put(&stream, 0x20004b00);
	wc3c_end(&stream);
}

static void emit_triangle(float red, float green, float blue, float z)
{
	float vertices[3 * WC3C_FLOATS_PER_VERTEX] = {
		red, green, blue,  0.0f,  0.8f, z,
		red, green, blue, -0.8f, -0.8f, z,
		red, green, blue,  0.8f, -0.8f, z,
	};

	wc3c_emit_triangles(&stream, vertices, 3);
}

static int build_depth_pair(float challenger_z,
			    float red, float green, float blue)
{
	if (wc3c_emit_state_block(&stream, W, H))
		return 1;

	/* GL_ALWAYS = 0x207 -> low three hardware function bits are 7. */
	emit_depth_state(7, 1, 1);
	emit_depth_vertex_modes();
	emit_triangle(1.0f, 0.0f, 0.0f, 0.0f);

	/* GL_LESS = 0x201 -> low three hardware function bits are 1. */
	emit_depth_state(1, 1, 1);
	emit_triangle(red, green, blue, challenger_z);
	wc3c_emit_flush_trailer(&stream);
	return stream.failed;
}

struct command_bo {
	uint32_t handle;
	uint64_t size;
};

static struct command_bo upload_command(void)
{
	struct drm_mode_create_dumb creq = {
		.width = COMMAND_WORDS,
		.height = 1,
		.bpp = 32,
	};
	struct drm_mode_map_dumb mreq = { 0 };
	struct command_bo bo = { 0 };
	uint32_t *map;
	unsigned i;

	if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq)) {
		perror("command CREATE_DUMB");
		return bo;
	}
	mreq.handle = creq.handle;
	if (drmIoctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &mreq)) {
		perror("command MAP_DUMB");
		goto destroy;
	}
	map = mmap(NULL, creq.size, PROT_READ | PROT_WRITE, MAP_SHARED,
		   fd, mreq.offset);
	if (map == MAP_FAILED) {
		perror("command mmap");
		goto destroy;
	}
	for (i = 0; i < stream.count; i++)
		map[i] = htole32(command[i]);
	munmap(map, creq.size);
	bo.handle = creq.handle;
	bo.size = creq.size;
	return bo;
destroy:
	drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB,
		 &(struct drm_mode_destroy_dumb){ .handle = creq.handle });
	return bo;
}

static void destroy_command(struct command_bo bo)
{
	if (bo.handle)
		drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB,
			 &(struct drm_mode_destroy_dumb){ .handle = bo.handle });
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

static int clear_buffers(uint32_t buffers, uint32_t color, uint32_t depth,
			 uint64_t *sequence)
{
	struct drm_wildcat_clear clear = {
		.size = sizeof(clear),
		.buffers = buffers,
		.color = color,
		.depth = depth,
	};

	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_CLEAR, &clear))
		return -1;
	*sequence = clear.out_sequence;
	return wait_sequence(clear.out_sequence, 0);
}

static int submit_draw(struct command_bo bo, uint64_t *sequence)
{
	struct drm_wildcat_submit submit = {
		.size = sizeof(submit),
		.op = DRM_WILDCAT_SUBMIT_DRAW,
		.command_handle = bo.handle,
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

static int validator_negative(void)
{
	struct drm_wildcat_submit submit;
	struct command_bo bo;
	uint32_t offset = 0;
	unsigned i;
	int ret;
	int saved_errno;

	if (build_depth_pair(0.5f, 0.0f, 0.0f, 1.0f))
		return 1;
	for (i = 0; i < stream.entry_count; i++)
		if (entries[i].type == DRM_WILDCAT_CMD_STATE_DEPTH) {
			offset = entries[i].offset_words;
			break;
		}
	if (i == stream.entry_count)
		return 1;

	/* Alpha-reference bit 0 is outside the depth-only 0x80070000 mask. */
	command[offset + 6] |= 1;
	bo = upload_command();
	if (!bo.handle)
		return 1;
	submit = (struct drm_wildcat_submit) {
		.size = sizeof(submit),
		.op = DRM_WILDCAT_SUBMIT_DRAW,
		.command_handle = bo.handle,
		.command_words = stream.count,
		.num_entries = stream.entry_count,
		.entries = (uintptr_t)entries,
	};
	ret = drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &submit);
	saved_errno = ret ? errno : 0;
	if (!ret) {
		/*
		 * This is a test failure, but the kernel has accepted a DRAW.
		 * Retire and drain it before destroying the command BO or
		 * returning; the injected alpha-reference bit is hardware-safe.
		 */
		if (wait_sequence(submit.out_sequence, 0) ||
		    finish_draw(submit.out_sequence)) {
			fprintf(stderr,
				"unexpectedly accepted negative DRAW did not drain: sync and REBOOT\n");
			destroy_command(bo);
			return 2;
		}
	}
	destroy_command(bo);
	printf("forbidden depth-state bit: ret=%d errno=%d (%s)\n",
	       ret, saved_errno, strerror(saved_errno));
	check(ret != 0 && saved_errno == EINVAL,
	      "the depth-only validator rejects an alpha-control bit");
	return ret == 0 || saved_errno != EINVAL;
}

static int clear_validator_negative(void)
{
	struct drm_wildcat_clear invalid[] = {
		{
			.size = sizeof(struct drm_wildcat_clear) - 4,
			.buffers = DRM_WILDCAT_CLEAR_COLOR,
		},
		{
			.size = sizeof(struct drm_wildcat_clear),
			.flags = 4,
			.buffers = DRM_WILDCAT_CLEAR_COLOR,
		},
		{
			.size = sizeof(struct drm_wildcat_clear),
			.buffers = 4,
		},
		{
			.size = sizeof(struct drm_wildcat_clear),
			.buffers = DRM_WILDCAT_CLEAR_DEPTH,
			.color = 1,
		},
		{
			.size = sizeof(struct drm_wildcat_clear),
			.buffers = DRM_WILDCAT_CLEAR_COLOR,
			.depth = 1,
		},
		{
			.size = sizeof(struct drm_wildcat_clear),
			.flags = DRM_WILDCAT_CLEAR_COLOR_MASK_VALID,
			.buffers = DRM_WILDCAT_CLEAR_COLOR,
			.color_mask = 0x00fe0000,
		},
		{
			.size = sizeof(struct drm_wildcat_clear),
			.buffers = DRM_WILDCAT_CLEAR_COLOR,
			.color_mask = 0xffffffff,
		},
		{
			.size = sizeof(struct drm_wildcat_clear),
			.flags = DRM_WILDCAT_CLEAR_ALPHA_BUFFER,
			.buffers = DRM_WILDCAT_CLEAR_DEPTH,
		},
	};
	static const char * const names[] = {
		"short size",
		"unknown flags",
		"unknown buffer bit",
		"color without COLOR",
		"depth without DEPTH",
		"non-binary color-mask byte",
		"color mask without valid flag",
		"alpha-buffer flag without COLOR",
	};
	unsigned i;

	for (i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
		int ret = drmIoctl(fd, DRM_IOCTL_WILDCAT_CLEAR, &invalid[i]);
		int saved_errno = ret ? errno : 0;

		printf("%s: ret=%d errno=%d (%s)\n",
		       names[i], ret, saved_errno, strerror(saved_errno));
		check(ret != 0 && saved_errno == EINVAL, names[i]);
		if (!ret) {
			if (wait_sequence(invalid[i].out_sequence, 0) ||
			    finish_draw(invalid[i].out_sequence)) {
				fprintf(stderr,
					"unexpectedly accepted CLEAR did not drain: sync and REBOOT\n");
				return 2;
			}
		}
	}
	return failures ? 1 : 0;
}

static int run_clear_gate(void)
{
	uint64_t sequence;
	uint8_t red, green, blue;
	int ret;

	printf("\n== production clear gate ==\n");
	ret = clear_buffers(DRM_WILDCAT_CLEAR_COLOR |
			    DRM_WILDCAT_CLEAR_DEPTH,
			    0x00112233, UINT32_MAX, &sequence);
	if (ret)
		goto failed;
	if (finish_draw(sequence))
		goto failed;

	ret = clear_buffers(DRM_WILDCAT_CLEAR_DEPTH, 0, 0x80000000,
			    &sequence);
	if (ret)
		goto failed;
	if (finish_draw(sequence))
		goto failed;

	read_rgb(W / 2, H / 2, &red, &green, &blue);
	printf("  color after depth-only clear = %02x/%02x/%02x\n",
	       red, green, blue);
	print_depth_raw(W / 2, H / 2, "half");
	check(red == 0x11 && green == 0x22 && blue == 0x33,
	      "depth-only clear preserved color");
	check(read_depth_raw(W / 2, H / 2) == 0x7fffff80,
	      "UNORM32 0x80000000 mapped to native 0x7fffff80");
	return failures ? 1 : 0;

failed:
	fprintf(stderr,
		"CLEAR/FINISH failed (%s): sync and REBOOT before another engine operation\n",
		strerror(errno));
	return errno == EINVAL || errno == EOPNOTSUPP ? 3 : 2;
}

static int check_pixels(unsigned cycle)
{
	unsigned i;
	int inside_ok = 1;
	int outside_ok = 1;

	for (i = 0; i < SAMPLE_COUNT; i++) {
		uint8_t red, green, blue;

		read_rgb(samples[i].x, samples[i].y, &red, &green, &blue);
		printf("  (%4u,%4u) = %02x/%02x/%02x\n",
		       samples[i].x, samples[i].y, red, green, blue);
		if (i < 5) {
			if (!cycle) {
				if (red < 0xf0 || green > 0x0f || blue > 0x0f)
					inside_ok = 0;
			} else if (red > 0x0f || green < 0xf0 || blue > 0x0f) {
				inside_ok = 0;
			}
		} else if (red || green || blue) {
			outside_ok = 0;
		}
	}
	check(inside_ok, cycle ?
	      "near GL_LESS challenger replaced red with green" :
	      "far GL_LESS challenger was rejected and red remained");
	check(outside_ok, "the outside samples retain the black clear");
	print_depth_raw(W / 2, H / 2, "inside");
	print_depth_raw(20, 16, "outside");
	return inside_ok && outside_ok ? 0 : 1;
}

static int run_cycle(unsigned cycle)
{
	struct command_bo bo;
	uint64_t clear_sequence = 0;
	uint64_t draw_sequence = 0;
	float z = cycle ? -0.5f : 0.5f;
	float red = 0.0f;
	float green = cycle ? 1.0f : 0.0f;
	float blue = cycle ? 0.0f : 1.0f;
	int ret;

	printf("\n== depth cycle %u: red ALWAYS, %s GL_LESS ==\n",
	       cycle + 1, cycle ? "near green" : "far blue");
	ret = clear_buffers(DRM_WILDCAT_CLEAR_COLOR |
			    DRM_WILDCAT_CLEAR_DEPTH,
			    0x00000000, UINT32_MAX, &clear_sequence);
	if (ret) {
		int saved_errno = errno;

		fprintf(stderr, "CLEAR failed: %s\n", strerror(saved_errno));
		if (saved_errno == EINVAL || saved_errno == EOPNOTSUPP)
			return 3;
		fprintf(stderr,
			"sync and REBOOT before another engine operation\n");
		return 2;
	}
	if (build_depth_pair(z, red, green, blue)) {
		fprintf(stderr, "command build failed\n");
		return 1;
	}
	printf("stream=%u words/%u entries\n",
	       stream.count, stream.entry_count);
	bo = upload_command();
	if (!bo.handle)
		return 1;
	ret = submit_draw(bo, &draw_sequence);
	destroy_command(bo);
	if (ret) {
		int saved_errno = errno;

		fprintf(stderr, "DRAW failed: %s\n", strerror(saved_errno));
		if (saved_errno == EINVAL || saved_errno == EOPNOTSUPP)
			return 3;
		fprintf(stderr,
			"sync and REBOOT before another engine operation\n");
		return 2;
	}
	ret = finish_draw(draw_sequence);
	if (ret) {
		fprintf(stderr,
			"FINISH failed (%s): sync and REBOOT before another engine operation\n",
			strerror(errno));
		return 2;
	}
	printf("DRAW sequence=%llu, render fence complete\n",
	       (unsigned long long)draw_sequence);
	return check_pixels(cycle);
}

int main(int argc, char **argv)
{
	const char *path = argc > 1 ? argv[1] : "/dev/dri/card0";
	const char *mode = argc > 2 ? argv[2] : "all";
	struct drm_wildcat_get_info info = {
		.size = sizeof(info),
	};
	int ret;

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
	printf("ABI=%u.%u features=%#llx firmware=%u\n",
	       info.abi_major, info.abi_minor,
	       (unsigned long long)info.features, info.firmware_mode);
	check(info.abi_major == 1 && info.abi_minor >= 5,
	      "ABI 1.5 typed color/depth clear is advertised");
	check(info.features & DRM_WILDCAT_FEATURE_SUBMIT,
	      "native submission is available");
	check(info.features & DRM_WILDCAT_FEATURE_DEPTH,
	      "native depth state and clear are available");
	if (failures || map_bar0())
		return 1;

	if (strcmp(mode, "hardware-only")) {
		printf("\n== validator-only negative gate ==\n");
		ret = validator_negative();
		if (ret)
			goto out;
		ret = clear_validator_negative();
		if (ret)
			goto out;
	}
	if (!strcmp(mode, "negative-only")) {
		ret = 0;
		goto out;
	}

	ret = run_clear_gate();
	if (!ret)
		ret = run_cycle(0);
	if (!ret)
		ret = run_cycle(1);

out:
	printf("\n== %s: %d failure(s) ==\n",
	       failures || ret ? "FAIL" : "PASS", failures);
	munmap((void *)bar0, bar0_size);
	undo_modeset();
	close(fd);
	return ret ? ret : failures ? 1 : 0;
}
