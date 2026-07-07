// SPDX-License-Identifier: GPL-2.0
/*
 * wildcat_kms — minimal DRM/KMS driver for 3DLabs Wildcat 4 / Sun XVR-1200.
 *
 * Milestone 6 (v0.1) — first DRM/KMS bring-up. Deliberately minimal:
 *
 *  - PCI probe (fn0 only); maps BAR1 (register block) and BAR0 (FB aperture).
 *  - TAKES OVER the mode OBP already programmed. It reads the live geometry
 *    from WC_RESOLUTION / WC_CONFIG and the scanout-buffer pair from
 *    WC_FB8_ADDR0/1. There is NO real modeset yet — the phase5 sequence
 *    (jfb_load_sync_regs, findings/phase5_display/phase5_modeset.md) is the
 *    next increment.
 *  - One drm_simple_display_pipe = connector + CRTC + plane + encoder, single
 *    fixed mode at the detected resolution.
 *  - It ADVERTISES XRGB8888 to userspace (so the Xorg `modesetting` DDX,
 *    Wayland compositors and Qt eglfs/kms actually bind — the whole point of
 *    KMS on this non-VGA card). Each frame is converted to 8bpp RGB332 with
 *    drm_fb_xrgb8888_to_rgb332() and mirror-copied to BOTH physical overlay
 *    buffers (WC_FB8_ADDR0/1). That is the *proven-clean* 8bpp overlay path
 *    from the fbdev driver (M2/M4): the RAMDAC picks buffer 0 or 1 per tile,
 *    and both hold identical pixels, so there is never a stale/checkerboard
 *    tile. The CLUT is loaded with a fixed 3-3-2 ramp so the RGB332 indices
 *    render as colour.
 *
 *    COLOUR IS COARSE (8/8/4 levels). Full truecolor needs the per-window WID
 *    colour-model RE + engine-driven scanout (see phase5_modeset.md
 *    §"M5 CORRECTION"); that is a later milestone. RGB332 is used here because
 *    it is the only >0-colour format that reaches the screen correctly with
 *    zero new hardware RE.
 *
 *  - dumb GEM = shmem (system RAM). Scanout is still a CPU copy, exactly like
 *    the fbdev deferred-io path. The M3 JFB 2D command engine (VRAM->VRAM,
 *    proven) will replace this CPU copy in a later increment, together with
 *    real modeset and truecolor.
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
#include <linux/iosys-map.h>

#include <drm/drm_aperture.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_damage_helper.h>
#include <drm/drm_drv.h>
#include <drm/drm_fbdev_shmem.h>
#include <drm/drm_format_helper.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_atomic_helper.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_gem_shmem_helper.h>
#include <drm/drm_managed.h>
#include <drm/drm_mode_config.h>
#include <drm/drm_modes.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_simple_kms_helper.h>

/* Display-engine registers, offsets within the register BAR (fn0 = BAR1). */
#define WC_RESOLUTION	0x8070	/* (h-1)<<16 | (w-1) */
#define WC_CONFIG	0x8074	/* bits 23:16 = log2(stride in px) */
#define WC_FB8_ADDR0	0x8080	/* 8bpp overlay scanout buffer 0 (bus addr) */
#define WC_FB8_ADDR1	0x8084	/* 8bpp overlay scanout buffer 1 (bus addr) */
#define WC_DPMS_STATE	0x80e4	/* 0=off 1=suspend 2=standby 3=on */
#define WC_DPMS_ON	3
#define WC_CMAP_INDEX	0x80bc
#define WC_CMAP_DATA	0x80c0	/* 10 bits/channel, packed B:G:R */

struct wildcat_device {
	struct drm_device drm;
	struct drm_simple_display_pipe pipe;
	struct drm_connector connector;

	void __iomem *regs;		/* BAR1 register block */
	void __iomem *fb;		/* BAR0 aperture */
	u32 buf0, buf1;			/* byte offsets of the 8bpp buffer pair */
	u32 width, height;
	u32 stride_px;			/* hw scanout stride (== bytes/line at 8bpp) */
	u8 *scratch;			/* RGB332 conversion target, one screen */
	struct drm_display_mode mode;	/* the single reported mode */
};

#define to_wildcat(dev) container_of(dev, struct wildcat_device, drm)

/* Program the hardware CLUT with a fixed RGB 3-3-2 ramp so that an 8bpp index
 * produced by drm_fb_xrgb8888_to_rgb332() (bits 7:5=R, 4:2=G, 1:0=B) shows the
 * right colour. CLUT entry = 10-bit channels packed (B<<20)|(G<<10)|R, matching
 * the e3d/fbdev encoding. */
static void wildcat_load_332_clut(struct wildcat_device *wc)
{
	int i;

	for (i = 0; i < 256; i++) {
		u32 r3 = (i >> 5) & 7, g3 = (i >> 2) & 7, b2 = i & 3;
		u32 r10 = r3 * 1023 / 7;
		u32 g10 = g3 * 1023 / 7;
		u32 b10 = b2 * 1023 / 3;
		u32 val = (b10 << 20) | (g10 << 10) | r10;

		writel(i, wc->regs + WC_CMAP_INDEX);
		writel(val, wc->regs + WC_CMAP_DATA);
	}
}

/* Convert the damaged region of the XRGB8888 source to RGB332 into the matching
 * position of the persistent full-frame scratch buffer, then copy the affected
 * rows into BOTH physical overlay buffers. drm_fb_xrgb8888_to_rgb332() writes
 * the clip compactly from dst[0] with dst_pitch stride, so we point dst at the
 * clip's offset in scratch to land it at the right screen position. Row-granular
 * (whole stride rows) keeps the copy simple; the win over full-frame is only
 * touching the dirty rows — a console line (~16 rows), not all 1024. */
static void wildcat_flush_rect(struct wildcat_device *wc,
			       struct drm_plane_state *state,
			       const struct drm_rect *rect)
{
	struct drm_shadow_plane_state *shadow = to_drm_shadow_plane_state(state);
	struct drm_framebuffer *fb = state->fb;
	struct drm_format_conv_state fmt = DRM_FORMAT_CONV_STATE_INIT;
	unsigned int pitch = wc->stride_px;	/* RGB332 = 1 byte/pixel */
	size_t dst_off = (size_t)rect->y1 * pitch + rect->x1;
	struct iosys_map dst = IOSYS_MAP_INIT_VADDR(wc->scratch + dst_off);
	size_t row_off = (size_t)rect->y1 * pitch;
	size_t row_len = (size_t)drm_rect_height(rect) * pitch;

	if (!fb)
		return;

	drm_fb_xrgb8888_to_rgb332(&dst, &pitch, &shadow->data[0], fb, rect, &fmt);
	drm_format_conv_state_release(&fmt);

	memcpy_toio(wc->fb + wc->buf0 + row_off, wc->scratch + row_off, row_len);
	memcpy_toio(wc->fb + wc->buf1 + row_off, wc->scratch + row_off, row_len);
}

static void wildcat_pipe_enable(struct drm_simple_display_pipe *pipe,
				struct drm_crtc_state *crtc_state,
				struct drm_plane_state *plane_state)
{
	struct wildcat_device *wc = to_wildcat(pipe->crtc.dev);
	struct drm_rect full = { 0, 0, wc->width, wc->height };

	wildcat_load_332_clut(wc);
	writel(WC_DPMS_ON, wc->regs + WC_DPMS_STATE);	/* already on from OBP */
	wildcat_flush_rect(wc, plane_state, &full);
}

static void wildcat_pipe_disable(struct drm_simple_display_pipe *pipe)
{
	/* Intentionally does NOT DPMS-off: this is a bring-up driver with no
	 * console fallback, so leaving the last frame on screen is friendlier
	 * than a black screen on rmmod. Real DPMS lands with the modeset work. */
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
	.enable  = wildcat_pipe_enable,
	.disable = wildcat_pipe_disable,
	.update  = wildcat_pipe_update,
	DRM_GEM_SIMPLE_DISPLAY_PIPE_SHADOW_PLANE_FUNCS,
};

static const u32 wildcat_formats[] = {
	DRM_FORMAT_XRGB8888,
};

/* ---- connector: one fixed mode at the detected resolution ---------------- */

static int wildcat_conn_get_modes(struct drm_connector *connector)
{
	struct wildcat_device *wc = to_wildcat(connector->dev);

	return drm_connector_helper_get_modes_fixed(connector, &wc->mode);
}

static const struct drm_connector_helper_funcs wildcat_conn_helper_funcs = {
	.get_modes = wildcat_conn_get_modes,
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
	.minor			= 1,
	.fops			= &wildcat_fops,
	DRM_GEM_SHMEM_DRIVER_OPS,
};

/* ---- probe --------------------------------------------------------------- */

static int wildcat_pci_probe(struct pci_dev *pdev,
			     const struct pci_device_id *id)
{
	struct wildcat_device *wc;
	struct drm_device *dev;
	struct drm_display_mode *cvt;
	u32 res, cfg, barlow;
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

	/* Adopt the OBP-programmed mode. */
	res = readl(wc->regs + WC_RESOLUTION);
	cfg = readl(wc->regs + WC_CONFIG);
	wc->width     = (res & 0xffff) + 1;
	wc->height    = (res >> 16) + 1;
	wc->stride_px = 1u << ((cfg >> 16) & 0xff);
	if (!wc->width || !wc->height ||
	    wc->width > 4096 || wc->height > 4096 ||
	    wc->stride_px < wc->width) {
		dev_err(&pdev->dev, "implausible geometry %ux%u stride %u\n",
			wc->width, wc->height, wc->stride_px);
		return -EINVAL;
	}

	barlow    = (u32)(pci_resource_start(pdev, 0) & 0xffffffff);
	wc->buf0  = readl(wc->regs + WC_FB8_ADDR0) - barlow;
	wc->buf1  = readl(wc->regs + WC_FB8_ADDR1) - barlow;

	wc->scratch = devm_kzalloc(&pdev->dev,
				   (size_t)wc->stride_px * wc->height,
				   GFP_KERNEL);
	if (!wc->scratch)
		return -ENOMEM;

	/* Build the single reported mode. Timings are cosmetic (we do not
	 * modeset — OBP already did), so a CVT mode at the live size is fine. */
	cvt = drm_cvt_mode(dev, wc->width, wc->height, 60, false, false, false);
	if (!cvt)
		return -ENOMEM;
	wc->mode = *cvt;
	wc->mode.type |= DRM_MODE_TYPE_PREFERRED;
	drm_mode_destroy(dev, cvt);

	ret = drmm_mode_config_init(dev);
	if (ret)
		return ret;
	dev->mode_config.min_width  = wc->width;
	dev->mode_config.max_width  = wc->width;
	dev->mode_config.min_height = wc->height;
	dev->mode_config.max_height = wc->height;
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
		 "wildcat KMS: %ux%u XRGB8888->RGB332, mirror to buffers +0x%x/+0x%x (stride %u px)\n",
		 wc->width, wc->height, wc->buf0, wc->buf1, wc->stride_px);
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
