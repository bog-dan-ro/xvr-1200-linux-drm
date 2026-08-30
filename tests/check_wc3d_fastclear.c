// SPDX-License-Identifier: MIT
/*
 * Independent literal oracle for the A8 hardware fast clear.
 *
 * The three frames are transcribed here by hand from the vendor evidence, not
 * copied from wildcat_3d_bootstrap.h, so a change to the builder that alters a
 * single word fails this test:
 *
 *   ARM      - RHEL3 ICDClear@00010dd4's 0x6407c000 group with its five
 *              payloads in register order, RHEL3 CGClearFC@00011eb8's 0x13
 *              triple, and the 0x6e00007f block RHEL3 gates on
 *              hwConfig.dwFscPllType > 2 (the XVR-1200 is 3), wrapped in the
 *              same state frame our ordinary clear already uses on this board.
 *   FILL     - the deferred ordinary clear, preceded by RHEL3's 0x64004000
 *              disarm (five cleanup sites, e.g.
 *              CGFastClearBufferedCleanupWindow@00012704).
 *   QUIESCE  - the untag (ControlPlanesFill, same enable byte, data byte 0)
 *              then the disarm.
 *
 * The operation word is checked against the arithmetic Solaris
 * ogl_ifb_fast_clear@0011c684 performs (0011d520-0011d558 / 0011d690 / 0011d718)
 * rather than against the two RHEL3 literals, and then the literals are
 * asserted to fall out of it -- that equivalence is the whole reason we are
 * allowed to compute the word instead of hard-coding it.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../wildcat_3d_bootstrap.h"

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

struct emit_state {
	uint32_t words[64];
	uint32_t count;
};

static int emit_word(void *opaque, wc3d_u32 word)
{
	struct emit_state *state = opaque;

	if (state->count >= ARRAY_SIZE(state->words))
		return -1;
	state->words[state->count++] = word;
	return 0;
}

static int check_words(const char *name, const struct emit_state *state,
		       const uint32_t *expected, size_t count)
{
	size_t i;
	int bad = 0;

	if (state->count != count) {
		fprintf(stderr, "FAIL: %s emitted %u words, expected %zu\n",
			name, state->count, count);
		return 1;
	}
	for (i = 0; i < count; i++) {
		if (state->words[i] == expected[i])
			continue;
		fprintf(stderr, "FAIL: %s word %zu is %08x, expected %08x\n",
			name, i, state->words[i], expected[i]);
		bad = 1;
	}
	if (!bad)
		printf("PASS: %s (%zu words)\n", name, count);
	return bad;
}

/* wc3d_writer carries its own running count as well as the emit state, so both
 * must be reset between frames or the third build overruns the capacity. */
static void reset_frame(struct wc3d_writer *writer, struct emit_state *state)
{
	memset(state, 0, sizeof(*state));
	writer->count = 0;
}

static uint32_t popcount32(uint32_t v)
{
	uint32_t n = 0;

	while (v) {
		n += v & 1u;
		v >>= 1;
	}
	return n;
}

/*
 * Every bank-load group in a frame must be followed by exactly popcount(mask)
 * payload words.  A group whose payload count is wrong desynchronises the
 * engine's own stream walker: the vendor's process_buffer hands anything that
 * is not a container header to the Tomcat decoder, so a miscounted group turns
 * coordinate words into opcodes.  Bank 0x6d is the documented exception (16-bit
 * mask, stage index in bits 23:16) and does not appear in these frames.
 */
static int check_group_lengths(const char *name, const uint32_t *w, size_t n)
{
	size_t i = 0;
	int bad = 0;

	/* skip the container header, PassToken/PassThrough, and the two routes */
	if (n < 5)
		return 1;
	if ((w[0] & 0xffc00000u) != 0x00400000u) {
		fprintf(stderr, "FAIL: %s word 0 %08x is not a container header\n",
			name, w[0]);
		return 1;
	}
	if ((w[0] & 0x003fffffu) != n - 1) {
		fprintf(stderr,
			"FAIL: %s header says %u body words, frame has %zu\n",
			name, w[0] & 0x003fffffu, n - 1);
		bad = 1;
	}
	for (i = 1; i < n; i++) {
		uint32_t op = w[i] >> 24;
		uint32_t payloads;

		if (op != 0x61 && op != 0x62 && op != 0x63 && op != 0x64 &&
		    op != 0x6e)
			continue;
		payloads = popcount32(w[i] & 0x00ffffffu);
		if (i + payloads >= n) {
			fprintf(stderr,
				"FAIL: %s group %08x at %zu overruns the frame\n",
				name, w[i], i);
			bad = 1;
			break;
		}
		i += payloads;
	}
	if (!bad)
		printf("PASS: %s group payload counts\n", name);
	return bad;
}

/*
 * The selector arithmetic, checked as a truth table over the three inputs the
 * vendor uses.  Bits 2 and 3 of the ColorMode are the write-image selects
 * (RHEL3 ICDClear case 0x404 sets 4, case 0x405 sets 8, case 0x408 sets 0xc)
 * and bit 24 is the current physical image.
 */
static int check_selector(void)
{
	static const struct {
		uint32_t mode;
		uint32_t expect;
		const char *what;
	} cases[] = {
		{ 0x02000004u, 0x13040400u, "front, image0" },
		{ 0x03000004u, 0x13080800u, "front, image1" },
		{ 0x02000008u, 0x13080800u, "back, image0" },
		{ 0x03000008u, 0x13040400u, "back, image1" },
		{ 0x0200000cu, 0x130c0c00u, "front+back, image0" },
		{ 0x0300000cu, 0x130c0c00u, "front+back, image1" },
		{ 0x02000000u, 0x13000000u, "no image select" },
		/* the two words our own targets actually produce */
		{ 0x82000004u, 0x13040400u, "our single-buffered display" },
		{ 0x83000004u, 0x13080800u, "our double-buffered display" },
		{ 0x82000084u, 0x13040400u, "our pbuffer clear mode" },
	};
	size_t i;
	int bad = 0;

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		uint32_t got = wc3d_fastclear_op_word(cases[i].mode);

		if (got == cases[i].expect)
			continue;
		fprintf(stderr,
			"FAIL: selector for %08x (%s) is %08x, expected %08x\n",
			cases[i].mode, cases[i].what, got, cases[i].expect);
		bad = 1;
	}
	/*
	 * The enable byte and the data byte must always be equal, and the data
	 * byte must be a subset of the enable byte -- the general
	 * ControlPlanesFill rule read out of RHEL3's own
	 * __CGControlPlanesFillRequestHeaders at 0x00049760.
	 */
	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		uint32_t op = wc3d_fastclear_op_word(cases[i].mode);
		uint32_t enable = (op >> 16) & 0xffu;
		uint32_t data = (op >> 8) & 0xffu;

		if ((op >> 24) != 0x13u || enable != data ||
		    (data & ~enable) || (op & 0xffu)) {
			fprintf(stderr,
				"FAIL: %08x is not a well-formed ControlPlanesFill\n",
				op);
			bad = 1;
		}
	}
	if (!bad)
		printf("PASS: operation-word selector (%zu cases)\n",
		       ARRAY_SIZE(cases));
	return bad;
}

/* Every shape v1 must refuse, because neither vendor arms it or the two
 * vendors disagree about it. */
static int check_refusals(const struct wc3d_target *display,
			  const struct wc3d_target *pbuffer)
{
	struct wc3d_fastclear_tag tag;
	struct wc3d_target zero_size = *display;
	int bad = 0;

	if (!wc3d_fastclear_tag_init(&tag, display, WC3D_CLEAR_DEPTH,
				     0, 0xffffff00u, 0xffffffffu, 0)) {
		fprintf(stderr, "FAIL: a depth-only clear was accepted\n");
		bad = 1;
	}
	if (!wc3d_fastclear_tag_init(&tag, display, WC3D_CLEAR_STENCIL,
				     0, 0, 0xffffffffu, 0x0000ff00u)) {
		fprintf(stderr, "FAIL: a stencil-only clear was accepted\n");
		bad = 1;
	}
	if (!wc3d_fastclear_tag_init(&tag, display,
				     WC3D_CLEAR_COLOR | WC3D_CLEAR_STENCIL,
				     0, 0, 0xffffffffu, 0x0000ff00u)) {
		fprintf(stderr, "FAIL: a colour+stencil clear was accepted\n");
		bad = 1;
	}
	if (!wc3d_fastclear_tag_init(&tag, pbuffer, WC3D_CLEAR_COLOR,
				     0, 0, 0xffffffffu, 0)) {
		fprintf(stderr, "FAIL: a pbuffer clear was accepted\n");
		bad = 1;
	}
	if (!wc3d_fastclear_tag_init(&tag, display, WC3D_CLEAR_COLOR,
				     0, 0, 0x00ffffffu, 0)) {
		fprintf(stderr, "FAIL: a masked colour clear was accepted\n");
		bad = 1;
	}
	if (!wc3d_fastclear_tag_init(&tag, display, 0, 0, 0, 0xffffffffu, 0)) {
		fprintf(stderr, "FAIL: an empty clear was accepted\n");
		bad = 1;
	}
	zero_size.width = 0;
	if (!wc3d_fastclear_tag_init(&tag, &zero_size, WC3D_CLEAR_COLOR,
				     0, 0, 0xffffffffu, 0)) {
		fprintf(stderr, "FAIL: a zero-width target was accepted\n");
		bad = 1;
	}
	if (!bad)
		printf("PASS: refusals (7 shapes)\n");
	return bad;
}

/*
 * A clear arriving while a tag is armed (wc3d_fastclear_merge).  The merged
 * request must be exactly the combined clear: the same tag_init result and
 * the same ARM words as one clear that named every buffer -- that identity is
 * what lets the kernel re-arm instead of materializing.  Measured 2026-08-30
 * (tests/probe/glwcfcalpha): a depth-only fill under an armed colour tag
 * corrupts the later expansion's alpha, and a narrower re-arm drops the
 * deferred depth.
 */
static int check_merge(const struct wc3d_target *display,
		       struct wc3d_writer *writer, struct emit_state *state)
{
	struct wc3d_fastclear_tag armed, merged, combined;
	struct emit_state merged_words;
	wc3d_u32 buffers, color, depth, mask, alpha;
	/* the armed colour's alpha mode follows the target, not the request */
	const wc3d_u32 target_alpha =
		!(display->clear_mode & WC3D_FRAMEBUFFER_MODE_NO_ALPHA);
	int bad = 0;

	/* armed: colour only, alpha buffer */
	if (wc3d_fastclear_tag_init(&armed, display, WC3D_CLEAR_COLOR,
				    0xff204060u, 0, 0xffffffffu, 0)) {
		fprintf(stderr, "FAIL: merge: cannot arm the colour tag\n");
		return 1;
	}
	armed.armed = 1;

	/* 1. depth-only request under a colour tag -> colour|depth, armed colour */
	buffers = WC3D_CLEAR_DEPTH; color = 0; depth = 0x40000000u;
	mask = 0xffffffffu; alpha = 0;
	if (wc3d_fastclear_merge(&armed, &buffers, &color, &depth, &mask,
				 &alpha, 0) ||
	    buffers != (WC3D_CLEAR_COLOR | WC3D_CLEAR_DEPTH) ||
	    color != 0xff204060u || depth != 0x40000000u ||
	    mask != 0xffffffffu || alpha != target_alpha) {
		fprintf(stderr, "FAIL: merge: depth under colour -> %#x %08x %08x %08x alpha %u\n",
			buffers, color, depth, mask, alpha);
		bad = 1;
	}
	/* ...and it is byte-identical to the combined clear's ARM */
	if (wc3d_fastclear_tag_init(&merged, display, buffers, color, depth,
				    mask, 0) ||
	    wc3d_fastclear_tag_init(&combined, display,
				    WC3D_CLEAR_COLOR | WC3D_CLEAR_DEPTH,
				    0xff204060u, 0x40000000u, 0xffffffffu, 0)) {
		fprintf(stderr, "FAIL: merge: the merged request does not arm\n");
		bad = 1;
	} else {
		reset_frame(writer, state);
		if (wc3d_build_fastclear_arm(writer, &merged)) {
			fprintf(stderr, "FAIL: merge: merged arm build\n");
			bad = 1;
		}
		merged_words = *state;
		reset_frame(writer, state);
		if (wc3d_build_fastclear_arm(writer, &combined) ||
		    check_words("merged arm == combined arm", &merged_words,
				state->words, state->count))
			bad = 1;
	}

	/* 2. colour-only request under a colour|depth tag keeps the depth */
	armed = combined;
	armed.armed = 1;
	buffers = WC3D_CLEAR_COLOR; color = 0xff112233u; depth = 0;
	mask = 0xffffffffu; alpha = 1;
	if (wc3d_fastclear_merge(&armed, &buffers, &color, &depth, &mask,
				 &alpha, 0) ||
	    buffers != (WC3D_CLEAR_COLOR | WC3D_CLEAR_DEPTH) ||
	    color != 0xff112233u || depth != 0x40000000u || alpha != 1) {
		fprintf(stderr, "FAIL: merge: colour under colour|depth -> %#x %08x %08x alpha %u\n",
			buffers, color, depth, alpha);
		bad = 1;
	}

	/* 3. colour|depth request supersedes with its own values */
	buffers = WC3D_CLEAR_COLOR | WC3D_CLEAR_DEPTH; color = 0xff112233u;
	depth = 0x80000000u; mask = 0xffffffffu; alpha = 0;
	if (wc3d_fastclear_merge(&armed, &buffers, &color, &depth, &mask,
				 &alpha, 0) ||
	    buffers != (WC3D_CLEAR_COLOR | WC3D_CLEAR_DEPTH) ||
	    color != 0xff112233u || depth != 0x80000000u || alpha != 0) {
		fprintf(stderr, "FAIL: merge: colour|depth supersede\n");
		bad = 1;
	}

	/* 4. stencil, a masked colour: must retire first */
	buffers = WC3D_CLEAR_STENCIL; mask = 0xffffffffu;
	if (!wc3d_fastclear_merge(&armed, &buffers, &color, &depth, &mask,
				  &alpha, 0x0000ff00u)) {
		fprintf(stderr, "FAIL: merge: a stencil clear merged\n");
		bad = 1;
	}
	buffers = WC3D_CLEAR_COLOR | WC3D_CLEAR_STENCIL; mask = 0xffffffffu;
	if (!wc3d_fastclear_merge(&armed, &buffers, &color, &depth, &mask,
				  &alpha, 0x0000ff00u)) {
		fprintf(stderr, "FAIL: merge: a colour+stencil clear merged\n");
		bad = 1;
	}
	buffers = WC3D_CLEAR_COLOR; mask = 0x00ffffffu;
	if (!wc3d_fastclear_merge(&armed, &buffers, &color, &depth, &mask,
				  &alpha, 0)) {
		fprintf(stderr, "FAIL: merge: a masked colour clear merged\n");
		bad = 1;
	}

	/* 5. nothing armed: the request is untouched */
	armed.armed = 0;
	buffers = WC3D_CLEAR_DEPTH; color = 0; depth = 0x12345678u;
	mask = 0xffffffffu; alpha = 0;
	if (wc3d_fastclear_merge(&armed, &buffers, &color, &depth, &mask,
				 &alpha, 0) ||
	    buffers != WC3D_CLEAR_DEPTH || color || depth != 0x12345678u ||
	    alpha) {
		fprintf(stderr, "FAIL: merge: touched a request with no tag armed\n");
		bad = 1;
	}

	if (!bad)
		printf("PASS: clear-under-tag merge (5 shapes, merged ARM == combined ARM)\n");
	return bad;
}

int main(void)
{
	struct wc3d_target display, pbuffer;
	struct wc3d_fastclear_tag tag;
	struct emit_state state;
	struct wc3d_writer writer = {
		.emit_word = emit_word,
		.opaque = &state,
		.capacity = ARRAY_SIZE(state.words),
	};
	int failures = 0;

	/*
	 * 1280x1024 two-Cougar display target, no alpha buffer, clear colour
	 * 0xff204060 -- the same colour the rank-4 hardware witness used, so the
	 * two are directly comparable.  Extent = (1024 << 16) | 1280 = 0x04000500.
	 * The 0x6e payload triple is the colour's bytes, each << 12:
	 * 0x60 -> 0x00060000, 0x40 -> 0x00040000, 0x20 -> 0x00020000.
	 */
	static const uint32_t arm_color_only[WC3D_FASTCLEAR_ARM_WORDS] = {
		0x00400025, 0x5b000002, 0x5a000000, 0x54ff00ff,
		0x5c0000ff, 0x61081001, 0x00000000, 0x00000000,
		0xff204060, 0x6300c280, 0x00000000, 0x00000000,
		0x00330000, 0xffffffff, 0x64000303, 0x00000000,
		0x00000000, 0x00030000, 0x82000004, 0x6407c000,
		0x80000000, 0xffffffff, 0xff204060, 0x00000000,
		0x00000000, 0x6e00007f, 0x00000000, 0x00060000,
		0x00040000, 0x00020000, 0x00060000, 0x00040000,
		0x00020000, 0x13040400, 0x00000000, 0x04000500,
		0x5a000001, 0x5b000001,
	};
	/* Same, plus GL_DEPTH at the GL 1.x maximum 0xffffff00: CG_DEPTH and
	 * CG_FASTCLRDEPTH must carry the IDENTICAL word (the vendor's two copies
	 * differ by one float ULP because it round-trips through a float shadow;
	 * we do not reproduce that, because the deferred fill has to write
	 * exactly the depth the tag promised).  CG_ADTSTCTRL gains 0x80000000
	 * and CG_FASTCLREN gains the 0x100 depth enable. */
	static const uint32_t arm_color_depth[WC3D_FASTCLEAR_ARM_WORDS] = {
		0x00400025, 0x5b000002, 0x5a000000, 0x54ff00ff,
		0x5c0000ff, 0x61081001, 0x00000000, 0xffffff00,
		0xff204060, 0x6300c280, 0x80000000, 0x00000000,
		0x00330000, 0xffffffff, 0x64000303, 0x00000000,
		0x00000000, 0x00030000, 0x82000004, 0x6407c000,
		0x80000100, 0xffffffff, 0xff204060, 0xffffff00,
		0x00000000, 0x6e00007f, 0x00000000, 0x00060000,
		0x00040000, 0x00020000, 0x00060000, 0x00040000,
		0x00020000, 0x13040400, 0x00000000, 0x04000500,
		0x5a000001, 0x5b000001,
	};
	/* Double-buffered display: the ONLY difference is the ColorMode's
	 * image bit and, following from it, the operation word. */
	static const uint32_t arm_image1[WC3D_FASTCLEAR_ARM_WORDS] = {
		0x00400025, 0x5b000002, 0x5a000000, 0x54ff00ff,
		0x5c0000ff, 0x61081001, 0x00000000, 0x00000000,
		0xff204060, 0x6300c280, 0x00000000, 0x00000000,
		0x00330000, 0xffffffff, 0x64000303, 0x00000000,
		0x00000000, 0x00030000, 0x83000004, 0x6407c000,
		0x80000000, 0xffffffff, 0xff204060, 0x00000000,
		0x00000000, 0x6e00007f, 0x00000000, 0x00060000,
		0x00040000, 0x00020000, 0x00060000, 0x00040000,
		0x00020000, 0x13080800, 0x00000000, 0x04000500,
		0x5a000001, 0x5b000001,
	};
	/* The materialize re-arms the five fast-clear registers and performs the
	 * RectangleFill with CG_FASTCLREN still ARMED, so the hardware expands
	 * only tagged pixels.  RHEL3 CGFastClearBufferedCleanupWindow@0001241e
	 * has the same shape and likewise carries no foreground colour of its
	 * own -- the colour comes from CG_FASTCLRIMG through the expansion. */
	/* The RHEL3 CGFastClearBufferedCleanupWindow@0001241e materialization,
	 * ported: CG_GCR 0x00200000, bank 0x63 zeros (CG_IMGWRTMASK = 0 -- the
	 * fill writes only what the tag expands), the window/clip frame, then two
	 * 0x64004200 passes (current image with the armed enable, other image
	 * with 0x80000000), then the 0x64004000 disarm. */
	static const uint32_t fill_color_only[WC3D_FASTCLEAR_FILL_WORDS] = {
		0x0040002c, 0x5b000002, 0x5a000000, 0x54ff00ff,
		0x5c0000ff, 0x61000001, 0x00200000, 0x63018280,
		0x00000000, 0x00000000, 0x00000000, 0x00000000,
		0x64000103, 0x03ff0000, 0x00000000, 0x00030000,
		0x54ff00ff, 0x5c0000ff, 0x64004200, 0x82000104,
		0x80000000, 0x11000000, 0x00000000, 0x04000500,
		0x64004200, 0x80000208, 0x80000000, 0x11000000,
		0x00000000, 0x04000500, 0x54ff00ff, 0x5c0000ff,
		0x64004000, 0x80000000, 0x61081001, 0x00000000,
		0x00000000, 0x00000000, 0x6300c280, 0x00000000,
		0x00000000, 0x00330000, 0xffffffff, 0x5a000001,
		0x5b000001,
	};
	static const uint32_t quiesce[WC3D_FASTCLEAR_QUIESCE_WORDS] = {
		0x0040000b, 0x5b000002, 0x5a000000, 0x54ff00ff,
		0x5c0000ff, 0x13040000, 0x00000000, 0x04000500,
		0x64004000, 0x80000000, 0x5a000001, 0x5b000001,
	};

	if (wc3d_plan_target(&display, 1280, 1024, 2048, 2, 0x08000000, 1) ||
	    wc3d_plan_target(&pbuffer, 1280, 1024, 2048, 2, 0x08000000, 0)) {
		fprintf(stderr, "FAIL: target planning\n");
		return 1;
	}
	display.alpha_buffer = 0;
	display.color_mode |= WC3D_FRAMEBUFFER_MODE_NO_ALPHA;
	display.clear_mode |= WC3D_FRAMEBUFFER_MODE_NO_ALPHA;
	pbuffer.alpha_buffer = 0;
	pbuffer.clear_mode |= WC3D_FRAMEBUFFER_MODE_NO_ALPHA;

	failures += check_selector();

	/* ARM, colour only */
	if (wc3d_fastclear_tag_init(&tag, &display, WC3D_CLEAR_COLOR,
				    0xff204060u, 0, 0xffffffffu, 0)) {
		fprintf(stderr, "FAIL: colour-only arm was refused\n");
		return 1;
	}
	reset_frame(&writer, &state);
	if (wc3d_build_fastclear_arm(&writer, &tag)) {
		fprintf(stderr, "FAIL: colour-only arm build\n");
		failures++;
	} else {
		failures += check_words("arm colour-only", &state,
					arm_color_only,
					ARRAY_SIZE(arm_color_only));
		failures += check_group_lengths("arm colour-only", state.words,
						state.count);
	}

	/* FILL and QUIESCE replay that same tag */
	reset_frame(&writer, &state);
	if (wc3d_build_fastclear_fill(&writer, &tag)) {
		fprintf(stderr, "FAIL: fill build\n");
		failures++;
	} else {
		failures += check_words("fill", &state, fill_color_only,
					ARRAY_SIZE(fill_color_only));
		failures += check_group_lengths("fill", state.words,
						state.count);
	}
	reset_frame(&writer, &state);
	if (wc3d_build_fastclear_quiesce(&writer, &tag)) {
		fprintf(stderr, "FAIL: quiesce build\n");
		failures++;
	} else {
		failures += check_words("quiesce", &state, quiesce,
					ARRAY_SIZE(quiesce));
	}

	/* ARM, colour + depth */
	if (wc3d_fastclear_tag_init(&tag, &display,
				    WC3D_CLEAR_COLOR | WC3D_CLEAR_DEPTH,
				    0xff204060u, 0xffffff00u, 0xffffffffu, 0)) {
		fprintf(stderr, "FAIL: colour+depth arm was refused\n");
		return 1;
	}
	reset_frame(&writer, &state);
	if (wc3d_build_fastclear_arm(&writer, &tag)) {
		fprintf(stderr, "FAIL: colour+depth arm build\n");
		failures++;
	} else {
		failures += check_words("arm colour+depth", &state,
					arm_color_depth,
					ARRAY_SIZE(arm_color_depth));
	}
	if (state.words[7] != state.words[23]) {
		fprintf(stderr,
			"FAIL: CG_DEPTH %08x and CG_FASTCLRDEPTH %08x differ\n",
			state.words[7], state.words[23]);
		failures++;
	}
	if (state.words[8] != state.words[22]) {
		fprintf(stderr,
			"FAIL: CG_FG_COLOR %08x and CG_FASTCLRIMG %08x differ\n",
			state.words[8], state.words[22]);
		failures++;
	}

	/* ARM against the second image */
	{
		struct wc3d_target image1 = display;

		image1.clear_mode |= WC3D_COLOR_MODE_IMAGE1;
		if (wc3d_fastclear_tag_init(&tag, &image1, WC3D_CLEAR_COLOR,
					    0xff204060u, 0, 0xffffffffu, 0)) {
			fprintf(stderr, "FAIL: image1 arm was refused\n");
			return 1;
		}
		reset_frame(&writer, &state);
		if (wc3d_build_fastclear_arm(&writer, &tag)) {
			fprintf(stderr, "FAIL: image1 arm build\n");
			failures++;
		} else {
			failures += check_words("arm image1", &state,
						arm_image1,
						ARRAY_SIZE(arm_image1));
		}
	}

	failures += check_refusals(&display, &pbuffer);
	failures += check_merge(&display, &writer, &state);

	/*
	 * The quiesce must remain buildable from the tag alone, with no target:
	 * it has to be emittable at modeset, suspend and file-close time, when
	 * the target that armed it may already be gone.
	 */
	{
		struct wc3d_fastclear_tag detached = tag;

		reset_frame(&writer, &state);
		if (wc3d_build_fastclear_quiesce(&writer, &detached)) {
			fprintf(stderr,
				"FAIL: quiesce is not buildable from the tag alone\n");
			failures++;
		} else {
			printf("PASS: quiesce needs no live target\n");
		}
	}

	if (failures) {
		fprintf(stderr, "%d fast-clear oracle check(s) failed\n",
			failures);
		return 1;
	}
	printf("PASS: A8 fast-clear oracle\n");
	return 0;
}
