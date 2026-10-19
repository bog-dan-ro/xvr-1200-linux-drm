// SPDX-License-Identifier: MIT
/*
 * wc3dlights -- up to 32 lights on the geometry engine, without Mesa (ABI 1.76).
 *
 * The vendor advertises 32 lights: __TC3ValidateLightParameters@0013843c loads
 * `0x10860000 | 22 n` words into registers 192.. (n rounded up to even, 704
 * for 32) and writes the count into register 27 as
 * `(glc & 0xfffe07ff) | count << 11` -- six bits, [16:11], so 32 sets bit 16.
 * Mesa's MAX_LIGHTS is 8, so no GL client can ask; this builds the streams
 * from wildcat_3d_client.h directly and reads the pixels back.
 *
 * Every light is directional along +z (N.L = 1 on the facing quad), with no
 * ambient and no specular, and the vertex colour (white) tracks ambient and
 * diffuse.  The complex routine 0x20 runs (more than one light) on its
 * STR + colour + normal + XYZ layout with dummy texcoords.
 *
 *   sum    N lights of diffuse 1/32 each, N = 2, 8, 9, 16, 31, 32: the
 *          engine must add every one -- N/32 grey (16 .. 255)
 *   slot   32 lights, all black but light k (diffuse 0.5/0.25/0.75), for
 *          every k: each table slot is read -- 128/64/191 every time
 *   refuse register 27 with a count of 33 must be refused (-EINVAL)
 *
 * Run only with display_target=1 double_buffer=N pbuffer_clear=0 (the
 * production insmod), X down.
 */
#define _GNU_SOURCE
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <xf86drm.h>
#include <xf86drmMode.h>

#include "../wildcat_drm.h"
#include "../wildcat_3d_client.h"

#define W 1280
#define H 1024
#define PROBE 8
#define COMMAND_WORDS 4096
#define TOL 3

static int fd;
static uint32_t fb_id;
static uint32_t fb_handle;
static int failures;

static uint32_t command[COMMAND_WORDS];
static uint32_t command_le[COMMAND_WORDS];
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

		if (candidate && candidate->connection == DRM_MODE_CONNECTED &&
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
		struct drm_mode_destroy_dumb dreq = { .handle = fb_handle };

		drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
	}
}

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

static int clear_color(void)
{
	struct drm_wildcat_clear clear = {
		.size = sizeof(clear),
		.buffers = DRM_WILDCAT_CLEAR_COLOR,
		.color = 0x000000ff,	/* blue sentinel */
	};

	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_CLEAR, &clear))
		return -1;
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

static int read_rect(uint32_t x, uint32_t y, uint32_t out[PROBE * PROBE])
{
	struct drm_wildcat_readback rb = {
		.size = sizeof(rb),
		.x = x,
		.y = y,
		.width = PROBE,
		.height = PROBE,
		.data = (uintptr_t)out,
		.data_size = (uint64_t)PROBE * PROBE * sizeof(*out),
	};

	return drmIoctl(fd, DRM_IOCTL_WILDCAT_READBACK, &rb);
}

static int color_close(uint32_t got, unsigned r, unsigned g, unsigned b)
{
	return abs((int)((got >> 16) & 0xff) - (int)r) <= TOL &&
	       abs((int)((got >> 8) & 0xff) - (int)g) <= TOL &&
	       abs((int)(got & 0xff) - (int)b) <= TOL;
}

static int rect_all(uint32_t x, uint32_t y, unsigned r, unsigned g, unsigned b,
		    const char *what)
{
	uint32_t px[PROBE * PROBE];
	unsigned i;
	int ok = 1;

	if (read_rect(x, y, px)) {
		check(0, what);
		return -1;
	}
	for (i = 0; i < PROBE * PROBE; i++)
		if (!color_close(px[i], r, g, b))
			ok = 0;
	check(ok, what);
	if (!ok)
		printf("    at (%u,%u): first pixel %08x\n", x, y, px[0]);
	return 0;
}


static void fragment_init(struct wc3c_fragment_state *frag)
{
	memset(frag, 0, sizeof(*frag));
	frag->depth_func = 7;
	frag->alpha_func = 7;
	frag->blend_func = WC3C_BLEND_ADD;
	frag->src_rgb = frag->src_alpha = WC3C_BLEND_ONE;
	frag->dst_rgb = frag->dst_alpha = WC3C_BLEND_ZERO;
}

/* The complex lit layout: s t r | r g b | nx ny nz | x y z. */
static void put_vertex(float *v, unsigned i, float x, float y)
{
	float *p = &v[i * 12];

	p[0] = p[1] = p[2] = 0.0f;
	p[3] = p[4] = p[5] = 1.0f;
	p[6] = 0.0f;
	p[7] = 0.0f;
	p[8] = 1.0f;
	p[9] = x;
	p[10] = y;
	p[11] = 0.0f;
}

/* `count` lights; light l's diffuse is diffuse[l] (rgb). */
static int build_draw(unsigned count, const float (*diffuse)[3],
		      unsigned register27_count)
{
	struct wc3c_fragment_state frag;
	struct wc3c_lighting_state light;
	float v[6 * 12];
	unsigned l, i;

	stream.count = 0;
	stream.entry_count = 0;
	stream.failed = 0;
	fragment_init(&frag);
	memset(&light, 0, sizeof(light));
	light.enabled = 1;
	light.prev_enabled = 1;
	light.count = count;
	light.color_material_mask = 0x0fu;	/* ambient + diffuse, both faces */
	for (l = 0; l < count; l++) {
		light.lights[l].dir[2] = 1.0f;
		light.lights[l].half[2] = 1.0f;
		for (i = 0; i < 3; i++)
			light.lights[l].diffuse[i] = diffuse[l][i];
	}
	light.ambient[0] = light.ambient[1] = light.ambient[2] = 1.0f;
	light.diffuse[0] = light.diffuse[1] = light.diffuse[2] = 1.0f;
	light.diffuse[3] = 1.0f;

	if (wc3c_append_state_block_hw_primitive_live(&stream, W, H, NULL,
						      NULL, NULL, 0))
		return 1;
	wc3c_emit_fragment_state(&stream, &frag);
	wc3c_emit_lighting_state(&stream, &light, 0u, 0, 1);
	put_vertex(v, 0, -0.5f, -0.5f);
	put_vertex(v, 1,  0.5f, -0.5f);
	put_vertex(v, 2,  0.5f,  0.5f);
	put_vertex(v, 3, -0.5f, -0.5f);
	put_vertex(v, 4,  0.5f,  0.5f);
	put_vertex(v, 5, -0.5f,  0.5f);
	wc3c_emit_triangles_layout_normal(&stream, v, 6, 3, 0,
					  count > 1 ? 0x20u : 0x12u);
	wc3c_emit_flush_trailer(&stream);
	if (register27_count != count) {
		/* The refusal arm: rewrite the count field in place. */
		for (i = 0; i + 1 < stream.count; i++)
			if (command[i] == WC_TC_LOAD_GEOMETRY_LIGHTING_CONTROL) {
				command[i + 1] = (command[i + 1] & ~0x0001f800u) |
						 (register27_count << 11);
				break;
			}
	}
	return stream.failed;
}

static int draw_it(unsigned count, const float (*diffuse)[3],
		   unsigned register27_count)
{
	uint64_t sequence = 0;

	if (clear_color() || build_draw(count, diffuse, register27_count))
		return -1;
	if (submit_draw(&sequence) || finish_draw(sequence))
		return -1;
	return 0;
}

int main(int argc, char **argv)
{
	static const unsigned sums[] = { 2, 8, 9, 16, 31, 32 };
	static float diffuse[32][3];
	const char *path = argc > 1 ? argv[1] : "/dev/dri/card0";
	const char *mode = argc > 2 ? argv[2] : "all";
	struct drm_wildcat_get_info info = { .size = sizeof(info) };
	char what[160];
	unsigned i, k;
	int ret = 0;

	if (strcmp(mode, "sum") && strcmp(mode, "slot") &&
	    strcmp(mode, "refuse") && strcmp(mode, "all")) {
		fprintf(stderr, "usage: %s [/dev/dri/card0] [sum|slot|refuse|all]\n",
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
	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_GET_INFO, &info)) {
		perror("GET_INFO");
		return 1;
	}
	printf("abi %u.%u features %#llx\n", info.abi_major, info.abi_minor,
	       (unsigned long long)info.features);
	if (!(info.features & DRM_WILDCAT_FEATURE_LIGHTS_32)) {
		printf("== SKIP: the kernel has no DRM_WILDCAT_FEATURE_LIGHTS_32 ==\n");
		close(fd);
		return 0;
	}
	if (do_modeset()) {
		close(fd);
		return 1;
	}
	if (!strcmp(mode, "sum") || !strcmp(mode, "all")) {
		printf("\n-- sum: N lights of 1/32 each --\n");
		for (i = 0; !ret && i < sizeof(sums) / sizeof(sums[0]); i++) {
			const unsigned n = sums[i];
			const unsigned e = (n * 255u + 16u) / 32u;

			for (k = 0; k < n; k++)
				diffuse[k][0] = diffuse[k][1] = diffuse[k][2] =
					1.0f / 32.0f;
			if (draw_it(n, (const float (*)[3])diffuse, n)) {
				fprintf(stderr, "engine op failed (%s): sync and REBOOT\n",
					strerror(errno));
				ret = 2;
				break;
			}
			snprintf(what, sizeof(what),
				 "%u lights x 1/32: %u/%u/%u", n, e, e, e);
			rect_all(W / 2, H / 2, e, e, e, what);
		}
	}
	if (!ret && (!strcmp(mode, "slot") || !strcmp(mode, "all"))) {
		printf("\n-- slot: 32 lights, only light k lit --\n");
		for (k = 0; !ret && k < 32; k++) {
			for (i = 0; i < 32; i++)
				diffuse[i][0] = diffuse[i][1] = diffuse[i][2] = 0.0f;
			diffuse[k][0] = 0.5f;
			diffuse[k][1] = 0.25f;
			diffuse[k][2] = 0.75f;
			if (draw_it(32, (const float (*)[3])diffuse, 32)) {
				fprintf(stderr, "engine op failed (%s): sync and REBOOT\n",
					strerror(errno));
				ret = 2;
				break;
			}
			snprintf(what, sizeof(what),
				 "light %u of 32 alone: 128/64/191", k);
			rect_all(W / 2, H / 2, 128, 64, 191, what);
		}
	}
	if (!ret && (!strcmp(mode, "refuse") || !strcmp(mode, "all"))) {
		printf("\n-- refuse: a register-27 count of 33 --\n");
		for (k = 0; k < 32; k++)
			diffuse[k][0] = diffuse[k][1] = diffuse[k][2] = 1.0f / 32.0f;
		errno = 0;
		if (draw_it(32, (const float (*)[3])diffuse, 33) == 0)
			check(0, "count 33: kernel ACCEPTED it");
		else if (errno == EINVAL)
			check(1, "count 33: refused (-EINVAL)");
		else {
			fprintf(stderr, "engine op failed (%s): sync and REBOOT\n",
				strerror(errno));
			ret = 2;
		}
	}
	undo_modeset();
	close(fd);
	if (ret)
		return ret;
	printf(failures ? "== FAIL: %d failure(s) ==\n"
			: "== PASS: %d failure(s) ==\n", failures);
	return failures ? 1 : 0;
}
