// SPDX-License-Identifier: GPL-2.0
#include "wildcat_kms.h"

struct wildcat_connector_state {
	struct drm_connector_state base;
	u32 dpms;
};

#define to_wc_conn_state(s) container_of(s, struct wildcat_connector_state, base)

/* Atomic ACTIVE represents only On/Off. Keep all four hardware power states
 * in explicit connector state, so property-only commits retain their timing.
 */
int wc_display_properties_init(struct wildcat_device *wc)
{
	static const struct drm_prop_enum_list states[] = {
		{ DRM_MODE_DPMS_ON, "On" },
		{ DRM_MODE_DPMS_STANDBY, "Standby" },
		{ DRM_MODE_DPMS_SUSPEND, "Suspend" },
		{ DRM_MODE_DPMS_OFF, "Off" },
	};

	wc->dpms_property = drm_property_create_enum(&wc->drm, 0,
						   "WILDCAT_DPMS", states,
						   ARRAY_SIZE(states));
	if (!wc->dpms_property)
		return -ENOMEM;
	drm_object_attach_property(&wc->connector.base, wc->dpms_property,
				   DRM_MODE_DPMS_ON);
	return 0;	/* dual_head: connector 1 attaches it once initialised */
}

/* dual_head: which head a simple pipe drives (always 0 with one pipe). */
static unsigned int wc_pipe_head(const struct wildcat_device *wc,
				 const struct drm_simple_display_pipe *pipe)
{
	return wc->dual_head && pipe == &wc->pipe1 ? 1 : 0;
}

static struct drm_connector *wc_head_connector(struct wildcat_device *wc,
					       unsigned int head)
{
	return head ? &wc->connector1 : &wc->connector;
}

/* Each head has its own refresh period. These timers pace completion after
 * the upload; they make no claim of tear-free, hardware-synchronized flips.
 * There is no Cougar MMIO in timer context, including after a wedge.
 */
static enum hrtimer_restart wc_soft_vblank_tick(struct hrtimer *timer)
{
	struct wc_soft_vblank *v = container_of(timer, struct wc_soft_vblank, timer);
	struct wildcat_device *wc = to_wildcat(v->crtc->dev);

	if (READ_ONCE(wc->dma_stopping) || wc_engine_is_wedged(wc))
		return HRTIMER_NORESTART;
	hrtimer_forward_now(timer, v->period);
	drm_crtc_handle_vblank(v->crtc);
	return HRTIMER_RESTART;
}

void wc_soft_vblank_init(struct wildcat_device *wc)
{
	unsigned int h;

	for (h = 0; h < 2; h++) {
		struct wc_soft_vblank *v = &wc->soft_vblank[h];

		v->crtc = h ? &wc->pipe1.crtc : &wc->pipe.crtc;
		hrtimer_init(&v->timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
		v->timer.function = wc_soft_vblank_tick;
	}
}

int wc_soft_vblank_enable(struct drm_simple_display_pipe *pipe)
{
	struct wildcat_device *wc = to_wildcat(pipe->crtc.dev);
	struct wc_soft_vblank *v = &wc->soft_vblank[wc_pipe_head(wc, pipe)];
	const struct drm_display_mode *m = &pipe->crtc.state->adjusted_mode;

	if (!m->clock || READ_ONCE(wc->dma_stopping) || wc_engine_is_wedged(wc))
		return -EINVAL;
	v->period = ns_to_ktime(div_u64((u64)m->htotal * m->vtotal * 1000000,
					m->clock));
	hrtimer_start(&v->timer, v->period, HRTIMER_MODE_REL);
	return 0;
}

void wc_soft_vblank_disable(struct drm_simple_display_pipe *pipe)
{
	struct wildcat_device *wc = to_wildcat(pipe->crtc.dev);

	hrtimer_cancel(&wc->soft_vblank[wc_pipe_head(wc, pipe)].timer);
}

/* A late monitor needs the same present-bit RAMDAC terms as a mode set,
 * even when a userspace client retains the existing active mode. */
void wc_display_hotplug(struct wildcat_device *wc)
{
	unsigned int h;
	u32 present, ramdac;

	drm_modeset_lock_all(&wc->drm);
	mutex_lock(&wc->dma_mutex);
	wc_engine_lock(wc);
	wc_ring_drain(wc);
	if (wc_engine_is_wedged(wc))
		goto out;
	present = readl(wc->regs + WC_PY_CLKSRC);
	for (h = 0; h < 2; h++) {
		wc_gsr_park(wc, wc_head_route(h));
		ramdac = readl(wc->regs + WC_CG_RAMDAC_CTRL) & ~0x00300000u;
		if (present & (h ? WC_PY_CLKSRC_DISP1 : WC_PY_CLKSRC_DISP0))
			ramdac |= 0x00300000;
		writel(ramdac, wc->regs + WC_CG_RAMDAC_CTRL);
		readl(wc->regs + WC_DMA_CTRL);
		wc_gsr_unpark(wc);
	}
out:
	wc_dma_unlock(wc);
	drm_modeset_unlock_all(&wc->drm);
}

static void wildcat_set_dpms(struct wildcat_device *wc, unsigned int head,
			     u32 dpms)
{
	u32 vtg;

	mutex_lock(&wc->dma_mutex);
	wc_engine_lock(wc);
	wc_ring_drain(wc);
	if (wc_engine_is_wedged(wc))
		goto out;
	/* jfb_set_dpms@00122234 uses Load2 == Load for this one-head board.
	 * Do not broadcast the master's VTG word onto the slave Cougar.  With
	 * two pipes each head's Load is its own Cougar. */
	wc_gsr_park(wc, wc->dual_head ? wc_head_route(head) : wc->gsr_load);
	vtg = readl(wc->regs + WC_CG_VTG_CTRL);
	if (dpms == DRM_MODE_DPMS_ON)
		vtg &= ~WC_VTG_CTRL_BASE;
	else
		vtg |= WC_VTG_CTRL_BASE;
	/* Hardware sync-enable bits: 3=On, 2=Standby, 1=Suspend, 0=Off. */
	writel(DRM_MODE_DPMS_OFF - dpms, wc->regs + WC_DPMS_STATE);
	writel(vtg, wc->regs + WC_CG_VTG_CTRL);
	readl(wc->regs + WC_DMA_CTRL);
	wc_gsr_unpark(wc);
	if (head)
		wc->display_dpms1 = dpms;
	else
		wc->display_dpms = dpms;
out:
	wc_dma_unlock(wc);
}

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
 * its palette host-native — the proven endian model
 * (docs/04-display-and-modeset.md section 4.4), see wc_convert_rect).
 *
 * Channel order: the scanout pixel is RED-LOW — memory bytes [R,G,B,X].
 * Ground truth: Solaris X TrueColor masks R=0x0000ff G=0x00ff00 B=0xff0000
 * (Solaris prconf output; docs/04-display-and-modeset.md section 4.13), and
 * the working 8bpp CLUT packs
 * red low too (b<<20|g<<10|r). Our source is XRGB8888 (X<<24|R<<16|G<<8|B),
 * so swap R<->B while swabbing the row to LE (the naive cpu_to_le32 copy
 * shipped in v0.3..v0.5 put B in byte 0: red/blue swapped on screen —
 * invisible on text/gray content, caught by htop on the console).
 * One row is staged so the aperture write is a single memcpy_toio per row,
 * not 1 PIO store per pixel. Clip-granular: only damaged pixels touched. */
static void wc_flush_rect32(struct wildcat_device *wc, unsigned int head,
			    struct drm_plane_state *state,
			    const struct drm_rect *rect)
{
	struct drm_shadow_plane_state *shadow = to_drm_shadow_plane_state(state);
	struct drm_framebuffer *fb = state->fb;
	unsigned int w = drm_rect_width(rect), h = drm_rect_height(rect), x, y;
	unsigned int dst_pitch = wc->stride_px * 4;

	/* Counted because this writes IMAGE0 underneath a double-buffered GL
	 * client, which is one of the two ways IMAGE0 can end up black. */
	wc->scanout_writes++;

	/* Raw 2D image-write packets need SOME Tomcat microcode resident;
	 * both pass-through and the full geometry program forward our
	 * PassThrough-framed packets (hw-validated byte-exact under both).
	 * raw_dma_blocked covers ucode=0, a failed upload, or a warmup that
	 * never verified. */
	/* dual_head: only the engine reaches Cougar 1, so both heads go through
	 * it with their own routing; head 0 keeps the CPU path as a fallback. */
	if (wc->dual_head) {
		if (wc->dma_ok && !wc->raw_dma_blocked) {
			wc_flush_rect32_dma(wc, BIT(head), state, rect);
			return;
		}
		if (head)
			return;
	} else if (param_dma_scanout && wc->dma_ok && !wc->raw_dma_blocked) {
		wc_flush_rect32_dma(wc, 0, state, rect);
		return;
	}

	for (y = 0; y < h; y++) {
		const u32 *s = (const u32 *)((const u8 *)shadow->data[0].vaddr +
			(size_t)(rect->y1 + y) * fb->pitches[0] +
			(size_t)rect->x1 * 4);
		size_t off = wc->img0 +
			(size_t)(rect->y1 - (state->src_y >> 16) + y) * dst_pitch +
			(size_t)(rect->x1 - (state->src_x >> 16)) * 4;

		for (x = 0; x < w; x++)
			wc->linebuf[x] = wc_fb_pixel_to_dma(s[x],
							     fb->format->format);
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
 * FAILED, docs/04-display-and-modeset.md section 4.4.3). Two ways to satisfy
 * that:
 *  - heal=1: write the rows to buffer 0 (one PIO pass), then broadcast into
 *    buffer 1 with a single JFB engine screen->screen copy of the same rows.
 *    The engine writes BOTH WID buffers from one source read (hardware-proven).
 *  - heal=0: the proven CPU mirror — memcpy_toio the rows to both buffers.
 */
static void wildcat_flush_rect(struct wildcat_device *wc, unsigned int head,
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
	if (wc_engine_is_wedged(wc))
		return;		/* no further FIFO or framebuffer traffic until reboot */

	/*
	 * A double-buffered GL client owns the screen: do not repaint under it.
	 *
	 * This upload copies the KMS shadow -- X's root window, which is black
	 * while a fullscreen GL client is up -- into IMAGE0.  With double
	 * buffering the client's frames land in IMAGE0 and IMAGE1 alternately, so
	 * an upload between two swaps wipes the frame that just went into IMAGE0
	 * and the display alternates between a rendered frame and a black one.
	 * That is precisely the "menu is blinking quite badly" symptom, and it was
	 * measured rather than argued: over a 101-frame menu run the kernel counted
	 * DRAW into IMAGE0 800 / IMAGE1 800 and SWAP completing IMAGE0 50 /
	 * IMAGE1 50 -- perfectly alternating -- against 55 of these uploads, while
	 * BAR0 grabs found IMAGE0 empty and IMAGE1 full on every sample.
	 *
	 * Ownership is what makes this safe to skip: `double_buffer_owner` is a
	 * live GL client's DRM_WILDCAT_SUBMIT_DOUBLE_BUFFER request, released in
	 * wildcat_postclose().  The owner release must repaint the full KMS shadow:
	 * damage skipped here has already been consumed by X.  Waiting for its
	 * next damage leaves game pixels behind, especially across a stride change.
	 * See docs/12-buffers-and-presentation.md section 12.3.7.
	 */
	if (READ_ONCE(wc->context3d.double_buffer_owner) ||
	    READ_ONCE(wc->context3d.msaa_active)) {
		wc->scanout_writes_suppressed++;
		return;
	}

	if (wc->truecolor) {
		wc_flush_rect32(wc, head, state, rect);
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

/* Called after releasing exclusive ownership, with no DMA or modeset locks. */
static void wildcat_restore_plane(struct wildcat_device *wc,
				  struct drm_plane *plane);

void wildcat_restore_scanout(struct wildcat_device *wc)
{
	if (wc_engine_is_wedged(wc) || READ_ONCE(wc->dma_stopping) ||
	    READ_ONCE(wc->context3d.double_buffer_owner) ||
	    READ_ONCE(wc->context3d.msaa_active))
		return;
	wildcat_restore_plane(wc, &wc->pipe.plane);
	if (wc->dual_head)
		wildcat_restore_plane(wc, &wc->pipe1.plane);
}

static void wildcat_restore_plane(struct wildcat_device *wc,
				  struct drm_plane *plane)
{
	struct drm_framebuffer *fb;
	struct drm_clip_rect full;
	int ret;

	/* Pin the current shadow, then let the atomic helper take its own locks
	 * and establish the mapping used by wildcat_flush_rect().  A concurrent
	 * modeset may replace this FB; in that case its own full upload wins. */
	drm_modeset_lock(&plane->mutex, NULL);
	fb = plane->state ? plane->state->fb : NULL;
	if (fb)
		drm_framebuffer_get(fb);
	drm_modeset_unlock(&plane->mutex);
	if (!fb)
		return;

	full = (struct drm_clip_rect) {
		.x2 = fb->width,
		.y2 = fb->height,
	};
	/* Use an explicit clip: a no-clip, same-FB commit is also how cursor
	 * updates arrive, and wildcat_pipe_update() deliberately skips those.
	 * This is the current KMS shadow, not fbcon's independent framebuffer. */
	ret = drm_atomic_helper_dirtyfb(fb, NULL, 0, 0, &full, 1);
	if (ret)
		drm_warn(&wc->drm, "cannot restore scanout after GL release: %d\n",
			 ret);
	drm_framebuffer_put(fb);
}


static enum drm_mode_status
wildcat_pipe_mode_valid(struct drm_simple_display_pipe *pipe,
			const struct drm_display_mode *mode)
{
	return wc_mode_check(to_wildcat(pipe->crtc.dev), mode);
}

static bool wildcat_get_scanout_position(struct drm_crtc *crtc,
					 bool in_vblank_irq,
					 int *vpos, int *hpos,
					 ktime_t *stime, ktime_t *etime,
					 const struct drm_display_mode *mode)
{
	struct wildcat_device *wc = to_wildcat(crtc->dev);
	struct wc_scanout_position position;
	unsigned long flags;
	u32 raw;

	(void)in_vblank_irq;
	if (wc_engine_is_wedged(wc) || READ_ONCE(wc->dma_stopping) ||
	    !crtc->state || !crtc->state->active || !mode->crtc_vtotal ||
	    !mode->crtc_htotal)
		return false;

	spin_lock_irqsave(&wc->irq_lock, flags);
	/* Texture copies already defer routed Cougar IRQ accesses until their
	 * ordered finish. Timestamp queries from cursor/atomic commits need the
	 * same exclusion. Hold irq_lock across the check and read so a copy
	 * cannot start in between. DRM falls back to its software timestamp. */
	if (wc_engine_is_wedged(wc) || wc->texcopy_irq_masked) {
		if (wc->texcopy_irq_masked)
			atomic_inc(&wc->scanout_deferred);
		spin_unlock_irqrestore(&wc->irq_lock, flags);
		return false;
	}
	if (stime)
		*stime = ktime_get();
#ifdef SPARC64_HAVE_GUARDED_MMIO
	/* Timestamp queries also arrive from atomic commits after an IRQ has
	 * detected a poisoned Cougar. Guard the read as well as the latch check
	 * so a fault preceding IRQ detection cannot panic the host here. */
	if (sparc64_readl_guarded(wc->regs + WC_CG_FRAME_LINE, &raw)) {
		bool newly_wedged =
			atomic_cmpxchg(&wc->engine_wedged, 0, 1) == 0;

		spin_unlock_irqrestore(&wc->irq_lock, flags);
		wc_engine_wedge_finish(wc, "guarded scanout position read",
				       newly_wedged);
		return false;
	}
#else
	raw = readl(wc->regs + WC_CG_FRAME_LINE);
#endif
	if (etime)
		*etime = ktime_get();
	spin_unlock_irqrestore(&wc->irq_lock, flags);
	if (wc_engine_is_wedged(wc))
		return false;

	if (wc_decode_scanout_position(raw, mode->crtc_vdisplay,
				       mode->crtc_vtotal, mode->crtc_htotal,
				       &position))
		return false;

	*vpos = position.vpos;
	*hpos = position.hpos;
	WRITE_ONCE(wc->scanout_last_raw, raw);
	WRITE_ONCE(wc->scanout_last_vpos, position.vpos);
	WRITE_ONCE(wc->scanout_last_hpos, position.hpos);
	atomic_inc(&wc->scanout_queries);

	return true;
}

/*
 * drm_simple_display_pipe_init() installs private static CRTC vtables and has
 * no scanout-position slots in struct drm_simple_display_pipe_funcs.  Extend
 * per-device copies before registration, preserving every initialized simple-
 * pipe callback byte-for-byte and adding only the two timestamp entries.
 */
void wc_install_scanout_position(struct wildcat_device *wc)
{
	struct drm_crtc *crtc = &wc->pipe.crtc;

	atomic_set(&wc->scanout_queries, 0);
	atomic_set(&wc->scanout_deferred, 0);
	wc->crtc_funcs = *crtc->funcs;
	wc->crtc_funcs.get_vblank_timestamp =
		drm_crtc_vblank_helper_get_vblank_timestamp;
	crtc->funcs = &wc->crtc_funcs;

	wc->crtc_helper_funcs = *crtc->helper_private;
	wc->crtc_helper_funcs.get_scanout_position =
		wildcat_get_scanout_position;
	drm_crtc_helper_add(crtc, &wc->crtc_helper_funcs);
}

/* CGLoadGammaHardware@00013b2c: index 0, then 256 R/G/B 10-bit words.
 * Serialise with every engine producer before touching the routed DAC port.
 * The core translates legacy SETGAMMA into this same atomic GAMMA_LUT state.
 */
static void wildcat_load_gamma(struct wildcat_device *wc, unsigned int head,
			       const struct drm_crtc_state *state)
{
	const struct drm_color_lut *lut = state->gamma_lut ?
		state->gamma_lut->data : NULL;
	u32 cmc = WC_CMC_IMAGE32 | (lut ? 1 : 0);
	int i;

	if (!wc->truecolor)
		return;
	mutex_lock(&wc->dma_mutex);
	wc_engine_lock(wc);
	wc_ring_drain(wc);
	if (wc_engine_is_wedged(wc))
		goto out;
	if (wc->dual_head) {
		/* No VRT window with two pipes (no hardware vblank): load the
		 * head's own Cougar under its route. */
		wc_gsr_park(wc, wc_head_route(head));
		if (lut) {
			writel(0, wc->regs + WC_CMAP_INDEX);
			for (i = 0; i < WC_GAMMA_SIZE; i++)
				writel(wc_clut_pack(lut[i].red >> 6,
						    lut[i].green >> 6,
						    lut[i].blue >> 6),
				       wc->regs + WC_CMAP_DATA);
		}
		for (i = 0; i < 4; i++)
			writel(cmc, wc->regs + WC_COLOR_MODE0 + i * 4);
		readl(wc->regs + WC_DMA_CTRL);
		wc_gsr_unpark(wc);
		goto out;
	}
	wc_vblank_window_open(wc, false);
	if (lut) {
		writel(0, wc->regs + WC_CMAP_INDEX);
		for (i = 0; i < WC_GAMMA_SIZE; i++)
			writel(wc_clut_pack(lut[i].red >> 6,
					    lut[i].green >> 6,
					    lut[i].blue >> 6),
			       wc->regs + WC_CMAP_DATA);
	}
	for (i = 0; i < 4; i++)
		writel(cmc, wc->regs + WC_COLOR_MODE0 + i * 4);
	wc_vblank_window_close(wc);
out:
	wc_dma_unlock(wc);
}

/*
 * dual_head: one head's mode set and display enable, on its own Cougar.
 * The per-pipe mode set of wildcat_two_pipe.c's E1 (wc_modeset_pipe with that
 * pipe's routing, one Cougar, the two-pipe core clock), then what
 * wc_pipe_enable_state() does for one pipe, routed: the hidden planes by fast
 * clear and the X server's ControlPlanesFill, the colour modes, the overlays
 * (BAR0 reaches Cougar 0 only; Cougar 1's are not composited over IMAGE32,
 * measured clean), and the first upload through the engine.  No VRT is armed.
 */
static int wc_dual_head_enable(struct wildcat_device *wc, unsigned int head,
			       struct drm_crtc_state *crtc_state,
			       struct drm_plane_state *plane_state)
{
	const struct drm_display_mode *m = &crtc_state->adjusted_mode;
	const struct wc_pipe_cfg cfg = {
		.pipe = head,
		.n = 1,
		.main = wc_head_route(head),
		.load = wc_head_route(head),
		.slave = 0,
		.clkgen_c2 = wc->clkgen_c2_dual,
		.two_pipes = true,
		.adopt = head == 0,
	};
	struct drm_connector *conn = wc_head_connector(wc, head);
	struct drm_rect full;
	int ret;

	wc->head_mode_ready[head] = false;
	mutex_lock(&wc->dma_mutex);
	wc_engine_lock(wc);
	wc_ring_drain(wc);
	ret = wc_engine_is_wedged(wc) ? -EIO : wc_dual_head_wait_idle(wc);
	if (ret) {
		wc_dma_unlock(wc);
		return ret;
	}
	wc_gsr_park(wc, cfg.main);
	ret = wc_modeset_pipe(wc, m, &cfg);
	wc_gsr_unpark(wc);
	wc_dma_unlock(wc);
	if (ret) {
		drm_err(&wc->drm, "head %u: modeset %ux%u failed\n", head,
			m->hdisplay, m->vdisplay);
		return -EIO;
	}
	if (head) {
		wc->h1_width = m->hdisplay;
		wc->h1_height = m->vdisplay;
	}
	if (wc_dual_head_init_planes(wc, head, m->hdisplay, m->vdisplay))
		drm_warn(&wc->drm, "head %u: plane initialisation did not retire\n",
			 head);
	wildcat_load_gamma(wc, head, crtc_state);
	if (!head) {
		size_t obytes = (size_t)wc->stride_px * wc->height;

		memset_io(wc->fb + wc->buf0, WC_OVERLAY_TRANSPARENT, obytes);
		memset_io(wc->fb + wc->buf1, WC_OVERLAY_TRANSPARENT, obytes);
	}
	drm_rect_init(&full, plane_state->src_x >> 16, plane_state->src_y >> 16,
		      m->hdisplay, m->vdisplay);
	wildcat_flush_rect(wc, head, plane_state, &full);
	if (head)
		wc->display_dpms1 = DRM_MODE_DPMS_ON;
	else
		wc->display_dpms = DRM_MODE_DPMS_ON;
	if (to_wc_conn_state(conn->state)->dpms != DRM_MODE_DPMS_ON)
		wildcat_set_dpms(wc, head, to_wc_conn_state(conn->state)->dpms);
	wc->head_mode_ready[head] = !wc_engine_is_wedged(wc);
	return 0;
}

static int wc_pipe_enable_state(struct drm_simple_display_pipe *pipe,
				struct drm_crtc_state *crtc_state,
				struct drm_plane_state *plane_state)
{
	struct wildcat_device *wc = to_wildcat(pipe->crtc.dev);
	struct drm_rect full;

	if (wc_engine_is_wedged(wc)) {
		drm_err_ratelimited(&wc->drm,
			"refusing modeset on wedged graphics engine\n");
		return -EIO;
	}
	if (wc->dual_head) {
		int ret = wc_dual_head_enable(wc, wc_pipe_head(wc, pipe),
					      crtc_state, plane_state);

		if (!ret) {
			drm_calc_timestamping_constants(&pipe->crtc,
						       &crtc_state->adjusted_mode);
			drm_crtc_vblank_on(&pipe->crtc);
		}
		return ret;
	}
	/* The one-pipe mode set on a two-pipe board would program Cougar 0 as
	 * half of a head it no longer shares (wildcat_two_pipe.c). */
	if (wc_two_pipe_active(wc)) {
		drm_err_ratelimited(&wc->drm,
			"refusing modeset in the two-pipe topology; write 0 to wildcat_two_pipe\n");
		return -EBUSY;
	}
	if (READ_ONCE(wc->context3d.msaa_active) &&
	    wc_3d_force_msaa_off(wc)) {
		drm_err(&wc->drm,
			"cannot tear down native MSAA before modeset\n");
		return -EIO;
	}
	wc_ring_drain_unlocked(wc);	/* finish any DMA to the old surface first */
	if (wc_engine_is_wedged(wc))
		return -EIO;
	wc_rop_wait(wc->regs);	/* drain the 2D engine before the modeset */
	wc_vrt_forget_period(wc);
	if (wc_modeset(wc, &crtc_state->adjusted_mode)) {
		drm_err(&wc->drm, "modeset %ux%u failed\n",
			crtc_state->adjusted_mode.hdisplay,
			crtc_state->adjusted_mode.vdisplay);
		return -EIO;
	}
	/*
	 * Arm VRT and tell the asynchronous swap what a refresh period is on this
	 * mode.  htotal * vtotal dot clocks per frame, and the clock is in kHz.
	 * Doing it here rather than measuring it is what makes the FIRST swap
	 * after a modeset as safe as the thousandth.
	 */
	{
		const struct drm_display_mode *m = &crtc_state->adjusted_mode;
		u32 period_ns = m->clock ?
			(u32)div_u64(1000000000ull * m->htotal * m->vtotal,
				     (u64)m->clock * 1000ull) : 0u;

		if (period_ns)
			wc_vrt_arm(wc, period_ns);
	}

	if (wc->truecolor) {
		size_t obytes = (size_t)wc->stride_px * wc->height;

		/* The jfb modeset tail leaves GSR = 0x010f01ff. Restore the
		 * main routing (== the fresh-boot value 0x010f0103 on this
		 * board) before touching the FIFO: the fast-clear was proven
		 * under it, and a FIFO write under a bad routing is a fatal
		 * machine check (docs/01-hardware-overview.md section 1.10).
		 * Scanout
		 * composition is identical under 0x0103 and 0x01ff (MISR-
		 * proven), so it stays at gsr_main from here on. */
		wc_write_gsr(wc, wc->gsr_main);

		/*
		 * Retire any outstanding GL fast-clear TAG (the hardware fast
		 * clear, docs/10-fragment-pipeline.md section 10.17) before this
		 * modeset.  The modeset fast-clear below reinitialises the very
		 * control planes a tag lives in, so a tag left armed across it
		 * describes planes that no longer mean what it assumed.  This is
		 * the boundary rank 4 crossed with state outstanding: its next
		 * insmod took an unrecoverable bus error in this function.
		 * Distinct mechanism from wc_fast_clear() below -- do not merge.
		 */
		if (wc->context3d.fastclear.armed)
			wc_3d_fastclear_retire(wc);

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
		wildcat_load_gamma(wc, 0, crtc_state);
		memset_io(wc->fb + wc->buf0, WC_OVERLAY_TRANSPARENT, obytes);
		memset_io(wc->fb + wc->buf1, WC_OVERLAY_TRANSPARENT, obytes);
	} else {
		wc_load_332_clut(wc->regs);
	}
	if (READ_ONCE(wc->recovery_needs_prime) &&
	    wc->ucode_mode == DRM_WILDCAT_UCODE_GEOMETRY &&
	    wc_dma_recovery_prime(wc))
		return -EIO;
	drm_rect_init(&full, 0, 0, wc->width, wc->height);
	wildcat_flush_rect(wc, 0, plane_state, &full);
	wc->display_dpms = DRM_MODE_DPMS_ON;
	if (to_wc_conn_state(wc->connector.state)->dpms != DRM_MODE_DPMS_ON)
		wildcat_set_dpms(wc, 0, to_wc_conn_state(wc->connector.state)->dpms);
	if (drm_dev_has_vblank(&wc->drm))
		drm_crtc_vblank_on(&pipe->crtc);
	return 0;
}

static void wildcat_pipe_enable(struct drm_simple_display_pipe *pipe,
				struct drm_crtc_state *crtc_state,
				struct drm_plane_state *plane_state)
{
	wc_pipe_enable_state(pipe, crtc_state, plane_state);
}

/* Caller holds all modeset locks; restore the committed KMS state in place. */
int wc_display_recover(struct wildcat_device *wc)
{
	int ret = 0;

	if (wc->pipe.crtc.state && wc->pipe.crtc.state->active)
		ret = wc_pipe_enable_state(&wc->pipe, wc->pipe.crtc.state,
					  wc->pipe.plane.state);
	if (!ret)
		wc_cursor_recover(wc);
	return ret;
}

static void wildcat_pipe_disable(struct drm_simple_display_pipe *pipe)
{
	struct wildcat_device *wc = to_wildcat(pipe->crtc.dev);

	/* DRM still needs its software vblank state shut down after a wedge.
	 * The disable callback skips MMIO once the engine is unavailable. */
	if (drm_dev_has_vblank(&wc->drm))
		drm_crtc_vblank_off(&pipe->crtc);
	if (wc->dual_head)
		wc->head_mode_ready[wc_pipe_head(wc, pipe)] = false;
	if (wc_engine_is_wedged(wc))
		return;
	if (wc->dual_head) {		/* no VRT, no 3D: blank this head only */
		wc_ring_drain_unlocked(wc);
		if (!wc_engine_is_wedged(wc))
			wildcat_set_dpms(wc, wc_pipe_head(wc, pipe),
					 DRM_MODE_DPMS_OFF);
		return;
	}
	if (wc_two_pipe_active(wc))
		return;

	if (READ_ONCE(wc->context3d.msaa_active) &&
	    wc_3d_force_msaa_off(wc))
		drm_err(&wc->drm,
			"native MSAA teardown failed before pipe disable\n");

	/* Nothing may still be waiting for a blanking edge that is about to stop
	 * happening; this releases any held chain before it disarms VRT. */
	wc_vrt_disarm(wc);
	wc_ring_drain_unlocked(wc);	/* let in-flight scanout DMAs finish before blank */
	if (wc_engine_is_wedged(wc))
		return;

	wildcat_set_dpms(wc, 0, DRM_MODE_DPMS_OFF);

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
	struct drm_crtc *crtc = &pipe->crtc;
	struct drm_pending_vblank_event *event = crtc->state->event;
	struct drm_plane_state *state = pipe->plane.state;
	unsigned int head = wc_pipe_head(wc, pipe);
	u32 want = to_wc_conn_state(wc_head_connector(wc, head)->state)->dpms;
	struct drm_rect rect;

	if (!crtc->state->active)
		goto event;
	/* enable installs the new descriptors and uploads the complete view.
	 * Plane updates precede it in the commit tail; leave the old layout
	 * alone while a mode change is pending or a dual mode set was refused. */
	if (drm_atomic_crtc_needs_modeset(crtc->state) ||
	    (wc->dual_head && !wc->head_mode_ready[head]))
		goto event;
	if (crtc->state->color_mgmt_changed &&
	    !drm_atomic_crtc_needs_modeset(crtc->state))
		wildcat_load_gamma(wc, head, crtc->state);
	if ((head ? wc->display_dpms1 : wc->display_dpms) != want)
		wildcat_set_dpms(wc, head, want);
	/* A cursor-plane commit pulls the (unchanged) primary plane into the
	 * same atomic state. With no damage clips, drm_atomic_helper_damage_merged
	 * reports a FULL-frame update, so every mouse move would repaint the whole
	 * screen (pointer crawls at pixels/sec, the box goes unresponsive). Skip
	 * when both the framebuffer and its source viewport are unchanged and
	 * this commit supplied no damage. A source-only atomic pan needs a full
	 * upload of the new view even when the client supplied no damage. */
	if (state->fb == old_state->fb &&
	    state->src_x == old_state->src_x &&
	    state->src_y == old_state->src_y &&
	    state->src_w == old_state->src_w &&
	    state->src_h == old_state->src_h &&
	    drm_plane_get_damage_clips_count(state) == 0)
		goto event;
	if (drm_atomic_helper_damage_merged(old_state, state, &rect))
		wildcat_flush_rect(wc, head, state, &rect);

event:
	/* The copy into fixed Wildcat IMAGE memory is complete before this point.
	 * Report a flip at the following real VRT edge; modesets/disabled CRTCs
	 * fall back to immediate delivery, matching the standard simple-pipe
	 * driver pattern. */
	if (event) {
		crtc->state->event = NULL;
		spin_lock_irq(&crtc->dev->event_lock);
		if (!wc_engine_is_wedged(wc) && crtc->state->active &&
		    drm_crtc_vblank_get(crtc) == 0)
			drm_crtc_arm_vblank_event(crtc, event);
		else
			drm_crtc_send_vblank_event(crtc, event);
		spin_unlock_irq(&crtc->dev->event_lock);
	}
}

static int wildcat_begin_fb_access(struct drm_simple_display_pipe *pipe,
				   struct drm_plane_state *state)
{
	struct drm_shadow_plane_state *shadow = to_drm_shadow_plane_state(state);
	const void *source;
	int ret;

	ret = drm_gem_simple_kms_begin_shadow_fb_access(pipe, state);
	if (ret || !state->fb)
		return ret;
	source = wc_gem_scanout_read_map(state->fb->obj[0]);
	if (IS_ERR(source)) {
		drm_gem_simple_kms_end_shadow_fb_access(pipe, state);
		return PTR_ERR(source);
	}
	if (source) {
		/* All supported primary formats have one XRGB8888 source plane.
		 * Keep map[] intact for the ordinary shmem cleanup; data[] is the
		 * read-only source shared by CPU, DMA and RGB332 conversion. */
		iosys_map_set_vaddr(&shadow->data[0],
				   (void *)source + state->fb->offsets[0]);
	}
	return 0;
}

const struct drm_simple_display_pipe_funcs wildcat_pipe_funcs = {
	.mode_valid = wildcat_pipe_mode_valid,
	.enable  = wildcat_pipe_enable,
	.disable = wildcat_pipe_disable,
	.update  = wildcat_pipe_update,
	.enable_vblank = wc_enable_vblank,
	.disable_vblank = wc_disable_vblank,
	.begin_fb_access = wildcat_begin_fb_access,
	.end_fb_access = drm_gem_simple_kms_end_shadow_fb_access,
	WC_SIMPLE_PIPE_SHADOW_STATE_FUNC,
	.duplicate_plane_state = drm_gem_simple_kms_duplicate_shadow_plane_state,
	.destroy_plane_state = drm_gem_simple_kms_destroy_shadow_plane_state,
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
	 * vendor default on this monitor (Solaris 10 prconf output)
	 * and fits the CPU window with room to spare (10B/px = 22.1MB). */
	count = drm_add_modes_noedid(connector, 1920, 1200);
	drm_set_preferred_mode(connector, 1920, 1080);
	return count;
}

static enum drm_mode_status
wildcat_conn_mode_valid(struct drm_connector *connector,
			WC_MODE_VALID_CONST struct drm_display_mode *mode)
{
	return wc_mode_check(to_wildcat(connector->dev), mode);
}

const struct drm_connector_helper_funcs wildcat_conn_helper_funcs = {
	.get_modes  = wildcat_conn_get_modes,
	.mode_valid = wildcat_conn_mode_valid,
};

/* dual_head: head 1's connector.  Its EDID comes over the head-1 DDC adapter
 * (wildcat_i2c.c, nibble 7:4 of 0x31b0); without one, the same DMT fallback. */
static int wildcat_conn1_get_modes(struct drm_connector *connector)
{
	struct wildcat_device *wc = to_wildcat(connector->dev);
	int count;

	if (wc->have_ddc1) {
		const struct drm_edid *edid =
			drm_edid_read_ddc(connector, &wc->i2c_ddc1.adap);

		drm_edid_connector_update(connector, edid);
		if (edid) {
			count = drm_edid_connector_add_modes(connector);
			drm_edid_free(edid);
			if (count)
				return count;
		}
	}
	count = drm_add_modes_noedid(connector, 1920, 1200);
	drm_set_preferred_mode(connector, 1920, 1080);
	return count;
}

const struct drm_connector_helper_funcs wildcat_conn1_helper_funcs = {
	.get_modes  = wildcat_conn1_get_modes,
	.mode_valid = wildcat_conn_mode_valid,
};

static void wildcat_conn_destroy_state(struct drm_connector *connector,
				       struct drm_connector_state *state)
{
	__drm_atomic_helper_connector_destroy_state(state);
	kfree(to_wc_conn_state(state));
}

static void wildcat_conn_reset(struct drm_connector *connector)
{
	struct wildcat_connector_state *state;

	if (connector->state)
		wildcat_conn_destroy_state(connector, connector->state);
	connector->state = NULL;
	state = kzalloc(sizeof(*state), GFP_KERNEL);
	if (state)
		__drm_atomic_helper_connector_reset(connector, &state->base);
}

static struct drm_connector_state *
wildcat_conn_duplicate_state(struct drm_connector *connector)
{
	struct wildcat_connector_state *state;

	if (!connector->state)
		return NULL;
	state = kmemdup(to_wc_conn_state(connector->state), sizeof(*state),
			GFP_KERNEL);
	if (!state)
		return NULL;
	__drm_atomic_helper_connector_duplicate_state(connector, &state->base);
	return &state->base;
}

static int wildcat_conn_set_property(struct drm_connector *connector,
				     struct drm_connector_state *state,
				     struct drm_property *property, u64 value)
{
	struct wildcat_device *wc = to_wildcat(connector->dev);

	if (property != wc->dpms_property || value > DRM_MODE_DPMS_OFF)
		return -EINVAL;
	to_wc_conn_state(state)->dpms = value;
	return 0;
}

static int wildcat_conn_get_property(struct drm_connector *connector,
				     const struct drm_connector_state *state,
				     struct drm_property *property, u64 *value)
{
	if (property != to_wildcat(connector->dev)->dpms_property)
		return -EINVAL;
	*value = to_wc_conn_state(state)->dpms;
	return 0;
}

/*
 * Head 0 present: 0x31c0 bit 3.  WCdoDDC@000189b2 (RHEL3 DDX) selects mask 8
 * for monitor 0 and 0x20 for monitor 1 and skips EDID when the bit is clear,
 * as Solaris read_edid does (docs/04-display-and-modeset.md section 4.8.6).
 * A disconnected head also skips get_modes, so its DDC is no longer read.
 */
static enum drm_connector_status
wildcat_conn_detect(struct drm_connector *connector, bool force)
{
	struct wildcat_device *wc = to_wildcat(connector->dev);

	(void)force;
	if (wc_engine_is_wedged(wc))
		return connector_status_unknown;
	return (readl(wc->regs + WC_PY_CLKSRC) & WC_PY_CLKSRC_DISP0) ?
	       connector_status_connected : connector_status_disconnected;
}

const struct drm_connector_funcs wildcat_conn_funcs = {
	.detect			= wildcat_conn_detect,
	.fill_modes		= drm_helper_probe_single_connector_modes,
	.destroy		= drm_connector_cleanup,
	.reset			= wildcat_conn_reset,
	.atomic_duplicate_state	= wildcat_conn_duplicate_state,
	.atomic_destroy_state	= wildcat_conn_destroy_state,
	.atomic_set_property	= wildcat_conn_set_property,
	.atomic_get_property	= wildcat_conn_get_property,
};

/* Head 1 present: 0x31c0 bit 5, proved from WCdoDDC@000189b2 (RHEL3 DDX), and
 * the bit the connect latch's hot-plug uevent follows. */
static enum drm_connector_status
wildcat_conn1_detect(struct drm_connector *connector, bool force)
{
	struct wildcat_device *wc = to_wildcat(connector->dev);

	(void)force;
	if (wc_engine_is_wedged(wc))
		return connector_status_unknown;
	return (readl(wc->regs + WC_PY_CLKSRC) & WC_PY_CLKSRC_DISP1) ?
	       connector_status_connected : connector_status_disconnected;
}

const struct drm_connector_funcs wildcat_conn1_funcs = {
	.detect			= wildcat_conn1_detect,
	.fill_modes		= drm_helper_probe_single_connector_modes,
	.destroy		= drm_connector_cleanup,
	.reset			= wildcat_conn_reset,
	.atomic_duplicate_state	= wildcat_conn_duplicate_state,
	.atomic_destroy_state	= wildcat_conn_destroy_state,
	.atomic_set_property	= wildcat_conn_set_property,
	.atomic_get_property	= wildcat_conn_get_property,
};

/*
 * Does a userspace DRM master own the device right now?
 *
 * Exactly the test drm_master_internal_acquire() makes.  That helper is
 * EXPORT_SYMBOL'd but declared only in drivers/gpu/drm/drm_internal.h, and both
 * fields it reads are public (include/drm/drm_device.h), so the test is made
 * here rather than reaching into a private header.  Unlike the helper this
 * returns with the mutex DROPPED: the caller only needs the answer, not the
 * exclusion, because a master that appears immediately afterwards is a master
 * whose own first commit will repaint anyway.
 */
static bool wc_userspace_master_owns(struct drm_device *dev)
{
	bool owned;

	mutex_lock(&dev->master_mutex);
	owned = dev->master != NULL;
	mutex_unlock(&dev->master_mutex);
	return owned;
}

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

	/*
	 * THE CONSOLE MUST NOT WRITE A SCANOUT BUFFER SOMEBODY ELSE OWNS.
	 *
	 * fbcon shares IMAGE0 with whoever is drawing into it -- wc3d_plan_target's
	 * display target is at VRAM offset 0, which is also where the fbdev
	 * framebuffer is flushed -- and in 6.12 nothing upstream keeps the two
	 * apart.  drm_fb_helper_fb_dirty() calls .dirty from its damage worker with
	 * no ownership test whatsoever; the drm_master_internal_acquire() guards in
	 * drm_fb_helper.c sit on setcmap, pan, blank and restore, never on damage.
	 * So one printk or one `echo > /dev/tty0` blits shmem console pixels into
	 * the render target, on a workqueue, at a moment neither side chose.
	 *
	 * Measured before this guard existed: with `echo > /dev/tty0` looping,
	 * tests/wc3dscene -F 3 -C failed 5 runs in 8, its viewport fill coming back
	 * as console pixels instead of the last quad's colour.  Xorg's screen is
	 * exposed to exactly the same overwrite.
	 *
	 * The in-kernel console client is the side that yields, and it can be told
	 * apart for free: drm_fbdev_shmem_helper_fb_dirty passes file_priv == NULL,
	 * while every userspace DIRTYFB arrives from drm_mode_dirtyfb_ioctl with a
	 * real file.  So this cannot affect Xorg's own damage.
	 *
	 * Skipped console damage is DROPPED, not deferred: the helper has already
	 * consumed the clip, and returning an error to make it retry would trip its
	 * drm_WARN_ONCE.  That is the same thing that happens to console text
	 * written while X owns the screen from another VT -- and it comes back the
	 * same way, because dropping the master runs drm_client_dev_restore(), whose
	 * modeset changes the plane's framebuffer and so repaints the whole console.
	 */
	if (!file_priv && wc_userspace_master_owns(fb->dev)) {
		drm_dbg_kms(fb->dev,
			    "console damage dropped: a DRM master owns the scanout\n");
		return 0;
	}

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
		  WC_FB_CREATE_INFO_ARG
		  const struct drm_mode_fb_cmd2 *mode_cmd)
{
	return drm_gem_fb_create_with_funcs(dev, file, WC_FB_CREATE_INFO_PASS
					    mode_cmd, &wildcat_fb_funcs);
}

static int wildcat_atomic_check(struct drm_device *dev,
			       WC_ATOMIC_STATE *state)
{
	struct wildcat_device *wc = to_wildcat(dev);
	struct drm_crtc *crtc;
	struct drm_crtc_state *crtc_state;
	struct drm_connector *connector;
	struct drm_connector_state *old_conn, *new_conn;
	int i;

	for_each_oldnew_connector_in_state(state, connector, old_conn, new_conn, i) {
		if (!new_conn->crtc || to_wc_conn_state(old_conn)->dpms ==
		    to_wc_conn_state(new_conn)->dpms)
			continue;
		if (wc_engine_is_wedged(wc))
			return -EIO;
		crtc_state = drm_atomic_get_crtc_state(state, new_conn->crtc);
		if (IS_ERR(crtc_state))
			return PTR_ERR(crtc_state);
		/* The simple-pipe CRTC check adds its primary plane, so update
		 * also runs for a connector-only power-state change.
		 */
	}
	for_each_new_crtc_in_state(state, crtc, crtc_state, i) {
		if (crtc_state->gamma_lut &&
		    (!wc->truecolor || crtc_state->gamma_lut->length !=
		     WC_GAMMA_SIZE * sizeof(struct drm_color_lut)))
			return -EINVAL;
		if (crtc_state->color_mgmt_changed && wc_engine_is_wedged(wc))
			return -EIO;
	}
	return drm_atomic_helper_check(dev, state);
}

const struct drm_mode_config_funcs wildcat_mode_config_funcs = {
	.fb_create	= wildcat_fb_create,
	.atomic_check	= wildcat_atomic_check,
	.atomic_commit	= drm_atomic_helper_commit,
};
