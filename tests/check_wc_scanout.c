// SPDX-License-Identifier: MIT
/* Host oracle for the hardware-proved CG_FRMLN half-line decoder. */
#include <stdio.h>

#include "../wildcat_scanout.h"

static int failures;

static void check_position(unsigned int raw, unsigned int vdisplay,
			   unsigned int vtotal, unsigned int htotal,
			   int expected_vpos, int expected_hpos,
			   unsigned int expected_frame,
			   unsigned int expected_unknown21,
			   const char *what)
{
	struct wc_scanout_position position = { 0 };
	int ret = wc_decode_scanout_position(raw, vdisplay, vtotal, htotal,
					     &position);
	int pass = ret == 0 && position.vpos == expected_vpos &&
		position.hpos == expected_hpos &&
		position.frame == expected_frame &&
		position.unknown21 == expected_unknown21;

	printf("  [%s] %s\n", pass ? "PASS" : "FAIL", what);
	if (!pass) {
		printf("    raw %08x ret %d half %u frame %u unknown21 %u\n",
		       raw, ret, position.half_line, position.frame,
		       position.unknown21);
		printf("    got vpos,hpos %d,%d; expected %d,%d frame %u unknown21 %u\n",
		       position.vpos, position.hpos,
		       expected_vpos, expected_hpos, expected_frame,
		       expected_unknown21);
		failures++;
	}
}

static void check_rejected(unsigned int vdisplay, unsigned int vtotal,
			   unsigned int htotal, const char *what)
{
	struct wc_scanout_position position;
	int pass = wc_decode_scanout_position(0, vdisplay, vtotal, htotal,
					      &position) != 0;

	printf("  [%s] %s\n", pass ? "PASS" : "FAIL", what);
	if (!pass)
		failures++;
}

int main(void)
{
	/* 1920x1080p60: htotal 2200, vtotal 1125, hardware total 2250. */
	check_position(0, 1080, 1125, 2200, 0, 0, 0, 0,
		       "first active half-line");
	check_position(1, 1080, 1125, 2200, 0, 1100, 0, 0,
		       "odd counter retains half-line phase");
	check_position(2159, 1080, 1125, 2200, 1079, 1100, 0, 0,
		       "last half of the active frame");
	check_position(2160, 1080, 1125, 2200, -45, 0, 0, 0,
		       "first vertical-blank half-line");
	check_position(2249, 1080, 1125, 2200, -1, 1100, 0, 0,
		       "last half-line before the next frame");
	check_position(2250, 1080, 1125, 2200, 0, 0, 0, 0,
		       "observed 2*vtotal boundary normalizes to zero");

	/* B1's captured 0x00370896: half-line 2198, frame 23, bit 21 set. */
	check_position(0x00370896, 1080, 1125, 2200, -26, 0, 23, 1,
		       "B1 captured word decodes without assigning bit 21");

	/* 1280x1024 mode uses 1066 total lines, or 2132 hardware half-lines. */
	check_position(2048, 1024, 1066, 1688, -42, 0, 0, 0,
		       "1024-line active-to-blank transition");
	check_position(2132, 1024, 1066, 1688, 0, 0, 0, 0,
		       "1066-line frame boundary");

	check_rejected(1080, 0, 2200, "reject zero vtotal");
	check_rejected(1080, 1125, 0, "reject zero htotal");
	check_rejected(1200, 1125, 2200, "reject vdisplay beyond vtotal");

	printf("== CG_FRMLN decoder: %d failure(s) ==\n", failures);
	return failures ? 1 : 0;
}
