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

int main(void)
{
	unsigned m, n, p1, p2, khz, khz2, w, w2;
	unsigned t, nfail_drv = 0, nfail_vnd = 0, ndiff = 0, nboth = 0;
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
