// SPDX-License-Identifier: MIT
/*
 * Cross-draw batching gate (ABI 1.23).
 *
 * One SUBMIT_DRAW carrying SEVERAL complete state blocks, which is what lets a
 * GL client stop paying one submission plus one blocking wait per draw call.
 * Two things have to hold for that, and both are checked here against the
 * hardware rather than against the emitter alone:
 *
 *  1. The kernel accepts more than one state block per submission, and more
 *     typed entries than the pre-1.23 ceiling of 64.  This stream uses ~75.
 *
 *  2. **Every vertex-mode packet must declare the texture binding the stream
 *     has established SO FAR.**  This is the trap the whole gate exists for.
 *     wc_check_cmd_entry's CMD_STATE_VMODES arm rejects a packet whose 0x70000
 *     field disagrees with `validation->texture_bound` / `texture_vertex_mode`,
 *     and that validator state is per-SUBMISSION: it starts out "nothing
 *     bound" and is moved only by a CMD_STATE_TEXTURE entry.
 *
 *     The default state block emits a vertex-mode packet.  At the head of a
 *     submission its untextured 0x20004300 is right, because nothing is bound
 *     yet.  Appended after a textured draw it is WRONG -- the stream still has
 *     a texture bound -- and the kernel refuses the whole submission with
 *     -EINVAL.  Not the entry: the submission.  Every draw batched into it is
 *     lost at once, and SUBMIT/DRAW reports a single error for all of them, so
 *     a client sees a frame that is missing most of its geometry and no
 *     per-draw complaint anywhere.  That is exactly how it presented: Quake III
 *     got faster and drew nothing recognisable.
 *
 * So the gate is built in two arms out of the same three draws:
 *
 *   left third   textured RED    (fresh state block, nothing bound yet)
 *   middle third textured GREEN  (APPENDED block, a texture already bound)
 *   right third  untextured BLUE (APPENDED block, then a texture disable)
 *
 *   correct arm    every appended block declares the live binding -> accepted,
 *                  and all three thirds carry their own colour.
 *   regression arm the middle block declares the fresh-context zero instead
 *                  -> the kernel MUST reject the submission.  If it is ever
 *                  accepted, this gate is no longer testing anything.
 *
 * Run only with:
 *   display_target=1 double_buffer=0 pbuffer_clear=0
 * Requires DRM master, so no X server or other master may hold the device.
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

#include <sys/ioctl.h>
#include <sys/mman.h>

#include <xf86drm.h>
#include <xf86drmMode.h>

#include "../wildcat_drm.h"
#include "../wildcat_3d_client.h"

#define W 1280
#define H 1024
#define COMMAND_WORDS 8192
#define TEX_W 32
#define TEX_H 32

/* Each draw covers one third of the screen in x, and most of it in y. */
#define QUAD_Y 0.85f

static int fd;
static uint32_t fb_id;
static uint32_t fb_handle;
static unsigned stride_px;
static volatile const uint8_t *bar0;
static size_t bar0_size;
static int failures;
static uint32_t tex_red_address, tex_green_address;

static uint32_t command[COMMAND_WORDS];
static struct wc3c_entry entries[WC3C_MAX_ENTRIES];
static struct wc3c_stream stream = {
	.words = command,
	.capacity = COMMAND_WORDS,
	.entries = entries,
	.entry_capacity = WC3C_MAX_ENTRIES,
};

struct rgb {
	uint8_t r, g, b;
};

static const struct rgb color_red   = { 0xff, 0x00, 0x00 };
static const struct rgb color_green = { 0x00, 0xff, 0x00 };
static const struct rgb color_blue  = { 0x00, 0x00, 0xff };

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

static struct rgb read_rgb(unsigned x, unsigned y)
{
	size_t offset = ((size_t)y * stride_px + x) * 4;
	struct rgb value;

	value.r = bar0[offset];
	value.g = bar0[offset + 1];
	value.b = bar0[offset + 2];
	return value;
}

static int rgb_equal(struct rgb a, struct rgb b)
{
	return a.r == b.r && a.g == b.g && a.b == b.b;
}

static const char *classify(struct rgb value)
{
	if (rgb_equal(value, color_red))
		return "RED";
	if (rgb_equal(value, color_green))
		return "GREEN";
	if (rgb_equal(value, color_blue))
		return "BLUE";
	if (!value.r && !value.g && !value.b)
		return "black";
	return "other";
}

static int tex_ioctl(struct drm_wildcat_texture *a)
{
	int ret;

	do {
		ret = ioctl(fd, DRM_IOCTL_WILDCAT_TEXTURE, a);
	} while (ret == -1 && (errno == EINTR || errno == EAGAIN));
	return ret;
}

/* Allocate a TEX_W x TEX_H RGBA8 texture of one solid colour. */
static int make_texture(struct rgb color, uint32_t *out_address)
{
	uint8_t *texels = malloc((size_t)TEX_W * TEX_H * 4);
	struct drm_wildcat_texture req = {
		.size = sizeof(req),
		.op = DRM_WILDCAT_TEX_ALLOC,
		.format = DRM_WILDCAT_TEX_FORMAT_RGBA8,
		.width = TEX_W,
		.height = TEX_H,
		.target = DRM_WILDCAT_TEX_TARGET_2D,
		.depth = 1,
	};
	unsigned i;

	if (!texels)
		return 1;
	for (i = 0; i < TEX_W * TEX_H; i++) {
		texels[i * 4 + 0] = color.r;
		texels[i * 4 + 1] = color.g;
		texels[i * 4 + 2] = color.b;
		texels[i * 4 + 3] = 0xff;
	}
	if (tex_ioctl(&req)) {
		perror("TEX_ALLOC");
		free(texels);
		return 1;
	}
	*out_address = req.address;

	req.op = DRM_WILDCAT_TEX_UPLOAD;
	req.data = (uintptr_t)texels;
	req.data_size = (uint64_t)TEX_W * TEX_H * 4;
	if (tex_ioctl(&req)) {
		perror("TEX_UPLOAD");
		free(texels);
		return 1;
	}
	free(texels);
	return 0;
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

/* A DRAW's own fence is source-consumed only; fragments have not landed until
 * SUBMIT_FINISH publishes the render-finished point.  Reading BAR0 after the
 * draw fence alone samples an image that is still being written. */
static int finish_render(uint64_t draw_sequence)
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

static int clear_color(uint32_t color)
{
	struct drm_wildcat_clear clear = {
		.size = sizeof(clear),
		.buffers = DRM_WILDCAT_CLEAR_COLOR,
		.color = color,
	};

	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_CLEAR, &clear))
		return -1;
	return wait_sequence(clear.out_sequence, 0);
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

/* Submit the built stream.  Returns 0 accepted, -1 refused; errno is kept. */
static int submit_draw(void)
{
	struct command_bo bo = upload_command();
	struct drm_wildcat_submit submit = {
		.size = sizeof(submit),
		.op = DRM_WILDCAT_SUBMIT_DRAW,
		.command_words = stream.count,
		.num_entries = stream.entry_count,
		.entries = (uintptr_t)entries,
	};
	int ret, saved;

	if (!bo.handle)
		return -1;
	submit.command_handle = bo.handle;
	ret = drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &submit);
	saved = errno;
	if (ret) {
		destroy_command(bo);
		errno = saved;
		return -1;
	}
	ret = wait_sequence(submit.out_sequence, 0);
	if (!ret)
		ret = finish_render(submit.out_sequence);
	saved = errno;
	destroy_command(bo);
	errno = saved;
	return ret;
}

/*
 * One screen third as two triangles, s,t spanning the whole texture across it.
 * `third` is 0, 1 or 2; the clip-space band is [-1 + 2/3*third, ...] inset a
 * little so neighbouring bands cannot bleed into each other's sample point.
 */
static void band_x(unsigned third, float *lo, float *hi)
{
	float width = 2.0f / 3.0f;

	*lo = -1.0f + width * (float)third + 0.03f;
	*hi = -1.0f + width * (float)(third + 1) - 0.03f;
}

static void put_st_vertex(float *v, float s, float t, float x, float y)
{
	v[0] = s;
	v[1] = t;
	v[2] = 1.0f;		/* white vertex colour: GL_MODULATE is a pass */
	v[3] = 1.0f;
	v[4] = 1.0f;
	v[5] = x;
	v[6] = y;
	v[7] = 0.0f;
}

static void emit_textured_band(unsigned third)
{
	float v[6 * WC3C_ST_FLOATS_PER_VERTEX];
	float *p = v;
	float lo, hi;

	band_x(third, &lo, &hi);
	put_st_vertex(p, 0.0f, 0.0f, lo, -QUAD_Y); p += 8;
	put_st_vertex(p, 1.0f, 0.0f, hi, -QUAD_Y); p += 8;
	put_st_vertex(p, 1.0f, 1.0f, hi,  QUAD_Y); p += 8;
	put_st_vertex(p, 0.0f, 0.0f, lo, -QUAD_Y); p += 8;
	put_st_vertex(p, 1.0f, 1.0f, hi,  QUAD_Y); p += 8;
	put_st_vertex(p, 0.0f, 1.0f, lo,  QUAD_Y);

	wc3c_emit_triangles_st(&stream, v, 6);
}

static void emit_plain_band(unsigned third, struct rgb color)
{
	float r = color.r / 255.0f, g = color.g / 255.0f, b = color.b / 255.0f;
	float v[6 * WC3C_FLOATS_PER_VERTEX];
	float lo, hi;
	unsigned i;
	static const float corner[6][2] = {
		{ 0, 0 }, { 1, 0 }, { 1, 1 },
		{ 0, 0 }, { 1, 1 }, { 0, 1 },
	};

	band_x(third, &lo, &hi);
	for (i = 0; i < 6; i++) {
		float *p = &v[i * WC3C_FLOATS_PER_VERTEX];

		p[0] = r;
		p[1] = g;
		p[2] = b;
		p[3] = corner[i][0] ? hi : lo;
		p[4] = corner[i][1] ? QUAD_Y : -QUAD_Y;
		p[5] = 0.0f;
	}
	wc3c_emit_triangles(&stream, v, 6);
}

/*
 * Build the three-draw batch.  `middle_texture_bits` is what the SECOND draw's
 * appended state block declares as the live texture binding: 0x00060000 is the
 * truth (a 2D texture is bound), and 0 is the fresh-context value the
 * regression arm uses to prove the kernel still refuses it.
 */
static int build_batch(uint32_t middle_texture_bits)
{
	struct wc3c_texture_state tex = {
		.width = TEX_W,
		.height = TEX_H,
		.enabled = 1,
	};

	/* Draw 1: fresh state block -- nothing is bound yet, so its vertex-mode
	 * packet correctly declares "no texture". */
	tex.address = tex_red_address;
	tex.prev_enabled = 0;
	if (wc3c_emit_state_block(&stream, W, H))
		return -1;
	wc3c_emit_texture_state(&stream, &tex, NULL);
	emit_textured_band(0);

	/* Draw 2: APPENDED.  A texture is bound at this point in the stream. */
	if (wc3c_append_state_block_hw_primitive_live(
		    &stream, W, H, (const float *)0,
		    (const struct wc3c_cull_state *)0,
		    (const struct wc3c_primitive_raster_state *)0,
		    middle_texture_bits))
		return -1;
	tex.address = tex_green_address;
	tex.prev_enabled = 1;
	wc3c_emit_texture_state(&stream, &tex, NULL);
	emit_textured_band(1);

	/* Draw 3: APPENDED, then a texture DISABLE -- the other direction of the
	 * same rule.  Its block still has to declare the binding that is live
	 * when it is parsed, which is the 2D texture draw 2 left bound. */
	if (wc3c_append_state_block_hw_primitive_live(
		    &stream, W, H, (const float *)0,
		    (const struct wc3c_cull_state *)0,
		    (const struct wc3c_primitive_raster_state *)0,
		    0x00060000u))
		return -1;
	memset(&tex, 0, sizeof(tex));
	tex.prev_enabled = 1;
	wc3c_emit_texture_state(&stream, &tex, NULL);
	emit_plain_band(2, color_blue);

	wc3c_emit_flush_trailer(&stream);
	return stream.failed ? -1 : 0;
}

/* Centre of the visible part of band `third`. */
static unsigned band_sample_x(unsigned third)
{
	float lo, hi;

	band_x(third, &lo, &hi);
	return (unsigned)(((lo + hi) * 0.5f + 1.0f) * 0.5f * (float)W);
}

int main(void)
{
	struct drm_wildcat_get_info info = { .size = sizeof(info) };
	struct rgb left, middle, right;
	unsigned entries_used;
	int ret = 1;

	fd = drmOpen("wildcat", NULL);
	if (fd < 0) {
		perror("drmOpen wildcat");
		return 1;
	}
	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_GET_INFO, &info)) {
		perror("GET_INFO");
		goto out_close;
	}
	printf("abi=%u.%u features=%#llx\n", info.abi_major, info.abi_minor,
	       (unsigned long long)info.features);

	if (info.abi_major != 1 || info.abi_minor < 23) {
		printf("SKIP: cross-draw batching needs ABI 1.23 "
		       "(this kernel is %u.%u)\n",
		       info.abi_major, info.abi_minor);
		ret = 0;
		goto out_close;
	}
	if (!(info.features & DRM_WILDCAT_FEATURE_TEXTURE) ||
	    !(info.features & DRM_WILDCAT_FEATURE_TEXTURE_SAMPLE)) {
		printf("SKIP: texture sampling is not available\n");
		ret = 0;
		goto out_close;
	}
	/* double_buffer is a bool parameter, so the module reports it as N. */
	if (!require_parameter("display_target", "1") ||
	    !require_parameter("double_buffer", "N") ||
	    !require_parameter("pbuffer_clear", "0")) {
		fprintf(stderr, "required module parameters are not set\n");
		goto out_close;
	}
	if (drmSetMaster(fd)) {
		perror("SetMaster (is an X server holding the device?)");
		goto out_close;
	}
	if (do_modeset())
		goto out_master;
	if (map_bar0())
		goto out_modeset;
	if (make_texture(color_red, &tex_red_address) ||
	    make_texture(color_green, &tex_green_address))
		goto out_modeset;
	printf("textures: red @%#x, green @%#x\n", tex_red_address,
	       tex_green_address);

	/* ---- arm 1: the regression.  A fresh-context vertex mode in the
	 * middle draw's appended block must still be refused, or this gate has
	 * stopped testing the thing it exists for. ---- */
	if (build_batch(0u)) {
		check(0, "the regression-arm stream builds");
		goto out_modeset;
	}
	printf("  stream: %u words, %u entries\n", stream.count,
	       stream.entry_count);
	errno = 0;
	if (submit_draw() && errno == EINVAL) {
		check(1, "an appended state block declaring the WRONG texture "
			 "binding is refused with EINVAL");
	} else {
		check(0, "an appended state block declaring the WRONG texture "
			 "binding is refused with EINVAL");
		printf("        (this is the batching regression: the kernel "
		       "would accept a stream whose vertex modes contradict "
		       "its own texture binding)\n");
	}

	/* ---- arm 2: the correct stream ---- */
	if (clear_color(0x00000000)) {
		fprintf(stderr, "CLEAR failed: %s\n", strerror(errno));
		goto out_modeset;
	}
	if (build_batch(0x00060000u)) {
		check(0, "the batched three-draw stream builds");
		goto out_modeset;
	}
	entries_used = stream.entry_count;
	printf("  stream: %u words, %u entries (pre-1.23 ceiling was %u)\n",
	       stream.count, entries_used, WC3C_MAX_ENTRIES_ABI_1_22);
	check(entries_used > WC3C_MAX_ENTRIES_ABI_1_22,
	      "the batch really does exceed the pre-1.23 entry ceiling");
	if (submit_draw()) {
		check(0, "the batched three-draw SUBMIT_DRAW is accepted");
		fprintf(stderr, "SUBMIT/DRAW: %s\n", strerror(errno));
		goto out_modeset;
	}
	check(1, "the batched three-draw SUBMIT_DRAW is accepted");

	left = read_rgb(band_sample_x(0), H / 2);
	middle = read_rgb(band_sample_x(1), H / 2);
	right = read_rgb(band_sample_x(2), H / 2);
	printf("  bands: left=%s middle=%s right=%s\n",
	       classify(left), classify(middle), classify(right));
	check(rgb_equal(left, color_red),
	      "draw 1 (fresh block, textured) painted its band red");
	check(rgb_equal(middle, color_green),
	      "draw 2 (appended block, texture rebound) painted its band green");
	check(rgb_equal(right, color_blue),
	      "draw 3 (appended block, texture disabled) painted its band blue");

	printf("== %s: %d failure(s) ==\n", failures ? "FAIL" : "PASS",
	       failures);
	ret = failures ? 1 : 0;

out_modeset:
	undo_modeset();
out_master:
	drmDropMaster(fd);
out_close:
	if (bar0)
		munmap((void *)bar0, bar0_size);
	drmClose(fd);
	return ret;
}
