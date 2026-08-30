/* SPDX-License-Identifier: MIT */
/*
 * wildcat_cougar_regs.h — the Cougar register map, and the command-stream
 * words that load it, as constants.
 *
 * ONE source of truth for two things this tree previously carried only as bare
 * hexadecimal literals scattered across a kernel module, a portable client
 * emitter and a Mesa Gallium driver:
 *
 *   1. every Cougar register offset the vendor's own kernel driver names, and
 *   2. the formula that turns an offset into the command word that loads it.
 *
 * ---------------------------------------------------------------------------
 * Provenance of the names
 * ---------------------------------------------------------------------------
 * The CG_* enum below is transcribed VERBATIM from WCReadProcCougarReg@0x293cc
 * in /clean/rhel3_wildcat_kernel_driver (the RHEL3 wildcat_driver.o), which is
 * the vendor's own /proc register dump: each line reads one register and prints
 * a short name for it.  Those printf format strings are the strongest naming
 * evidence in the project, so they win over the earlier DDX-side long names
 * (kept in findings/registers.md for readability).
 *
 * The dump is NOT a superset of the register file: CG_PALETTE_INDEX/DATA
 * (0x202f/0x2030), CG_DOG_TRACK_TIMING (0x2033) and the two multisample link
 * banks (0x2018/0x2019) are used by real code but never dumped.  Offsets the
 * dump does not name stay NUMERIC here — see the "holes" comments.  Do not
 * invent a name for one.
 *
 * ---------------------------------------------------------------------------
 * THREE ORIGINAL-DRIVER BUGS in that dump.  Faithfully reproduced, never
 * "fixed" — the transcription is evidence, not code we own.
 * ---------------------------------------------------------------------------
 *   1. CG_TXTS (0x208f) is read and printed TWICE: once in sequence between
 *      CG_DEPTHFACTOR and CG_TXTT, and again between CG_TXTR and CG_TXTQ where
 *      nothing should be.  0x208e is skipped by the dump entirely.
 *   2. The line labelled CG_DSKTPCLP0HIGH READS 0x208b (= CG_ZOOMY) instead of
 *      the 0x20cb its position demands (0x20ca is CG_DSKTPCLP0LOW and
 *      0x20cc/0x20cd are the pair-1 LOW/HIGH).  0x20cb is therefore named by
 *      SEQUENCE, not by the dump, and is spelled numerically below.
 *   3. CG_FOGCLR on 0x2093 is a mislabel: that register is the 2D FOREGROUND
 *      colour.  The working hardware fog path sends the fog colour to
 *      0x20b2 CG_FOGCTRL's group (0x63000004, wildcat_3d_client.h) and the ramp
 *      through opcode 0x68, and never emits a bank-0x61 bit 19 at all; our own
 *      2D solid fill loads 0x2093 with a foreground colour and renders
 *      correctly (wc_fill_jfb, wildcat_regs.h), which is also what the DDX
 *      long-name table calls it (CG_PCI_FG_COLOR).  The verbatim name is kept;
 *      CG_PCI_FG_COLOR is defined as its alias for code that means foreground.
 *      findings/phase8_go_wild/enablement/00_COMMON.md section 3.2.
 *
 * A fourth, purely cosmetic vendor typo: the CG_TXTMAP1BASEADD line's format
 * string is missing its colon ("CG_TXTMAP1BASEADD          0x%08x").
 *
 * ---------------------------------------------------------------------------
 * The command-stream register map — 00_COMMON.md section 2, verbatim
 * ---------------------------------------------------------------------------
 * Four banks, each a window of 24 consecutive Cougar registers.  Command word =
 * `opcode << 24 | 1 << (offset - base)`; word count = `popcount(mask) + 1`;
 * payloads follow in **ascending register order**.
 *
 *   | Opcode | Name                          | Window          |
 *   |--------|-------------------------------|-----------------|
 *   | 0x61   | LoadRasterizationRegisters    | 0x2080-0x2097   |
 *   | 0x62   | LoadTextureRegisters          | 0x2098-0x20af   |
 *   | 0x63   | LoadFragmentRegisters         | 0x20b0-0x20c7   |
 *   | 0x64   | LoadFragmentSystemRegisters   | 0x20c8-0x20df   |
 *
 * The six indexed LUT ports 0x20e4-0x20ef are **not** in any bank; they are
 * loaded by fixed-length bulk opcodes: 0x65 colour table (0x101 words), 0x66
 * colour matrix (0x15), 0x67 polygon stipple (0x21), 0x68 fog table (0x21),
 * 0x6a jitter offsets (0x81).  CG_JTRSHFLTBLINDX/DATA 0x20ee/0x20ef has **no
 * known opcode** — an honest gap.
 *
 * Opcode names are confirmed on a third binary: `/solaris9/ddxSUNWjfb.so.1`
 * carries a tracer string table at 0x69f08-0x6a014 (LoadRasterizationRegisters,
 * LoadFragmentSystemRegisters(0x%X), LoadPolygonStipple, LoadFogTable,
 * LoadJitterOffsetTable, LoadFastClearGradiengRegs — vendor typo included).
 * (Re-verified 2026-08-22 at file offsets 0x4ecb8-0x4ed90 of `solaris/
 * ddxSUNWjfb.so.1`; the table is contiguous and its order does NOT encode the
 * opcode numbers, which come from process_cougar's validator table instead.)
 *
 * **The bank->offset map is DERIVED, not read from a name table.**  No binary
 * prints a bank word next to a register name.  The WC_CG_CONFIRMATIONS block at
 * the bottom of this file is the evidence: every word this tree actually emits,
 * asserted equal to its decode through the formula, so a wrong base or a wrong
 * width is a build failure rather than a silent behaviour change.  The dump
 * holes 0x2097, 0x20ab-0x20ad, 0x20c1-0x20c7 and 0x20dc-0x20df are unnamed and
 * stay numeric.
 *
 * ---------------------------------------------------------------------------
 * Safety
 * ---------------------------------------------------------------------------
 * MMIO reads of undocumented BAR1 holes are NOT benign on sparc64: a stray
 * read loop caused a fatal Cheetah deferred bus error.  Byte offset =
 * word offset * 4 (WC_CG_BYTE below); the Cougar block starts at word 0x2010 =
 * byte 0x8040.  Restrict live reads to proven offsets, and NEVER WRITE
 * CG_FRMBUFMEMCTRL, CG_RFRSHCTRL, CG_BUSPLLCTRL, CG_TXTPLLCTRL or
 * CG_FRMBUFPLLCTRL — they are board-header clock/DRAM values.
 *
 * NOTE: keep this file byte-identical to the copy vendored into Mesa at
 * mesa/src/gallium/drivers/wildcat/wildcat_cougar_regs.h; `make oracle`
 * compares them.
 */
#ifndef _WILDCAT_COUGAR_REGS_H_
#define _WILDCAT_COUGAR_REGS_H_

#ifdef __KERNEL__
#include <linux/build_bug.h>	/* static_assert() */
#else
#include <assert.h>		/* static_assert(), C11 */
#endif

/* Register BAR (fn0 BAR1) byte offset of a Cougar word index. */
#define WC_CG_BYTE(off)		((unsigned int)(off) * 4u)

/*
 * ---------------------------------------------------------------------------
 * The registers, in WCReadProcCougarReg's own dump order.
 * ---------------------------------------------------------------------------
 */
enum wc_cougar_reg {
	/* ---- "PCI System Management Registers" (display / CRTC block) ---- */
	CG_GSR			= 0x2010,	/* graphics subsystem routing */
	CG_CSR			= 0x2011,
	CG_LAST_VALID_HEADER	= 0x2012,	/* last header the Cougar accepted */
	/* 0x2013 = request-FIFO read port (WCReadProcStatus, not this dump) */
	CG_FRMLN		= 0x2014,
	CG_FRMLNINT		= 0x2015,
	CG_GCFG			= 0x2016,
	CG_RSLVRCTRL		= 0x2017,
	/* 0x2018/0x2019 = multisample even/odd link banks: used, never dumped */
	CG_DSPCLPLOWPOS		= 0x201a,
	CG_DSPCLPHIGHPOS	= 0x201b,
	CG_DADSKTPSIZE		= 0x201c,
	CG_DACFG		= 0x201d,
	CG_IMGBUFBASE0		= 0x201e,
	CG_IMGBUFBASE1		= 0x201f,
	CG_OVRLYBUFBASE0	= 0x2020,
	CG_OVRLYBUFBASE1	= 0x2021,
	CG_DEPTHBUFBASE		= 0x2022,
	CG_STENBUFBASE		= 0x2023,
	CG_FRMBUFINVLDBASE	= 0x2024,
	CG_TXTPRECTRL		= 0x2025,
	CG_TXTMEMCTRL		= 0x2026,
	CG_CLRMODECTRL0		= 0x2027,
	CG_CLRMODECTRL1		= 0x2028,
	CG_CLRMODECTRL2		= 0x2029,
	CG_CLRMODECTRL3		= 0x202a,
	CG_CURSORCTRL		= 0x202b,
	CG_CURSORPOS		= 0x202c,
	/* 0x202d-0x2030, 0x2033 = cursor shape/palette, CLUT, dog-track: used,
	 * never dumped (see findings/registers.md) */
	CG_RAMDACCTRL		= 0x2031,
	CG_MISRSTAT		= 0x2032,
	CG_PIXELFIFODACTRL	= 0x2034,
	CG_PIXELFIFOCTRL	= 0x2035,
	CG_FRMBUFMEMCTRL	= 0x2036,	/* NEVER WRITE: DDR timing */
	CG_EXTEVENTCTRL		= 0x2038,
	CG_DPMSCTRL		= 0x2039,
	CG_RFRSHCTRL		= 0x203a,	/* NEVER WRITE: DRAM refresh */
	CG_VTGCTRL		= 0x203b,
	CG_VIDPLLCTRL		= 0x203c,
	CG_VIDCLKCTRL		= 0x203d,
	CG_HORZBLANK		= 0x203e,
	CG_HORZSYNC		= 0x203f,
	CG_HORZSHFTEN		= 0x2040,
	CG_VERTBLANKP0		= 0x2041,
	CG_VERTBLANKP1		= 0x2042,
	CG_VERTBLANKP2		= 0x2043,
	CG_VERTBLANKP3		= 0x2044,
	CG_VERTBLANKP4		= 0x2045,
	CG_VERTBLANKP5		= 0x2046,
	CG_VERTSYNCP0		= 0x2047,
	CG_VERTSYNCP1		= 0x2048,
	CG_VERTSYNCP2		= 0x2049,
	CG_VERTSYNCP3		= 0x204a,
	CG_VERTSYNCP4		= 0x204b,
	CG_VERTSYNCP5		= 0x204c,
	CG_MVDCTRL		= 0x204d,
	CG_MVPIXELALGNCTRL	= 0x204e,
	CG_MVPIXELALGNDLY	= 0x204f,
	CG_BUSPLLCTRL		= 0x2050,	/* NEVER WRITE: bus PLL */
	CG_TXTPLLCTRL		= 0x2051,	/* NEVER WRITE: texture PLL */
	CG_FRMBUFPLLCTRL	= 0x2052,	/* NEVER WRITE: framebuffer PLL */
	CG_MVDRAWSTAT		= 0x2059,

	/* ---- "PCI Graphics Pipeline Registers" ---- */

	/* bank 0x61 LoadRasterizationRegisters, 0x2080-0x2097 */
	CG_GCR			= 0x2080,	/* bit 0 — geometry mode */
	CG_VPXOFF		= 0x2081,
	CG_VPYOFF		= 0x2082,
	CG_PTCTRL		= 0x2083,
	CG_LNCTRL		= 0x2084,
	CG_LNSTPAT		= 0x2085,
	CG_LNSMTHFILTER		= 0x2086,
	CG_PLYGNCTRL		= 0x2087,
	CG_USRCLRIMGCLMPLOW	= 0x2088,
	CG_USRCLRIMGCLMPHIGH	= 0x2089,
	CG_ZOOMX		= 0x208a,
	CG_ZOOMY		= 0x208b,	/* also the target of dump bug 2 */
	CG_DEPTH		= 0x208c,
	CG_DEPTHFACTOR		= 0x208d,
	/* 0x208e: skipped by the dump (bug 1). The DDX long-name table calls it
	 * CG_PCI_DEPTH_BIAS; unproved here, so it stays numeric. */
	CG_TXTS			= 0x208f,	/* printed twice — dump bug 1 */
	CG_TXTT			= 0x2090,
	CG_TXTR			= 0x2091,
	CG_TXTQ			= 0x2092,
	CG_FOGCLR		= 0x2093,	/* MISLABEL — dump bug 3, see above */
	CG_BGCLR		= 0x2094,
	CG_SPECCLR		= 0x2095,
	CG_FOGFACTOR		= 0x2096,
	/* 0x2097: hole, unnamed. Do NOT confuse the bank word for it with
	 * 0x61c00000, which our vertex emitters use as the PRIMITIVE
	 * TERMINATOR inside a Tomcat geometry stream, where the geometry
	 * microcode consumes it and the Cougar bank decoder never sees it. */

	/* bank 0x62 LoadTextureRegisters, 0x2098-0x20af */
	CG_TXTCFG		= 0x2098,	/* target mode + filters */
	/*
	 * ⚠ MISLABELLED BY THE NAME TABLE -- do not use this name for a border
	 * colour.  0x2099 takes the packed size/format/wrap word (the vendors'
	 * own dwTextureAddressMode / dwAddressMode); the GL border colour is at
	 * 0x20ad.  Proved from three producers in two independent vendor code
	 * bases -- see WC_CG_TEX_SAMPLER_GROUP below.  The verbatim name is kept
	 * because it is what both dump functions print, and both are wrong here:
	 * they are ONE source, not two.  They share the 0x208b copy-paste bug
	 * (dump bug 2): WCDumpRegs@0x1f0d9 in the DDX reads byte 0x822c twice,
	 * exactly as WCReadProcCougarReg reads word 0x208b twice.
	 */
	CG_TXTBDRCLR		= 0x2099,	/* NOT the border colour */
	CG_TXTLODCLMP		= 0x209a,
	CG_TXTMAP0BASEADD	= 0x209b,
	CG_TXTMAP1BASEADD	= 0x209c,
	CG_TXTMAP2BASEADD	= 0x209d,
	CG_TXTMAP3BASEADD	= 0x209e,
	CG_TXTMAP4BASEADD	= 0x209f,
	CG_TXTMAP5BASEADD	= 0x20a0,
	CG_TXTMAP6BASEADD	= 0x20a1,
	CG_TXTMAP7BASEADD	= 0x20a2,
	CG_TXTMAP8BASEADD	= 0x20a3,
	CG_TXTMAP9BASEADD	= 0x20a4,
	CG_TXTMAP10BASEADD	= 0x20a5,
	CG_TXTMAP11BASEADD	= 0x20a6,
	CG_TXTMAP12BASEADD	= 0x20a7,
	CG_TXTMAP13BASEADD	= 0x20a8,
	CG_TXTMAP14BASEADD	= 0x20a9,
	CG_TXTMAP15BASEADD	= 0x20aa,
	/*
	 * 0x20ab-0x20ad: holes -- neither dump names them, so they stay numeric.
	 * Their FUNCTION is proved by producer (see WC_CG_TEX_SAMPLER_GROUP):
	 *   0x20ab = texture colour key
	 *   0x20ac = misc control (the SGIS texture colour mask)
	 *   0x20ad = the GL border colour, packed RGBA8
	 * A proved function is not a vendor name; do not invent CG_* spellings.
	 */
	CG_TXTSETUPPTR		= 0x20ae,
	CG_TXTSETUPCTRL		= 0x20af,

	/* bank 0x63 LoadFragmentRegisters, 0x20b0-0x20c7 */
	CG_TXTENV		= 0x20b0,
	CG_TXTENVBLNDCLR	= 0x20b1,
	CG_FOGCTRL		= 0x20b2,
	CG_SCISSORLOW		= 0x20b3,
	CG_SCISSORHIGH		= 0x20b4,
	CG_CLRTST1CTRL		= 0x20b5,
	CG_CLRTST2CTRL		= 0x20b6,
	CG_ADTSTCTRL		= 0x20b7,
	CG_STENCTRL		= 0x20b8,
	CG_STEN			= 0x20b9,
	CG_BLNDCTRL		= 0x20ba,
	CG_BLNDCNSTCLR		= 0x20bb,
	CG_BLNDREF		= 0x20bc,
	CG_BLNDMASK		= 0x20bd,
	CG_DLCTRL		= 0x20be,	/* dither / logic op */
	CG_IMGWRTMASK		= 0x20bf,
	CG_MSCTRL		= 0x20c0,
	/* 0x20c1-0x20c7: holes, unnamed. 0x20c7 (bit 23) IS driven — it is the
	 * 0x63800000 flush trailer both vendors emit. */

	/* bank 0x64 LoadFragmentSystemRegisters, 0x20c8-0x20df */
	CG_WNDORG		= 0x20c8,
	CG_DSKTPCLPCTRL		= 0x20c9,
	CG_DSKTPCLP0LOW		= 0x20ca,
	/* 0x20cb = desktop clip 0 HIGH by SEQUENCE; the dump's line for it reads
	 * 0x208b instead (bug 2), so this offset has no verbatim name. */
	CG_DSKTPCLP1LOW		= 0x20cc,
	CG_DSKTPCLP1HIGH	= 0x20cd,
	CG_DSKTPCLP2LOW		= 0x20ce,
	CG_DSKTPCLP2HIGH	= 0x20cf,
	CG_MSKCTRL		= 0x20d0,
	CG_PLSCTRL		= 0x20d1,
	CG_ACCUMBUFBASE		= 0x20d2,
	CG_PIXELBUFWRTBASE	= 0x20d3,
	CG_MSBUFRDBASE		= 0x20d4,
	CG_MSBUFWRTBASE		= 0x20d5,
	CG_FASTCLREN		= 0x20d6,
	CG_FASTCLRIMGEN		= 0x20d7,
	CG_FASTCLRIMG		= 0x20d8,
	CG_FASTCLRDEPTH		= 0x20d9,
	CG_FASTCLRSTEN		= 0x20da,
	CG_PIXELBUFRDBASE	= 0x20db,
	/* 0x20dc-0x20df: holes, unnamed */

	/* ---- indexed LUT ports: NOT in any bank window (bulk opcodes) ---- */
	CG_PIPECLRTBLINDX	= 0x20e4,
	CG_PIPECLRTBLDATA	= 0x20e5,
	CG_CLRMTRXINDX		= 0x20e6,
	CG_CLRMTRXDATA		= 0x20e7,
	CG_PLGNSTPINDX		= 0x20e8,
	CG_PLGNSTPDATA		= 0x20e9,
	CG_FOGTBLINDX		= 0x20ea,
	CG_FOGTBLDATA		= 0x20eb,
	CG_JTROFFTBLINDX	= 0x20ec,
	CG_JTROFFTBLDATA	= 0x20ed,
	CG_JTRSHFLTBLINDX	= 0x20ee,
	CG_JTRSHFLTBLDATA	= 0x20ef,
};

/*
 * Correction 3's honest name for 0x2093: the DDX long-name table's
 * CG_PCI_FG_COLOR (findings/registers.md).  Same register as CG_FOGCLR, which
 * is kept only because it is what the kernel dump prints.  2D code that loads a
 * foreground colour should say so.
 */
#define CG_PCI_FG_COLOR		CG_FOGCLR	/* 0x2093 */

/*
 * ---------------------------------------------------------------------------
 * The four bank windows and the load-word formula
 * ---------------------------------------------------------------------------
 * WC_CG_LOAD's `op` is spelled as the literal opcode (0x61 .. 0x64) so that it
 * both shifts into the word and pastes the matching window base — one token,
 * no way to name a bank and a base that disagree.
 */
#define WC_CG_BANK_WIDTH	24u

#define WC_CG_BANK_0x61_BASE	0x2080u	/* LoadRasterizationRegisters */
#define WC_CG_BANK_0x62_BASE	0x2098u	/* LoadTextureRegisters */
#define WC_CG_BANK_0x63_BASE	0x20b0u	/* LoadFragmentRegisters */
#define WC_CG_BANK_0x64_BASE	0x20c8u	/* LoadFragmentSystemRegisters */

/* Just the opcode byte, for a word whose mask is built at run time. */
#define WC_CG_OPCODE_MASK	0xff000000u
#define WC_CG_OPCODE(op)	((unsigned int)(op) << 24)

/* The command word that loads ONE register out of bank `op`. */
#define WC_CG_LOAD(op, off) \
	(WC_CG_OPCODE(op) | (1u << ((unsigned int)(off) - WC_CG_BANK_##op##_BASE)))

/* ...and one that loads an inclusive RUN of registers, `first` through `last`
 * (payloads still follow in ascending register order). */
#define WC_CG_LOAD_RANGE(op, first, last) \
	(WC_CG_OPCODE(op) | \
	 ((2u << ((unsigned int)(last) - WC_CG_BANK_##op##_BASE)) - \
	  (1u << ((unsigned int)(first) - WC_CG_BANK_##op##_BASE))))

/* Word count of a bank load = popcount(mask) + 1 (the header itself). */

/* Each window is exactly 24 registers wide... */
static_assert(WC_CG_BANK_0x62_BASE - WC_CG_BANK_0x61_BASE == WC_CG_BANK_WIDTH,
	      "bank 0x61 window is not 24 registers wide");
static_assert(WC_CG_BANK_0x63_BASE - WC_CG_BANK_0x62_BASE == WC_CG_BANK_WIDTH,
	      "bank 0x62 window is not 24 registers wide");
static_assert(WC_CG_BANK_0x64_BASE - WC_CG_BANK_0x63_BASE == WC_CG_BANK_WIDTH,
	      "bank 0x63 window is not 24 registers wide");
/* ...and the four of them tile 0x2080-0x20df with no gap and no overlap. */
static_assert(WC_CG_BANK_0x61_BASE == 0x2080u,
	      "the bank windows do not start at 0x2080");
static_assert(WC_CG_BANK_0x64_BASE + WC_CG_BANK_WIDTH == 0x20e0u,
	      "the bank windows do not end at 0x20df");
/* The LUT ports sit above the last window, which is why they need their own
 * bulk opcodes rather than a bank bit. */
static_assert(CG_PIPECLRTBLINDX >= WC_CG_BANK_0x64_BASE + WC_CG_BANK_WIDTH,
	      "an indexed LUT port fell inside a bank window");

/*
 * ---------------------------------------------------------------------------
 * The bulk table opcodes and their FIXED payload lengths
 * ---------------------------------------------------------------------------
 * Each is `opcode << 24` with a zero mask and exactly WC_CG_LEN_* payload
 * words; there is no per-register bit.  Lengths are process_cougar's validator
 * table (findings/phase8_go_wild/unused_cougar_registers_2026-08-21.md 1(c)).
 */
#define WC_CG_OP_LOAD_PIPELINE_COLOR_TABLE	0x65	/* CG_PIPECLRTBLINDX/DATA */
#define WC_CG_OP_LOAD_COLOR_MATRIX		0x66	/* CG_CLRMTRXINDX/DATA */
#define WC_CG_OP_LOAD_POLYGON_STIPPLE		0x67	/* CG_PLGNSTPINDX/DATA */
#define WC_CG_OP_LOAD_FOG_TABLE			0x68	/* CG_FOGTBLINDX/DATA */
#define WC_CG_OP_LOAD_JITTER_OFFSET_TABLE	0x6a	/* CG_JTROFFTBLINDX/DATA */

#define WC_CG_LEN_PIPELINE_COLOR_TABLE		0x101u
#define WC_CG_LEN_COLOR_MATRIX			0x15u
#define WC_CG_LEN_POLYGON_STIPPLE		0x21u
#define WC_CG_LEN_FOG_TABLE			0x21u
#define WC_CG_LEN_JITTER_OFFSET_TABLE		0x81u

/*
 * The stipple field of CG_PLYGNCTRL (0x2087), split by the DDX's own use of the
 * SAME register for X's 8x8 monochrome pattern fill: bit 30 enables the unit,
 * bits [14:10] are the X index mask and bits [19:15] the Y index mask, both
 * `size - 1`.  Bits [4:0] / [9:5] are the X / Y pattern phase
 * (WCSubsequentMono8x8PatternFillRect@0001612a ORs `paty << 5 | patx`, both
 * taken from XAA's negated pattern origin); GL leaves them zero.
 * findings/phase8_go_wild/A1_polygon_stipple_done_2026-08-22.md.
 */
#define WC_CG_PLYGNCTRL_STIPPLE_ENABLE		0x40000000u
#define WC_CG_PLYGNCTRL_STIPPLE_XMASK(n)	(((n) - 1u) << 10)
#define WC_CG_PLYGNCTRL_STIPPLE_YMASK(n)	(((n) - 1u) << 15)

/* CG_JTRSHFLTBLINDX/DATA (0x20ee/0x20ef) has NO known opcode: 0x69, 0x6b and
 * 0x6c are all absent from process_cougar's table.  An honest gap — either the
 * port is MMIO-only or there is an opcode we have not seen. */

/*
 * ---------------------------------------------------------------------------
 * Two captured texture header words
 * ---------------------------------------------------------------------------
 * Both decode cleanly through the formula, and both have a payload/name
 * tension the audit has not resolved.  They are spelled through WC_CG_LOAD
 * here, once, so the decode is visible and asserted — and named, so no use site
 * has to restate an unproved reading.
 */

/*
 * The six-register sampler group every texture record loads.  Bits 0-2 and
 * 19-21 of bank 0x62, so payloads ascending land as
 *
 *   0x2098 <- target mode + min/mag filter + LOD base
 *   0x2099 <- the packed size/format/wrap word
 *   0x209a <- the LOD clamp                        (CG_TXTLODCLMP, confirmed)
 *   0x20ab <- colour key
 *   0x20ac <- misc control (the SGIS texture colour mask)
 *   0x20ad <- the GL border colour, packed RGBA8
 *
 * RESOLVED 2026-08-22, and the answer is that the name table is wrong at 0x2099
 * -- see the CG_TXTBDRCLR entry in the enum above.  Three producers, from two
 * independent vendor code bases, all agree:
 *
 *   1. RHEL3 kernel C3FillTextureFrame@0x00026220 emits exactly this word, then
 *      ICDTextureLoad fields in wire order setupControl(+60), configuration(+48),
 *      lodClamp(+56), colorKey(+64), miscControl(+68), borderColor(+52) --
 *      deliberately NOT struct order, so the offsets pin the mapping.  The DRI
 *      fills +48 from dwTextureAddressMode (log2 extents | wrap S/T/R/Q |
 *      hardware format | hasBorder<<31, built in __CGValidateTexture@0x001005f8)
 *      and +52 from dwTextureBorderColor (aBorderColor[0..3] each scaled by 255
 *      and packed into bytes 0/8/16/24 -- glTexParameterfv of
 *      GL_TEXTURE_BORDER_COLOR).  An extents word cannot be a colour, and a
 *      packed RGBA8 cannot be an extents word.
 *   2. Solaris ogl_ifb_bind_texture_obj@0x001378c4 emits `0x6227ffff` (bits 0-18
 *      and 21; 20 payloads = 3 sampler + 16 map bases + 1) with dwAddressMode as
 *      the SECOND payload and dwBorderColor as the TWENTIETH -- bit 21.
 *   3. The same function's cube arm emits `0x622001ff` (bits 0-8 and 21; 10
 *      payloads) with dwBorderColor again LAST -- bit 21.
 *
 * Two drivers, three masks, one answer: bit 1 = 0x2099 is the size/format/wrap
 * register, and bit 21 = 0x20ad is the border colour.
 */
#define WC_CG_TEX_SAMPLER_GROUP \
	(WC_CG_LOAD_RANGE(0x62, CG_TXTCFG, CG_TXTLODCLMP) | \
	 WC_CG_LOAD_RANGE(0x62, 0x20ab, 0x20ad))

/*
 * The six-face cube address header.  Bits 3,7,11,15,19,23 of bank 0x62 -- which,
 * through the map, is CG_TXTMAP0/4/8/12BASEADD and then the COLOUR KEY (0x20ab)
 * and CG_TXTSETUPCTRL (0x20af).  Two of the six face addresses therefore do not
 * land on map base registers at all.
 *
 * ⚠ SUSPECTED WRONG, and it is NOT a Solaris capture -- that attribution (here
 * and in findings/profile/mipmap_lod_re_2026-08-19.md) is a misreading.  The
 * trace it came from is our OWN driver's WILDCAT_DUMP_STREAM output, and a scan
 * of all three Solaris GL drivers finds no `sethi` that builds this word.  Both
 * vendors put the six faces at CONSECUTIVE map slots 0..5:
 *   RHEL3   __CGValidateTexture cube arm -> frame mask 0x3f -> 0x620001f8
 *   Solaris ogl_ifb_bind_texture_obj cube arm -> 0x622001ff
 * Left BYTE-IDENTICAL for now on purpose: changing it is a behaviour change and
 * belongs to its own brief with its own hardware gate, not to the register-map
 * batch.  See findings/phase8_go_wild/enablement/D2_cubemap_face_slots.md.
 */
#define WC_CG_TEX_CUBE_ADDR_HEADER \
	(WC_CG_LOAD(0x62, CG_TXTMAP0BASEADD) | \
	 WC_CG_LOAD(0x62, CG_TXTMAP4BASEADD) | \
	 WC_CG_LOAD(0x62, CG_TXTMAP8BASEADD) | \
	 WC_CG_LOAD(0x62, CG_TXTMAP12BASEADD) | \
	 WC_CG_LOAD(0x62, 0x20ab) | \
	 WC_CG_LOAD(0x62, CG_TXTSETUPCTRL))

/*
 * ---------------------------------------------------------------------------
 * Three composite words of the 2D / KMS path
 * ---------------------------------------------------------------------------
 * Named for the same reason as the texture pair above: they are multi-register
 * groups the DDX sends verbatim, they recur, and an inline OR-chain of six
 * terms inside a writel() argument list reads worse than the word it replaces.
 * The definitions ARE the decode; the assertions below pin them.
 */

/* Fragment group of the 2D ROP fill / blit: alpha+depth test control, then the
 * run CG_DLCTRL (ternary ROP), CG_IMGWRTMASK (planemask), CG_MSCTRL. */
#define WC_CG_2D_FRAGMENT_GROUP \
	(WC_CG_LOAD(0x63, CG_ADTSTCTRL) | \
	 WC_CG_LOAD_RANGE(0x63, CG_DLCTRL, CG_MSCTRL))

/* The same group as the machine-state packet sends it: plus CG_STEN. */
#define WC_CG_2D_FRAGMENT_GROUP_STEN \
	(WC_CG_2D_FRAGMENT_GROUP | WC_CG_LOAD(0x63, CG_STEN))

/* Fragment-system group of the 2D packets: window origin + desktop-clip enable,
 * then mask control + plane-set (colour) mode. */
#define WC_CG_2D_WINDOW_GROUP \
	(WC_CG_LOAD_RANGE(0x64, CG_WNDORG, CG_DSKTPCLPCTRL) | \
	 WC_CG_LOAD_RANGE(0x64, CG_MSKCTRL, CG_PLSCTRL))

/*
 * ---------------------------------------------------------------------------
 * WC_CG_CONFIRMATIONS — the derived map's evidence, as build-time assertions
 * ---------------------------------------------------------------------------
 * Every bank word this tree emits, asserted equal to its decode.  Each line is
 * a producer whose payload meaning is independently proved, so a line that
 * holds is a confirmation of the window base it decodes through; a line that
 * fails is a wrong base or a wrong width caught at compile time instead of on
 * silicon.  Ordered by bank.
 */

/* bank 0x61 */
static_assert(WC_CG_LOAD(0x61, CG_GCR) == 0x61000001u,
	      "0x61000001 = geometry mode (CG_GCR)");
static_assert(WC_CG_LOAD_RANGE(0x61, CG_VPXOFF, CG_VPYOFF) == 0x61000006u,
	      "0x61000006 = viewport X/Y offset");
static_assert(WC_CG_LOAD(0x61, CG_PTCTRL) == 0x61000008u,
	      "0x61000008 = point size (CG_PTCTRL)");
static_assert(WC_CG_LOAD_RANGE(0x61, CG_LNCTRL, CG_LNSTPAT) == 0x61000030u,
	      "0x61000030 = line raster mode + stipple pattern");
static_assert(WC_CG_LOAD(0x61, CG_LNSMTHFILTER) == 0x61000040u,
	      "0x61000040 = AA-line quality (CG_LNSMTHFILTER)");
static_assert(WC_CG_LOAD(0x61, CG_PLYGNCTRL) == 0x61000080u,
	      "0x61000080 = polygon raster mode (CG_PLYGNCTRL)");
static_assert(WC_CG_LOAD_RANGE(0x61, CG_DEPTHFACTOR, 0x208e) == 0x61006000u,
	      "0x61006000 = polygon-offset factor + units");
/*
 * The two independently observed stipple words, decoded through one field
 * split.  GL's 32x32 is what __C3ValidateRasterizationRegisters@001032c4 ORs
 * into register 7; the DDX's 8x8 is wcSetPolygonStippling@00017fc3's constant.
 * The masks are the only difference between them, which is the evidence.
 */
static_assert((WC_CG_PLYGNCTRL_STIPPLE_ENABLE |
	       WC_CG_PLYGNCTRL_STIPPLE_XMASK(32) |
	       WC_CG_PLYGNCTRL_STIPPLE_YMASK(32)) == 0x400ffc00u,
	      "0x400ffc00 = the GL 32x32 polygon stipple field of 0x61000080");
static_assert((WC_CG_PLYGNCTRL_STIPPLE_ENABLE |
	       WC_CG_PLYGNCTRL_STIPPLE_XMASK(8) |
	       WC_CG_PLYGNCTRL_STIPPLE_YMASK(8)) == 0x40039c00u,
	      "0x40039c00 = the DDX 8x8 mono-pattern field of 0x61000080");
static_assert((WC_CG_OP_LOAD_POLYGON_STIPPLE << 24) == 0x67000000u,
	      "0x67000000 = LoadPolygonStipple, header + 32 mask words");
static_assert(WC_CG_LOAD(0x61, CG_PCI_FG_COLOR) == 0x61080000u,
	      "0x61080000 = 2D foreground colour (0x2093)");
static_assert((WC_CG_LOAD(0x61, CG_DEPTH) |
	       WC_CG_LOAD(0x61, CG_PCI_FG_COLOR)) == 0x61081000u,
	      "0x61081000 = fast-clear constant depth + foreground");
static_assert((WC_CG_LOAD(0x61, CG_GCR) | WC_CG_LOAD(0x61, CG_DEPTH) |
	       WC_CG_LOAD(0x61, CG_PCI_FG_COLOR)) == 0x61081001u,
	      "0x61081001 = the bootstrap's geometry mode + depth + foreground");
static_assert((WC_CG_LOAD_RANGE(0x61, CG_GCR, CG_PLYGNCTRL) |
	       WC_CG_LOAD_RANGE(0x61, CG_DEPTHFACTOR, 0x208e) |
	       WC_CG_LOAD(0x61, CG_TXTQ)) == 0x610460ffu,
	      "0x610460ff = the DDX raster template");
static_assert(WC_CG_LOAD_RANGE(0x61, CG_GCR, CG_FOGFACTOR) == 0x617fffffu,
	      "0x617fffff = the bootstrap's whole-bank raster load");

/* bank 0x62 */
static_assert(WC_CG_LOAD(0x62, CG_TXTMAP0BASEADD) == 0x62000008u,
	      "0x62000008 = one texture map base, slot 0");
static_assert((WC_CG_LOAD_RANGE(0x62, CG_TXTCFG, CG_TXTBDRCLR) |
	       WC_CG_LOAD(0x62, CG_TXTMAP0BASEADD)) == 0x6200000bu,
	      "0x6200000b = texture cfg + border colour + map base");
static_assert(WC_CG_TEX_SAMPLER_GROUP == 0x62380007u,
	      "0x62380007 = the six-register sampler group");
static_assert(WC_CG_TEX_CUBE_ADDR_HEADER == 0x62888888u,
	      "0x62888888 = the captured cube-map address header");
static_assert((WC_CG_LOAD_RANGE(0x62, CG_TXTCFG, CG_TXTBDRCLR) |
	       WC_CG_LOAD(0x62, 0x20ac)) == 0x62100003u,
	      "0x62100003 = the bootstrap's texture group");
static_assert((WC_CG_LOAD_RANGE(0x62, CG_TXTCFG, CG_TXTMAP15BASEADD) |
	       WC_CG_LOAD(0x62, 0x20ad)) == 0x6227ffffu,
	      "0x6227ffff = the bootstrap's near-whole-bank texture load");

/* bank 0x63 */
static_assert(WC_CG_LOAD(0x63, CG_TXTENV) == 0x63000001u,
	      "0x63000001 = global texture environment");
static_assert(WC_CG_LOAD(0x63, CG_FOGCTRL) == 0x63000004u,
	      "0x63000004 = fog control (CG_FOGCTRL)");
static_assert(WC_CG_LOAD_RANGE(0x63, CG_SCISSORLOW, CG_SCISSORHIGH) ==
	      0x63000018u, "0x63000018 = scissor low/high");
static_assert(WC_CG_LOAD(0x63, CG_ADTSTCTRL) == 0x63000080u,
	      "0x63000080 = alpha + depth test control");
static_assert(WC_CG_LOAD(0x63, CG_BLNDCTRL) == 0x63000400u,
	      "0x63000400 = blend control");
static_assert(WC_CG_LOAD(0x63, CG_BLNDCNSTCLR) == 0x63000800u,
	      "0x63000800 = blend constant colour");
static_assert(WC_CG_LOAD(0x63, CG_DLCTRL) == 0x63004000u,
	      "0x63004000 = ternary ROP / dither-logicop control");
static_assert(WC_CG_LOAD(0x63, CG_IMGWRTMASK) == 0x63008000u,
	      "0x63008000 = plane / RGBA write mask");
static_assert(WC_CG_LOAD(0x63, CG_MSCTRL) == 0x63010000u,
	      "0x63010000 = multisample control");
static_assert((WC_CG_LOAD(0x63, CG_ADTSTCTRL) |
	       WC_CG_LOAD_RANGE(0x63, CG_DLCTRL, CG_IMGWRTMASK)) == 0x6300c080u,
	      "0x6300c080 = alpha/depth + ROP + write mask");
static_assert((WC_CG_LOAD(0x63, CG_ADTSTCTRL) | WC_CG_LOAD(0x63, CG_STEN) |
	       WC_CG_LOAD_RANGE(0x63, CG_DLCTRL, CG_IMGWRTMASK)) == 0x6300c280u,
	      "0x6300c280 = the above plus the stencil value");
static_assert(WC_CG_2D_FRAGMENT_GROUP == 0x6301c080u,
	      "0x6301c080 = the 2D fragment group");
static_assert(WC_CG_2D_FRAGMENT_GROUP_STEN == 0x6301c280u,
	      "0x6301c280 = the 2D machine-state fragment group");
static_assert(WC_CG_LOAD_RANGE(0x63, CG_TXTENV, CG_MSCTRL) == 0x6301ffffu,
	      "0x6301ffff = the bootstrap's whole-bank fragment load");
static_assert(WC_CG_LOAD_RANGE(0x63, CG_FOGCTRL, CG_MSCTRL) == 0x6301fffcu,
	      "0x6301fffc = the same, minus the two texture-env registers");
static_assert(WC_CG_LOAD(0x63, 0x20c7) == 0x63800000u,
	      "0x63800000 = the flush trailer register (unnamed 0x20c7)");

/* bank 0x64 */
static_assert(WC_CG_LOAD(0x64, CG_WNDORG) == 0x64000001u,
	      "0x64000001 = window origin / extent");
static_assert(WC_CG_LOAD(0x64, CG_DSKTPCLPCTRL) == 0x64000002u,
	      "0x64000002 = desktop clip enable mask");
static_assert(WC_CG_LOAD(0x64, CG_PLSCTRL) == 0x64000200u,
	      "0x64000200 = framebuffer / plane-set mode");
static_assert(WC_CG_2D_WINDOW_GROUP == 0x64000303u,
	      "0x64000303 = the 2D window/clip + mask/mode group");
static_assert((WC_CG_LOAD_RANGE(0x64, CG_PLSCTRL, CG_ACCUMBUFBASE)) ==
	      0x64000600u, "0x64000600 = the fast-clear mode + pitch pair");
static_assert(WC_CG_LOAD_RANGE(0x64, CG_ACCUMBUFBASE, CG_PIXELBUFWRTBASE) ==
	      0x64000c00u, "0x64000c00 = accumulation base then DRAW pixel base");
static_assert(WC_CG_LOAD_RANGE(0x64, CG_WNDORG, CG_MSKCTRL) == 0x640001ffu,
	      "0x640001ff = the Solaris nine-operand window/clip/mask group");
static_assert((WC_CG_LOAD_RANGE(0x64, CG_WNDORG, CG_PLSCTRL) |
	       WC_CG_LOAD_RANGE(0x64, CG_MSBUFRDBASE, CG_FASTCLRIMGEN)) ==
	      0x6400f3ffu, "0x6400f3ff = the bootstrap's fragment-system group");
static_assert((WC_CG_LOAD(0x64, CG_PLSCTRL) |
	       WC_CG_LOAD(0x64, CG_PIXELBUFRDBASE)) == 0x64080200u,
	      "0x64080200 = colour mode then READ pixel base");
static_assert((WC_CG_LOAD_RANGE(0x64, CG_ACCUMBUFBASE, CG_PIXELBUFWRTBASE) |
	       WC_CG_LOAD(0x64, CG_PIXELBUFRDBASE)) == 0x64080c00u,
	      "0x64080c00 = accum + DRAW + READ pixel bases");
static_assert((WC_CG_LOAD_RANGE(0x64, CG_WNDORG, CG_MSBUFWRTBASE) |
	       WC_CG_LOAD(0x64, CG_PIXELBUFRDBASE)) == 0x64083fffu,
	      "0x64083fff = the bootstrap's whole fragment-system load");

/* A8 hardware fast clear.  The five dedicated registers are a contiguous run
 * 0x20d6..0x20da = bank-0x64 bits 14..18, so the group word is 0x6407c000 --
 * byte-identical to what RHEL3 ICDClear@00010dd4 emits.  Solaris
 * ogl_ifb_fast_clear@0011c684 and the jfb PM replay ifb_restore_fastclear@0011b3e4
 * both prepend CG_PLSCTRL (bit 9) to the same run, giving 0x6407c200; because
 * 9 < 14 the colour mode is the FIRST payload.  The single-register disarm
 * 0x64004000 is RHEL3's, emitted at five cleanup sites.  All three are asserted
 * here so a wrong window base is a build failure, not a wedged board. */
static_assert(WC_CG_LOAD_RANGE(0x64, CG_FASTCLREN, CG_FASTCLRSTEN) ==
	      0x6407c000u, "0x6407c000 = the five fast-clear registers");
static_assert(WC_CG_LOAD(0x64, CG_FASTCLREN) == 0x64004000u,
	      "0x64004000 = the fast-clear enable alone (RHEL3's disarm)");
static_assert((WC_CG_LOAD(0x64, CG_PLSCTRL) |
	       WC_CG_LOAD_RANGE(0x64, CG_FASTCLREN, CG_FASTCLRSTEN)) ==
	      0x6407c200u,
	      "0x6407c200 = colour mode then the five fast-clear registers");

#endif /* _WILDCAT_COUGAR_REGS_H_ */
