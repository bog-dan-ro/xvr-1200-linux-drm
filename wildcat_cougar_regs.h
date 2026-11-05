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
 * (docs/02-register-map.md is the readable form).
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
 *      docs/08-command-stream.md section 8.5.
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
 * (Re-verified at file offsets 0x4ecb8-0x4ed90 of `solaris/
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
	 * never dumped (see docs/02-register-map.md) */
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

/* Numeric identities only: these holes have no vendor register name.
 * Keep them together, per docs/02-register-map.md sections 2.12.2/2.16. */
enum wc_cougar_unnamed_reg {
	CG_208E = 0x208e,
	CG_20AB = 0x20ab,
	CG_20AC = 0x20ac,
	CG_20AD = 0x20ad,
	CG_20C7 = 0x20c7,
	CG_20CB = 0x20cb,
};

/*
 * Correction 3's honest name for 0x2093: the DDX long-name table's
 * CG_PCI_FG_COLOR (docs/02-register-map.md).  Same register as CG_FOGCLR, which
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
 * The Cougar opcode space
 * ---------------------------------------------------------------------------
 * Every opcode jfbdaemon::process_cougar@0x16ed8 (the Solaris debug build's
 * command-stream validator) accepts, with the vendor's own name for it --
 * the vendor opcode table, transcribed verbatim (docs/08-command-stream.md
 * section 8.4).
 * An opcode is the top byte of its word (WC_CG_OPCODE); the low bits are
 * per-opcode operands.  Only the operand forms this tree actually emits get a
 * word macro below, each with the evidence for its operand.
 */
#define WC_CG_OP_RECTANGLE_2D			0x11
#define WC_CG_OP_RECTANGLE_2D_FAST_FILL		0x12
#define WC_CG_OP_BITMAP				0x13
#define WC_CG_OP_LINE				0x14
#define WC_CG_OP_POINT				0x15
#define WC_CG_OP_TRIANGLE			0x16
#define WC_CG_OP_IMAGE				0x21
#define WC_CG_OP_IMAGE_FROM_TEXTURE		0x22
#define WC_CG_OP_IMAGE_FROM_HOST_CPU		0x23
#define WC_CG_OP_IMAGE_TO_HOST_CPU		0x24
#define WC_CG_OP_IMAGE_SCALE			0x25
#define WC_CG_OP_COPY				0x26
#define WC_CG_OP_RASTERIZE_TRIANGLE		0x31
#define WC_CG_OP_RASTERIZE_LINE			0x32
#define WC_CG_OP_RASTERIZE_POINT		0x33
#define WC_CG_PACKET_HEADER_TAG			0x40	/* bits [23:16] of the DMA chunk prefix, see WC_CG_PACKET_HEADER */
#define WC_CG_OP_READ_COLOR_IMAGE		0x41
#define WC_CG_OP_WRITE_COLOR_IMAGE		0x42
#define WC_CG_OP_READ_DEPTH_IMAGE		0x43
#define WC_CG_OP_READ_STENCIL_IMAGE		0x44
#define WC_CG_OP_NOOP				0x51	/* low byte = extra padding words */
#define WC_CG_OP_INTERLOCK			0x52
#define WC_CG_OP_WAIT				0x53
#define WC_CG_OP_SET_PIPELINE_ROUTING		0x54
#define WC_CG_OP_WRITE_TEXTURE_MEMORY		0x55
#define WC_CG_OP_READ_TEXTURE_MEMORY		0x56
#define WC_CG_OP_GENERATE_TEXTURE_MIPMAP	0x57
#define WC_CG_OP_WRITE_GRAPHICS_MEMORY		0x58	/* ends at the sentinel below */
#define WC_CG_OP_READ_GRAPHICS_MEMORY		0x59
#define WC_CG_OP_PASS_THROUGH			0x5a
#define WC_CG_OP_PASS_TOKEN			0x5b
#define WC_CG_OP_SET_PIPELINE_LOAD_ROUTING	0x5c
/* The four register banks.  WC_CG_LOAD() spells these as the literal 0x61..0x64
 * on purpose (see the bank-window section); the names exist for a `switch` on
 * an opcode byte, not for building load words. */
#define WC_CG_OP_LOAD_RASTERIZATION_REGISTERS	0x61
#define WC_CG_OP_LOAD_TEXTURE_REGISTERS		0x62
#define WC_CG_OP_LOAD_FRAGMENT_REGISTERS	0x63
#define WC_CG_OP_LOAD_FRAGMENT_SYSTEM_REGISTERS	0x64
/* 0x65..0x6a are the bulk table opcodes, defined with their lengths below. */
#define WC_CG_OP_LOAD_TEX_STAGE_REGISTERS	0x6d	/* 16-bit mask */
#define WC_CG_OP_LOAD_FAST_CLEAR_GRADIENT_REGS	0x6e

/*
 * The DMA chunk prefix the TSV calls PacketHeader: tag 0x40 in bits [23:16]
 * and the body word count in the low half (0x00400008 = the firmware tail's
 * 8-word body, 0x00400002 = an envelope pair).  Its top byte is 0, so it is in
 * neither opcode space -- the request processor consumes it before dispatch.
 */
#define WC_CG_PACKET_HEADER(body_words) \
	((unsigned int)WC_CG_PACKET_HEADER_TAG << 16 | (unsigned int)(body_words))
#define WC_CG_NOOP(extra_words) \
	(WC_CG_OPCODE(WC_CG_OP_NOOP) | (unsigned int)(extra_words))
#define WC_CG_INTERLOCK			WC_CG_OPCODE(WC_CG_OP_INTERLOCK)
#define WC_CG_WAIT			WC_CG_OPCODE(WC_CG_OP_WAIT)
#define WC_CG_PASS_THROUGH(operand) \
	(WC_CG_OPCODE(WC_CG_OP_PASS_THROUGH) | (unsigned int)(operand))
#define WC_CG_PASS_TOKEN(operand) \
	(WC_CG_OPCODE(WC_CG_OP_PASS_TOKEN) | (unsigned int)(operand))
#define WC_CG_WRITE_GRAPHICS_MEMORY	WC_CG_OPCODE(WC_CG_OP_WRITE_GRAPHICS_MEMORY)
#define WC_CG_WRITE_GRAPHICS_MEMORY_END	0xfffffffeu	/* the TSV's terminator */

/*
 * The PassThrough/routing envelope.  __C3ValidateSystem@00102964 (RHEL3) opens
 * every Cougar register frame with PassToken 2 then PassThrough 0, and closes it
 * with PassThrough 1 then PassToken 1 -- the annotated capture in
 * docs/08-command-stream.md section 8.3 (rows 0x5B000002,
 * 0x5A000000 ... 0x5A000001, 0x5B000001).  Cougar register loads outside the
 * envelope wedge the engine (docs/08-command-stream.md section 8.5).
 */
#define WC_CG_ENVELOPE_OPEN_TOKEN	WC_CG_PASS_TOKEN(2)	/* 0x5b000002 */
#define WC_CG_ENVELOPE_OPEN		WC_CG_PASS_THROUGH(0)	/* 0x5a000000 */
#define WC_CG_ENVELOPE_CLOSE		WC_CG_PASS_THROUGH(1)	/* 0x5a000001 */
#define WC_CG_ENVELOPE_CLOSE_TOKEN	WC_CG_PASS_TOKEN(1)	/* 0x5b000001 */

/*
 * SetPipelineRouting.  0x54ff00ff is the vendor's one-unit word, which
 * broadcasts to both Cougars; 0x540800ff is what __C3ValidateSystem emits with
 * two texture units enabled (ABI 1.24, wc3c_routing_word in the client emitter).
 * The firmware tail's 0x54ff01ff is transcribed, not decoded.
 */
#define WC_CG_SET_PIPELINE_ROUTING(operand) \
	(WC_CG_OPCODE(WC_CG_OP_SET_PIPELINE_ROUTING) | (unsigned int)(operand))
#define WC_CG_ROUTING_BROADCAST		WC_CG_SET_PIPELINE_ROUTING(0xff00ffu)
#define WC_CG_ROUTING_TWO_UNITS		WC_CG_SET_PIPELINE_ROUTING(0x0800ffu)
/*
 * SetPipeLineLoadRouting: bit n makes Cougar n the destination of the register
 * loads that follow.  C3TexSetMasks takes allocMask = 1 << unit and
 * __CGLoadTextureFrames routes unit 0 with 0x5c000001 and unit 1 with
 * 0x5c000002 (the unit index IS the Cougar index); 0xff is the vendor's
 * everything-selected word that every stream restores afterwards.
 */
#define WC_CG_SET_PIPELINE_LOAD_ROUTING(mask) \
	(WC_CG_OPCODE(WC_CG_OP_SET_PIPELINE_LOAD_ROUTING) | (unsigned int)(mask))
#define WC_CG_LOAD_ROUTING_COUGAR(n)	WC_CG_SET_PIPELINE_LOAD_ROUTING(1u << (n))
#define WC_CG_LOAD_ROUTING_ALL		WC_CG_SET_PIPELINE_LOAD_ROUTING(0xffu)

static_assert(WC_CG_ENVELOPE_OPEN_TOKEN == 0x5b000002u, "envelope open token");
static_assert(WC_CG_ENVELOPE_OPEN == 0x5a000000u, "envelope open");
static_assert(WC_CG_ENVELOPE_CLOSE == 0x5a000001u, "envelope close");
static_assert(WC_CG_ENVELOPE_CLOSE_TOKEN == 0x5b000001u, "envelope close token");
static_assert(WC_CG_WAIT == 0x53000000u, "Wait");
static_assert(WC_CG_PACKET_HEADER(2) == 0x00400002u, "PacketHeader, 2 words");
static_assert(WC_CG_ROUTING_BROADCAST == 0x54ff00ffu, "one-unit routing");
static_assert(WC_CG_ROUTING_TWO_UNITS == 0x540800ffu, "two-unit routing");
static_assert(WC_CG_LOAD_ROUTING_COUGAR(1) == 0x5c000002u, "load routing, Cougar 1");
static_assert(WC_CG_LOAD_ROUTING_ALL == 0x5c0000ffu, "load routing, all");

/*
 * The Cougar GEOMETRY MODE word, the frame register loaded by 0x61000001
 * (WC_CG_LOAD(0x61, CG_GCR)): proved base 0x80201000 --
 * ogl_ifb_init_default_state@0x0016b0ac -- and the bits the vendor validators
 * OR into it (wildcat_3d_client.h wc3c_geometry_mode, with the decompiled
 * producers: __C3ValidateTexturing@001037d6 for the texturing bit).
 */
#define WC_CG_GEOMETRY_MODE_BASE	0x80201000u
#define WC_CG_GEOMETRY_MODE_FLAT	0x00000001u	/* GL_FLAT: __C3ValidateSystem@00102b5f, shade model == 0x1d00 */
#define WC_CG_GEOMETRY_MODE_TEXTURING	0x00020000u
#define WC_CG_GEOMETRY_MODE_FOG		0x00080000u	/* the vendor rewrites the context copy as (old & 0xff00ffff) | 0x00080000 */
#define WC_CG_GEOMETRY_MODE_SCISSOR	0x00100000u	/* as wc3c_geometry_mode drives it for the vendor's 0x600000 scissor branch */
#define WC_CG_GEOMETRY_MODE_ALPHA_TEST	0x00800000u
#define WC_CG_GEOMETRY_MODE_STENCIL	0x01000000u
#define WC_CG_GEOMETRY_MODE_DEPTH_TEST	0x02000000u
#define WC_CG_GEOMETRY_MODE_BLEND	0x0c000000u

/*
 * The blend-equation words of the blend control register, one per
 * GL_FUNC_* equation (wildcat_3d_client.h wc3c_emit_fragment_state;
 * docs/10-fragment-pipeline.md section 10.8).
 * GL_FUNC_ADD is the register's zero.
 */
#define WC_CG_BLEND_EQUATION_ADD		0x00000000u
#define WC_CG_BLEND_EQUATION_SUBTRACT		0x10100000u
#define WC_CG_BLEND_EQUATION_REVERSE_SUBTRACT	0x20200000u
#define WC_CG_BLEND_EQUATION_MIN		0x30301111u
#define WC_CG_BLEND_EQUATION_MAX		0x40401111u

/*
 * WCRendInitializeContext@0004f042 (RHEL3) sets dwDepthMaxValue = 0xffffff00:
 * the 24-bit depth range as a 32-bit word, from which the viewport's ZScale
 * and ZCenter are derived (wildcat_3d_client.h, the viewport transaction).
 */
#define WC_CG_DEPTH_MAX_VALUE		0xffffff00u

/*
 * The texture LOD clamp word: signed 8.8 halves, +31.0 in the high half and
 * -31.0 in the low half, i.e. fully open -- the only clamp this tree has ever
 * emitted (wildcat_3d_client.h, the mipmap LOD discussion).
 */
#define WC_CG_TEX_LOD_OPEN		0x7c008400u

/*
 * ---------------------------------------------------------------------------
 * The Tomcat opcode space
 * ---------------------------------------------------------------------------
 * jfbdaemon::process_tomcat@0x16928 dispatches on the top NIBBLE (same TSV).
 */
#define WC_TC_OPCODE(op)			((unsigned int)(op) << 28)
#define WC_TC_OP_CONTROL_LOAD_REGISTERS		0x1	/* sub-opcode in bits [27:22] */
#define WC_TC_OP_LOAD_TOMCAT_REGISTERS		0x2	/* popcount(low 22 bits) payload */
#define WC_TC_OP_LOAD_TOMCAT_MATRIX		0x3	/* header + 16 floats */
#define WC_TC_OP_LOAD_TOMCAT_LIGHTING_REGISTERS	0x4
#define WC_TC_OP_LOAD_CLIP_PLANES		0x5
#define WC_TC_OP_BEGIN_END			0x6
#define WC_TC_OP_VERTEX				0x7	/* count * per_vertex + 1 */
#define WC_TC_OP_INDEX_ARRAY			0x8
#define WC_TC_OP_SYNC				0x9
#define WC_TC_OP_LOAD_WCS			0xa
#define WC_TC_OP_MISC_DEBUG			0xb

/*
 * The Control_LoadRegisters words this tree emits.  Each loads a run of Tomcat
 * geometry registers; the run length is the word's low byte and the name is
 * the vendor variable the RHEL3/Solaris validators write into that payload --
 * docs/08-command-stream.md section 8.12 (the annotated __TC3Validate*
 * transaction), docs/09-geometry-engine.md, and the emitter comments beside
 * each use.  The
 * encoding of the register INDEX inside the word is not derived anywhere in
 * this project: these are proved words, not a formula, so they stay literal.
 */
#define WC_TC_LOAD_GEOMETRY_LIGHTING_CONTROL	0x1c00d801u	/* register 27, dwGeometryLightingControl */
#define WC_TC_LOAD_CLIP_MODE			0x1c010001u	/* WC_TC_CLIP_MODE_* */
#define WC_TC_LOAD_CLIP_PLANE_ENABLE		0x1c010801u	/* dwClipPlaneEnableMask */
#define WC_TC_LOAD_CULL_MODE			0x1c012801u	/* 0 = no cull, the vendor default */
#define WC_TC_LOAD_PACKED_TRI_FUNCTIONS		0x1c014001u	/* WC_TC_PACKED_TRI_FUNCTIONS */
#define WC_TC_LOAD_CLIP_VERTEX_FUNCTION		0x1c014801u	/* register 41: the per-class exec ids a clip routine displaces (ABI 1.42) */
#define WC_TC_LOAD_VERTEX_OUTPUT_FUNCTION	0x1c016801u	/* register 45, WC_TC_VERTEX_OUTPUT_FN() */
#define WC_TC_LOAD_LIGHT_FUNCTION		0x1c019001u	/* register 50, WC_TC_LIGHT_FN_* */
#define WC_TC_LOAD_TEXCOORD_FUNCTION		0x1c019801u	/* register 51 */
#define WC_TC_LOAD_EXEC_FUNCTION		0x1c01d001u	/* the execution function id (WC_TC_EXEC_*) */
#define WC_TC_LOAD_POLYGON_OFFSET_FACTOR	0x1c01d801u	/* glimPolygonOffsetFactor */
#define WC_TC_LOAD_RASTER_OUTPUT_FUNCTIONS	0x1c40e002u	/* front, back: WC_TC_RASTER_OUTPUT_FN_* */
#define WC_TC_LOAD_CLIP_OUTPUT_FUNCTIONS	0x1c40f002u	/* front, back: WC_TC_CLIP_OUTPUT_FN_* */
#define WC_TC_LOAD_CULL_FUNCTIONS		0x1c413002u	/* registers 38/39: dwFrontCullFunction, dwBackCullFunction */
#define WC_TC_LOAD_FOG_SCALE			0x1c41a002u	/* fogScale, fogScale.hi */
#define WC_TC_LOAD_FOG_OFFSET			0x1c41b002u	/* fogOffset, fogOffset.hi */
#define WC_TC_LOAD_POLYGON_RASTER_MODE		0x1c41c002u	/* 0, dwPolygonRasterMode */
#define WC_TC_LOAD_POINT			0x1c421002u	/* flPointDiameter, dwPointMode */
#define WC_TC_LOAD_TEXTURE_WRAP_CONTROL		0x1c453002u
#define WC_TC_LOAD_TRI_FUNCTIONS		0x1c811003u	/* v0, v1, v2 */
#define WC_TC_LOAD_MODEL_AMBIENT		0x1c815003u	/* registers 42..44 */
#define WC_TC_LOAD_SCENE_AMBIENT		0x1c817003u	/* registers 46..48: model + active lights' ambient */
#define WC_TC_LOAD_VIEWPORT			0x10808006u	/* xscale, xoff, yscale, yoff, zscale, zcenter */
#define WC_TC_LOAD_VERTEX_MODES			0x1080b005u	/* frame registers 22..26, WC_TC_VERTEX_MODE_* */
#define WC_TC_LOAD_NORMAL_MATRIX		0x1082a009u	/* 9 floats (ABI 1.44) */
#define WC_TC_LOAD_TEXGEN_FUNCTIONS		0x10837004u	/* registers 110..113: S,T,R,Q WC_TC_TEXGEN_* */
#define WC_TC_LOAD_TEXGEN_FUNCTIONS_UNIT1	0x10849004u	/* registers 146..149 */
#define WC_TC_LOAD_TEXGEN_PLANES(n)		(0x10839000u | (unsigned int)(n))	/* registers 114..129: n = 4 * (highest linear coordinate + 1) floats, rows S,T,R,Q */
#define WC_TC_LOAD_TEXGEN_PLANES_UNIT1(n)	(0x1084b000u | (unsigned int)(n))	/* registers 150..165, unit 1's rows */
#define WC_TC_LOAD_CLIP_PLANES			0x10854018u	/* 24 floats (ABI 1.42) */
#define WC_TC_LOAD_LIGHTS(n)			(0x10860000u | (unsigned int)(n))	/* n words (ABI 1.44) */
#define WC_TC_LOAD_TRANSFORM_MATRIX		0x1d000010u	/* 16 floats; applied by WC_TC_EXEC_TRI and its cull variants */
#define WC_TC_LOAD_MODELVIEW_MATRIX		0x1d022010u	/* 16 floats; the fog (eye-space z) matrix */
#define WC_TC_LOAD_TEXTURE_MATRIX		0x1d02f010u	/* registers 94..109 */
#define WC_TC_LOAD_TEXTURE_MATRIX_UNIT1		0x1d041010u	/* registers 130..145 */
#define WC_TC_LOAD_WCS_SYNC			0x13c00001u	/* LoadWCSSync, sub-opcode 0x13c (TSV) */

/*
 * A Vertex packet's execution word: the routine id in bits [27:22] over the
 * vendor's constant template (__TC3FillVertexExecAddressTable@001399ba, e.g.
 * 0x79000401 = 0x24 << 22 | 0x70000401).  The primitive's begin word keeps the
 * template's routine field and lets the format word (`iva`) and the vertex
 * count supply the rest.
 */
#define WC_TC_VERTEX_EXEC_TEMPLATE		0x70000401u
#define WC_TC_VERTEX_EXEC_WORD(exec_function) \
	(((unsigned int)(exec_function) << 22) | WC_TC_VERTEX_EXEC_TEMPLATE)
#define WC_TC_VERTEX_EXEC_KEEP_MASK		0x8ffffbfeu

/*
 * The Vertex packet's format word -- the emitter's "IVA" word -- one per
 * vertex layout this tree packs.  Proved words: each row of the emitter's
 * format table pairs the layout's float count with its word, and the kernel
 * validator derives the stride from the same word.  The fields are decoded
 * below (ABI 1.72); these words stay as the proved whole words they were.
 */
#define WC_TC_IVA_XYZ			0x70003400u	/* [r,g,b, x,y,z] */
#define WC_TC_IVA_RGBA_XYZ		0x70004400u	/* [r,g,b,a, x,y,z] */
#define WC_TC_IVA_ST_XYZ		0x70013400u	/* [s,t, r,g,b, x,y,z] */
#define WC_TC_IVA_ST_RGBA_XYZ		0x70014400u	/* [s,t, r,g,b,a, x,y,z] */
#define WC_TC_IVA_STR_XYZ		0x7001b400u	/* [s,t,r, r,g,b, x,y,z] (3D/cube) */
#define WC_TC_IVA_STR_RGBA_XYZ		0x7001c400u
#define WC_TC_IVA_ST2_XYZ		0x70023400u	/* two units: [s0,t0,s1,t1, r,g,b, x,y,z] */
#define WC_TC_IVA_ST2_RGBA_XYZ		0x70024400u

/*
 * ABI 1.72: the format word's fields, decoded from the vendor's own builder,
 * __TCCheckForIVAModeTransition@001b71ac (its inverse, the unreferenced
 * __TCDetermineIVAStateFromTomcatHeader@001b70b2, reads the same fields back).
 * A packed vertex is laid out texcoord, colour, normal, position, and its
 * stride is the sum of the component counts, one word each:
 *
 *   texcoord 0  [17:15]  0x8000 one, 0x10000 two, 0x18000 three, 0x20000 four
 *   colour      [14:12]  0x3000 RGB, 0x4000 RGBA, 0x7000 ONE word (RGBA8)
 *   normal      [11]     0x800 three
 *   position    [10:9]   0x200 xy, 0x400 xyz, 0x600 xyzw
 *
 * The one-word colour is four GL_UNSIGNED_BYTE components in memory order,
 * R G B A, copied as they are: __TCColor4ub_RGB@00133b70 stores
 * a<<24 | b<<16 | g<<8 | r into the vertex, and the stream is little-endian.
 */
#define WC_TC_IVA_COLOR_PACKED		0x00007000u
#define WC_TC_IVA_POSITION_XY		0x00000200u
#define WC_TC_IVA_POSITION_XYZ		0x00000400u

/* Packed-colour layouts the vendor's array paths emit as literals. */
#define WC_TC_IVA_C_XY			0x70007200u	/* [rgba8, x,y]: __TCDrawArraysV2fC4ub@00172090 */
#define WC_TC_IVA_C_XYZ			0x70007400u	/* [rgba8, x,y,z]: __TCDrawArraysV3fC4ub@001738b8 */
#define WC_TC_IVA_ST_C_XYZ		0x70017400u	/* [s,t, rgba8, x,y,z]: __TCDrawArraysV3fC4ubT2f@001807d0 */
/*
 * [s,t, rgba8, x,y].  No vendor array path emits this one (there is no V2f
 * array path with texture coordinates), but its builder composes it from the
 * same fields for glTexCoord2f + glColor4ub + glVertex2f in immediate mode.
 */
#define WC_TC_IVA_ST_C_XY		0x70017200u

/*
 * The geometry BEGIN word of each primitive class (vertex mode + exec fn as
 * the microcode reads it) and the primitive TERMINATOR that closes every
 * primitive packet.  Both are consumed by the Tomcat geometry microcode, never
 * by the Cougar bank decoder, although their top bytes look like bank
 * opcodes (tests/regaudit.py NOT_A_BANK_LOAD).  Proved per class on hardware:
 * triangles/points/lines by the 2026-07 bring-up, quads/quad strips/polygons
 * by docs/09-geometry-engine.md section 9.9 (ABI 1.51).
 */
#define WC_TC_BEGIN_TRIANGLES			0x6201433au
#define WC_TC_BEGIN_POINTS			0x62810300u
#define WC_TC_BEGIN_LINES			0x62811315u
#define WC_TC_BEGIN_QUADS			0x6201736fu
#define WC_TC_BEGIN_QUAD_STRIP			0x61818377u
#define WC_TC_BEGIN_POLYGON			0x62019252u
#define WC_TC_PRIMITIVE_TERMINATOR		0x61c00000u

/*
 * Execution function ids, __TC3VertexFunctionTable as proved in
 * docs/09-geometry-engine.md section 9.11 (rows 0x00 / 0x08 =
 * no cull / cull) and the client emitter's table excerpt: table[0] = table[4] =
 * 0x10 either vertex layout, table[8] = 0x1a, table[0xc] = 0x1b, table[0x84] =
 * 0x20, table[0x8c] = 0x22; the packed-vertex selector is table[mask | 0x40].
 */
#define WC_TC_EXEC_TRI				0x10u	/* no culling */
#define WC_TC_EXEC_LIT				0x12u	/* lit, untextured */
#define WC_TC_EXEC_LIT_TEX			0x13u
#define WC_TC_EXEC_LIT_NORMALIZE		0x14u
#define WC_TC_EXEC_LIT_TEX_NORMALIZE		0x15u
#define WC_TC_EXEC_LIT_CULL			0x18u
#define WC_TC_EXEC_CULL				0x1au	/* culling, untextured; also the packed selector for untextured */
#define WC_TC_EXEC_CULL_TEX			0x1bu	/* culling, 2D textured; also the packed selector for 2D */
#define WC_TC_EXEC_LIT_PACKED			0x1cu	/* packed selector, lit */
#define WC_TC_EXEC_LIT_CULL_TEX			0x1du	/* cull row lit+tex; also the packed selector for lit+tex */
#define WC_TC_EXEC_LIT_CULL_NORMALIZE		0x1eu
#define WC_TC_EXEC_LIT_CULL_TEX_NORMALIZE	0x1fu
#define WC_TC_EXEC_STR				0x20u	/* three texture coordinates (3D/cube) */
#define WC_TC_EXEC_STR_PACKED			0x21u	/* the packed selector for 3D/cube */
#define WC_TC_EXEC_STR_CULL			0x22u
#define WC_TC_EXEC_CLIP				0x24u	/* user clip planes */
#define WC_TC_EXEC_POLYGON			0x25u	/* GL_POLYGON / quads */

/*
 * Register payload codes.  Vertex output (register 45): `0xbc + 2*textured +
 * (lit || fog)` (docs/09-geometry-engine.md section 9.10).  Per-face cull
 * functions (registers 38/39): the
 * base follows the vertex output function, 0xc6 discards the face
 * (docs/09-geometry-engine.md section 9.6).  Raster and clip output
 * functions: __TC3ValidateRasterization's table as the emitter selects them.
 * Texgen codes per coordinate: docs/09-geometry-engine.md section 9.16.
 * Light function (register 50): section 9.13.
 * Clip mode: gl_begin_state_reconstruction line "clip-mode DISABLED ... 0xe4
 * if planes on".  Packed triangle functions: `(v0&3) | (v2&3)*8 | (v1&3)<<6`
 * over the vendor's 0xd0/0xd1/0xd1 = 0x48 (same document).
 */
#define WC_TC_VERTEX_OUTPUT_FN(textured, lit_or_fog) \
	(0xbcu + 2u * (unsigned int)(textured) + (unsigned int)(lit_or_fog))
#define WC_TC_VERTEX_OUTPUT_FN_PLAIN		0xbcu	/* untextured, unlit, unfogged */
#define WC_TC_VERTEX_OUTPUT_FN_TEX		0xbeu
#define WC_TC_CULL_FN_UNTEXTURED		0xc4u	/* base when the vertex output function is 0xbc */
#define WC_TC_CULL_FN_TEXTURED			0xc5u	/* base when it is 0xbe */
#define WC_TC_CULL_FN_DISCARD			0xc6u	/* discard this face */
#define WC_TC_RASTER_OUTPUT_FN			0xb4u	/* no multisampling, no point smoothing */
#define WC_TC_RASTER_OUTPUT_FN_SMOOTH_POINT_FACE 0xb5u	/* a POINT polygon face with smoothing (ABI 1.78) */
#define WC_TC_RASTER_OUTPUT_FN_SMOOTH_POINTS	0xb6u	/* GL_POINTS with point smoothing (refused under a POINT face) */
#define WC_TC_RASTER_OUTPUT_FN_MSAA		0xb7u
#define WC_TC_RASTER_OUTPUT_FN_MSAA_FLAT	0xb8u
#define WC_TC_RASTER_OUTPUT_FN_MSAA_OFFSET	0xb9u	/* the polygon-offset routines */
#define WC_TC_CLIP_OUTPUT_FN			0x8fu
#define WC_TC_CLIP_OUTPUT_FN_SMOOTH_POINT_FACE	0x9cu	/* word 1 beside raster output 0xb5 */
#define WC_TC_CLIP_OUTPUT_FN_MSAA		0x9eu
#define WC_TC_CLIP_OUTPUT_FN_MSAA_OFFSET	0x9fu
#define WC_TC_CLIP_MODE_DISABLED		0xdau
#define WC_TC_CLIP_MODE_PLANES			0xe4u
#define WC_TC_PACKED_TRI_FUNCTIONS		0x48u
#define WC_TC_POINT_MODE_NON_SMOOTH		0x0cu	/* __TC3ValidateRasterization's non-smooth arm */
#define WC_TC_TEXGEN_OFF			0xa8u
#define WC_TC_TEXGEN_OBJECT_LINEAR		0xa9u
#define WC_TC_TEXGEN_EYE_LINEAR			0xaau
#define WC_TC_TEXGEN_SPHERE_MAP			0xabu
#define WC_TC_TEXGEN_NORMAL_MAP			0xacu
#define WC_TC_TEXGEN_REFLECTION_MAP		0xadu
#define WC_TC_LIGHT_FN_NONE			0x00u	/* unlit, unfogged */
#define WC_TC_LIGHT_FN_LIT_NO_LIGHT		0x82u
#define WC_TC_LIGHT_FN_FOG			0x88u	/* fog only: the constant fog factor */

/*
 * The VERTEX MODE word (frame registers 22..26 via WC_TC_LOAD_VERTEX_MODES),
 * __TC3ValidateFunctions@00139acc: base 0x20000300 | 0x4000 for the ordinary
 * fresh-context term; the texture target field at bits [18:16] (the OR at
 * 00139bd1); bit 0x20 "two units enabled" (ABI 1.24); polygon mode FILL adds
 * 2, GL_LINE ORs 0x800001, GL_POINT ORs 0x800000; fog and separate specular
 * (ABI 1.52) as the kernel validator pins them.  The literal types are those of
 * the original sites on purpose (the two unsigned ones are OR-ed as unsigned in
 * both emitter and validator): a type change alone re-schedules the validator.
 */
#define WC_TC_VERTEX_MODE_BASE			0x20004300
#define WC_TC_VERTEX_MODE_FILL			0x00000002
#define WC_TC_VERTEX_MODE_TWO_UNITS		0x00000020
#define WC_TC_VERTEX_MODE_DEPTH_OUTPUT		0x00000800
#define WC_TC_VERTEX_MODE_ALPHA_OUTPUT		0x00008000
#define WC_TC_VERTEX_MODE_TARGET_MASK		0x00070000
#define WC_TC_VERTEX_MODE_TARGET_CUBE		0x00030000
#define WC_TC_VERTEX_MODE_TARGET_1D		0x00050000
#define WC_TC_VERTEX_MODE_TARGET_2D		0x00060000
#define WC_TC_VERTEX_MODE_TARGET_3D		0x00070000
#define WC_TC_VERTEX_MODE_SEPARATE_SPECULAR	0x00100000u
#define WC_TC_VERTEX_MODE_FOG			0x00400000u
#define WC_TC_VERTEX_MODE_POINT			0x00800000
#define WC_TC_VERTEX_MODE_LINE			0x00800001

static_assert(WC_TC_VERTEX_EXEC_WORD(WC_TC_EXEC_CLIP) == 0x79000401u,
	      "0x79000401 = the user-clip routine's execution word");
static_assert(WC_TC_VERTEX_OUTPUT_FN(1, 0) == WC_TC_VERTEX_OUTPUT_FN_TEX,
	      "textured, unlit vertex output function");
static_assert(WC_TC_LOAD_LIGHTS(4) == 0x10860004u, "four light words");

/*
 * ---------------------------------------------------------------------------
 * The bulk table opcodes and their FIXED payload lengths
 * ---------------------------------------------------------------------------
 * Each is `opcode << 24` with a zero mask and exactly WC_CG_LEN_* payload
 * words; there is no per-register bit.  Lengths are process_cougar's validator
 * table (docs/10-fragment-pipeline.md section 10.20).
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
 * See docs/10-fragment-pipeline.md section 10.12.
 */
#define WC_CG_PLYGNCTRL_STIPPLE_ENABLE		0x40000000u
#define WC_CG_PLYGNCTRL_STIPPLE_XMASK(n)	(((n) - 1u) << 10)
#define WC_CG_PLYGNCTRL_STIPPLE_YMASK(n)	(((n) - 1u) << 15)

/*
 * CG_PLYGNCTRL (0x2087) as __C3ValidateRasterizationRegisters@001032c4
 * composes it: the stipple field (bit 30 enable + the [19:10] index masks,
 * see the stipple section below) and the polygon-offset armed bit are two
 * fields of ONE word and every write carries both; polygon smoothing is the
 * vendor's third field, which this tree never asks for.
 */
#define WC_CG_PLYGNCTRL_STIPPLE \
	(WC_CG_PLYGNCTRL_STIPPLE_ENABLE | WC_CG_PLYGNCTRL_STIPPLE_XMASK(32) | \
	 WC_CG_PLYGNCTRL_STIPPLE_YMASK(32))	/* 0x400ffc00 */
#define WC_CG_PLYGNCTRL_POLYGON_OFFSET	0x00800000u
#define WC_CG_PLYGNCTRL_POLYGON_SMOOTH	0x90000000u
static_assert(WC_CG_PLYGNCTRL_STIPPLE == 0x400ffc00u, "the full 32x32 stipple field");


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
 * RESOLVED: the answer is that the name table is wrong at 0x2099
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
	 WC_CG_LOAD_RANGE(0x62, CG_20AB, CG_20AD))

/*
 * The six-face cube address header: consecutive map slots 0..5, one face per
 * slot, the layout BOTH vendors produce:
 *   RHEL3   __CGValidateTexture cube arm -> frame mask 0x3f, and
 *           C3FillTextureFrame turns it into 0x62000000 | (8 << slot) per
 *           face -> 0x620001f8;
 *   Solaris ogl_ifb_bind_texture_obj cube arm -> 0x622001ff (the same six
 *           slots plus the three sampler registers and the border colour in
 *           one record).
 * The old value here, 0x62888888 (bits 3,7,11,15,19,23), was NOT a Solaris
 * capture -- it came from our own WILDCAT_DUMP_STREAM output, no vendor binary
 * builds it, and its bits 19/23 sent faces 4 and 5 to the texture COLOUR KEY
 * (0x20ab) and CG_TXTSETUPCTRL instead of map bases.
 * See docs/11-textures.md section 11.7.
 */
#define WC_CG_TEX_CUBE_ADDR_HEADER \
	(WC_CG_LOAD(0x62, CG_TXTMAP0BASEADD) | \
	 WC_CG_LOAD(0x62, CG_TXTMAP1BASEADD) | \
	 WC_CG_LOAD(0x62, CG_TXTMAP2BASEADD) | \
	 WC_CG_LOAD(0x62, CG_TXTMAP3BASEADD) | \
	 WC_CG_LOAD(0x62, CG_TXTMAP4BASEADD) | \
	 WC_CG_LOAD(0x62, CG_TXTMAP5BASEADD))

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

/* Bank groups from docs/02-register-map.md section 2.12.1; the
 * bootstrap image is docs/14-porting-guide.md section 14.9.2.
 * Numeric endpoints are unnamed holes, per register-map section 2.16. */
#define WC_CG_GCR_PCI_FG_COLOR_GROUP \
	(WC_CG_LOAD(0x61, CG_GCR) | \
	 WC_CG_LOAD(0x61, CG_PCI_FG_COLOR))
static_assert(WC_CG_GCR_PCI_FG_COLOR_GROUP == 0x61080001u, "bank group");
#define WC_CG_GCR_DEPTH_FG_GROUP \
	(WC_CG_LOAD(0x61, CG_GCR) | \
	 WC_CG_LOAD(0x61, CG_DEPTH) | \
	 WC_CG_LOAD(0x61, CG_PCI_FG_COLOR))
static_assert(WC_CG_GCR_DEPTH_FG_GROUP == 0x61081001u, "bank group");
#define WC_CG_TXTCFG_TXTMAP0BASEADD_GROUP \
	(WC_CG_LOAD_RANGE(0x62, CG_TXTCFG, CG_TXTBDRCLR) | \
	 WC_CG_LOAD(0x62, CG_TXTMAP0BASEADD))
static_assert(WC_CG_TXTCFG_TXTMAP0BASEADD_GROUP == 0x6200000bu, "bank group");
#define WC_CG_TXTCFG_20AC_GROUP \
	(WC_CG_LOAD_RANGE(0x62, CG_TXTCFG, CG_TXTBDRCLR) | \
	 WC_CG_LOAD(0x62, CG_20AC))
static_assert(WC_CG_TXTCFG_20AC_GROUP == 0x62100003u, "bank group");
#define WC_CG_DEFAULT_TEXTURE_GROUP \
	(WC_CG_LOAD_RANGE(0x62, CG_TXTCFG, CG_TXTMAP15BASEADD) | \
	 WC_CG_LOAD(0x62, CG_20AD))
static_assert(WC_CG_DEFAULT_TEXTURE_GROUP == 0x6227ffffu, "bank group");
#define WC_CG_ACCUM_FRAGMENT_GROUP \
	(WC_CG_LOAD(0x63, CG_ADTSTCTRL) | \
	 WC_CG_LOAD_RANGE(0x63, CG_STEN, CG_BLNDCTRL) | \
	 WC_CG_LOAD(0x63, CG_DLCTRL))
static_assert(WC_CG_ACCUM_FRAGMENT_GROUP == 0x63004680u, "bank group");
#define WC_CG_CLEAR_FRAGMENT_GROUP \
	(WC_CG_LOAD(0x63, CG_ADTSTCTRL) | \
	 WC_CG_LOAD(0x63, CG_STEN) | \
	 WC_CG_LOAD_RANGE(0x63, CG_DLCTRL, CG_IMGWRTMASK))
static_assert(WC_CG_CLEAR_FRAGMENT_GROUP == 0x6300c280u, "bank group");
#define WC_CG_FASTCLEAR_FILL_FRAGMENT_GROUP \
	(WC_CG_LOAD(0x63, CG_ADTSTCTRL) | \
	 WC_CG_LOAD(0x63, CG_STEN) | \
	 WC_CG_LOAD_RANGE(0x63, CG_IMGWRTMASK, CG_MSCTRL))
static_assert(WC_CG_FASTCLEAR_FILL_FRAGMENT_GROUP == 0x63018280u, "bank group");
#define WC_CG_ADTSTCTRL_STEN_DLCTRL_GROUP \
	(WC_CG_LOAD(0x63, CG_ADTSTCTRL) | \
	 WC_CG_LOAD(0x63, CG_STEN) | \
	 WC_CG_LOAD_RANGE(0x63, CG_DLCTRL, CG_MSCTRL))
static_assert(WC_CG_ADTSTCTRL_STEN_DLCTRL_GROUP == 0x6301c280u, "bank group");
#define WC_CG_WNDORG_CLIP_MASK_GROUP \
	(WC_CG_LOAD_RANGE(0x64, CG_WNDORG, CG_DSKTPCLPCTRL) | \
	 WC_CG_LOAD(0x64, CG_MSKCTRL))
static_assert(WC_CG_WNDORG_CLIP_MASK_GROUP == 0x64000103u, "bank group");
#define WC_CG_ACCUM_CLEAR_WINDOW_GROUP \
	(WC_CG_LOAD_RANGE(0x64, CG_WNDORG, CG_DSKTPCLPCTRL) | \
	 WC_CG_LOAD_RANGE(0x64, CG_MSKCTRL, CG_ACCUMBUFBASE))
static_assert(WC_CG_ACCUM_CLEAR_WINDOW_GROUP == 0x64000703u, "bank group");
#define WC_CG_PLSCTRL_FASTCLREN_GROUP \
	(WC_CG_LOAD(0x64, CG_PLSCTRL) | \
	 WC_CG_LOAD(0x64, CG_FASTCLREN))
static_assert(WC_CG_PLSCTRL_FASTCLREN_GROUP == 0x64004200u, "bank group");
#define WC_CG_DEFAULT_SYSTEM_GROUP \
	(WC_CG_LOAD_RANGE(0x64, CG_WNDORG, CG_PLSCTRL) | \
	 WC_CG_LOAD_RANGE(0x64, CG_MSBUFRDBASE, CG_FASTCLRIMGEN))
static_assert(WC_CG_DEFAULT_SYSTEM_GROUP == 0x6400f3ffu, "bank group");
#define WC_CG_PLSCTRL_PIXELBUFRDBASE_GROUP \
	(WC_CG_LOAD(0x64, CG_PLSCTRL) | \
	 WC_CG_LOAD(0x64, CG_PIXELBUFRDBASE))
static_assert(WC_CG_PLSCTRL_PIXELBUFRDBASE_GROUP == 0x64080200u, "bank group");
#define WC_CG_PLSCTRL_PIXELBUFWRTBASE_PIXELBUFRDBASE_GROUP \
	(WC_CG_LOAD(0x64, CG_PLSCTRL) | \
	 WC_CG_LOAD(0x64, CG_PIXELBUFWRTBASE) | \
	 WC_CG_LOAD(0x64, CG_PIXELBUFRDBASE))
static_assert(WC_CG_PLSCTRL_PIXELBUFWRTBASE_PIXELBUFRDBASE_GROUP == 0x64080a00u, "bank group");
#define WC_CG_ACCUMBUFBASE_PIXELBUFRDBASE_GROUP \
	(WC_CG_LOAD_RANGE(0x64, CG_ACCUMBUFBASE, CG_PIXELBUFWRTBASE) | \
	 WC_CG_LOAD(0x64, CG_PIXELBUFRDBASE))
static_assert(WC_CG_ACCUMBUFBASE_PIXELBUFRDBASE_GROUP == 0x64080c00u, "bank group");
#define WC_CG_INIT_SYSTEM_GROUP \
	(WC_CG_LOAD_RANGE(0x64, CG_WNDORG, CG_MSBUFWRTBASE) | \
	 WC_CG_LOAD(0x64, CG_PIXELBUFRDBASE))
static_assert(WC_CG_INIT_SYSTEM_GROUP == 0x64083fffu, "bank group");

/* IEEE-754 binary32 words in the vendor default images and light payloads
 * (docs/09-geometry-engine.md sections 9.12-9.13; porting-guide 14.9.2).
 * These are bits, not floating expressions evaluated by the host compiler. */
#define WC_F32_ONE                     0x3f800000u
#define WC_F32_HALF                    0x3f000000u
#define WC_F32_POINT_TWO               0x3e4ccccdu
#define WC_F32_POINT_EIGHT             0x3f4ccccdu
#define WC_F32_NEG_ONE                 0xbf800000u
#define WC_F32_NEG_TWO                 0xc0000000u
#define WC_F32_255                     0x437f0000u

/* Proven complete words; unknown subfields are deliberately not decoded.
 * Sources: command-stream sections 8.3/8.4; geometry-engine 9.12/9.13;
 * fragment-pipeline 10.17; buffers-and-presentation 12.6/12.7. */
#define WC_CG_LOAD_TEX_STAGE(stage, mask) \
	(WC_CG_OPCODE(WC_CG_OP_LOAD_TEX_STAGE_REGISTERS) | \
	 (unsigned int)(stage) << 16 | (unsigned int)(mask))
#define WC_CG_LOAD_FAST_CLEAR_GRADIENT \
	(WC_CG_OPCODE(WC_CG_OP_LOAD_FAST_CLEAR_GRADIENT_REGS) | 0x7fu)
#define WC_CG_LOAD_COLOR_MATRIX        WC_CG_OPCODE(WC_CG_OP_LOAD_COLOR_MATRIX)
#define WC_CG_LOAD_COLOR_MATRIX_BIAS   (WC_CG_LOAD_COLOR_MATRIX | 1u)
#define WC_CG_RECTANGLE_2D             WC_CG_OPCODE(WC_CG_OP_RECTANGLE_2D)
#define WC_CG_RECTANGLE_2D_ABSOLUTE    (WC_CG_RECTANGLE_2D | 1u)
#define WC_CG_MSAA_CLEAR               0x13800000u
#define WC_CG_SWAP_IMAGE              0x13010000u
#define WC_CG_FRAGMENT_FLUSH_READ     0x4170108cu
#define WC_CG_ACCUM_COPY              0x33f01008u
#define WC_CG_ADTST_DEPTH_WRITE       0x80000000u
#define WC_CG_ADTST_RESET_VISIBILITY  0x00f00000u
#define WC_CG_DLCTRL_COPY             0x00330000u
#define WC_CG_MSKCTRL_TRUECOLOR       0x00030000u
#define WC_TC_LOAD_BDU_DEFAULTS       0x48000000u
#define WC_TC_LOAD_VERTEX_DEFAULTS    0x10800382u
#define WC_TC_LOAD_WCS_INSTRUCTION    0xa0000001u

/* Per-attribute commands, vendor __TC*Cmds tables (geometry-engine 9.12,
 * command-stream 8.11).  Material records distinguish front/back by bit 9. */
#define WC_TC_ATTRIBUTE_NORMAL        0x30001003u
#define WC_TC_ATTRIBUTE_TEXCOORD0      0x30002002u
#define WC_TC_ATTRIBUTE_TEXCOORD1      0x3000f002u
#define WC_TC_ATTRIBUTE_RGB            0x30004003u
#define WC_TC_ATTRIBUTE_RGBA           0x30004004u
#define WC_TC_MATERIAL_FRONT_AMBIENT   0x30005603u
#define WC_TC_MATERIAL_FRONT_DIFFUSE   0x30006604u
#define WC_TC_MATERIAL_FRONT_SPECULAR  0x30007603u
#define WC_TC_MATERIAL_FRONT_EMISSION  0x30008603u
#define WC_TC_MATERIAL_FRONT_SHININESS 0x30009601u
#define WC_TC_MATERIAL_BACK_AMBIENT    0x30005403u
#define WC_TC_MATERIAL_BACK_DIFFUSE    0x30006404u
#define WC_TC_MATERIAL_BACK_SPECULAR   0x30007403u
#define WC_TC_MATERIAL_BACK_EMISSION   0x30008403u
#define WC_TC_MATERIAL_BACK_SHININESS  0x30009401u


/* Payload fields proved by the corresponding vendor producers; names are
 * the fields in docs/09-geometry-engine.md sections 9.6/9.12/9.13 and
 * docs/10-fragment-pipeline.md sections 10.5/10.8/10.14. */
#define WC_TC_CULL_CCW                 0x408000f8u
#define WC_TC_CULL_CW                  0xc00000f8u
#define WC_TC_CULL_TWO_SIDED_LIGHT     0x200u
#define WC_TC_CULL_DISABLED            0x100u
#define WC_TC_CULL_FRONT               0x4000u
#define WC_TC_CULL_BACK                0x15000u
#define WC_TC_IVA_NORMAL               0x800u
#define WC_TC_COLOR_MATERIAL           0x51000000u
#define WC_CG_STENCIL_WRAP_FAIL        0x10000000u
#define WC_CG_STENCIL_WRAP_ZFAIL       0x20000000u
#define WC_CG_STENCIL_WRAP_ZPASS       0x40000000u
#define WC_CG_GEOMETRY_MODE_SEPARATE_SPECULAR 0x00040000u
#define WC_CG_LINE_SMOOTH              0x80000000u
#define WC_CG_LINE_STIPPLE             0x40000f00u
#define WC_CG_LINE_STIPPLE_FACTOR      0x2000u
#define WC_TC_CLIP_OUTPUT_FN_OFFSET    0x9bu
#define WC_TC_CLIP_OUTPUT_FN_SPECULAR  0x94u
#define WC_CG_TEX_MAG_LINEAR           0x800u
#define WC_CG_TEX_MEMORY_FORMAT_MASK   0x70000000u
#define WC_CG_TEX_LOD_MIN              0xffff8400u
#define WC_CG_TEX_LOD_MAX              0x7c00u
#define WC_CG_TEX_LOD_BIAS_MASK        0x1ffu

/* Whole combine/operand words, without guessing their internal bit layout.
 * Every value is a row of docs/11-textures.md sections 11.10.2/11.10.3;
 * the operator variants below are section 11.10.7's vendor formulas. */
#define WC_CG_TEXCTRL_ALPHA0           0x80020000u
#define WC_CG_TEXCTRL_ALPHA1           0x80024000u
#define WC_CG_TEXCTRL_RGB0             0x80001000u
#define WC_CG_TEXCTRL_RGB1             0x80001200u
#define WC_CG_TEXCTRL_MODULATE0        0x80021000u
#define WC_CG_TEXCTRL_MODULATE1        0x80025200u
#define WC_CG_TEXCTRL_REPLACE0         0x80000108u
#define WC_CG_TEXCTRL_REPLACE1         0x80000129u
#define WC_CG_TEXCTRL_BLEND_RGB0       0x80081000u
#define WC_CG_TEXCTRL_BLEND_RGB1       0x80081200u
#define WC_CG_TEXCTRL_BLEND_RGBA0      0x800a1000u
#define WC_CG_TEXCTRL_BLEND_RGBA1      0x800a5200u
#define WC_CG_TEXCTRL_BLEND_INTENSITY0 0x810a1000u
#define WC_CG_TEXCTRL_BLEND_INTENSITY1 0x810a5200u
#define WC_CG_TEXCTRL_DECAL0           0x80601000u
#define WC_CG_TEXCTRL_DECAL1           0x80641200u
#define WC_CG_TEXOP_SOURCE0            0x00000081u
#define WC_CG_TEXOP_SOURCE1            0x00000082u
#define WC_CG_TEXOP_MODULATE           0x00000021u
#define WC_CG_TEXOP_ADD                0x00008281u
#define WC_CG_TEXOP_ENV_BLEND          0x00183221u
#define WC_CG_TEXOP_ENV_DECAL          0x00183231u
#define WC_CG_TEXOP_DOT3               0x302d0021u
#define WC_CG_TEX_COMBINE_ENABLE       0x80000000u
#define WC_CG_TEX_COMBINE_HEADER_MASK  0xf8000000u
#define WC_CG_TEX_COMBINE_SOURCE_MASK  0x1ffu


/* The remaining complete operator terms, verbatim from the scale/invert
 * columns of docs/11-textures.md section 11.10.7.  A name identifies a
 * vendor formula term, not an inferred meaning for each constituent bit. */
#define WC_CG_TEXOP_REPLACE_INV0        0x00030081u
#define WC_CG_TEXOP_REPLACE_SCALE2      0x00080081u
#define WC_CG_TEXOP_REPLACE_SCALE2_INV0 0x000b0081u
#define WC_CG_TEXOP_REPLACE_SCALE4      0x00090081u
#define WC_CG_TEXOP_REPLACE_SCALE4_INV0 0x000c0081u
#define WC_CG_TEXOP_MODULATE_INV0       0x00030021u
#define WC_CG_TEXOP_MODULATE_SCALE4     0x00010021u
#define WC_CG_TEXOP_MODULATE_SCALE4_INV0 0x00040021u
#define WC_CG_TEXOP_MODULATE_INV1       0x00180000u
#define WC_CG_TEXOP_MODULATE_SCALED     0x00080000u
#define WC_CG_TEXOP_MODULATE_SCALED_INV1 0x00200000u
#define WC_CG_TEXOP_SUBTRACT_TERM       0x00001000u
#define WC_CG_TEXOP_ADD_SCALE4          0x00018281u
#define WC_CG_TEXOP_ADD_SCALE4_INV0     0x00048281u
#define WC_CG_TEXOP_ADD_INV0            0x00038281u
#define WC_CG_TEXOP_ADD_INV1            0x00c00000u
#define WC_CG_TEXOP_ADD_SCALE4_TERM     0x00400000u
#define WC_CG_TEXOP_ADD_SCALE4_INV1     0x01000000u
#define WC_CG_TEXOP_ADD_SCALED          0x02080000u
#define WC_CG_TEXOP_SIGNED_INV1         0x00009281u
#define WC_CG_TEXOP_SIGNED_INV01        0x00008291u
#define WC_CG_TEXOP_SIGNED_TERM         0x01410000u
#define WC_CG_TEXOP_SIGNED_INV0_TERM    0x01440000u
#define WC_CG_TEXOP_SIGNED_INV01_TERM   0x01050000u
#define WC_CG_TEXOP_SIGNED_SCALE1       0x10000000u
#define WC_CG_TEXOP_INTERPOLATE         0x00003231u
#define WC_CG_TEXOP_INTERPOLATE_INV0    0x00033231u
#define WC_CG_TEXOP_INTERPOLATE_SCALED  0x00013231u
#define WC_CG_TEXOP_INTERPOLATE_SCALED_INV0 0x00043231u
#define WC_CG_TEXOP_INTERPOLATE_TERM    0x06000000u
#define WC_CG_TEXOP_INTERPOLATE_SCALE4  0x08080000u
#define WC_CG_TEXOP_INTERPOLATE_SCALE4_INV2 0x02200000u


/* Geometry function-table rows and texture target words: geometry-engine
 * sections 9.10/9.12/9.13/9.16; textures sections 11.7 and 11.11. */
#define WC_TC_CLIP_OUTPUT_FN_TEXTURED      0x91u
#define WC_TC_CLIP_OUTPUT_FN_FLAT          0x92u
#define WC_TC_CLIP_OUTPUT_FN_TEXTURED_FLAT 0x93u
#define WC_TC_CLIP_OUTPUT_FN_TWO_UNITS     0x96u
#define WC_TC_CLIP_OUTPUT_FN_TWO_UNITS_FLAT 0x97u
#define WC_TC_TEXCOORD_FN_PASSTHROUGH      0xa0u
#define WC_TC_TEXCOORD_FN_MATRIX           0xa1u
#define WC_TC_TEXCOORD_FN_OBJECT_LINEAR    0xa2u
#define WC_TC_TEXCOORD_FN_SPHERE_MAP       0xa4u
#define WC_TC_TEXCOORD_FN_GENERAL          0xa5u
#define WC_TC_TEXCOORD_FN_TWO_UNITS        0xa6u
#define WC_TC_LIGHT_FN_DIRECTIONAL        0x81u
#define WC_TC_LIGHT_FN_POSITIONAL         0x83u
#define WC_TC_LIGHT_FN_ATTENUATED         0x85u
#define WC_TC_LIGHT_TWO_SIDED             0x100u
#define WC_CG_LIGHT_STAGE                 0x00000600u
#define WC_CG_LIGHT_STAGE_SPECULAR        0x80000600u
#define WC_CG_TEX_TARGET_2D               0x20001000u
#define WC_CG_TEX_TARGET_3D               0x20002000u
#define WC_CG_TEX_TARGET_CUBE             0x10001050u
#define WC_TC_WRAP_TWO_UNITS             0x80000000u

/* Packed RGBA byte lanes used by __CGValidateFragmentRegisters
 * (fragment-pipeline section 10.8); canonical CLEAR uses AARRGGBB. */
#define WC_RGBA8_R_MASK                   0x000000ffu
#define WC_RGBA8_G_MASK                   0x0000ff00u
#define WC_RGBA8_B_MASK                   0x00ff0000u
#define WC_RGBA8_A_MASK                   0xff000000u
#define WC_RGBA8_RGB_MASK                 0x00ffffffu
#define WC_RGBA8_ALL_MASK                 0xffffffffu
#define WC_ARGB8_R_MASK                   WC_RGBA8_B_MASK
#define WC_ARGB8_G_MASK                   WC_RGBA8_G_MASK
#define WC_ARGB8_B_MASK                   WC_RGBA8_R_MASK
#define WC_ARGB8_A_MASK                   WC_RGBA8_A_MASK


/* WCRendInitializeContext alphaSize == 0: buffers-and-presentation 12.2.2. */
#define WC_CG_PLSCTRL_NO_ALPHA            0x80000000u


/* Read/copy and accumulation fields: buffers-and-presentation sections
 * 12.2.2, 12.6 and 12.8; fragment-pipeline sections 10.17 and 10.22. */
#define WC_CG_GEOMETRY_MODE_READ          0x00201000u
#define WC_CG_GEOMETRY_MODE_READ_ZOOM     0x00201800u
#define WC_CG_GEOMETRY_MODE_FASTCLEAR_FILL 0x00200000u
#define WC_CG_PLSCTRL_DRAW_FORMAT_MASK    0x0000001cu
#define WC_CG_PLSCTRL_DRAW_ACCUM          0x00000018u
#define WC_CG_PLSCTRL_READ_FORMAT_MASK    0x00000700u
#define WC_CG_PLSCTRL_READ_ACCUM          0x00000600u
#define WC_CG_PLSCTRL_READ_DRAW_FORMAT_MASK 0x0000071cu
#define WC_CG_PLSCTRL_READ_DRAW_ACCUM     0x00000618u
#define WC_CG_PLSCTRL_READ_SELECTION_MASK 0x00002700u
#define WC_CG_PLSCTRL_READ_IMAGE0         0x00000100u
#define WC_CG_PLSCTRL_READ_IMAGE1         0x00000200u
#define WC_CG_PLSCTRL_READ_IMAGE_XOR      0x00000300u
#define WC_CG_PLSCTRL_DISPLAY_IMAGE1      0x02000208u
#define WC_CG_PLSCTRL_IMAGE0              0x00000104u
#define WC_CG_PLSCTRL_IMAGE1              0x00000208u
#define WC_CG_BLEND_ONE_ONE              0x00001111u
#define WC_CG_ADTST_DEPTH_FUNCTION_MASK   0x00070000u
#define WC_CG_DLCTRL_ROP_MASK            0x00ff0000u
#define WC_CG_ROUTING_READ_ALL           0x0000ff00u
#define WC_CG_ZOOM_ONE                   0x00080000u
#define WC_CG_ZOOM_TWO                   0x00100000u
#define WC_CG_COPY_PIXELS                0x33f01300u
#define WC_CG_CONTROL_PLANES_FILL        0x13000000u
#define WC_CG_CONTROL_PLANES_ENABLE_MASK 0x00ff0000u


/* Pixel-conversion records and copy setup, from the producers cited in
 * buffers-and-presentation 12.8, textures 11.14.6 and fragment-pipeline 10.5.4.
 * The viewport companion is -0.5 * 2048 (geometry-engine 9.4). */
#define WC_TC_LOAD_PIXEL_CONVERSION       0x1c9f8003u
#define WC_TC_LOAD_PIXEL_TILE             0x109f4007u
#define WC_CG_VIEWPORT_ORIGIN             0xfffffc00u
#define WC_CG_ADTST_DEPTH_ALWAYS          0x00070000u
#define WC_CG_ADTST_DEPTH_MASK            0x80070000u
#define WC_CG_ADTST_VALID_MASK            0x800707ffu
#define WC_CG_STENCIL_ALWAYS_FULL_MASK    0x0e00ff00u
#define WC_CG_STENCIL_WRITE_MASK          0x0000ff00u
#define WC_F32_TEXCOPY_ROUNDING_BIAS      0x3efff000u
#define WC_CG_TEXCOPY_SETUP               0x000010f0u
#define WC_CG_COPY_TEXELS                 0x37000008u
#define WC_CG_GEOMETRY_MODE_COLOR_MATRIX  0x00000010u

/* Alias the same captured terms for INTERPOLATE's own arguments, instead
 * of describing its argument 2 with MODULATE's argument-1 name (11.10.7). */
#define WC_CG_TEXOP_INTERPOLATE_INV1       0x00c00000u
#define WC_CG_TEXOP_INTERPOLATE_INV2       0x00180000u
#define WC_CG_TEXOP_INTERPOLATE_SCALED_INV1 0x01000000u
#define WC_CG_TEXOP_INTERPOLATE_SCALED_TERM 0x00400000u

/* Vertex-mode polygon bits are independent of the texture/fog fields
 * (geometry-engine sections 9.8/9.9); fragment masks are unions of named
 * enables, not a claim that the validator may accept other combinations. */
#define WC_TC_VERTEX_MODE_POLYGON_MASK \
	(WC_TC_VERTEX_MODE_LINE | WC_TC_VERTEX_MODE_FILL)
#define WC_CG_GEOMETRY_FRAGMENT_MASK \
	(WC_CG_GEOMETRY_MODE_FLAT | WC_CG_GEOMETRY_MODE_SCISSOR | \
	 WC_CG_GEOMETRY_MODE_ALPHA_TEST | WC_CG_GEOMETRY_MODE_DEPTH_TEST | \
	 WC_CG_GEOMETRY_MODE_BLEND | WC_CG_GEOMETRY_MODE_SEPARATE_SPECULAR)
#define WC_CG_GEOMETRY_FRAGMENT_STENCIL_FOG_MASK \
	(WC_CG_GEOMETRY_FRAGMENT_MASK | WC_CG_GEOMETRY_MODE_STENCIL | \
	 WC_CG_GEOMETRY_MODE_FOG)


/* Raster-position state groups for __TCDrawPixelsDepth, decoded through
 * the same bank formula (fragment-pipeline section 10.5.4). */
#define WC_CG_RASTER_POSITION_COLOR_GROUP \
	(WC_CG_LOAD_RANGE(0x61, CG_GCR, CG_VPYOFF) | \
	 WC_CG_LOAD(0x61, CG_PCI_FG_COLOR))
static_assert(WC_CG_RASTER_POSITION_COLOR_GROUP == 0x61080007u, "pixel position");


/* Captured 2D host upload word: 2d-engine section 5.12.1.  Its low
 * operand bits remain undecoded.  IEEE fields below are binary32 arithmetic,
 * used by the validator, not undocumented hardware enables. */
#define WC_CG_HOST_IMAGE_WRITE          0x31701080u
#define WC_F32_SIGN_BIT                 0x80000000u
#define WC_F32_EXPONENT_MASK            0x7f800000u
#define WC_F32_128                      0x43000000u
#define WC_F32_ONE_POINT_FIVE           0x3fc00000u
#define WC_CG_BLEND_EQUATION_MASK        0xffff0000u
#define WC_CG_STENCIL_RESERVED          0x80000000u
#define WC_CG_MSBUF_BASE_TEMPLATE        0x80000000u
#define WC_TC_VERTEX_EXEC_FUNCTION_MASK 0x0fc00000u
#define WC_CG_TEX_MAP_ADDRESS_MASK       0x00fffff8u


/* Packed fields used by the GL adapter (buffers-and-presentation 12.8):
 * coordinate halves, byte lanes, and the exact s12.19 zoom limits.  Byte
 * lanes have no implied colour order; native RGBA and canonical ARGB use
 * the separate format-specific names above. */
#define WC_CG_COORD_MASK               0xffffu
#define WC_BYTE_MASK(lane)             (0xffu << ((lane) * 8u))
#define WC_WORD_LOW24_MASK             0x00ffffffu
#define WC_CG_ZOOM_FRACTION_MASK       0x0007ffffu
#define WC_CG_ZOOM_INTEGER_MAX         0xfffu


/* Remaining documented field masks: geometry-engine 9.12, textures
 * 11.8/11.9, fragment-pipeline 10.4/10.14 and command-stream 8.11.
 * Policy masks are composed from these fields at the validator use sites. */
#define WC_TC_LIGHT_COUNT_MASK           0x0001f800u
#define WC_TC_LIGHT_WRAP_MASK            0x000000f0u
#define WC_TC_LIGHT_NORMALIZE            0x00000001u
#define WC_TC_LIGHT_LOCAL_VIEWER         0x00000004u
#define WC_TC_LIGHT_CONTROL_MASK \
	(WC_TC_LIGHT_COUNT_MASK | WC_TC_LIGHT_WRAP_MASK | \
	 WC_TC_LIGHT_TWO_SIDED | WC_TC_LIGHT_NORMALIZE | WC_TC_LIGHT_LOCAL_VIEWER)
#define WC_CG_TEX_FILTER_LAST_MASK       0x00000ff0u
#define WC_CG_TEX_TARGET_CUBE_BASE       0x10001000u
#define WC_CG_TEX_CONFIG_WRAP_2D_MASK    0x001b0000u
#define WC_CG_TEX_CONFIG_WRAP_3D_MASK    0x00db0000u
#define WC_CG_ADTST_ALPHA_MASK           0x000007ffu
#define WC_CG_LINE_STIPPLE_ENABLE        0x40000000u
#define WC_CG_LINE_VALID_MASK            0xc01fefffu
#define WC_CG_LINE_FILTER_AA_QUALITY     0x00008991u
#define WC_TC_BEGIN_COUNT_MASK          0x000001ff
#define WC_TC_TEXTURE_WRAP_DEFAULT      0x00000008u
#define WC_TEX_ADDRESS_BANK1             0x80000000u
#define WC_TEX_ADDRESS_LOCAL_MASK        0x7fffffffu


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
static_assert(WC_CG_LOAD_RANGE(0x61, CG_DEPTHFACTOR, CG_208E) == 0x61006000u,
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
	       WC_CG_LOAD_RANGE(0x61, CG_DEPTHFACTOR, CG_208E) |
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
static_assert(WC_CG_TEX_CUBE_ADDR_HEADER == 0x620001f8u,
	      "0x620001f8 = the vendors' cube faces at map slots 0..5");
static_assert((WC_CG_LOAD_RANGE(0x62, CG_TXTCFG, CG_TXTBDRCLR) |
	       WC_CG_LOAD(0x62, CG_20AC)) == 0x62100003u,
	      "0x62100003 = the bootstrap's texture group");
static_assert((WC_CG_LOAD_RANGE(0x62, CG_TXTCFG, CG_TXTMAP15BASEADD) |
	       WC_CG_LOAD(0x62, CG_20AD)) == 0x6227ffffu,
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
static_assert(WC_CG_LOAD(0x63, CG_20C7) == 0x63800000u,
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

/* The hardware fast clear (docs/10-fragment-pipeline.md section 10.17).
 * The five dedicated registers are a contiguous run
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
