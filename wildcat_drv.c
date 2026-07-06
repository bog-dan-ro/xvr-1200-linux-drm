// SPDX-License-Identifier: GPL-2.0
/*
 * wildcat — 3DLabs Wildcat 4 / Sun XVR-1200 framebuffer driver.
 *
 * Milestone 2 (v0.4): register a real fbdev so the Linux text console runs
 * on the XVR-1200 through OUR code. Uses the display mode OBP already set
 * (no mode setting yet) — reads geometry live from the display registers.
 *
 * This adds our first REGISTER WRITES, via the gentlest path: the CLUT
 * (WC_CMAP_INDEX/DATA). No timing/PLL/engine registers are touched.
 *
 * 8bpp has two framebuffer buffers with a per-pixel WID attribute choosing
 * which the RAMDAC scans out (davem's e3d "XXX" note). We therefore render
 * every console op into BOTH buffers, exactly like e3d.
 *
 * Diagnostic module params (off by default; fbdev registers regardless):
 *   dump=1  re-dump the display registers to the kernel log
 *   fn1=1   probe fn1 MMIO (2nd head; needs its own pci_enable first — gated)
 *
 * SAFETY: never under /lib/modules; no MODULE_DEVICE_TABLE (no autoload).
 */

#include <linux/module.h>
#include <linux/pci.h>
#include <linux/of.h>
#include <linux/fb.h>
#include <linux/delay.h>
#include <linux/aperture.h>

static int param_dump;
module_param_named(dump, param_dump, int, 0444);
MODULE_PARM_DESC(dump, "dump display registers to the log (default 0)");

static int param_fn1;
module_param_named(fn1, param_fn1, int, 0444);
MODULE_PARM_DESC(fn1, "probe fn1 MMIO (2nd head; default 0)");

static int param_accel = 1;
module_param_named(accel, param_accel, int, 0444);
MODULE_PARM_DESC(accel, "use the JFB 2D engine for fill/copy (default 1)");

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

/* Ternary ROP codes, in the <<16 field the engine expects. */
#define WC_ROP_CLEAR	0x00000000
#define WC_ROP_COPY	0x00330000
#define WC_ROP_XOR	0x00cc0000
#define WC_ROP_SET	0x00ff0000

/* Blit direction flags OR'd into the primitive descriptor. */
#define WC_BLT_BACKWARDS_Y	(0x08 | 0x02)
#define WC_BLT_BACKWARDS_X	(0x04 | 0x01)

#define WC_COORDS(x, y)	(((y) << 16) | ((x) & 0xffff))

struct wildcat_par {
	struct pci_dev *pdev;
	void __iomem *regs;		/* BAR1 register block */
	void __iomem *fb;		/* ioremap covering both 8bpp buffers */
	unsigned long fb_phys;
	unsigned long buf_diff;		/* bytes between 8bpp buffer 0 and 1 */
	bool accel;
	spinlock_t lock;
	u32 pseudo_palette[16];
};

/*
 * JFB 2D command engine (Cougar) — PIO command stream pushed word-by-word to
 * the FIFO at WC_JFB_ENGINE. Opcodes/framing proven three ways: our phase-3
 * opcode table, NetBSD wcfb_rop_jfb, and OpenBSD ifb. The engine operates on
 * the LOGICAL framebuffer and is WID-aware, so a single hardware op updates
 * both 8bpp buffers correctly — no checkerboard, no 2x mirroring.
 */
static int wc_rop_wait(struct wildcat_par *par)
{
	int i;

	for (i = 1000000; i != 0; i--) {
		if (readl(par->regs + WC_STATUS) & WC_STATUS_DONE)
			break;
		udelay(1);
	}
	return i;	/* 0 == timed out */
}

static void wc_push(struct wildcat_par *par, u32 v)
{
	writel(v, par->regs + WC_JFB_ENGINE);
}

/* One rectangle op: fill (sx==dx,sy==dy) or screen-to-screen copy. */
static void wc_rop_jfb(struct wildcat_par *par, int sx, int sy, int dx, int dy,
		       int w, int h, u32 rop, u32 planemask)
{
	/* defaults for the pixel-source / pixel-source-lookup routing words;
	 * proven-sane values from NetBSD (would otherwise come from dev-comm) */
	const u32 spr = 0x54ff0303, splr = 0x5c0000ff;
	int dir = 0;

	/* direction only matters for overlapping screen->screen copies */
	if (sy < dy) {
		sy += h - 1;
		dy += h;
		dir |= WC_BLT_BACKWARDS_Y;
	}
	if (sx < dx) {
		sx += w - 1;
		dx += w;
		dir |= WC_BLT_BACKWARDS_X;
	}

	/* packet framing */
	wc_push(par, 0x00400016);
	wc_push(par, 0x5b000002);
	wc_push(par, 0x5a000000);
	wc_push(par, spr);
	wc_push(par, splr);

	/* rop_common: engine setup + ROP + planemask + primitive descriptor */
	wc_push(par, 0x61000001);
	wc_push(par, 0);
	wc_push(par, 0x6301c080);
	wc_push(par, 0x80000000);
	wc_push(par, rop);
	wc_push(par, planemask);
	wc_push(par, 0);
	wc_push(par, 0x64000303);
	wc_push(par, WC_COORDS(0, 0));
	wc_push(par, 0);
	wc_push(par, 0x00030000);
	wc_push(par, 0x2200010d);
	wc_push(par, 0x33f01000 | dir);
	wc_push(par, WC_COORDS(dx, dy));
	wc_push(par, WC_COORDS(w, h));
	wc_push(par, WC_COORDS(sx, sy));

	/* end framing */
	wc_push(par, 0x5a000001);
	wc_push(par, 0x5b000001);
}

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

	/* pseudo_palette for the rare TRUECOLOR path (unused at 8bpp) */
	if (info->fix.visual == FB_VISUAL_TRUECOLOR && regno < 16)
		par->pseudo_palette[regno] =
			((red >> 8) << 8) | ((green >> 8) << 16) | ((blue >> 8) << 24);

	/* hardware CLUT: 10 bits per channel, B:G:R packed (matches e3d) */
	value = ((blue >> 6) << 20) | ((green >> 6) << 10) | (red >> 6);
	wildcat_clut_write(par, regno, value);
	return 0;
}

/* Render every console op into both 8bpp buffers (WID picks one per pixel). */
static void wildcat_fillrect(struct fb_info *info, const struct fb_fillrect *r)
{
	struct wildcat_par *par = info->par;
	unsigned long flags;

	if (par->accel && r->rop == ROP_COPY) {
		u32 color = r->color & 0xff;

		spin_lock_irqsave(&par->lock, flags);
		wc_rop_wait(par);
		/* clear all planes, then set the planes present in `color` */
		wc_rop_jfb(par, r->dx, r->dy, r->dx, r->dy, r->width, r->height,
			   WC_ROP_CLEAR, 0xff);
		if (color) {
			wc_rop_wait(par);
			wc_rop_jfb(par, r->dx, r->dy, r->dx, r->dy,
				   r->width, r->height, WC_ROP_SET, color);
		}
		spin_unlock_irqrestore(&par->lock, flags);
		return;
	}

	spin_lock_irqsave(&par->lock, flags);
	cfb_fillrect(info, r);
	info->screen_base += par->buf_diff;
	cfb_fillrect(info, r);
	info->screen_base -= par->buf_diff;
	spin_unlock_irqrestore(&par->lock, flags);
}

static void wildcat_copyarea(struct fb_info *info, const struct fb_copyarea *a)
{
	struct wildcat_par *par = info->par;
	unsigned long flags;

	if (par->accel) {
		spin_lock_irqsave(&par->lock, flags);
		wc_rop_wait(par);
		wc_rop_jfb(par, a->sx, a->sy, a->dx, a->dy, a->width, a->height,
			   WC_ROP_COPY, 0xff);
		spin_unlock_irqrestore(&par->lock, flags);
		return;
	}

	spin_lock_irqsave(&par->lock, flags);
	cfb_copyarea(info, a);
	info->screen_base += par->buf_diff;
	cfb_copyarea(info, a);
	info->screen_base -= par->buf_diff;
	spin_unlock_irqrestore(&par->lock, flags);
}

static void wildcat_imageblit(struct fb_info *info, const struct fb_image *img)
{
	struct wildcat_par *par = info->par;
	unsigned long flags;

	spin_lock_irqsave(&par->lock, flags);
	cfb_imageblit(info, img);
	info->screen_base += par->buf_diff;
	cfb_imageblit(info, img);
	info->screen_base -= par->buf_diff;
	spin_unlock_irqrestore(&par->lock, flags);
}

static const struct fb_ops wildcat_fbops = {
	.owner		= THIS_MODULE,
	__FB_DEFAULT_IOMEM_OPS_RDWR,
	.fb_setcolreg	= wildcat_setcolreg,
	.fb_fillrect	= wildcat_fillrect,
	.fb_copyarea	= wildcat_copyarea,
	.fb_imageblit	= wildcat_imageblit,
	__FB_DEFAULT_IOMEM_OPS_MMAP,
};

static void wildcat_dump_regs(struct pci_dev *pdev, void __iomem *regs)
{
	dev_info(&pdev->dev, "STATUS=0x%08x RES=0x%08x CFG=0x%08x DPMS=0x%08x\n",
		 readl(regs + WC_STATUS), readl(regs + WC_RESOLUTION),
		 readl(regs + WC_CONFIG), readl(regs + WC_DPMS_STATE));
	dev_info(&pdev->dev, "FB32=%08x/%08x FB8=%08x/%08x\n",
		 readl(regs + WC_FB32_ADDR0), readl(regs + WC_FB32_ADDR1),
		 readl(regs + WC_FB8_ADDR0), readl(regs + WC_FB8_ADDR1));
}

static int wildcat_init_fb(struct pci_dev *pdev, void __iomem *regs)
{
	struct fb_info *info;
	struct wildcat_par *par;
	u32 res = readl(regs + WC_RESOLUTION);
	u32 cfg = readl(regs + WC_CONFIG);
	u32 barlow = (u32)(pci_resource_start(pdev, 0) & 0xffffffff);
	u32 fb8_0 = readl(regs + WC_FB8_ADDR0) - barlow;
	u32 fb8_1 = readl(regs + WC_FB8_ADDR1) - barlow;
	u32 width = (res & 0xffff) + 1;
	u32 height = (res >> 16) + 1;
	u32 line = 1u << ((cfg >> 16) & 0xff);	/* 8bpp: bytes == pixels */
	u32 fb_size = line * height;
	unsigned long map_len;
	int err;

	if (!width || !height || width > 4096 || height > 4096) {
		dev_err(&pdev->dev, "implausible geometry %ux%u\n", width, height);
		return -EINVAL;
	}

	info = framebuffer_alloc(sizeof(*par), &pdev->dev);
	if (!info)
		return -ENOMEM;
	par = info->par;
	par->pdev = pdev;
	par->regs = regs;
	par->buf_diff = fb8_1 - fb8_0;
	par->accel = !!param_accel;
	spin_lock_init(&par->lock);

	/* Map from buffer 0 through the end of buffer 1 so the +buf_diff
	 * console trick stays inside one mapping. */
	par->fb_phys = pci_resource_start(pdev, 0) + fb8_0;
	map_len = par->buf_diff + fb_size;
	par->fb = pcim_iomap(pdev, 0, 0);	/* whole BAR0; managed */
	if (!par->fb) {
		err = -ENOMEM;
		goto err_release;
	}
	/* screen_base points at buffer 0 within the BAR0 mapping */
	info->screen_base = par->fb + fb8_0;
	info->screen_size = fb_size;
	info->fbops = &wildcat_fbops;
	info->pseudo_palette = par->pseudo_palette;
	info->flags = par->accel ?
		(FBINFO_HWACCEL_FILLRECT | FBINFO_HWACCEL_COPYAREA) :
		FBINFO_HWACCEL_DISABLED;

	strscpy(info->fix.id, "wildcat", sizeof(info->fix.id));
	info->fix.smem_start = par->fb_phys;
	info->fix.smem_len = fb_size;
	info->fix.type = FB_TYPE_PACKED_PIXELS;
	info->fix.visual = FB_VISUAL_PSEUDOCOLOR;
	info->fix.line_length = line;

	info->var.xres = width;
	info->var.yres = height;
	info->var.xres_virtual = width;
	info->var.yres_virtual = height;
	info->var.bits_per_pixel = 8;
	info->var.activate = FB_ACTIVATE_NOW;
	info->var.red.length = 8;
	info->var.green.length = 8;
	info->var.blue.length = 8;

	if (fb_alloc_cmap(&info->cmap, 256, 0)) {
		err = -ENOMEM;
		goto err_release;
	}

	err = register_framebuffer(info);
	if (err < 0) {
		dev_err(&pdev->dev, "register_framebuffer failed: %d\n", err);
		goto err_cmap;
	}

	pci_set_drvdata(pdev, info);
	dev_info(&pdev->dev,
		 "fb%d: wildcat %ux%u-8bpp, line=%u, buffers +0x%x/+0x%x diff 0x%lx\n",
		 info->node, width, height, line, fb8_0, fb8_1, par->buf_diff);
	(void)map_len;
	return 0;

err_cmap:
	fb_dealloc_cmap(&info->cmap);
err_release:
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

	if (param_dump)
		wildcat_dump_regs(pdev, regs);

	if (fn != 0) {
		dev_info(&pdev->dev, "fn1 MMIO head: 0x%08x\n", readl(regs));
		return 0;
	}

	return wildcat_init_fb(pdev, regs);
}

static void wildcat_remove(struct pci_dev *pdev)
{
	struct fb_info *info = pci_get_drvdata(pdev);

	if (info) {
		unregister_framebuffer(info);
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
