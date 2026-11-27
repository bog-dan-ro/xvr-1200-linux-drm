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
 *   docs/02-register-map.md                      (register offsets)
 *   docs/05-2d-engine.md                         (2D packet framing/opcodes)
 *   docs/04-display-and-modeset.md               (CLUT / DPMS / scanout layout)
 * Do NOT add a register or opcode here without a citable source.
 */
#ifndef _WILDCAT_REGS_H_
#define _WILDCAT_REGS_H_

#include <linux/io.h>
#include <linux/delay.h>
#include <linux/types.h>

/* The Cougar register map and the bank-load formula (WC_CG_LOAD & friends).
 * Kernel-side users reach it through wildcat_kms.h, which includes this file. */
#include "wildcat_cougar_regs.h"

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

/* CSR (WC_STATUS) vblank handshake bits (the CMC write window) */
#define WC_STATUS_VRT_EN	0x00010000	/* enable vblank flag */
#define WC_STATUS_VRT_PEND	0x01000000	/* vblank pending (w1c) */
#define WC_STATUS_PAUSE_PEND	0x10000000	/* paused-DMA pending (w1c) */
#define WC_STATUS_KEEP		0x007f000b	/* bits preserved on write */

/* ---- Cougar request-processor status / diagnostic ports -------------------
 * WC_STATUS (byte 0x8044) IS the Cougar's CG_CSR, word 0x2011: the vendor
 * kernel driver's own /proc dump prints it as "Cougar:%ld CSR:  0x%08lx" and
 * decodes bit 0x4 = idle (our WC_STATUS_DONE, "Cougar:%ld is not idle"),
 * 0x100 = "Cougar:%ld has a request error", and 0x10 = request data present --
 * which it then peeks out of word 0x2013, up to ten words, re-reading CG_CSR
 * between each. Word 0x2012 is printed as "Cougar:%ld Last Valid Header".
 * All three from WCReadProcStatus@0x27362 in the RHEL3 wildcat_driver.o
 * (docs/02-register-map.md, the status and diagnostic registers; it names 0x2012
 * __CG_REG_LAST_VALID_REQUEST_HEADER).  BAR1 byte offset == word index * 4.
 *
 * NOTE the vendor re-routes the GSR to ONE cougar (0x101 << i | 0x10f0000)
 * before reading these, and restores the entry value afterwards; a read taken
 * under a multi-cougar routing is not attributable to a single cougar. */
#define WC_CG_LAST_VALID_HDR	0x8048	/* 0x2012 last header the Cougar took */
#define WC_CG_REQ_FIFO		0x804c	/* 0x2013 request-FIFO port -- a read POPS */
#define WC_CSR_REQ_DATA		0x00000010	/* request data present (0x804c) */
#define WC_CSR_REQ_ERR		0x00000100	/* request error */

/* Scanout-position readbacks.  Both are named in the vendor's own register dump
 * (WCDumpRegs / WCReadProcCougarReg -- __CG_REG_FRAME_LINE and
 * __CG_REG_MULTIVIEW_DRAW_STATISTICS), which is what makes them safe to read;
 * see docs/02-register-map.md.
 *
 * 0x2059 is READ-ONLY: nothing in nine vendor binaries writes it.  Its layout is
 * decoded from the kernel's CGFrameTracking@0x3bcda arithmetic, calibrated by
 * CGBeginFrameTracking@0x22196 which fills nFrameLC from dwCachedVBlankEndP5
 * (total lines per frame) and nVerticalBlankLC from dwCachedVBlankWidthP5 --
 * so the units are SCANLINES (docs/02-register-map.md section 2.15).
 * Bits [31:21] are unproven.
 *
 * WARNING: do NOT copy CGFrameTracking's routing.  It reads 0x2059 under GSR
 * 0x010f01ff, which is FATAL on the XVR-1200 -- that routing makes the 0x6000
 * FIFO bounce host writes into a Cheetah deferred bus-error panic (see
 * WC_GSR_BOOT above).  CGGetFrameUsage@0x220c0 uses the safe per-head form
 * (0x101 << head*bitsPerHead) | 0x10f0000 instead.
 *
 * B1 discharged the 0x2014 CG_FRMLN comparison on XVR-1200 silicon: low 16
 * bits count half-lines through exactly 2*vtotal, bits 20:16 are a five-bit
 * frame counter, and bit 21 remains unknown.  V1a reads it for precise DRM
 * vblank timestamps; it is never written.  The masks and pure decoder live in
 * wildcat_scanout.h.
 */
#define WC_CG_FRAME_LINE	0x8050	/* 0x2014 CG_FRMLN -- scanout read */
#define WC_CG_DRAW_STAT		0x8164	/* 0x2059 CG_MVDRAWSTAT, read-only */
#define WC_DRAWSTAT_LINE	0x0000ffff	/* scan line within the frame */
#define WC_DRAWSTAT_FRAME	0x000f0000	/* frame counter since tracking began */
#define WC_DRAWSTAT_MISSED	0x00100000	/* sticky missed/overflow flag */

/* ---- Mode-set registers (phase5 modeset RE) ------------------------------
 * Sources: /solaris9/jfb jfb_load_sync_regs@0x120d04, jfb_video_layout,
 * jfb_multiview_init, DetermineConfiguration3 (all decompiled + the computed
 * values verified byte-exact against the live OBP-programmed XVR-1200 —
 * docs/04-display-and-modeset.md section 4.9).  BAR1 byte offset ==
 * CG word index * 4 throughout (display window regs carry the CG_* names of
 * docs/02-register-map.md; a few are unnamed in every binary and stay numeric).
 */
#define WC_CG_GSR		0x8040	/* 0x2010 subsystem routing */
#define WC_CG_RESOLVER		0x805c	/* 0x2017 CG_RESOLVER_CONTROL */
#define WC_CG_MSLINK0		0x8060	/* 0x2018 multisample link bank 0 */
#define WC_CG_MSLINK1		0x8064	/* 0x2019 */
#define WC_CG_CLIP_LOW		0x8068	/* 0x201a CG_DISPLAY_CLIP_LOW */
#define WC_CG_CLIP_HIGH		0x806c	/* 0x201b CG_DISPLAY_CLIP_HIGH */
/* 0x8070 WC_RESOLUTION == 0x201c CG_DIRECT_ACCESS_DESKTOP_SIZE,
 * 0x8074 WC_CONFIG     == 0x201d CG_DIRECT_ACCESS_CONFIGURATION,
 * 0x8078..0x8084       == 0x201e..0x2021 IMAGE/OVERLAY buffer bases (above) */
#define WC_CG_DEPTH_ADDR	0x8088	/* 0x2022 depth buffer base */
#define WC_CG_STENCIL_ADDR	0x808c	/* 0x2023 stencil buffer base */
#define WC_CG_INVALID_ADDR	0x8090	/* 0x2024 fb-invalid base */
#define WC_CG_CURSOR_CTRL	0x80ac	/* 0x202b CG_CURSOR_CONTROL: 0x60000 | clipY<<8 | clipX */
#define WC_CG_CURSOR_POS	0x80b0	/* 0x202c CG_CURSOR_POSITION: y<<16 | x; bit31=off */
#define WC_CG_CURSOR_SHAPE	0x80b4	/* 0x202d CG_CURSOR_SHAPE_DATA: 128-dword auto-inc port */
#define WC_CG_CURSOR_PALETTE	0x80b8	/* 0x202e CG_CURSOR_PALETTE_DATA: 0x80000000 reset, then colors */
#define WC_CURSOR_ENABLE	0x00060000	/* CURSOR_CONTROL enable/mode bits */
#define WC_CURSOR_OFF		0x80000000	/* CURSOR_POSITION bit31 = cursor off */
#define WC_CURSOR_PAL_RESET	0x80000000	/* CURSOR_PALETTE_DATA index reset */
#define WC_CURSOR_SIZE		32		/* hw cursor is 32x32 (WCInitHWCursor) */
#define WC_CURSOR_SHAPE_DWORDS	128		/* 32x32 * 4bpp = 512 B = 128 dwords */
#define WC_CG_RAMDAC_CTRL	0x80c4	/* 0x2031 CG_RAMDAC_CONTROL */
#define WC_CG_DOG_TRACK		0x80cc	/* 0x2033 CG_DOG_TRACK_TIMING (GSR strobe) */
#define WC_CG_FIFO_DA_CTRL	0x80d0	/* 0x2034 CG_PIXEL_FIFO_DIRECT_ACCESS_CONTROL */
#define WC_CG_FIFO_CTRL		0x80d4	/* 0x2035 CG_PIXEL_FIFO_CONTROL */
#define WC_CG_TIMING_LATCH	0x80dc	/* 0x2037 (unnamed) timing commit strobe */
#define WC_CG_VTG_CTRL		0x80ec	/* 0x203b CG_VTG_CONTROL */
#define WC_VTG_CTRL_BASE	0x2		/* the vendor's base word... */
#define WC_VTG_CTRL_BIT18	0x40000		/* ...or 0x40002 on the boards that strap bit 18 (wc->vtg_bit18) */
#define WC_VTG_CTRL_HSYNC_POS	0x1000000	/* DRM_MODE_FLAG_PHSYNC */
#define WC_VTG_CTRL_VSYNC_POS	0x2000000	/* DRM_MODE_FLAG_PVSYNC */
#define WC_CG_VIDEO_CLK_CTRL	0x80f4	/* 0x203d CG_VIDEO_CLOCK_CONTROL */
#define WC_CG_HBLANK		0x80f8	/* 0x203e CG_HORIZONTAL_BLANK: total<<16|active, half-px */
#define WC_CG_HSYNC		0x80fc	/* 0x203f CG_HORIZONTAL_SYNC: end<<16|start, half-px */
#define WC_CG_HSHIFT_EN		0x8100	/* 0x2040 CG_HORIZONTAL_SHIFT_ENABLE */
#define WC_CG_VBLANK_P(i)	(0x8104 + (i) * 4) /* 0x2041.. P0..P5, half-lines */
#define WC_CG_VSYNC_P(i)	(0x811c + (i) * 4) /* 0x2047.. P0..P5, half-lines */
#define WC_CG_MVIEW_DONE	0x8134	/* 0x204d CG_MULTIVIEW_DONE_CONTROL */
#define WC_CG_MVIEW_ALIGN	0x8138	/* 0x204e CG_MULTIVIEW_PIXEL_ALIGN_CONTROL */
#define WC_CG_MSLINK2		0x8158	/* 0x2056 multisample link bank 2 */
#define WC_CG_MSLINK3		0x815c	/* 0x2057 */
#define WC_CG_UNBLANK0		0x81a8	/* 0x206a (unnamed) output unblank */
#define WC_CG_UNBLANK1		0x81ac	/* 0x206b */
/* Python/global block */
#define WC_PY_MVIEW_MODE	0x3188	/* 0xc62 multiview/genlock handshake */
#define WC_PY_MODE_ACK		0x31a0	/* 0xc68 mode-change ack */
#define WC_PY_INTERLACE		0x31bc	/* 0xc6f interlace control (pipe 0) */
/* 0xc70 clock source.  Bit 3 = head-0 display present, bit 5 = head-1 --
 * WCdoDDC@000189b2 gates the whole EDID attempt on them (mask 8 / 0x20 by
 * monitorIndex).  wcSetModeForScreen preserves both across its RMW.  The
 * separate flat-panel-connect INTERRUPT leaf that jfb_monitor_intr reads is
 * bit 1 of this same register (see WC_INTR_TOMCAT); the two readings are
 * compatible -- different bits, different jobs -- and both are cited. */
#define WC_PY_CLKSRC		0x31c0
#define WC_PY_CLKSRC_DISP0	0x00000008	/* head-0 display present */
#define WC_PY_CLKSRC_DISP1	0x00000020	/* head-1 display present */
/* Bit 1 latches on every monitor connect AND disconnect, on either head, and
 * is write-1-to-clear.  While it is latched the board sends NO video signal,
 * and the shared WC_INTR_TOMCAT group stays asserted.  Measured 2026-11-08
 * (findings/phase6_kms/connect_leaf_2026-11-08.md): a write of 0 leaves it
 * set; writing it back as 1, with no mode set, restored the picture at once.
 * jfb_monitor_intr@00124d0c ("detected FP connect") and RHEL3
 * WCInterruptRoutine@0003b8e8 both acknowledge it that way. */
#define WC_PY_CLKSRC_CONNECT	0x00000002
/* Bits 0 and 4: re-derived from bits 3 and 5 by both vendor handlers and by
 * the mode set.  Their meaning is NOT proved (setting bit 4 by hand changed
 * nothing on head 0, live or across a mode set); numeric on purpose. */
#define WC_PY_CLKSRC_BIT0	0x00000001
#define WC_PY_CLKSRC_BIT4	0x00000010
/* Video PLL bank (pipe 0 == shared bank; per-pipe stride (pipe<<2)*0x100) */
#define WC_PLL_DATA		0x40b0	/* 0x102c */
/*
 * 0x1030.  The load sequence is 0x1000 -> 10us -> 0, and 0x1000 is bit 12 of a
 * per-PLL load-enable mask: the sibling banks strobe 0x44c0 with 0x1000 and
 * 0x60c0 with 0x111 (bits 0/4/8, one per data word -- which word belongs to
 * which bit is not determined).
 *
 * Do NOT turn wc_pll_load() into a read-modify-write.  Across all four vendor
 * binaries this register has 38 stores and ZERO reads: wcSetModeForScreen@
 * 0001c157 (8) and jfb_load_sync_regs@00120d04 (12), every one of them a
 * literal 0x1000 or a literal 0 -- `stw %g0` on SPARC, `MOV ...,0x0` on x86.
 * Both vendors write literal 0 to end the strobe, in exactly the place we do.
 *
 * It reads back 0x01010005 on this board (bits 0, 2, 16, 24) with bit 12 -- the
 * only bit we drive -- CLEAR.  Those bits are not software state: our own
 * writel(0) runs on every modeset and they are set anyway, so a read-modify-
 * write would OR hardware status back into a load-enable mask, which is
 * strictly worse than the faithful replay.  What 0x01010005 MEANS is still
 * open; strap echo, write echo, data echo and any in-binary constant are all
 * refuted.  See docs/02-register-map.md section 2.16.
 *
 * Index trap: DDX pRegisters[0x1030] is 0x40c0, but jfb pCougarRegs[0x1030] is
 * 0x60c0 -- different bases, same index.
 */
#define WC_PLL_STROBE		0x40c0
/* Board config-header straps (byte reads; DetermineConfiguration3) */
#define WC_STRAP_NCOUGARS	0x32a4	/* & 0xf = total cougar count */
#define WC_STRAP_CLKGENC0	0x32b2	/* clkgen C0 MHz; SelectedClkGenCFreqTimes2 = *2 */
#define WC_STRAP_FLAGS		0x32b9	/* bit2: VTG bit18; bit4: shared PLL bank; bit7: suppress 1-cougar VCC bit1 */
#define WC_STRAP_VRAM		0x32d0	/* VRAM size in 16MB units */
/*
 * Texture-memory size strap.  WCDetermineWildcat4Configuration@00010d59 copies
 * 0x54 bytes from `hwConfig.pRegisters + 0xca8` (dword-indexed, so byte 0x32a0)
 * and switches on `(byte[0x40] >> 2) & 0xf` for dwTextureMemorySize.  Byte 0x40
 * of that block is 0x32a0 + 0x40; the base is pinned four independent ways by
 * the straps above (NCOUGARS 0x04, CLKGENC0 0x12, FLAGS 0x19, VRAM 0x30 all
 * land on their known addresses).  The same four bytes also compose
 * dwTextureMemoryControl = reg[0x2026] = CG_TEXTURE_MEMORY_CONTROL, whose bits
 * [31:28] are this very nibble.
 * docs/11-textures.md section 11.3.
 */
#define WC_STRAP_TEXMEM		0x32e0	/* (v >> 2) & 0xf -> texture memory size */

/* Bit-banged I2C buses (RE: /solaris9/jfb — jfb_lm75_* @0x1258d8.. and
 * ddc2_bit-bang + read_edid @0x11cce8..0x11d2a0). jfb addresses these via
 * softc->pCougarRegs which maps BAR1+0x2000 (ifb_attach regs_map_setup:
 * offset 0x2000 len 0xC000) — so its +0x11e4/+0x11b0 = BAR1 0x31e4/0x31b0,
 * in the Python/strap GPIO neighbourhood (live-verified: 0x31e4 idle reads
 * 0xcf = lines driven+sensed high). Register layout, per head nibble:
 *   drive:  bit0 = SDA, bit1 = SCL  (write drives BOTH; 1 = released/high)
 *   sense:  bit2 = SDA, bit3 = SCL  (actual line levels)
 * WC_I2C_SENSOR bit5 = thermal interrupt enable (jfb_thermal_arm).
 * WC_I2C_SENSOR carries the board's LM75 thermal sensor (7-bit addr 0x48;
 * jfb reads it at ~400kHz, delays in ns via drv_usecwait). WC_I2C_DDC is the
 * monitor DDC channel: head 0 = bits [3:0], head 1 = bits [7:4]; the vendor
 * read_edid does a standard DDC2 128-byte read from addr 0x50 with SCL
 * clock-stretching. */
#define WC_I2C_SENSOR		0x31e4	/* LM75 bus (pCougarRegs+0x11e4) */
#define WC_I2C_DDC		0x31b0	/* per-head DDC bus (pCougarRegs+0x11b0) */
#define WC_LM75_ADDR		0x48	/* jfb sends 0x90/0x91 = 0x48<<1 */

/* WC_I2C_SENSOR non-I2C bits, from jfb_thermal_arm@001266b0 /
 * jfb_thermal_disarm@00126854 / jfb_thermal_intr@0012656c.
 *
 * bit 4 (OS) is the LM75 overtemp pin as seen by the GPU.  jfb_thermal_intr
 * gates on it exactly: 00126588 `lduw`, 0012658c `andcc g4,0x10`.  It is the
 * leaf that discriminates a thermal event inside the shared WC_INTR_TOMCAT
 * group, and that is ALL it is.  It is a read-only pin level, set on BOTH the
 * detect and the clear branch, and the vendor never writes it.  The vendor
 * derives detect-vs-clear from a SOFTWARE flag instead - softc
 * bThermalStatusFlags+0x8c8 bit 0x10, tested at 00126618/0012661c, set at
 * 00126650 `or g4,0x10`, cleared at 00126684 `and g4,0xef`.  Do not build an
 * edge detector on this bit: one missed or failed edge desynchronises such a
 * scheme permanently, which is exactly why wc_thermal_irq_worker() derives the
 * throttle state from the measured temperature instead.
 *
 * bit 5 is set by jfb_thermal_arm (0012_67f0..f8 `lduw / or 0x20 / stw`) and
 * cleared by jfb_thermal_disarm (0012687c..84 `lduw / and -0x21 / stw`), which
 * is the whole of that function.  ITS DIRECTION IS UNPROVED: every bit-bang
 * write in the vendor and in this driver is a bare 32-bit store of a 2-bit
 * value, so it zeroes bit 5, and the vendor never restores it after LM75
 * traffic - not even inside jfb_thermal_intr, which reads the sensor.  Either
 * bit 5 is a writable gate and the vendor self-disarms after its first event,
 * or bit 5 is read-only and the arm/disarm pair is inert.  A read/write/
 * read-back on the live board decides it; the sticky mechanism in
 * struct wc_i2c_bus makes us correct either way.
 * docs/03-probe-init-and-safety.md section 3.10 */
#define WC_I2C_SENSOR_OS	0x00000010	/* LM75 OS pin level (read) */
#define WC_I2C_SENSOR_INT_EN	0x00000020	/* jfb_thermal_arm sets, disarm clears */

/* LM75 register file, as jfb_getthermal@00126254 addresses it. */
#define WC_LM75_REG_TEMP	0	/* s16, 9 bits used, 0.5 C/LSB in the top bits */
#define WC_LM75_REG_CONF	1	/* u8 */
#define WC_LM75_REG_THYST	2	/* s16, same encoding as temp */
#define WC_LM75_REG_TOS		3	/* s16, same encoding as temp */
/* jfb_thermal_arm writes exactly these, in this order: T_hyst, T_os, config.
 * The two raw words are materialised at ifb_attach 00102670..0010267c
 * (`sethi %hi(0x4400),g4 / add g4,0x200,o1` = 0x4600 and
 *  `sethi %hi(0x4000),g4 / add g4,0x100,o2` = 0x4100) and decode through the
 * LM75's >>7 as 140 -> 70.0 C and 130 -> 65.0 C. */
#define WC_LM75_TOS_RAW		0x4600	/* 70.0 C */
#define WC_LM75_THYST_RAW	0x4100	/* 65.0 C */
/* Config byte written by jfb_thermal_arm (stored at 00126774).  Bit 1 selects
 * the LM75's INTERRUPT mode over comparator mode: OS then LATCHES on a trip and
 * is released by reading any register, instead of following the temperature.
 * That is what makes a mask-and-defer ISR safe.  The bit MEANINGS are from the
 * LM75 datasheet, not from the binary - the binary only proves the value 0x02. */
#define WC_LM75_CONF_INTR_MODE	0x02
#define WC_LM75_CONF_ARM	WC_LM75_CONF_INTR_MODE

/* Colour-mode (CMC) descriptors for CG_COLOR_MODE_CTRL0..3 (0x809c/a0/a4/a8).
 * HW-PROVEN (docs/04-display-and-modeset.md section 4.4):
 * after the engine fast-clear (wc_fast_clear below) both IMAGE descriptors give
 * identical clean single-sample 32bpp scanout from IMAGE0. Write ALL FOUR slots
 * so the per-pixel WID tag is irrelevant. */
#define WC_CMC_IMAGE32		0x00010000	/* Linux/RHEL3 truecolor value */
#define WC_CMC_IMAGE24_NATIVE	0x00160400	/* Solaris/OBP-native TC24 value */
/* Console/OBP restore set for slots 0..3: */
#define WC_CMC_CONSOLE0		0x00160400	/* TC24 image (unused at console) */
#define WC_CMC_CONSOLE1		0x00160551	/* 8bpp indexed overlay (console) */
#define WC_CMC_CONSOLE2		0x00160792	/* LUT-routed 24-bit image */
#define WC_CMC_CONSOLE3		0x00160550	/* 8bpp gray overlay */

/* GSR (0x8040) safety.  Fresh-boot XVR-1200 value is 0x010f0103 (measured:
 * 0x8040 reads 0x010f0103) and it is what scanout rests under.
 *
 * ⚠ CORRECTED.  This comment used to read "NEVER write 0x010f01ff …
 * it makes the 0x6000 FIFO bounce host writes".  The prohibition was too broad
 * and was contradicted by this very driver: wc_modeset() writes 0x010f01ff and
 * then writes WC_PY_INTERLACE under it (wildcat_modeset.c), and again writes it
 * before WC_PY_MVIEW_MODE / WC_CG_MVIEW_ALIGN.  Both have run on every modeset
 * for months with no fault.  Ordinary displaced register writes in the 0x6000
 * window under that routing are production-proven on this board.
 *
 * The real rule — which wildcat_display.c already implements, and which is what
 * the July 2026 panic actually showed — is narrower and about the APERTURE, not
 * the routing:
 *
 *     Do not CPU-store to the FIFO command port at BAR1 0x6000 + 0
 *     (WC_JFB_ENGINE) while 0x010f01ff is installed.  Restore gsr_main first.
 *
 * The panic that proved this was a fast-clear packet pushed word-by-word into
 * BAR1+0x6000 offset 0 (afar 0x7f700106000, "Bus error response from system
 * bus").  The vendor never does that: in /solaris9/jfb every Init3 store into
 * this window is DISPLACED (`stw g4,[o3+0x40]`, `stw i1,[o3+0x10]`) and there
 * is no `stw ...,[o3]` anywhere, while jfb_flush_one_screen feeds the FIFO by
 * DMA to TBus target 0x6000 rather than by a CPU store.
 *
 * Consequence worth knowing: Init3's 0x6000-window writes are all of the
 * displaced kind, so the vendor machine-start sequence is NOT excluded by this
 * rule.  See docs/01-hardware-overview.md section 1.10 and
 * docs/04-display-and-modeset.md section 4.2. */
/* The routing word's fixed upper part and its per-Cougar write-enable bits:
 * every routing this tree installs is WC_GSR_ROUTE_BASE | <select>, where the
 * debugfs instrument (wildcat_main.c) selects ONE Cougar with 0x101 << i and
 * the vendor's post-modeset word selects everything with 0x1ff.  Which of the
 * nine low bits means what is not decoded; see the aperture rule above. */
#define WC_GSR_ROUTE_BASE	0x010f0000u
#define WC_GSR_ROUTE_COUGAR(i)	(0x101u << (i))
#define WC_GSR_ROUTE_ALL	0x1ffu
#define WC_GSR_BOOT		0x010f0103

/* ---- DMA engine + interrupts ---------------------------------------------
 * RE: docs/06-dma-and-memory.md sections 6.2 and 6.5 (Linux RHEL3
 * WCInterruptRoutine/WCQueueDmaDescriptor + Solaris jfb ifb_dma_* cross-check).
 *
 * VENDOR NAMES.  Register names come from the
 * binary, and these do: the RHEL3 kernel driver's own /proc dump
 * WCReadProcRegisters@0002862b (/clean/rhel3_wildcat_kernel_driver) reads word
 * 0xc00 (= byte 0x3000) and prints it as "PY_CSR:", then names every bit; it
 * reads word 0xc10 (= byte 0x3040) as "PY_DMACSR" and names its three bits.
 * The whole Python DMA register file is named there too:
 *   0xc01 PY_DCSR 0x3004      0xc02 PY_SDRAMCSR 0x3008   0xc05 PY_GRFSTAT 0x3014
 *   0xc06 PY_GETCNT 0x3018    0xc07 PY_GETPTR 0x301c     0xc08 PY_TBUSCTL 0x3020
 *   0xc0b PY_PUTPTR 0x302c    0xc10 PY_DMACSR 0x3040     0xc11 PY_DCBA 0x3044
 *   0xc12 PY_DLA 0x3048       0xc13 PY_DSGTA 0x304c      0xc14 PY_DPA 0x3050
 *   0xc15 PY_DTC 0x3054       0xc16..0xc1c PY_DRLS/DBRUN/DBROW/DTPTR/DHWM/DTWM/DTTC
 * PY_DTC's bits (AGP_CYCLE_EN 0x80000000, DMA_TILE_EN, UALIGNED_CYC_TERM,
 * DMA_RLS_EN, DB_MEM_SEL, CB_INT_EN 0x4000000, TO_MEMORY 0x2000000, count
 * 0x1ffffff) are exactly our control block word 2 - independent confirmation of
 * the WC_CB_* layout below.
 *
 * PY_CSR: bits 24..31 are the per-source ENABLES (enable = status << 8, RW
 * byte); bit 7 = "interrupt asserted" summary (vendor INT_ACTIVE) - the
 * shared-IRQ "is it ours" gate.
 *
 * W1C, precisely (corrected; this comment used to say a flat
 * "bits 16..23 are W1C" and that is more than the binaries show):
 *   bits 16..18 and 20..22  - EVIDENCED W1C. ifb_dma_intr@001156f8 acknowledges
 *     them by writing them back as 1: the mask 0x770000 is built at 00115704
 *     `sethi %hi(0x770000),o2`, applied at 0011573c, OR'd with 0xff000000 at
 *     00115744 and stored at 00115748 to pCougarRegs+0x1000 = BAR1 0x3000.
 *   bit 19 (INT_COUGAR) and bit 23 (INT_TOMCAT) - NOT DECIDABLE. 0x77 is
 *     0111 0111, so BOTH are deliberately masked OUT of that acknowledgement.
 *     For both, the vendor services the second-level LEAF instead - the routed
 *     ControlStatus 0x8044 flags for INT_COUGAR, and 0x31e4 bit 4 / 0x31c0
 *     bit 1 for INT_TOMCAT. Whether either is W1C in silicon cannot be read off
 *     these binaries, and an earlier claim that INT_TOMCAT is level-driven was
 *     withdrawn as unproved (see WC_INTR_TOMCAT below).
 * We write all of bits 16..23 back in wc_irq(); for a bit that is not W1C that
 * write is simply inert, and the thermal path does not rely on it either way -
 * it masks the source and defers instead. */
#define WC_INTR_STATUS		0x3000	/* vendor PY_CSR */
#define WC_PY_CSR		WC_INTR_STATUS
#define WC_INTR_OURS		0x00000080	/* INT_ACTIVE */
#define WC_INTR_ACK_MASK	0x00ffffffu	/* the status bits wc_irq() writes back W1C; bits 31:24 are never written */
#define WC_INTR_GE_RST		0x00000004	/* GE_RST */
#define WC_INTR_PCICLK_STOP	0x00000100	/* jfb: "Unexpected PCI clock stop" */
#define WC_INTR_BUSERR		0x00010000	/* INT_BUS_ERROR */
#define WC_INTR_DMA_DONE	0x00020000	/* INT_DMA_END_CB */
#define WC_INTR_DMA_CONT	0x00040000	/* INT_DMA_END_LINK */
#define WC_INTR_DMA_GROUP	0x00060000	/* vendor reap-trigger mask */
#define WC_INTR_SUBSYS		0x00080000	/* INT_COUGAR (routed 0x8044 group) */
/* Consecutive INT_SUBSYS acks with no reachable leaf before the source is
 * masked.  1024 is ~700 us of livelock at the measured 2.26 M/s and cannot be
 * reached with a sane routing, where every edge carries a leaf bit. */
#define WC_SUBSYS_NOLEAF_MAX	1024u
#define WC_INTR_IFIFO_OVFL	0x00100000	/* INT_FIFO_OVERFLOW */
#define WC_INTR_OFIFO_UNFL	0x00200000	/* INT_FIFO_UNDERFLOW */
#define WC_INTR_DB_MEMERR	0x00400000	/* INT_DB_ERROR */
/* Bit 23 is vendor-named INT_TOMCAT by the RHEL3 /proc dump.  Solaris jfb
 * nevertheless gates its board-level second-level sources on this same bit:
 * ifb_intr@00105334 step 7 tests 0x800000 and then calls jfb_thermal_intr
 * (LM75 OS pin, WC_I2C_SENSOR bit 4) and jfb_monitor_intr (flat-panel connect,
 * 0x31c0 bit 1).  Both readings are citable and we do NOT invent a resolution:
 * the vendor NAME is INT_TOMCAT, the vendor USE on this board includes thermal.
 * docs/03-probe-init-and-safety.md section 3.10. */
#define WC_INTR_TOMCAT		0x00800000	/* INT_TOMCAT; jfb's thermal/monitor group */
#define WC_INTR_THERMAL		WC_INTR_TOMCAT	/* historical alias, same bit */
#define WC_INTR_EN(status)	((u32)(status) << 8)
/* Init3@0011903c arms PY_CSR = 0x8e000000 (IE_TOMCAT|IE_COUGAR|IE_END_LINK|
 * IE_END_CB) and RHEL3 WCIrqInstall@0003d42e ORs the identical constant. */
#define WC_INTR_EN_VENDOR	0x8e000000

/*
 * PY_GRFSTAT (register index 0xc05): low 10 bits = the graphics input-FIFO
 * word count, where 0x100 is the EMPTY baseline -- the vendor's ubiquitous
 * `(v & 0x3ff) != 0x100` idle spin (docs/02-register-map.md), and one rung of
 * the drain ladder TCProcessRequestBuffer runs before touching engine state
 * (all-DMAs-complete -> FIFO empty -> status 0x8000 -> reg[0x1004]&4).  The
 * queued swap's release check needs it: a reaped ring only says the DMA
 * engine consumed the source; command words can still sit in this FIFO, and
 * a display-select FILL entering behind them clobbers the in-flight raster
 * state (eglgbmswap frame 2 lost its top rows).
 */
#define WC_PY_GRFSTAT		0x3014
#define WC_GRFSTAT_IN_MASK	0x3ffu
#define WC_GRFSTAT_IN_EMPTY	0x100u
/* The ladder's third rung, polled set on the same register before a runtime
 * overlay load (TCProcessRequestBuffer@00033f2f).  No name in either binary. */
#define WC_GRFSTAT_LADDER	0x8000u
/*
 * The vendor drain ladder's LAST rung, reg[0x1004] in the RHEL3 kernel's
 * index space = BAR offset 0x4010: bit 2 set = idle.  Probe-read twice on
 * this board (0x00000c05 both times).  The other three rungs
 * (DMA parked, GRFSTAT input FIFO empty, WC_STATUS_DONE) can ALL read idle
 * while a rasterizer sweep is still in flight -- a bottom-up clear released
 * against was cut mid-sweep (eglgbmswap frame 2) -- so a hold release
 * without this rung presents partial frames.
 */
#define WC_TC_STAT		0x4010
#define WC_TC_STAT_IDLE		0x4u
/* Further TC_CSR bits and the unit's header register, named by the RHEL3
 * kernel's WCReadProcStatus (docs/02-register-map.md section 2.7.1).  Read
 * only through the guarded accessor, and only after a wait has timed out. */
#define WC_TC_STAT_REQ_ERR	0x100u		/* "REQ error" */
#define WC_TC_LAST_VAL_HDR	0x4020		/* LAST_VAL_HDR, Tomcat 0 */
#define WC_TC1_STAT		0x4410		/* TC_CSR, Tomcat 1 */
#define WC_TC1_LAST_VAL_HDR	0x4420		/* LAST_VAL_HDR, Tomcat 1 */

#define WC_DMA_CTRL		0x3040	/* write WC_DMA_GO to start; bit2 = busy */
#define WC_DMA_CURCB		0x3044	/* executing/last CB bus addr (:=0 pre-GO) */
#define WC_DMA_NEXTCB		0x3048	/* head/next CB bus addr; 0 = chain done */
#define WC_DMA_STATUS1		0x3050	/* extra completion status (:=0 pre-GO) */
#define WC_DMA_GO		0x00000003
#define WC_DMA_BUSY		0x00000004

/* 0x20-byte DMA control block, fetched by the engine from host memory in
 * LITTLE-ENDIAN (x86 RHEL3 ground truth). Word layout (vendor names from
 * WCDumpDmaDescriptor): 0 scatterGatherTableAddress, 1 physicalAddressOffset,
 * 2 controlAndTransferCount, 3 runLengthRunSkip, 4/5 blockLength/rowLength,
 * 6 tBusPhysicalAddress, 7 linkAddress (0 = end of chain). */
#define WC_CB_WORDS		8
#define WC_CB_BYTES		0x20
#define WC_CB_INT_EN		0x04000000	/* interrupt when this CB retires */
#define WC_CB_READ		0x02000000	/* device -> host */
#define WC_CB_COUNT_MASK	0x01ffffff	/* byte count */
/* TBus destinations (word 6): */
#define WC_TBUS_FIFO		0x6000	/* JFB/Cougar command FIFO (writes) */
#define WC_TBUS_FIFO_RD		0x4000	/* FIFO readback path (reads) */
#define WC_TBUS_DB_READ		0x8000	/* pbuffer pixel DB read (device -> host) */
#define WC_TBUS_NULL		0x40f0	/* no-op sink (vendor wait-all fence) */
/* One Cougar's own command FIFO: WCDmaTransfer request flag 0x8000 selects
 * 0x4000 | cougar << 10, which CGSwapBuffers uses to send its request to the
 * head Cougar and a PassToken stop to every other one. */
#define WC_TBUS_COUGAR(c)	(0x4000u | ((u32)(c) << 10))

/* ---- Ternary ROP codes + blit direction for the JFB 2D engine ------------ */
#define WC_ROP_CLEAR	0x00000000
#define WC_ROP_COPY	0x00330000
#define WC_ROP_SET	0x00ff0000
#define WC_BLT_BACKWARDS_Y	(0x08 | 0x02)
#define WC_BLT_BACKWARDS_X	(0x04 | 0x01)
/* The screen-to-screen copy packet's two fixed words, from the DDX's
 * WCSubsequentScreenToScreenCopy (docs/05-2d-engine.md section 5.9;
 * docs/05-2d-engine.md section 5.12): the ImageFromTexture-class blit-mode prefix and
 * the RasterizePoint-class dispatcher that takes the WC_BLT_* direction. */
#define WC_JFB_BLIT_MODE	0x2200010d
#define WC_JFB_BLIT		0x33f01000
#define WC_COORDS(x, y)	(((u32)(y) << 16) | ((x) & 0xffff))

/* RHEL3 CGSetMachineState(0, 0x80000010) transition to single-head 2D.
 * HScreen[0].dwSubsystemMask is 3 on this two-Cougar board, hence the exact
 * vendor colour-routing word 0x54ff03ff.  With geometry ucode resident the
 * 18-word Cougar packet must itself be bracketed by separate PassThrough
 * open/close records: 3 + 18 + 3 words in all. */
#define WC_2D_MACHINE_STATE_WORDS	24

/* ---- JFB 2D command engine (PIO) ----------------------------------------- */

/* Poll WC_STATUS.DONE. Returns the remaining loop count (nonzero) on success,
 * 0 on timeout. Proven path (docs/05-2d-engine.md). */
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

/* Restore the vendor's default 2D machine state after fragment work.  The 3D
 * preamble changes shared geometry, fragment, colour-mode and 0x6d state; the
 * ordinary DDX fill/copy/image-write producers inherit all of it.  RHEL3's
 * CGSetMachineState first opens a stream-level PassThrough section, emits the
 * raster-state packet, and leaves that section open for following raw PIO.
 * Our ordinary producers are independently framed, so close it here instead.
 * Sending the inner 0x00400011 packet naked under geometry ucode makes Tomcat
 * parse Cougar register loads as native commands and stalls the next DMA.
 * Caller drains DMA and the engine first. */
static inline void wc_2d_machine_state_jfb(void __iomem *regs)
{
	void __iomem *reg = regs + WC_JFB_ENGINE;

	/* CGSetMachineState bit31: enter PassThrough context. */
	writel(WC_CG_PACKET_HEADER(2), reg);
	writel(WC_CG_ENVELOPE_OPEN_TOKEN, reg);
	writel(WC_CG_ENVELOPE_OPEN, reg);

	writel(WC_CG_PACKET_HEADER(17), reg);
	writel(0x54ff03ff, reg);		/* HScreen[0].dwColorRouting */
	writel(WC_CG_LOAD_ROUTING_ALL, reg);		/* HScreen[0].dwClipRouting */
	writel(WC_CG_LOAD(0x61, CG_GCR), reg); writel(0, reg);
	writel(WC_CG_2D_FRAGMENT_GROUP_STEN, reg);
	writel(0, reg); writel(0, reg); writel(0x00330000, reg);
	writel(0xffffffff, reg); writel(0, reg);
	writel(WC_CG_2D_WINDOW_GROUP, reg);
	writel(0, reg); writel(0, reg); writel(0x00030000, reg);
	writel(0x02000104, reg);		/* normal IMAGE0 colour mode */
	writel(0x6dff0001, reg); writel(0, reg);

	/* Close before the next independently framed PIO or DMA producer. */
	writel(WC_CG_PACKET_HEADER(2), reg);
	writel(WC_CG_ENVELOPE_CLOSE, reg);
	writel(WC_CG_ENVELOPE_CLOSE_TOKEN, reg);
}

/* Emit one full JFB 2D ROP packet: framing + SPR/SPLR routing + rop_common +
 * primitive descriptor + coords + end framing. The engine operates on the
 * logical framebuffer, so a single op updates BOTH WID scanout buffers (no
 * checkerboard, no 2x mirror needed). Opcodes/framing constants are proven on
 * silicon (docs/08-command-stream.md section 8.4; independently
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
	const u32 spr = WC_CG_SET_PIPELINE_ROUTING(0xff0303u), splr = WC_CG_LOAD_ROUTING_ALL;
	void __iomem *reg = regs + WC_JFB_ENGINE;
	int dir = 0;

	if (sy < dy) { sy += h - 1; dy += h; dir |= WC_BLT_BACKWARDS_Y; }
	if (sx < dx) { sx += w - 1; dx += w; dir |= WC_BLT_BACKWARDS_X; }

	writel(WC_CG_PACKET_HEADER(22), reg); writel(WC_CG_ENVELOPE_OPEN_TOKEN, reg); writel(WC_CG_ENVELOPE_OPEN, reg);
	writel(spr, reg); writel(splr, reg);
	writel(WC_CG_LOAD(0x61, CG_GCR), reg); writel(0, reg);
	writel(WC_CG_2D_FRAGMENT_GROUP, reg);
	writel(WC_CG_ADTST_DEPTH_WRITE, reg); writel(rop, reg); writel(planemask, reg);
	writel(0, reg);
	writel(WC_CG_2D_WINDOW_GROUP, reg); writel(WC_COORDS(0, 0), reg);
	writel(0, reg); writel(WC_CG_MSKCTRL_TRUECOLOR, reg); writel(WC_JFB_BLIT_MODE, reg);
	writel(WC_JFB_BLIT | dir, reg); writel(WC_COORDS(dx, dy), reg);
	writel(WC_COORDS(w, h), reg); writel(WC_COORDS(sx, sy), reg);
	writel(WC_CG_ENVELOPE_CLOSE, reg); writel(WC_CG_ENVELOPE_CLOSE_TOKEN, reg);
}

/* Emit one JFB SOLID-FILL packet: load foreground colour + ROP + planemask,
 * then a Rectangle2D primitive that fills the (x,y,w,h) rect of the engine's
 * current surface (IMAGE0 after the truecolor modeset). This is the DDX
 * WCSetupForSolidFill (wcSetForegroundColor 0x61080000 / wcSetROP 0x63004000 /
 * wcSetPlanemask 0x63008000) + WCSubsequentSolidFillRect (Rectangle2D
 * 0x11000000) sequence — verified word-for-word against /clean/rhel3_wildcat_ddx
 * @0x15d74/0x15d2e/0x17d0c/0x17de3/0x17e47 — wrapped in the same proven
 * standalone SPR/SPLR routing framing wc_fast_clear/wc_rop_jfb use. `colour` is
 * the hardware red-low pixel value (caller applies wc_xrgb_to_rlow); `rop` is a
 * pre-shifted ROP word (WC_ROP_COPY = dst:=fg). Caller must wc_rop_wait() before
 * and after, and (like wc_rop_jfb) only issue with GSR at a known-good routing. */
static inline void wc_fill_jfb(void __iomem *regs, int x, int y, int w, int h,
			       u32 colour, u32 rop, u32 planemask)
{
	void __iomem *reg = regs + WC_JFB_ENGINE;

	writel(WC_CG_PACKET_HEADER(15), reg); writel(WC_CG_ENVELOPE_OPEN_TOKEN, reg); writel(WC_CG_ENVELOPE_OPEN, reg);
	writel(WC_CG_SET_PIPELINE_ROUTING(0xff0303u), reg); writel(WC_CG_LOAD_ROUTING_ALL, reg);	/* spr / splr */
	writel(WC_CG_LOAD(0x61, CG_PCI_FG_COLOR), reg);
	writel(colour, reg);					/* foreground */
	writel(WC_CG_LOAD(0x63, CG_DLCTRL), reg);
	writel(rop, reg);					/* ROP */
	writel(WC_CG_LOAD(0x63, CG_IMGWRTMASK), reg);
	writel(planemask, reg);					/* planemask */
	writel(WC_CG_OPCODE(WC_CG_OP_RECTANGLE_2D), reg);	/* Rectangle2D */
	writel(WC_COORDS(x, y), reg);				/* dest origin */
	writel(WC_COORDS(w, h), reg);				/* extent */
	writel(WC_CG_ENVELOPE_CLOSE, reg); writel(WC_CG_ENVELOPE_CLOSE_TOKEN, reg);
}

/* Emit one JFB overlap-safe screen->screen COPY of a w*h rect from (sx,sy) to
 * (dx,dy) on the engine's current surface (IMAGE0 in truecolor). Modeled 1:1 on
 * the DDX WCSubsequentScreenToScreenCopy (/clean/rhel3_wildcat_ddx @0x15b06,
 * single-display path) — ROP=copy + planemask=all + the 0x33f01000|dir copy
 * primitive with (dstXY, extent, srcXY) — wrapped in the proven standalone
 * SPR/SPLR routing framing. Overlap direction is the vendor's SINGLE-axis rule:
 * dst-below-src -> dir 10 (Y-backward, src inclusive-last / dst one-past); else
 * same-row-and-dst-right -> dir 5 (X-backward); else dir 0 (forward). The engine
 * writes the logical framebuffer (both WID buffers) from one read, so a single
 * op is overlap-correct. Caller must wc_rop_wait() before and after, and only
 * issue under a known-good GSR. */
static inline void wc_copy_jfb(void __iomem *regs, int sx, int sy,
			       int dx, int dy, int w, int h, u32 planemask)
{
	void __iomem *reg = regs + WC_JFB_ENGINE;
	int ddx = dx - sx, ddy = dy - sy;
	u32 dir;

	if (ddy < 1) {
		if (ddx < 1 || ddy != 0) {
			dir = 0;
		} else {			/* same row, dst right of src */
			dir = WC_BLT_BACKWARDS_X;	/* 5 */
			sx += w - 1;
			dx += w;
		}
	} else {				/* dst below src */
		dir = WC_BLT_BACKWARDS_Y;		/* 10 */
		sy += h - 1;
		dy += h;
	}

	writel(WC_CG_PACKET_HEADER(14), reg); writel(WC_CG_ENVELOPE_OPEN_TOKEN, reg); writel(WC_CG_ENVELOPE_OPEN, reg);
	writel(WC_CG_SET_PIPELINE_ROUTING(0xff0303u), reg); writel(WC_CG_LOAD_ROUTING_ALL, reg);	/* spr / splr */
	writel(WC_CG_LOAD(0x63, CG_DLCTRL), reg);
	writel(WC_ROP_COPY, reg);				/* ROP = copy */
	writel(WC_CG_LOAD(0x63, CG_IMGWRTMASK), reg);
	writel(planemask, reg);					/* planemask */
	writel(WC_JFB_BLIT | dir, reg);				/* copy primitive */
	writel(WC_COORDS(dx, dy), reg);				/* dest */
	writel(WC_COORDS(w, h), reg);				/* extent */
	writel(WC_COORDS(sx, sy), reg);				/* source */
	writel(WC_CG_ENVELOPE_CLOSE, reg); writel(WC_CG_ENVELOPE_CLOSE_TOKEN, reg);
}

/* Engine FAST-CLEAR — (re)initialises the hidden per-pixel sample/WID/buffer
 * tag planes that the CPU cannot address. REQUIRED once after every modeset
 * before 32bpp IMAGE-plane scanout: without it the tags still describe OBP's
 * console layout and the image scans out as tile-alternating garbage (the
 * "checkerboard"). After it, scanout reads IMAGE0 ONLY, single-sample,
 * CPU-linear — no dual-buffer mirroring at 32bpp. HW-PROVEN.
 *
 * Packet = RHEL3 DDX WCClearFrameBuffer payload (CG_PLSCTRL := 0x98 fast-clear
 * mode, full-screen Rectangle2D, CG_PLSCTRL := 0x02000104 normal-mode restore)
 * wrapped in the proven Solaris SPR/SPLR routing framing.
 * Caller must wc_rop_wait() before and after, like wc_rop_jfb().
 * ⚠ Only send with GSR at a known-good routing (boot value WC_GSR_BOOT);
 * a mis-routed FIFO write is a fatal machine check, not an error return.
 *
 * `w << 16` is a TILE PITCH, not a "clear width" (the description this driver
 * and docs/02-register-map.md both used to carry).  The bank-0x64 pair loads
 * CG_PLSCTRL then CG_ACCUMBUFBASE, and the second operand is the Solaris base
 * encoding pixelPB = (pitchTiles32 << 16) | (offPc >> 14) with a zero offset
 * (solaris9_3d_clean_re_packet_trace.tsv:30) — `w` is 0x20 for 1280x1024 on two
 * Cougars, i.e. 32 tiles of 32 pixels.  So this is a pixel-buffer base+pitch,
 * exactly what the register map says CG_ACCUMBUFBASE takes, and the bit-10
 * "anomaly" in the never-driven register audit was a mislabel:
 * the map stands (00_COMMON.md section 3.3). */
static inline void wc_fast_clear(void __iomem *regs, int hdisplay, int vdisplay,
				 int ncougars)
{
	void __iomem *reg = regs + WC_JFB_ENGINE;
	u32 fifow = hdisplay <= 1024 ? 0x400 : hdisplay <= 2048 ? 0x800 : 0x1000;
	u32 w = ((fifow + ncougars - 1) / ncougars + 0x1f) >> 5;

	writel(WC_CG_PACKET_HEADER(17), reg); writel(WC_CG_ENVELOPE_OPEN_TOKEN, reg); writel(WC_CG_ENVELOPE_OPEN, reg);
	writel(WC_CG_SET_PIPELINE_ROUTING(0xff0303u), reg); writel(WC_CG_LOAD_ROUTING_ALL, reg);
	writel(WC_CG_LOAD(0x61, CG_DEPTH) | WC_CG_LOAD(0x61, CG_PCI_FG_COLOR), reg);
	writel(0, reg); writel(0, reg);
	writel(WC_CG_LOAD_RANGE(0x64, CG_PLSCTRL, CG_ACCUMBUFBASE), reg);
	writel(0x00000098, reg);	/* CG_PLSCTRL: fast-clear mode */
	writel(w << 16, reg);		/* CG_ACCUMBUFBASE: tile pitch, offset 0 */
	writel(0x11000000, reg); writel(0, reg);
	writel(((u32)vdisplay << 16) | (w * ncougars * 64), reg);
	writel(WC_CG_LOAD(0x64, CG_PLSCTRL), reg); writel(0x02000104, reg);
	writel(WC_CG_ENVELOPE_CLOSE, reg); writel(WC_CG_ENVELOPE_CLOSE_TOKEN, reg);
}

/* The 8bpp overlay treats pixel value 0xff as a TRANSPARENCY KEY — the RAMDAC
 * shows the image plane beneath instead of CLUT[0xff]. Proven on XVR-1200 hw
 * (only 0xff is transparent; 0xfe renders opaque). So the highest opaque RGB332
 * index is 0xfe; a straight-through 8bpp index path must avoid emitting 0xff.
 * Truecolor mode inverts this: fill BOTH overlay buffers with 0xff so the
 * whole screen shows the IMAGE plane (docs/04-display-and-modeset.md
 * section 4.4). */
#define WC_RGB332_OPAQUE_MAX	0xfe
#define WC_OVERLAY_TRANSPARENT	0xff

/* ---- CLUT ---------------------------------------------------------------- */

/* Pack a CLUT entry from 10-bit channels: (B<<20)|(G<<10)|R. Matches the
 * e3d/fbdev encoding (docs/04-display-and-modeset.md). */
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

/* Python names printed by WCReadProcRegisters/WCDumpRegs:
 * docs/02-register-map.md section 2.3.1 (BAR1 byte offsets). */
#define WC_PY_DCSR                0x3004
#define WC_PY_SDRAMCSR            0x3008
#define WC_PY_FBPCTL              0x3010
#define WC_PY_GETPTR              0x301c
#define WC_PY_TBUSCTL             0x3020
#define WC_PY_PUTPTR              0x302c
#define WC_PY_DTC                 0x3054
#define WC_PY_DHWM                0x3068
#define WC_PY_DTWM                0x306c
#define WC_PY_CONFIG_HEADER_REGION 0x32a0

/* One Tomcat per CBus on this board.  This is the documented register
 * addressing formula, including TC_CSR at the second unit's 0x4410,
 * not a new assumption about how many units exist (section 2.7.1). */
#define WC_TC_CBUS_STRIDE         0x400
#define WC_TC_CSR_AT(cbus)        (WC_TC_STAT + WC_TC_CBUS_STRIDE * (cbus))
#define WC_TC_CONFIG_AT(cbus)     (0x4040 + WC_TC_CBUS_STRIDE * (cbus))
#define WC_TC_BROADCAST_CSR       (WC_JFB_ENGINE + 0x10)
#define WC_TC_BROADCAST_CONFIG    (WC_JFB_ENGINE + 0x40)

/* Offsets without a vendor name, collected here without inventing one.
 * Numeric suffixes are addresses only.  See register-map sections 2.3.6,
 * 2.8.1 and 2.16, and probe-init-and-safety section 3.7.  Existing mode-set
 * aliases (WC_PY_MODE_ACK, WC_PLL_DATA/STROBE, etc.) retain their API names. */
#define WC_BAR1_3028              0x3028
#define WC_BAR1_31A8              0x31a8
#define WC_BAR1_31AC              0x31ac
#define WC_BAR1_31D8              0x31d8
#define WC_BAR1_31DC              0x31dc
#define WC_BAR1_31E0              0x31e0
#define WC_BAR1_3184              0x3184
#define WC_BAR1_3190              0x3190
#define WC_BAR1_3198              0x3198
#define WC_BAR1_31A4              0x31a4
#define WC_BAR1_31BC              0x31bc
#define WC_BAR1_31C8              0x31c8
#define WC_BAR1_31D0              0x31d0
#define WC_BAR1_4090              0x4090
#define WC_BAR1_40A0              0x40a0
#define WC_BAR1_6050              0x6050
#define WC_BAR1_6080              0x6080
#define WC_BAR1_60C0              0x60c0
#define WC_BAR1_8160              0x8160 /* Cougar word 0x2058 */
#define WC_BAR1_8180              0x8180 /* Cougar word 0x2060 */
#define WC_BAR1_8190              0x8190 /* first DDR calibration word */

/* Complete transcript words, not a decoding of unknown register fields.
 * ProgramClocks3's staging/runtime phases and Init3's machine start are
 * docs/03-probe-init-and-safety.md sections 3.7.2/3.7.3. */
#define WC_REINIT_SDRAM_CBR_EVENT  0x02000000
#define WC_REINIT_TBUS_CLOCK_MASK 0x00c00000
#define WC_REINIT_TBUS_TIMING_KEEP 0x08c0ffff
#define WC_REINIT_TBUS_STAGING    0x22150000
#define WC_REINIT_TBUS_RUNTIME    0x24150000
#define WC_REINIT_TBUS_CLOCK_23   0x00800000U
#define WC_REINIT_TBUS_CLOCK_22   0x00400000U
#define WC_REINIT_TC_CONFIG_ONE  0x05020802
#define WC_REINIT_TC_CONFIG_MANY 0x05020800
#define WC_REINIT_PLL_LOAD_VIDEO 0x1000
#define WC_REINIT_PLL_LOAD_ALL   0x111
#define WC_REINIT_GSR_CLOCK_MASK 0xff00

/* ProgramClocks3's exact SDRAM/ICS9161 words and Init3's fixed words
 * (probe-init-and-safety 3.5.3, 3.7.2 and 3.7.3).  Suffixes naming bits
 * or addresses deliberately make no claim about undecoded hardware fields. */
#define WC_REINIT_SDRAM_CSR0           0x01000400
#define WC_REINIT_SDRAM_CSR1           0x00009000
#define WC_REINIT_SDRAM_CSR2           0x00908100
#define WC_REINIT_SDRAM_CSR3           0x00908023
#define WC_REINIT_ICS9161_BUS_50MHZ    0x002c82
#define WC_REINIT_ICS9161_CORE_35MHZ   0x61fcb3
#define WC_REINIT_ICS9161_STAGING      0xc90000
#define WC_REINIT_ICS9161_BUS_85MHZ    0x01182f
#define WC_REINIT_ICS9161_CORE_91MHZ   0x610013
#define WC_REINIT_ICS9161_RUNTIME      0xc91000
#define WC_REINIT_DCSR_BIT15          0x8000
#define WC_REINIT_DCSR_BIT19          0x80000
#define WC_REINIT_DCSR_TIMING_KEEP    0xffffc0ff
#define WC_REINIT_DCSR_TIMING         0x1300
#define WC_REINIT_DCSR_START_KEEP     0xdfffffff
#define WC_REINIT_DCSR_START          0x10000000
#define WC_REINIT_FIFO_WATERMARK      0x00200020
#define WC_REINIT_PUTPTR              0x6000
#define WC_REINIT_GETPTR              0x8000
#define WC_REINIT_CMC0                0x00160400
#define WC_REINIT_CMC1                0x00160551
#define WC_REINIT_CMC2                0x00160792
#define WC_REINIT_CMC3                0x00160550
#define WC_REINIT_CLUT_CLEAR_MASK     0x3fffffff
#define WC_REINIT_VIDEO_CLOCK_START   0x01000000
#define WC_REINIT_GCFG_MAIN_CLOCKS   0x00001001
#define WC_REINIT_GCFG_SLAVE_CLOCKS  0x00010001
#define WC_REINIT_GCFG_MAIN_START    0x00001011
#define WC_REINIT_GCFG_SLAVE_START   0x00010111
/* Two pipes of one Cougar each (jfb_change_pipe_config@0x00119f98).  The
 * ICS9161 word is CalculateICS9161PllParameters@0x0011649c for 83 MHz (header
 * byte 0x32e8), from an emulator that reproduces the 50/35/85/91 MHz words
 * above bit for bit. */
#define WC_REINIT_ICS9161_CORE_83MHZ   0x607409
#define WC_REINIT_GCFG_MAIN_START_2P   0x00001001
#define WC_REINIT_GCFG_SLAVE_START_2P  0x00010001
#define WC_REINIT_VIDEO_CLOCK_START_2P 0x01000002

/* PY_CSR's pending-source byte (probe-init-and-safety 3.9.1). */
#define WC_INTR_PENDING_MASK       0x00ff0000

#endif /* _WILDCAT_REGS_H_ */
