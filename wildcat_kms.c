// SPDX-License-Identifier: GPL-2.0
/*
 * wildcat_kms — minimal DRM/KMS driver for 3DLabs Wildcat 4 / Sun XVR-1200.
 *
 * Milestone 8 (v0.3) — TRUECOLOR: real 32bpp XRGB8888 scanout from the
 * IMAGE plane, per findings/phase5_display/phase5_truecolor_impl_spec.md
 * (every step hardware-proven 2026-07-10, live wcreg session, screen15.jpg):
 *
 *  - PCI probe (fn0 only); maps BAR1 (register block) and BAR0 (FB aperture).
 *  - Full hardware mode-set on every pipe enable (M7/v0.2), ported 1:1 from
 *    the Solaris 9 XVR-1200 kernel driver (/solaris9/jfb: jfb_video_init ->
 *    jfb_load_sync_regs -> jfb_video_layout -> jfb_multiview_init), per
 *    findings/phase5_display/phase5_modeset_impl_spec.md §8. Video PLL,
 *    VTG/sync/blank timing, pixel FIFO, RAMDAC routing and the scanout
 *    buffer layout are all computed from the requested drm_display_mode;
 *    board parameters (cougar count, clkgen frequency, VTG strap) are read
 *    from the config-header straps like the vendor driver does. The DMT
 *    mode list up to 1280x1024 is exposed; every formula was verified
 *    byte-exact against the live OBP-programmed 1280x1024@60 registers.
 *  - One drm_simple_display_pipe = connector + CRTC + plane + encoder.
 *  - TRUECOLOR (truecolor=1, default): after every modeset the driver fires
 *    the 2D-engine FAST-CLEAR (wc_fast_clear — the RHEL3 WCClearFrameBuffer
 *    packet), which (re)initialises the hidden per-pixel sample/WID/buffer
 *    tag planes the CPU cannot address; without it the IMAGE plane scans out
 *    as tile-alternating garbage (the M5 "checkerboard"). Then all four CMC
 *    descriptors are set to WC_CMC_IMAGE32 and both 8bpp overlay buffers are
 *    filled with the 0xFF transparency key so every pixel shows the IMAGE
 *    plane. Scanout is then a plain CPU copy of XRGB8888 into IMAGE0 ONLY
 *    (single buffer — post-clear IMAGE1 is not scanned, hw-proven), stored
 *    little-endian (the aperture is LE; source is read CPU-native, the
 *    proven M6 endian model).
 *  - FALLBACK (truecolor=0): the proven-clean M6 8bpp overlay path — each
 *    frame converted to RGB332 (host-endian, see wc_convert_rect) and put
 *    into BOTH physical overlay buffers (WC_FB8_ADDR0/1; the RAMDAC picks
 *    buffer 0 or 1 per tile), fixed 3-3-2 CLUT ramp. Coarse colour, kept as
 *    the known-good path and for console-restore experiments.
 *
 *  - dumb GEM = shmem (system RAM). Scanout is still a CPU copy, exactly like
 *    the fbdev deferred-io path. The M3 JFB 2D command engine (VRAM->VRAM,
 *    proven) may replace this CPU copy in a later increment (engine ops are
 *    tag-aware, and post-fast-clear the tags are sane).
 *
 *  - fbdev-over-KMS via drm_fbdev_shmem (Linux text console on /dev/dri/card0).
 *
 * SAFETY: this is a SEPARATE module from the fbdev wildcat.ko. Both match the
 * same PCI ID, so only ONE may be bound at a time. No MODULE_DEVICE_TABLE, so
 * udev cannot autoload it.
 */

#include <linux/module.h>
#include <linux/pci.h>
#include <linux/delay.h>
#include <linux/hwmon.h>
#include <linux/i2c.h>
#include <linux/i2c-algo-bit.h>
#include <linux/iosys-map.h>
#include <linux/log2.h>
#include <linux/sizes.h>

#include <drm/drm_aperture.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_damage_helper.h>
#include <drm/drm_drv.h>
#include <drm/drm_edid.h>
#include <drm/drm_fbdev_shmem.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_atomic_helper.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_gem_shmem_helper.h>
#include <drm/drm_managed.h>
#include <drm/drm_mode_config.h>
#include <drm/drm_modes.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_simple_kms_helper.h>

#include "wildcat_regs.h"

/* heal=1 (default): after writing the converted rows to physical buffer 0,
 * broadcast them into buffer 1 with ONE JFB engine copy instead of a second
 * CPU memcpy_toio. This is EXPERIMENTAL — it tests the open hardware question
 * "does the 2D engine's screen->screen copy read from buffer 0?" (M3 never
 * resolved this because both buffers were always identical). If it works it
 * halves the slow uncached PIO for every update (including full-screen scroll)
 * and stays correct for all clients. heal=0 = the proven CPU mirror to both
 * buffers (M2/M4). See findings/phase6_kms/phase6_m6_kms_bringup.md. */
static int param_heal = 1;
module_param_named(heal, param_heal, int, 0444);
MODULE_PARM_DESC(heal, "8bpp fallback only: 1=engine identity-copy heals buf1 from buf0 (halves PIO), 0=CPU mirror to both buffers");

/* truecolor=1 (default): 32bpp XRGB8888 scanout from the IMAGE plane (engine
 * fast-clear + CMC 0x10000 + transparent overlay), hw-proven 2026-07-10.
 * truecolor=0: the M6 8bpp RGB332 overlay path (coarse colour, known-good). */
static int param_truecolor = 1;
module_param_named(truecolor, param_truecolor, int, 0444);
MODULE_PARM_DESC(truecolor, "1=32bpp IMAGE-plane scanout (default), 0=8bpp RGB332 overlay fallback");

/* One bit-banged I2C bus on a Cougar GPIO register (WC_I2C_SENSOR carries
 * the board's LM75 thermal sensor, WC_I2C_DDC the monitor's DDC/EDID; see
 * wildcat_regs.h for the RE trail). Bit layout per head nibble: drive
 * SDA=bit0 SCL=bit1 (1 = released), sense SDA=bit2 SCL=bit3. Wrapped in
 * i2c-algo-bit so the kernel does the protocol (incl. DDC clock
 * stretching), exactly like every other GPU DDC implementation. */
struct wc_i2c_bus {
	struct i2c_adapter adap;
	struct i2c_algo_bit_data algo;
	void __iomem *ctl;	/* BAR1 + WC_I2C_* register */
	int shift;		/* 0 = head0/sensor, 4 = head1 */
	u32 out;		/* currently driven SDA|SCL state */
};

static void wc_i2c_setsda(void *data, int state)
{
	struct wc_i2c_bus *bus = data;

	bus->out = (bus->out & ~1u) | !!state;
	writel(bus->out << bus->shift, bus->ctl);
}

static void wc_i2c_setscl(void *data, int state)
{
	struct wc_i2c_bus *bus = data;

	bus->out = (bus->out & ~2u) | (state ? 2 : 0);
	writel(bus->out << bus->shift, bus->ctl);
}

static int wc_i2c_getsda(void *data)
{
	struct wc_i2c_bus *bus = data;

	return (readl(bus->ctl) >> (bus->shift + 2)) & 1;
}

static int wc_i2c_getscl(void *data)
{
	struct wc_i2c_bus *bus = data;

	return (readl(bus->ctl) >> (bus->shift + 3)) & 1;
}

static void wc_i2c_unregister(void *adap)
{
	i2c_del_adapter(adap);
}

/* Register one bus. scl_sense=false skips SCL readback (the vendor lm75
 * code never senses SCL on the sensor bus, so don't gamble the adapter's
 * self-test on an unproven bit; DDC provably senses it — clock stretch). */
static int wc_i2c_register(struct device *parent, struct wc_i2c_bus *bus,
			   const char *name, void __iomem *ctl, int shift,
			   bool scl_sense)
{
	int ret;

	bus->ctl = ctl;
	bus->shift = shift;
	bus->out = 3;				/* both lines released */
	writel(bus->out << shift, bus->ctl);

	bus->algo.data = bus;
	bus->algo.setsda = wc_i2c_setsda;
	bus->algo.setscl = wc_i2c_setscl;
	bus->algo.getsda = wc_i2c_getsda;
	bus->algo.getscl = scl_sense ? wc_i2c_getscl : NULL;
	bus->algo.udelay = 5;			/* ~100kHz, DDC-spec safe */
	bus->algo.timeout = usecs_to_jiffies(2200);

	bus->adap.owner = THIS_MODULE;
	bus->adap.algo_data = &bus->algo;
	bus->adap.dev.parent = parent;
	snprintf(bus->adap.name, sizeof(bus->adap.name), "%s", name);

	ret = i2c_bit_add_bus(&bus->adap);
	if (ret)
		return ret;
	return devm_add_action_or_reset(parent, wc_i2c_unregister, &bus->adap);
}

/* ---- LM75 thermal sensor -> hwmon (temp via `sensors` / sysfs) ----------
 * LM75 register map (vendor jfb_getthermal reads the same): 0 = temperature
 * (s16, 9 significant bits, 0.5°C/LSB in the top bits), 2 = T_hyst,
 * 3 = T_os (overtemp setpoint). */
static int wc_lm75_read16(struct wc_i2c_bus *bus, u8 reg, s32 *mdeg)
{
	u8 out[2];
	struct i2c_msg msgs[2] = {
		{ .addr = WC_LM75_ADDR, .flags = 0, .len = 1, .buf = &reg },
		{ .addr = WC_LM75_ADDR, .flags = I2C_M_RD, .len = 2,
		  .buf = out },
	};
	int ret;

	ret = i2c_transfer(&bus->adap, msgs, 2);
	if (ret != 2)
		return ret < 0 ? ret : -EIO;
	*mdeg = ((s16)(out[0] << 8 | out[1]) >> 7) * 500;
	return 0;
}

static umode_t wc_hwmon_is_visible(const void *data,
				   enum hwmon_sensor_types type, u32 attr,
				   int channel)
{
	return 0444;
}

static int wc_hwmon_read(struct device *dev, enum hwmon_sensor_types type,
			 u32 attr, int channel, long *val)
{
	struct wc_i2c_bus *bus = dev_get_drvdata(dev);	/* the sensor bus */
	s32 mdeg;
	u8 reg;
	int ret;

	switch (attr) {
	case hwmon_temp_input:
		reg = 0;
		break;
	case hwmon_temp_max:
		reg = 3;	/* LM75 T_os */
		break;
	case hwmon_temp_max_hyst:
		reg = 2;	/* LM75 T_hyst */
		break;
	default:
		return -EOPNOTSUPP;
	}
	ret = wc_lm75_read16(bus, reg, &mdeg);
	if (ret)
		return ret;
	*val = mdeg;
	return 0;
}

static const struct hwmon_channel_info *const wc_hwmon_info[] = {
	HWMON_CHANNEL_INFO(temp, HWMON_T_INPUT | HWMON_T_MAX |
				 HWMON_T_MAX_HYST),
	NULL
};

static const struct hwmon_ops wc_hwmon_ops = {
	.is_visible = wc_hwmon_is_visible,
	.read = wc_hwmon_read,
};

static const struct hwmon_chip_info wc_hwmon_chip = {
	.ops = &wc_hwmon_ops,
	.info = wc_hwmon_info,
};

struct wildcat_device {
	struct drm_device drm;
	struct drm_simple_display_pipe pipe;
	struct drm_connector connector;

	void __iomem *regs;		/* BAR1 register block */
	void __iomem *fb;		/* BAR0 aperture */
	u32 img0;			/* byte offset of the 32bpp IMAGE0 buffer */
	u32 buf0, buf1;			/* byte offsets of the 8bpp overlay pair */
	u32 width, height;
	u32 stride_px;			/* hw scanout stride (== bytes/line at 8bpp) */
	bool truecolor;			/* 32bpp IMAGE-plane scanout (else RGB332) */
	bool heal;			/* 8bpp: engine broadcasts buf0->buf1 (else CPU mirror) */
	u8 *scratch;			/* 8bpp: RGB332 conversion target, one screen */
	__le32 *linebuf;		/* 32bpp: one LE-swabbed staging row */

	struct wc_i2c_bus i2c_sensor;	/* LM75 thermal (WC_I2C_SENSOR) */
	struct wc_i2c_bus i2c_ddc;	/* head-0 monitor DDC (WC_I2C_DDC) */
	bool have_sensor, have_ddc;

	/* mode-set state (config-header straps + pipe-0 routing words) */
	u32 fb_base32;			/* low 32 bits of BAR0 bus address */
	u32 num_cougars;		/* rasterizers driving head 0 (strap) */
	u32 clkgen_c2;			/* SelectedClkGenCFreqTimes2 (strap MHz*2) */
	bool vtg_bit18;			/* strap: VTG_CONTROL base 0x40002 not 2 */
	bool suppress_1c_vcc_bit1;	/* strap bit7 (1-cougar boards only) */
	u32 gsr_main, gsr_load, gsr_slave;
};

#define to_wildcat(dev) container_of(dev, struct wildcat_device, drm)

/* ============================ real mode-set =================================
 *
 * Ported 1:1 from the Solaris 9 XVR-1200 kernel driver (/solaris9/jfb):
 * jfb_video_init -> jfb_load_sync_regs -> jfb_video_layout ->
 * jfb_multiview_init, per findings/phase5_display/phase5_modeset_impl_spec.md.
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
 * Tables verbatim from /solaris9/jfb .rodata @0x1283ec (== phase5_pll.md). */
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
static void wc_write_gsr(struct wildcat_device *wc, u32 val)
{
	u32 old = readl(wc->regs + WC_CG_GSR);
	int i;

	writel(val, wc->regs + WC_CG_GSR);
	if ((old ^ val) & 0xff00)
		for (i = 0; i < 10; i++)
			writel(readl(wc->regs + WC_CG_DOG_TRACK),
			       wc->regs + WC_CG_DOG_TRACK);
}

/* Write the four CG_COLOR_MODE_CTRL descriptors inside a vblank window —
 * the proven wcreg `cmc` protocol (jfb_arm_vrt combo): arm VRT (CSR bit16)
 * + clear pending (bit24, w1c), poll pending for a bit over one frame, write
 * the four words, then ack + disarm. On poll timeout write immediately, like
 * the tool does (harmless: worst case is one visible tear frame). */
static void wc_write_cmc(struct wildcat_device *wc, const u32 cmc[4])
{
	void __iomem *regs = wc->regs;
	u32 csr = readl(regs + WC_STATUS);
	int i;

	writel((csr & WC_STATUS_KEEP) | WC_STATUS_VRT_EN | WC_STATUS_VRT_PEND,
	       regs + WC_STATUS);
	readl(regs + WC_STATUS);
	for (i = 40000; i; i--) {	/* ~40ms: > 2 frames at 60Hz */
		if (readl(regs + WC_STATUS) & WC_STATUS_VRT_PEND)
			break;
		udelay(1);
	}
	for (i = 0; i < 4; i++)
		writel(cmc[i], regs + WC_COLOR_MODE0 + 4 * i);
	csr = readl(regs + WC_STATUS);
	writel((csr & (WC_STATUS_KEEP & ~WC_STATUS_VRT_EN)) | WC_STATUS_VRT_PEND,
	       regs + WC_STATUS);
	readl(regs + WC_STATUS);
}

/* Console/OBP CMC restore set (cmtable — the only four values Solaris ever
 * programs; slot 1 = the 8bpp indexed overlay the console WID selects). */
static const u32 wc_cmc_console[4] = {
	WC_CMC_CONSOLE0, WC_CMC_CONSOLE1, WC_CMC_CONSOLE2, WC_CMC_CONSOLE3,
};

/* CPU access to BAR0 decodes ONLY where a buffer descriptor covers the
 * address (hw-probed 2026-07-10: moving the STENCIL descriptor away made its
 * old range read 0xffffffff and did NOT open its new range at +40MB; the
 * INVALID region never decodes CPU access at all). The proven CPU-decodable
 * span on this board is ~30MB; DDR beyond that is engine-only territory (the
 * board strap claims 128MB, the card carries 384MB total). The vendor jfb
 * driver at 1920x1080+ happily places DEPTH/STENCIL/INVALID past the CPU
 * window — nothing CPU-side ever touches them — so a mode is admissible iff
 * its CPU-touched regions (IMAGE0..OVERLAY1 = 10 bytes/px of stride*height)
 * fit the window. */
#define WC_VRAM_CPU	0x01e00000u	/* proven CPU-decodable span (30MB) */
#define WC_SCRATCH_SIZE	(2048u * 1200u)	/* 8bpp shadow: max stride * height */

static enum drm_mode_status wc_mode_check(struct wildcat_device *wc,
					  const struct drm_display_mode *mode)
{
	u32 bytes = (1u << order_base_2(mode->hdisplay)) * mode->vdisplay;
	u32 khz, word;

	if (mode->flags & DRM_MODE_FLAG_INTERLACE)
		return MODE_NO_INTERLACE;
	if (mode->flags & DRM_MODE_FLAG_DBLSCAN)
		return MODE_NO_DBLESCAN;
	if (10ull * bytes > WC_VRAM_CPU)	/* IMG0+IMG1+OVL0+OVL1 */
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
static int wc_modeset(struct wildcat_device *wc,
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
	u32 vcc, vtg, vtg_full, vtg_final, resolver, ramdac, align, shift;
	u32 t, pos, delta, thresh, ratio, fa, fb1, fb2, fc1, fc2;
	u32 pll, achieved, logw, stride, bytes, imgspan;
	u32 img0, img1, ovl0, ovl1, depth, stencil, invalid;
	bool boost = false;
	u32 clksrc, v;
	int ret, i;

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

	/* CG_RAMDAC_CONTROL base */
	clksrc = readl(regs + WC_PY_CLKSRC);
	ramdac = (clksrc & 8) ? 0x300000 : 0;	/* bit3 = pipe-0 flavour */
	ramdac |= n == 1 ? 0x70000 : n == 2 ? 0x30000 : 0x10000;
	ramdac |= 0x8000000;	/* internal RAMDAC PLL (WC4 never suppresses) */

	/* CG_VTG_CONTROL (no sync-on-green/composite/interlace support) */
	vtg = wc->vtg_bit18 ? 0x40002 : 2;
	if (mode->flags & DRM_MODE_FLAG_PHSYNC)
		vtg |= 0x1000000;
	if (mode->flags & DRM_MODE_FLAG_PVSYNC)
		vtg |= 0x2000000;
	shift = n == 1 ? 5 : n * 4 + 0xd;
	vtg_full = vtg | shift << 8;

	/* CG_RESOLVER_CONTROL: t = ceil(ceil(w/n)/32) 32px tile columns per
	 * cougar, top nibble = last-column leftover in 4n-px units */
	t = ((w + n - 1) / n + 31) >> 5;
	resolver = ((w - (t - 1) * n * 32 + n * 4 - 1) / (n * 4)) << 28 |
		   (h - 1) << 16 | t << 8;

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
	writel(readl(regs + WC_CG_CURSOR_CTRL) & ~0x80000,
	       regs + WC_CG_CURSOR_CTRL);	/* clear doublewide bit */
	writel(hse << 16 | hss, regs + WC_CG_HSYNC);
	writel(htot << 16 | (w >> 1), regs + WC_CG_HBLANK);
	writel((DIV_ROUND_UP(w, n * 4) * n) << 17 | htot,
	       regs + WC_CG_HSHIFT_EN);
	for (i = 0; i < 5; i++) {	/* P0..P3 zero + P4 (no dup chain) */
		writel(0, regs + WC_CG_VSYNC_P(i));
		writel(0, regs + WC_CG_VBLANK_P(i));
	}
	writel(vse << 16 | vss, regs + WC_CG_VSYNC_P(5));
	writel(vtot << 16 | va, regs + WC_CG_VBLANK_P(5));
	writel(1, regs + WC_CG_TIMING_LATCH);
	writel(align, regs + WC_CG_MVIEW_ALIGN);
	writel(0, regs + WC_CG_CLIP_LOW);
	writel((h - 1) << 16 | (w - 1), regs + WC_CG_CLIP_HIGH);

	/* per-cougar RAMDAC reload, each under its own routing */
	for (i = 0; i < n; i++) {
		wc_write_gsr(wc, (0x101u << i) | 0x10f0000);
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
	wc_write_gsr(wc, 0x10f01ff);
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
	wc_write_gsr(wc, 0x10f01ff);
	writel(0x20, regs + WC_PY_MVIEW_MODE);
	writel(0, regs + WC_CG_MVIEW_ALIGN);

	/* adopt the new scanout geometry */
	wc->width = w;
	wc->height = h;
	wc->stride_px = stride;
	wc->img0 = img0 - wc->fb_base32;	/* == 0: IMAGE0 sits at BAR0+0 */
	wc->buf0 = ovl0 - img0;
	wc->buf1 = ovl1 - img0;
	if (wc->scratch)
		memset(wc->scratch, 0, WC_SCRATCH_SIZE);

	drm_dbg(&wc->drm,
		"modeset %ux%u: clk %u->%u kHz pll %08x vtg %08x resolver %08x fifo %x/%x bufs +%x/+%x stride %u\n",
		w, h, mode->clock, achieved, pll, vtg_final, resolver,
		fb1, fc1, wc->buf0, wc->buf1, stride);
	return 0;
}

/* The fixed RGB 3-3-2 CLUT ramp (wc_load_332_clut) lives in wildcat_regs.h. */

/* Convert an XRGB8888 clip to RGB332, reading the source as a CPU-NATIVE u32.
 *
 * We deliberately do NOT use drm_fb_xrgb8888_to_rgb332(): it does le32_to_cpu()
 * on every source word, i.e. it assumes the framebuffer holds XRGB8888 in
 * little-endian byte order. But the fbdev-emulation console (our only consumer)
 * fills its 16-colour palette with NATIVE u32 words — setcmap_pseudo_palette()
 * packs (r<<16)|(g<<8)|b with no endian conversion — and fbcon stores those
 * native words into the shadow. On this big-endian sparc64 the two disagree, so
 * the LE helper byte-swaps every pixel: e.g. console cyan 0x0000AAAA becomes
 * RGB332 index 0xA0 (pure red). Reading the word natively here matches exactly
 * what fbcon wrote, so the colours come out right (green→green, cyan→cyan,
 * white→yellowish from the 2-bit blue). On a little-endian host this native read
 * is identical to the le32 path, so the driver stays portable.
 *
 * RGB332 layout matches the kernel helper and wc_load_332_clut(): 7:5=R 4:2=G
 * 1:0=B. The persistent full-frame scratch is the RGB332 shadow. */
static void wc_convert_rect(struct wildcat_device *wc, const void *src,
			    unsigned int src_pitch, const struct drm_rect *rect)
{
	unsigned int w = drm_rect_width(rect), h = drm_rect_height(rect), x, y;

	for (y = 0; y < h; y++) {
		const u32 *s = (const u32 *)((const u8 *)src +
			(size_t)(rect->y1 + y) * src_pitch + (size_t)rect->x1 * 4);
		u8 *d = wc->scratch +
			(size_t)(rect->y1 + y) * wc->stride_px + rect->x1;

		for (x = 0; x < w; x++) {
			u32 pix = s[x];		/* CPU-native, as fbcon stored it */
			u8 v = ((pix >> 16) & 0xe0) |	/* R 23:21 -> 7:5 */
			       ((pix >> 11) & 0x1c) |	/* G 15:13 -> 4:2 */
			       ((pix >>  6) & 0x03);	/* B  7:6  -> 1:0 */

			/* RGB332 index 0xff is the 8bpp overlay's TRANSPARENCY KEY:
			 * the RAMDAC shows the (unused, garbage) image plane beneath
			 * instead of a colour, so 0xff pixels render as static noise.
			 * Proven on hardware: only 0xff, not 0xfe. Bold-white text
			 * (e.g. htop's meter [ ] brackets) is the only thing that
			 * lands on it, so nudge 0xff -> 0xfe to keep it opaque
			 * (imperceptible: blue level 3->2, and whites already skew
			 * yellow from the 2-bit blue). */
			d[x] = (v == 0xff) ? WC_RGB332_OPAQUE_MAX : v;
		}
	}
}

/* Truecolor: copy the damaged clip of the XRGB8888 source into IMAGE0 —
 * SINGLE buffer (post-fast-clear IMAGE1 is not scanned, hw-proven), linear,
 * stride_px * 4 bytes/line. Each source word is read CPU-NATIVE (fbcon fills
 * its palette host-native — the proven M6 endian model, see wc_convert_rect)
 * and stored LITTLE-ENDIAN, because the aperture is LE (the truecolor gradient
 * proved px = R<<16|G<<8|B stored LE). One row is swabbed into a small staging
 * buffer so the aperture write is a single memcpy_toio per row, not 1 PIO
 * store per pixel. Clip-granular: only the damaged pixels are touched. */
static void wc_flush_rect32(struct wildcat_device *wc,
			    struct drm_plane_state *state,
			    const struct drm_rect *rect)
{
	struct drm_shadow_plane_state *shadow = to_drm_shadow_plane_state(state);
	struct drm_framebuffer *fb = state->fb;
	unsigned int w = drm_rect_width(rect), h = drm_rect_height(rect), x, y;
	unsigned int dst_pitch = wc->stride_px * 4;

	for (y = 0; y < h; y++) {
		const u32 *s = (const u32 *)((const u8 *)shadow->data[0].vaddr +
			(size_t)(rect->y1 + y) * fb->pitches[0] +
			(size_t)rect->x1 * 4);
		size_t off = wc->img0 + (size_t)(rect->y1 + y) * dst_pitch +
			     (size_t)rect->x1 * 4;

		for (x = 0; x < w; x++)
			wc->linebuf[x] = cpu_to_le32(s[x]);
		memcpy_toio(wc->fb + off, wc->linebuf, (size_t)w * 4);
	}
}

/* 8bpp fallback: convert the damaged region of the XRGB8888 source to RGB332
 * (wc_convert_rect) into the matching position of the persistent full-frame
 * scratch buffer, then get the affected rows into BOTH physical overlay
 * buffers. wc_convert_rect writes each clip pixel at its true (x,y) in
 * scratch. Row-granular (whole stride rows) keeps the copy simple; the win
 * over full-frame is only touching the dirty rows — a console line (~16
 * rows), not all 1024.
 *
 * The RAMDAC picks buffer 0/1 per tile, so both must hold identical pixels or
 * the screen checkerboards (buffer-alias FB8_ADDR1:=FB8_ADDR0 was tested and
 * FAILED — see findings). Two ways to satisfy that:
 *  - heal=1: write the rows to buffer 0 (one PIO pass), then broadcast into
 *    buffer 1 with a single JFB engine screen->screen copy of the same rows.
 *    The engine writes BOTH WID buffers from one source read (hw-proven M6).
 *  - heal=0: the proven CPU mirror — memcpy_toio the rows to both buffers.
 */
static void wildcat_flush_rect(struct wildcat_device *wc,
			       struct drm_plane_state *state,
			       const struct drm_rect *rect)
{
	struct drm_shadow_plane_state *shadow = to_drm_shadow_plane_state(state);
	struct drm_framebuffer *fb = state->fb;
	unsigned int pitch = wc->stride_px;	/* RGB332 = 1 byte/pixel */
	size_t row_off = (size_t)rect->y1 * pitch;
	size_t row_len = (size_t)drm_rect_height(rect) * pitch;

	if (!fb)
		return;

	if (wc->truecolor) {
		wc_flush_rect32(wc, state, rect);
		return;
	}

	/* XRGB8888 -> RGB332, host-endian (see wc_convert_rect: the LE-only
	 * kernel helper byte-swaps colours on this big-endian sparc64). */
	wc_convert_rect(wc, shadow->data[0].vaddr, fb->pitches[0], rect);

	/* buffer 0 always gets a full-width row copy (scratch is a correct
	 * persistent full-frame RGB332 shadow, so whole rows are valid). */
	memcpy_toio(wc->fb + wc->buf0 + row_off, wc->scratch + row_off, row_len);

	if (wc->heal) {
		/* fence buffer-0's posted PCI writes (read back one dword from the
		 * region we just wrote) so the engine reads the new VRAM, not stale
		 * bytes still in flight, then broadcast buf0 -> buf1. */
		readl(wc->fb + wc->buf0 + row_off);
		wc_rop_wait(wc->regs);
		wc_rop_jfb(wc->regs, 0, rect->y1, 0, rect->y1,
			   wc->width, drm_rect_height(rect),
			   WC_ROP_COPY, 0xff);
		wc_rop_wait(wc->regs);
	} else {
		memcpy_toio(wc->fb + wc->buf1 + row_off,
			    wc->scratch + row_off, row_len);
	}
}

static enum drm_mode_status
wildcat_pipe_mode_valid(struct drm_simple_display_pipe *pipe,
			const struct drm_display_mode *mode)
{
	return wc_mode_check(to_wildcat(pipe->crtc.dev), mode);
}

static void wildcat_pipe_enable(struct drm_simple_display_pipe *pipe,
				struct drm_crtc_state *crtc_state,
				struct drm_plane_state *plane_state)
{
	struct wildcat_device *wc = to_wildcat(pipe->crtc.dev);
	struct drm_rect full;

	wc_rop_wait(wc->regs);	/* drain the 2D engine before the modeset */
	if (wc_modeset(wc, &crtc_state->adjusted_mode)) {
		drm_err(&wc->drm, "modeset %ux%u failed\n",
			crtc_state->adjusted_mode.hdisplay,
			crtc_state->adjusted_mode.vdisplay);
		return;
	}
	if (wc->truecolor) {
		static const u32 cmc_image[4] = {
			WC_CMC_IMAGE32, WC_CMC_IMAGE32,
			WC_CMC_IMAGE32, WC_CMC_IMAGE32,
		};
		size_t obytes = (size_t)wc->stride_px * wc->height;

		/* The jfb modeset tail leaves GSR = 0x010f01ff. Restore the
		 * main routing (== the fresh-boot value 0x010f0103 on this
		 * board) before touching the FIFO: the fast-clear was proven
		 * under it, and a FIFO write under a bad routing is a fatal
		 * machine check (phase5_truecolor_re.md §PANIC). Scanout
		 * composition is identical under 0x0103 and 0x01ff (MISR-
		 * proven), so it stays at gsr_main from here on. */
		wc_write_gsr(wc, wc->gsr_main);

		/* Engine FAST-CLEAR: reinitialise the hidden per-pixel
		 * sample/WID/buffer tags — REQUIRED after every modeset,
		 * else the IMAGE plane scans out as tile garbage. */
		wc_rop_wait(wc->regs);
		wc_fast_clear(wc->regs, wc->width, wc->height,
			      wc->num_cougars);
		if (!wc_rop_wait(wc->regs))
			drm_warn(&wc->drm, "fast-clear did not retire\n");

		/* All four CMC slots -> 32bpp IMAGE descriptor (per-pixel
		 * WID becomes irrelevant), then both overlay buffers -> the
		 * 0xFF transparency key so the IMAGE plane shows through. */
		wc_write_cmc(wc, cmc_image);
		memset_io(wc->fb + wc->buf0, WC_OVERLAY_TRANSPARENT, obytes);
		memset_io(wc->fb + wc->buf1, WC_OVERLAY_TRANSPARENT, obytes);
	} else {
		wc_load_332_clut(wc->regs);
	}
	drm_rect_init(&full, 0, 0, wc->width, wc->height);
	wildcat_flush_rect(wc, plane_state, &full);
}

static void wildcat_pipe_disable(struct drm_simple_display_pipe *pipe)
{
	struct wildcat_device *wc = to_wildcat(pipe->crtc.dev);

	/* DPMS off (0, per the e3d/WC_DPMS_STATE decode); re-enable runs the
	 * full modeset, so blanking here is safe now that modeset is real. */
	writel(0, wc->regs + WC_DPMS_STATE);

	/* Put the console/OBP descriptor set back so whatever scans out next
	 * (8bpp fbdev module, OBP) sees the overlay again. The overlay bytes
	 * themselves are gone (we filled them with the transparency key) — the
	 * OBP console text only comes back on a PROM reset — but the COLOUR
	 * MODEL is restored. Re-enable re-runs the full truecolor sequence. */
	if (wc->truecolor)
		wc_write_cmc(wc, wc_cmc_console);
}

static void wildcat_pipe_update(struct drm_simple_display_pipe *pipe,
				struct drm_plane_state *old_state)
{
	struct wildcat_device *wc = to_wildcat(pipe->crtc.dev);
	struct drm_plane_state *state = pipe->plane.state;
	struct drm_rect rect;

	if (!pipe->crtc.state->active)
		return;
	if (drm_atomic_helper_damage_merged(old_state, state, &rect))
		wildcat_flush_rect(wc, state, &rect);
}

static const struct drm_simple_display_pipe_funcs wildcat_pipe_funcs = {
	.mode_valid = wildcat_pipe_mode_valid,
	.enable  = wildcat_pipe_enable,
	.disable = wildcat_pipe_disable,
	.update  = wildcat_pipe_update,
	DRM_GEM_SIMPLE_DISPLAY_PIPE_SHADOW_PLANE_FUNCS,
};

static const u32 wildcat_formats[] = {
	DRM_FORMAT_XRGB8888,
};

/* ---- connector: DMT modes up to 1280x1024 (no EDID support yet) ---------- */

static int wildcat_conn_get_modes(struct drm_connector *connector)
{
	struct wildcat_device *wc = to_wildcat(connector->dev);
	int count;

	/* Real EDID over the head-0 DDC bus (the vendor read_edid path,
	 * done by drm core over our i2c adapter). Also publishes the blob
	 * at /sys/class/drm/card0-DVI-I-1/edid. */
	if (wc->have_ddc) {
		const struct drm_edid *edid =
			drm_edid_read_ddc(connector, &wc->i2c_ddc.adap);

		drm_edid_connector_update(connector, edid);
		if (edid) {
			count = drm_edid_connector_add_modes(connector);
			drm_edid_free(edid);
			if (count)
				return count;
		}
	}

	/* No EDID (bus dead / ancient monitor): the pre-EDID behaviour.
	 * 1920x1080@60 (148.5MHz, exact PLL hit M44/N4/P1*P2=5) is the
	 * vendor default on this monitor (Solaris 10 prconf, sol10.txt)
	 * and fits the CPU window with room to spare (10B/px = 22.1MB). */
	count = drm_add_modes_noedid(connector, 1920, 1200);
	drm_set_preferred_mode(connector, 1920, 1080);
	return count;
}

static enum drm_mode_status
wildcat_conn_mode_valid(struct drm_connector *connector,
			struct drm_display_mode *mode)
{
	return wc_mode_check(to_wildcat(connector->dev), mode);
}

static const struct drm_connector_helper_funcs wildcat_conn_helper_funcs = {
	.get_modes  = wildcat_conn_get_modes,
	.mode_valid = wildcat_conn_mode_valid,
};

static const struct drm_connector_funcs wildcat_conn_funcs = {
	.fill_modes		= drm_helper_probe_single_connector_modes,
	.destroy		= drm_connector_cleanup,
	.reset			= drm_atomic_helper_connector_reset,
	.atomic_duplicate_state	= drm_atomic_helper_connector_duplicate_state,
	.atomic_destroy_state	= drm_atomic_helper_connector_destroy_state,
};

static const struct drm_mode_config_funcs wildcat_mode_config_funcs = {
	.fb_create	= drm_gem_fb_create_with_dirty,
	.atomic_check	= drm_atomic_helper_check,
	.atomic_commit	= drm_atomic_helper_commit,
};

/* ---- driver / fops ------------------------------------------------------- */

DEFINE_DRM_GEM_FOPS(wildcat_fops);

static const struct drm_driver wildcat_drm_driver = {
	.driver_features	= DRIVER_MODESET | DRIVER_GEM | DRIVER_ATOMIC,
	.name			= "wildcat",
	.desc			= "3DLabs Wildcat 4 / Sun XVR-1200 (KMS)",
	.major			= 0,
	.minor			= 5,
	.fops			= &wildcat_fops,
	DRM_GEM_SHMEM_DRIVER_OPS,
};

/* ---- probe --------------------------------------------------------------- */

static int wildcat_pci_probe(struct pci_dev *pdev,
			     const struct pci_device_id *id)
{
	struct wildcat_device *wc;
	struct drm_device *dev;
	u32 mask;
	u8 strap;
	int ret;

	if (PCI_FUNC(pdev->devfn) != 0)
		return -ENODEV;		/* head 0 only for now */

	ret = pcim_enable_device(pdev);
	if (ret)
		return ret;

	/* Evict anything currently owning the FB aperture (e.g. the in-tree
	 * sunxvr500fb "e3d", or an OF simple-framebuffer). */
	ret = drm_aperture_remove_conflicting_pci_framebuffers(pdev,
							&wildcat_drm_driver);
	if (ret)
		return ret;

	wc = devm_drm_dev_alloc(&pdev->dev, &wildcat_drm_driver,
				struct wildcat_device, drm);
	if (IS_ERR(wc))
		return PTR_ERR(wc);
	dev = &wc->drm;
	pci_set_drvdata(pdev, dev);

	wc->regs = pcim_iomap(pdev, 1, 0);	/* register BAR */
	wc->fb   = pcim_iomap(pdev, 0, 0);	/* FB aperture */
	if (!wc->regs || !wc->fb)
		return -ENOMEM;

	/* Board parameters from the config-header straps, exactly as the
	 * vendor driver's DetermineConfiguration3 reads them.  Single-pipe
	 * layout: ALL cougars drive head 0 (matches OBP's GSR 0x010f0103). */
	wc->num_cougars = readb(wc->regs + WC_STRAP_NCOUGARS) & 0xf;
	wc->clkgen_c2 = (u32)readb(wc->regs + WC_STRAP_CLKGENC0) * 2;
	strap = readb(wc->regs + WC_STRAP_FLAGS);
	wc->vtg_bit18 = strap & 0x04;
	wc->suppress_1c_vcc_bit1 = strap & 0x80;
	if ((wc->num_cougars != 1 && wc->num_cougars != 2) || !wc->clkgen_c2) {
		dev_err(&pdev->dev,
			"implausible config straps: %u cougars, clkgen*2 %u\n",
			wc->num_cougars, wc->clkgen_c2);
		return -ENODEV;
	}
	/* pipe-0 routing words (DetermineConfiguration3; slave != 0 means the
	 * SECOND COUGAR of this head, not a second display head) */
	mask = (1u << wc->num_cougars) - 1;
	wc->gsr_main  = (1u << 8) | 0x10f0000 | mask;
	wc->gsr_load  = 0x101 | 0x10f0000;
	wc->gsr_slave = wc->num_cougars >= 2 ?
			((mask & ~1u) | 0x200) | 0x10f0000 : 0;
	wc->fb_base32 = (u32)(pci_resource_start(pdev, 0) & 0xfffffff0);
	wc->truecolor = param_truecolor;
	wc->heal      = param_heal;

	if (wc->truecolor) {
		/* one LE staging row; max stride = next_pow2(max_width 1280) */
		wc->linebuf = devm_kmalloc(&pdev->dev, 2048 * sizeof(u32),
					   GFP_KERNEL);
		if (!wc->linebuf)
			return -ENOMEM;
	} else {
		wc->scratch = devm_kzalloc(&pdev->dev, WC_SCRATCH_SIZE,
					   GFP_KERNEL);
		if (!wc->scratch)
			return -ENOMEM;
	}

	/* I2C: thermal sensor + monitor DDC. Both are conveniences — a dead
	 * bus must not kill the display driver, so failures only warn. */
	ret = wc_i2c_register(&pdev->dev, &wc->i2c_sensor, "wildcat sensor",
			      wc->regs + WC_I2C_SENSOR, 0, false);
	if (ret)
		dev_warn(&pdev->dev, "sensor i2c bus failed (%d), no hwmon\n",
			 ret);
	wc->have_sensor = !ret;
	ret = wc_i2c_register(&pdev->dev, &wc->i2c_ddc, "wildcat ddc",
			      wc->regs + WC_I2C_DDC, 0, true);
	if (ret)
		dev_warn(&pdev->dev, "ddc i2c bus failed (%d), no EDID\n",
			 ret);
	wc->have_ddc = !ret;

	if (wc->have_sensor) {
		struct device *hdev;
		s32 mdeg;

		/* probe the LM75 once: no/other board variant -> no hwmon */
		if (wc_lm75_read16(&wc->i2c_sensor, 0, &mdeg) == 0) {
			hdev = devm_hwmon_device_register_with_info(&pdev->dev,
					"wildcat", &wc->i2c_sensor,
					&wc_hwmon_chip, NULL);
			if (IS_ERR(hdev))
				dev_warn(&pdev->dev, "hwmon failed (%ld)\n",
					 PTR_ERR(hdev));
			else
				dev_info(&pdev->dev, "LM75 at %d.%03u degC\n",
					 mdeg / 1000, mdeg % 1000);
		} else {
			dev_info(&pdev->dev, "no LM75 answer, no hwmon\n");
		}
	}

	ret = drmm_mode_config_init(dev);
	if (ret)
		return ret;
	dev->mode_config.min_width  = 320;
	dev->mode_config.max_width  = 1920;
	dev->mode_config.min_height = 200;
	dev->mode_config.max_height = 1200;
	dev->mode_config.preferred_depth = 24;	/* XRGB8888 fbdev */
	dev->mode_config.funcs = &wildcat_mode_config_funcs;

	drm_connector_helper_add(&wc->connector, &wildcat_conn_helper_funcs);
	ret = drm_connector_init(dev, &wc->connector, &wildcat_conn_funcs,
				 DRM_MODE_CONNECTOR_DVII);
	if (ret)
		return ret;

	ret = drm_simple_display_pipe_init(dev, &wc->pipe, &wildcat_pipe_funcs,
					   wildcat_formats,
					   ARRAY_SIZE(wildcat_formats), NULL,
					   &wc->connector);
	if (ret)
		return ret;

	/* expose FB_DAMAGE_CLIPS so fbdev/clients send fine-grained damage
	 * (else every update reports full-frame and we repaint the whole screen) */
	drm_plane_enable_fb_damage_clips(&wc->pipe.plane);

	drm_mode_config_reset(dev);

	ret = drm_dev_register(dev, 0);
	if (ret)
		return ret;

	drm_fbdev_shmem_setup(dev, 0);	/* preferred_depth (24) picks XRGB8888 */

	dev_info(&pdev->dev,
		 "wildcat KMS v0.5 (%s): %u cougar(s), clkgen*2 %u, vtg18 %d, GSR %08x/%08x/%08x%s\n",
		 wc->truecolor ? "truecolor XRGB8888, IMAGE0"
			       : "8bpp RGB332 overlay fallback",
		 wc->num_cougars, wc->clkgen_c2, wc->vtg_bit18,
		 wc->gsr_main, wc->gsr_load, wc->gsr_slave,
		 wc->truecolor ? "" : wc->heal ? ", buf1 via engine copy (heal)"
					       : ", buf1 via CPU mirror");
	return 0;
}

static void wildcat_pci_remove(struct pci_dev *pdev)
{
	struct drm_device *dev = pci_get_drvdata(pdev);

	drm_dev_unplug(dev);
	drm_atomic_helper_shutdown(dev);
}

static const struct pci_device_id wildcat_ids[] = {
	{ PCI_DEVICE(0x3d3d, 0x07a2) },	/* Wildcat-5110 silicon (XVR-1200/-600) */
	{ }
};
/* No MODULE_DEVICE_TABLE on purpose: no modalias -> udev cannot autoload. */

static struct pci_driver wildcat_kms_pci_driver = {
	.name     = "wildcat_kms",
	.id_table = wildcat_ids,
	.probe    = wildcat_pci_probe,
	.remove   = wildcat_pci_remove,
};

module_pci_driver(wildcat_kms_pci_driver);

MODULE_AUTHOR("BogDan Vatra");
MODULE_DESCRIPTION("3DLabs Wildcat 4 / Sun XVR-1200 DRM/KMS driver");
MODULE_LICENSE("GPL");
