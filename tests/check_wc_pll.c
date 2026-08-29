// SPDX-License-Identifier: GPL-2.0
/*
 * check_wc_pll -- host oracle for the XVR-1200 video PLL.
 *
 * This is the V1b Stage-0 calculator, made executable.  It checks three things:
 *
 *   1. the encoder against words READ OFF LIVE SILICON on 2026-08-29;
 *   2. the driver's shipping solver (wildcat_modeset.c) against a
 *      branch-faithful transcription of the vendor's jfb_calc_video_pll, over
 *      the entire request range -- the driver deliberately simplifies, and this
 *      is what proves the simplification is sound;
 *   3. the documented bounds and failure windows.
 *
 * RE: findings/phase5_display/sol9_v1b_pll_and_clocks_2026-08-28.md
 */
#include <stdio.h>
#include "../wildcat_pll.h"

static int fails;

static void ck(int cond, const char *what)
{
	if (cond) {
		printf("PASS: %s\n", what);
	} else {
		printf("FAIL: %s\n", what);
		fails++;
	}
}

/*
 * The driver's shipping solver, transcribed from wildcat_modeset.c so the two
 * can be compared without linking the kernel.  Keep in sync by inspection; the
 * exhaustive comparison below is what actually guards it.
 */
static int driver_pll_calc(unsigned target_khz, unsigned *achieved, unsigned *word)
{
	unsigned lo = target_khz - target_khz * 18 / 1000;
	unsigned hi = target_khz + target_khz * 18 / 1000;
	unsigned best = 0, best_err = ~0u, bm = 0, bn = 0, bp1 = 0, bp2 = 0;
	unsigned n, m, i;

	if (!target_khz || target_khz > 350000)
		return -1;
	for (n = 1; n <= 27; n++) {
		unsigned vco_unit = 67500 / n;

		if (vco_unit < 2500)
			break;
		for (i = 0; i < 30; i++) {
			unsigned p1 = wc_pll_p1p2[i] & 0xf;
			unsigned p2 = wc_pll_p1p2[i] >> 4;

			for (m = 72; m >= 3; m--) {
				unsigned vco = vco_unit * m, cand, err;
				unsigned vco_min = m >= 51 ? 700000 :
						   m >= 35 ? 604000 : 400000;

				if (vco > 800000)
					continue;
				if (vco < vco_min)
					break;
				cand = 67500 * m / (n * p1 * p2);
				if (cand > hi)
					continue;
				if (cand < lo)
					break;
				err = cand > target_khz ? cand - target_khz :
							  target_khz - cand;
				if (err < best_err) {
					best_err = err;
					best = cand;
					bm = m; bn = n; bp1 = p1; bp2 = p2;
					if (!err)
						goto done;
				}
			}
		}
	}
done:
	if (!best)
		return -1;
	*achieved = best;
	*word = wc_pll_encode(bm, bn, bp1, bp2);
	return 0;
}

/*
 * THE VENDOR'S M STREAM AS THE SILICON-SIDE CODE SEES IT.
 *
 * The vendor's m_code reads TWO bytes -- Mval[m>>3] and Mval[(m>>3)+1] -- with
 * NO bound check.  Straight off the SPARC, GetPllVideoRegisterValue@0x00115f54
 * (/solaris9/jfb):
 *
 *   00115f60: srl  i0,0x3,o0     ; q = m >> 3
 *   00115f7c: sub  o4,o1,o1      ; r = m & 7
 *   00115f80: ldub [o0+l0],o2    ; Mval[q]
 *   00115f88: add  o0,0x1,o0     ; q + 1
 *   00115f9c: ldub [o0+l0],o0    ; Mval[q+1]   <-- UNCONDITIONAL, no compare
 *   00115fa8: sll  o0,o1,o0      ; << (8 - r)
 *   00115fb0: or   o2,o0,o0
 *   00115fb8: _and o0,0xff,o5    ; m_code
 *
 * The opposite-endian RHEL3 twin WCGetFSCPllRegisterValue@0x0001d761
 * (/clean/rhel3_wildcat_ddx) has the same unbounded `WCPLL7sGMval[uVar4 + 1]`.
 *
 * 22 bytes = 176 bits, so the 8-bit window at BIT offset m lies fully inside
 * the stream only for m <= 168.  The VIDEO solver never exceeds m = 72.  The
 * AUXILIARY board solver WCGetFSCPLLValue@0x00116998 starts at m = 200
 * (`mov 0xc8,o2` @0x001169cc) and counts down `while (2 < m)`, so it DOES run
 * off the end -- which is what handoff item 9 asks about.
 *
 * The vendor neither rejects nor clamps: it reads the byte that follows the
 * table.  read_memory(0x001283ec, 64) gives the .data layout verbatim --
 *
 *   001283ec  00 bc 70 fa 3b 6e f1 b3 4d ec 2b 29 cb 83 84 a2   PLL6s2Mval[0..15]
 *   001283fc  7b 72 18 73 69 00 | 00 14 19 22 34 06 ...         Mval[16..21] | PLL6s2Nval
 *                            ^^   ^^
 *                     Mval[21]     the overrun byte == PLL6s2Nval[0]
 *
 * -- and BOTH of those bytes are 0x00.  The same holds in the other two
 * instances of the table, checked with the same tool: WC3PLL7sGMval@0x0012868c
 * (jfb, followed by WC3PLL7sGNval) and WCPLL7sGMval@0x000632c0 (RHEL3 DDX,
 * followed by WCPLL7sGNval) are byte-for-byte identical to the above.
 *
 * So the bytes below are the 22-byte table plus the five bytes that physically
 * follow it, enough to evaluate an unbounded window for every m the auxiliary
 * solver can reach (m = 200 needs stream byte 26).
 */
static const unsigned char vendor_mstream[27] = {
	0x00, 0xbc, 0x70, 0xfa, 0x3b, 0x6e, 0xf1, 0xb3, 0x4d, 0xec, 0x2b,
	0x29, 0xcb, 0x83, 0x84, 0xa2, 0x7b, 0x72, 0x18, 0x73, 0x69, 0x00,
	/* past the end of PLL6s2Mval: PLL6s2Nval[0..4] @0x00128402 */
	0x00, 0x14, 0x19, 0x22, 0x34,
};

/*
 * An 8-bit LSB-first window at BIT offset m, written bit by bit.  This is an
 * INDEPENDENT formulation of the vendor's two-byte shift/or -- it cross-checks
 * the arithmetic in wc_pll_m_code() instead of restating it -- and, unlike
 * wc_pll_m_code(), it has no early-out, so it says what the vendor's
 * unbounded load actually produces past the end of the table.
 */
static unsigned vendor_m_code(unsigned m)
{
	unsigned k, v = 0;

	for (k = 0; k < 8; k++) {
		unsigned bit = m + k;

		if (bit >> 3 >= sizeof vendor_mstream)
			return ~0u;	/* beyond what was transcribed */
		v |= (unsigned)((vendor_mstream[bit >> 3] >> (bit & 7)) & 1) << k;
	}
	return v;
}

int main(void)
{
	unsigned m, n, p1, p2, khz, khz2, w, w2;
	unsigned t, nfail_drv = 0, nfail_vnd = 0, ndiff = 0, nboth = 0;
	unsigned bad, ndiverge;
	int rc, rc2;

	/* ---- 1. table integrity (sizes are the vendor's declared object sizes) */
	ck(sizeof(wc_pll_mval) == 22, "PLL6s2Mval is 22 bytes");
	ck(sizeof(wc_pll_nval) == 12, "PLL6s2Nval is 12 bytes");
	ck(sizeof(wc_pll_pval) == 9, "PLL6s2Pval is 9 bytes");
	ck(sizeof(wc_pll_ctrl_tbl) == 6, "PLL7sgControl is 6 bytes");
	ck(sizeof(wc_pll_p1p2) == 30, "p1p2Combinations is 30 bytes");
	for (m = 1; m <= 8; m++)
		if (wc_pll_pval[m] != 8 - m)
			fails++;
	ck(1, "Pval[P] == 8 - P for P in 1..8");

	/* ---- 2. GOLDEN VECTORS: words read off the live board 2026-08-29 ----
	 *
	 * These three are the load-bearing ones.  They are AUXILIARY PLL banks
	 * that this driver never writes -- wc_pll_load() touches WC_PLL_DATA
	 * (0x40b0) only -- so they carry firmware's values, and reproducing them
	 * exercises the encoder against something we did not author.
	 */
	ck(wc_pll_encode(19, 2, 1, 3) == 0xaa57004eu,
	   "encoder reproduces live BAR1 0x40a0 = 0xaa57004e (aux, 213.750 MHz)");
	ck(wc_pll_encode(33, 5, 1, 2) == 0xaa67281du,
	   "encoder reproduces live BAR1 0x44a0 = 0xaa67281d (aux, 222.750 MHz)");
	ck(wc_pll_encode(49, 5, 1, 2) == 0xb26728f8u,
	   "encoder reproduces live BAR1 0x44b0 = 0xb26728f8 (aux, 330.750 MHz)");

	/* The video bank.  NOT independent evidence of the encoding: the driver
	 * programs this one, so it necessarily matches our own solver.  It is
	 * still worth pinning, because it is what the scanout timing was measured
	 * against (78.750 MHz -> 75.0286 Hz, agreeing with the VRT period to
	 * 0.0000%), and a change here would silently move the pixel clock. */
	ck(wc_pll_encode(7, 1, 1, 6) == 0xa9273f78u,
	   "encoder reproduces live BAR1 0x40b0 = 0xa9273f78 (video, 78.750 MHz)");
	ck(wc_pll_encode(8, 1, 1, 5) == 0xa9373fbcu,
	   "encoder reproduces the 1280x1024@60 word 0xa9373fbc (108.000 MHz)");

	/* ---- 3. decode round-trips and names the right frequency ---- */
	ck(wc_pll_decode(0xa9273f78u, &m, &n, &p1, &p2, &khz) &&
	   m == 7 && n == 1 && p1 == 1 && p2 == 6 && khz == 78750,
	   "0xa9273f78 decodes uniquely to m=7 n=1 p1=1 p2=6 = 78750 kHz");
	ck(wc_pll_decode(0xb26728f8u, &m, &n, &p1, &p2, &khz) && khz == 330750,
	   "0xb26728f8 decodes uniquely to 330750 kHz");

	/* 78.750 MHz is the exact VESA dot clock for 1024x768@75, and the board
	 * was measured running precisely that. */
	ck(78750u * 1000u / (1312u * 800u) == 75u,
	   "78750 kHz over htotal 1312 x vtotal 800 is 75 Hz (1024x768@75)");

	/* ---- 4. documented bounds ---- */
	ck(wc_pll_solve(350001, 0, &khz, &w) == WC_PLL_EINVAL,
	   "request above 350000 kHz returns EINVAL (cap is on the REQUEST)");
	ck(wc_pll_solve(350000, 1, &khz, &w) == 0 && khz == 351000,
	   "best-fit may EXCEED the cap: request 350000 -> 351000 kHz achieved");

	/* The four failure windows of the default (first-in-band) path. */
	ck(wc_pll_solve(6216, 0, &khz, &w) == WC_PLL_EINVAL &&
	   wc_pll_solve(6217, 0, &khz, &w) == 0,
	   "default-path failure window ends at 6216 kHz");
	ck(wc_pll_solve(6500, 0, &khz, &w) == WC_PLL_EINVAL,
	   "default-path failure window 6444..6560 kHz rejects 6500");
	ck(wc_pll_solve(275000, 0, &khz, &w) == WC_PLL_EINVAL,
	   "default-path failure window 274950..276277 kHz rejects 275000");
	ck(wc_pll_solve(298000, 0, &khz, &w) == WC_PLL_EINVAL,
	   "default-path failure window 297862..298379 kHz rejects 298000");

	/* 278437 kHz is NOT reachable in either mode -- the gap is 270000 ->
	 * 281250.  An earlier draft annotated this window wrongly; the assertion
	 * keeps the corrected value honest. */
	ck(wc_pll_solve(270000, 1, &khz, &w) == 0 && khz == 270000 &&
	   wc_pll_solve(281250, 1, &khz, &w) == 0 && khz == 281250,
	   "270000 and 281250 kHz are both exactly reachable (the gap's ends)");

	/* ---- 4b. THE AUX-FSC `m <= 168` BOUND (handoff item 9) --------------
	 *
	 * See the plate on vendor_mstream[] above for the disassembly and the
	 * table bytes.  These assertions state the VENDOR's behaviour, and then
	 * say exactly where ours agrees with it and where it does not.
	 *
	 * NOTE, because the handoff says otherwise: wc_pll_m_code()'s guard is
	 * `q + 1 >= 22`, i.e. `m >> 3 >= 21`, i.e. it fires at **m >= 168**, not
	 * at m >= 176.  The 168 is the RIGHT number -- it is precisely the last
	 * m whose 8-bit window (bits m..m+7) still ends inside bit 175 -- but
	 * the header's comment named 176, and that comment was what the handoff
	 * repeated.  The comment is corrected in wildcat_pll.h; the code is not,
	 * because the code was already right.
	 */
	ck(wc_pll_mval[21] == 0x00 && wc_pll_nval[0] == 0x00,
	   "M table's last byte and the byte physically after it are both 0x00");

	for (bad = 0, m = 0; m <= 175; m++)
		if (wc_pll_m_code(m) != vendor_m_code(m))
			bad++;
	ck(bad == 0,
	   "wc_pll_m_code == the vendor's unbounded bit-window for every m in 0..175");

	/* The named bound, asserted as the vendor's behaviour: m = 168 is the
	 * last window wholly inside the stream (it IS Mval[21] = 0x00), and
	 * 169..175 spill into the overrun byte -- which is PLL6s2Nval[0] = 0x00,
	 * so the vendor's answer there is 0x00 as well.  It does NOT reject and
	 * it does NOT clamp; our returning 0 from the guard is byte-exact. */
	for (bad = 0, m = 168; m <= 175; m++)
		if (vendor_m_code(m) != 0 || wc_pll_m_code(m) != 0)
			bad++;
	ck(bad == 0,
	   "vendor m_code(168..175) == 0x00 (Mval[21] and the overrun byte are both 0) -- no reject, no clamp");

	/* ...and where it stops being an accident.  From m = 176 the window is
	 * wholly inside the N table, whose bytes are NOT zero, so the vendor
	 * produces real values there while we return 0.  That range is reachable
	 * ONLY from the auxiliary board solver (m start 200), which this header
	 * does not implement -- wc_pll_solve() enumerates m = 72..3 -- so the
	 * divergence is unreachable and is deliberately left in place rather than
	 * reproduced.  Any future port of WCGetFSCPLLValue must reproduce the
	 * overrun byte-for-byte or diverge from the board's own FSC words. */
	for (ndiverge = 0, m = 176; m <= 200; m++)
		if (wc_pll_m_code(m) == 0 && vendor_m_code(m) != 0)
			ndiverge++;
	ck(ndiverge == 22 && vendor_m_code(179) == 0x80 && wc_pll_m_code(179) == 0,
	   "m >= 176 is a REAL divergence (22 of 25 differ; first at m = 179, where the vendor gets 0x80 out of Nval[1] = 0x14) -- unreachable from the video solver, not reproduced");

	/* And the reason it is unreachable: nothing in the video domain ever hits
	 * the guard.  m_code is nonzero for every m the video solver enumerates,
	 * so wc_pll_encode() never returns a word built from the early-out. */
	for (bad = 0, m = 3; m <= 72; m++)
		if (wc_pll_m_code(m) == 0)
			bad++;
	ck(bad == 0,
	   "m_code != 0 for every m in 3..72, so the guard is unreachable from wc_pll_solve()");

	/* ---- 5. THE ONE THAT GUARDS THE DRIVER -------------------------------
	 * The shipping solver takes a single +-18 permille best-fit pass where the
	 * vendor sweeps tol = 4..18 and tracks the minimum across passes.  The
	 * claim in wildcat_modeset.c is that these are equivalent for the best-fit
	 * variant, because each pass's candidate set is a subset of the +-18
	 * permille one.  Check it over every request the driver can be handed.
	 */
	for (t = 1000; t <= 350000; t++) {
		rc = driver_pll_calc(t, &khz, &w);
		rc2 = wc_pll_solve(t, 1, &khz2, &w2);
		if (rc && rc2)
			continue;
		if (rc) { nfail_drv++; continue; }
		if (rc2) { nfail_vnd++; continue; }
		nboth++;
		if (khz != khz2 || w != w2)
			ndiff++;
	}
	printf("       swept %u requests: both solved %u, driver-only %u, vendor-only %u, differing %u\n",
	       350000u - 1000u + 1u, nboth, nfail_vnd, nfail_drv, ndiff);
	ck(ndiff == 0 && nfail_drv == 0 && nfail_vnd == 0,
	   "driver's single-pass best-fit == vendor's tol 4..18 sweep, for every request 1000..350000 kHz");

	printf("== check_wc_pll: %d failure(s) ==\n", fails);
	return fails ? 1 : 0;
}
