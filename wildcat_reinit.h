/* SPDX-License-Identifier: GPL-2.0 */
/* Guarded replay of the measured single-pipe XVR-1200 initialization.
 * /solaris9/jfb: ProgramClocks3@00116d4c, Init3@00118fdc,
 * SetupPLL@001166a8, CGWriteSubsystemRoutingRegister@001163c0.
 * The caller must quiesce both PCI functions, IRQs and register users.
 * Posted writes can still raise deferred errors; poisoned apertures are refused.
 */
#ifndef _WILDCAT_REINIT_H_
#define _WILDCAT_REINIT_H_
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/pci.h>
#include "wildcat_regs.h"
struct wc_reinit_state {
	struct pci_dev *pdev;
	void __iomem *regs;
	int error;
	u32 saved[13];
	u32 ddr[2][6];
};

#ifdef SPARC64_HAVE_GUARDED_MMIO
#define ROUTE_ALL (WC_GSR_ROUTE_BASE | WC_GSR_ROUTE_ALL)
#define ROUTE_MAIN (WC_GSR_ROUTE_BASE | WC_GSR_ROUTE_COUGAR(0))
#define ROUTE_SLAVE (WC_GSR_ROUTE_BASE | WC_GSR_ROUTE_COUGAR(1))

/* Snapshot only registers subsequently written by the vendor transcript. */
static const u32 saved_offsets[] = {
	WC_BAR1_6050, WC_BAR1_6080, WC_BAR1_4090, (WC_BAR1_4090 + WC_TC_CBUS_STRIDE), WC_BAR1_40A0, (WC_BAR1_40A0 + WC_TC_CBUS_STRIDE), (WC_PLL_DATA + WC_TC_CBUS_STRIDE),
	WC_CG_BYTE(CG_RFRSHCTRL), WC_BAR1_8180, WC_CG_BYTE(CG_FRMBUFMEMCTRL), WC_BAR1_8160, WC_CG_BYTE(CG_TXTMEMCTRL), WC_CG_VIDEO_CLK_CTRL,
};
enum {
	MEM6050, MEM6080, MEM4090, MEM4490, PLL40A0, PLL44A0, PLL44B0,
	REFRESH, CG8180, FBMEM, CG8160, TEXMEM, VIDCLK,
};

static const u32 expected_header[20] = {
	0x07a23d3d, 0x84550002, 0x03800001, 0x10443d3d,
	0x715b1044, 0xf8000001, 0x07bc1b7a, 0x00000100,
	0xb8151b42, 0x38042605, 0x00060500, 0xdc0a1300,
	0x352a3308, 0xa78e0002, 0x8060f6c6, 0x00c00006,
	0x10002337, 0x00000800, 0xbc045553, 0x3eb43e00,
};

static u32 wc_reinit_rd(struct wc_reinit_state *s, u32 offset)
{
	u32 value = 0;

	if (s->error)
		return 0;
	s->error = sparc64_readl_guarded(s->regs + offset, &value);
	if (s->error)
		pr_err("Wildcat reinit: read fault BAR1+%04x\n", offset);
	return value;
}

static void wc_reinit_wr(struct wc_reinit_state *s, u32 offset, u32 value)
{
	if (s->error)
		return;
	s->error = sparc64_writel_guarded(s->regs + offset, value);
	if (s->error)
		pr_err("Wildcat reinit: write fault BAR1+%04x value=%08x\n",
		       offset, value);
	/* Flush posted writes with a separate guarded read. Writes can still
	 * raise deferred errors on this platform; this is a lab experiment. */
	wc_reinit_rd(s, WC_PY_DCSR); /* Python readback, including writes to unreadable palette data */
}

static void wc_reinit_rmw(struct wc_reinit_state *s, u32 offset, u32 mask, u32 bits)
{
	u32 value = wc_reinit_rd(s, offset);

	wc_reinit_wr(s, offset, (value & mask) | bits);
}

static void wc_reinit_config(struct wc_reinit_state *s, u32 value)
{
	u32 readback;

	if (s->error)
		return;
	if (pci_write_config_dword(s->pdev, 0x4c, value) ||
	    pci_read_config_dword(s->pdev, 0x4c, &readback))
		s->error = -EIO;
}

static void wc_reinit_route(struct wc_reinit_state *s, u32 value)
{
	u32 old = wc_reinit_rd(s, WC_CG_GSR), dog = wc_reinit_rd(s, WC_CG_DOG_TRACK);
	unsigned int i;

	wc_reinit_wr(s, WC_CG_GSR, value);
	if ((old ^ value) & WC_REINIT_GSR_CLOCK_MASK)
		for (i = 0; i < 10; i++)
			wc_reinit_wr(s, WC_CG_DOG_TRACK, dog);
}

static void wc_reinit_poll(struct wc_reinit_state *s, u32 offset, u32 mask, u32 target, unsigned int count)
{
	while (!s->error && count--) {
		udelay(1);
		if ((wc_reinit_rd(s, offset) & mask) == target)
			return;
	}
	if (!s->error) {
		pr_err("Wildcat reinit: poll timeout BAR1+%04x\n", offset);
		s->error = -ETIMEDOUT;
	}
}

static void wc_reinit_cbr(struct wc_reinit_state *s)
{
	unsigned int i;

	for (i = 0; i < 8 && !s->error; i++) {
		usleep_range(1000, 1100);
		if (!(wc_reinit_rd(s, WC_PY_SDRAMCSR) & WC_REINIT_SDRAM_CBR_EVENT)) {
			pr_err("Wildcat reinit: missing CBR event %u\n", i);
			s->error = -ETIMEDOUT;
			return;
		}
		wc_reinit_wr(s, WC_PY_SDRAMCSR, WC_REINIT_SDRAM_CBR_EVENT);
	}
}

/* Exact SetupPLL words for the accepted header; divider search reproduced
 * from CalculateICS9161PllParameters@0011649c, not measured clock values. */
static void wc_reinit_pll(struct wc_reinit_state *s, u32 word)
{
	unsigned int i;
	u32 byte;

	for (i = 0; i < 3 && !s->error; i++) {
		byte = (word >> (8 * i)) & 0xff;
		wc_reinit_wr(s, WC_BAR1_31A4 + 4 * i, byte);
		if ((wc_reinit_rd(s, WC_BAR1_31A4 + 4 * i) & 0xff) != byte)
			s->error = -EIO;
	}
	wc_reinit_wr(s, WC_BAR1_3190, 1);
	wc_reinit_poll(s, WC_BAR1_3190, 1, 0, 10000);
	if (wc_reinit_rd(s, WC_BAR1_3190) & 2)
		s->error = -EIO;
	msleep(10);
}

static int wc_reinit_clocks(struct wc_reinit_state *s)
{
	unsigned int i;
	/* ProgramClocks3 toggles 0x31d0 bit 0 only when header 0x32ba bit 6 is
	 * set; this board's header byte is 0xbc, so the vendor never touches it
	 * (docs/03-probe-init-and-safety.md section 3.7.2, steps 5 and 20). */
	bool toggle_31d0 = (wc_reinit_rd(s, (WC_PY_CONFIG_HEADER_REGION + 0x18)) >> 16) & 0x40;

	pr_info("Wildcat reinit: ProgramClocks3 A/B reset and SDRAM\n");
	wc_reinit_rmw(s, WC_BAR1_3184, ~0U, 3);
	wc_reinit_rmw(s, WC_BAR1_3184, ~1U, 0);
	wc_reinit_config(s, 1);
	udelay(1);
	wc_reinit_rmw(s, WC_PY_DCSR, ~0U, WC_REINIT_DCSR_BIT15);
	wc_reinit_rmw(s, WC_PY_TBUSCTL, ~0U, WC_REINIT_TBUS_CLOCK_MASK);
	wc_reinit_rmw(s, WC_BAR1_3184, ~0U, 0x10);
	if (toggle_31d0)
		wc_reinit_rmw(s, WC_BAR1_31D0, ~1U, 0);
	wc_reinit_rmw(s, WC_BAR1_3184, ~0U, 8);
	wc_reinit_rmw(s, WC_BAR1_3184, ~0U, 4);
	wc_reinit_rmw(s, WC_PY_DCSR, WC_REINIT_DCSR_TIMING_KEEP, WC_REINIT_DCSR_TIMING);
	wc_reinit_wr(s, WC_BAR1_3198, 2);
	usleep_range(1000, 1100);
	wc_reinit_wr(s, WC_BAR1_3198, 3);
	wc_reinit_rmw(s, WC_PY_DCSR, ~(unsigned int)WC_REINIT_DCSR_BIT15, 0);
	usleep_range(1000, 1100);
	wc_reinit_config(s, 0);
	udelay(1);
	wc_reinit_rmw(s, WC_PY_DCSR, ~0U, WC_REINIT_DCSR_BIT19);
	wc_reinit_wr(s, WC_PY_SDRAMCSR, WC_REINIT_SDRAM_CSR0);
	wc_reinit_cbr(s);
	wc_reinit_wr(s, WC_PY_SDRAMCSR, WC_REINIT_SDRAM_CSR1);
	wc_reinit_wr(s, WC_PY_SDRAMCSR, WC_REINIT_SDRAM_CSR2);
	wc_reinit_wr(s, WC_PY_SDRAMCSR, WC_REINIT_SDRAM_CSR0);
	wc_reinit_cbr(s);
	wc_reinit_wr(s, WC_PY_SDRAMCSR, WC_REINIT_SDRAM_CSR3);
	wc_reinit_cbr(s);
	if (s->error)
		return s->error;

	pr_info("Wildcat reinit: ProgramClocks3 C/G staging clocks\n");
	wc_reinit_pll(s, WC_REINIT_ICS9161_BUS_50MHZ);
	wc_reinit_pll(s, WC_REINIT_ICS9161_CORE_35MHZ);
	wc_reinit_pll(s, WC_REINIT_ICS9161_STAGING);
	usleep_range(1000, 1100);
	wc_reinit_rmw(s, WC_PY_TBUSCTL, WC_REINIT_TBUS_TIMING_KEEP, WC_REINIT_TBUS_STAGING);
	wc_reinit_rmw(s, WC_PY_TBUSCTL, ~WC_REINIT_TBUS_CLOCK_23, 0);
	usleep_range(1000, 1100);
	wc_reinit_rmw(s, WC_PY_TBUSCTL, ~WC_REINIT_TBUS_CLOCK_22, 0);
	wc_reinit_rmw(s, WC_BAR1_3184, ~2U, 0);
	msleep(100);
	wc_reinit_wr(s, (WC_PLL_DATA + WC_TC_CBUS_STRIDE), s->saved[PLL44B0]);
	wc_reinit_wr(s, (WC_PLL_STROBE + WC_TC_CBUS_STRIDE), WC_REINIT_PLL_LOAD_VIDEO);
	udelay(10);
	wc_reinit_wr(s, (WC_PLL_STROBE + WC_TC_CBUS_STRIDE), 0);
	wc_reinit_wr(s, WC_PY_MODE_ACK, 0);
	msleep(10);
	wc_reinit_wr(s, WC_CG_GSR, ROUTE_ALL);
	for (i = 0; i < 2; i++) {
		wc_reinit_route(s, i ? ROUTE_SLAVE : ROUTE_MAIN);
		wc_reinit_wr(s, WC_CG_BYTE(CG_GCFG), i ? WC_REINIT_GCFG_SLAVE_CLOCKS : WC_REINIT_GCFG_MAIN_CLOCKS);
	}
	wc_reinit_route(s, ROUTE_ALL);
	wc_reinit_wr(s, WC_BAR1_6050, s->saved[MEM6050]);
	wc_reinit_wr(s, WC_BAR1_40A0, s->saved[PLL40A0]);
	wc_reinit_wr(s, (WC_BAR1_40A0 + WC_TC_CBUS_STRIDE), s->saved[PLL44A0]);
	wc_reinit_wr(s, WC_BAR1_6080, s->saved[MEM6080]);
	wc_reinit_wr(s, WC_BAR1_4090, s->saved[MEM4090]);
	wc_reinit_wr(s, (WC_BAR1_4090 + WC_TC_CBUS_STRIDE), s->saved[MEM4490]);
	wc_reinit_wr(s, WC_BAR1_60C0, WC_REINIT_PLL_LOAD_ALL);
	udelay(10);
	wc_reinit_wr(s, WC_BAR1_60C0, 0);
	msleep(10);
	if (s->error)
		return s->error;

	pr_info("Wildcat reinit: ProgramClocks3 H/J runtime clocks\n");
	wc_reinit_rmw(s, WC_PY_TBUSCTL, ~0U, WC_REINIT_TBUS_CLOCK_MASK);
	wc_reinit_rmw(s, WC_BAR1_3184, ~0U, 1);
	wc_reinit_rmw(s, WC_PY_TBUSCTL, WC_REINIT_TBUS_TIMING_KEEP, WC_REINIT_TBUS_RUNTIME);
	wc_reinit_pll(s, WC_REINIT_ICS9161_BUS_85MHZ);
	wc_reinit_pll(s, WC_REINIT_ICS9161_CORE_35MHZ);
	wc_reinit_pll(s, WC_REINIT_ICS9161_RUNTIME);
	if (toggle_31d0)
		wc_reinit_rmw(s, WC_BAR1_31D0, ~0U, 1);
	wc_reinit_rmw(s, WC_PY_TBUSCTL, ~WC_REINIT_TBUS_CLOCK_23, 0);
	usleep_range(1000, 1100);
	wc_reinit_rmw(s, WC_PY_TBUSCTL, ~WC_REINIT_TBUS_CLOCK_22, 0);
	wc_reinit_rmw(s, WC_BAR1_3184, ~1U, 0);
	msleep(11);
	wc_reinit_pll(s, WC_REINIT_ICS9161_BUS_85MHZ);
	wc_reinit_pll(s, WC_REINIT_ICS9161_CORE_91MHZ);
	wc_reinit_pll(s, WC_REINIT_ICS9161_RUNTIME);
	wc_reinit_route(s, ROUTE_ALL);
	wc_reinit_wr(s, WC_CG_VIDEO_CLK_CTRL, 0);
	wc_reinit_wr(s, (WC_PLL_DATA + WC_TC_CBUS_STRIDE), s->saved[PLL44B0]);
	wc_reinit_wr(s, (WC_PLL_STROBE + WC_TC_CBUS_STRIDE), WC_REINIT_PLL_LOAD_VIDEO);
	udelay(10);
	wc_reinit_wr(s, (WC_PLL_STROBE + WC_TC_CBUS_STRIDE), 0);
	msleep(100);
	return s->error;
}

static int wc_reinit_startup(struct wc_reinit_state *s)
{
	unsigned int i, j, ntc;

	pr_info("Wildcat reinit: Init3 Tomcat/Cougar startup\n");
	/* IRQs remain disabled in this standalone operation; KMS arms them. */
	wc_reinit_wr(s, WC_PY_CSR, WC_INTR_ACK_MASK);
	wc_reinit_wr(s, WC_PY_DHWM, WC_REINIT_FIFO_WATERMARK);
	wc_reinit_wr(s, WC_PY_DTWM, WC_REINIT_FIFO_WATERMARK);
	wc_reinit_wr(s, WC_PY_FBPCTL, 0x40);
	wc_reinit_rmw(s, WC_PY_DCSR, WC_REINIT_DCSR_START_KEEP, WC_REINIT_DCSR_START);
	wc_reinit_wr(s, WC_PY_PUTPTR, WC_REINIT_PUTPTR);
	wc_reinit_wr(s, WC_PY_GETPTR, WC_REINIT_GETPTR);
	wc_reinit_wr(s, WC_BAR1_31BC, 0x40);
	/* Init3's Tomcat topology.  DetermineConfiguration3@001180f4 takes both
	 * the Tomcat count and the CBus count from header 0x32a4 & 0xf, one
	 * Tomcat per CBus.  One Tomcat is configured directly; more take one
	 * broadcast write carrying the CBus count, and every Tomcat's TC_CSR is
	 * dummy-read before the start and polled after it
	 * (docs/03-probe-init-and-safety.md section 3.7.3). */
	ntc = wc_reinit_rd(s, (WC_PY_CONFIG_HEADER_REGION + 4)) & 0xf;
	if (!s->error && (!ntc || ntc > 4)) {
		pr_err("Wildcat reinit: implausible Tomcat count %u\n", ntc);
		s->error = -EINVAL;
	}
	if (s->error)
		return s->error;
	if (ntc == 1)
		wc_reinit_wr(s, WC_TC_CONFIG_AT(0), WC_REINIT_TC_CONFIG_ONE);
	else
		wc_reinit_wr(s, WC_TC_BROADCAST_CONFIG, WC_REINIT_TC_CONFIG_MANY | (ntc - 1) << 4);
	for (i = 0; i < ntc; i++)
		wc_reinit_rd(s, WC_TC_CSR_AT(i));
	wc_reinit_wr(s, WC_TC_BROADCAST_CSR, 1);
	for (i = 0; i < ntc; i++)
		wc_reinit_poll(s, WC_TC_CSR_AT(i), WC_TC_STAT_IDLE, WC_TC_STAT_IDLE, 1000000);
	for (i = 0; i < 2; i++) {
		wc_reinit_route(s, i ? ROUTE_SLAVE : ROUTE_MAIN);
		wc_reinit_wr(s, WC_CG_BYTE(CG_GCFG), i ? WC_REINIT_GCFG_SLAVE_START : WC_REINIT_GCFG_MAIN_START);
	}
	wc_reinit_route(s, ROUTE_ALL);
	wc_reinit_wr(s, WC_STATUS, 1);
	for (i = 0; i < 2; i++) {
		wc_reinit_route(s, i ? ROUTE_SLAVE : ROUTE_MAIN);
		wc_reinit_poll(s, WC_STATUS, WC_STATUS_DONE, WC_STATUS_DONE, 1000000);
	}
	wc_reinit_route(s, ROUTE_ALL);
	wc_reinit_wr(s, WC_COLOR_MODE0, WC_REINIT_CMC0);
	wc_reinit_wr(s, (WC_COLOR_MODE0 + 4), WC_REINIT_CMC1);
	wc_reinit_wr(s, (WC_COLOR_MODE0 + 8), WC_REINIT_CMC2);
	wc_reinit_wr(s, (WC_COLOR_MODE0 + 12), WC_REINIT_CMC3);
	wc_reinit_wr(s, WC_CMAP_INDEX, 0);
	wc_reinit_wr(s, WC_CMAP_DATA, WC_REINIT_CLUT_CLEAR_MASK);
	wc_reinit_wr(s, WC_CMAP_DATA, 0);
	wc_reinit_wr(s, WC_CG_BYTE(CG_RFRSHCTRL), s->saved[REFRESH]);
	wc_reinit_wr(s, WC_BAR1_8180, s->saved[CG8180]);
	wc_reinit_wr(s, WC_CG_BYTE(CG_FRMBUFMEMCTRL), s->saved[FBMEM]);
	wc_reinit_wr(s, WC_BAR1_8160, s->saved[CG8160]);
	wc_reinit_wr(s, WC_CG_BYTE(CG_TXTMEMCTRL), s->saved[TEXMEM]);
	wc_reinit_wr(s, WC_BAR1_31C8, 1);
	wc_reinit_wr(s, WC_CG_VIDEO_CLK_CTRL, WC_REINIT_VIDEO_CLOCK_START);
	for (i = 0; i < 2; i++) {
		wc_reinit_route(s, i ? ROUTE_SLAVE : ROUTE_MAIN);
		for (j = 0; j < 6; j++)
			wc_reinit_wr(s, WC_BAR1_8190 + 4 * j, s->ddr[i][j]);
	}
	wc_reinit_route(s, ROUTE_ALL);
	wc_reinit_wr(s, WC_DMA_CTRL, 0);
	wc_reinit_wr(s, WC_DMA_NEXTCB, 0);
	wc_reinit_wr(s, WC_DMA_CURCB, 0);
	wc_reinit_wr(s, WC_DMA_STATUS1, 0);
	wc_reinit_wr(s, WC_PY_CSR, WC_INTR_ACK_MASK);
	return s->error;
}

static int wc_reinit_snapshot(struct wc_reinit_state *s)
{
	u32 old_route, v;
	unsigned int i, j;
	int ret;

	for (i = 0; i < ARRAY_SIZE(expected_header); i++) {
		v = wc_reinit_rd(s, WC_PY_CONFIG_HEADER_REGION + 4 * i);
		if (s->error || v != expected_header[i]) {
			pr_err("Wildcat reinit: unexpected header[%u]=%08x\n", i, v);
			ret = s->error ?: -ENODEV;
			return ret;
		}
	}
	old_route = wc_reinit_rd(s, WC_CG_GSR);
	for (i = 0; i < ARRAY_SIZE(saved_offsets); i++) {
		s->saved[i] = wc_reinit_rd(s, saved_offsets[i]);
		pr_debug("Wildcat reinit: saved BAR1+%04x=%08x\n",
			saved_offsets[i], s->saved[i]);
	}
	if ((s->saved[VIDCLK] & 2) || s->saved[MEM6050] != 0x001b8233 ||
	    s->saved[MEM6080] != 0x00138446 || s->saved[MEM4090] != 0x101 ||
	    s->saved[MEM4490] != 0x110 || s->saved[PLL40A0] != 0xaa57004e ||
	    s->saved[PLL44A0] != 0xaa67281d || s->saved[PLL44B0] != 0xb26728f8) {
		pr_err("Wildcat reinit: snapshot does not match vendor single-pipe configuration\n");
		ret = -ENODEV;
		return ret;
	}
	for (i = 0; i < 2 && !s->error; i++) {
		wc_reinit_route(s, i ? ROUTE_SLAVE : ROUTE_MAIN);
		if (!(wc_reinit_rd(s, WC_STATUS) & WC_STATUS_DONE))
			s->error = -EBUSY;
		for (j = 0; j < 6; j++) {
			s->ddr[i][j] = wc_reinit_rd(s, WC_BAR1_8190 + 4 * j);
			pr_debug("Wildcat reinit: DDR cougar%u word%u=%08x\n",
				i, j, s->ddr[i][j]);
		}
	}
	wc_reinit_route(s, old_route);
	ret = s->error;
	if (ret)
		return ret;
	return 0;
}

#endif /* SPARC64_HAVE_GUARDED_MMIO */
#endif
