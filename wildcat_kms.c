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
 *    KMS on this non-VGA card). Each frame is converted to 8bpp RGB332
 *    (host-endian, see wc_convert_rect) and put into BOTH physical overlay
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
MODULE_PARM_DESC(heal, "1=engine identity-copy heals buf1 from buf0 (halves PIO; EXPERIMENTAL), 0=CPU mirror to both buffers (proven)");

struct wildcat_device {
	struct drm_device drm;
	struct drm_simple_display_pipe pipe;
	struct drm_connector connector;

	void __iomem *regs;		/* BAR1 register block */
	void __iomem *fb;		/* BAR0 aperture */
	u32 buf0, buf1;			/* byte offsets of the 8bpp buffer pair */
	u32 width, height;
	u32 stride_px;			/* hw scanout stride (== bytes/line at 8bpp) */
	bool heal;			/* engine broadcasts buf0->buf1 (else CPU mirror) */
	u8 *scratch;			/* RGB332 conversion target, one screen */
	struct drm_display_mode mode;	/* the single reported mode */
};

#define to_wildcat(dev) container_of(dev, struct wildcat_device, drm)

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

/* Convert the damaged region of the XRGB8888 source to RGB332 (wc_convert_rect)
 * into the matching position of the persistent full-frame scratch buffer, then
 * get the affected rows into BOTH physical overlay buffers. wc_convert_rect
 * writes each clip pixel at its true (x,y) in scratch. Row-granular (whole
 * stride rows) keeps the copy simple; the win over full-frame is only touching
 * the dirty rows — a console line (~16 rows), not all 1024.
 *
 * The RAMDAC picks buffer 0/1 per tile, so both must hold identical pixels or
 * the screen checkerboards (buffer-alias FB8_ADDR1:=FB8_ADDR0 was tested and
 * FAILED — see findings). Two ways to satisfy that:
 *  - heal=1: write the rows to buffer 0 (one PIO pass), then broadcast into
 *    buffer 1 with a single JFB engine screen->screen copy of the same rows.
 *    The engine writes BOTH WID buffers from one source read (M3-proven), so an
 *    identity copy heals buffer 1 from the freshly-written buffer 0 *iff* the
 *    engine reads buffer 0. That is the hardware question this path tests.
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

static void wildcat_pipe_enable(struct drm_simple_display_pipe *pipe,
				struct drm_crtc_state *crtc_state,
				struct drm_plane_state *plane_state)
{
	struct wildcat_device *wc = to_wildcat(pipe->crtc.dev);
	struct drm_rect full = { 0, 0, wc->width, wc->height };

	wc_load_332_clut(wc->regs);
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
	struct wc_layout lay;
	u32 barlow;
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
	barlow = (u32)(pci_resource_start(pdev, 0) & 0xffffffff);
	wc_read_layout_8bpp(wc->regs, barlow, &lay);
	wc->width     = lay.width;
	wc->height    = lay.height;
	wc->stride_px = lay.stride_px;
	wc->buf0      = lay.buf0;
	wc->buf1      = lay.buf1;
	wc->heal      = param_heal;
	if (!wc->width || !wc->height ||
	    wc->width > 4096 || wc->height > 4096 ||
	    wc->stride_px < wc->width) {
		dev_err(&pdev->dev, "implausible geometry %ux%u stride %u\n",
			wc->width, wc->height, wc->stride_px);
		return -EINVAL;
	}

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
		 "wildcat KMS: %ux%u XRGB8888->RGB332, buffers +0x%x/+0x%x (stride %u px), buf1 via %s\n",
		 wc->width, wc->height, wc->buf0, wc->buf1, wc->stride_px,
		 wc->heal ? "engine copy (heal)" : "CPU mirror");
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
