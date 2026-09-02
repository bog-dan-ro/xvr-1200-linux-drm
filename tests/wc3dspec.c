// SPDX-License-Identifier: MIT
/*
 * A20 section 2: does the engine keep the SPECULAR separate?
 *
 * GL_SEPARATE_SPECULAR_COLOR wants the specular added AFTER the texture, so a
 * white highlight on a dark texel stays bright.  The Cougar lighting stage's
 * D0 word is 0x600 normally and 0x80000600 for separate specular under
 * texturing -- reverse-engineered long ago (CMD_STATE_LIGHTSTAGE in
 * wildcat_drm.h), never sent, and the whole of ranked item 9/3 hangs on
 * whether it does what its name says.
 *
 * Mesa cannot ask the question: the separate-specular fragment program is a
 * shape the texenv recognizer does not know, so the draw diverts before it
 * reaches the engine.  This probe asks the engine directly, the way wc3dngon
 * asked about the n-gon headers -- one lit, textured, shiny quad drawn twice:
 *
 *   rung A  D0 = 0x00000600   the folded form this driver ships today
 *   rung B  D0 = 0x80000600   separate specular -- MEASURED: identical
 *
 * Texel 0.25 grey, material specular white, shininess 4, light and viewer
 * along +z so N.H = 1.  Folded: (0.1 + 1 + 1) saturates to 1, times the texel
 * = 64/64/64.  Separate would be texel x 1 = 64 plus the specular 1.0 =
 * 255/255/255.  The two are far apart, so the answer is unambiguous -- and it
 * came back FOLDED for both, which is why rung B now asserts 64/64/64.
 *
 * Needs the kernel's sepspec_experiment=1 for rung B.
 *
 * Run only with display_target=1 double_buffer=N pbuffer_clear=0 (the
 * production insmod).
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

static uint32_t tex_address;
static uint32_t tex_blocks;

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

static int rect_any(uint32_t x, uint32_t y, unsigned r, unsigned g, unsigned b,
		    const char *what)
{
	uint32_t px[PROBE * PROBE];
	unsigned i;
	int ok = 0;

	if (read_rect(x, y, px)) {
		check(0, what);
		return -1;
	}
	for (i = 0; i < PROBE * PROBE; i++)
		if (color_close(px[i], r, g, b))
			ok = 1;
	check(ok, what);
	if (!ok)
		printf("    at (%u,%u): first pixel %08x\n", x, y, px[0]);
	return 0;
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
	/* 0.25 grey: dark enough that a folded specular cannot reach white. */
	static const uint8_t texels[2 * 2 * 4] = {
		64, 64, 64, 255,  64, 64, 64, 255,
		64, 64, 64, 255,  64, 64, 64, 255,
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


static void fragment_init(struct wc3c_fragment_state *frag)
{
	memset(frag, 0, sizeof(*frag));
	frag->depth_func = 7;
	frag->alpha_func = 7;
	frag->blend_func = WC3C_BLEND_ADD;
	frag->src_rgb = frag->src_alpha = WC3C_BLEND_ONE;
	frag->dst_rgb = frag->dst_alpha = WC3C_BLEND_ZERO;
	frag->texture = 0x00060000u;
	frag->texture_units = 1u;
}

/* One lit, textured, shiny quad: s t | r g b | nx ny nz | x y z. */
static void put_vertex(float *v, unsigned i, float s, float t,
		       float x, float y)
{
	v[i * 11 + 0] = s;
	v[i * 11 + 1] = t;
	v[i * 11 + 2] = 1.0f;
	v[i * 11 + 3] = 1.0f;
	v[i * 11 + 4] = 1.0f;
	v[i * 11 + 5] = 0.0f;
	v[i * 11 + 6] = 0.0f;
	v[i * 11 + 7] = 1.0f;
	v[i * 11 + 8] = x;
	v[i * 11 + 9] = y;
	v[i * 11 + 10] = 0.0f;
}

/*
 * Rung C (A20 section 2, second reading): __TC3ValidateFunctions@00139acc
 * gives separate specular TWO geometry-side words beyond the Cougar stage
 * word -- vertex mode bit 0x100000 (beside the 0x4000 a textured draw
 * already carries) and clip-output table index |2, which for the lit
 * textured smooth row is __TC3ClipOutputFunctionsTable[7] = 0x94 instead
 * of [5] = 0x91.  Patch both into the built stream in place.
 */
/*
 * Rung D: the COUGAR half.  __C3ValidateSystem@00102964 sets geometry-mode
 * bit 0x40000 (the 0x61000001 record) together with the stage word's bit 31
 * when lighting is on, separate specular is on and a texture is bound --
 * and clears both otherwise.  Rung C measured 32/32/32 with only the
 * Tomcat words: the specular left the primary colour and nobody added it
 * back.  This bit is the raster side's consumer.
 */
static void patch_geometry_words(int cougar)
{
	unsigned i;

	for (i = 0; i + 5 < stream.count; i++) {
		/* Only the TEXTURED geometry modes (0x8022xxxx): the vendor sets
		 * the bit under `ef & 0x300` only, and the live state block's
		 * untextured 0x80201000 is template-checked by the kernel. */
		if (cougar && command[i] == 0x61000001u &&
		    (command[i + 1] & 0x00020000u)) {
			command[i + 1] |= 0x00040000u;
			i += 1;
		} else if (command[i] == 0x1080b005u) {
			unsigned k;

			for (k = 1; k <= 5; k++)
				command[i + k] |= 0x00100000u;
			i += 5;
		} else if (command[i] == 0x1c40f002u) {
			command[i + 1] = 0x94u;
			command[i + 2] = 0x94u;
			i += 2;
		}
	}
}

static int build_draw(int separate_specular)
{
	struct wc3c_fragment_state frag;
	struct wc3c_texture_state tex;
	struct wc3c_lighting_state light;
	float v[6 * 11];
	uint32_t floats, iva;

	stream.count = 0;
	stream.entry_count = 0;
	stream.failed = 0;
	fragment_init(&frag);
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

	memset(&light, 0, sizeof(light));
	light.enabled = 1;
	light.count = 1;
	light.prev_enabled = 1;		/* register 27 is written either way */
	/* No ambient and a HALF diffuse, so the primary colour does not
	 * saturate: folded = sat(0.5 + 1) x 0.25 = 64, specular DROPPED =
	 * 0.5 x 0.25 = 32, separate = 0.5 x 0.25 + 1 = 255.  Three readings
	 * a TOL of 12 keeps apart; the first cut's saturating diffuse could
	 * not tell folded (64) from dropped (70). */
	light.model_ambient[0] = 0.0f;
	light.model_ambient[1] = 0.0f;
	light.model_ambient[2] = 0.0f;
	light.color_material_mask = 0x0fu;	/* ambient+diffuse from the vertex */
	light.separate_specular = separate_specular;
	/* Directional light straight down +z; the half vector is +z too, so
	 * N.H = 1 for a facing quad. */
	light.lights[0].dir[2] = 1.0f;
	light.lights[0].half[2] = 1.0f;
	light.lights[0].diffuse[0] = 0.5f;
	light.lights[0].diffuse[1] = 0.5f;
	light.lights[0].diffuse[2] = 0.5f;
	light.lights[0].specular[0] = 1.0f;
	light.lights[0].specular[1] = 1.0f;
	light.lights[0].specular[2] = 1.0f;
	/* Material: specular white, shininess 4; ambient/diffuse are tracked
	 * from the vertex colour by the mask above. */
	light.specular[0] = 1.0f;
	light.specular[1] = 1.0f;
	light.specular[2] = 1.0f;
	light.shininess = 4.0f;
	light.ambient[0] = light.ambient[1] = light.ambient[2] = 1.0f;
	light.diffuse[0] = light.diffuse[1] = light.diffuse[2] = 1.0f;
	light.diffuse[3] = 1.0f;

	if (wc3c_append_state_block_hw_primitive_live(&stream, W, H, NULL,
						      NULL, NULL, 0))
		return 1;
	wc3c_emit_texture_state(&stream, &tex, &frag);
	wc3c_emit_fragment_state(&stream, &frag);
	wc3c_emit_lighting_state(&stream, &light, 0u, 1, 1);
	if (!wc3c_vertex_layout_normal(2, 0, &floats, &iva))
		return 1;
	put_vertex(v, 0, 0.0f, 0.0f, -1.0f, -1.0f);
	put_vertex(v, 1, 1.0f, 0.0f,  1.0f, -1.0f);
	put_vertex(v, 2, 1.0f, 1.0f,  1.0f,  1.0f);
	put_vertex(v, 3, 0.0f, 0.0f, -1.0f, -1.0f);
	put_vertex(v, 4, 1.0f, 1.0f,  1.0f,  1.0f);
	put_vertex(v, 5, 0.0f, 1.0f, -1.0f,  1.0f);
	wc3c_emit_triangles_layout_normal(&stream, v, 6, 2, 0, 0x13u);
	wc3c_emit_flush_trailer(&stream);
	return stream.failed;
}

static int draw_it(int separate_specular)
{
	uint64_t sequence = 0;

	if (clear_color() || build_draw(separate_specular != 0))
		return -1;
	if (separate_specular >= 2)
		patch_geometry_words(separate_specular == 3);
	if (submit_draw(&sequence) || finish_draw(sequence))
		return -1;
	return 0;
}

int main(int argc, char **argv)
{
	const char *path = argc > 1 ? argv[1] : "/dev/dri/card0";
	const char *mode = argc > 2 ? argv[2] : "folded";
	struct drm_wildcat_get_info info = { .size = sizeof(info) };
	int ret = 0;

	if (strcmp(mode, "folded") && strcmp(mode, "separate") &&
	    strcmp(mode, "geometry") && strcmp(mode, "cougar") &&
	    strcmp(mode, "all")) {
		fprintf(stderr,
			"usage: %s [/dev/dri/card0] [folded|separate|geometry|cougar|all]\n",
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
	if (do_modeset()) {
		close(fd);
		return 1;
	}
	if (texture_create()) {
		perror("TEXTURE");
		undo_modeset();
		close(fd);
		return 1;
	}
	if (!strcmp(mode, "folded") || !strcmp(mode, "all")) {
		printf("\n-- rung A: D0 = 0x600, the folded form --\n");
		if (draw_it(0)) {
			fprintf(stderr, "engine op failed (%s): sync and REBOOT\n",
				strerror(errno));
			ret = 2;
		} else {
			rect_all(W / 2, H / 2, 64, 64, 64,
				 "folded specular: texel x sat(0.5 + 1) = 64/64/64");
		}
	}
	if (!ret && (!strcmp(mode, "separate") || !strcmp(mode, "all")) &&
	    !require_parameter("sepspec_experiment", "1")) {
		printf("\n-- rung B SKIPPED: needs sepspec_experiment=1 --\n");
	} else if (!ret && (!strcmp(mode, "separate") || !strcmp(mode, "all"))) {
		printf("\n-- rung B: D0 = 0x80000600, separate specular --\n");
		if (draw_it(1)) {
			fprintf(stderr, "engine op failed (%s): sync and REBOOT\n",
				strerror(errno));
			ret = 2;
		} else {
			/*
			 * MEASURED 2026-09-01: 64/64/64 -- the SAME as the
			 * folded rung.  The stage word alone does not make
			 * the engine keep the specular separate, so this
			 * asserts what the hardware does, not what the name
			 * promised.  A20 section 2 carries the consequence:
			 * the raster half (CG_SPECCLR 0x2095 plus whatever
			 * stage record consumes it) is missing, and that is
			 * the RE task, not this one word.
			 */
			rect_all(W / 2, H / 2, 64, 64, 64,
				 "separate-specular stage word changes NOTHING: still folded 64/64/64");
		}
	}
	if (!ret && (!strcmp(mode, "geometry") || !strcmp(mode, "all")) &&
	    !require_parameter("sepspec_experiment", "1")) {
		printf("\n-- rung C SKIPPED: needs sepspec_experiment=1 --\n");
	} else if (!ret && (!strcmp(mode, "geometry") || !strcmp(mode, "all"))) {
		printf("\n-- rung C: D0 = 0x80000600 + vertex mode 0x100000 + clip output 0x94 --\n");
		if (draw_it(2)) {
			fprintf(stderr, "engine op failed (%s): sync and REBOOT\n",
				strerror(errno));
			ret = 2;
		} else {
			rect_all(W / 2, H / 2, 255, 255, 255,
				 "separate specular with the vendor's geometry words: highlight on top (32 = dropped, 64 = folded)");
		}
	}
	if (!ret && (!strcmp(mode, "cougar") || !strcmp(mode, "all")) &&
	    !require_parameter("sepspec_experiment", "1")) {
		printf("\n-- rung D SKIPPED: needs sepspec_experiment=1 --\n");
	} else if (!ret && (!strcmp(mode, "cougar") || !strcmp(mode, "all"))) {
		printf("\n-- rung D: rung C + Cougar geometry mode bit 0x40000 --\n");
		if (draw_it(3)) {
			fprintf(stderr, "engine op failed (%s): sync and REBOOT\n",
				strerror(errno));
			ret = 2;
		} else {
			rect_all(W / 2, H / 2, 255, 255, 255,
				 "separate specular, both halves: highlight on top (32 = emitted not added, 64 = folded)");
		}
	}
	texture_destroy();
	undo_modeset();
	close(fd);
	if (ret)
		return ret;
	printf(failures ? "== FAIL: %d failure(s) ==\n"
			: "== PASS: %d failure(s) ==\n", failures);
	return failures ? 1 : 0;
}
