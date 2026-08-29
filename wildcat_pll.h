/* SPDX-License-Identifier: GPL-2.0 */
/*
 * wildcat_pll.h -- the XVR-1200 on-chip FSC video PLL, as a host-checkable
 * calculator.
 *
 * This is the V1b Stage-0 "host-only calculator": the encoding and the vendor's
 * solver, written once, exercised by tests/check_wc_pll.c on the build host, and
 * usable unchanged by the kernel if a mode program is ever implemented.  Integer
 * only, no libc, no float -- the vendor's arithmetic is integer throughout and
 * reproducing it bit-exactly matters more than being tidy.
 *
 * RE: findings/phase5_display/sol9_v1b_pll_and_clocks_2026-08-28.md
 *     GetPllVideoRegisterValue@0x00115f54 and jfb_calc_video_pll@0x001160dc
 *     in /solaris9/jfb.
 *
 * HARDWARE-VALIDATED 2026-08-29.  Three auxiliary PLL words read off the live
 * board match this encoder bit-for-bit, and the video PLL word decodes to a dot
 * clock that agrees with the measured scanout period to 0.0000%.  See the
 * "HARDWARE VALIDATION" section of the findings file, and the golden vectors in
 * tests/check_wc_pll.c.
 */
#ifndef WILDCAT_PLL_H
#define WILDCAT_PLL_H

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdint.h>
typedef uint32_t u32;
typedef uint8_t u8;
#endif

/* The vendor's .data tables, verbatim.  Symbol names and sizes are from the
 * module's own ELF symbol table; the bytes were read with read_memory and
 * re-checked byte-for-byte on 2026-08-28.  All live in section .data. */

/* PLL6s2Mval[22] @ 0x001283ec (== WC3PLL7sGMval @ 0x0012868c, byte-identical) */
static const u8 wc_pll_mval[22] = {
	0x00, 0xbc, 0x70, 0xfa, 0x3b, 0x6e, 0xf1, 0xb3, 0x4d, 0xec, 0x2b,
	0x29, 0xcb, 0x83, 0x84, 0xa2, 0x7b, 0x72, 0x18, 0x73, 0x69, 0x00,
};
/* PLL6s2Nval[12] @ 0x00128402 */
static const u8 wc_pll_nval[12] = {
	0x00, 0x14, 0x19, 0x22, 0x34, 0x06, 0x17, 0x18, 0x1d, 0x1e, 0x1f, 0x00,
};
/* PLL6s2Pval[9] @ 0x0012840e.  Pval[P] == 8 - P for P in 1..8. */
static const u8 wc_pll_pval[9] = { 0, 7, 6, 5, 4, 3, 2, 1, 0 };
/* PLL7sgControl[6] @ 0x00128417.  The video encoder reads only the first five;
 * the sixth (0x7b) is reachable only from WCGetFSCPllRegisterValue's extra
 * m < 121 band. */
static const u8 wc_pll_ctrl_tbl[6] = { 0x21, 0x29, 0x2a, 0x32, 0x73, 0x7b };
/* p1p2Combinations[30] @ 0x0012841d, descending by p1*p2.
 * p1 = byte & 0x0f, p2 = (byte & 0xf0) >> 4 (0x001161e4 / 0x001161f0). */
static const u8 wc_pll_p1p2[30] = {
	0x88, 0x87, 0x77, 0x86, 0x76, 0x85, 0x66, 0x75, 0x84, 0x65,
	0x74, 0x55, 0x83, 0x73, 0x54, 0x63, 0x82, 0x53, 0x72, 0x62,
	0x52, 0x33, 0x81, 0x71, 0x61, 0x51, 0x41, 0x31, 0x21, 0x11,
};

/* The reference is a hard-coded literal in the video solver -- it does NOT read
 * jfb_board_config.dwFscRefClockHz (0x0011617c).  On this Blade the strap agrees
 * (header 0x32ba bit 4 set = 67.5 MHz); on a 70 MHz-strap board this solver
 * would be numerically wrong and the auxiliary solver right.  Flagged upstream,
 * not silently "fixed" here. */
#define WC_PLL_REF_KHZ		67500u
#define WC_PLL_REQUEST_MAX_KHZ	350000u	/* 0x55730, tested on the REQUEST only */
#define WC_PLL_UNIT_MIN		2500u
#define WC_PLL_UNIT_MAX		266000u	/* 0x40f10; dead for a 67500 reference */
#define WC_PLL_VCO_MAX		800000u	/* inclusive */
#define WC_PLL_EINVAL		0x16	/* the vendor's failure return */

/*
 * M: an 8-bit window at BIT offset m of a 22-byte stream, 8 bits per byte.
 *
 * The guard below fires at **m >= 168**, not at m >= 176: `q + 1 >= 22` means
 * `m >> 3 >= 21`.  168 is the correct bound -- 22 bytes is 176 bits, so bits
 * m..m+7 still end inside bit 175 exactly when m <= 168.  (An earlier comment
 * here said "m >= 176"; that was wrong, and the V1b handoff repeated it.  The
 * arithmetic was always right, only the comment was not.)
 *
 * What the guard returns is also the vendor's own answer, not a substitution.
 * The vendor -- GetPllVideoRegisterValue@0x00115f54, and the opposite-endian
 * WCGetFSCPllRegisterValue@0x0001d761 in the RHEL3 DDX -- loads Mval[q+1]
 * UNCONDITIONALLY (`ldub [o0+l0],o0` @0x00115f9c, no compare), so for m in
 * 169..175 it reads the byte after the table.  That byte is PLL6s2Nval[0] and
 * it is 0x00, as is Mval[21], in all three instances of the table
 * (PLL6s2Mval@0x001283ec, WC3PLL7sGMval@0x0012868c, WCPLL7sGMval@0x000632c0).
 * So the vendor's m_code for m = 168..175 is 0x00 too: it neither rejects nor
 * clamps.  Asserted in tests/check_wc_pll.c against an independent bit-level
 * transcription of the stream and its five following bytes.
 *
 * From m = 176 the window is wholly inside the N table and the vendor's value
 * is generally NOT zero -- a real divergence, deliberately not reproduced,
 * because only the auxiliary board solver WCGetFSCPLLValue@0x00116998 (m start
 * 200) can reach it and this header implements the video solver, whose m runs
 * 72..3.  A port of the auxiliary solver must reproduce the overrun exactly.
 */
static inline u32 wc_pll_m_code(u32 m)
{
	u32 q = m >> 3, r = m & 7;

	if (q + 1 >= sizeof(wc_pll_mval))
		return 0;	/* m >= 168; == the vendor's value up to m = 175 */
	return ((wc_pll_mval[q] >> r) | (wc_pll_mval[q + 1] << (8 - r))) & 0xff;
}

/* N: a 6-bit window at BIT offset n of a stream carrying 6 valid bits/byte. */
static inline u32 wc_pll_n_code(u32 n)
{
	u32 q, r;

	if (n == 1)
		return 0x3f;	/* special-cased at 0x00115fbc */
	q = n / 6;
	r = n % 6;
	if (q + 1 >= sizeof(wc_pll_nval))
		return 0;
	return ((wc_pll_nval[q] >> r) | (wc_pll_nval[q + 1] << (6 - r))) & 0x3f;
}

/* Control byte, range-selected by m (bands at 0x00116030..). */
static inline u32 wc_pll_ctrl(u32 m)
{
	if (m < 5)
		return wc_pll_ctrl_tbl[0];
	if (m < 17)
		return wc_pll_ctrl_tbl[1];
	if (m < 35)
		return wc_pll_ctrl_tbl[2];
	if (m < 71)
		return wc_pll_ctrl_tbl[3];
	return wc_pll_ctrl_tbl[4];
}

/*
 * GetPllVideoRegisterValue@0x00115f54.
 *   bit  31     : 1
 *   bits 30..24 : ctrl[m]
 *   bits 23..20 : Pval[p2]
 *   bits 19..16 : Pval[p1]
 *   bits 15..14 : 0 (n_code is masked & 0x3f)
 *   bits 13.. 8 : n_code(n)
 *   bits  7.. 0 : m_code(m)
 */
static inline u32 wc_pll_encode(u32 m, u32 n, u32 p1, u32 p2)
{
	return 0x80000000u | (wc_pll_ctrl(m) << 24) |
	       ((u32)wc_pll_pval[p2] << 20) | ((u32)wc_pll_pval[p1] << 16) |
	       (wc_pll_n_code(n) << 8) | wc_pll_m_code(m);
}

/* VCO floor, banded by m (0x00116200..0x0011623c). */
static inline u32 wc_pll_vco_floor(u32 m)
{
	if (m <= 34)
		return 400000u;
	if (m <= 50)
		return 604000u;
	return 700000u;
}

/*
 * jfb_calc_video_pll@0x001160dc, branch for branch.
 *
 * closest == 0 returns the FIRST candidate inside the tolerance band, which is
 * what jfb_load_sync_regs passes unless the mode carries timing flag 0x100.
 * Returns 0 on success, WC_PLL_EINVAL otherwise.
 *
 * Note the asymmetry the vendor actually has: the 350 MHz cap is tested on the
 * REQUEST, so with closest != 0 the achieved clock can exceed it (a request of
 * 350000 yields 351000).
 */
static inline int wc_pll_solve(u32 target_khz, int closest,
			       u32 *actual_khz_out, u32 *pll_word_out)
{
	u32 tol, best = 0, best_m = 0, best_n = 0, best_p1 = 0, best_p2 = 0;

	if (target_khz > WC_PLL_REQUEST_MAX_KHZ)
		return WC_PLL_EINVAL;

	for (tol = 4; tol <= 18; tol++) {
		u32 w = (target_khz * tol) / 1000;
		u32 lo = target_khz - w;
		u32 hi = target_khz + w;
		u32 n;

		for (n = 1; n < 65; n++) {
			u32 unit = WC_PLL_REF_KHZ / n;	/* truncating divide FIRST */
			u32 idx;

			if (unit < WC_PLL_UNIT_MIN)
				break;
			if (unit > WC_PLL_UNIT_MAX)
				continue;

			for (idx = 0; idx < 30; idx++) {
				u32 p1 = wc_pll_p1p2[idx] & 0xf;
				u32 p2 = (wc_pll_p1p2[idx] & 0xf0) >> 4;
				u32 num = WC_PLL_REF_KHZ * 72;
				u32 m;

				for (m = 72; m > 2; m--, num -= WC_PLL_REF_KHZ) {
					u32 vco = unit * m;
					u32 cand, d, bd;

					if (vco > WC_PLL_VCO_MAX)
						continue;
					if (vco < wc_pll_vco_floor(m))
						break;
					cand = num / (n * p1 * p2);
					if (cand > hi)
						continue;
					if (cand < lo)
						break;
					if (!closest) {
						*actual_khz_out = cand;
						*pll_word_out =
							wc_pll_encode(m, n, p1, p2);
						return 0;
					}
					d = cand > target_khz ? cand - target_khz
							      : target_khz - cand;
					bd = best > target_khz ? best - target_khz
							       : target_khz - best;
					if (best == 0 || d < bd) {
						best = cand;
						best_m = m; best_n = n;
						best_p1 = p1; best_p2 = p2;
					}
				}
			}
		}
	}
	if (closest && best != 0) {
		*actual_khz_out = best;
		*pll_word_out = wc_pll_encode(best_m, best_n, best_p1, best_p2);
		return 0;
	}
	return WC_PLL_EINVAL;
}

/*
 * Recover (m, n, p1, p2) from a word read off the hardware.  There is no vendor
 * decoder -- this exists so a live register can be checked against the model,
 * which is how the encoding was validated on 2026-08-29.  Exhaustive search over
 * the reachable domain; returns 1 and fills the outputs on a unique hit.
 */
static inline int wc_pll_decode(u32 word, u32 *m_out, u32 *n_out,
				u32 *p1_out, u32 *p2_out, u32 *khz_out)
{
	u32 idx, n, m, hits = 0;

	for (idx = 0; idx < 30; idx++) {
		u32 p1 = wc_pll_p1p2[idx] & 0xf;
		u32 p2 = (wc_pll_p1p2[idx] & 0xf0) >> 4;

		for (n = 1; n < 65; n++) {
			for (m = 3; m <= 72; m++) {
				if (wc_pll_encode(m, n, p1, p2) != word)
					continue;
				if (++hits == 1) {
					*m_out = m; *n_out = n;
					*p1_out = p1; *p2_out = p2;
					*khz_out = WC_PLL_REF_KHZ * m /
						   (n * p1 * p2);
				}
			}
		}
	}
	return hits == 1;
}

#endif /* WILDCAT_PLL_H */
