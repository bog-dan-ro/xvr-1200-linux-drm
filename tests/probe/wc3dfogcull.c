// SPDX-License-Identifier: MIT
/*
 * wc3dfogcull -- fog on a culling routine needs register 50.
 *
 * Register 50, the light function, is sticky engine state that nothing but
 * the client loads (0x88 = fog only).  Routine 0x10 ignores it.  The culling
 * routines do not: a fogged, culled draw on 0x1a, 0x1b or 0x22 -- textured or
 * not, with or without texcoord words -- whose stream never loaded it HUNG the
 * engine before the first triangle was rasterised (once on 2026-11-15, six
 * times on 2026-11-20), and the same streams with {0x1c019001, 0x88} draw
 * fogged and culled.  Mesa
 * always sends the register; the kernel now refuses fog without it on any
 * routine but 0x10 (wildcat_main.c, the ABI 1.41 register-50 rule).
 *
 *   check   C0  fog, no register 50, culling on, routine 0x10   both, grey
 *           G   fog, no register 50, culling on, routine 0x1b   REFUSED
 *           R1  fog + register 50, culling on, routine 0x1b      left, grey
 *           R2  the same with a 2D texture                       left, grey
 *   dump    print G's stream (host order), no device
 *
 * "grey" is the fogged colour: white vertices at eye distance 30 through a
 * 10..50 linear ramp to black fog, 128/128/128 (wc3dfog's arithmetic); the
 * left triangle is counter-clockwise and survives back-face culling, the
 * right one is clockwise and does not.  On a kernel without the rule, G
 * hangs the engine: sync and reboot before any other engine operation.
 *
 * Needs DRM master: stop X first.  Build on the blade:
 *   gcc -O2 -Wall -Wextra -I/usr/include/libdrm -o wc3dfogcull wc3dfogcull.c -ldrm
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

#include <xf86drm.h>
#include <xf86drmMode.h>

#include "../../wildcat_drm.h"
#include "../../wildcat_3d_client.h"

#define COMMAND_WORDS	8192
#define TOL		12

static int fd = -1;
static unsigned W, H;
static uint32_t *frame;
static uint32_t command[COMMAND_WORDS];
static uint32_t command_le[COMMAND_WORDS];
static struct wc3c_entry entries[WC3C_MAX_ENTRIES];
static struct wc3c_stream stream = {
	.words = command,
	.capacity = COMMAND_WORDS,
	.entries = entries,
	.entry_capacity = WC3C_MAX_ENTRIES,
};
static int failures;
static int textured;
static uint32_t tex_address, tex_blocks;

/* Left counter-clockwise, right clockwise (wc3dcull's pair).
 * [s,t,] r,g,b, x,y,z */
static const float rgb_pair[6 * 6] = {
	1, 1, 1,  -0.70f, -0.50f, 0,
	1, 1, 1,  -0.10f, -0.50f, 0,
	1, 1, 1,  -0.40f,  0.50f, 0,
	1, 1, 1,   0.10f, -0.50f, 0,
	1, 1, 1,   0.40f,  0.50f, 0,
	1, 1, 1,   0.70f, -0.50f, 0,
};
static const float st_rgb_pair[6 * 8] = {
	0.5f, 0.5f, 1, 1, 1,  -0.70f, -0.50f, 0,
	0.5f, 0.5f, 1, 1, 1,  -0.10f, -0.50f, 0,
	0.5f, 0.5f, 1, 1, 1,  -0.40f,  0.50f, 0,
	0.5f, 0.5f, 1, 1, 1,   0.10f, -0.50f, 0,
	0.5f, 0.5f, 1, 1, 1,   0.40f,  0.50f, 0,
	0.5f, 0.5f, 1, 1, 1,   0.70f, -0.50f, 0,
};

static int texture_ioctl(struct drm_wildcat_texture *tex)
{
	int ret;

	do {
		ret = drmIoctl(fd, DRM_IOCTL_WILDCAT_TEXTURE, tex);
	} while (ret && (errno == EINTR || errno == EAGAIN));
	return ret;
}

/* A white 2x2 RGBA8 map: MODULATE keeps the white vertex colour. */
static int texture_create(void)
{
	static const uint8_t texels[2 * 2 * 4] = {
		255, 255, 255, 255,  255, 255, 255, 255,
		255, 255, 255, 255,  255, 255, 255, 255,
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
	return texture_ioctl(&tex);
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
	tex_blocks = 0;
}

/* wc3dfog's fog (linear 10..50, eye distance 30, black) with back-face
 * culling; `r50` sends register 50 = 0x88 the way Mesa does. */
static int build(int cull_on, uint32_t exec, int r50)
{
	static const float modelview[16] = {
		1, 0, 0, 0,
		0, 1, 0, 0,
		0, 0, 1, -30,
		0, 0, 0, 1,
	};
	struct wc3c_fragment_state frag;
	struct wc3c_cull_state cull;
	struct wc3c_primitive_raster_state raster;
	uint32_t floats, iva;

	stream.count = 0;
	stream.entry_count = 0;
	stream.failed = 0;
	memset(&cull, 0, sizeof(cull));
	cull.enabled = cull_on;
	cull.front_ccw = 1;
	cull.polygon_front = WC3C_POLYGON_FILL;
	cull.polygon_back = WC3C_POLYGON_FILL;
	memset(&raster, 0, sizeof(raster));
	raster.primitive = WC3C_PRIMITIVE_TRIANGLES;
	raster.line_width = 1.0f;
	raster.point_size = 1.0f;
	raster.line_stipple_factor = 1;
	raster.line_stipple_pattern = 0xffff;
	memset(&frag, 0, sizeof(frag));
	frag.depth_func = 7;
	frag.alpha_func = 7;
	frag.blend_func = WC3C_BLEND_ADD;
	frag.src_rgb = frag.src_alpha = WC3C_BLEND_ONE;
	frag.dst_rgb = frag.dst_alpha = WC3C_BLEND_ZERO;
	frag.polygon_front = WC3C_POLYGON_FILL;
	frag.polygon_back = WC3C_POLYGON_FILL;
	frag.fog = 1;
	frag.fog_ramp_reload = 1;
	frag.fog_mode = WC3C_FOG_LINEAR;
	frag.fog_color = 0;
	frag.light_function_emit = r50;
	wc3c_fog_scale_bias(frag.fog_mode, 10.0f, 50.0f, 1.0f,
			     &frag.fog_scale, &frag.fog_bias);
	if (textured) {
		frag.texture = 0x00060000u;
		frag.texture_units = 1u;
	}
	if (wc3c_append_state_block_hw_primitive_live_mv(
		    &stream, W, H, NULL, modelview, &cull, &raster, 0))
		return 1;
	if (textured) {
		struct wc3c_texture_state tex;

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
	if (!wc3c_vertex_layout(textured ? 2 : 0, 0, &floats, &iva))
		return 1;
	wc3c_emit_triangles_iva(&stream, textured ? st_rgb_pair : rgb_pair, 6,
				floats, iva, exec);
	wc3c_emit_flush_trailer(&stream);
	return stream.failed;
}

static int wait_sequence(uint64_t sequence, uint32_t flags)
{
	struct drm_wildcat_wait wait = {
		.size = sizeof(wait),
		.flags = flags,
		.sequence = sequence,
		.timeout_ns = 2000000000ULL,
	};

	return drmIoctl(fd, DRM_IOCTL_WILDCAT_WAIT, &wait);
}

static int clear_black(void)
{
	struct drm_wildcat_clear clear = {
		.size = sizeof(clear),
		.buffers = DRM_WILDCAT_CLEAR_COLOR,
	};

	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_CLEAR, &clear))
		return -1;
	return wait_sequence(clear.out_sequence, 0);
}

/* 0 drawn; 1 refused by the validator; -1 the engine failed. */
static int draw(int cull_on, uint32_t exec, int r50, unsigned *left,
		unsigned *right, uint32_t *centre)
{
	struct drm_wildcat_submit submit = {
		.size = sizeof(submit),
		.op = DRM_WILDCAT_SUBMIT_DRAW,
	};
	struct drm_wildcat_submit finish = {
		.size = sizeof(finish),
		.op = DRM_WILDCAT_SUBMIT_FINISH,
	};
	struct drm_wildcat_readback rb = {
		.size = sizeof(rb),
		.width = W,
		.height = H,
		.stride = W * 4,
		.data = (uintptr_t)frame,
		.data_size = (uint64_t)W * H * 4,
	};
	unsigned i, x, y;

	if (build(cull_on, exec, r50)) {
		printf("    stream build failed\n");
		return 1;
	}
	for (i = 0; i < stream.count; i++)
		command_le[i] = htole32(command[i]);
	submit.commands = (uintptr_t)command_le;
	submit.command_words = stream.count;
	submit.num_entries = stream.entry_count;
	submit.entries = (uintptr_t)entries;
	sync();
	if (clear_black())
		return -1;
	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &submit))
		return errno == EINVAL ? 1 : -1;
	if (wait_sequence(submit.out_sequence, 0) ||
	    drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &finish) ||
	    wait_sequence(finish.out_sequence, DRM_WILDCAT_WAIT_RENDER) ||
	    drmIoctl(fd, DRM_IOCTL_WILDCAT_READBACK, &rb))
		return -1;
	*left = *right = 0;
	for (y = 0; y < H; y++)
		for (x = 0; x < W; x++) {
			uint32_t px = frame[(size_t)y * W + x];

			if (((px >> 16) & 0xff) > 0x30 || ((px >> 8) & 0xff) > 0x30 ||
			    (px & 0xff) > 0x30) {
				if (x < W / 2)
					(*left)++;
				else
					(*right)++;
			}
		}
	/* The left triangle's centroid, NDC (-0.4, -0.1667). */
	x = (unsigned)((1.0f - 0.4f) * 0.5f * (float)W);
	y = (unsigned)((1.0f - 0.1667f) * 0.5f * (float)H);
	*centre = frame[(size_t)y * W + x];
	return 0;
}

static int near(unsigned v, unsigned want)
{
	return v + TOL >= want && v <= want + TOL;
}

static int grey(uint32_t px)
{
	return near((px >> 16) & 0xff, 128) && near((px >> 8) & 0xff, 128) &&
	       near(px & 0xff, 128);
}

/* expect: 2 both triangles, 1 left only, -2 refused.  -1 = engine failed. */
static int arm(const char *name, uint32_t exec, int r50, int expect)
{
	unsigned left = 0, right = 0;
	uint32_t centre = 0;
	int ret, ok;

	printf("\n  %s\n", name);
	ret = draw(1, exec, r50, &left, &right, &centre);
	if (ret < 0) {
		printf("    ENGINE FAILED (%s): sync and reboot before any other engine operation\n",
		       strerror(errno));
		return -1;
	}
	if (ret == 1) {
		ok = expect == -2;
		printf("    refused by the validator  %s\n", ok ? "PASS" : "FAIL");
	} else {
		ok = expect == 2 ? left > 1000 && right > 1000 && grey(centre) :
		     expect == 1 ? left > 1000 && right == 0 && grey(centre) : 0;
		printf("    left %7u  right %7u  centre %06x  %s\n", left, right,
		       centre & 0xffffff, ok ? "PASS" : "FAIL");
	}
	if (!ok)
		failures++;
	return 0;
}

int main(int argc, char **argv)
{
	const char *mode = argc > 1 ? argv[1] : "check";
	const char *node = argc > 2 ? argv[2] : "/dev/dri/card0";
	drmModeRes *res;
	unsigned i;
	int ret = 0;

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (!strcmp(mode, "dump")) {
		W = 1920;
		H = 1080;
		if (build(1, WC3C_EXEC_FUNCTION_CULL_TEX, 0))
			return 1;
		printf("G's stream: %u words, %u entries\n", stream.count,
		       stream.entry_count);
		for (i = 0; i < stream.count; i++)
			printf(" %08x%s", command[i], (i % 8) == 7 ? "\n" : "");
		printf("\n");
		return 0;
	}
	if (strcmp(mode, "check")) {
		fprintf(stderr, "usage: %s [check|dump] [/dev/dri/card0]\n", argv[0]);
		return 1;
	}
	fd = open(node, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		perror(node);
		return 1;
	}
	if (drmSetMaster(fd) && errno != EINVAL && errno != EACCES)
		perror("drmSetMaster");
	res = drmModeGetResources(fd);
	for (i = 0; res && i < (unsigned)res->count_crtcs && !W; i++) {
		drmModeCrtc *crtc = drmModeGetCrtc(fd, res->crtcs[i]);

		if (crtc && crtc->mode_valid) {
			W = crtc->mode.hdisplay;
			H = crtc->mode.vdisplay;
		}
		if (crtc)
			drmModeFreeCrtc(crtc);
	}
	if (res)
		drmModeFreeResources(res);
	if (!W) {
		fprintf(stderr, "no active CRTC mode\n");
		return 1;
	}
	frame = malloc((size_t)W * H * 4);
	if (!frame || texture_create()) {
		perror("frame/texture");
		return 1;
	}
	printf("wc3dfogcull: scanout %ux%u\n", W, H);
	if (arm("C0  fog, no register 50, routine 0x10: both, grey",
		WC3C_EXEC_FUNCTION, 0, 2) ||
	    arm("G   fog, no register 50, routine 0x1b: refused",
		WC3C_EXEC_FUNCTION_CULL_TEX, 0, -2) ||
	    arm("R1  fog + register 50, routine 0x1b: left only, grey",
		WC3C_EXEC_FUNCTION_CULL_TEX, 1, 1)) {
		ret = 3;
	} else {
		textured = 1;
		if (arm("R2  2D texture, fog + register 50, routine 0x1b: left only, grey",
			WC3C_EXEC_FUNCTION_CULL_TEX, 1, 1))
			ret = 3;
	}
	if (ret != 3)
		texture_destroy();
	free(frame);
	close(fd);
	if (!ret)
		ret = failures ? 1 : 0;
	printf("\n%s\n", ret == 3 ? "== ENGINE FAILED ==" :
	       ret ? "== FAIL ==" : "== PASS ==");
	return ret;
}
