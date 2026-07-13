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
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/firmware.h>
#include <linux/hwmon.h>
#include <linux/interrupt.h>
#include <linux/ktime.h>
#include <linux/vmalloc.h>
#include <linux/wait.h>
#include <linux/i2c.h>
#include <linux/i2c-algo-bit.h>
#include <linux/iosys-map.h>
#include <linux/log2.h>
#include <linux/sizes.h>

#include <drm/drm_aperture.h>
#include <drm/drm_atomic.h>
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
#include <drm/drm_plane.h>
#include <drm/drm_plane_helper.h>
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

/* M10: DMA engine + interrupts (findings/phase6_kernel/phase6_dma_ring_irq_spec.md).
 * dma=1 requests the (shared) PCI IRQ, arms ONLY the DMA-completion interrupt
 * pair, and allocates the CB/bounce DMA memory. Everything soft-fails: any
 * setup error just leaves the driver in the proven PIO-only mode. */
static int param_dma = 1;
module_param_named(dma, param_dma, int, 0444);
MODULE_PARM_DESC(dma, "1=set up DMA engine + IRQ (default), 0=PIO only");

static int param_dmatest;
module_param_named(dmatest, param_dmatest, int, 0444);
MODULE_PARM_DESC(dmatest, "probe-time DMA self-test: 0=none (default), 1=no-op fence (invisible), 2=2D fill via FIFO DMA (8bpp; brief rect), 3=host->IMAGE0 image-write via DMA (truecolor; scanout primitive)");

/* dma_scanout=1 (default): truecolor flush uploads each damage rect to IMAGE0
 * via a DMA'd image-write (the chained ring) instead of the CPU memcpy_toio
 * path — ~16x faster. The CPU still R/B-swaps pixels into a cacheable bounce,
 * and the engine does the VRAM write. Now the default: with the cursor plane's
 * flush-guard (cursor moves no longer spuriously repaint the screen) the ring
 * is fast AND clean in Xorg (user-confirmed). dma_scanout=0 = CPU path
 * (fallback / A-B); =2 adds verbose per-flush logging. */
static int param_dma_scanout = 1;
module_param_named(dma_scanout, param_dma_scanout, int, 0644);
MODULE_PARM_DESC(dma_scanout, "truecolor flush: 1=DMA ring image-write (default), 0=CPU memcpy_toio, 2=+verbose per-flush log");

/* dma_drain=1 (default): wc_rop_wait (engine idle) before the strip loop and
 * after each strip's DMA. Toggle to 0 to bisect whether these drains cause the
 * flush regression. */
static int param_dma_drain = 1;
module_param_named(dma_drain, param_dma_drain, int, 0644);
MODULE_PARM_DESC(dma_drain, "1=wc_rop_wait engine-drain around DMA scanout strips (default), 0=off (bisect)");

/* dma_irq=1 (default): wait for the completion interrupt (hardware ground truth)
 * with a busy-poll fallback. 0 = register busy-poll only (can false-positive on
 * completion and drop data on fast follow-up transfers). */
static int param_dma_irq = 1;
module_param_named(dma_irq, param_dma_irq, int, 0644);
MODULE_PARM_DESC(dma_irq, "1=IRQ-signalled DMA completion + poll fallback (default), 0=poll only");

/* dma_ring=1 (default): DMA scanout uses the chained multi-CB ring — the
 * producer appends control blocks to a hardware chain the engine walks
 * continuously, and the ISR reaps completions (WCQueueDmaDescriptor /
 * WCRemoveCompletedDescriptors model). This replaces the per-strip
 * GO-wait-GO that intermittently STALLED the engine on rapid multi-strip
 * flushes (full-frame console, big Xorg redraws). 0 = the old synchronous
 * per-strip path (kept for A/B / bisection). */
static int param_dma_ring = 1;
module_param_named(dma_ring, param_dma_ring, int, 0644);
MODULE_PARM_DESC(dma_ring, "DMA scanout: 1=chained CB ring, ISR-reaped (default), 0=synchronous per-strip");

/* dmabench=N: at probe, time N full-frame flushes each way (CPU memcpy_toio vs
 * DMA'd image-write) from a synthetic source and print µs — a one-boot A/B of
 * the scanout paths. Leaves a pattern on screen (repainted on next redraw). */
static int param_dmabench;
module_param_named(dmabench, param_dmabench, int, 0444);
MODULE_PARM_DESC(dmabench, "N>0: probe-time A/B benchmark of N full-frame CPU vs DMA flushes (truecolor)");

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

/* M11 scanout ring geometry. WC_RING_SLOTS must be a power of two (masked
 * indexing) and WC_RING_SLOTS * WC_CB_BYTES must fit one page (the CBs share a
 * single coherent page). WC_RING_SLOT_BYTES caps one image-write command's
 * payload; kept comfortably under the vendor's dwCmdBufferThreshold (~384 KB)
 * so a slot is never split. 16 * 256 KB = 4 MB of coherent DMA memory. */
#define WC_RING_SLOTS		16
#define WC_RING_MASK		(WC_RING_SLOTS - 1)
#define WC_RING_SLOT_BYTES	(256 * 1024)

struct wildcat_device {
	struct drm_device drm;
	struct drm_simple_display_pipe pipe;
	struct drm_connector connector;
	struct drm_plane cursor;	/* M12: hardware cursor sprite (32x32 4bpp) */
	u32 cursor_shape[WC_CURSOR_SHAPE_DWORDS];	/* ARGB->nibble build buffer */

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

	/* M10: DMA engine + IRQ. wc->cb/dmabuf back the single-CB SYNCHRONOUS
	 * path (wc_dma_submit_sync): probe self-tests, ucode upload, wait-all
	 * fence. The M11 ring below backs asynchronous scanout. */
	bool dma_ok;
	bool dma_stopping;		/* detach: reject new submissions */
	bool irq_requested;		/* devm IRQ exists; synchronize on detach */
	spinlock_t irq_lock;		/* ISR vs. submit/reap register access */
	struct mutex dma_mutex;		/* single producer for both paths */
	struct completion dma_done;
	bool dma_irq_seen;		/* set by ISR on DMA-done; polled by submit */
	__le32 *cb;			/* one control block (coherent) */
	dma_addr_t cb_bus;
	void *dmabuf;			/* payload bounce buffer (coherent) */
	dma_addr_t dmabuf_bus;
	u32 intrs, dma_intrs;		/* debug counters */
	u32 poll_fallbacks;		/* submits where the IRQ did not complete in time */
	u32 last_irq_status;		/* last InterruptStatus seen in the ISR */

	/* M11: chained DMA ring for asynchronous scanout. The producer (flush,
	 * process context) appends CBs to a hardware chain the engine walks
	 * continuously; the ISR (and the producer opportunistically) reaps
	 * completed slots. Port of WCQueueDmaDescriptor @0x3bafd /
	 * WCRemoveCompletedDescriptors @0x3b63e with single-CB descriptors.
	 * in-flight = (u32)(ring_head - ring_tail); slot = idx & WC_RING_MASK.
	 * ring_head advances in the producer (under dma_mutex + irq_lock);
	 * ring_tail advances in the reaper (under irq_lock). */
	bool ring_ok;
	__le32 *cbring;			/* WC_RING_SLOTS control blocks (coherent) */
	dma_addr_t cbring_bus;
	void *slot_buf[WC_RING_SLOTS];	/* per-slot payload bounce (coherent) */
	dma_addr_t slot_bus[WC_RING_SLOTS];
	u32 ring_head, ring_tail;	/* free-running submit / reap counters */
	wait_queue_head_t ring_wq;	/* producer waits here for a free slot */
	u32 ring_submitted, ring_reaped;/* debug counters */
	u32 ring_restarts;		/* engine-drained-before-link race restarts */
	u32 ring_full_waits, ring_timeouts;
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
 * its palette host-native — the proven M6 endian model, see wc_convert_rect).
 *
 * Channel order: the scanout pixel is RED-LOW — memory bytes [R,G,B,X].
 * Ground truth: Solaris X TrueColor masks R=0x0000ff G=0x00ff00 B=0xff0000
 * (sol10 prconf, findings phase6_m8 §4), and the working 8bpp CLUT packs
 * red low too (b<<20|g<<10|r). Our source is XRGB8888 (X<<24|R<<16|G<<8|B),
 * so swap R<->B while swabbing the row to LE (the naive cpu_to_le32 copy
 * shipped in v0.3..v0.5 put B in byte 0: red/blue swapped on screen —
 * invisible on text/gray content, caught by htop on the console).
 * One row is staged so the aperture write is a single memcpy_toio per row,
 * not 1 PIO store per pixel. Clip-granular: only damaged pixels touched. */
static inline u32 wc_xrgb_to_rlow(u32 v)
{
	return (v & 0xff00ff00) | ((v >> 16) & 0xff) | ((v & 0xff) << 16);
}

/* DMA scanout path (defined after the DMA helpers); selected by dma_scanout=1 */
static void wc_flush_rect32_dma(struct wildcat_device *wc,
				struct drm_plane_state *state,
				const struct drm_rect *rect);

static void wc_flush_rect32(struct wildcat_device *wc,
			    struct drm_plane_state *state,
			    const struct drm_rect *rect)
{
	struct drm_shadow_plane_state *shadow = to_drm_shadow_plane_state(state);
	struct drm_framebuffer *fb = state->fb;
	unsigned int w = drm_rect_width(rect), h = drm_rect_height(rect), x, y;
	unsigned int dst_pitch = wc->stride_px * 4;

	if (param_dma_scanout && wc->dma_ok) {
		wc_flush_rect32_dma(wc, state, rect);
		return;
	}

	for (y = 0; y < h; y++) {
		const u32 *s = (const u32 *)((const u8 *)shadow->data[0].vaddr +
			(size_t)(rect->y1 + y) * fb->pitches[0] +
			(size_t)rect->x1 * 4);
		size_t off = wc->img0 + (size_t)(rect->y1 + y) * dst_pitch +
			     (size_t)rect->x1 * 4;

		for (x = 0; x < w; x++)
			wc->linebuf[x] = cpu_to_le32(wc_xrgb_to_rlow(s[x]));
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

/* ========================= M10: DMA engine + IRQ ===========================
 *
 * RE source: findings/phase6_kernel/phase6_dma_ring_irq_spec.md (RHEL3
 * WCInterruptRoutine/WCQueueDmaDescriptor/WCRemoveCompletedDescriptors +
 * Solaris jfb ifb_dma_start/ifb_dma_intr/ifb_dma_link — the two OSes drive
 * the identical ring protocol).
 *
 * Two submission paths share the engine (never concurrently — the sync path
 * is probe-time only, the ring is runtime scanout):
 *  - wc_dma_submit_sync: ONE control block, synchronous — probe self-tests,
 *    ucode upload, the wait-all fence.
 *  - the M11 chained ring (wc_ring_*): many CBs in flight, ISR-reaped — the
 *    async scanout path that replaced per-strip GO-wait-GO.
 *
 * Interrupt policy: we arm ONLY the DMA-completion pair (status 0x60000).
 * The vendor also arms the routed-subsystem (VRT/pause, 0x80000) and
 * thermal/monitor (0x800000) sources — those come with vblank support; and
 * NOTE the vendor ISR's broadcast routing write 0x10f01ff is FATAL on
 * XVR-1200, so our future VRT service must iterate per-cougar routes. */

#define WC_DMABUF_SIZE	SZ_1M	/* CB payload / command / scanout-strip bounce */

/* ---- DMA ring reaper (M11) ------------------------------------------------
 *
 * Port of WCRemoveCompletedDescriptors @0x3b63e for single-CB descriptors.
 * Walks the in-flight slots oldest-first: a slot is still executing iff the
 * engine's NEXTCB (0x3048) points at its control block; otherwise the engine
 * has advanced past it, so the slot is complete. End-of-chain restart race
 * (the same one WCQueueDmaDescriptor's re-check guards, caught here from the
 * reap side): if the engine parked (NEXTCB==0 and CURCB==this CB) but this
 * CB's linkAddress was patched non-zero after the engine had already read it
 * as 0 and stopped, kick the chain — NEXTCB:=link; GO.
 *
 * MUST be called with wc->irq_lock held (touches the DMA control registers). */
static void wc_ring_reap(struct wildcat_device *wc)
{
	bool advanced = false;

	while (wc->ring_tail != wc->ring_head) {
		unsigned int slot = wc->ring_tail & WC_RING_MASK;
		u32 cb_bus = (u32)wc->cbring_bus + slot * WC_CB_BYTES;
		u32 nextcb = readl(wc->regs + WC_DMA_NEXTCB);
		u32 curcb  = readl(wc->regs + WC_DMA_CURCB);
		u32 ctrl   = readl(wc->regs + WC_DMA_CTRL);

		if (nextcb == cb_bus)
			break;			/* this CB is the one executing */

		if (nextcb == 0 && curcb == cb_bus) {
			u32 link = le32_to_cpu(wc->cbring[slot * WC_CB_WORDS + 7]);

			/* NEXTCB reaches zero as soon as the engine dequeues the
			 * final CB, while its payload can still be in flight.  Do not
			 * retire/reuse that CB or kick a late link until DMA itself is
			 * idle.  Issuing GO in this BUSY window can overlap engines and
			 * was observed later as unrelated kernel-memory corruption. */
			if (ctrl & WC_DMA_BUSY)
				break;
			if (link) {		/* engine parked before a late link */
				wc->ring_restarts++;
				writel(link, wc->regs + WC_DMA_NEXTCB);
				readl(wc->regs + WC_DMA_CTRL);
				writel(WC_DMA_GO, wc->regs + WC_DMA_CTRL);
				readl(wc->regs + WC_DMA_CTRL);
			}
		}
		WRITE_ONCE(wc->ring_tail, wc->ring_tail + 1);
		wc->ring_reaped++;
		advanced = true;
	}
	if (advanced)
		wake_up(&wc->ring_wq);
}

static irqreturn_t wc_irq(int irq, void *arg)
{
	struct wildcat_device *wc = arg;
	u32 status;

	spin_lock(&wc->irq_lock);
	status = readl(wc->regs + WC_INTR_STATUS);
	wc->last_irq_status = status;
	/* "Ours" = any real status bit pending (16..23) or the summary bit 0x80.
	 * Gating on 0x80 alone was too strict — DMA-done did not reliably set it,
	 * so our completions were being returned as IRQ_NONE and the wait timed
	 * out. The enable byte (24..31) is always armed, so mask it off here. */
	if (!(status & (0x00ff0000 | WC_INTR_OURS))) {
		spin_unlock(&wc->irq_lock);
		return IRQ_NONE;	/* shared line, not us */
	}
	wc->intrs++;

	/* W1C-ack every status bit we saw; keep our enables armed */
	writel((status & 0x00ffffff) | WC_INTR_EN(WC_INTR_DMA_GROUP),
	       wc->regs + WC_INTR_STATUS);
	readl(wc->regs + WC_INTR_STATUS);	/* posted-write flush */

	if (status & WC_INTR_DMA_GROUP) {
		wc->dma_intrs++;
		if (wc->ring_ok)		/* async scanout ring (no-op if empty) */
			wc_ring_reap(wc);
		WRITE_ONCE(wc->dma_irq_seen, true);
		complete(&wc->dma_done);	/* synchronous path (tests/ucode) */
	}
	spin_unlock(&wc->irq_lock);
	return IRQ_HANDLED;
}

/* CB/payload word byte order in host memory. x86 RHEL3 writes both native-LE;
 * Solaris jfb(daemon) writes both native-BE on sparc64 — one of them implies
 * a swap somewhere (board strap? engine config?). The fence test can't tell
 * (its control word is a byte palindrome), so the FIFO test probes the
 * combinations empirically; the winner gets hardcoded. */
static bool wc_cb_be;		/* control-block words big-endian */
static bool wc_data_be;		/* payload words big-endian */

static inline u32 wc_word(u32 v, bool be)
{
	return be ? (__force u32)cpu_to_be32(v) : (__force u32)cpu_to_le32(v);
}

/* Submit one transfer described by a single control block and POLL for its
 * completion. bus/len describe the (coherent) host buffer, tbus the on-chip
 * destination, ctrl_extra ORs additional control bits (WC_CB_READ). Polling
 * (not the completion IRQ) is used so this is safe from ANY caller context —
 * the scanout flush runs from the atomic-commit/deferred-io path where a
 * wait_for_completion could sit with the completion IRQ effectively unserviced
 * and time out (observed: dma_scanout froze the console). The vendor's
 * synchronous path (CGStartDma) polls too. The IRQ handler still runs to ack
 * the interrupt; it just isn't the completion signal here. */
static int wc_dma_submit_sync(struct wildcat_device *wc, dma_addr_t bus,
			      u32 len, u32 tbus, u32 ctrl_extra)
{
	u32 *cb = (u32 *)wc->cb;
	unsigned long flags;
	u32 v;
	int ret = 0, i;

	if (!wc->dma_ok || READ_ONCE(wc->dma_stopping))
		return -ENODEV;

	mutex_lock(&wc->dma_mutex);
	if (READ_ONCE(wc->dma_stopping)) {
		ret = -ENODEV;
		goto out;
	}

	cb[0] = 0;					/* no scatter table */
	cb[1] = wc_word((u32)bus, wc_cb_be);
	cb[2] = wc_word((len & WC_CB_COUNT_MASK) |
			WC_CB_INT_EN | ctrl_extra, wc_cb_be);
	cb[3] = 0;					/* no run/skip */
	cb[4] = 0;
	cb[5] = 0;
	cb[6] = wc_word(tbus, wc_cb_be);
	cb[7] = 0;					/* end of chain */
	wmb();		/* CB visible before the engine fetches it */

	reinit_completion(&wc->dma_done);
	WRITE_ONCE(wc->dma_irq_seen, false);

	spin_lock_irqsave(&wc->irq_lock, flags);
	v = readl(wc->regs + WC_DMA_CTRL);
	if (v & WC_DMA_BUSY) {
		/* engine still busy from a prior transfer — caller drops this
		 * update rather than block (a 3s busy-wait here turned the
		 * occasional engine stall into a hard multi-second freeze). */
		spin_unlock_irqrestore(&wc->irq_lock, flags);
		ret = -EBUSY;
		goto out;
	}
	writel(0, wc->regs + WC_DMA_CURCB);
	writel(0, wc->regs + WC_DMA_STATUS1);
	writel((u32)wc->cb_bus, wc->regs + WC_DMA_NEXTCB);
	readl(wc->regs + WC_DMA_CTRL);		/* posted-write flush */
	writel(WC_DMA_GO, wc->regs + WC_DMA_CTRL);
	readl(wc->regs + WC_DMA_CTRL);
	spin_unlock_irqrestore(&wc->irq_lock, flags);

	/* Prefer IRQ-signalled completion: the interrupt is the hardware's ground
	 * truth for "CB finished". Register polling can report done (BUSY clear)
	 * before the engine has finished reading the source bounce, so a fast
	 * follow-up submit that refills the bounce races the previous transfer and
	 * drops data (the intermittent cursor-trace / partial-fill symptom). If the
	 * IRQ doesn't arrive in time, fall back to the register busy-poll so a
	 * missed interrupt can never hang. */
	if (param_dma_irq &&
	    wait_for_completion_timeout(&wc->dma_done, msecs_to_jiffies(100))) {
		goto done;		/* completed via interrupt */
	}
	if (param_dma_irq) {
		wc->poll_fallbacks++;
		drm_dbg(&wc->drm, "DMA IRQ miss #%u, polling (status %08x)\n",
			wc->poll_fallbacks, wc->last_irq_status);
	}
	/* fallback (and the param_dma_irq=0 path): BUSY clear AND NEXTCB==0.
	 * BUSY stays set until the transfer finishes (unlike the NEXTCB/CURCB
	 * "parked" state reached on mere dequeue); NEXTCB==0 rules out the window
	 * right after GO before BUSY asserts. */
	for (i = 3000000; i; i--) {
		if (!(readl(wc->regs + WC_DMA_CTRL) & WC_DMA_BUSY) &&
		    !readl(wc->regs + WC_DMA_NEXTCB))
			break;
		udelay(1);
	}
	if (!i) {
		drm_err_ratelimited(&wc->drm,
			"DMA timeout: intr %08x ctrl %08x cur %08x next %08x (cb %08x)\n",
			readl(wc->regs + WC_INTR_STATUS),
			readl(wc->regs + WC_DMA_CTRL),
			readl(wc->regs + WC_DMA_CURCB),
			readl(wc->regs + WC_DMA_NEXTCB), (u32)wc->cb_bus);
		ret = -ETIMEDOUT;
	}
done:
out:
	mutex_unlock(&wc->dma_mutex);
	return ret;
}

/* The proven M3/M8 JFB ROP fill packet (wc_rop_jfb with src==dst, dir=0),
 * rendered into a DMA buffer as LE words instead of PIO writel()s.
 * Returns the payload length in bytes. */
static u32 wc_build_rop_fill(void *buf, int x, int y, int w, int h,
			     u32 planemask)
{
	u32 *b = buf;
	unsigned int i = 0;

	b[i++] = wc_word(0x00400016, wc_data_be);
	b[i++] = wc_word(0x5b000002, wc_data_be);
	b[i++] = wc_word(0x5a000000, wc_data_be);
	b[i++] = wc_word(0x54ff0303, wc_data_be);	/* spr */
	b[i++] = wc_word(0x5c0000ff, wc_data_be);	/* splr */
	b[i++] = wc_word(0x61000001, wc_data_be);
	b[i++] = 0;
	b[i++] = wc_word(0x6301c080, wc_data_be);
	b[i++] = wc_word(0x80000000, wc_data_be);
	b[i++] = wc_word(WC_ROP_SET, wc_data_be);
	b[i++] = wc_word(planemask, wc_data_be);
	b[i++] = 0;
	b[i++] = wc_word(0x64000303, wc_data_be);
	b[i++] = wc_word(WC_COORDS(0, 0), wc_data_be);
	b[i++] = 0;
	b[i++] = wc_word(0x00030000, wc_data_be);
	b[i++] = wc_word(0x2200010d, wc_data_be);
	b[i++] = wc_word(0x33f01000, wc_data_be);	/* dir 0: pure fill */
	b[i++] = wc_word(WC_COORDS(x, y), wc_data_be);	/* dst */
	b[i++] = wc_word(WC_COORDS(w, h), wc_data_be);
	b[i++] = wc_word(WC_COORDS(x, y), wc_data_be);	/* src == dst */
	b[i++] = wc_word(0x5a000001, wc_data_be);
	b[i++] = wc_word(0x5b000001, wc_data_be);
	return i * 4;
}

/* ---- host->framebuffer image-write (the DMA scanout primitive) ------------
 *
 * RE: DDX WCFillImageWriteRects @0x169ac + wcSetROP @0x17de3 + wcSetPlanemask
 * @0x17e47. The vendor uploads host pixels into a framebuffer rectangle as a
 * 2D command with the pixels inlined AFTER the primitive word — so it rides
 * the exact FIFO command path proven in M10. Sequence:
 *   ROP-load : 0x400006 5b000002 5a000000 0x63004000 (rop<<16) 5a000001 5b000001
 *   PM-load  : 0x400006 5b000002 5a000000 0x63008000 (planemask) 5a000001 5b000001
 *   image    : (0x400000|(w*h+7)) 5b000002 5a000000 0x31701080
 *              (y<<16|x) (h<<16|w) [w*h pixels] 5a000001 5b000001
 * The image-write draws into the engine's current surface (IMAGE0 after our
 * truecolor modeset), 32bpp, verbatim pixels (no format conversion), ROP=copy.
 * Pixels come from src[] (already in the hw order the aperture uses,
 * R/B-swapped LE like wc_flush_rect32) or, when src==NULL, every pixel is
 * `fill` (test use). Returns the byte length built into buf. */
#define WC_IMGWR_HDR_WORDS	20	/* ROP(7) + PM(7) + image framing(6) */
#define WC_IMGWR_OVERHEAD	(WC_IMGWR_HDR_WORDS + 2)  /* + trailer */
/* Max words in ONE image-write command. The engine STALLS (ctrl stuck 0x7,
 * display frozen) on transfers much larger than this — hw-hit with ~1MB
 * strips. Value = the DDX's dwCmdBufferThreshold (wcAllocCmdBuffer @0x182a4),
 * the vendor's proven per-flush cap. Larger flushes must be split into
 * multiple image-writes under this size. */
#define WC_IMGWR_MAX_WORDS	0x17f3c		/* 98108 words ≈ 384 KB */

/* Emit ROP=copy + planemask=all + the image-write header for a w*h rect at
 * (x,y). Returns the word index where pixel data begins (== WC_IMGWR_HDR_WORDS);
 * the caller writes w*h LE pixel words then the 2 trailer words. */
static unsigned int wc_image_write_hdr(u32 *b, int x, int y, int w, int h)
{
	unsigned int i = 0, n = (unsigned int)w * h;

	/* ROP = copy (0x33 is the hw source-copy code, == WC_ROP_COPY>>16) */
	b[i++] = cpu_to_le32(0x00400006);
	b[i++] = cpu_to_le32(0x5b000002);
	b[i++] = cpu_to_le32(0x5a000000);
	b[i++] = cpu_to_le32(0x63004000);
	b[i++] = cpu_to_le32(WC_ROP_COPY);
	b[i++] = cpu_to_le32(0x5a000001);
	b[i++] = cpu_to_le32(0x5b000001);
	/* planemask = all */
	b[i++] = cpu_to_le32(0x00400006);
	b[i++] = cpu_to_le32(0x5b000002);
	b[i++] = cpu_to_le32(0x5a000000);
	b[i++] = cpu_to_le32(0x63008000);
	b[i++] = cpu_to_le32(0xffffffff);
	b[i++] = cpu_to_le32(0x5a000001);
	b[i++] = cpu_to_le32(0x5b000001);
	/* image-write primitive + dest rect */
	b[i++] = cpu_to_le32(0x00400000 | (n + 7));
	b[i++] = cpu_to_le32(0x5b000002);
	b[i++] = cpu_to_le32(0x5a000000);
	b[i++] = cpu_to_le32(0x31701080);
	b[i++] = cpu_to_le32(((u32)y << 16) | ((u32)x & 0xffff));
	b[i++] = cpu_to_le32(((u32)h << 16) | ((u32)w & 0xffff));
	return i;
}

static u32 wc_build_image_write(void *buf, int x, int y, int w, int h,
				const u32 *src, u32 fill)
{
	u32 *b = buf;
	unsigned int i = wc_image_write_hdr(b, x, y, w, h);
	unsigned int n = (unsigned int)w * h, p;

	for (p = 0; p < n; p++)
		b[i++] = cpu_to_le32(src ? src[p] : fill);
	b[i++] = cpu_to_le32(0x5a000001);
	b[i++] = cpu_to_le32(0x5b000001);
	return i * 4;
}

/* Append the slot at `ring_head` (payload already built into slot_buf[slot],
 * `len` bytes) to the hardware chain and advance ring_head. Port of
 * WCQueueDmaDescriptor @0x3bafd (single-CB descriptor). Caller holds irq_lock.
 *
 * Empty chain (ring_head==ring_tail) -> start fresh: NEXTCB:=this CB; GO
 * (CURCB/STATUS1 zeroed first, per ifb_dma_start). Non-empty -> patch the
 * previous slot's CB linkAddress to this CB, then re-check the race: if the
 * engine already drained (NEXTCB==0 and CURCB==prev CB) our link landed too
 * late, so restart at this CB; otherwise the engine follows the patched link. */
static void wc_ring_append_locked(struct wildcat_device *wc, u32 len, u32 tbus)
{
	unsigned int slot = wc->ring_head & WC_RING_MASK;
	u32 *cb = (u32 *)&wc->cbring[slot * WC_CB_WORDS];
	u32 cb_bus = (u32)wc->cbring_bus + slot * WC_CB_BYTES;

	cb[0] = 0;					/* no scatter-gather table */
	cb[1] = cpu_to_le32((u32)wc->slot_bus[slot]);	/* source (payload) */
	cb[2] = cpu_to_le32((len & WC_CB_COUNT_MASK) | WC_CB_INT_EN);
	cb[3] = 0;
	cb[4] = 0;
	cb[5] = 0;
	cb[6] = cpu_to_le32(tbus);			/* on-chip destination */
	cb[7] = 0;					/* linkAddress: end of chain */
	wmb();				/* CB visible before the engine fetches it */

	if (wc->ring_head == wc->ring_tail) {
		writel(0, wc->regs + WC_DMA_CURCB);
		writel(0, wc->regs + WC_DMA_STATUS1);
		writel(cb_bus, wc->regs + WC_DMA_NEXTCB);
		readl(wc->regs + WC_DMA_CTRL);		/* posted-write flush */
		writel(WC_DMA_GO, wc->regs + WC_DMA_CTRL);
		readl(wc->regs + WC_DMA_CTRL);
	} else {
		unsigned int prev = (wc->ring_head - 1) & WC_RING_MASK;
		u32 prev_bus = (u32)wc->cbring_bus + prev * WC_CB_BYTES;
		u32 nextcb, curcb, ctrl;

		wc->cbring[prev * WC_CB_WORDS + 7] = cpu_to_le32(cb_bus);
		wmb();			/* link visible before we read the engine */
		nextcb = readl(wc->regs + WC_DMA_NEXTCB);
		curcb  = readl(wc->regs + WC_DMA_CURCB);
		ctrl   = readl(wc->regs + WC_DMA_CTRL);
		if (nextcb == 0 && curcb == prev_bus &&
		    !(ctrl & WC_DMA_BUSY)) {
			wc->ring_restarts++;
			writel(cb_bus, wc->regs + WC_DMA_NEXTCB);
			readl(wc->regs + WC_DMA_CTRL);
			writel(WC_DMA_GO, wc->regs + WC_DMA_CTRL);
			readl(wc->regs + WC_DMA_CTRL);
		}
	}
	wc->ring_head++;
	wc->ring_submitted++;
}

static void wc_ring_drain(struct wildcat_device *wc);	/* defined below */

/* RING DMA scanout (dma_ring=1): split the damaged rect into row-strips that
 * fit one slot, R/B-swap each into a free slot's bounce, and APPEND it to the
 * hardware chain without waiting. The engine walks the chain continuously
 * (no per-strip GO-wait-GO), so rapid multi-strip flushes pipeline instead of
 * stalling. Flow control is the ring depth: if all WC_RING_SLOTS slots are
 * in flight the producer sleeps until the reaper frees one. The CPU fully
 * consumes the shadow into our coherent bounce here, so the source fb may be
 * freed as soon as this returns — only our own slot memory is read by DMA. */
static void wc_flush_rect32_dma_ring(struct wildcat_device *wc,
				     struct drm_plane_state *state,
				     const struct drm_rect *rect)
{
	struct drm_shadow_plane_state *shadow = to_drm_shadow_plane_state(state);
	struct drm_framebuffer *fb = state->fb;
	int x1 = rect->x1, y1 = rect->y1;
	unsigned int w = drm_rect_width(rect), h = drm_rect_height(rect);
	unsigned int cap_px = (WC_RING_SLOT_BYTES / 4) - WC_IMGWR_OVERHEAD;
	unsigned int rows_per, ry;

	if (!w || !h)
		return;
	if (!shadow->data[0].vaddr) {
		drm_err_ratelimited(&wc->drm, "dma flush: no shadow vaddr\n");
		return;
	}
	rows_per = cap_px / w;			/* whole rows per slot */
	if (!rows_per) {
		drm_err_ratelimited(&wc->drm,
			"dma_scanout: width %u exceeds slot capacity\n", w);
		return;
	}

	mutex_lock(&wc->dma_mutex);		/* single producer for the ring */
	if (READ_ONCE(wc->dma_stopping))
		goto out;
	for (ry = 0; ry < h; ry += rows_per) {
		unsigned int sr = min(rows_per, h - ry), r, c, slot, i;
		unsigned long flags;
		u32 *b;

		/* 1. reserve a free slot: reap what's done, sleep only if full */
		spin_lock_irqsave(&wc->irq_lock, flags);
		wc_ring_reap(wc);
		while ((u32)(wc->ring_head - wc->ring_tail) >= WC_RING_SLOTS) {
			spin_unlock_irqrestore(&wc->irq_lock, flags);
			wc->ring_full_waits++;
			if (!wait_event_timeout(wc->ring_wq,
				(u32)(wc->ring_head - READ_ONCE(wc->ring_tail)) <
					WC_RING_SLOTS,
				msecs_to_jiffies(500))) {
				wc->ring_timeouts++;
				drm_err_ratelimited(&wc->drm,
					"dma ring stall: %u in-flight, ctrl %08x next %08x cur %08x\n",
					(u32)(wc->ring_head - wc->ring_tail),
					readl(wc->regs + WC_DMA_CTRL),
					readl(wc->regs + WC_DMA_NEXTCB),
					readl(wc->regs + WC_DMA_CURCB));
				goto out;	/* drop rest; next redraw recovers */
			}
			spin_lock_irqsave(&wc->irq_lock, flags);
			wc_ring_reap(wc);
		}
		slot = wc->ring_head & WC_RING_MASK;	/* free while in-flight<N */
		spin_unlock_irqrestore(&wc->irq_lock, flags);

		/* 2. build the strip's image-write into the slot bounce (CPU) */
		b = wc->slot_buf[slot];
		i = wc_image_write_hdr(b, x1, y1 + ry, w, sr);
		for (r = 0; r < sr; r++) {
			const u32 *s = (const u32 *)((const u8 *)
				shadow->data[0].vaddr +
				(size_t)(y1 + ry + r) * fb->pitches[0] +
				(size_t)x1 * 4);
			for (c = 0; c < w; c++)
				b[i++] = cpu_to_le32(wc_xrgb_to_rlow(s[c]));
		}
		b[i++] = cpu_to_le32(0x5a000001);
		b[i++] = cpu_to_le32(0x5b000001);

		/* 3. append to the chain — the engine pipelines it, no wait */
		spin_lock_irqsave(&wc->irq_lock, flags);
		wc_ring_append_locked(wc, i * 4, WC_TBUS_FIFO);
		spin_unlock_irqrestore(&wc->irq_lock, flags);
	}
	/* Drain THIS flush before returning so its bounce slots can't be reused
	 * by the next flush while their DMA is still in flight. Strips within the
	 * flush still pipeline continuously (the drain is only between flushes);
	 * this is what a compositor doing rapid full-window redraws (labwc) needs
	 * — the fully-async reuse raced faster than the DMAs retired. Still ~10x
	 * the uncached CPU memcpy_toio, since the strips ran chained. */
	wc_ring_drain(wc);
out:
	mutex_unlock(&wc->dma_mutex);
	if (param_dma_scanout > 1)
		dev_info_ratelimited(wc->drm.dev,
			"dma ring flush %ux%u @%d,%d rows_per %u sub %u reap %u restart %u\n",
			w, h, x1, y1, rows_per, wc->ring_submitted,
			wc->ring_reaped, wc->ring_restarts);
}

/* Drain the ring: reap until empty (poll, IRQ-independent), then wait for the
 * 2D engine itself to go idle. Called before anything reprograms the scanout
 * surface or tears the device down, so no in-flight CB is still reading our
 * coherent slot memory (freed by devm at detach) or writing stale VRAM. */
static void wc_ring_drain(struct wildcat_device *wc)
{
	unsigned long flags;
	int spin;

	if (!wc->ring_ok)
		return;
	for (spin = 500; spin; spin--) {		/* up to ~500 ms */
		bool idle;
		u32 ctrl, nextcb;

		spin_lock_irqsave(&wc->irq_lock, flags);
		wc_ring_reap(wc);
		ctrl = readl(wc->regs + WC_DMA_CTRL);
		nextcb = readl(wc->regs + WC_DMA_NEXTCB);
		idle = wc->ring_head == wc->ring_tail &&
		       !(ctrl & WC_DMA_BUSY) && !nextcb;
		spin_unlock_irqrestore(&wc->irq_lock, flags);
		if (idle)
			break;
		msleep(1);
	}
	if (!spin)
		drm_warn(&wc->drm,
			 "ring drain timeout: %u in-flight, ctrl %08x next %08x cur %08x\n",
			 (u32)(wc->ring_head - wc->ring_tail),
			 readl(wc->regs + WC_DMA_CTRL),
			 readl(wc->regs + WC_DMA_NEXTCB),
			 readl(wc->regs + WC_DMA_CURCB));
	wc_rop_wait(wc->regs);
}

/* SYNCHRONOUS DMA scanout (dma_ring=0): upload the damaged rect to IMAGE0 as
 * DMA'd image-write command(s), one strip at a time, waiting for each strip's
 * completion before starting the next. The engine is drained (wc_rop_wait)
 * before and between strips. This is the M11-v0.6 path — CLEAN for isolated
 * single-strip updates but it intermittently STALLS the engine on rapid
 * multi-strip flushes (that is what the ring below fixes). Kept for A/B. */
static void wc_flush_rect32_dma_sync(struct wildcat_device *wc,
				     struct drm_plane_state *state,
				     const struct drm_rect *rect)
{
	struct drm_shadow_plane_state *shadow = to_drm_shadow_plane_state(state);
	struct drm_framebuffer *fb = state->fb;
	int x1 = rect->x1, y1 = rect->y1;
	unsigned int w = drm_rect_width(rect), h = drm_rect_height(rect);
	unsigned int cap_px = (WC_DMABUF_SIZE / 4) - WC_IMGWR_OVERHEAD;
	unsigned int rows_per, ry;

	if (!w || !h)
		return;
	if (!shadow->data[0].vaddr) {		/* nothing mapped -> would zero-fill */
		drm_err_ratelimited(&wc->drm, "dma flush: no shadow vaddr\n");
		return;
	}
	if (param_dma_drain)
		wc_rop_wait(wc->regs);		/* engine idle before we push */
	rows_per = cap_px / w;			/* whole rows per DMA */
	if (rows_per == 0) {
		/* rect wider than the bounce (can't happen: w<=1920 << cap).
		 * Guard against a bounce overflow rather than recurse. */
		drm_err_ratelimited(&wc->drm,
			"dma_scanout: rect width %u exceeds bounce capacity, dropping\n",
			w);
		return;
	}

	for (ry = 0; ry < h; ry += rows_per) {
		unsigned int sr = min(rows_per, h - ry), r, c;
		u32 *b = wc->dmabuf;
		unsigned int i;
		int ret;

		i = wc_image_write_hdr(b, x1, y1 + ry, w, sr);
		for (r = 0; r < sr; r++) {
			const u32 *s = (const u32 *)((const u8 *)
				shadow->data[0].vaddr +
				(size_t)(y1 + ry + r) * fb->pitches[0] +
				(size_t)x1 * 4);
			for (c = 0; c < w; c++)
				b[i++] = cpu_to_le32(wc_xrgb_to_rlow(s[c]));
		}
		b[i++] = cpu_to_le32(0x5a000001);
		b[i++] = cpu_to_le32(0x5b000001);
		ret = wc_dma_submit_sync(wc, wc->dmabuf_bus, i * 4, WC_TBUS_FIFO, 0);
		if (ret)
			drm_err_ratelimited(&wc->drm,
				"dma flush submit %d (rect %ux%u @%d,%d strip@%u/%u)\n",
				ret, w, sr, x1, y1 + ry, ry, h);
		if (param_dma_drain)
			wc_rop_wait(wc->regs);	/* let the engine drain the FIFO */
	}
	if (param_dma_scanout > 1)		/* verbose: log every flush */
		dev_info_ratelimited(wc->drm.dev,
			"dma flush rect %ux%u @%d,%d (rows_per %u, drain %d)\n",
			w, h, x1, y1, rows_per, param_dma_drain);
}

/* DMA scanout entry (forward-declared before wildcat_flush_rect): the chained
 * ring (default) or the synchronous per-strip path (dma_ring=0, for A/B). */
static void wc_flush_rect32_dma(struct wildcat_device *wc,
				struct drm_plane_state *state,
				const struct drm_rect *rect)
{
	if (param_dma_ring && wc->ring_ok)
		wc_flush_rect32_dma_ring(wc, state, rect);
	else
		wc_flush_rect32_dma_sync(wc, state, rect);
}

/* dmabench: one-boot A/B of the two full-frame scanout paths. */
static void wc_dma_bench(struct wildcat_device *wc)
{
	unsigned int w = wc->width, h = wc->height, x, y, r, c, ry, i, k;
	u32 dst_pitch = wc->stride_px * 4;
	unsigned int cap_px, rows_per;
	int iter = param_dmabench;
	ktime_t t0;
	s64 cpu_us, dma_us;
	u32 *src;

	if (!wc->truecolor || !wc->dma_ok || !wc->stride_px || iter < 1)
		return;
	if ((size_t)h * dst_pitch > WC_VRAM_CPU)	/* keep writes in-window */
		return;
	src = vmalloc((size_t)w * h * 4);
	if (!src)
		return;
	for (i = 0; i < w * h; i++)
		src[i] = 0x00204060 + i * 7;

	/* CPU path: R/B swap -> linebuf -> memcpy_toio per row */
	t0 = ktime_get();
	for (k = 0; k < iter; k++)
		for (y = 0; y < h; y++) {
			const u32 *s = src + (size_t)y * w;
			size_t off = wc->img0 + (size_t)y * dst_pitch;

			for (x = 0; x < w; x++)
				wc->linebuf[x] = cpu_to_le32(wc_xrgb_to_rlow(s[x]));
			memcpy_toio(wc->fb + off, wc->linebuf, (size_t)w * 4);
		}
	cpu_us = ktime_us_delta(ktime_get(), t0) / iter;

	/* DMA path: R/B swap -> bounce image-write strips -> DMA to FIFO */
	cap_px = (WC_DMABUF_SIZE / 4) - WC_IMGWR_OVERHEAD;
	rows_per = cap_px / w;
	t0 = ktime_get();
	for (k = 0; k < iter; k++)
		for (ry = 0; ry < h; ry += rows_per) {
			unsigned int sr = min(rows_per, h - ry);
			u32 *b = wc->dmabuf;

			i = wc_image_write_hdr(b, 0, ry, w, sr);
			for (r = 0; r < sr; r++) {
				const u32 *s = src + (size_t)(ry + r) * w;

				for (c = 0; c < w; c++)
					b[i++] = cpu_to_le32(wc_xrgb_to_rlow(s[c]));
			}
			b[i++] = cpu_to_le32(0x5a000001);
			b[i++] = cpu_to_le32(0x5b000001);
			wc_dma_submit_sync(wc, wc->dmabuf_bus, i * 4,
					   WC_TBUS_FIFO, 0);
		}
	dma_us = ktime_us_delta(ktime_get(), t0) / iter;

	vfree(src);
	drm_info(&wc->drm,
		 "dmabench full-frame %ux%u (%d iters): CPU %lld us, DMA %lld us -> %s %lld%%\n",
		 w, h, iter, cpu_us, dma_us,
		 dma_us < cpu_us ? "DMA faster by" : "DMA slower by",
		 dma_us < cpu_us ? (cpu_us - dma_us) * 100 / cpu_us
				 : (dma_us - cpu_us) * 100 / max_t(s64, cpu_us, 1));
}

/* dmatest=1: the vendor's own no-op DMA — 4 bytes from a zeroed host page to
 * the TBus null sink 0x40f0 (WCWaitForAllDMAsToComplete's fence, control word
 * 0x4000004). Proves fetch/execute/complete/interrupt without touching any
 * visible state. */
static void wc_dma_fence_test(struct wildcat_device *wc)
{
	int ret;

	ret = wc_dma_submit_sync(wc, wc->dmabuf_bus, 4, WC_TBUS_NULL, 0);
	if (ret)
		drm_err(&wc->drm, "DMA fence self-test FAILED (%d)\n", ret);
	else
		drm_info(&wc->drm,
			 "DMA fence self-test passed (intrs %u, dma-intrs %u, poll-fallbacks %u, last status %08x)\n",
			 wc->intrs, wc->dma_intrs, wc->poll_fallbacks,
			 wc->last_irq_status);
}

/* dmatest=2: DMA a real 2D packet into the JFB FIFO (TBus 0x6000) — the
 * data path the ucode upload and DMA command submission need. Uses a PIO
 * fill of the same rect as a positive control so a null result can be
 * attributed correctly (wrong readback buffer vs. DMA genuinely not
 * reaching the engine). Draws index 0xe0 into the 8bpp overlay at buf0;
 * restores afterwards. Requires a completed modeset (stride_px set). */
/* Read the 8bpp overlay value at a rect's centre (post-op, engine idle). */
static u8 wc_probe_center(struct wildcat_device *wc, int x, int y, int w, int h)
{
	return readb(wc->fb + wc->buf0 +
		     (u32)(y + h / 2) * wc->stride_px + x + w / 2);
}

static void wc_dma_fifo_test(struct wildcat_device *wc)
{
	/* Two rects in the BLANK bottom band of the screen (below the console
	 * text) so fbcon does not race our readback: pio_* is the positive
	 * control (proven PIO path), dma_* the DMA'd 2D packet. Separate rects
	 * so the two fills can't interact. 8bpp overlay only (buf0 is the
	 * engine's draw target); truecolor draws to the IMAGE plane elsewhere. */
	int py, dy, x = 128, w = 192, h = 80;
	u8 pio_base, pio_v, dma_base, dma_v;
	u32 len;
	int ret;

	if (!wc->stride_px || wc->height < 400) {
		drm_info(&wc->drm, "FIFO DMA test skipped (no modeset yet)\n");
		return;
	}
	if (wc->truecolor) {
		drm_info(&wc->drm,
			 "FIFO DMA test skipped in truecolor (engine draws IMAGE plane; use truecolor=0 to validate)\n");
		return;
	}
	py = wc->height - 260;
	dy = wc->height - 140;
	if (!wc_rop_wait(wc->regs)) {
		drm_err(&wc->drm, "FIFO DMA test: engine not idle, skipped\n");
		return;
	}

	/* positive control: known-good PIO fill (BAR1+0x6000) */
	pio_base = wc_probe_center(wc, x, py, w, h);
	wc_rop_jfb(wc->regs, x, py, x, py, w, h, WC_ROP_SET, 0x55);
	wc_rop_wait(wc->regs);
	pio_v = wc_probe_center(wc, x, py, w, h);

	/* the same 2D fill, but DMA'd as a command packet to TBus 0x6000 */
	dma_base = wc_probe_center(wc, x, dy, w, h);
	len = wc_build_rop_fill(wc->dmabuf, x, dy, w, h, 0xe0);
	ret = wc_dma_submit_sync(wc, wc->dmabuf_bus, len, WC_TBUS_FIFO, 0);
	wc_rop_wait(wc->regs);
	dma_v = wc_probe_center(wc, x, dy, w, h);

	/* clean both rects back to blank via the proven PIO path */
	wc_rop_jfb(wc->regs, x, py, x, py, w, h, WC_ROP_SET, 0x00);
	wc_rop_jfb(wc->regs, x, dy, x, dy, w, h, WC_ROP_SET, 0x00);
	wc_rop_wait(wc->regs);

	drm_info(&wc->drm,
		 "FIFO DMA test: PIO ctrl 0x%02x->0x%02x (want 0x55); DMA fill 0x%02x->0x%02x (want 0xe0), submit ret %d\n",
		 pio_base, pio_v, dma_base, dma_v, ret);
	/* Verdict keys off the DMA transition ONLY: base 0x00 -> 0xe0 is
	 * self-evident proof the DMA'd packet executed. The PIO control is
	 * informational — it can race fbcon redraw of that screen row, so a
	 * PIO miss does not invalidate a clean DMA result. */
	if (!ret && dma_base != 0xe0 && dma_v == 0xe0)
		drm_info(&wc->drm,
			 "  -> PASS: DMA'd 2D packet executed on the engine via TBus 0x6000%s\n",
			 pio_v == 0x55 ? "" : " (PIO control raced fbcon; DMA result stands)");
	else
		drm_err(&wc->drm,
			"  -> FAIL: DMA'd packet did not draw (submit %d, buf0 %02x->%02x); check TBus/ucode/routing\n",
			ret, dma_base, dma_v);
}

/* dmatest=3: validate the host->framebuffer image-write primitive (the DMA
 * scanout building block) in TRUECOLOR mode by DMA'ing a small block of a
 * known 32bpp value into a rect in the blank bottom band and reading it back
 * from the IMAGE0 aperture (CPU-decodable there). Restores to 0 afterwards. */
static void wc_dma_image_test(struct wildcat_device *wc)
{
	const u32 val = 0x00c0ffee;
	int x = 128, y, w = 64, h = 32;
	u32 dst_pitch = wc->stride_px * 4;
	u32 off, base, got, len;
	int ret;

	if (!wc->truecolor || !wc->stride_px || wc->height < 400) {
		drm_info(&wc->drm,
			 "image-write test skipped (needs truecolor + modeset)\n");
		return;
	}
	y = wc->height - 140;
	off = wc->img0 + (u32)(y + h / 2) * dst_pitch + (u32)(x + w / 2) * 4;
	if (off + 4 > WC_VRAM_CPU) {
		drm_info(&wc->drm, "image-write test skipped (probe off-window)\n");
		return;
	}
	if (!wc_rop_wait(wc->regs)) {
		drm_err(&wc->drm, "image-write test: engine not idle\n");
		return;
	}
	base = readl(wc->fb + off);

	len = wc_build_image_write(wc->dmabuf, x, y, w, h, NULL, val);
	ret = wc_dma_submit_sync(wc, wc->dmabuf_bus, len, WC_TBUS_FIFO, 0);
	wc_rop_wait(wc->regs);
	got = readl(wc->fb + off);

	/* restore to blank via a second image-write of zeros */
	len = wc_build_image_write(wc->dmabuf, x, y, w, h, NULL, 0);
	wc_dma_submit_sync(wc, wc->dmabuf_bus, len, WC_TBUS_FIFO, 0);
	wc_rop_wait(wc->regs);

	drm_info(&wc->drm,
		 "image-write test: IMAGE0[center] 0x%08x -> 0x%08x (want 0x%08x), submit ret %d\n",
		 base, got, val, ret);
	if (!ret && got == val)
		drm_info(&wc->drm,
			 "  -> PASS: DMA'd image-write lands host pixels in IMAGE0 (scanout primitive works)\n");
	else
		drm_err(&wc->drm,
			"  -> FAIL: image-write did not land (0x%08x, want 0x%08x)\n",
			got, val);
}

/* dmatest=4: FULL-WIDTH multi-row image-write with a per-pixel positional
 * pattern value=(row<<16|col), DMA'd exactly like the scanout flush, then read
 * back at a grid IN-DRIVER (no /dev/fb0, no deferred-io). Deterministically
 * answers whether wide image-writes scramble and whether DMA completes this
 * boot. Restores the region to 0 after. */
static void wc_dma_wide_test(struct wildcat_device *wc)
{
	unsigned int w, h = 8, y0, r, c, i, bad = 0, checks = 0;
	u32 dst_pitch = wc->stride_px * 4, *b = wc->dmabuf;
	static const int tx[] = {0, 1, 2, 3, 100, 500, 960, 1000, 1500, 1919};
	int ret, k;

	if (!wc->truecolor || !wc->stride_px || wc->height < 400)
		return;
	w = wc->width;
	y0 = 200;
	if ((size_t)(y0 + h) * dst_pitch > WC_VRAM_CPU)
		return;
	if (!wc_rop_wait(wc->regs))
		return;

	i = wc_image_write_hdr(b, 0, y0, w, h);
	for (r = 0; r < h; r++)
		for (c = 0; c < w; c++)
			b[i++] = cpu_to_le32((r << 16) | c);
	b[i++] = cpu_to_le32(0x5a000001);
	b[i++] = cpu_to_le32(0x5b000001);
	ret = wc_dma_submit_sync(wc, wc->dmabuf_bus, i * 4, WC_TBUS_FIFO, 0);
	wc_rop_wait(wc->regs);

	for (r = 0; r < h; r += 3) {
		for (k = 0; k < (int)ARRAY_SIZE(tx); k++) {
			u32 off = wc->img0 + (y0 + r) * dst_pitch + (u32)tx[k] * 4;
			u32 want = (r << 16) | (u32)tx[k];
			u32 v = readl(wc->fb + off);

			checks++;
			if (v != want) {
				bad++;
				if (bad <= 6)
					drm_info(&wc->drm,
					  "  wide mismatch (x=%d,row=%u): got 0x%08x want 0x%08x\n",
					  tx[k], r, v, want);
			}
		}
	}

	/* restore region to 0 */
	i = wc_image_write_hdr(b, 0, y0, w, h);
	for (r = 0; r < h * w; r++)
		b[i++] = 0;
	b[i++] = cpu_to_le32(0x5a000001);
	b[i++] = cpu_to_le32(0x5b000001);
	wc_dma_submit_sync(wc, wc->dmabuf_bus, i * 4, WC_TBUS_FIFO, 0);
	wc_rop_wait(wc->regs);

	drm_info(&wc->drm,
		 "wide image-write test %ux%u: submit ret %d, %u/%u checks bad -> %s\n",
		 w, h, ret, bad, checks,
		 (!ret && bad == 0) ? "PASS (no scramble)" : "FAIL");
}

/* The FIRST DMA image-write after boot lands partial or is dropped entirely
 * (hardware quirk — observed: probe image-write reads 0, band flush paints
 * only ~half width; every subsequent image-write is byte-correct). Prime the
 * engine once with a throwaway image-write so the console's initial full-frame
 * flush is never the "first" op. Writes zeros to a small bottom-corner rect. */
static void wc_dma_warmup(struct wildcat_device *wc)
{
	u32 len;
	int y;

	if (!wc->truecolor || !wc->stride_px || wc->height < 64)
		return;
	y = wc->height - 40;
	if (!wc_rop_wait(wc->regs))
		return;
	len = wc_build_image_write(wc->dmabuf, 0, y, 32, 32, NULL, 0);
	wc_dma_submit_sync(wc, wc->dmabuf_bus, len, WC_TBUS_FIFO, 0);
	wc_rop_wait(wc->regs);
	/* do it twice — the first is the one that may drop */
	len = wc_build_image_write(wc->dmabuf, 0, y, 32, 32, NULL, 0);
	wc_dma_submit_sync(wc, wc->dmabuf_bus, len, WC_TBUS_FIFO, 0);
	wc_rop_wait(wc->regs);
}

/* ===================== M10b: Tomcat microcode upload =======================
 *
 * Why here: DMA'd command streams (TBus 0x6000) pass through the Tomcat
 * geometry stage; without microcode the stream is consumed and nothing
 * reaches the rasterizers (hw-observed: packet DMA completes, doesn't draw —
 * PIO to the BAR1+0x6000 window bypasses the Tomcat, which is why the 2D
 * console never needed ucode). The 0xa0000000-framed loader stream below is
 * the Tomcat's hardware bootstrap path and works without any ucode present.
 *
 * Container + loader RE (findings phase6_m9 addendum + jfbdaemon
 * tomcat_load_ucode @0x12620, full decompile 2026-07-11):
 *   "TCAT" | n_init(<=0x400) | n_init init-command words |
 *   "TCAT" | class | ? | version |
 *   segments: { id, class, load_addr, size_in_32B_units(<=0xfff) } + code
 * XVR-1200 wants segment 0 (@addr 0) then segment 0xc (@addr 0xf00), the
 * latter preceded in-stream by {0x13c00001, 0} (processor select). Each
 * chunk = frame word 0xa0000000|n_units|(unit_addr<<12) + n_units*32 bytes
 * of code; after each segment: the file's init commands + a fixed 9-word
 * JFB tail. All words LITTLE-ENDIAN in host memory: the LE file bytes are
 * copied RAW (jfbdaemon's readswap()+byte-swapped DMA mapping net to the
 * same thing; CB-LE proven on hw by the endianness probe).
 *
 * The blob is Sun's property (not redistributable) — loaded at runtime via
 * request_firmware from /lib/firmware/wildcat/jfb.ucode, never shipped. */

static int param_ucode = 1;
module_param_named(ucode, param_ucode, int, 0444);
MODULE_PARM_DESC(ucode, "Tomcat microcode at probe: 0=none, 1=pass-through wildcat/jfb_pt.ucode (default; enables 2D-over-DMA), 2=full geometry wildcat/jfb.ucode (GL segment streams; raw 2D packets will NOT pass). Soft-fails if firmware absent");

#define WC_TCAT_MAGIC		0x54414354	/* "TCAT" read LE */
#define WC_UCODE_CHUNK_UNITS	0x180		/* 12KB of code per DMA */

static const u32 wc_ucode_tail[9] = {
	0x00400008, 0x5b000002, 0x5a000000, 0x54ff01ff, 0x5c0000ff,
	0x63010000, 0x00000000, 0x5a000001, 0x5b000001,
};

/* Send one segment: framed code chunks, then init commands + JFB tail
 * (jfbdaemon emits init+tail after EVERY segment; kept faithful). */
static int wc_ucode_send_segment(struct wildcat_device *wc, const u8 *code,
				 u32 units, u32 addr, bool prefix,
				 const u8 *init, u32 n_init)
{
	u32 *b = wc->dmabuf;
	u32 i, n, len;
	int ret;

	while (units) {
		n = min_t(u32, units, WC_UCODE_CHUNK_UNITS);
		i = 0;
		if (prefix) {		/* once, before the first frame */
			b[i++] = wc_word(0x13c00001, wc_data_be);
			b[i++] = 0;
			prefix = false;
		}
		b[i++] = wc_word(0xa0000000 | n | (addr << 12), wc_data_be);
		memcpy(&b[i], code, n * 32);	/* LE file bytes, raw */
		len = i * 4 + n * 32;
		ret = wc_dma_submit_sync(wc, wc->dmabuf_bus, len,
					 WC_TBUS_FIFO, 0);
		if (ret)
			return ret;
		code += n * 32;
		addr += n;
		units -= n;
	}

	memcpy(b, init, n_init * 4);		/* LE file bytes, raw */
	for (i = 0; i < ARRAY_SIZE(wc_ucode_tail); i++)
		b[n_init + i] = wc_word(wc_ucode_tail[i], wc_data_be);
	return wc_dma_submit_sync(wc, wc->dmabuf_bus,
				  (n_init + ARRAY_SIZE(wc_ucode_tail)) * 4,
				  WC_TBUS_FIFO, 0);
}

/* Pass-through microcode: the tiny (17-unit) program that makes the Tomcat
 * geometry stage FORWARD raw command streams to the rasterizers. Loaded by
 * every vendor driver whenever the full ucode isn't active (Solaris
 * jfb_load_pt_ucode — called from attach/resume/reset/state-restore — and
 * RHEL3 WCDownloadPassThruMicrocode). Without it, DMA'd 2D packets die in
 * the geometry stage. The blob ships pre-framed ({0x13c00001,0} processor
 * select + 0xa0001011 + code); byte-identical in the s9 and s10 kernels
 * (extracted from /solaris9/jfb .data 0x128460, verified against
 * solaris10 kernel/jfb @0x28888). */
static void wc_ucode_load_pt(struct wildcat_device *wc)
{
	const struct firmware *fw;
	u32 *b = wc->dmabuf;
	u32 i;
	int ret;

	if (request_firmware(&fw, "wildcat/jfb_pt.ucode", wc->drm.dev)) {
		drm_info(&wc->drm,
			 "no wildcat/jfb_pt.ucode firmware — Tomcat stays down (2D console unaffected)\n");
		return;
	}
	if (fw->size < 12 || fw->size > WC_DMABUF_SIZE || (fw->size & 3)) {
		drm_err(&wc->drm, "jfb_pt.ucode: implausible size %zu\n",
			fw->size);
		goto out;
	}
	/* the blob ships with the {0x13c00001, 0} processor-select prefix,
	 * but every jfb_load_pt_ucode call site passes "no prefix" (attach,
	 * reset, pipe-config all: o1 = 0) — send from the frame word on */
	if (le32_to_cpup((__le32 *)fw->data) == 0x13c00001) {
		memcpy(b, fw->data + 8, fw->size - 8);
		ret = wc_dma_submit_sync(wc, wc->dmabuf_bus, fw->size - 8,
					 WC_TBUS_FIFO, 0);
	} else {
		memcpy(b, fw->data, fw->size);	/* LE file bytes, raw */
		ret = wc_dma_submit_sync(wc, wc->dmabuf_bus, fw->size,
					 WC_TBUS_FIFO, 0);
	}
	if (!ret) {
		for (i = 0; i < ARRAY_SIZE(wc_ucode_tail); i++)
			b[i] = wc_word(wc_ucode_tail[i], wc_data_be);
		ret = wc_dma_submit_sync(wc, wc->dmabuf_bus,
					 ARRAY_SIZE(wc_ucode_tail) * 4,
					 WC_TBUS_FIFO, 0);
	}
	if (ret)
		drm_err(&wc->drm, "pass-through ucode upload failed (%d)\n",
			ret);
	else
		drm_info(&wc->drm,
			 "Tomcat pass-through ucode loaded (%zu bytes)\n",
			 fw->size);
out:
	release_firmware(fw);
}

static void wc_ucode_load(struct wildcat_device *wc)
{
	const struct firmware *fw;
	const u8 *d, *init, *seg0 = NULL, *segc = NULL;
	u32 n_init, version, off, id, addr, units;
	u32 seg0_units = 0, seg0_addr = 0, segc_units = 0, segc_addr = 0;
	int ret;

	if (!wc->dma_ok || !param_ucode)
		return;
	if (param_ucode == 1) {
		wc_ucode_load_pt(wc);
		return;
	}
	if (request_firmware(&fw, "wildcat/jfb.ucode", wc->drm.dev)) {
		drm_info(&wc->drm,
			 "no wildcat/jfb.ucode firmware — Tomcat stays down (2D console unaffected)\n");
		return;
	}
	d = fw->data;
	if (fw->size < 8 + 16 || le32_to_cpup((__le32 *)d) != WC_TCAT_MAGIC)
		goto bad;
	n_init = le32_to_cpup((__le32 *)(d + 4));
	if (n_init > 0x400 || fw->size < 8 + n_init * 4 + 16)
		goto bad;
	init = d + 8;
	off = 8 + n_init * 4;
	if (le32_to_cpup((__le32 *)(d + off)) != WC_TCAT_MAGIC)
		goto bad;
	version = le32_to_cpup((__le32 *)(d + off + 12));
	off += 16;

	while (off + 16 <= fw->size) {
		id    = le32_to_cpup((__le32 *)(d + off));
		addr  = le32_to_cpup((__le32 *)(d + off + 8));
		units = le32_to_cpup((__le32 *)(d + off + 12));
		if (!units || units > 0xfff ||
		    off + 16 + units * 32 > fw->size)
			goto bad;
		if (id == 0x0) {
			seg0 = d + off + 16;
			seg0_units = units;
			seg0_addr = addr;
		} else if (id == 0xc) {
			segc = d + off + 16;
			segc_units = units;
			segc_addr = addr;
		}
		off += 16 + units * 32;
	}
	if (!seg0 || !segc)
		goto bad;

	ret = wc_ucode_send_segment(wc, seg0, seg0_units, seg0_addr, false,
				    init, n_init);
	if (!ret)
		ret = wc_ucode_send_segment(wc, segc, segc_units, segc_addr,
					    true, init, n_init);
	if (ret)
		drm_err(&wc->drm, "Tomcat ucode upload failed (%d)\n", ret);
	else
		drm_info(&wc->drm,
			 "Tomcat ucode v0x%x loaded: seg0 %u units @0x%x, seg0xc %u units @0x%x\n",
			 version, seg0_units, seg0_addr, segc_units,
			 segc_addr);
	release_firmware(fw);
	return;
bad:
	drm_err(&wc->drm, "wildcat/jfb.ucode: malformed TCAT container\n");
	release_firmware(fw);
}

static void wc_dma_init(struct wildcat_device *wc, struct pci_dev *pdev)
{
	unsigned long flags;
	u32 v;
	int ret;

	spin_lock_init(&wc->irq_lock);
	mutex_init(&wc->dma_mutex);
	init_completion(&wc->dma_done);
	init_waitqueue_head(&wc->ring_wq);

	if (!param_dma)
		return;
	if (!pdev->irq) {
		dev_warn(&pdev->dev, "no PCI IRQ, DMA disabled\n");
		return;
	}
	/* Enable PCI bus mastering — REQUIRED for the engine to read CBs and
	 * command buffers from host memory. Firmware/OBP happens to leave it
	 * on at cold boot (so a first load works without this), but the pcim
	 * teardown clears bus-master on rmmod and pcim_enable_device does not
	 * restore it, so a reloaded driver's DMA silently times out without
	 * this call. */
	pci_set_master(pdev);

	/* CB registers and CB words hold 32-bit bus addresses */
	ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
	if (ret) {
		dev_warn(&pdev->dev, "no 32-bit DMA (%d), DMA disabled\n", ret);
		return;
	}
	wc->cb = dmam_alloc_coherent(&pdev->dev, PAGE_SIZE, &wc->cb_bus,
				     GFP_KERNEL);
	wc->dmabuf = dmam_alloc_coherent(&pdev->dev, WC_DMABUF_SIZE,
					 &wc->dmabuf_bus, GFP_KERNEL);
	if (!wc->cb || !wc->dmabuf) {
		dev_warn(&pdev->dev, "DMA memory alloc failed, DMA disabled\n");
		return;
	}

	/* M11 scanout ring: WC_RING_SLOTS control blocks (one shared coherent
	 * page) + WC_RING_SLOTS payload bounces. Soft-fails: if the coherent
	 * allocations don't all succeed the ring stays off and DMA scanout
	 * uses the single-CB synchronous path (dma_ring=0 behaviour). */
	BUILD_BUG_ON(WC_RING_SLOTS * WC_CB_BYTES > PAGE_SIZE);
	BUILD_BUG_ON(WC_RING_SLOTS & WC_RING_MASK);	/* power of two */
	wc->cbring = dmam_alloc_coherent(&pdev->dev, PAGE_SIZE, &wc->cbring_bus,
					 GFP_KERNEL);
	if (wc->cbring) {
		int s;

		for (s = 0; s < WC_RING_SLOTS; s++) {
			wc->slot_buf[s] = dmam_alloc_coherent(&pdev->dev,
				WC_RING_SLOT_BYTES, &wc->slot_bus[s], GFP_KERNEL);
			if (!wc->slot_buf[s])
				break;
		}
		wc->ring_ok = (s == WC_RING_SLOTS);
	}
	if (!wc->ring_ok)
		dev_warn(&pdev->dev,
			 "DMA scanout ring alloc failed; per-strip sync fallback\n");

	ret = devm_request_irq(&pdev->dev, pdev->irq, wc_irq, IRQF_SHARED,
			       "wildcat", wc);
	if (ret) {
		dev_warn(&pdev->dev, "IRQ %u request failed (%d), DMA disabled\n",
			 pdev->irq, ret);
		return;
	}
	wc->irq_requested = true;

	/* ack anything stale, then arm exactly the DMA-completion pair */
	spin_lock_irqsave(&wc->irq_lock, flags);
	v = readl(wc->regs + WC_INTR_STATUS);
	writel(v & 0x00ffffff, wc->regs + WC_INTR_STATUS);
	writel(WC_INTR_EN(WC_INTR_DMA_GROUP), wc->regs + WC_INTR_STATUS);
	readl(wc->regs + WC_INTR_STATUS);
	spin_unlock_irqrestore(&wc->irq_lock, flags);

	wc->dma_ok = true;
	dev_info(&pdev->dev,
		 "DMA up: irq %u, CB @%08x, bounce %uK; scanout ring %s (%u x %uK)\n",
		 pdev->irq, (u32)wc->cb_bus, WC_DMABUF_SIZE / 1024,
		 wc->ring_ok ? "on" : "off (sync fallback)",
		 WC_RING_SLOTS, WC_RING_SLOT_BYTES / 1024);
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

	wc_ring_drain(wc);	/* finish any DMA to the old surface first */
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

	wc_ring_drain(wc);	/* let in-flight scanout DMAs finish before blank */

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
	/* A cursor-plane commit pulls the (unchanged) primary plane into the
	 * same atomic state. With no damage clips, drm_atomic_helper_damage_merged
	 * reports a FULL-frame update, so every mouse move would repaint the whole
	 * screen (pointer crawls at pixels/sec, the box goes unresponsive). Skip
	 * when the framebuffer is unchanged and this commit supplied no damage —
	 * i.e. the primary wasn't really updated. Real updates change the fb
	 * (flip) or carry damage clips (Xorg DirtyFB / fbcon), so they still flush. */
	if (state->fb == old_state->fb &&
	    drm_plane_get_damage_clips_count(state) == 0)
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

/* ======================= M12: hardware cursor plane ========================
 *
 * A 32x32 4bpp RAMDAC sprite (per findings/phase6_kms/phase6_hw_cursor.md,
 * RE'd from kernel WCDrmCursor@0x22c0a + DDX wccursor.c). Cursor motion writes
 * only CURSOR_POSITION — it touches ZERO framebuffer pixels, so it cannot leave
 * traces the way a software cursor composited into the scanned-out buffer does.
 * Registers are written under the running GSR (gsr_main, which already selects
 * both cougars); we never emit the vendor's broadcast 0x10f01ff (fatal-with-
 * FIFO on XVR-1200). Serialized against the scanout register path by irq_lock. */

/* Convert an ARGB8888 cursor image (host-native u32, like the scanout source)
 * into the 128-dword nibble sprite: alpha<0x80 -> 0 (transparent); else
 * luma>=384 -> 1 (fg), else -> 2 (bg). Column c,row r -> dword r*4+c/8,
 * nibble (c&7)*4 (see WCRealizeCursor). w,h clamped to 32. */
static void wc_cursor_build(u32 *shape, const void *src, unsigned int pitch,
			    unsigned int w, unsigned int h)
{
	unsigned int x, y;

	memset(shape, 0, WC_CURSOR_SHAPE_DWORDS * 4);
	w = min(w, (unsigned int)WC_CURSOR_SIZE);
	h = min(h, (unsigned int)WC_CURSOR_SIZE);
	for (y = 0; y < h; y++) {
		const u32 *row = (const u32 *)((const u8 *)src + (size_t)y * pitch);

		for (x = 0; x < w; x++) {
			u32 argb = row[x];		/* host-native 0xAARRGGBB */
			u32 nib;

			if ((argb >> 24) < 0x80)
				continue;		/* transparent -> nibble 0 */
			nib = (((argb >> 16) & 0xff) + ((argb >> 8) & 0xff) +
			       (argb & 0xff) >= 384) ? 1 : 2;
			shape[y * 4 + (x >> 3)] |= nib << ((x & 7) * 4);
		}
	}
}

/* All three write the display-block cursor registers; caller holds irq_lock. */
static void wc_cursor_load(struct wildcat_device *wc, const u32 *shape,
			   u32 fg, u32 bg)
{
	int i;

	writel(WC_CURSOR_ENABLE, wc->regs + WC_CG_CURSOR_CTRL);
	for (i = 0; i < WC_CURSOR_SHAPE_DWORDS; i++)
		writel(shape[i], wc->regs + WC_CG_CURSOR_SHAPE);
	writel(WC_CURSOR_PAL_RESET, wc->regs + WC_CG_CURSOR_PALETTE);
	writel(fg, wc->regs + WC_CG_CURSOR_PALETTE);
	writel(bg, wc->regs + WC_CG_CURSOR_PALETTE);
}

static void wc_cursor_move(struct wildcat_device *wc, int cx, int cy)
{
	u32 clipx = 0, clipy = 0;

	if (cx < 0) { clipx = min_t(int, -cx, WC_CURSOR_SIZE - 1); cx = 0; }
	if (cy < 0) { clipy = min_t(int, -cy, WC_CURSOR_SIZE - 1); cy = 0; }
	writel(WC_CURSOR_ENABLE | (clipy << 8) | clipx,
	       wc->regs + WC_CG_CURSOR_CTRL);
	writel((((u32)cy & 0xfff) << 16) | ((u32)cx & 0xfff),
	       wc->regs + WC_CG_CURSOR_POS);
}

static int wildcat_cursor_check(struct drm_plane *plane,
				struct drm_atomic_state *state)
{
	struct drm_plane_state *new =
		drm_atomic_get_new_plane_state(state, plane);
	struct drm_crtc_state *crtc_state;

	if (!new->fb || !new->crtc)
		return 0;
	crtc_state = drm_atomic_get_new_crtc_state(state, new->crtc);
	return drm_atomic_helper_check_plane_state(new, crtc_state,
			DRM_PLANE_NO_SCALING, DRM_PLANE_NO_SCALING,
			true, true);	/* can_position, can_update_disabled */
}

static void wildcat_cursor_update(struct drm_plane *plane,
				  struct drm_atomic_state *state)
{
	struct wildcat_device *wc = to_wildcat(plane->dev);
	struct drm_plane_state *new =
		drm_atomic_get_new_plane_state(state, plane);
	struct drm_plane_state *old =
		drm_atomic_get_old_plane_state(state, plane);
	struct drm_shadow_plane_state *shadow;
	unsigned long flags;

	if (!new->fb || !new->visible) {
		spin_lock_irqsave(&wc->irq_lock, flags);
		writel(WC_CURSOR_OFF, wc->regs + WC_CG_CURSOR_POS);
		spin_unlock_irqrestore(&wc->irq_lock, flags);
		return;
	}
	shadow = to_drm_shadow_plane_state(new);
	spin_lock_irqsave(&wc->irq_lock, flags);
	/* New image (fb identity changed) -> rebuild + reload the sprite RAM;
	 * a pure move keeps the shape and only rewrites CTRL/POSITION. */
	if (!old || old->fb != new->fb) {
		wc_cursor_build(wc->cursor_shape, shadow->data[0].vaddr,
				new->fb->pitches[0],
				new->fb->width, new->fb->height);
		wc_cursor_load(wc, wc->cursor_shape, 0x00ffffff, 0x00000000);
	}
	wc_cursor_move(wc, new->crtc_x, new->crtc_y);
	spin_unlock_irqrestore(&wc->irq_lock, flags);
}

static void wildcat_cursor_disable(struct drm_plane *plane,
				   struct drm_atomic_state *state)
{
	struct wildcat_device *wc = to_wildcat(plane->dev);
	unsigned long flags;

	spin_lock_irqsave(&wc->irq_lock, flags);
	writel(WC_CURSOR_OFF, wc->regs + WC_CG_CURSOR_POS);
	spin_unlock_irqrestore(&wc->irq_lock, flags);
}

/* Async plane update: a cursor MOVE (position only, same fb) applies in place
 * without a full blocking atomic commit + its commit-tail waits. Without this,
 * every mouse move is a synchronous commit and the pointer lags badly (X's
 * input thread blocks per move -> "system too slow"). Image changes (fb
 * differs) are rejected here so they take the regular sync path (which reloads
 * the shape RAM). */
static int wildcat_cursor_async_check(struct drm_plane *plane,
				      struct drm_atomic_state *state)
{
	struct drm_plane_state *new =
		drm_atomic_get_new_plane_state(state, plane);
	struct drm_plane_state *old = plane->state;
	struct drm_crtc_state *crtc_state;

	if (!new->crtc || !new->fb)
		return -EINVAL;
	/* This hook is position-only.  Shape, visibility or geometry changes need
	 * the regular atomic path so it can reload/disable the hardware sprite and
	 * replace the complete plane state coherently. */
	if (new->fb != old->fb || new->crtc != old->crtc ||
	    new->visible != old->visible ||
	    new->src_w != old->src_w || new->src_h != old->src_h ||
	    new->crtc_w != old->crtc_w || new->crtc_h != old->crtc_h)
		return -EINVAL;
	crtc_state = drm_atomic_get_existing_crtc_state(state, new->crtc);
	if (!crtc_state || !crtc_state->active)
		return -EINVAL;
	return drm_atomic_helper_check_plane_state(new, crtc_state,
			DRM_PLANE_NO_SCALING, DRM_PLANE_NO_SCALING, true, true);
}

static void wildcat_cursor_async_update(struct drm_plane *plane,
					struct drm_atomic_state *state)
{
	struct wildcat_device *wc = to_wildcat(plane->dev);
	struct drm_plane_state *new =
		drm_atomic_get_new_plane_state(state, plane);
	unsigned long flags;

	/* drm_atomic_helper_async_commit() does not swap plane states.  Its helper
	 * contract requires the driver to update the live state in place, including
	 * the cached src/dst rectangles, and swap fb ownership into the temporary
	 * state so cleanup drops the old reference. */
	plane->state->crtc_x = new->crtc_x;
	plane->state->crtc_y = new->crtc_y;
	plane->state->crtc_w = new->crtc_w;
	plane->state->crtc_h = new->crtc_h;
	plane->state->src_x = new->src_x;
	plane->state->src_y = new->src_y;
	plane->state->src_w = new->src_w;
	plane->state->src_h = new->src_h;
	plane->state->src = new->src;
	plane->state->dst = new->dst;
	plane->state->visible = new->visible;
	swap(plane->state->fb, new->fb);

	spin_lock_irqsave(&wc->irq_lock, flags);
	wc_cursor_move(wc, new->crtc_x, new->crtc_y);
	spin_unlock_irqrestore(&wc->irq_lock, flags);
}

static const struct drm_plane_helper_funcs wildcat_cursor_helper_funcs = {
	.atomic_check        = wildcat_cursor_check,
	.atomic_update       = wildcat_cursor_update,
	.atomic_disable      = wildcat_cursor_disable,
	.atomic_async_check  = wildcat_cursor_async_check,
	.atomic_async_update = wildcat_cursor_async_update,
	DRM_GEM_SHADOW_PLANE_HELPER_FUNCS,
};

static const struct drm_plane_funcs wildcat_cursor_plane_funcs = {
	.update_plane	= drm_atomic_helper_update_plane,
	.disable_plane	= drm_atomic_helper_disable_plane,
	.destroy	= drm_plane_cleanup,
	DRM_GEM_SHADOW_PLANE_FUNCS,
};

static const u32 wildcat_cursor_formats[] = {
	DRM_FORMAT_ARGB8888,
};

/* Advertise the LINEAR modifier so DRM_CAP_ADDFB2_MODIFIERS is set. wlroots
 * (labwc) only uses drmModeAddFB2WithModifiers; without an advertised modifier
 * it can't create a scanout framebuffer ("AddFB2WithModifiers: Operation not
 * supported") and falls back to headless. Our scanout is linear, so LINEAR is
 * honest and needs no format handling. Shared by the primary + cursor planes. */
static const u64 wildcat_modifiers[] = {
	DRM_FORMAT_MOD_LINEAR,
	DRM_FORMAT_MOD_INVALID,
};

/* Attach a HW cursor plane to the simple-pipe CRTC. Soft-fails to SW cursor. */
static void wildcat_cursor_init(struct wildcat_device *wc)
{
	struct drm_device *dev = &wc->drm;
	int ret;

	ret = drm_universal_plane_init(dev, &wc->cursor,
			drm_crtc_mask(&wc->pipe.crtc),
			&wildcat_cursor_plane_funcs, wildcat_cursor_formats,
			ARRAY_SIZE(wildcat_cursor_formats), wildcat_modifiers,
			DRM_PLANE_TYPE_CURSOR, "cursor");
	if (ret) {
		drm_warn(dev, "cursor plane init failed (%d); SW cursor\n", ret);
		return;
	}
	drm_plane_helper_add(&wc->cursor, &wildcat_cursor_helper_funcs);
	/* drm_simple_display_pipe_init created the CRTC with cursor=NULL, so the
	 * legacy cursor ioctl path (drm_mode_cursor_universal) can't find our
	 * plane. Link it explicitly (done before drm_dev_register, so nothing
	 * reads crtc->cursor yet). */
	wc->pipe.crtc.cursor = &wc->cursor;
	dev->mode_config.cursor_width  = WC_CURSOR_SIZE;
	dev->mode_config.cursor_height = WC_CURSOR_SIZE;
	drm_info(dev, "hardware cursor plane (%ux%u)\n",
		 WC_CURSOR_SIZE, WC_CURSOR_SIZE);
}

static const u32 wildcat_formats[] = {
	/* The shadow is consumed as CPU-native 0x00RRGGBB words.  This is
	 * XRGB8888 on little-endian and BGRX8888 ("BX24") on sparc64.  It must
	 * match quirk_addfb_prefer_host_byte_order below, which also makes fbdev
	 * and legacy AddFB select the host-order format.
	 *
	 * wlroots' pixman renderer still requests canonical XRGB8888 ("XR24")
	 * on big-endian hosts even though pixman stores native 0x00RRGGBB words.
	 * Advertise that compatibility alias as well; on little-endian the two
	 * macros are identical, so avoid placing the same format in the list
	 * twice. */
	DRM_FORMAT_HOST_XRGB8888,
#ifdef __BIG_ENDIAN
	DRM_FORMAT_XRGB8888,
#endif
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

/* DIRTYFB defines num_clips==0 as a full-frame update.  Preserve that
 * distinction by turning it into an explicit clip before the atomic helper:
 * wildcat_pipe_update deliberately skips an unchanged primary plane with no
 * clips because cursor-only commits pull that plane into the atomic state.
 * Passing a zero-clip DIRTYFB through unchanged made those two cases
 * indistinguishable and silently dropped Xorg updates (most visibly, partial
 * xterm glyphs). */
static int wildcat_fb_dirty(struct drm_framebuffer *fb,
			    struct drm_file *file_priv, unsigned int flags,
			    unsigned int color, struct drm_clip_rect *clips,
			    unsigned int num_clips)
{
	struct drm_clip_rect full;

	if (!num_clips) {
		full.x1 = 0;
		full.y1 = 0;
		full.x2 = fb->width;
		full.y2 = fb->height;
		clips = &full;
		num_clips = 1;
		drm_dbg_kms(fb->dev,
			    "zero-clip DIRTYFB promoted to full-frame damage\n");
	}
	return drm_atomic_helper_dirtyfb(fb, file_priv, flags, color,
					 clips, num_clips);
}

static const struct drm_framebuffer_funcs wildcat_fb_funcs = {
	.destroy	= drm_gem_fb_destroy,
	.create_handle	= drm_gem_fb_create_handle,
	.dirty		= wildcat_fb_dirty,
};

static struct drm_framebuffer *
wildcat_fb_create(struct drm_device *dev, struct drm_file *file,
		  const struct drm_mode_fb_cmd2 *mode_cmd)
{
	return drm_gem_fb_create_with_funcs(dev, file, mode_cmd,
					    &wildcat_fb_funcs);
}

static const struct drm_mode_config_funcs wildcat_mode_config_funcs = {
	.fb_create	= wildcat_fb_create,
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
	.minor			= 6,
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

	/* OpenBoot leaves PCI bus mastering enabled and a warm reboot does not
	 * reliably reset the Wildcat DMA block.  Kill any inherited command
	 * before allocating objects whose addresses a stale CB could corrupt.
	 * wc_dma_init() explicitly restores PCI MASTER when DMA is requested. */
	pci_clear_master(pdev);
	writel(0, wc->regs + WC_DMA_CTRL);
	writel(0, wc->regs + WC_DMA_NEXTCB);
	writel(0, wc->regs + WC_DMA_CURCB);
	writel(0, wc->regs + WC_DMA_STATUS1);
	readl(wc->regs + WC_DMA_CTRL);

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

	/* M10: IRQ + DMA engine (soft-fails into PIO-only mode) */
	wc_dma_init(wc, pdev);

	ret = drmm_mode_config_init(dev);
	if (ret)
		return ret;
	/* min_* bound FRAMEBUFFER dimensions, not modes (modes are pruned by
	 * max_*, the connector DMT list and wc_mode_check). Keep it small so the
	 * 32x32 hardware-cursor fb is accepted (min_width=320 rejected it). */
	dev->mode_config.min_width  = WC_CURSOR_SIZE;
	dev->mode_config.max_width  = 1920;
	dev->mode_config.min_height = WC_CURSOR_SIZE;
	dev->mode_config.max_height = 1200;
	dev->mode_config.preferred_depth = 24;	/* XRGB8888 fbdev */
	dev->mode_config.funcs = &wildcat_mode_config_funcs;
	/* DRM disables the ADDFB2 ioctl on big-endian by default ("addfb2 broken
	 * on bigendian"): fourcc codes are LE-defined but the fb is host order.
	 * wlroots (labwc) ONLY uses ADDFB2, so without this it can't create a
	 * scanout FB and falls back to headless. Opt in: our formats are already
	 * treated host-native (the scanout flush reads the source CPU-native and
	 * R/B-swabs, same as the working fbcon/Xorg legacy-AddFB path). */
	dev->mode_config.quirk_addfb_prefer_host_byte_order = true;

	drm_connector_helper_add(&wc->connector, &wildcat_conn_helper_funcs);
	ret = drm_connector_init(dev, &wc->connector, &wildcat_conn_funcs,
				 DRM_MODE_CONNECTOR_DVII);
	if (ret)
		return ret;

	ret = drm_simple_display_pipe_init(dev, &wc->pipe, &wildcat_pipe_funcs,
					   wildcat_formats,
					   ARRAY_SIZE(wildcat_formats),
					   wildcat_modifiers,
					   &wc->connector);
	if (ret)
		return ret;

	/* expose FB_DAMAGE_CLIPS so fbdev/clients send fine-grained damage
	 * (else every update reports full-frame and we repaint the whole screen) */
	drm_plane_enable_fb_damage_clips(&wc->pipe.plane);

	/* M12: hardware cursor plane — stops modesetting from compositing a SW
	 * cursor into the scanout buffer (the cursor-trace source). */
	wildcat_cursor_init(wc);

	drm_mode_config_reset(dev);

	ret = drm_dev_register(dev, 0);
	if (ret)
		return ret;

	drm_fbdev_shmem_setup(dev, 0);	/* preferred_depth (24) picks XRGB8888 */

	dev_info(&pdev->dev,
		 "wildcat KMS v0.9 (%s%s): %u cougar(s), clkgen*2 %u, vtg18 %d, GSR %08x/%08x/%08x%s\n",
		 wc->truecolor ? "truecolor XRGB8888, IMAGE0"
			       : "8bpp RGB332 overlay fallback",
		 wc->dma_ok ? ", DMA+IRQ" : ", PIO only",
		 wc->num_cougars, wc->clkgen_c2, wc->vtg_bit18,
		 wc->gsr_main, wc->gsr_load, wc->gsr_slave,
		 wc->truecolor ? "" : wc->heal ? ", buf1 via engine copy (heal)"
					       : ", buf1 via CPU mirror");

	/* Probe-time DMA self-tests (see param_dmatest). The FIFO test needs
	 * the initial fbdev modeset to have run (stride_px/buf0 valid) AND
	 * the Tomcat microcode (a DMA'd command stream dies in the ucode-less
	 * geometry stage — hw-observed), so ucode loads in between. */
	if (wc->dma_ok && param_dmatest >= 1)
		wc_dma_fence_test(wc);
	wc_ucode_load(wc);
	if (wc->dma_ok)
		wc_dma_warmup(wc);	/* absorb the first-image-write drop */
	if (wc->dma_ok && param_dmatest == 2)
		wc_dma_fifo_test(wc);
	if (wc->dma_ok && param_dmatest >= 3)
		wc_dma_image_test(wc);
	if (wc->dma_ok && param_dmatest >= 4)
		wc_dma_wide_test(wc);
	if (wc->dma_ok && param_dmabench > 0)
		wc_dma_bench(wc);
	return 0;
}

/* Stop every path that can touch host memory before devres releases the IRQ
 * and coherent CB/bounce allocations.  In particular, an empty software ring
 * is not sufficient: NEXTCB reaches zero before DMA_CTRL.BUSY necessarily
 * clears.  A stale bus master continuing after dmam_free_coherent() explains
 * the delayed, unrelated socket-filter/RCU crashes seen after old unloads. */
static void wc_dma_shutdown(struct wildcat_device *wc, struct pci_dev *pdev)
{
	unsigned long flags;
	u32 intr;
	bool sync_irq = wc->irq_requested;
	int i;

	WRITE_ONCE(wc->dma_stopping, true);

	/* Wait out any submitter which entered before dma_stopping, then keep the
	 * producer mutex until bus mastering is gone. */
	mutex_lock(&wc->dma_mutex);
	if (wc->dma_ok)
		wc_ring_drain(wc);

	/* Disable all interrupt enables and acknowledge every pending status bit,
	 * then stop the DMA controller. */
	spin_lock_irqsave(&wc->irq_lock, flags);
	intr = readl(wc->regs + WC_INTR_STATUS);
	writel(intr & 0x00ffffff, wc->regs + WC_INTR_STATUS);
	readl(wc->regs + WC_INTR_STATUS);
	writel(0, wc->regs + WC_DMA_CTRL);
	readl(wc->regs + WC_DMA_CTRL);
	spin_unlock_irqrestore(&wc->irq_lock, flags);

	for (i = 10000; i; i--) {
		if (!(readl(wc->regs + WC_DMA_CTRL) & WC_DMA_BUSY))
			break;
		udelay(1);
	}
	if (!i)
		drm_warn(&wc->drm,
			 "DMA still busy during shutdown; forcing PCI master off\n");

	/* This is the hard safety boundary: after clearing PCI MASTER the board
	 * cannot follow a stale CB into memory which devres is about to free. */
	pci_clear_master(pdev);

	spin_lock_irqsave(&wc->irq_lock, flags);
	writel(0, wc->regs + WC_DMA_NEXTCB);
	writel(0, wc->regs + WC_DMA_CURCB);
	writel(0, wc->regs + WC_DMA_STATUS1);
	readl(wc->regs + WC_DMA_CTRL);
	wc->ring_ok = false;
	wc->dma_ok = false;
	spin_unlock_irqrestore(&wc->irq_lock, flags);
	mutex_unlock(&wc->dma_mutex);

	/* The handler is devm-managed and is released after remove returns. Ensure
	 * no invocation which saw the old ring state is still running first. */
	if (sync_irq) {
		synchronize_irq(pdev->irq);
		wc->irq_requested = false;
	}
	dev_info(&pdev->dev, "DMA shutdown complete; PCI bus master disabled\n");
}

static void wildcat_pci_remove(struct pci_dev *pdev)
{
	struct drm_device *dev = pci_get_drvdata(pdev);
	struct wildcat_device *wc = to_wildcat(dev);

	WRITE_ONCE(wc->dma_stopping, true);
	drm_dev_unplug(dev);
	drm_atomic_helper_shutdown(dev);	/* pipe_disable drains the ring */
	wc_dma_shutdown(wc, pdev);
}

static void wildcat_pci_shutdown(struct pci_dev *pdev)
{
	struct drm_device *dev = pci_get_drvdata(pdev);
	struct wildcat_device *wc = to_wildcat(dev);

	WRITE_ONCE(wc->dma_stopping, true);
	drm_atomic_helper_shutdown(dev);
	wc_dma_shutdown(wc, pdev);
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
	.shutdown = wildcat_pci_shutdown,
};

module_pci_driver(wildcat_kms_pci_driver);

MODULE_AUTHOR("BogDan Vatra");
MODULE_DESCRIPTION("3DLabs Wildcat 4 / Sun XVR-1200 DRM/KMS driver");
MODULE_FIRMWARE("wildcat/jfb.ucode");
MODULE_FIRMWARE("wildcat/jfb_pt.ucode");
MODULE_LICENSE("GPL");
