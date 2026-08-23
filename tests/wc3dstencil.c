// SPDX-License-Identifier: MIT
/*
 * Direct ABI 1.34 stencil gate for the XVR-1200 display target: the test, the
 * three operations, the value and write masks, the clear and the readback --
 * without Mesa, GL or a window system.
 *
 * WHY IT EXISTS SEPARATELY FROM THE GL TESTS.  Piglit's stencil tests check GL's
 * rule, which is the composition of the hardware's rule with Gallium's
 * pipe_stencil_op ordering, with st/mesa's separate stencil-reference state, and
 * with softpipe's shadow zs surface.  Four layers, one verdict.  This pins the
 * bottom one:
 *
 *     CG_STENCTRL 7:0 reference, 15:8 value mask, 18:16/21:19/24:22 the fail,
 *     zfail and zpass operation codes, 27:25 the comparison, 28/29/30 the
 *     per-stage wrap bit; CG_STEN 15:8 the write-enable mask and 7:0 the clear
 *     value; geometry-mode bit 24 the enable.
 *
 * THE CLEAR AND THE READBACK CHECK EACH OTHER.  They are independent code paths
 * -- the clear writes CG_STEN inside the vendor's 0x6300c280 group, the readback
 * runs the 0x44001002 render command -- so "clear to V, read back V" failing
 * says one of them is wrong, and passing for several distinct V says neither is
 * a constant.  That pair is the foundation every other case here stands on, so
 * it runs first.
 *
 * OPS ARE MEASURED WITH THE DEPTH TEST ENABLED AND GL_ALWAYS, so z always
 * passes and the ZPASS arm is the one that fires by construction rather than by
 * assumption.  What happens with the depth test DISABLED is then measured
 * separately and reported, because the vendor evidence does not say.
 *
 * Run only with:
 *   display_target=1 double_buffer=0 pbuffer_clear=0
 *
 * findings/phase8_go_wild/A2_A3_re_gate_2026-08-22.md sections 3, 4, 6 and 7.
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
#define PROBE 16
#define COMMAND_WORDS 4096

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

/* Colour black, depth far, stencil `value` through `mask`. */
static int clear_all(unsigned value, unsigned mask)
{
	struct drm_wildcat_clear clear = {
		.size = sizeof(clear),
		.buffers = DRM_WILDCAT_CLEAR_COLOR | DRM_WILDCAT_CLEAR_DEPTH |
			   DRM_WILDCAT_CLEAR_STENCIL,
		.color = 0x00000000,
		.depth = 0xffffffffu,
		.stencil = value,
		.stencil_mask = mask,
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

static int read_probe(uint32_t flags, uint32_t *out)
{
	struct drm_wildcat_readback rb = {
		.size = sizeof(rb),
		.flags = flags,
		.x = W / 2,
		.y = H / 2,
		.width = PROBE,
		.height = PROBE,
		.data = (uintptr_t)out,
		.data_size = (uint64_t)PROBE * PROBE * 4,
	};

	return drmIoctl(fd, DRM_IOCTL_WILDCAT_READBACK, &rb);
}

/* One value if the whole probe agrees, otherwise -1. */
static long probe_uniform(uint32_t flags, uint32_t mask)
{
	static uint32_t pixels[PROBE * PROBE];
	unsigned i;

	if (read_probe(flags, pixels))
		return -2;
	for (i = 1; i < PROBE * PROBE; i++)
		if ((pixels[i] & mask) != (pixels[0] & mask))
			return -1;
	return pixels[0] & mask;
}

/* Two triangles covering the whole clip volume, white. */
static void emit_full_quad(void)
{
	static const float v[6 * WC3C_FLOATS_PER_VERTEX] = {
		1.0f, 1.0f, 1.0f, -1.0f, -1.0f, 0.0f,
		1.0f, 1.0f, 1.0f,  1.0f, -1.0f, 0.0f,
		1.0f, 1.0f, 1.0f,  1.0f,  1.0f, 0.0f,
		1.0f, 1.0f, 1.0f, -1.0f, -1.0f, 0.0f,
		1.0f, 1.0f, 1.0f,  1.0f,  1.0f, 0.0f,
		1.0f, 1.0f, 1.0f, -1.0f,  1.0f, 0.0f,
	};

	wc3c_emit_triangles(&stream, v, 6);
}

struct stencil_case {
	int depth_test;			/* with GL_ALWAYS when set */
	uint32_t func;			/* 0..7, same encoding as depth */
	uint32_t ref;
	uint32_t value_mask;
	uint32_t write_mask;
	uint32_t fail, zfail, zpass;
};

static int build_draw(const struct stencil_case *c)
{
	struct wc3c_fragment_state frag;

	memset(&frag, 0, sizeof(frag));
	frag.depth_func = 7;			/* GL_ALWAYS */
	frag.depth_test = c->depth_test;
	frag.alpha_func = 7;
	frag.blend_func = WC3C_BLEND_ADD;
	frag.src_rgb = frag.src_alpha = WC3C_BLEND_ONE;
	frag.dst_rgb = frag.dst_alpha = WC3C_BLEND_ZERO;
	frag.stencil = 1;
	frag.stencil_func = c->func;
	frag.stencil_ref = c->ref;
	frag.stencil_value_mask = c->value_mask;
	frag.stencil_write_mask = c->write_mask;
	frag.stencil_fail = c->fail;
	frag.stencil_zfail = c->zfail;
	frag.stencil_zpass = c->zpass;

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

/* Clear to `value`, then draw the case.  Returns 0, or -1 on an engine error. */
static int run_case(unsigned value, const struct stencil_case *c)
{
	uint64_t sequence = 0;

	if (clear_all(value, 0xff))
		return -1;
	if (build_draw(c)) {
		fprintf(stderr, "command build failed\n");
		return -1;
	}
	if (submit_draw(&sequence))
		return -1;
	return finish_draw(sequence);
}

static int compare_passes(uint32_t func, unsigned ref, unsigned value)
{
	switch (func) {
	case 0: return 0;			/* NEVER    */
	case 1: return ref <  value;		/* LESS     */
	case 2: return ref == value;		/* EQUAL    */
	case 3: return ref <= value;		/* LEQUAL   */
	case 4: return ref >  value;		/* GREATER  */
	case 5: return ref != value;		/* NOTEQUAL */
	case 6: return ref >= value;		/* GEQUAL   */
	default: return 1;			/* ALWAYS   */
	}
}

static const char *func_name(uint32_t func)
{
	static const char *const names[8] = {
		"NEVER", "LESS", "EQUAL", "LEQUAL",
		"GREATER", "NOTEQUAL", "GEQUAL", "ALWAYS",
	};

	return names[func & 7];
}

static unsigned op_apply(uint32_t op, unsigned value, unsigned ref)
{
	switch (op) {
	case WC3C_STENCIL_KEEP:		return value;
	case WC3C_STENCIL_ZERO:		return 0;
	case WC3C_STENCIL_REPLACE:	return ref & 0xff;
	case WC3C_STENCIL_INCR:		return value >= 0xff ? 0xff : value + 1;
	case WC3C_STENCIL_DECR:		return value == 0 ? 0 : value - 1;
	case WC3C_STENCIL_INVERT:	return ~value & 0xff;
	case WC3C_STENCIL_INCR_WRAP:	return (value + 1) & 0xff;
	default:			return (value - 1) & 0xff;
	}
}

static const char *op_name(uint32_t op)
{
	switch (op) {
	case WC3C_STENCIL_KEEP:		return "KEEP";
	case WC3C_STENCIL_ZERO:		return "ZERO";
	case WC3C_STENCIL_REPLACE:	return "REPLACE";
	case WC3C_STENCIL_INCR:		return "INCR";
	case WC3C_STENCIL_DECR:		return "DECR";
	case WC3C_STENCIL_INVERT:	return "INVERT";
	case WC3C_STENCIL_INCR_WRAP:	return "INCR_WRAP";
	default:			return "DECR_WRAP";
	}
}

static int run_hardware(void)
{
	static const unsigned values[4] = { 0x00, 0x5a, 0xa5, 0xff };
	struct stencil_case c;
	unsigned i, j;
	long got;

	/*
	 * 1. The clear and the readback, checking each other.  Everything below
	 *    is meaningless if these disagree, so they run first and a failure
	 *    here stops the run.
	 */
	for (i = 0; i < 4; i++) {
		char label[128];

		if (clear_all(values[i], 0xff))
			goto engine_failed;
		got = probe_uniform(DRM_WILDCAT_READBACK_STENCIL, 0xff);
		if (got == -2)
			goto engine_failed;
		snprintf(label, sizeof(label),
			 "clear stencil to 0x%02x reads back 0x%02lx%s",
			 values[i], got < 0 ? 0 : (unsigned long)got,
			 got == -1 ? "  [NOT UNIFORM]" : "");
		check(got == (long)values[i], label);
	}
	if (failures) {
		fprintf(stderr,
			"the stencil clear and readback disagree; nothing below "
			"can be trusted, so stopping here\n");
		return 1;
	}

	/* 2. A masked clear leaves the protected bits alone. */
	if (clear_all(0xff, 0xff))
		goto engine_failed;
	if (clear_all(0x00, 0x0f))
		goto engine_failed;
	got = probe_uniform(DRM_WILDCAT_READBACK_STENCIL, 0xff);
	if (got == -2)
		goto engine_failed;
	check(got == 0xf0,
	      "a clear through mask 0x0f leaves the high nibble at 0xf");

	/* 3. The comparison, all eight functions against four buffer values. */
	for (i = 0; i < 8; i++) {
		for (j = 0; j < 4; j++) {
			const unsigned ref = 0x5a;
			int want = compare_passes(i, ref, values[j]);
			char label[160];

			memset(&c, 0, sizeof(c));
			c.depth_test = 1;
			c.func = i;
			c.ref = ref;
			c.value_mask = 0xff;
			c.write_mask = 0;	/* read-only: isolate the test */
			if (run_case(values[j], &c))
				goto engine_failed;
			got = probe_uniform(0, 0xffffff);
			if (got == -2)
				goto engine_failed;
			snprintf(label, sizeof(label),
				 "%-8s ref 0x%02x vs 0x%02x -> %s, rule says %s",
				 func_name(i), ref, values[j],
				 got == 0xffffff ? "drew" :
					got == 0 ? "discarded" : "MIXED",
				 want ? "drew" : "discarded");
			check(got == (want ? 0xffffff : 0), label);
		}
	}

	/*
	 * 4. The three operation fields.  The comparison is ALWAYS and the depth
	 *    test is ALWAYS-with-depth-enabled, so ZPASS is the arm that fires by
	 *    construction.  Saturation and wrap are measured at the boundary --
	 *    0x00 and 0xff -- because that is the ONLY place INCR differs from
	 *    INCR_WRAP, and it is what proves bits 28/29/30 mean what their name
	 *    says rather than being inert.
	 */
	for (i = 0; i < 8; i++) {
		static const uint32_t ops[8] = {
			WC3C_STENCIL_KEEP, WC3C_STENCIL_ZERO,
			WC3C_STENCIL_REPLACE, WC3C_STENCIL_INCR,
			WC3C_STENCIL_DECR, WC3C_STENCIL_INVERT,
			WC3C_STENCIL_INCR_WRAP, WC3C_STENCIL_DECR_WRAP,
		};

		for (j = 0; j < 4; j++) {
			const unsigned ref = 0x3c;
			unsigned want = op_apply(ops[i], values[j], ref);
			char label[160];

			memset(&c, 0, sizeof(c));
			c.depth_test = 1;
			c.func = 7;			/* ALWAYS */
			c.ref = ref;
			c.value_mask = 0xff;
			c.write_mask = 0xff;
			c.zpass = ops[i];
			if (run_case(values[j], &c))
				goto engine_failed;
			got = probe_uniform(DRM_WILDCAT_READBACK_STENCIL, 0xff);
			if (got == -2)
				goto engine_failed;
			snprintf(label, sizeof(label),
				 "ZPASS %-9s 0x%02x -> 0x%02lx, rule says 0x%02x%s",
				 op_name(ops[i]), values[j],
				 got < 0 ? 0 : (unsigned long)got, want,
				 got == -1 ? "  [NOT UNIFORM]" : "");
			check(got == (long)want, label);
		}
	}

	/* 5. The FAIL arm: comparison NEVER, so the fail op is the one to fire. */
	memset(&c, 0, sizeof(c));
	c.depth_test = 1;
	c.func = 0;				/* NEVER */
	c.ref = 0x3c;
	c.value_mask = 0xff;
	c.write_mask = 0xff;
	c.fail = WC3C_STENCIL_REPLACE;
	c.zpass = WC3C_STENCIL_ZERO;		/* must NOT fire */
	if (run_case(0x5a, &c))
		goto engine_failed;
	got = probe_uniform(DRM_WILDCAT_READBACK_STENCIL, 0xff);
	if (got == -2)
		goto engine_failed;
	check(got == 0x3c,
	      "a failing comparison runs the FAIL op, not the ZPASS op");

	/* 6. The value mask is applied to BOTH sides of the comparison. */
	memset(&c, 0, sizeof(c));
	c.depth_test = 1;
	c.func = 2;				/* EQUAL */
	c.ref = 0xff;
	c.value_mask = 0xf0;
	c.write_mask = 0;
	if (run_case(0xf5, &c))
		goto engine_failed;
	got = probe_uniform(0, 0xffffff);
	if (got == -2)
		goto engine_failed;
	check(got == 0xffffff,
	      "EQUAL under value mask 0xf0 matches 0xff against 0xf5");
	c.value_mask = 0xff;
	if (run_case(0xf5, &c))
		goto engine_failed;
	got = probe_uniform(0, 0xffffff);
	if (got == -2)
		goto engine_failed;
	check(got == 0,
	      "the same comparison under mask 0xff does not match");

	/* 7. The write mask protects the bits it clears. */
	memset(&c, 0, sizeof(c));
	c.depth_test = 1;
	c.func = 7;
	c.ref = 0x33;
	c.value_mask = 0xff;
	c.write_mask = 0x0f;
	c.zpass = WC3C_STENCIL_REPLACE;
	if (run_case(0xa5, &c))
		goto engine_failed;
	got = probe_uniform(DRM_WILDCAT_READBACK_STENCIL, 0xff);
	if (got == -2)
		goto engine_failed;
	check(got == 0xa3,
	      "REPLACE 0x33 through write mask 0x0f leaves 0xa5 as 0xa3");

	/*
	 * 8. What the DEPTH TEST DISABLED case does.  The vendor evidence does
	 *    not say which arm fires when geometry-mode bit 25 is clear -- GL
	 *    says treat the depth test as passing, so ZPASS -- so this MEASURES
	 *    it instead of assuming, and says so either way.
	 */
	memset(&c, 0, sizeof(c));
	c.depth_test = 0;
	c.func = 7;
	c.ref = 0x77;
	c.value_mask = 0xff;
	c.write_mask = 0xff;
	c.zpass = WC3C_STENCIL_REPLACE;
	c.zfail = WC3C_STENCIL_ZERO;
	if (run_case(0x5a, &c))
		goto engine_failed;
	got = probe_uniform(DRM_WILDCAT_READBACK_STENCIL, 0xff);
	if (got == -2)
		goto engine_failed;
	printf("      depth test DISABLED: stencil became 0x%02lx "
	       "(ZPASS would give 0x77, ZFAIL 0x00)\n",
	       got < 0 ? 0 : (unsigned long)got);
	check(got == 0x77,
	      "with the depth test disabled the ZPASS arm fires, as GL requires");
	return 0;

engine_failed:
	fprintf(stderr,
		"CLEAR/DRAW/FINISH/READBACK failed (%s): sync and REBOOT before "
		"another engine operation\n", strerror(errno));
	return errno == EINVAL || errno == EOPNOTSUPP ? 3 : 2;
}

static int expect_refused(const char *what, unsigned word_index, uint32_t value)
{
	struct stencil_case c;
	struct drm_wildcat_submit submit;
	uint32_t saved;
	unsigned i;
	int ret, saved_errno;

	memset(&c, 0, sizeof(c));
	c.depth_test = 1;
	c.func = 7;
	c.ref = 0x3c;
	c.value_mask = 0xff;
	c.write_mask = 0xff;
	c.zpass = WC3C_STENCIL_REPLACE;
	if (build_draw(&c))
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

static int expect_clear_refused(const char *what, uint32_t buffers,
				unsigned value, unsigned mask)
{
	struct drm_wildcat_clear clear = {
		.size = sizeof(clear),
		.buffers = buffers,
		.color = 0,
		.depth = 0,
		.stencil = value,
		.stencil_mask = mask,
	};
	int ret = drmIoctl(fd, DRM_IOCTL_WILDCAT_CLEAR, &clear);
	int saved_errno = errno;

	check(ret && saved_errno == EINVAL, what);
	return 0;
}

static int run_negative(void)
{
	/*
	 * Frame layout with stencil alone: 0 header, 1..4 PassThrough and
	 * routing, 5..6 CG_ADTSTCTRL, 7..8 CG_STENCTRL, 9..10 CG_STEN,
	 * 11..12 CG_GCR.
	 */
	if (expect_refused("a stencil control word with op code 6 is refused",
			   8, 0x0e060000))
		return 1;
	if (expect_refused("a stencil control word with op code 7 is refused",
			   8, 0x0e380000))
		return 1;
	if (expect_refused("a wrap bit over INVERT is refused",
			   8, 0x1e050000))
		return 1;
	if (expect_refused("a stencil control word with bit 31 set is refused",
			   8, 0x8e00ff00))
		return 1;
	/* CG_STEN bits 7:0 are the CLEAR value; a draw must not latch one. */
	if (expect_refused("a CG_STEN word with the clear-value byte set is "
			   "refused", 10, 0x0000ff5a))
		return 1;
	if (expect_refused("a CG_STEN word with a bit above 15 is refused",
			   10, 0x0001ff00))
		return 1;
	/* Word 12 is the geometry mode: the enable and the registers must agree. */
	if (expect_refused("stencil registers without geometry-mode bit 24 are "
			   "refused", 12, 0x80201000))
		return 1;

	if (expect_clear_refused("a stencil clear with a zero write mask is "
				 "refused",
				 DRM_WILDCAT_CLEAR_COLOR |
				 DRM_WILDCAT_CLEAR_STENCIL, 0x5a, 0x00))
		return 1;
	if (expect_clear_refused("a stencil value out of 8-bit range is refused",
				 DRM_WILDCAT_CLEAR_COLOR |
				 DRM_WILDCAT_CLEAR_STENCIL, 0x100, 0xff))
		return 1;
	if (expect_clear_refused("a stencil value without the STENCIL bit is "
				 "refused", DRM_WILDCAT_CLEAR_COLOR, 0x5a, 0xff))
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
	check((info.features & DRM_WILDCAT_FEATURE_STENCIL) != 0,
	      "DRM_WILDCAT_FEATURE_STENCIL is set");
	check((info.features & DRM_WILDCAT_FEATURE_READBACK) != 0,
	      "DRM_WILDCAT_FEATURE_READBACK is set (this test reads stencil)");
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
