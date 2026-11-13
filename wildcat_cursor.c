// SPDX-License-Identifier: GPL-2.0
#include "wildcat_kms.h"

/* ========================= hardware cursor plane ==========================
 *
 * A 32x32 4bpp RAMDAC sprite (per docs/04-display-and-modeset.md section 4.14,
 * RE'd from kernel WCDrmCursor@0x22c0a + DDX wccursor.c). Cursor motion writes
 * only CURSOR_POSITION — it touches ZERO framebuffer pixels, so it cannot leave
 * traces the way a software cursor composited into the scanned-out buffer does.
 * Registers are written under the running GSR (gsr_main, which already selects
 * both cougars); we never emit the vendor's broadcast 0x10f01ff (fatal-with-
 * FIFO on XVR-1200). Serialized against the scanout register path by irq_lock. */

/* The two-pipe RAMDACs are independent. Drain uploads before changing the
 * route and keep the IRQ away from routed registers until it is restored.
 * The established single-head cursor fast path still takes irq_lock only.
 */
static unsigned int wc_cursor_head(struct wildcat_device *wc,
				   struct drm_plane *plane)
{
	return wc->dual_head && plane == &wc->cursor1;
}

static bool wc_cursor_lock(struct wildcat_device *wc, struct drm_plane *plane,
			   unsigned long *flags)
{
	if (wc->dual_head) {
		mutex_lock(&wc->dma_mutex);
		wc_engine_lock(wc);
		wc_ring_drain(wc);
		if (wc_engine_is_wedged(wc)) {
			wc_dma_unlock(wc);
			return false;
		}
		wc_gsr_park(wc, wc_head_route(wc_cursor_head(wc, plane)));
		return true;
	}
	spin_lock_irqsave(&wc->irq_lock, *flags);
	if (wc_engine_is_wedged(wc)) {
		spin_unlock_irqrestore(&wc->irq_lock, *flags);
		return false;
	}
	return true;
}

static void wc_cursor_unlock(struct wildcat_device *wc, unsigned long flags)
{
	if (wc->dual_head) {
		wc_gsr_unpark(wc);
		wc_dma_unlock(wc);
	} else {
		spin_unlock_irqrestore(&wc->irq_lock, flags);
	}
}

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
				WC_ATOMIC_STATE *state)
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
				  WC_ATOMIC_STATE *state)
{
	struct wildcat_device *wc = to_wildcat(plane->dev);
	struct drm_plane_state *new =
		drm_atomic_get_new_plane_state(state, plane);
	struct drm_plane_state *old =
		drm_atomic_get_old_plane_state(state, plane);
	struct drm_shadow_plane_state *shadow;
	u32 *shape = wc_cursor_head(wc, plane) ? wc->cursor_shape1 : wc->cursor_shape;
	unsigned long flags = 0;

	if (!new->fb || !new->visible) {
		if (!wc_cursor_lock(wc, plane, &flags))
			return;
		writel(WC_CURSOR_OFF, wc->regs + WC_CG_CURSOR_POS);
		wc_cursor_unlock(wc, flags);
		return;
	}
	shadow = to_drm_shadow_plane_state(new);
	if (!wc_cursor_lock(wc, plane, &flags))
		return;
	/* New image (fb identity changed) -> rebuild + reload the sprite RAM;
	 * a pure move keeps the shape and only rewrites CTRL/POSITION. */
	if (!old || old->fb != new->fb) {
		wc_cursor_build(shape, shadow->data[0].vaddr,
				new->fb->pitches[0],
				new->fb->width, new->fb->height);
		wc_cursor_load(wc, shape, 0x00ffffff, 0x00000000);
	}
	wc_cursor_move(wc, new->crtc_x, new->crtc_y);
	wc_cursor_unlock(wc, flags);
}

static void wildcat_cursor_disable(struct drm_plane *plane,
				   WC_ATOMIC_STATE *state)
{
	struct wildcat_device *wc = to_wildcat(plane->dev);
	unsigned long flags = 0;

	if (!wc_cursor_lock(wc, plane, &flags))
		return;
	writel(WC_CURSOR_OFF, wc->regs + WC_CG_CURSOR_POS);
	wc_cursor_unlock(wc, flags);
}

/* Async plane update: a cursor MOVE (position only, same fb) applies in place
 * without a full blocking atomic commit + its commit-tail waits. Without this,
 * every mouse move is a synchronous commit and the pointer lags badly (X's
 * input thread blocks per move -> "system too slow"). Image changes (fb
 * differs) are rejected here so they take the regular sync path (which reloads
 * the shape RAM). */
static int wildcat_cursor_async_check(struct drm_plane *plane,
				      WC_ATOMIC_STATE *state
				      WC_ASYNC_CHECK_FLIP_ARG)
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
	crtc_state = drm_atomic_get_new_crtc_state(state, new->crtc);
	if (!crtc_state || !crtc_state->active)
		return -EINVAL;
	return drm_atomic_helper_check_plane_state(new, crtc_state,
			DRM_PLANE_NO_SCALING, DRM_PLANE_NO_SCALING, true, true);
}

static void wildcat_cursor_async_update(struct drm_plane *plane,
					WC_ATOMIC_STATE *state)
{
	struct wildcat_device *wc = to_wildcat(plane->dev);
	struct drm_plane_state *new =
		drm_atomic_get_new_plane_state(state, plane);
	unsigned long flags = 0;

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

	if (!wc_cursor_lock(wc, plane, &flags))
		return;
	/* async_check only guarantees visibility is UNCHANGED, so a move between
	 * two off-screen positions arrives here with new->visible==false. Match
	 * the sync path (wildcat_cursor_update) and hide, rather than let
	 * wc_cursor_move re-show a clipped sliver of a cursor that should be off. */
	if (new->visible)
		wc_cursor_move(wc, new->crtc_x, new->crtc_y);
	else
		writel(WC_CURSOR_OFF, wc->regs + WC_CG_CURSOR_POS);
	wc_cursor_unlock(wc, flags);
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
const u64 wildcat_modifiers[] = {
	DRM_FORMAT_MOD_LINEAR,
	DRM_FORMAT_MOD_INVALID,
};

/* Attach a HW cursor plane to the simple-pipe CRTC. Soft-fails to SW cursor. */
static void wc_cursor_init_head(struct wildcat_device *wc, unsigned int head)
{
	struct drm_device *dev = &wc->drm;
	struct drm_crtc *crtc = head ? &wc->pipe1.crtc : &wc->pipe.crtc;
	struct drm_plane *plane = head ? &wc->cursor1 : &wc->cursor;
	int ret;

	ret = drm_universal_plane_init(dev, plane, drm_crtc_mask(crtc),
			&wildcat_cursor_plane_funcs, wildcat_cursor_formats,
			ARRAY_SIZE(wildcat_cursor_formats), wildcat_modifiers,
			DRM_PLANE_TYPE_CURSOR, "cursor-%u", head);
	if (ret) {
		drm_warn(dev, "head %u cursor plane init failed (%d); SW cursor\n",
			 head, ret);
		return;
	}
	drm_plane_helper_add(plane, &wildcat_cursor_helper_funcs);
	crtc->cursor = plane;
}

void wildcat_cursor_init(struct wildcat_device *wc)
{
	wc_cursor_init_head(wc, 0);
	if (wc->dual_head)
		wc_cursor_init_head(wc, 1);
	wc->drm.mode_config.cursor_width = WC_CURSOR_SIZE;
	wc->drm.mode_config.cursor_height = WC_CURSOR_SIZE;
}

/* Caller holds all modeset locks; shape is cached independently of the FB. */
void wc_cursor_recover(struct wildcat_device *wc)
{
	struct drm_plane_state *state = wc->cursor.state;
	unsigned long flags;

	if (!state)
		return;
	spin_lock_irqsave(&wc->irq_lock, flags);
	if (!wc_engine_is_wedged(wc)) {
		if (state->fb && state->visible) {
			wc_cursor_load(wc, wc->cursor_shape, 0x00ffffff, 0);
			wc_cursor_move(wc, state->crtc_x, state->crtc_y);
		} else {
			writel(WC_CURSOR_OFF, wc->regs + WC_CG_CURSOR_POS);
		}
	}
	spin_unlock_irqrestore(&wc->irq_lock, flags);
}
