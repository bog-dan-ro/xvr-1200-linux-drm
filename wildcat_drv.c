// SPDX-License-Identifier: GPL-2.0
/*
 * wildcat — 3DLabs Wildcat 4 / Sun XVR-1200 framebuffer driver.
 *
 * v0.9: restored the M3 hardware 2D acceleration for the 8bpp console
 * (accel=1, DEFAULT) — engine fillrect/copyarea (one op updates both WID
 * buffers) + soft dual-buffer imageblit, drawing straight into VRAM with no
 * shadow. Fast console again. In this mode a RAW mmap client writes only
 * buffer 0 and checkerboards; use accel=0 for the deferred-io shadow path
 * (v0.7, correct for every client but slow). The real fast+correct path is
 * the M6 DRM/KMS driver (wildcat_kms.ko), which scans out via the engine.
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

#include "wildcat_regs.h"

static int param_fn1;
module_param_named(fn1, param_fn1, int, 0444);
MODULE_PARM_DESC(fn1, "probe fn1 MMIO (2nd head; default 0)");

static int param_bpp = 8;
module_param_named(bpp, param_bpp, int, 0444);
MODULE_PARM_DESC(bpp, "framebuffer depth: 8 (default, works) or 32 (EXPERIMENTAL, broken: multisample garbage)");

static int param_accel = 1;
module_param_named(accel, param_accel, int, 0444);
MODULE_PARM_DESC(accel, "8bpp only: 1=hardware 2D console (fast, default; raw mmap checkerboards), 0=deferred-io shadow (correct for all clients, slow)");

/* Register map, ROP codes, JFB 2D engine helper and CLUT/layout helpers are
 * shared with the KMS driver in wildcat_regs.h. */

struct wildcat_par {
	struct pci_dev *pdev;
	void __iomem *regs;		/* BAR1 register block */
	void __iomem *fb;		/* BAR0 aperture */
	u32 buf0, buf1;			/* byte offsets of the scanout buffer pair */
	u32 fb_size;			/* one screen: line * height */
	u32 line;
	bool truecolor;			/* 32bpp IMAGE mode (else 8bpp overlay) */
	bool accel;			/* 8bpp: hardware 2D console, no shadow */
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
	wc_clut_write(par->regs, index, val);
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
	value = wc_clut_pack(red >> 6, green >> 6, blue >> 6);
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

/* ---- accelerated 8bpp console (accel=1) ---------------------------------- */
/* JFB 2D engine helpers wc_rop_wait()/wc_rop_jfb() live in wildcat_regs.h. */

/* One engine ROP updates BOTH WID buffers, so fills/copies are a single call.
 * imageblit (glyph data) has no engine path here, so it is mirrored into both
 * buffers by hand via cfb_imageblit (screen_base swap, as e3d does). fbcon is
 * serialised under console_lock, so the temporary screen_base swap is safe. */

static void wildcat_accel_fillrect(struct fb_info *info,
				   const struct fb_fillrect *rect)
{
	struct wildcat_par *par = info->par;

	/* cursor invert (ROP_XOR) can't use the clear+set trick — soft it */
	if (rect->rop == ROP_XOR || !wc_rop_wait(par->regs)) {
		char __iomem *b = info->screen_base;

		cfb_fillrect(info, rect);
		info->screen_base = b + (par->buf1 - par->buf0);
		cfb_fillrect(info, rect);
		info->screen_base = b;
		return;
	}
	/* solid fill = clear all 8 planes, then set the planes in the colour */
	wc_rop_jfb(par->regs, rect->dx, rect->dy, rect->dx, rect->dy,
		   rect->width, rect->height, WC_ROP_CLEAR, 0xff);
	wc_rop_wait(par->regs);
	if (rect->color & 0xff) {
		wc_rop_jfb(par->regs, rect->dx, rect->dy, rect->dx, rect->dy,
			   rect->width, rect->height, WC_ROP_SET,
			   rect->color & 0xff);
		wc_rop_wait(par->regs);
	}
}

static void wildcat_accel_copyarea(struct fb_info *info,
				   const struct fb_copyarea *area)
{
	struct wildcat_par *par = info->par;

	if (!wc_rop_wait(par->regs)) {
		char __iomem *b = info->screen_base;

		cfb_copyarea(info, area);
		info->screen_base = b + (par->buf1 - par->buf0);
		cfb_copyarea(info, area);
		info->screen_base = b;
		return;
	}
	wc_rop_jfb(par->regs, area->sx, area->sy, area->dx, area->dy,
		   area->width, area->height, WC_ROP_COPY, 0xff);
	wc_rop_wait(par->regs);
}

static void wildcat_accel_imageblit(struct fb_info *info,
				    const struct fb_image *image)
{
	struct wildcat_par *par = info->par;
	char __iomem *b = info->screen_base;

	cfb_imageblit(info, image);
	info->screen_base = b + (par->buf1 - par->buf0);
	cfb_imageblit(info, image);
	info->screen_base = b;
}

static const struct fb_ops wildcat_fbops_accel = {
	.owner		= THIS_MODULE,
	__FB_DEFAULT_IOMEM_OPS_RDWR,
	.fb_setcolreg	= wildcat_setcolreg,
	.fb_fillrect	= wildcat_accel_fillrect,
	.fb_copyarea	= wildcat_accel_copyarea,
	.fb_imageblit	= wildcat_accel_imageblit,
	__FB_DEFAULT_IOMEM_OPS_MMAP,
};

/* ---- setup --------------------------------------------------------------- */

static int wildcat_init_fb(struct pci_dev *pdev, void __iomem *regs)
{
	struct fb_info *info;
	struct wildcat_par *par;
	bool truecolor = param_bpp != 8;
	bool accel = param_accel && !truecolor;
	u32 barlow = (u32)(pci_resource_start(pdev, 0) & 0xffffffff);
	struct wc_layout lay;
	u32 width, height, stride_px, line, fb_size, buf0, buf1;
	int err, i;

	wc_read_layout_8bpp(regs, barlow, &lay);
	width = lay.width;
	height = lay.height;
	stride_px = lay.stride_px;
	line = truecolor ? stride_px * 4 : stride_px;
	fb_size = line * height;

	if (!width || !height || width > 4096 || height > 4096) {
		dev_err(&pdev->dev, "implausible geometry %ux%u\n", width, height);
		return -EINVAL;
	}

	if (truecolor) {
		buf0 = readl(regs + WC_FB32_ADDR0) - barlow;
		buf1 = readl(regs + WC_FB32_ADDR1) - barlow;
	} else {
		buf0 = lay.buf0;
		buf1 = lay.buf1;
	}

	info = framebuffer_alloc(sizeof(*par), &pdev->dev);
	if (!info)
		return -ENOMEM;
	par = info->par;
	par->pdev = pdev;
	par->regs = regs;
	par->truecolor = truecolor;
	par->accel = accel;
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

	/* wipe stale content from both physical buffers up front */
	memset_io(par->fb + buf0, 0, fb_size);
	memset_io(par->fb + buf1, 0, fb_size);

	info->pseudo_palette = par->pseudo_palette;
	info->screen_size = fb_size;

	if (accel) {
		/* fast console: draw straight into VRAM buffer 0. fillrect and
		 * copyarea go through the JFB 2D engine (one op updates BOTH
		 * WID buffers); imageblit is soft dual-buffer. No shadow, so a
		 * raw mmap client writes only buffer 0 and will checkerboard. */
		info->screen_base = par->fb + buf0;
		info->fbops = &wildcat_fbops_accel;
		info->flags = FBINFO_HWACCEL_COPYAREA | FBINFO_HWACCEL_FILLRECT;
		info->fix.smem_start = pci_resource_start(pdev, 0) + buf0;
	} else {
		/* correct for every client: render into a RAM shadow, deferred
		 * I/O mirrors dirty rows into both VRAM buffers. Slow console. */
		par->shadow = vzalloc(fb_size);
		if (!par->shadow) {
			err = -ENOMEM;
			goto err_release;
		}
		info->screen_buffer = par->shadow;
		info->fbops = &wildcat_fbops;
		info->flags = FBINFO_VIRTFB;
		par->defio.delay = max_t(unsigned long, HZ / 30, 1);
		par->defio.deferred_io = wildcat_deferred_io;
		info->fbdefio = &par->defio;
	}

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

	if (!accel)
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
		 "fb%d: wildcat %ux%u-%ubpp line=%u %s, buffers +0x%x/+0x%x\n",
		 info->node, width, height, info->var.bits_per_pixel, line,
		 accel ? "hw-2D-accel" : "deferred-io mirror", buf0, buf1);
	return 0;

err_defio:
	if (info->fbdefio)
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
		if (!par->accel) {
			fb_deferred_io_cleanup(info);
			vfree(par->shadow);
		}
		fb_dealloc_cmap(&info->cmap);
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
