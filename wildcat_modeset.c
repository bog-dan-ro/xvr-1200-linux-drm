// SPDX-License-Identifier: GPL-2.0
#include "wildcat_kms.h"

static bool param_interlace;
module_param_named(interlace, param_interlace, bool, 0444);
MODULE_PARM_DESC(interlace, "Lab: admit the vendor interlaced field-chain timing");

/* ============================ real mode-set =================================
 *
 * Ported 1:1 from the Solaris 9 XVR-1200 kernel driver (/solaris9/jfb):
 * jfb_video_init -> jfb_load_sync_regs -> jfb_video_layout ->
 * jfb_multiview_init, per docs/04-display-and-modeset.md section 4.9.
 * Every formula was decompile-extracted and verified byte-exact against the
 * live OBP-programmed registers of this board (VESA 1280x1024@60: PLL word
 * 0xa9373fbc, RESOLVER 0x83ff1400, HSYNC 0x02d00298, HBLANK 0x034c0280,
 * HSHIFT 0x0280034c, VSYNC_P5 0x08080802, VBLANK_P5 0x08540800, RAMDAC base
 * 0x0833xxxx, VCC base 0x111000).  Known jfb-vs-OBP deltas we inherit from
 * jfb (Sun's shipping driver, so presumed at least as correct as the boot
 * fcode): the pixel-FIFO "+a" addend is one less than OBP's and FIFO_CTRL's
 * low byte carries c2 (OBP: c1); VTG bit5 stays 0 (OBP sets it); the
 * multiview align reg ends up 0 (OBP leaves it set).
 *
 * Single head (pipe 0) only.  NOTE the "slave" routing pass is NOT a second
 * head: with 2 Cougar rasterizers on one pipe, the second Cougar is brought
 * up through the slave/load routing words (DetermineConfiguration3: slave =
 * (((1<<n)-2) | 0x200) | 0x10f0000 = 0x010f0202 for n=2 — non-zero, so the
 * slave branches below DO run on the XVR-1200).
 */

/* Wildcat on-chip video PLL ("PLL6s2"/FSC, 67.5MHz reference — strap
 * 0x32ba bit4 confirms the 67.5MHz variant on this board):
 *   out kHz = 67500*M/(N*P1*P2),  M 3..72, N 1..27, P1/P2 1..8,
 *   VCO = 67500*M/N in [vco_min(M) .. 800000] kHz,
 *   vco_min = 400/604/700 MHz for M 3-34 / 35-50 / 51-72.
 * Tables verbatim from /solaris9/jfb .rodata @0x1283ec
 * (docs/04-display-and-modeset.md section 4.6). */
static const u8 wc_pll_mval[22] = {
	0x00, 0xbc, 0x70, 0xfa, 0x3b, 0x6e, 0xf1, 0xb3, 0x4d, 0xec, 0x2b,
	0x29, 0xcb, 0x83, 0x84, 0xa2, 0x7b, 0x72, 0x18, 0x73, 0x69, 0x00,
};
static const u8 wc_pll_nval[12] = {
	0x00, 0x14, 0x19, 0x22, 0x34, 0x06, 0x17, 0x18, 0x1d, 0x1e, 0x1f, 0x00,
};
static const u8 wc_pll_pval[9] = { 0, 7, 6, 5, 4, 3, 2, 1, 0 };
static const u8 wc_pll_ctrl[5] = { 0x21, 0x29, 0x2a, 0x32, 0x73 };
/* (P2<<4 | P1) pairs, descending P1*P2 product — search order matters */
static const u8 wc_pll_p1p2[30] = {
	0x88, 0x87, 0x77, 0x86, 0x76, 0x85, 0x66, 0x75, 0x84, 0x65,
	0x74, 0x55, 0x83, 0x73, 0x54, 0x63, 0x82, 0x53, 0x72, 0x62,
	0x52, 0x33, 0x81, 0x71, 0x61, 0x51, 0x41, 0x31, 0x21, 0x11,
};

/* GetPllVideoRegisterValue (jfb @0x115f54).  Hardware-verified: (M=8, N=1,
 * P1=1, P2=5) -> 0xa9373fbc, the exact word OBP left in the PLL bank. */
static u32 wc_pll_word(u32 m, u32 n, u32 p1, u32 p2)
{
	u32 mbit = m & 7, menc, nenc, ctrl;

	menc = ((wc_pll_mval[m >> 3] >> mbit) |
		(wc_pll_mval[(m >> 3) + 1] << (8 - mbit))) & 0xff;
	if (n == 1) {
		nenc = 0x3f;
	} else {
		u32 nbit = n % 6;

		nenc = ((wc_pll_nval[n / 6] >> nbit) |
			(wc_pll_nval[n / 6 + 1] << (6 - nbit))) & 0x3f;
	}
	ctrl = m < 5 ? wc_pll_ctrl[0] : m < 17 ? wc_pll_ctrl[1] :
	       m < 35 ? wc_pll_ctrl[2] : m < 71 ? wc_pll_ctrl[3] :
	       wc_pll_ctrl[4];
	return 0x80000000 | ctrl << 24 | (u32)wc_pll_pval[p2] << 20 |
	       (u32)wc_pll_pval[p1] << 16 | nenc << 8 | menc;
}

/* jfb_calc_video_pll (@0x1160dc), best-fit variant (closest != 0).  The
 * original accepts candidates inside a symmetric band of ±tol permille and
 * widens tol 4..18, tracking min |err| across all passes; each pass's
 * candidate set is a subset of the ±18‰ one and the scan order inside a
 * pass is identical, so a single ±18‰ best-fit pass is equivalent. */
static int wc_pll_calc(u32 target_khz, u32 *achieved_khz, u32 *pll_word)
{
	u32 lo = target_khz - target_khz * 18 / 1000;
	u32 hi = target_khz + target_khz * 18 / 1000;
	u32 best = 0, best_err = ~0u, bm = 0, bn = 0, bp1 = 0, bp2 = 0;
	u32 n, m, i;

	if (!target_khz || target_khz > 350000)
		return -EINVAL;
	for (n = 1; n <= 27; n++) {
		u32 vco_unit = 67500 / n;	/* integer div first, as jfb */

		if (vco_unit < 2500)
			break;
		for (i = 0; i < 30; i++) {
			u32 p1 = wc_pll_p1p2[i] & 0xf, p2 = wc_pll_p1p2[i] >> 4;

			for (m = 72; m >= 3; m--) {
				u32 vco = vco_unit * m, cand, err;
				u32 vco_min = m >= 51 ? 700000 :
					      m >= 35 ? 604000 : 400000;

				if (vco > 800000)
					continue;
				if (vco < vco_min)
					break;
				cand = 67500 * m / (n * p1 * p2);
				if (cand > hi)
					continue;
				if (cand < lo)
					break;	/* cand only shrinks with m */
				err = cand > target_khz ? cand - target_khz :
							  target_khz - cand;
				if (err < best_err) {
					best_err = err;
					best = cand;
					bm = m;
					bn = n;
					bp1 = p1;
					bp2 = p2;
					if (!err)
						goto done;
				}
			}
		}
	}
done:
	if (!best)
		return -ERANGE;
	*achieved_khz = best;
	*pll_word = wc_pll_word(bm, bn, bp1, bp2);
	return 0;
}

/* PLL bank load strobe (pipe 0 == the shared bank at the same offset) */
static void wc_pll_load(struct wildcat_device *wc, u32 word)
{
	writel(word, wc->regs + WC_PLL_DATA);
	writel(0x1000, wc->regs + WC_PLL_STROBE);
	udelay(10);
	writel(0, wc->regs + WC_PLL_STROBE);
}

/* CGWriteSubsystemRoutingRegister: write the GSR; if the 0xff00 field
 * changed, strobe DOG_TRACK_TIMING x10 (read + write back). */
void wc_write_gsr(struct wildcat_device *wc, u32 val)
{
	u32 old;
	int i;

	/*
	 * A ring texture copy may be executing, and no Cougar-side register may
	 * be read until it is witnessed (docs/11-textures.md section 11.14.6).
	 * A producer beside the live ring only ever re-asserts the routing that
	 * is already installed, so skip that rather than read 0x8040 to learn
	 * it.  Any other routing still takes the full sequence below.
	 */
	if (READ_ONCE(wc->texcopy_irq_masked) && !wc->gsr_park_depth &&
	    wc->gsr_shadow && val == wc->gsr_shadow)
		return;
	old = readl(wc->regs + WC_CG_GSR);

	/* The routed subsystem source (PY_CSR INT_SUBSYS 0x00080000) is LEVEL-
	 * driven by the OR of the cougar leaves (CG_CSR 0x8044), but a leaf ack
	 * only reaches the cougars the GSR low byte write-enables.  So the ack
	 * routing must write-enable a SUPERSET of the arm routing -- and every
	 * arm site (wc_enable_vblank, wc_vrt_arm, wc_vblank_window_open) writes
	 * 0x8044 under the resting gsr_main.  Installing a smaller set with the
	 * source armed leaves a leaf unreachable and the line re-fires forever:
	 * measured: 523 026 -> 30 214 725 interrupts in ~3 minutes,
	 * cured only by restoring 0x010f0103.
	 *
	 * The vendor obeys the same invariant from the other side, which is why
	 * copying its shape would be wrong here: jfb_clr_pending_vrt_intr does
	 * re-route per pipe, but dwNumPipes == 1 on the XVR-1200, so the loop
	 * runs ONCE and installs dwSubsysRoutingLoad = 0x010f0101 -- cougar 0
	 * only.  It is safe because jfb_arm_vrt arms under that same word.  The
	 * rule is symmetry, not iteration.  Park through wc_gsr_park() instead.
	 * See docs/04-display-and-modeset.md section 4.11.
	 */
	if (!wc->gsr_park_depth &&
	    (wc_intr_enable_mask(wc) & WC_INTR_EN(WC_INTR_SUBSYS)) &&
	    ((wc->gsr_main & 0xffu) & ~(val & 0xffu)))
		drm_WARN_ONCE(&wc->drm, true,
			      "GSR %08x drops cougar(s) %02x with the routed subsystem IRQ armed\n",
			      val, (wc->gsr_main & 0xffu) & ~(val & 0xffu));

	writel(val, wc->regs + WC_CG_GSR);
	wc->gsr_shadow = val;
	if ((old ^ val) & 0xff00)
		for (i = 0; i < 10; i++)
			writel(readl(wc->regs + WC_CG_DOG_TRACK),
			       wc->regs + WC_CG_DOG_TRACK);
}

/*
 * Park the subsystem routing on a subset of the cougars.
 *
 * Mask the routed subsystem source FIRST, then move the routing: while parked,
 * wc_irq() cannot reach a deselected cougar's leaf, and INT_SUBSYS is a level
 * the ISR would otherwise spin on.  Masking goes through wc_intr_enable_mask()
 * like every other demand source, so a park cannot clobber a thermal or DMA
 * enable it does not know about.
 *
 * Parks nest; only the outermost restores.  The broadcast 0x010f01ff is a
 * superset of gsr_main and needs no masking, though using the helper there
 * costs nothing.
 */
void wc_gsr_park(struct wildcat_device *wc, u32 route)
{
	unsigned long flags;

	spin_lock_irqsave(&wc->irq_lock, flags);
	if (!wc->gsr_park_depth++)
		wc->gsr_park_saved = readl(wc->regs + WC_CG_GSR);
	wc_intr_rearm(wc);		/* drops WC_INTR_SUBSYS, keeps the rest */
	wc_write_gsr(wc, route);
	spin_unlock_irqrestore(&wc->irq_lock, flags);
}

/*
 * Restore the entry routing, W1C whatever latched while we were away, then
 * expose the source again.  The leaf ack has to happen AFTER the routing is
 * back, or it lands on the wrong cougar -- which is the whole defect.
 */
void wc_gsr_unpark(struct wildcat_device *wc)
{
	unsigned long flags;
	u32 csr, ack;

	spin_lock_irqsave(&wc->irq_lock, flags);
	if (WARN_ON(!wc->gsr_park_depth))
		goto out;
	if (--wc->gsr_park_depth)
		goto out;
	wc_write_gsr(wc, wc->gsr_park_saved);
	csr = readl(wc->regs + WC_STATUS);
	ack = (csr & WC_STATUS_KEEP) | WC_STATUS_VRT_PEND;
	if (wc->vblank_irq_enabled || wc->swap_vrt_armed)
		ack |= WC_STATUS_VRT_EN;
	if (csr & WC_STATUS_PAUSE_PEND)		/* only W1C what is actually set */
		ack |= WC_STATUS_PAUSE_PEND;
	writel(ack, wc->regs + WC_STATUS);
	readl(wc->regs + WC_STATUS);		/* posted-write flush */
	wc->subsys_stormed = false;		/* a deliberate re-arm clears the latch */
	wc_intr_rearm(wc);
out:
	spin_unlock_irqrestore(&wc->irq_lock, flags);
}

/*
 * Open a vblank window: arm VRT (CSR bit16) + clear pending (bit24, w1c), then
 * poll pending for a bit over one frame.  The proven wcreg `cmc` protocol
 * (jfb_arm_vrt combo).  Returns false on timeout, where the caller should just
 * proceed -- worst case is one visible tear frame, which is what the tool does.
 *
 * The blanking interval is only ~650us at 1280x1024. A sleeping 50-100us poll
 * occasionally resumed after that whole window under suite load (caught by
 * wcswapmisr as one mixed frame in ~150 swaps), so both modeset and SWAP use
 * the precise udelay poll. While it owns VRT, the top-level subsystem IRQ is
 * masked; DRM enable/disable still records demand, and close restores the
 * matching mask. This prevents the ISR from consuming bit 24 first.
 */
bool wc_vblank_window_open(struct wildcat_device *wc, bool may_sleep)
{
	void __iomem *regs = wc->regs;
	unsigned long flags;
	u32 csr;
	int i;

	(void)may_sleep;

	/* This poll masks the routed subsystem interrupt below, which is the only
	 * thing that can release a chain held by an asynchronous swap.  Let it go
	 * first; this caller is about to own the blanking interval anyway. */
	wc_swap_release_hold(wc);

	spin_lock_irqsave(&wc->irq_lock, flags);
	wc->vblank_polling = true;
	/* Keep DMA completion (and the thermal guard, if it owns WC_INTR_TOMCAT)
	 * live, but reserve VRT bit 24 for this poll: vblank_polling is already
	 * set, so wc_intr_enable_mask() drops WC_INTR_SUBSYS by itself. */
	wc_intr_rearm(wc);
	csr = readl(regs + WC_STATUS);
	writel((csr & WC_STATUS_KEEP) | WC_STATUS_VRT_EN | WC_STATUS_VRT_PEND,
	       regs + WC_STATUS);
	readl(regs + WC_STATUS);
	spin_unlock_irqrestore(&wc->irq_lock, flags);
	for (i = 40000; i; i--) {  /* ~40ms: more than two frames */
		if (readl(regs + WC_STATUS) & WC_STATUS_VRT_PEND) {
			/* If DRM acquired vblank while the poll had the IRQ masked,
			 * account this physical edge instead of losing an MSC. */
			if (READ_ONCE(wc->vblank_irq_enabled) &&
			    drm_dev_has_vblank(&wc->drm))
				drm_crtc_handle_vblank(&wc->pipe.crtc);
			return true;
		}
		udelay(1);
	}
	return false;
}

/* Ack the pending flag and disarm.  Pairs with wc_vblank_window_open(). */
void wc_vblank_window_close(struct wildcat_device *wc)
{
	void __iomem *regs = wc->regs;
	unsigned long flags;
	u32 csr, intr, keep_armed;

	spin_lock_irqsave(&wc->irq_lock, flags);
	csr = readl(regs + WC_STATUS);
	wc->vblank_polling = false;
	/* An asynchronous swap's own VRT arming outlives this poll and has to be
	 * put back, or its edge history stops and every later edge looks late. */
	keep_armed = (wc->vblank_irq_enabled || wc->swap_vrt_armed) ?
		     WC_STATUS_VRT_EN : 0;
	writel((csr & (WC_STATUS_KEEP & ~WC_STATUS_VRT_EN)) | keep_armed |
	       WC_STATUS_VRT_PEND,
	       regs + WC_STATUS);
	/* The leaf was serviced by the poll. Ack its latched top summary before
	 * exposing the source again, or the ISR can count the same edge twice.
	 * vblank_polling was cleared above, so wc_intr_enable_mask() restores the
	 * SUBSYS term this used to rebuild by hand -- and, unlike the old local
	 * copy, it does not drop a thermal source armed behind our back. */
	intr = readl(wc->regs + WC_INTR_STATUS);
	writel((intr & WC_INTR_SUBSYS) | wc_intr_enable_mask(wc),
	       wc->regs + WC_INTR_STATUS);
	readl(regs + WC_STATUS);
	spin_unlock_irqrestore(&wc->irq_lock, flags);
}

/*
 * Forget the measured refresh period.
 *
 * vrt_period_ns is a running MINIMUM of serviced-edge intervals, so it adapts
 * downwards on its own but never upwards: left over from a faster mode it would
 * make every edge of a slower one look late, and an asynchronous swap would
 * hold until something forced it.  Any path that changes the timing calls this.
 */
void wc_vrt_forget_period(struct wildcat_device *wc)
{
	unsigned long flags;

	spin_lock_irqsave(&wc->irq_lock, flags);
	wc->vrt_last = 0;
	wc->vrt_period_ns = 0;
	wc->vrt_period_samples = 0;
	spin_unlock_irqrestore(&wc->irq_lock, flags);
}

/* Write the four CG_COLOR_MODE_CTRL descriptors inside a vblank window. */
void wc_write_cmc(struct wildcat_device *wc, const u32 cmc[4])
{
	int i;

	wc_vblank_window_open(wc, false);
	for (i = 0; i < 4; i++)
		writel(cmc[i], wc->regs + WC_COLOR_MODE0 + 4 * i);
	wc_vblank_window_close(wc);
}

/* Console/OBP CMC restore set (cmtable — the only four values Solaris ever
 * programs; slot 1 = the 8bpp indexed overlay the console WID selects). */
const u32 wc_cmc_console[4] = {
	WC_CMC_CONSOLE0, WC_CMC_CONSOLE1, WC_CMC_CONSOLE2, WC_CMC_CONSOLE3,
};

/* BAR0 decode follows the plane descriptors and ends at FB_INVALID, not at
 * a fixed 30 MiB (docs/01-hardware-overview.md section 1.5.2). Admit the full
 * ladder plus the existing hidden/private target reservation together.
 */
enum drm_mode_status wc_mode_check(struct wildcat_device *wc,
					  const struct drm_display_mode *mode)
{
	u64 vram = pci_resource_len(to_pci_dev(wc->drm.dev), 0);
	u64 end = 0;
	static const u8 spans[] = { 4, 4, 1, 1, 4, 1 };
	struct wc3d_target target;
	u32 bytes, stride;
	u32 khz, word;
	unsigned int i;

	if (mode->hdisplay <= 0 || mode->hdisplay > WC_MAX_WIDTH ||
	    mode->vdisplay <= 0 || mode->vdisplay > WC_MAX_HEIGHT ||
	    mode->hsync_start < mode->hdisplay ||
	    mode->hsync_end <= mode->hsync_start || mode->htotal <= mode->hsync_end ||
	    mode->vsync_start < mode->vdisplay ||
	    mode->vsync_end <= mode->vsync_start || mode->vtotal <= mode->vsync_end)
		return MODE_BAD;
	stride = 1u << order_base_2(mode->hdisplay);
	bytes = stride * mode->vdisplay;
	if ((mode->flags & DRM_MODE_FLAG_INTERLACE) && !param_interlace)
		return MODE_NO_INTERLACE;
	if (mode->flags & DRM_MODE_FLAG_3D_MASK)
		return MODE_NO_STEREO;
	if (mode->flags & (DRM_MODE_FLAG_CSYNC | DRM_MODE_FLAG_PCSYNC |
			   DRM_MODE_FLAG_NCSYNC))
		return MODE_BAD;
	if (mode->flags & DRM_MODE_FLAG_DBLSCAN)
		return MODE_NO_DBLESCAN;
	for (i = 0; i < ARRAY_SIZE(spans); i++)
		end = ALIGN(end + (u64)spans[i] * bytes, SZ_4K);
	if (end + bytes > vram)
		return MODE_MEM;
	if (wc->num_cougars == 2 &&
	    (wc3d_plan_target(&target, mode->hdisplay, mode->vdisplay,
			      stride, wc->num_cougars, vram, 1) ||
	     wc3d_plan_target(&target, mode->hdisplay, mode->vdisplay,
			      stride, wc->num_cougars, vram, 0)))
		return MODE_MEM;
	if (!wc->truecolor && bytes > WC_SCRATCH_SIZE)
		return MODE_MEM;
	if (wc_pll_calc(mode->clock, &khz, &word))
		return MODE_CLOCK_RANGE;
	return MODE_OK;
}

/* The full mode-set.  Caller must have drained the 2D engine (jfb calls
 * ifb_flush_graphics + jfb_wait_piosafe first).  Register write ORDER is
 * preserved from the jfb_load_sync_regs decompile; the udelay(1000)s are
 * the vendor's drv_usecwait guards. */
int wc_modeset(struct wildcat_device *wc,
		      const struct drm_display_mode *mode)
{
	void __iomem *regs = wc->regs;
	u32 w = mode->hdisplay, h = mode->vdisplay;
	u32 n = wc->num_cougars;
	/* horizontal positions in half-pixels (2 dots/clock), active-first */
	u32 hss = (w >> 1) + ((mode->hsync_start - w) >> 1);
	u32 hse = hss + ((mode->hsync_end - mode->hsync_start) >> 1);
	u32 htot = hse + ((mode->htotal - mode->hsync_end) >> 1);
	/* vertical positions in HALF-LINES: the VTG counts half-lines — the
	 * Sun mode table stores 2x the VESA line values (hw-verified:
	 * VBLANK_P5 readback 0x08540800 = 2132<<16|2048 for 1024/1066) */
	u32 va = h * 2;
	u32 vss = va + (mode->vsync_start - mode->vdisplay) * 2;
	u32 vse = vss + (mode->vsync_end - mode->vsync_start) * 2;
	u32 vtot = vse + (mode->vtotal - mode->vsync_end) * 2;
	u32 p4sync = 0, p4blank = 0;
	u32 vcc, vtg, vtg_full, vtg_final, resolver, ramdac, align, shift;
	u32 t, pos, delta, thresh, ratio, fa, fb1, fb2, fc1, fc2;
	u32 pll, achieved, logw, stride, bytes, imgspan;
	u32 img0, img1, ovl0, ovl1, depth, stencil, invalid;
	bool boost = false;
	u32 clksrc, v;
	int ret, i;

	/* jfb_load_sync_regs@00120d04: interlace starts a field at H half-
	 * lines and duplicates its chain into P4/P5. DRM supplies full-frame
	 * porch differences, already the half-line counts of one field.
	 */
	if (mode->flags & DRM_MODE_FLAG_INTERLACE) {
		va = h;
		vss = va + mode->vsync_start - h;
		vse = vss + mode->vsync_end - mode->vsync_start;
		vtot = vse + mode->vtotal - mode->vsync_end;
		p4sync = vse << 16 | vss;
		p4blank = vtot << 16 | va;
		va += vtot;
		vss += vtot;
		vse += vtot;
		vtot *= 2;
	}

	ret = wc_pll_calc(mode->clock, &achieved, &pll);
	if (ret)
		return ret;

	/* CG_VIDEO_CLOCK_CONTROL base: DotsPerClock = log2(nCougars) in
	 * bit-nibbles 20/16/12 (jfb g_jfb_vcc_dotsperclock_by_ncougars[n]);
	 * VCC bit2 is suppressed (hard) on this family, bit1 only matters
	 * on 1-cougar boards. */
	vcc = n == 2 ? 0x111000 : 0;
	if (n == 1 && !wc->suppress_1c_vcc_bit1)
		vcc |= 2;

	/* pixel-FIFO timing bytes (FSC PLL type 3):
	 * ratio = MHz/(4*nCougars)/ClkGenCFreqTimes2, 16.16 fixed point */
	ratio = ((achieved / 1000) << 14) / n / wc->clkgen_c2;
	fa  = (ratio * 24 + 0xffff) >> 16;
	fb1 = ((ratio * 79 + 0xffff) >> 16) + 6;
	fb2 = fb1 + fa;
	fc1 = ((ratio * 83 + 0xffff) >> 16) + 6;
	fc2 = fc1 + fa;

	/* CG_RAMDAC_CONTROL base.
	 *
	 * PY_CLKSRC bit 3 is head-0 DISPLAY PRESENT and bit 5 is head-1, proved
	 * from WCdoDDC@000189b2 in the RHEL3 DDX: it selects mask 8
	 * for monitorIndex 0 and 0x20 for 1, and returns without even attempting
	 * EDID when the bit is clear.  wcSetModeForScreen reads the same two bits
	 * and folds them into what it writes back (bit 3 -> value 5 not 4, bit 5
	 * -> |0x10), which is the read-modify-write replayed below.  The comment
	 * here used to call bit 3 "pipe-0 flavour", which was an honest guess;
	 * this is the citation.  Behaviour is unchanged -- we already matched the
	 * vendor.  See docs/04-display-and-modeset.md section 4.15.
	 */
	clksrc = readl(regs + WC_PY_CLKSRC);
	ramdac = (clksrc & WC_PY_CLKSRC_DISP0) ? 0x300000 : 0;	/* head-0 display present */
	ramdac |= n == 1 ? 0x70000 : n == 2 ? 0x30000 : 0x10000;
	ramdac |= 0x8000000;	/* internal RAMDAC PLL (WC4 never suppresses) */

	/* CG_VTG_CONTROL (no sync-on-green/composite/interlace support) */
	vtg = WC_VTG_CTRL_BASE | (wc->vtg_bit18 ? WC_VTG_CTRL_BIT18 : 0);
	if (mode->flags & DRM_MODE_FLAG_PHSYNC)
		vtg |= WC_VTG_CTRL_HSYNC_POS;
	if (mode->flags & DRM_MODE_FLAG_PVSYNC)
		vtg |= WC_VTG_CTRL_VSYNC_POS;
	shift = n == 1 ? 5 : n * 4 + 0xd;
	vtg_full = vtg | shift << 8;

	/* CG_RESOLVER_CONTROL: t = ceil(ceil(w/n)/32) 32px tile columns per
	 * cougar, top nibble = last-column leftover in 4n-px units */
	t = ((w + n - 1) / n + 31) >> 5;
	resolver = ((w - (t - 1) * n * 32 + n * 4 - 1) / (n * 4)) << 28 |
		   (h - 1) << 16 | t << 8;
	if (mode->flags & DRM_MODE_FLAG_INTERLACE)
		resolver |= 2;

	/* multiview pixel-align position: a V position just inside the
	 * longest blank sub-region, in (half-lines/2) << 7 */
	delta = (vtot * 6 + 999) / 1000;
	thresh = ((vtot * 6 + 999) / 500) & ~1u;
	if ((vss - va) * 2 > thresh)
		pos = va + delta;
	else if ((vse - vss) * 2 > thresh)
		pos = vss + delta;
	else
		pos = vse + delta;
	align = (pos >> 1) << 7;

	/* ---- jfb_video_init steps 4+5: route, clear multisample links ---- */
	wc_write_gsr(wc, wc->gsr_main);
	writel(0, regs + WC_CG_MSLINK0);
	writel(0, regs + WC_CG_MSLINK1);
	writel(0, regs + WC_CG_MSLINK2);
	writel(0, regs + WC_CG_MSLINK3);

	/* ---- jfb_load_sync_regs ---- */
	writel(0, regs + WC_PY_MODE_ACK);
	v = clksrc | 4;
	if (clksrc & 8)
		v = clksrc | 5;
	if (v & 0x20)
		v |= 0x10;
	writel(v, regs + WC_PY_CLKSRC);
	wc_write_gsr(wc, wc->gsr_main);
	writel(vtg_full, regs + WC_CG_VTG_CTRL);
	writel(vcc, regs + WC_CG_VIDEO_CLK_CTRL);

	/* PLL: >120MHz clocks whose word has P1=1 start on a boosted (i.e.
	 * divided-down) post-divider; the real word is restored at the end */
	if ((pll & 0x70000) == (u32)wc_pll_pval[1] << 16 && achieved > 120000) {
		u32 div = 2;

		while (achieved / div >= 120000 && div < 8)
			div++;
		wc_pll_load(wc, (pll & 0xfff8ffff) |
				(u32)wc_pll_pval[div] << 16);
		boost = true;
	} else {
		wc_pll_load(wc, pll);
	}
	udelay(1000);
	writel(vcc | 0x1000000, regs + WC_CG_VIDEO_CLK_CTRL);
	udelay(1000);
	if (wc->gsr_slave) {
		wc_write_gsr(wc, wc->gsr_slave);
		writel(vcc | 0x1000001, regs + WC_CG_VIDEO_CLK_CTRL);
		udelay(1000);
		wc_write_gsr(wc, wc->gsr_load);
	}
	writel(vcc | 0x1000001, regs + WC_CG_VIDEO_CLK_CTRL);
	udelay(1000);
	if (wc->gsr_slave)
		wc_write_gsr(wc, wc->gsr_main);
	writel(vtg_full, regs + WC_CG_VTG_CTRL);
	writel(WC_DPMS_ON, regs + WC_DPMS_STATE);
	writel(vcc | 0x3000001, regs + WC_CG_VIDEO_CLK_CTRL);

	writel(resolver, regs + WC_CG_RESOLVER);
	writel(fb2 << 24 | 0x80000000 | fb1 << 16 | fc2 << 8 | fc1,
	       regs + WC_CG_FIFO_DA_CTRL);
	writel(0x39000000 | fb2 << 16 | 0x3900 | fc2, regs + WC_CG_FIFO_CTRL);
	wc->interlaced = !!(mode->flags & DRM_MODE_FLAG_INTERLACE);
	v = readl(regs + WC_CG_CURSOR_CTRL) & ~0x80000;
	if (wc->interlaced)
		v |= 0x80000;
	writel(v, regs + WC_CG_CURSOR_CTRL);
	writel(hse << 16 | hss, regs + WC_CG_HSYNC);
	writel(htot << 16 | (w >> 1), regs + WC_CG_HBLANK);
	writel((DIV_ROUND_UP(w, n * 4) * n) << 17 | htot,
	       regs + WC_CG_HSHIFT_EN);
	for (i = 0; i < 5; i++) {	/* P0..P3 zero + P4 (no dup chain) */
		writel(0, regs + WC_CG_VSYNC_P(i));
		writel(0, regs + WC_CG_VBLANK_P(i));
	}
	writel(p4sync, regs + WC_CG_VSYNC_P(4));
	writel(p4blank, regs + WC_CG_VBLANK_P(4));
	writel(vse << 16 | vss, regs + WC_CG_VSYNC_P(5));
	writel(vtot << 16 | va, regs + WC_CG_VBLANK_P(5));
	writel(1, regs + WC_CG_TIMING_LATCH);
	writel(align, regs + WC_CG_MVIEW_ALIGN);
	writel(0, regs + WC_CG_CLIP_LOW);
	writel((h - 1) << 16 | (w - 1), regs + WC_CG_CLIP_HIGH);

	/* per-cougar RAMDAC reload, each under its own routing */
	for (i = 0; i < n; i++) {
		wc_write_gsr(wc, WC_GSR_ROUTE_COUGAR(i) | WC_GSR_ROUTE_BASE);
		writel(ramdac | (u32)i << 12, regs + WC_CG_RAMDAC_CTRL);
	}

	/* final VTG enable — issued under the LOAD routing, as jfb does */
	if (wc->vtg_bit18)
		vtg_final = ((vtg & ~2u) | shift << 8) | 1;
	else
		vtg_final = vtg_full | 1;
	if (wc->gsr_slave) {
		wc_write_gsr(wc, wc->gsr_slave);
		writel(vtg_final, regs + WC_CG_VTG_CTRL);
		writel(0, regs + WC_CG_MVIEW_DONE);
		udelay(1000);
	}
	if (!wc->vtg_bit18)
		vtg_final = (vtg_full & ~2u) | 1;
	vtg_final |= 0xf0000;
	/* (sync-on-green / composite-sync would clear bits 17/16 here) */
	wc_write_gsr(wc, wc->gsr_load);
	writel(vtg_final, regs + WC_CG_VTG_CTRL);

	udelay(1000);
	writel(0x80000000, regs + WC_CG_MVIEW_DONE);
	if (wc->gsr_slave)
		wc_write_gsr(wc, wc->gsr_main);
	if (boost) {
		wc_pll_load(wc, pll);
		udelay(1000);
	}
	writel(0xffffffff, regs + WC_CG_UNBLANK0);	/* unblank regs are */
	writel(0x03ffffff, regs + WC_CG_UNBLANK1);	/* enabled on WC4    */
	wc_write_gsr(wc, WC_GSR_ROUTE_BASE | WC_GSR_ROUTE_ALL);
	writel(0, regs + WC_PY_INTERLACE);

	/* ---- jfb_video_layout: buffer bases + direct-access config ----
	 * (reproduces the live OBP layout byte-for-byte at 1280x1024) */
	logw = order_base_2(w);
	stride = 1u << logw;
	bytes = stride * h;
	imgspan = bytes * 4;
	img0 = wc->fb_base32;
	img1 = ALIGN(img0 + imgspan, SZ_4K);
	ovl0 = ALIGN(img1 + imgspan, SZ_4K);
	ovl1 = ALIGN(ovl0 + bytes, SZ_4K);
	depth = ALIGN(ovl1 + bytes, SZ_4K);
	stencil = ALIGN(depth + imgspan, SZ_4K);
	invalid = ALIGN(stencil + bytes, SZ_4K);
	wc_write_gsr(wc, wc->gsr_main);
	writel(img0, regs + WC_FB32_ADDR0);
	writel(img1, regs + WC_FB32_ADDR1);
	writel(ovl0, regs + WC_FB8_ADDR0);
	writel(ovl1, regs + WC_FB8_ADDR1);
	writel(depth, regs + WC_CG_DEPTH_ADDR);
	writel(stencil, regs + WC_CG_STENCIL_ADDR);
	writel(invalid, regs + WC_CG_INVALID_ADDR);
	writel(logw << 16 | 0x1a000088, regs + WC_CONFIG);
	writel((h - 1) << 16 | (w - 1), regs + WC_RESOLUTION);

	/* ---- jfb_multiview_init, single-head tail ---- */
	wc_write_gsr(wc, WC_GSR_ROUTE_BASE | WC_GSR_ROUTE_ALL);
	writel(wc->interlaced ? 0x10 : 0x20, regs + WC_PY_MVIEW_MODE);
	writel(0, regs + WC_CG_MVIEW_ALIGN);

	/* adopt the new scanout geometry */
	wc->width = w;
	wc->height = h;
	wc->stride_px = stride;
	wc->img0 = img0 - wc->fb_base32;	/* == 0: IMAGE0 sits at BAR0+0 */
	wc->img1 = img1 - wc->fb_base32;	/* 8 MiB at 1280x1024 */
	wc->buf0 = ovl0 - img0;
	wc->buf1 = ovl1 - img0;
	wc->cpu_vram_bytes = invalid - img0;
	wc_3d_target_update(wc);
	if (wc->scratch)
		memset(wc->scratch, 0, WC_SCRATCH_SIZE);

	drm_dbg(&wc->drm,
		"modeset %ux%u: clk %u->%u kHz pll %08x vtg %08x resolver %08x fifo %x/%x bufs +%x/+%x stride %u\n",
		w, h, mode->clock, achieved, pll, vtg_final, resolver,
		fb1, fc1, wc->buf0, wc->buf1, stride);
	return 0;
}
/* (The RGB 3-3-2 CLUT ramp wc_load_332_clut lives in wildcat_regs.h; the
 * XRGB8888->RGB332 host-native converter wc_convert_rect lives, with its own
 * endian rationale, in wildcat_display.c.) */
