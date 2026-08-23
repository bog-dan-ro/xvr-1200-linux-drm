// SPDX-License-Identifier: MIT
/*
 * Direct ABI 1.34 colour-logic-operation gate for the XVR-1200 display target.
 *
 * This is the HARDWARE rule, tested without Mesa, GL or a window system: a
 * full-surface quad of a known SOURCE colour over a clear of a known
 * DESTINATION colour, one ternary ROP at a time, and the pixels read back
 * through the readback ioctl in canonical XRGB8888.
 *
 * WHY IT EXISTS SEPARATELY FROM A GL TEST.  Piglit's gl-1.0-logicop checks GL's
 * rule, which is the composition of the hardware's rule with Gallium's
 * pipe_logicop enum ordering (which is NOT the X11 GX order) and with st/mesa's
 * colour handling.  If the answer is wrong those tests cannot say which layer
 * moved.  This one pins the bottom layer alone:
 *
 *     CG_DLCTRL bits 19:16 and 23:20 both carry the X11 GX ROP code, and the
 *     result is that operation applied per bit between the fragment colour and
 *     the framebuffer colour.
 *
 * THE SOURCE COLOURS ARE ONLY 0.0 AND 1.0, deliberately.  A ROP is bitwise, so
 * a source that arrived one LSB off would destroy the comparison rather than
 * shift it, and this test would then be measuring the engine's float-to-byte
 * conversion instead of the ROP.  0.0 and 1.0 are exact; the DESTINATION comes
 * from the clear ioctl, which takes an exact 8-bit value.  The three channels
 * are given DIFFERENT source/destination pairs so that all 16 operations
 * produce 16 distinct RGB triples -- see rop_apply() -- and so a channel swap
 * cannot pass.
 *
 * Run only with:
 *   display_target=1 double_buffer=0 pbuffer_clear=0
 *
 * findings/phase8_go_wild/A2_A3_re_gate_2026-08-22.md section 1.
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

#include "../wildcat_drm.h"
#include "../wildcat_3d_client.h"

#define W 1280
#define H 1024
#define PROBE 16			/* readback rectangle, in pixels */
#define COMMAND_WORDS 4096

/*
 * Source is the quad's vertex colour, so each channel is 0.0 or 1.0 exactly.
 * Destination is the clear colour, so each channel is whatever byte we ask for.
 */
#define SRC_R 0xff
#define SRC_G 0x00
#define SRC_B 0xff
#define DST_R 0x5a
#define DST_G 0x5a
#define DST_B 0xa5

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

static int clear_to(uint32_t xrgb)
{
	struct drm_wildcat_clear clear = {
		.size = sizeof(clear),
		.buffers = DRM_WILDCAT_CLEAR_COLOR,
		.color = xrgb,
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

/*
 * The ordered engine read, not a BAR0 load: a drained ring means the command
 * was consumed, not that the rasterizer's writes are visible to a PCI read.
 * (See DRM_WILDCAT_FEATURE_READBACK's comment and
 * findings/.../colour-readback-is-an-engine-op.)
 */
static int read_probe(uint32_t *out)
{
	struct drm_wildcat_readback rb = {
		.size = sizeof(rb),
		.x = W / 2,
		.y = H / 2,
		.width = PROBE,
		.height = PROBE,
		.data = (uintptr_t)out,
		.data_size = (uint64_t)PROBE * PROBE * 4,
	};

	return drmIoctl(fd, DRM_IOCTL_WILDCAT_READBACK, &rb);
}

/* Two triangles covering the whole clip volume, in the source colour. */
static void emit_full_quad(void)
{
	static const float v[6 * WC3C_FLOATS_PER_VERTEX] = {
		SRC_R / 255.0f, SRC_G / 255.0f, SRC_B / 255.0f, -1.0f, -1.0f, 0.0f,
		SRC_R / 255.0f, SRC_G / 255.0f, SRC_B / 255.0f,  1.0f, -1.0f, 0.0f,
		SRC_R / 255.0f, SRC_G / 255.0f, SRC_B / 255.0f,  1.0f,  1.0f, 0.0f,
		SRC_R / 255.0f, SRC_G / 255.0f, SRC_B / 255.0f, -1.0f, -1.0f, 0.0f,
		SRC_R / 255.0f, SRC_G / 255.0f, SRC_B / 255.0f,  1.0f,  1.0f, 0.0f,
		SRC_R / 255.0f, SRC_G / 255.0f, SRC_B / 255.0f, -1.0f,  1.0f, 0.0f,
	};

	wc3c_emit_triangles(&stream, v, 6);
}

static int build_draw(int enabled, uint32_t rop, int prev_enabled)
{
	struct wc3c_fragment_state frag;

	memset(&frag, 0, sizeof(frag));
	frag.depth_func = 7;
	frag.alpha_func = 7;
	frag.blend_func = WC3C_BLEND_ADD;
	frag.src_rgb = frag.src_alpha = WC3C_BLEND_ONE;
	frag.dst_rgb = frag.dst_alpha = WC3C_BLEND_ZERO;
	frag.logicop = enabled;
	frag.logicop_rop = rop;
	frag.prev_logicop = prev_enabled;

	stream.count = 0;
	stream.entry_count = 0;
	stream.failed = 0;
	if (wc3c_emit_state_block(&stream, W, H))
		return 1;
	wc3c_emit_fragment_state(&stream, &frag);
	emit_full_quad();
	wc3c_emit_flush_trailer(&stream);
	return stream.failed;
}

static int draw_with(int enabled, uint32_t rop, int prev_enabled)
{
	uint64_t sequence = 0;

	if (clear_to((DST_R << 16) | (DST_G << 8) | DST_B))
		return -1;
	if (build_draw(enabled, rop, prev_enabled)) {
		fprintf(stderr, "command build failed\n");
		return -1;
	}
	if (submit_draw(&sequence))
		return -1;
	return finish_draw(sequence);
}

/* The 16 ternary operations, per bit, exactly as X11 names them. */
static uint8_t rop_apply(uint32_t code, uint8_t s, uint8_t d)
{
	switch (code) {
	case WC3C_ROP_CLEAR:		return 0;
	case WC3C_ROP_AND:		return s & d;
	case WC3C_ROP_AND_REVERSE:	return s & (uint8_t)~d;
	case WC3C_ROP_COPY:		return s;
	case WC3C_ROP_AND_INVERTED:	return (uint8_t)~s & d;
	case WC3C_ROP_NOOP:		return d;
	case WC3C_ROP_XOR:		return s ^ d;
	case WC3C_ROP_OR:		return s | d;
	case WC3C_ROP_NOR:		return (uint8_t)~(s | d);
	case WC3C_ROP_EQUIV:		return (uint8_t)~(s ^ d);
	case WC3C_ROP_INVERT:		return (uint8_t)~d;
	case WC3C_ROP_OR_REVERSE:	return s | (uint8_t)~d;
	case WC3C_ROP_COPY_INVERTED:	return (uint8_t)~s;
	case WC3C_ROP_OR_INVERTED:	return (uint8_t)~s | d;
	case WC3C_ROP_NAND:		return (uint8_t)~(s & d);
	default:			return 0xff;	/* SET */
	}
}

static const char *rop_name(uint32_t code)
{
	static const char *const names[16] = {
		"CLEAR", "AND", "AND_REVERSE", "COPY", "AND_INVERTED", "NOOP",
		"XOR", "OR", "NOR", "EQUIV", "INVERT", "OR_REVERSE",
		"COPY_INVERTED", "OR_INVERTED", "NAND", "SET",
	};

	return names[code & 0xf];
}

static int run_hardware(void)
{
	static uint32_t pixels[PROBE * PROBE];
	uint32_t code;
	unsigned i;

	/*
	 * Control FIRST, and one that cannot fake a pass: with logic op
	 * DISABLED the quad must simply overwrite the clear.  If this fails the
	 * rest of the run means nothing.
	 */
	if (draw_with(0, WC3C_ROP_COPY, 0))
		goto engine_failed;
	if (read_probe(pixels))
		goto engine_failed;
	check((pixels[0] & 0xffffff) ==
	      (uint32_t)((SRC_R << 16) | (SRC_G << 8) | SRC_B),
	      "with logic op disabled the quad overwrites the clear");

	for (code = 0; code < 16; code++) {
		uint32_t want = ((uint32_t)rop_apply(code, SRC_R, DST_R) << 16) |
				((uint32_t)rop_apply(code, SRC_G, DST_G) << 8) |
				 (uint32_t)rop_apply(code, SRC_B, DST_B);
		uint32_t got;
		int uniform = 1;
		char label[160];

		if (draw_with(1, code, code ? 1 : 0))
			goto engine_failed;
		if (read_probe(pixels))
			goto engine_failed;
		got = pixels[0] & 0xffffff;
		for (i = 0; i < PROBE * PROBE; i++)
			if ((pixels[i] & 0xffffff) != got)
				uniform = 0;
		snprintf(label, sizeof(label),
			 "GX%-14s (%x) -> %06x, rule says %06x%s",
			 rop_name(code), code, got, want,
			 uniform ? "" : "  [NOT UNIFORM over the probe]");
		check(got == want && uniform, label);
	}

	/*
	 * The disable transition has to reach CG_DLCTRL, because the register
	 * persists across submissions and has no enable bit of its own.  The
	 * previous iteration left GX_SET latched, so without the transition
	 * frame this draw would come out all-ones instead of the source.
	 */
	if (draw_with(0, WC3C_ROP_COPY, 1))
		goto engine_failed;
	if (read_probe(pixels))
		goto engine_failed;
	check((pixels[0] & 0xffffff) ==
	      (uint32_t)((SRC_R << 16) | (SRC_G << 8) | SRC_B),
	      "the disable transition unlatches the previous frame's ROP");
	return 0;

engine_failed:
	fprintf(stderr,
		"CLEAR/DRAW/FINISH/READBACK failed (%s): sync and REBOOT before "
		"another engine operation\n", strerror(errno));
	return errno == EINVAL || errno == EOPNOTSUPP ? 3 : 2;
}

/*
 * A frame the kernel must REFUSE.  A validator that accepts a malformed frame
 * is how an unproved register value reaches the engine, and nothing else covers
 * these arms.
 */
static int expect_refused(const char *what, unsigned word_index, uint32_t value)
{
	struct drm_wildcat_submit submit;
	uint32_t saved;
	unsigned i;
	int ret, saved_errno;

	if (build_draw(1, WC3C_ROP_XOR, 0))
		return 1;
	for (i = 0; i < stream.entry_count; i++)
		if (entries[i].type == DRM_WILDCAT_CMD_STATE_FRAGMENT)
			break;
	if (i == stream.entry_count) {
		check(0, "the fragment frame under test was emitted at all");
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

static int run_negative(void)
{
	/*
	 * Frame layout with logic op alone: 0 header, 1..4 the PassThrough and
	 * routing words, 5..6 CG_ADTSTCTRL, 7..8 CG_DLCTRL, 9..10 CG_GCR.
	 */
	if (expect_refused("a CG_DLCTRL word with unequal selector nibbles is "
			   "refused", 8, 0x00650000))
		return 1;
	if (expect_refused("a CG_DLCTRL word with a bit outside 23:16 is refused",
			   8, 0x00660001))
		return 1;
	if (expect_refused("a CG_DLCTRL word with a stray high bit is refused",
			   8, 0x40660000))
		return 1;
	/*
	 * Word 10 is the geometry mode.  Bit 28 is GL_DITHER, whose vendor
	 * producer is dead code, so the kernel must not let a client set it.
	 */
	if (expect_refused("a geometry mode with the unproved dither bit 28 is "
			   "refused", 10, 0x90201000))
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
	check(info.abi_major == 1 && info.abi_minor >= 34,
	      "ABI 1.34 is advertised");
	check((info.features & DRM_WILDCAT_FEATURE_LOGICOP) != 0,
	      "DRM_WILDCAT_FEATURE_LOGICOP is set");
	check((info.features & DRM_WILDCAT_FEATURE_READBACK) != 0,
	      "DRM_WILDCAT_FEATURE_READBACK is set (this test reads pixels)");
	if (failures)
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
	undo_modeset();
	close(fd);
	return ret ? ret : failures ? 1 : 0;
}
