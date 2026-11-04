// SPDX-License-Identifier: MIT
/*
 * Direct hardware gate for fog with one ordinary 2D texture.
 *
 * The first pass closes the vendor selector for exactly the pre-lit state this driver
 * produces: untextured fog uses vertex output 0xbd, while one 2D texture uses
 * 0xbf.  This test bypasses Mesa and GL, uploads one solid RGBA8 texture, draws
 * a full-screen quad at eye distance 30 through a 10..50 linear fog range, and
 * reads the result through the ordered engine readback ioctl.  Black fog makes
 * the expected factor exactly one half:
 *
 *   untextured white       -> 128/128/128
 *   texture 224/128/64     -> 112/64/32
 *
 * It also mutates the valid textured stream back to 0xbd and requires the
 * kernel validator to reject it.  Multitexture and 3D/cube refusals live in the
 * portable emitter oracle; neither is sent to hardware.
 *
 * Run only with display_target=1 double_buffer=0 pbuffer_clear=0.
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
#define TOL 12

static int fd;
static uint32_t fb_id;
static uint32_t fb_handle;
static uint32_t tex_address;
static uint32_t tex_blocks;
/* Two-unit rungs: unit 1's texture, solid white or solid 50% grey. */
static uint32_t tex1_address;
static uint32_t tex1_blocks;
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

static int texture_ioctl(struct drm_wildcat_texture *tex)
{
	int ret;

	do {
		ret = ioctl(fd, DRM_IOCTL_WILDCAT_TEXTURE, tex);
	} while (ret == -1 && (errno == EINTR || errno == EAGAIN));
	return ret;
}

static int texture_create(void)
{
	static const uint8_t texels[2 * 2 * 4] = {
		224, 128, 64, 255,  224, 128, 64, 255,
		224, 128, 64, 255,  224, 128, 64, 255,
	};
	struct drm_wildcat_texture tex = {
		.size = sizeof(tex),
		.op = DRM_WILDCAT_TEX_ALLOC,
		.format = DRM_WILDCAT_TEX_FORMAT_RGBA8,
		.width = 2,
		.height = 2,
		.target = DRM_WILDCAT_TEX_TARGET_2D,
		.depth = 1,
	};

	if (texture_ioctl(&tex))
		return -1;
	tex_address = tex.address;
	tex_blocks = tex.blocks;
	tex.op = DRM_WILDCAT_TEX_UPLOAD;
	tex.data = (uintptr_t)texels;
	tex.data_size = sizeof(texels);
	if (texture_ioctl(&tex))
		return -1;
	return 0;
}

/*
 * The two-unit experiment: unit 1's texture -- solid, so the two-unit
 * MODULATE x MODULATE reduces to the one-unit arithmetic: white leaves the
 * fogged one-unit reference 112/64/32 untouched, 50% grey halves it to
 * 56/32/16, which is what proves unit 1 sampled at all.
 */
static int texture1_create(uint8_t value)
{
	uint8_t texels[2 * 2 * 4];
	struct drm_wildcat_texture tex = {
		.size = sizeof(tex),
		.op = DRM_WILDCAT_TEX_ALLOC,
		.format = DRM_WILDCAT_TEX_FORMAT_RGBA8,
		.width = 2,
		.height = 2,
		.target = DRM_WILDCAT_TEX_TARGET_2D,
		.depth = 1,
	};
	unsigned i;

	for (i = 0; i < 4; i++) {
		texels[i * 4 + 0] = value;
		texels[i * 4 + 1] = value;
		texels[i * 4 + 2] = value;
		texels[i * 4 + 3] = 255;
	}
	if (texture_ioctl(&tex))
		return -1;
	tex1_address = tex.address;
	tex1_blocks = tex.blocks;
	tex.op = DRM_WILDCAT_TEX_UPLOAD;
	tex.data = (uintptr_t)texels;
	tex.data_size = sizeof(texels);
	if (texture_ioctl(&tex))
		return -1;
	return 0;
}

static void texture1_destroy(void)
{
	struct drm_wildcat_texture tex = {
		.size = sizeof(tex),
		.op = DRM_WILDCAT_TEX_FREE,
		.format = DRM_WILDCAT_TEX_FORMAT_RGBA8,
		.width = 2,
		.height = 2,
		.address = tex1_address,
		.target = DRM_WILDCAT_TEX_TARGET_2D,
		.depth = 1,
	};

	if (tex1_blocks && texture_ioctl(&tex))
		perror("TEXTURE1 FREE");
	tex1_blocks = 0;
}

static void texture_destroy(void)
{
	struct drm_wildcat_texture tex = {
		.size = sizeof(tex),
		.op = DRM_WILDCAT_TEX_FREE,
		.format = DRM_WILDCAT_TEX_FORMAT_RGBA8,
		.width = 2,
		.height = 2,
		.address = tex_address,
		.target = DRM_WILDCAT_TEX_TARGET_2D,
		.depth = 1,
	};

	if (tex_blocks && texture_ioctl(&tex))
		perror("TEXTURE FREE");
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

static int read_probe(uint32_t out[PROBE * PROBE])
{
	struct drm_wildcat_readback rb = {
		.size = sizeof(rb),
		.x = W / 2,
		.y = H / 2,
		.width = PROBE,
		.height = PROBE,
		.data = (uintptr_t)out,
		.data_size = (uint64_t)PROBE * PROBE * sizeof(*out),
	};

	return drmIoctl(fd, DRM_IOCTL_WILDCAT_READBACK, &rb);
}

static void fragment_init(struct wc3c_fragment_state *frag, int textured)
{
	memset(frag, 0, sizeof(*frag));
	frag->depth_func = 7;
	frag->alpha_func = 7;
	frag->blend_func = WC3C_BLEND_ADD;
	frag->src_rgb = frag->src_alpha = WC3C_BLEND_ONE;
	frag->dst_rgb = frag->dst_alpha = WC3C_BLEND_ZERO;
	frag->texture = textured ? 0x00060000u : 0;
	frag->texture_units = textured ? 1u : 0;
	frag->fog = 1;
	frag->fog_ramp_reload = 1;
	frag->fog_mode = WC3C_FOG_LINEAR;
	frag->fog_color = 0;
	wc3c_fog_scale_bias(frag->fog_mode, 10.0f, 50.0f, 1.0f,
			     &frag->fog_scale, &frag->fog_bias);
}

static int build_draw(int textured)
{
	static const float modelview[16] = {
		1, 0, 0, 0,
		0, 1, 0, 0,
		0, 0, 1, -30,
		0, 0, 0, 1,
	};
	static const float plain[6 * WC3C_FLOATS_PER_VERTEX] = {
		1, 1, 1, -1, -1, 0,  1, 1, 1,  1, -1, 0,
		1, 1, 1,  1,  1, 0,  1, 1, 1, -1, -1, 0,
		1, 1, 1,  1,  1, 0,  1, 1, 1, -1,  1, 0,
	};
	static const float textured_vertices[6 * 8] = {
		0, 0, 1, 1, 1, -1, -1, 0,  1, 0, 1, 1, 1,  1, -1, 0,
		1, 1, 1, 1, 1,  1,  1, 0,  0, 0, 1, 1, 1, -1, -1, 0,
		1, 1, 1, 1, 1,  1,  1, 0,  0, 1, 1, 1, 1, -1,  1, 0,
	};
	struct wc3c_fragment_state frag;
	struct wc3c_texture_state tex;

	stream.count = 0;
	stream.entry_count = 0;
	stream.failed = 0;
	fragment_init(&frag, textured);
	if (wc3c_append_state_block_hw_primitive_live_mv(
		    &stream, W, H, NULL, modelview, NULL, NULL, 0))
		return 1;
	if (textured) {
		memset(&tex, 0, sizeof(tex));
		tex.width = 2;
		tex.height = 2;
		tex.address = tex_address;
		tex.enabled = 1;
		tex.target = WC3C_TEX_TARGET_2D;
		tex.min_filter = WC3C_TEXFILTER_NEAREST;
		tex.mag_filter = WC3C_TEXFILTER_NEAREST;
		tex.wrap_s = WC3C_TEXWRAP_CLAMP;
		tex.wrap_t = WC3C_TEXWRAP_CLAMP;
		tex.env_mode = WC3C_TEXENV_MODULATE;
		tex.base_format = WC3C_TEX_BASE_RGBA;
		wc3c_emit_texture_state(&stream, &tex, &frag);
	}
	wc3c_emit_fragment_state(&stream, &frag);
	/* Reloading a fog frame repeats its unchanged vertex mode. The
	 * validator must retain the already-proved fog state for that packet. */
	wc3c_emit_fragment_state(&stream, &frag);
	if (textured)
		wc3c_emit_triangles_layout(&stream, textured_vertices, 6, 2, 0,
					   WC3C_EXEC_FUNCTION);
	else
		wc3c_emit_triangles(&stream, plain, 6);
	wc3c_emit_flush_trailer(&stream);
	return stream.failed;
}

/*
 * ABI 1.53: the two-unit fogged stream, measured against the one-unit fogged
 * reference.  MEASURED  under an experiment param: the vendor's
 * target rewrite to 0x70000 (__TC3ValidateFunctions, for two units + fog +
 * depth test + a single-level equal-filter texture -- exactly this state)
 * drew IDENTICALLY to the unrewritten 0x60000|0x20 with the proven 2+2 layout,
 * and the one thing either needed was register 50 = 0x88.  So the shipped
 * stream keeps its target and stride; this sends it.
 */
static int build_twounit_draw(void)
{
	static const float modelview[16] = {
		1, 0, 0, 0,
		0, 1, 0, 0,
		0, 0, 1, -30,
		0, 0, 0, 1,
	};
	static const float v[6 * WC3C_ST2_FLOATS_PER_VERTEX] = {
		0, 0, 0, 0, 1, 1, 1, -1, -1, 0,  1, 0, 1, 0, 1, 1, 1,  1, -1, 0,
		1, 1, 1, 1, 1, 1, 1,  1,  1, 0,  0, 0, 0, 0, 1, 1, 1, -1, -1, 0,
		1, 1, 1, 1, 1, 1, 1,  1,  1, 0,  0, 1, 0, 1, 1, 1, 1, -1,  1, 0,
	};
	struct wc3c_fragment_state frag;
	struct wc3c_texture_state tex0, tex1;

	stream.count = 0;
	stream.entry_count = 0;
	stream.failed = 0;
	fragment_init(&frag, 1);
	frag.texture_units = 2u;
	/* Register 50 = 0x88: what the COMPLEX routines need to fog (A7
	 * section 1.1 -- routine 0x10 ignores it, which is how one 2D unit
	 * fogs without it, and why the first two-unit run fogged at a
	 * constant: 224/128/64, the texel untouched).  ABI 1.53 requires it. */
	frag.light_function_emit = 1;
	if (wc3c_append_state_block_hw_primitive_live_mv(
		    &stream, W, H, NULL, modelview, NULL, NULL, 0))
		return 1;
	memset(&tex0, 0, sizeof(tex0));
	tex0.width = 2;
	tex0.height = 2;
	tex0.address = tex_address;
	tex0.enabled = 1;
	tex0.target = WC3C_TEX_TARGET_2D;
	tex0.min_filter = WC3C_TEXFILTER_NEAREST;
	tex0.mag_filter = WC3C_TEXFILTER_NEAREST;
	tex0.wrap_s = WC3C_TEXWRAP_CLAMP;
	tex0.wrap_t = WC3C_TEXWRAP_CLAMP;
	tex0.env_mode = WC3C_TEXENV_MODULATE;
	tex0.base_format = WC3C_TEX_BASE_RGBA;
	tex1 = tex0;
	tex1.address = tex1_address;
	wc3c_emit_texture_state_units(&stream, &tex0, &tex1, &frag, NULL);
	wc3c_emit_fragment_state(&stream, &frag);
	wc3c_emit_triangles_st2(&stream, v, 6);
	wc3c_emit_flush_trailer(&stream);
	return stream.failed;
}

static int draw_and_read(int textured, uint32_t out[PROBE * PROBE])
{
	uint64_t sequence = 0;

	if (clear_color() || build_draw(textured) || submit_draw(&sequence) ||
	    finish_draw(sequence) || read_probe(out))
		return -1;
	return 0;
}

static int draw_twounit_and_read(uint32_t out[PROBE * PROBE])
{
	uint64_t sequence = 0;

	if (clear_color() || build_twounit_draw() ||
	    submit_draw(&sequence) || finish_draw(sequence) || read_probe(out))
		return -1;
	return 0;
}

static int color_close(uint32_t got, unsigned r, unsigned g, unsigned b)
{
	return abs((int)((got >> 16) & 0xff) - (int)r) <= TOL &&
	       abs((int)((got >> 8) & 0xff) - (int)g) <= TOL &&
	       abs((int)(got & 0xff) - (int)b) <= TOL;
}

/*
 * ABI 1.53: fog with TWO units against the one-unit fogged reference -- unit
 * 1 white leaves it, unit 1 grey halves it.  A kernel refusal reads as such,
 * not as an engine failure.
 */
static int run_twounit(void)
{
	static const struct {
		uint8_t unit1;
		unsigned r, g, b;
		const char *what;
	} rung[2] = {
		{ 255, 112, 64, 32, "two units + fog (register 50 = 0x88), unit 1 white = one-unit reference" },
		{ 128,  56, 32, 16, "two units + fog, unit 1 grey halves it" },
	};
	uint32_t pixels[PROBE * PROBE];
	unsigned i, k;

	for (k = 0; k < 2; k++) {
		int uniform = 1;

		if (texture1_create(rung[k].unit1)) {
			perror("TEXTURE1");
			return 2;
		}
		errno = 0;
		if (draw_twounit_and_read(pixels)) {
			if (errno == EINVAL) {
				printf("  [REFUSED] %s (kernel -EINVAL)\n", rung[k].what);
				failures++;
				texture1_destroy();
				continue;
			}
			fprintf(stderr,
				"CLEAR/DRAW/FINISH/READBACK failed (%s): sync and REBOOT before another engine operation\n",
				strerror(errno));
			texture1_destroy();
			return 2;
		}
		for (i = 0; i < PROBE * PROBE; i++)
			if (!color_close(pixels[i], rung[k].r, rung[k].g, rung[k].b))
				uniform = 0;
		check(uniform, rung[k].what);
		if (!uniform)
			printf("    first pixel %08x\n", pixels[0]);
		texture1_destroy();
	}
	return 0;
}

static int run_hardware(void)
{
	uint32_t pixels[PROBE * PROBE];
	unsigned i;
	int uniform;

	if (draw_and_read(0, pixels))
		goto engine_failed;
	uniform = 1;
	for (i = 0; i < PROBE * PROBE; i++)
		if (!color_close(pixels[i], 128, 128, 128))
			uniform = 0;
	check(uniform, "untextured 0xbd control is half-fogged white");

	if (draw_and_read(1, pixels))
		goto engine_failed;
	uniform = 1;
	for (i = 0; i < PROBE * PROBE; i++)
		if (!color_close(pixels[i], 112, 64, 32))
			uniform = 0;
	check(uniform,
	      "single-2D-texture 0xbf path is half-fogged 224/128/64");
	return 0;

engine_failed:
	fprintf(stderr,
		"CLEAR/DRAW/FINISH/READBACK failed (%s): sync and REBOOT before another engine operation\n",
		strerror(errno));
	return errno == EINVAL || errno == EOPNOTSUPP ? 3 : 2;
}

static int run_negative(void)
{
	struct drm_wildcat_submit submit;
	uint32_t saved = 0;
	unsigned i, output_entry = stream.entry_count;
	int ret, saved_errno;

	if (build_draw(1))
		return 1;
	for (i = 0; i < stream.entry_count; i++) {
		uint32_t off = entries[i].offset_words;

		if (command[off] == 0x1c016801u)
			output_entry = i;
	}
	if (output_entry == stream.entry_count) {
		check(0, "textured fog emitted a vertex-output entry");
		return 1;
	}
	i = entries[output_entry].offset_words + 1;
	saved = command[i];
	check(saved == 0xbfu, "valid textured fog names output 0xbf");
	command[i] = 0xbdu;
	memset(&submit, 0, sizeof(submit));
	submit.size = sizeof(submit);
	submit.op = DRM_WILDCAT_SUBMIT_DRAW;
	submit.commands = (uintptr_t)pack_command_le();
	submit.command_words = stream.count;
	submit.num_entries = stream.entry_count;
	submit.entries = (uintptr_t)entries;
	ret = drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &submit);
	saved_errno = errno;
	command[i] = saved;
	check(ret && saved_errno == EINVAL,
	      "kernel rejects untextured output 0xbd in a textured-fog frame");
	return 0;
}

int main(int argc, char **argv)
{
	const char *path = argc > 1 ? argv[1] : "/dev/dri/card0";
	const char *mode = argc > 2 ? argv[2] : "all";
	struct drm_wildcat_get_info info = { .size = sizeof(info) };
	int ret = 0;

	if (strcmp(mode, "all") && strcmp(mode, "negative-only") &&
	    strcmp(mode, "hardware-only") && strcmp(mode, "twounit")) {
		fprintf(stderr,
			"usage: %s [/dev/dri/card0] [all|negative-only|hardware-only|twounit]\n",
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
	check(info.abi_major == 1 && info.abi_minor >= 37,
	      "ABI 1.37 textured-fog validation is advertised");
	check((info.features & DRM_WILDCAT_FEATURE_FOG) != 0,
	      "DRM_WILDCAT_FEATURE_FOG is set");
	check((info.features & DRM_WILDCAT_FEATURE_TEXTURED_FOG) != 0,
	      "DRM_WILDCAT_FEATURE_TEXTURED_FOG is set");
	check((info.features & DRM_WILDCAT_FEATURE_READBACK) != 0,
	      "ordered colour readback is available");
	if (failures) {
		ret = 1;
		goto out;
	}
	if (texture_create()) {
		perror("texture create/upload");
		ret = 1;
		goto out;
	}

	if (!strcmp(mode, "twounit")) {
		printf("\n== two-unit fog (ABI 1.53) ==\n");
		ret = run_twounit();
		goto out;
	}
	if (strcmp(mode, "hardware-only")) {
		printf("\n== validator-only negative gate ==\n");
		ret = run_negative();
	}
	if (!ret && strcmp(mode, "negative-only")) {
		printf("\n== hardware gate ==\n");
		ret = run_hardware();
	}
	if (!ret && strcmp(mode, "negative-only")) {
		printf("\n== two-unit fog (ABI 1.53) ==\n");
		ret = run_twounit();
	}

out:
	printf("\n== %s: %d failure(s) ==\n",
	       failures || ret ? "FAIL" : "PASS", failures);
	texture_destroy();
	undo_modeset();
	close(fd);
	return ret ? ret : failures ? 1 : 0;
}
