// SPDX-License-Identifier: GPL-2.0
/*
 * wildcat — 3DLabs Wildcat 4 / Sun XVR-1200 framebuffer driver.
 *
 * Milestone 5 (v0.8): 32bpp truecolor scanout — EXPERIMENTAL, KNOWN BROKEN.
 * The RAMDAC's per-pixel mode index (0..3) selects one of four
 * COLOR_MODE_CTRL registers (0x809c..0x80a8). The OBP console programs
 * 8bpp-overlay modes (0x160400/0x160551/0x160792/0x160550). We tried
 * CMC=0x10000 (from the Linux DDX CGInitializeColorModes) on all four slots
 * to force 32bpp; it renders a multisample checkerboard, NOT a clean image:
 * 0x10000 is a MULTISAMPLE/jitter-resolve descriptor (shares no bits with the
 * real 0x160000-based mode descriptors), so it resolves each pixel from several
 * sample-buffer positions — some in unbacked stride padding → garbage.
 * The framebuffer aperture itself IS linear (stride 2048px, 1280 visible; the
 * 768px padding per line is unbacked and reads 0xffffffff). Plain truecolor
 * needs the per-window WID color-model descriptor (not yet reverse-engineered).
 * See findings/phase5_display/phase5_modeset.md §"M5 CORRECTION". bpp=32 is left
 * as a param for experiments only; DEFAULT IS 8bpp (the known-good linear path).
 *
 * Milestone 4 (v0.7): correct rendering for ALL clients (fbcon AND direct
 * mmap consumers like Xorg's fbdev DDX / Qt linuxfb) via fb_deferred_io.
 *
 * Why: the XVR-1200's 8bpp (and 32bpp) scanout has TWO full-screen buffers
 * and the RAMDAC selects buffer 0 or 1 per tile. A single-buffer write
 * therefore shows a checkerboard of live/stale tiles. Proven on hardware:
 *   - mirroring into both buffers (M2) → clean, but only for paths we control
 *     (fbcon); a raw mmap client still writes one buffer and checkerboards.
 *   - the native jfb mode-init (jfb_video_layout, RE'd) writes NO per-tile WID
 *     plane, and pointing FB8_ADDR1 at FB8_ADDR0 does NOT redirect scanout
 *     (tested: stale tiles remained). So the two buffers are inherent.
 * Solution: render into a system-RAM shadow; on flush, copy dirty regions to
 * BOTH VRAM buffers. Any client that writes the mmap'd shadow is covered.
 *
 * The JFB 2D command engine (M3) can't drive this path (it works VRAM, not the
 * RAM shadow), so its helpers are retained __maybe_unused for the future DRM
 * driver, which will own scanout and can use single-buffer + real accel.
 *
 * SAFETY: never under /lib/modules; no MODULE_DEVICE_TABLE (no autoload).
 */

#include <linux/module.h>
#include <linux/pci.h>
#include <linux/of.h>
#include <linux/fb.h>
#include <linux/delay.h>
#include <linux/vmalloc.h>

static int param_fn1;
module_param_named(fn1, param_fn1, int, 0444);
MODULE_PARM_DESC(fn1, "probe fn1 MMIO (2nd head; default 0)");

static int param_bpp = 8;
module_param_named(bpp, param_bpp, int, 0444);
MODULE_PARM_DESC(bpp, "framebuffer depth: 8 (default, works) or 32 (EXPERIMENTAL, broken: multisample garbage)");

/* Display-engine registers, offsets within the register BAR (fn0 = BAR1). */
#define WC_JFB_ENGINE	0x6000	/* Cougar/JFB 2D command FIFO (PIO) */
#define WC_STATUS	0x8044
#define WC_STATUS_DONE	0x00000004
#define WC_RESOLUTION	0x8070	/* (h-1)<<16 | (w-1) */
#define WC_CONFIG	0x8074	/* bits 23:16 = log2(stride in px) */
#define WC_FB32_ADDR0	0x8078
#define WC_FB32_ADDR1	0x807c
#define WC_FB8_ADDR0	0x8080
#define WC_FB8_ADDR1	0x8084
#define WC_DPMS_STATE	0x80e4
#define WC_CMAP_INDEX	0x80bc
#define WC_CMAP_DATA	0x80c0
#define WC_COLOR_MODE0	0x809c	/* per-pixel-index color mode table, 4 entries */
#define WC_CMC_IMAGE32	0x00010000	/* mode: scan 32bpp IMAGE buffer pair */
#define WC_MISR		0x80c8	/* frame signature: write 0 arms, bit31 valid */
#define WC_STATUS_VRT_EN	0x00010000	/* CSR: vblank flag enable */
#define WC_STATUS_VRT_PEND	0x01000000	/* CSR: vblank pending (w1c) */
#define WC_STATUS_KEEP		0x007f000b	/* CSR: bits preserved on write */

/* Ternary ROP codes (engine helpers, reserved for the DRM driver). */
#define WC_ROP_CLEAR	0x00000000
#define WC_ROP_COPY	0x00330000
#define WC_ROP_SET	0x00ff0000
#define WC_BLT_BACKWARDS_Y	(0x08 | 0x02)
#define WC_BLT_BACKWARDS_X	(0x04 | 0x01)
#define WC_COORDS(x, y)	(((y) << 16) | ((x) & 0xffff))

struct wildcat_par {
	struct pci_dev *pdev;
	void __iomem *regs;		/* BAR1 register block */
	void __iomem *fb;		/* BAR0 aperture */
	u32 buf0, buf1;			/* byte offsets of the scanout buffer pair */
	u32 fb_size;			/* one screen: line * height */
	u32 line;
	bool truecolor;			/* 32bpp IMAGE mode (else 8bpp overlay) */
	u32 saved_cmc[4];		/* OBP color modes, restored on unload */
	u8 *shadow;			/* system-RAM render target (screen_buffer) */
	struct fb_deferred_io defio;
	spinlock_t lock;
	u32 pseudo_palette[16];
};

/* Write the four COLOR_MODE_CTRL registers inside a vblank window if one can
 * be had (arm CSR bit16 -> poll bit24 -> ack+disarm); the DDX writes them
 * immediately, so a timeout only costs a one-frame glitch. */
static void wildcat_cmc_write(struct wildcat_par *par, const u32 *vals)
{
	u32 csr = readl(par->regs + WC_STATUS);
	int i;

	writel((csr & WC_STATUS_KEEP) | WC_STATUS_VRT_EN | WC_STATUS_VRT_PEND,
	       par->regs + WC_STATUS);
	for (i = 0; i < 40000; i++) {
		if (readl(par->regs + WC_STATUS) & WC_STATUS_VRT_PEND)
			break;
		udelay(1);
	}
	for (i = 0; i < 4; i++)
		writel(vals[i], par->regs + WC_COLOR_MODE0 + 4 * i);
	csr = readl(par->regs + WC_STATUS);
	writel((csr & (WC_STATUS_KEEP & ~WC_STATUS_VRT_EN)) | WC_STATUS_VRT_PEND,
	       par->regs + WC_STATUS);
	(void)readl(par->regs + WC_STATUS);
}

/* ---- CLUT (hardware register writes) -------------------------------------- */

static void wildcat_clut_write(struct wildcat_par *par, int index, u32 val)
{
	unsigned long flags;

	spin_lock_irqsave(&par->lock, flags);
	writel(index, par->regs + WC_CMAP_INDEX);
	writel(val, par->regs + WC_CMAP_DATA);
	spin_unlock_irqrestore(&par->lock, flags);
}

static int wildcat_setcolreg(unsigned regno, unsigned red, unsigned green,
			     unsigned blue, unsigned transp, struct fb_info *info)
{
	struct wildcat_par *par = info->par;
	u32 value;

	if (regno >= 256)
		return 1;
	if (par->truecolor) {
		/* shadow pixels are native u32 XRGB (r16/g8/b0); the flush
		 * writel()s them little-endian into the aperture */
		if (regno < 16)
			par->pseudo_palette[regno] = ((red >> 8) << 16) |
				((green >> 8) << 8) | (blue >> 8);
		return 0;	/* leave the console CLUT alone */
	}

	/* 10 bits/channel, B:G:R packed (matches e3d) */
	value = ((blue >> 6) << 20) | ((green >> 6) << 10) | (red >> 6);
	wildcat_clut_write(par, regno, value);
	return 0;
}

/* ---- deferred I/O: shadow -> both VRAM buffers --------------------------- */

/* 32bpp: the aperture wants little-endian dwords; writel is an LE store on
 * sparc64, so this is a plain copy loop with no explicit swabbing. */
static void wc_copy_le32(void __iomem *dst, const u8 *src, size_t len)
{
	const u32 *s = (const u32 *)src;
	u32 __iomem *d = dst;

	for (len /= 4; len; len--)
		writel(*s++, d++);
}

static void wc_flush_range(struct fb_info *info, off_t off, size_t len)
{
	struct wildcat_par *par = info->par;

	if (par->truecolor) {
		len += off & 3;		/* widen to whole pixels */
		off &= ~3;
		len = ALIGN(len, 4);
	}
	if (off >= par->fb_size)
		return;
	if (off + len > par->fb_size)
		len = par->fb_size - off;

	/* one write per physical buffer; whichever the RAMDAC picks per tile,
	 * both hold identical pixels, so there is never a stale/checkerboard tile */
	if (par->truecolor) {
		wc_copy_le32(par->fb + par->buf0 + off, par->shadow + off, len);
		wc_copy_le32(par->fb + par->buf1 + off, par->shadow + off, len);
	} else {
		memcpy_toio(par->fb + par->buf0 + off, par->shadow + off, len);
		memcpy_toio(par->fb + par->buf1 + off, par->shadow + off, len);
	}
}

/* fb_write / fbcon draw ops route here (via the GEN'd wrappers below). */
static void wildcat_damage_range(struct fb_info *info, off_t off, size_t len)
{
	wc_flush_range(info, off, len);
}

static void wildcat_damage_area(struct fb_info *info, u32 x, u32 y,
				u32 width, u32 height)
{
	struct wildcat_par *par = info->par;

	/* flush the full rows spanned by the rectangle (simple + correct) */
	wc_flush_range(info, (off_t)y * par->line, (size_t)height * par->line);
}

FB_GEN_DEFAULT_DEFERRED_SYSMEM_OPS(wildcat,
				   wildcat_damage_range, wildcat_damage_area)

/* mmap dirty-page writeback (Xorg/Qt path). */
static void wildcat_deferred_io(struct fb_info *info, struct list_head *pagereflist)
{
	struct fb_deferred_io_pageref *pageref;

	list_for_each_entry(pageref, pagereflist, list)
		wc_flush_range(info, pageref->offset, PAGE_SIZE);
}

static const struct fb_ops wildcat_fbops = {
	.owner		= THIS_MODULE,
	FB_DEFAULT_DEFERRED_OPS(wildcat),
	.fb_setcolreg	= wildcat_setcolreg,
};

/* ---- JFB 2D command engine (retained for the future DRM driver) ---------- */

static __maybe_unused int wc_rop_wait(struct wildcat_par *par)
{
	int i;

	for (i = 1000000; i != 0; i--) {
		if (readl(par->regs + WC_STATUS) & WC_STATUS_DONE)
			break;
		udelay(1);
	}
	return i;
}

static __maybe_unused void wc_rop_jfb(struct wildcat_par *par, int sx, int sy,
				      int dx, int dy, int w, int h,
				      u32 rop, u32 planemask)
{
	const u32 spr = 0x54ff0303, splr = 0x5c0000ff;
	void __iomem *reg = par->regs + WC_JFB_ENGINE;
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

/* ---- setup --------------------------------------------------------------- */

static int wildcat_init_fb(struct pci_dev *pdev, void __iomem *regs)
{
	struct fb_info *info;
	struct wildcat_par *par;
	bool truecolor = param_bpp != 8;
	u32 res = readl(regs + WC_RESOLUTION);
	u32 cfg = readl(regs + WC_CONFIG);
	u32 barlow = (u32)(pci_resource_start(pdev, 0) & 0xffffffff);
	u32 width = (res & 0xffff) + 1;
	u32 height = (res >> 16) + 1;
	u32 stride_px = 1u << ((cfg >> 16) & 0xff);
	u32 line = truecolor ? stride_px * 4 : stride_px;
	u32 fb_size = line * height;
	u32 buf0, buf1;
	int err, i;

	if (!width || !height || width > 4096 || height > 4096) {
		dev_err(&pdev->dev, "implausible geometry %ux%u\n", width, height);
		return -EINVAL;
	}

	if (truecolor) {
		buf0 = readl(regs + WC_FB32_ADDR0) - barlow;
		buf1 = readl(regs + WC_FB32_ADDR1) - barlow;
	} else {
		buf0 = readl(regs + WC_FB8_ADDR0) - barlow;
		buf1 = readl(regs + WC_FB8_ADDR1) - barlow;
	}

	info = framebuffer_alloc(sizeof(*par), &pdev->dev);
	if (!info)
		return -ENOMEM;
	par = info->par;
	par->pdev = pdev;
	par->regs = regs;
	par->truecolor = truecolor;
	par->buf0 = buf0;
	par->buf1 = buf1;
	par->fb_size = fb_size;
	par->line = line;
	spin_lock_init(&par->lock);

	par->fb = pcim_iomap(pdev, 0, 0);	/* whole BAR0; managed */
	if (!par->fb) {
		err = -ENOMEM;
		goto err_release;
	}

	par->shadow = vzalloc(fb_size);
	if (!par->shadow) {
		err = -ENOMEM;
		goto err_release;
	}

	/* wipe stale content from both physical buffers up front */
	memset_io(par->fb + buf0, 0, fb_size);
	memset_io(par->fb + buf1, 0, fb_size);

	info->screen_buffer = par->shadow;
	info->screen_size = fb_size;
	info->fbops = &wildcat_fbops;
	info->pseudo_palette = par->pseudo_palette;
	info->flags = FBINFO_VIRTFB;

	par->defio.delay = max_t(unsigned long, HZ / 30, 1);
	par->defio.deferred_io = wildcat_deferred_io;
	info->fbdefio = &par->defio;

	strscpy(info->fix.id, "wildcat", sizeof(info->fix.id));
	info->fix.smem_len = fb_size;
	info->fix.type = FB_TYPE_PACKED_PIXELS;
	info->fix.visual = truecolor ? FB_VISUAL_TRUECOLOR : FB_VISUAL_PSEUDOCOLOR;
	info->fix.line_length = line;

	info->var.xres = width;
	info->var.yres = height;
	info->var.xres_virtual = width;
	info->var.yres_virtual = height;
	info->var.bits_per_pixel = truecolor ? 32 : 8;
	info->var.activate = FB_ACTIVATE_NOW;
	if (truecolor) {
		info->var.red.offset = 16;
		info->var.green.offset = 8;
		info->var.blue.offset = 0;
	}
	info->var.red.length = 8;
	info->var.green.length = 8;
	info->var.blue.length = 8;

	if (fb_alloc_cmap(&info->cmap, 256, 0)) {
		err = -ENOMEM;
		goto err_release;
	}

	fb_deferred_io_init(info);

	err = register_framebuffer(info);
	if (err < 0) {
		dev_err(&pdev->dev, "register_framebuffer failed: %d\n", err);
		goto err_defio;
	}

	if (truecolor) {
		const u32 image32[4] = { WC_CMC_IMAGE32, WC_CMC_IMAGE32,
					 WC_CMC_IMAGE32, WC_CMC_IMAGE32 };

		for (i = 0; i < 4; i++)
			par->saved_cmc[i] =
				readl(regs + WC_COLOR_MODE0 + 4 * i);
		wildcat_cmc_write(par, image32);
	}

	pci_set_drvdata(pdev, info);
	dev_info(&pdev->dev,
		 "fb%d: wildcat %ux%u-%ubpp line=%u, deferred-io mirror to buffers +0x%x/+0x%x\n",
		 info->node, width, height, info->var.bits_per_pixel, line,
		 buf0, buf1);
	return 0;

err_defio:
	fb_deferred_io_cleanup(info);
	fb_dealloc_cmap(&info->cmap);
err_release:
	if (par->shadow)
		vfree(par->shadow);
	framebuffer_release(info);
	return err;
}

static int wildcat_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	unsigned int fn = PCI_FUNC(pdev->devfn);
	void __iomem *regs;
	int err;

	dev_info(&pdev->dev, "Wildcat 4 fn%u, subsys %04x:%04x, OF %pOF\n",
		 fn, pdev->subsystem_vendor, pdev->subsystem_device,
		 pdev->dev.of_node);

	if (fn != 0 && !param_fn1) {
		dev_info(&pdev->dev, "fn%u: skipped (load fn1=1 to probe)\n", fn);
		return -ENODEV;
	}

	err = pcim_enable_device(pdev);
	if (err)
		return err;

	regs = pcim_iomap(pdev, 1, 0);	/* fn0 register BAR */
	if (!regs)
		return -ENOMEM;

	if (fn != 0) {
		dev_info(&pdev->dev, "fn1 MMIO head: 0x%08x\n", readl(regs));
		return 0;
	}

	return wildcat_init_fb(pdev, regs);
}

static void wildcat_remove(struct pci_dev *pdev)
{
	struct fb_info *info = pci_get_drvdata(pdev);
	struct wildcat_par *par;

	if (info) {
		par = info->par;
		unregister_framebuffer(info);
		if (par->truecolor)	/* bring the 8bpp OBP console back */
			wildcat_cmc_write(par, par->saved_cmc);
		fb_deferred_io_cleanup(info);
		fb_dealloc_cmap(&info->cmap);
		vfree(par->shadow);
		framebuffer_release(info);
	}
	dev_info(&pdev->dev, "wildcat unbound\n");
}

static const struct pci_device_id wildcat_ids[] = {
	{ PCI_DEVICE(0x3d3d, 0x07a2) },	/* Wildcat-5110 silicon (XVR-1200/-600) */
	{ }
};
/* No MODULE_DEVICE_TABLE on purpose: no modalias -> udev cannot autoload. */

static struct pci_driver wildcat_pci_driver = {
	.name     = "wildcat",
	.id_table = wildcat_ids,
	.probe    = wildcat_probe,
	.remove   = wildcat_remove,
};

module_pci_driver(wildcat_pci_driver);

MODULE_AUTHOR("BogDan Vatra");
MODULE_DESCRIPTION("3DLabs Wildcat 4 / Sun XVR-1200 framebuffer driver");
MODULE_LICENSE("GPL");
