/* SPDX-License-Identifier: GPL-2.0 */
/*
 * wildcat_regs.h — shared hardware core for the 3DLabs Wildcat 4 /
 * Sun XVR-1200: register offsets, ternary ROP codes, the JFB 2D command
 * engine helper, CLUT encoding and the OBP scanout-layout reads.
 *
 * Header-only (everything is `static inline`) on purpose: the fbdev driver
 * (wildcat.ko, wildcat_drv.c) and the DRM/KMS driver (wildcat_kms.ko,
 * wildcat_kms.c) share these hardware facts WITHOUT an exported-symbol
 * dependency between the two modules. Both match PCI 3d3d:07a2 and only ONE
 * is ever bound at a time, so there is no runtime coupling — just a single
 * source of truth for the register map and the proven command-stream framing.
 *
 * Every value here is backed by hardware evidence — see
 *   findings/phase2_jfb_register_map.md          (register offsets)
 *   findings/phase3_command_stream/              (JFB 2D packet framing/opcodes)
 *   findings/phase5_display/                     (CLUT / DPMS / scanout layout)
 * Do NOT add a register or opcode here without a citable source.
 */
#ifndef _WILDCAT_REGS_H_
#define _WILDCAT_REGS_H_

#include <linux/io.h>
#include <linux/delay.h>
#include <linux/types.h>

/* ---- Display-engine registers (offsets within the register BAR = fn0 BAR1) */
#define WC_JFB_ENGINE	0x6000	/* Cougar/JFB 2D command FIFO (PIO) */
#define WC_STATUS	0x8044
#define WC_STATUS_DONE	0x00000004	/* 2D engine idle/done */
#define WC_RESOLUTION	0x8070	/* (h-1)<<16 | (w-1) */
#define WC_CONFIG	0x8074	/* bits 23:16 = log2(stride in px) */
#define WC_FB32_ADDR0	0x8078	/* 32bpp IMAGE scanout buffer 0 (bus addr) */
#define WC_FB32_ADDR1	0x807c	/* 32bpp IMAGE scanout buffer 1 (bus addr) */
#define WC_FB8_ADDR0	0x8080	/* 8bpp overlay scanout buffer 0 (bus addr) */
#define WC_FB8_ADDR1	0x8084	/* 8bpp overlay scanout buffer 1 (bus addr) */
#define WC_COLOR_MODE0	0x809c	/* per-pixel-index colour-mode table, 4 entries */
#define WC_CMAP_INDEX	0x80bc
#define WC_CMAP_DATA	0x80c0	/* 10 bits/channel, packed B:G:R */
#define WC_MISR		0x80c8	/* frame signature: write 0 arms, bit31 valid */
#define WC_DPMS_STATE	0x80e4	/* 0=off 1=suspend 2=standby 3=on */
#define WC_DPMS_ON	3

/* CSR (WC_STATUS) vblank handshake bits (M5 CMC write window) */
#define WC_STATUS_VRT_EN	0x00010000	/* enable vblank flag */
#define WC_STATUS_VRT_PEND	0x01000000	/* vblank pending (w1c) */
#define WC_STATUS_KEEP		0x007f000b	/* bits preserved on write */

/* 32bpp multisample-image colour-mode descriptor (EXPERIMENTAL, KNOWN BROKEN —
 * see findings/phase5_display/phase5_modeset.md §"M5 CORRECTION"). */
#define WC_CMC_IMAGE32	0x00010000

/* ---- Ternary ROP codes + blit direction for the JFB 2D engine ------------ */
#define WC_ROP_CLEAR	0x00000000
#define WC_ROP_COPY	0x00330000
#define WC_ROP_SET	0x00ff0000
#define WC_BLT_BACKWARDS_Y	(0x08 | 0x02)
#define WC_BLT_BACKWARDS_X	(0x04 | 0x01)
#define WC_COORDS(x, y)	(((u32)(y) << 16) | ((x) & 0xffff))

/* ---- JFB 2D command engine (PIO) ----------------------------------------- */

/* Poll WC_STATUS.DONE. Returns the remaining loop count (nonzero) on success,
 * 0 on timeout. Proven M3 path (findings/phase3_command_stream). */
static inline int wc_rop_wait(void __iomem *regs)
{
	int i;

	for (i = 1000000; i != 0; i--) {
		if (readl(regs + WC_STATUS) & WC_STATUS_DONE)
			break;
		udelay(1);
	}
	return i;
}

/* Emit one full JFB 2D ROP packet: framing + SPR/SPLR routing + rop_common +
 * primitive descriptor + coords + end framing. The engine operates on the
 * logical framebuffer, so a single op updates BOTH WID scanout buffers (no
 * checkerboard, no 2x mirror needed). Opcodes/framing constants are proven on
 * silicon (findings/phase3_command_stream/phase3_opcode_table.md; independently
 * confirmed by NetBSD wcfb_rop_jfb / OpenBSD ifb).
 *
 * (sx,sy)->(dx,dy) copy a w*h rectangle in *screen coordinates*; for a fill,
 * pass src == dst and rop = WC_ROP_CLEAR/WC_ROP_SET with the desired planemask.
 * Overlapping copies pick a backwards scan direction automatically. Caller must
 * wc_rop_wait() before issuing (engine idle) and after (op retired). */
static inline void wc_rop_jfb(void __iomem *regs, int sx, int sy,
			      int dx, int dy, int w, int h,
			      u32 rop, u32 planemask)
{
	const u32 spr = 0x54ff0303, splr = 0x5c0000ff;
	void __iomem *reg = regs + WC_JFB_ENGINE;
	int dir = 0;

	if (sy < dy) { sy += h - 1; dy += h; dir |= WC_BLT_BACKWARDS_Y; }
	if (sx < dx) { sx += w - 1; dx += w; dir |= WC_BLT_BACKWARDS_X; }

	writel(0x00400016, reg); writel(0x5b000002, reg); writel(0x5a000000, reg);
	writel(spr, reg); writel(splr, reg);
	writel(0x61000001, reg); writel(0, reg); writel(0x6301c080, reg);
	writel(0x80000000, reg); writel(rop, reg); writel(planemask, reg);
	writel(0, reg); writel(0x64000303, reg); writel(WC_COORDS(0, 0), reg);
	writel(0, reg); writel(0x00030000, reg); writel(0x2200010d, reg);
	writel(0x33f01000 | dir, reg); writel(WC_COORDS(dx, dy), reg);
	writel(WC_COORDS(w, h), reg); writel(WC_COORDS(sx, sy), reg);
	writel(0x5a000001, reg); writel(0x5b000001, reg);
}

/* The 8bpp overlay treats pixel value 0xff as a TRANSPARENCY KEY — the RAMDAC
 * shows the image plane beneath instead of CLUT[0xff]. Proven on XVR-1200 hw
 * (only 0xff is transparent; 0xfe renders opaque). So the highest opaque RGB332
 * index is 0xfe; a straight-through 8bpp index path must avoid emitting 0xff. */
#define WC_RGB332_OPAQUE_MAX	0xfe

/* ---- CLUT ---------------------------------------------------------------- */

/* Pack a CLUT entry from 10-bit channels: (B<<20)|(G<<10)|R. Matches the
 * e3d/fbdev encoding (findings/phase5_display). */
static inline u32 wc_clut_pack(u32 r10, u32 g10, u32 b10)
{
	return ((b10 & 0x3ff) << 20) | ((g10 & 0x3ff) << 10) | (r10 & 0x3ff);
}

/* Write one CLUT entry (index -> WC_CMAP_INDEX, value -> WC_CMAP_DATA).
 * Not serialised; callers that race setcolreg must hold their own lock. */
static inline void wc_clut_write(void __iomem *regs, int index, u32 val)
{
	writel(index, regs + WC_CMAP_INDEX);
	writel(val, regs + WC_CMAP_DATA);
}

/* Load a fixed RGB 3-3-2 ramp so an 8bpp index (bits 7:5=R 4:2=G 1:0=B) shows
 * colour. Used by the KMS driver's XRGB8888->RGB332 scanout path. */
static inline void wc_load_332_clut(void __iomem *regs)
{
	int i;

	for (i = 0; i < 256; i++) {
		u32 r3 = (i >> 5) & 7, g3 = (i >> 2) & 7, b2 = i & 3;

		wc_clut_write(regs, i, wc_clut_pack(r3 * 1023 / 7,
						    g3 * 1023 / 7,
						    b2 * 1023 / 3));
	}
}

/* ---- scanout layout ------------------------------------------------------ */

struct wc_layout {
	u32 width, height;	/* visible pixels */
	u32 stride_px;		/* hw scanout stride in pixels */
	u32 buf0, buf1;		/* byte offsets into BAR0 of the 8bpp scanout pair */
};

/* Read the OBP-programmed geometry + the 8bpp overlay scanout buffer pair.
 * barlow = low 32 bits of BAR0's bus address (the scanout ADDR regs hold bus
 * addresses; subtract to get an offset into the mapped aperture). */
static inline void wc_read_layout_8bpp(void __iomem *regs, u32 barlow,
				       struct wc_layout *l)
{
	u32 res = readl(regs + WC_RESOLUTION);
	u32 cfg = readl(regs + WC_CONFIG);

	l->width     = (res & 0xffff) + 1;
	l->height    = (res >> 16) + 1;
	l->stride_px = 1u << ((cfg >> 16) & 0xff);
	l->buf0      = readl(regs + WC_FB8_ADDR0) - barlow;
	l->buf1      = readl(regs + WC_FB8_ADDR1) - barlow;
}

#endif /* _WILDCAT_REGS_H_ */
