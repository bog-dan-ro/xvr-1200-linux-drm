// SPDX-License-Identifier: GPL-2.0
/*
 * Head-1 first light: experiment E1 (lab instrument, debugfs wildcat_two_pipe).
 *
 * The XVR-1200 rests as ONE pipe of two Cougars driving head 0
 * (ifb_attach@0x00102018 stores dwNumPipes = 1).  Head 1 exists only in the
 * vendor's other topology, two pipes of one Cougar each, reached in Solaris by
 * jfb_change_pipe_config@0x00119f98 (ioctl 0x4a4b): dwNumPipes = 2,
 * dwNumCougars = 1, then jfb_init = ProgramClocks3 + Init3 -- a full
 * destructive machine start -- and a mode set per pipe.
 *
 *   echo 1 > wildcat_two_pipe   quiesce like wc_recovery_worker, replay the
 *                               start with the two-pipe words, mode-set pipe 0
 *                               (head 0) and pipe 1 (head 1) at the committed
 *                               1920x1080@60, upload the console to both
 *                               Cougars; the engine stays off (no microcode,
 *                               DMA blocked, bus mastering off)
 *   echo 0 > wildcat_two_pipe   replay the proven single-pipe start, reload
 *                               the microcode and redo the normal mode set
 *   echo 2 > wildcat_two_pipe   repaint the console into Cougar 1 (head 1)
 *                               alone, under pipe 1's Main route 0x010f0202
 *   echo 3 > wildcat_two_pipe   the same into Cougar 0 alone (0x010f0101)
 *   echo 4 > wildcat_two_pipe   E2, the engine: what jfb_change_pipe_config
 *                               does after the mode sets -- bus mastering,
 *                               the pass-through microcode -- then the 2D
 *                               machine state (pipeline routing to both
 *                               Cougars) and a console repaint, which now
 *                               takes the DMA image-write path
 *   echo 5 > wildcat_two_pipe   (after 4) RHEL3's first-call fast clear of
 *                               the whole framebuffer, then an engine repaint
 *   echo 6 > wildcat_two_pipe   (after 4) the per-mode fast clear with twice
 *                               the rows, then an engine repaint
 *   echo 7 > wildcat_two_pipe   (after 4) the X server's ControlPlanesFill of
 *                               planes 0x0f and 0x10 over the screen, repaint
 *   echo 11 > wildcat_two_pipe  as 7, inside its colour mode 0x2200040d
 *   echo 8 > wildcat_two_pipe   as 1, but both pipes at CEA 1280x720@60
 *   echo 9 > wildcat_two_pipe   as 1, but both pipes at CEA 1920x1080@30
 *   echo 10 > wildcat_two_pipe  as 1, but both pipes at DMT 1280x1024@60
 *   cat wildcat_two_pipe        state, and per-Cougar registers + MISR
 *
 * Every register value comes from /solaris9/jfb; the two-pipe deltas are
 * listed in findings/phase6_kms/head1_first_light_2026-11-08.md.  X must be
 * down: the instrument refuses while a DRM master or any GPU resource exists.
 *
 * Head 1 is NOT a DRM CRTC here.  The end state is a second CRTC + connector
 * any KMS client can drive; this file only establishes what the hardware does.
 */
#include <linux/debugfs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include "wildcat_kms.h"
#include "wildcat_reinit.h"

bool wc_two_pipe_active(const struct wildcat_device *wc)
{
	return READ_ONCE(wc->two_pipe);
}

#ifdef SPARC64_HAVE_GUARDED_MMIO

#define WC_2P_MISR_VALID	0x80000000u
#define WC_2P_MISR_SIG		0x3fffffffu	/* jfb_get_misr@0x001234ec */

/* aPipes[p] for N = 1 (DetermineConfiguration3@0x00118280):
 * Main = 0x010f0000 | 1 << (p + 8) | 1 << p, Load = 0x010f0000 | 0x101 << p,
 * Slave = 0 -- for one Cougar per pipe Main == Load. */
static u32 wc_2p_route(u32 pipe)
{
	return WC_GSR_ROUTE_BASE | WC_GSR_ROUTE_COUGAR(pipe);
}

static bool wc_2p_owned(struct wildcat_device *wc)
{
	bool owned;

	mutex_lock(&wc->drm.master_mutex);
	owned = wc->drm.master != NULL;
	mutex_unlock(&wc->drm.master_mutex);
	return owned;
}

static bool wc_2p_resources_held(struct wildcat_device *wc)
{
	return wc->tex.num_allocs || !list_empty(&wc->render_targets) ||
	       wc->scanout_lease.active || wc->context3d.target_owner ||
	       wc->context3d.double_buffer_owner ||
	       wc->context3d.hidden_draw_count || wc->context3d.msaa_owner ||
	       wc->context3d.accum_owner || wc->context3d.fastclear_owner;
}

static int wc_2p_rd(struct wildcat_device *wc, u32 off, u32 *v)
{
	if (sparc64_readl_guarded(wc->regs + off, v)) {
		wc_engine_wedge(wc, "guarded two-pipe register read");
		return -EIO;
	}
	return 0;
}

/* The same software reset the recovery worker does after a replay. */
static void wc_2p_reset_software(struct wildcat_device *wc)
{
	unsigned long flags;

	wc_ucode_clear_geometry(wc);
	spin_lock_irqsave(&wc->irq_lock, flags);
	WRITE_ONCE(wc->submit_seq_failed, wc->submit_seq_next);
	wc->ring_tail = wc->ring_head;
	memset(wc->ring_job, 0, sizeof(wc->ring_job));
	wc->ring_held = false;
	wc->ring_held_cb = 0;
	wc->ring_held_seq = 0;
	wc->ring_held_flushed = false;
	wc->swap_vrt_armed = false;
	wc->subsys_stormed = false;
	wc->subsys_noleaf_run = 0;
	wc->gsr_park_depth = 0;
	wc->vblank_polling = false;
	wc->texcopy_irq_masked = false;
	wc->texcopy_ring_queued = 0;
	wc->gsr_shadow = 0;
	wc->dma_irq_seen = false;
	wc->context3d = (struct wc_3d_context) { 0 };
	wc->ucode_mode = DRM_WILDCAT_UCODE_NONE;
	wc->raw_dma_blocked = true;
	atomic_set(&wc->engine_wedged, 0);
	writel(wc_intr_enable_mask(wc), wc->regs + WC_INTR_STATUS);
	readl(wc->regs + WC_INTR_STATUS);
	spin_unlock_irqrestore(&wc->irq_lock, flags);
}

/*
 * Quiesce and replay ProgramClocks3 + Init3 for the topology in s->two_pipe.
 * Caller holds the modeset locks, render_target_mutex, dma_mutex and the
 * engine lock.  On failure the engine is left latched wedged with the
 * breadcrumb set: the board needs a reboot, as after a failed recovery.
 */
static int wc_2p_replay(struct wildcat_device *wc, struct pci_dev *fn1)
{
	struct pci_dev *pdev = to_pci_dev(wc->drm.dev);
	struct wc_reinit_state *s = wc->two_pipe_reinit;
	u32 value;
	int ret;

	ret = sparc64_readl_guarded(wc->regs + 0x3004, &value);
	if (!ret)
		ret = sparc64_readl_guarded(wc->regs + WC_STATUS, &value);
	if (ret)
		return ret;
	/* As in the worker: the latch keeps the IRQ and every producer out of
	 * MMIO while the machine is restarted under them. */
	atomic_set(&wc->engine_wedged, 1);
	wc_thermal_monitor_stop(wc, true);
	synchronize_irq(pdev->irq);
	pci_clear_master(pdev);
	pci_clear_master(fn1);
	wc_mark_write(pdev, WC_MARK_WEDGED);
	drm_warn(&wc->drm, "two-pipe: %s machine start (ProgramClocks3 + Init3)\n",
		 s->two_pipe ? "TWO-PIPE" : "single-pipe");
	s->error = 0;
	ret = wc_reinit_clocks(s);
	if (!ret)
		ret = wc_reinit_startup(s);
	if (ret) {
		drm_err(&wc->drm, "two-pipe: machine start failed (%d); wedge stays latched, reboot\n",
			ret);
		return ret;
	}
	wc_2p_reset_software(wc);
	return 0;
}

/* Poll CG_CSR DONE on each Cougar in turn: wc_rop_wait() alone reads only the
 * Cougar the resting route selects for reads. */
static int wc_2p_wait_each(struct wildcat_device *wc)
{
	int c, ret = 0;

	for (c = 0; c < 2; c++) {
		wc_gsr_park(wc, wc_2p_route(c));
		if (!wc_rop_wait(wc->regs)) {
			drm_err(&wc->drm, "two-pipe: Cougar %d engine did not go idle\n", c);
			ret = -ETIMEDOUT;
		}
		wc_gsr_unpark(wc);
	}
	return ret;
}

/* Ring retirement covers source DMA; the resting GSR reads Cougar 0.
 * Mode programming changes timing and descriptors, so wait for both engines
 * under the producer locks. All routed reads here are guarded. A busy timeout
 * refuses the mode change without attempting a reset or clearing a wedge.
 */
int wc_dual_head_wait_idle(struct wildcat_device *wc)
{
	unsigned int head;
	int ret;
	u32 csr;

	WC_ENGINE_ASSERT(wc);
	for (head = 0; head < 2; head++) {
		ktime_t deadline = ktime_add_ms(ktime_get(), 2000);

		if (wc_engine_is_wedged(wc))
			return -EIO;
		wc_gsr_park(wc, wc_2p_route(head));
		for (;;) {
			ret = wc_engine_is_wedged(wc) ? -EIO :
				wc_2p_rd(wc, WC_STATUS, &csr);
			if (ret || (csr & WC_STATUS_DONE))
				break;
			if (ktime_compare(ktime_get(), deadline) >= 0) {
				ret = -ETIMEDOUT;
				break;
			}
			usleep_range(100, 300);
		}
		wc_gsr_unpark(wc);
		if (ret) {
			drm_err(&wc->drm, "head %u: engine not idle before modeset (%d)\n",
				head, ret);
			return ret;
		}
	}
	return 0;
}

/* CEA-861 1280x720@60 (74.25 MHz), a mode every television takes. */
static const struct drm_display_mode wc_2p_mode_720p = {
	DRM_MODE("1280x720", DRM_MODE_TYPE_DRIVER, 74250, 1280, 1390, 1430,
		 1650, 0, 720, 725, 730, 750, 0,
		 DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_PVSYNC),
};

/* CEA-861 VIC 34, 1920x1080@30 (74.25 MHz): 1080p60's geometry and blanking at
 * half the pixel rate. */
static const struct drm_display_mode wc_2p_mode_1080p30 = {
	DRM_MODE("1920x1080", DRM_MODE_TYPE_DRIVER, 74250, 1920, 2008, 2052,
		 2200, 0, 1080, 1084, 1089, 1125, 0,
		 DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_PVSYNC),
};

/* VESA DMT 1280x1024@60 (108 MHz). */
static const struct drm_display_mode wc_2p_mode_1280x1024 = {
	DRM_MODE("1280x1024", DRM_MODE_TYPE_DRIVER, 108000, 1280, 1328, 1440,
		 1688, 0, 1024, 1025, 1028, 1066, 0,
		 DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_PVSYNC),
};

/* `override` NULL: both pipes at the committed head-0 mode (1920x1080 148.5
 * MHz required).  Else both pipes at *override; the console framebuffer stays
 * as committed and its top-left shows. */
static int wc_2p_enter(struct wildcat_device *wc,
		       const struct drm_display_mode *override)
{
	struct pci_dev *pdev = to_pci_dev(wc->drm.dev), *fn1;
	struct drm_crtc *crtc = &wc->pipe.crtc;
	struct drm_display_mode mode;
	struct wc_reinit_state *s;
	struct wc_pipe_cfg cfg;
	unsigned long flags;
	bool thermal;
	u32 clksrc = 0, obytes;
	int ret, i;

	if (wc_2p_owned(wc))
		return -EBUSY;	/* X or another master: stop it first */
	fn1 = pci_get_slot(pdev->bus, PCI_DEVFN(PCI_SLOT(pdev->devfn), 1));
	if (!fn1 || fn1->driver) {
		pci_dev_put(fn1);
		return -EBUSY;
	}
	if (!wc->two_pipe_reinit) {
		s = devm_kzalloc(wc->drm.dev, sizeof(*s), GFP_KERNEL);
		if (!s) {
			pci_dev_put(fn1);
			return -ENOMEM;
		}
		s->pdev = pdev;
		s->regs = wc->regs;
		wc->two_pipe_reinit = s;
	}
	s = wc->two_pipe_reinit;

	wc_swap_flush_work_cancel(wc);
	wc_texcopy_witness_cancel(wc);
	drm_modeset_lock_all(&wc->drm);
	ret = -EALREADY;
	if (wc->two_pipe)
		goto unlock_modeset;
	ret = -EIO;
	if (wc_engine_is_wedged(wc))
		goto unlock_modeset;
	ret = -EINVAL;
	if (!crtc->state || !crtc->state->active)
		goto unlock_modeset;
	drm_mode_copy(&mode, &crtc->state->adjusted_mode);
	/* First light runs both heads on one clock, so the question of which
	 * video-PLL bank pipe 1 really uses cannot change the result (plan
	 * section 3 item 3).  The TV's EDID prefers exactly this mode. */
	if (override) {
		drm_mode_copy(&mode, override);
		drm_mode_set_crtcinfo(&mode, 0);
		if (wc_mode_check(wc, &mode) != MODE_OK) {
			drm_err(&wc->drm, "two-pipe: " DRM_MODE_FMT " not admitted\n",
				DRM_MODE_ARG(&mode));
			goto unlock_modeset;
		}
	} else if (mode.hdisplay != 1920 || mode.vdisplay != 1080 ||
	    mode.clock != 148500) {
		drm_err(&wc->drm, "two-pipe: head 0 must be at 1920x1080 148.5 MHz, is " DRM_MODE_FMT "\n",
			DRM_MODE_ARG(&mode));
		goto unlock_modeset;
	}

	mutex_lock(&wc->render_target_mutex);
	mutex_lock(&wc->dma_mutex);
	wc_engine_lock(wc);
	ret = -EBUSY;
	if (wc_2p_resources_held(wc))
		goto unlock_resources;
	wc_ring_drain(wc);
	ret = -EIO;
	if (wc_engine_is_wedged(wc) || !wc_rop_wait(wc->regs))
		goto unlock_resources;

	/* The healthy single-pipe snapshot the restore will replay, taken the
	 * way wc_recovery_init() takes it (it routes to each Cougar). */
	spin_lock_irqsave(&wc->irq_lock, flags);
	s->error = 0;
	ret = wc_reinit_snapshot(s);
	spin_unlock_irqrestore(&wc->irq_lock, flags);
	if (!ret)
		ret = wc_reinit_two_pipe_words(s);
	if (!ret)
		ret = wc_2p_rd(wc, WC_PY_CLKSRC, &clksrc);
	if (ret) {
		drm_err(&wc->drm, "two-pipe: snapshot refused (%d); nothing written\n", ret);
		goto unlock_resources;
	}
	/* jfb_load_sync_regs gates pipe 1's RAMDAC 0x300000 term (0x001210b8)
	 * and the 0x31c0 bit-4 write (0x00121340) on head 1's present bit; with
	 * the monitor asleep the vendor would program head 1 dark. */
	if (!(clksrc & WC_PY_CLKSRC_DISP1)) {
		drm_err(&wc->drm, "two-pipe: 0x31c0 %08x: head 1 not present (monitor in standby?); nothing written\n",
			clksrc);
		ret = -ENODEV;
		goto unlock_resources;
	}
	drm_info(&wc->drm,
		 "two-pipe: 0x31c0 %08x (head0 %s, head1 %s); dual words 6080 %08x 4090 %08x 4490 %08x, core 83 MHz, clkC2 %u\n",
		 clksrc, clksrc & WC_PY_CLKSRC_DISP0 ? "present" : "absent",
		 clksrc & WC_PY_CLKSRC_DISP1 ? "present" : "absent",
		 s->dual_6080, s->dual_4090, s->dual_4490,
		 (u32)wc_reinit_hdr(0x32e8) * 2);

	/* Every refusal is behind us.  Stop vblank delivery and the swap's VRT
	 * demand: with two pipes the second VTG is not frame-locked to the first,
	 * and the routed subsystem line is the OR of both Cougars' leaves.
	 * Neither takes dma_mutex.  The restore's wc_display_recover() turns
	 * vblank back on. */
	if (drm_dev_has_vblank(&wc->drm)) {
		drm_crtc_vblank_off(crtc);
		/* vblank_off zeroes the timestamping mode, which only a modeset
		 * helper restores; every later commit then trips the
		 * drm_vblank.c "uninitialized mode" WARN (run 2, 2026-11-08). */
		drm_calc_timestamping_constants(crtc, &mode);
	}
	wc_vrt_disarm(wc);

	thermal = READ_ONCE(wc->thermal_monitor_active);
	s->two_pipe = true;
	ret = wc_2p_replay(wc, fn1);
	if (ret)
		goto unlock_resources;	/* wedge latched: reboot */
	WRITE_ONCE(wc->two_pipe, true);
	/* Release the producer locks exactly where the recovery worker does
	 * before wc_display_recover(): the mode set's wc_3d_target_update() takes
	 * render_target_mutex and dma_mutex itself (holding them here deadlocked
	 * the first run, 2026-11-08).  Producers stay out: the modeset locks are
	 * held, raw DMA is blocked, no microcode is resident, no client exists. */
	wc_dma_unlock(wc);
	mutex_unlock(&wc->render_target_mutex);

	/* jfb_set_default_video_modes: jfb_video_init for pipe 0, then pipe 1.
	 * DetermineConfiguration3 selects dwClockChannelCRuntimeMultiPipe for
	 * dwSelectedClkGenCFreqTimes2 once the board is not single-pipe. */
	wc_vrt_forget_period(wc);
	for (i = 0; i < 2 && !ret; i++) {
		cfg = (struct wc_pipe_cfg) {
			.pipe = i,
			.n = 1,
			.main = wc_2p_route(i),
			.load = wc_2p_route(i),
			.slave = 0,
			.clkgen_c2 = ((u32)wc_reinit_hdr(0x32e8) << 1) & ~1u,
			.two_pipes = true,
			.adopt = i == 0,
		};
		ret = wc_modeset_pipe(wc, &mode, &cfg);
		if (ret)
			drm_err(&wc->drm, "two-pipe: mode set of pipe %d failed (%d)\n",
				i, ret);
	}
	if (ret)
		goto unlock_modeset;

	/*
	 * The display enable of wc_pipe_enable_state(), for both Cougars at once,
	 * under the modeset locks alone, as there:
	 * the resting route stays 0x010f0103, which write-enables both and reads
	 * Cougar 0, so every later CPU upload (raw DMA is blocked) reaches both
	 * framebuffers -- the plan's inference that both heads then show the same
	 * console (plan section 3 item 1).  The fast clear is sized for ONE Cougar
	 * per pipe: each now holds its head's whole width.
	 */
	wc_write_gsr(wc, wc->gsr_main);
	ret = wc_2p_wait_each(wc);
	if (!ret) {
		wc_fast_clear(wc->regs, wc->width, wc->height, 1);
		ret = wc_2p_wait_each(wc);
	}
	if (ret)
		goto unlock_modeset;
	for (i = 0; i < 4; i++)
		writel(WC_CMC_IMAGE32, wc->regs + WC_COLOR_MODE0 + i * 4);
	obytes = wc->stride_px * wc->height;
	memset_io(wc->fb + wc->buf0, WC_OVERLAY_TRANSPARENT, obytes);
	memset_io(wc->fb + wc->buf1, WC_OVERLAY_TRANSPARENT, obytes);
	readl(wc->regs + WC_DMA_CTRL);
	if (thermal)
		wc_thermal_monitor_start(wc);
	drm_info(&wc->drm, "two-pipe: both pipes set at " DRM_MODE_FMT "; engine off, console uploads by CPU to both Cougars\n",
		 DRM_MODE_ARG(&mode));
	ret = 0;
	goto unlock_modeset;

unlock_resources:
	wc_dma_unlock(wc);
	mutex_unlock(&wc->render_target_mutex);
unlock_modeset:
	drm_modeset_unlock_all(&wc->drm);
	pci_dev_put(fn1);
	if (!ret)
		wildcat_restore_scanout(wc);	/* full console repaint, CPU path */
	return ret;
}

static int wc_2p_leave(struct wildcat_device *wc)
{
	struct pci_dev *pdev = to_pci_dev(wc->drm.dev), *fn1;
	struct wc_reinit_state *s = wc->two_pipe_reinit;
	bool thermal;
	int ret;

	fn1 = pci_get_slot(pdev->bus, PCI_DEVFN(PCI_SLOT(pdev->devfn), 1));
	if (!fn1 || fn1->driver) {
		pci_dev_put(fn1);
		return -EBUSY;
	}
	drm_modeset_lock_all(&wc->drm);
	ret = -EINVAL;
	if (!wc->two_pipe || !s)
		goto unlock_modeset;
	mutex_lock(&wc->render_target_mutex);
	mutex_lock(&wc->dma_mutex);
	wc_engine_lock(wc);
	ret = -EIO;
	wc_ring_drain(wc);	/* E2 may have left image writes in the ring */
	if (wc_engine_is_wedged(wc) || wc_2p_wait_each(wc))
		goto unlock_resources;

	thermal = READ_ONCE(wc->thermal_monitor_active);
	s->two_pipe = false;
	ret = wc_2p_replay(wc, fn1);	/* the proven single-pipe start */
	if (ret)
		goto unlock_resources;
	WRITE_ONCE(wc->two_pipe, false);
	wc->recovery_needs_prime = true;
	pci_set_master(pdev);
	wc_dma_unlock(wc);
	mutex_unlock(&wc->render_target_mutex);

	/* From here on exactly the recovery worker's tail. */
	wc_ucode_load(wc);
	ret = atomic_read(&wc->engine_wedged) ? -EIO : 0;
	if (!ret)
		ret = wc_display_recover(wc);
	if (!ret && !wc->context3d.target.valid && wc->width && wc->height)
		wc_3d_target_update(wc);
	if (!ret && wc->ucode_mode == DRM_WILDCAT_UCODE_GEOMETRY &&
	    wc->context3d.target.valid && !wc->context3d.bootstrap_emitted)
		ret = wc_dma_recovery_prime(wc);
	if (!ret && atomic_read(&wc->engine_wedged))
		ret = -EIO;
	if (!ret) {
		wc_mark_write(pdev, WC_MARK_ACTIVE);
		drm_info(&wc->drm, "two-pipe: single pipe restored (ucode %u)\n",
			 wc->ucode_mode);
	} else {
		atomic_set(&wc->engine_wedged, 1);
		pci_clear_master(pdev);
		wc_mark_write(pdev, WC_MARK_WEDGED);
		drm_err(&wc->drm, "two-pipe: restore failed (%d); wedge latched, reboot\n",
			ret);
	}
	if (thermal && !ret)
		wc_thermal_monitor_start(wc);
	goto unlock_modeset;

unlock_resources:
	wc_dma_unlock(wc);
	mutex_unlock(&wc->render_target_mutex);
unlock_modeset:
	drm_modeset_unlock_all(&wc->drm);
	pci_dev_put(fn1);
	return ret;
}

/*
 * Plan step 4: an upload routed to one Cougar.  The CPU upload stores into
 * BAR0 under whatever route is installed, and run 2 showed that the resting
 * 0x010f0103 reaches Cougar 0 alone (Cougar 1's MISR never moved).  Park on
 * the pipe's own Main word -- the route jfb installs for that pipe's
 * contexts -- and repaint the whole console through the normal dirty-FB
 * commit, which with raw DMA blocked is the CPU path.
 */
static int wc_2p_repaint(struct wildcat_device *wc, u32 pipe)
{
	if (!READ_ONCE(wc->two_pipe) || wc_engine_is_wedged(wc))
		return -EINVAL;
	drm_info(&wc->drm, "two-pipe: console repaint under route %08x (Cougar %u only)\n",
		 wc_2p_route(pipe), pipe);
	wc_gsr_park(wc, wc_2p_route(pipe));
	wildcat_restore_scanout(wc);
	wc_gsr_unpark(wc);
	return 0;
}

/*
 * E2.  Run 2 showed CPU stores through BAR0 reach Cougar 0 only.  The Solaris
 * X server never draws that way in two-pipe mode: sunifbDriverInit emits
 * SetPipelineRouting 0x54000000 | mask << 8 | 0xff0000 | mask with the mask of
 * both pipes' Cougars (3), so every engine primitive lands in both Cougars,
 * and each pipe shows its own window through jfb_display_offset.  After the
 * topology change jfb_change_pipe_config reloads the pass-through microcode
 * (jfb_load_pt_ucode(sc, 0)).  Do the same, install our 2D machine state
 * (wc_2d_machine_state_jfb: colour routing 0x54ff03ff, load routing all), and
 * repaint: with raw DMA unblocked the upload is the image-write DMA path, whose
 * packets carry no routing of their own and follow the state just installed.
 */
static int wc_2p_engine(struct wildcat_device *wc)
{
	struct pci_dev *pdev = to_pci_dev(wc->drm.dev);
	int ret;

	drm_modeset_lock_all(&wc->drm);
	ret = -EINVAL;
	if (!READ_ONCE(wc->two_pipe) || wc_engine_is_wedged(wc))
		goto unlock_modeset;
	pci_set_master(pdev);
	ret = wc_ucode_load_passthrough(wc);
	if (ret || wc->ucode_mode != DRM_WILDCAT_UCODE_PASSTHROUGH ||
	    wc->raw_dma_blocked || wc_engine_is_wedged(wc)) {
		drm_err(&wc->drm, "two-pipe: pass-through microcode did not load (%d, mode %u)\n",
			ret, wc->ucode_mode);
		ret = ret ?: -EIO;
		goto unlock_modeset;
	}
	mutex_lock(&wc->dma_mutex);
	wc_engine_lock(wc);
	wc_ring_drain(wc);
	wc_write_gsr(wc, wc->gsr_main);
	ret = wc_2p_wait_each(wc);
	if (!ret) {
		wc_2d_machine_state_jfb(wc->regs);
		ret = wc_2p_wait_each(wc);
	}
	wc_dma_unlock(wc);
	if (!ret)
		drm_info(&wc->drm, "two-pipe: engine on (pass-through microcode, 2D routing to both Cougars)\n");
unlock_modeset:
	drm_modeset_unlock_all(&wc->drm);
	if (!ret)
		wildcat_restore_scanout(wc);	/* DMA image writes now */
	return ret;
}

/*
 * Both heads show stray pixels in their lower half after the two-pipe start,
 * and neither a CPU nor an engine repaint removes them, so a hidden plane is
 * involved.  The fast clear is the one writer of those planes, and the driver
 * only ever ran it for two Cougars on one head.  RHEL3's WCClearFrameBuffer
 * @0x1bab3 (findings/phase5_display/phase5_truecolor_re.md) has two branches
 * the port did not take: a first-call clear of the WHOLE framebuffer,
 * W = 0x2000 / (n * 64) and rows = linearFramebufferSize >> 16, and a
 * dual-vertical one that doubles the rows.  Same packet as wc_fast_clear(),
 * explicit pitch and extent.  The caller waits for idle before and after.
 */
static void wc_2p_fast_clear(struct wildcat_device *wc, u32 w, u32 rows,
			     u32 extent_w)
{
	void __iomem *reg = wc->regs + WC_JFB_ENGINE;

	writel(WC_CG_PACKET_HEADER(17), reg); writel(WC_CG_ENVELOPE_OPEN_TOKEN, reg); writel(WC_CG_ENVELOPE_OPEN, reg);
	writel(WC_CG_SET_PIPELINE_ROUTING(0xff0303u), reg); writel(WC_CG_LOAD_ROUTING_ALL, reg);
	writel(WC_CG_LOAD(0x61, CG_DEPTH) | WC_CG_LOAD(0x61, CG_PCI_FG_COLOR), reg);
	writel(0, reg); writel(0, reg);
	writel(WC_CG_LOAD_RANGE(0x64, CG_PLSCTRL, CG_ACCUMBUFBASE), reg);
	writel(0x00000098, reg);	/* CG_PLSCTRL: fast-clear mode */
	writel(w << 16, reg);		/* CG_ACCUMBUFBASE: tile pitch */
	writel(0x11000000, reg); writel(0, reg);
	writel(rows << 16 | extent_w, reg);
	writel(WC_CG_LOAD(0x64, CG_PLSCTRL), reg); writel(0x02000104, reg);
	writel(WC_CG_ENVELOPE_CLOSE, reg); writel(WC_CG_ENVELOPE_CLOSE_TOKEN, reg);
}

/*
 * The Solaris X server never uses that fast clear.  ifbClearScreen@0001911c
 * (/solaris9/ddxSUNWjfb.so.1_32) initialises a screen with ControlPlanesFill
 * (Cougar opcode 0x13: enable mask 23:16, data 15:8, then origin and extent)
 * of planes 0x0f and 0x10 with data 0 over the WHOLE screen rectangle in
 * pixels -- 0x130f0000 / 0x13100000 at 000192b8 / 000192c4 -- with its context
 * colour mode at 0x2200040d, then three RectangleFills.  No pitch, no tile
 * arithmetic, so nothing for a one-Cougar pipe to get wrong.  Framing as
 * wc3d_build_fastclear_quiesce(); `plsctrl` additionally brackets the fills
 * with the X server's colour mode and restores the normal 0x02000104.
 */
static void wc_2p_control_planes_fill(struct wildcat_device *wc, bool plsctrl)
{
	void __iomem *reg = wc->regs + WC_JFB_ENGINE;
	u32 extent = (u32)wc->height << 16 | wc->width;

	/* body words: framing 4 + two fills x 3 + closing 2 = 12, +4 bracket */
	writel(WC_CG_PACKET_HEADER(plsctrl ? 16 : 12), reg);
	writel(WC_CG_ENVELOPE_OPEN_TOKEN, reg); writel(WC_CG_ENVELOPE_OPEN, reg);
	writel(WC_CG_ROUTING_BROADCAST, reg); writel(WC_CG_LOAD_ROUTING_ALL, reg);
	if (plsctrl) {
		writel(WC_CG_LOAD(0x64, CG_PLSCTRL), reg); writel(0x2200040d, reg);
	}
	writel(WC_CG_CONTROL_PLANES_FILL | 0x000f0000, reg); writel(0, reg); writel(extent, reg);
	writel(WC_CG_CONTROL_PLANES_FILL | 0x00100000, reg); writel(0, reg); writel(extent, reg);
	if (plsctrl) {
		writel(WC_CG_LOAD(0x64, CG_PLSCTRL), reg); writel(0x02000104, reg);
	}
	writel(WC_CG_ENVELOPE_CLOSE, reg); writel(WC_CG_ENVELOPE_CLOSE_TOKEN, reg);
}

static int wc_2p_planes_variant(struct wildcat_device *wc, bool plsctrl)
{
	int ret;

	drm_modeset_lock_all(&wc->drm);
	ret = -EINVAL;
	if (!READ_ONCE(wc->two_pipe) || wc_engine_is_wedged(wc) ||
	    wc->ucode_mode != DRM_WILDCAT_UCODE_PASSTHROUGH)
		goto unlock_modeset;
	mutex_lock(&wc->dma_mutex);
	wc_engine_lock(wc);
	wc_ring_drain(wc);
	wc_write_gsr(wc, wc->gsr_main);
	ret = wc_2p_wait_each(wc);
	if (!ret) {
		drm_info(&wc->drm, "two-pipe: ControlPlanesFill 0x0f/0x10 data 0 over %ux%u%s\n",
			 wc->width, wc->height, plsctrl ? ", colour mode 0x2200040d" : "");
		wc_2p_control_planes_fill(wc, plsctrl);
		ret = wc_2p_wait_each(wc);
	}
	wc_dma_unlock(wc);
unlock_modeset:
	drm_modeset_unlock_all(&wc->drm);
	if (!ret)
		wildcat_restore_scanout(wc);	/* engine repaint */
	return ret;
}

static int wc_2p_clear_variant(struct wildcat_device *wc, unsigned int v)
{
	u32 fifow = wc->width <= 1024 ? 0x400 : wc->width <= 2048 ? 0x800 : 0x1000;
	u32 w, rows, extent_w;
	int ret;

	if (v == 5) {		/* the whole framebuffer, n = 1 */
		w = 0x2000 / 64;
		rows = (u32)(pci_resource_len(to_pci_dev(wc->drm.dev), 0) >> 16);
	} else {		/* per mode, n = 1, twice the rows */
		w = (fifow + 0x1f) >> 5;
		rows = wc->height * 2;
	}
	extent_w = w * 64;
	drm_modeset_lock_all(&wc->drm);
	ret = -EINVAL;
	if (!READ_ONCE(wc->two_pipe) || wc_engine_is_wedged(wc) ||
	    wc->ucode_mode != DRM_WILDCAT_UCODE_PASSTHROUGH || rows > 0xffff)
		goto unlock_modeset;
	mutex_lock(&wc->dma_mutex);
	wc_engine_lock(wc);
	wc_ring_drain(wc);
	wc_write_gsr(wc, wc->gsr_main);
	ret = wc_2p_wait_each(wc);
	if (!ret) {
		drm_info(&wc->drm, "two-pipe: fast clear variant %u: pitch %u tiles, extent %08x\n",
			 v, w, rows << 16 | extent_w);
		wc_2p_fast_clear(wc, w, rows, extent_w);
		ret = wc_2p_wait_each(wc);
	}
	wc_dma_unlock(wc);
unlock_modeset:
	drm_modeset_unlock_all(&wc->drm);
	if (!ret)
		wildcat_restore_scanout(wc);	/* engine repaint */
	return ret;
}

/* One Cougar's display registers and MISR, under its own route.  Only offsets
 * with a prior successful read on this board, all guarded. */
static int wc_2p_show_cougar(struct seq_file *m, struct wildcat_device *wc,
			     int c)
{
	u32 csr, vtg, ramdac, resolver, line0, line1, sync, misr = 0;
	u64 elapsed_ns = 0, start;
	int ret, t;

	wc_gsr_park(wc, wc_2p_route(c));
	ret = wc_2p_rd(wc, WC_STATUS, &csr);
	if (!ret)
		ret = wc_2p_rd(wc, WC_CG_VTG_CTRL, &vtg);
	if (!ret)
		ret = wc_2p_rd(wc, WC_CG_RAMDAC_CTRL, &ramdac);
	if (!ret)
		ret = wc_2p_rd(wc, WC_CG_RESOLVER, &resolver);
	if (!ret)
		ret = wc_2p_rd(wc, WC_DPMS_STATE, &sync);
	if (!ret)
		ret = wc_2p_rd(wc, WC_CG_FRAME_LINE, &line0);
	start = ktime_get_ns();
	if (wc->dual_head)
		usleep_range(100000, 101000);
	else
		udelay(250);
	if (!ret)
		ret = wc_2p_rd(wc, WC_CG_FRAME_LINE, &line1);
	elapsed_ns = ktime_get_ns() - start;
	/* jfb_get_misr: poke 0 to arm, flush through PY_DMACSR, read bit 31 */
	if (!ret && sparc64_writel_guarded(wc->regs + WC_MISR, 0)) {
		wc_engine_wedge(wc, "guarded two-pipe MISR arm");
		ret = -EIO;
	}
	if (!ret)
		readl(wc->regs + WC_DMA_CTRL);
	for (t = 0; !ret && t < 400; t++) {
		ret = wc_2p_rd(wc, WC_MISR, &misr);
		if (ret || (misr & WC_2P_MISR_VALID))
			break;
		usleep_range(200, 400);
	}
	wc_gsr_unpark(wc);
	if (ret)
		return ret;
	seq_printf(m, "cougar %d: cg_csr %08x vtg %08x ramdac %08x resolver %08x frame_line %08x -> %08x misr %08x sig %08x%s\n",
		   c, csr, vtg, ramdac, resolver, line0, line1, misr,
		   misr & WC_2P_MISR_SIG,
		   (misr & WC_2P_MISR_VALID) ? "" : " (never went valid)");
	seq_printf(m, "sync %d: %u\n", c, sync);
	if (wc->dual_head) {
		struct drm_crtc *crtc = c ? &wc->pipe1.crtc : &wc->pipe.crtc;
		const struct drm_display_mode *mode = &crtc->state->adjusted_mode;

		seq_printf(m, "timing %d: elapsed_ns %llu clock_khz %d htotal %d vtotal %d active %u dpms %u\n",
			   c, elapsed_ns, mode->clock, mode->htotal, mode->vtotal,
			   crtc->state->active, c ? wc->display_dpms1 : wc->display_dpms);
	}
	return 0;
}

static int wc_2p_show(struct seq_file *m, void *unused)
{
	struct wildcat_device *wc = m->private;
	u32 gsr, clksrc;
	int ret = 0, c;

	seq_printf(m, "two_pipe %u wedged %u ucode %u raw_dma_blocked %u\n",
		   READ_ONCE(wc->two_pipe), !!atomic_read(&wc->engine_wedged),
		   wc->ucode_mode, wc->raw_dma_blocked);
	if (wc_engine_is_wedged(wc))
		return 0;
	drm_modeset_lock_all(&wc->drm);
	mutex_lock(&wc->dma_mutex);
	wc_engine_lock(wc);
	wc_ring_drain(wc);
	if (wc_engine_is_wedged(wc))
		goto out;
	if (wc_2p_resources_held(wc) || READ_ONCE(wc->texcopy_irq_masked)) {
		seq_puts(m, "GPU resources held: per-Cougar reads skipped\n");
		goto out;
	}
	ret = wc_2p_rd(wc, WC_CG_GSR, &gsr);
	if (!ret)
		ret = wc_2p_rd(wc, WC_PY_CLKSRC, &clksrc);
	if (ret)
		goto out;
	seq_printf(m, "gsr %08x py_clksrc %08x\n", gsr, clksrc);
	/* In one pipe a Cougar alone is half a frame and its routed MISR never
	 * went valid (wildcat_debugfs_misr); only route per Cougar with two. */
	for (c = 0; c < (READ_ONCE(wc->two_pipe) ? 2 : 0) && !ret; c++)
		ret = wc_2p_show_cougar(m, wc, c);
out:
	wc_dma_unlock(wc);
	drm_modeset_unlock_all(&wc->drm);
	return ret;
}

static int wc_2p_open(struct inode *inode, struct file *file)
{
	return single_open(file, wc_2p_show, inode->i_private);
}

static ssize_t wc_2p_write(struct file *file, const char __user *ubuf,
			   size_t len, loff_t *ppos)
{
	struct seq_file *m = file->private_data;
	struct wildcat_device *wc = m->private;
	unsigned int v;
	int ret;

	ret = kstrtouint_from_user(ubuf, len, 0, &v);
	if (ret)
		return ret;
	switch (v) {
	case 0:
		ret = wc_2p_leave(wc);
		break;
	case 1:
		ret = wc_2p_enter(wc, NULL);
		break;
	case 2:
	case 3:
		ret = wc_2p_repaint(wc, v == 2 ? 1 : 0);
		break;
	case 4:
		ret = wc_2p_engine(wc);
		break;
	case 5:
	case 6:
		ret = wc_2p_clear_variant(wc, v);
		break;
	case 7:
	case 11:
		ret = wc_2p_planes_variant(wc, v == 11);
		break;
	case 8:
		ret = wc_2p_enter(wc, &wc_2p_mode_720p);
		break;
	case 9:
		ret = wc_2p_enter(wc, &wc_2p_mode_1080p30);
		break;
	case 10:
		ret = wc_2p_enter(wc, &wc_2p_mode_1280x1024);
		break;
	default:
		return -EINVAL;
	}
	return ret ? ret : len;
}

static const struct file_operations wc_2p_fops = {
	.owner = THIS_MODULE,
	.open = wc_2p_open,
	.read = seq_read,
	.write = wc_2p_write,
	.llseek = seq_lseek,
	.release = single_release,
};

static const struct file_operations wc_heads_fops = {
	.owner = THIS_MODULE,
	.open = wc_2p_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

/* ===================== dual_head=1: the topology for good =====================
 *
 * The lab sequence above, made permanent: chosen at probe before any mode set,
 * restored to one pipe at unload so the next load (or the firmware) meets the
 * board it expects.  Recipe, all proven with the instrument (findings/phase6_kms/
 * head1_first_light_2026-11-08.md sections 3-7): the two-pipe machine start,
 * the pass-through microcode (as jfb_change_pipe_config reloads it), our 2D
 * machine state, a mode set per pipe, the control planes filled per head, and
 * every pixel through the engine with the head's own pipeline routing.
 */
static void wc_dh_fast_clear(void __iomem *regs, u32 mask, u32 w, u32 h)
{
	void __iomem *reg = regs + WC_JFB_ENGINE;
	u32 fifow = w <= 1024 ? 0x400 : w <= 2048 ? 0x800 : 0x1000;
	u32 tiles = (fifow + 0x1f) >> 5;	/* one Cougar per pipe */

	writel(WC_CG_PACKET_HEADER(17), reg); writel(WC_CG_ENVELOPE_OPEN_TOKEN, reg); writel(WC_CG_ENVELOPE_OPEN, reg);
	writel(WC_CG_SET_PIPELINE_ROUTING(0xff0000u | mask << 8 | mask), reg);
	writel(WC_CG_SET_PIPELINE_LOAD_ROUTING(mask), reg);
	writel(WC_CG_LOAD(0x61, CG_DEPTH) | WC_CG_LOAD(0x61, CG_PCI_FG_COLOR), reg);
	writel(0, reg); writel(0, reg);
	writel(WC_CG_LOAD_RANGE(0x64, CG_PLSCTRL, CG_ACCUMBUFBASE), reg);
	writel(0x00000098, reg);	/* CG_PLSCTRL: fast-clear mode */
	writel(tiles << 16, reg);	/* CG_ACCUMBUFBASE: tile pitch */
	writel(0x11000000, reg); writel(0, reg);
	writel(h << 16 | tiles * 64, reg);
	writel(WC_CG_LOAD(0x64, CG_PLSCTRL), reg); writel(0x02000104, reg);
	writel(WC_CG_ENVELOPE_CLOSE, reg); writel(WC_CG_ENVELOPE_CLOSE_TOKEN, reg);
}

/* ifbClearScreen's ControlPlanesFill (section 7 of the findings), one head */
static void wc_dh_control_planes(void __iomem *regs, u32 mask, u32 w, u32 h)
{
	void __iomem *reg = regs + WC_JFB_ENGINE;
	u32 extent = h << 16 | w;

	writel(WC_CG_PACKET_HEADER(12), reg);
	writel(WC_CG_ENVELOPE_OPEN_TOKEN, reg); writel(WC_CG_ENVELOPE_OPEN, reg);
	writel(WC_CG_SET_PIPELINE_ROUTING(0xff0000u | mask << 8 | mask), reg);
	writel(WC_CG_SET_PIPELINE_LOAD_ROUTING(mask), reg);
	writel(WC_CG_CONTROL_PLANES_FILL | 0x000f0000, reg); writel(0, reg); writel(extent, reg);
	writel(WC_CG_CONTROL_PLANES_FILL | 0x00100000, reg); writel(0, reg); writel(extent, reg);
	writel(WC_CG_ENVELOPE_CLOSE, reg); writel(WC_CG_ENVELOPE_CLOSE_TOKEN, reg);
}

/* After a head's mode set: its tag and control planes, on its Cougar only.
 * Takes the producer locks itself; the caller holds the modeset locks. */
int wc_dual_head_init_planes(struct wildcat_device *wc, unsigned int head,
			     u32 w, u32 h)
{
	u32 mask = BIT(head);
	int ret;

	mutex_lock(&wc->dma_mutex);
	wc_engine_lock(wc);
	wc_ring_drain(wc);
	ret = -EIO;
	if (wc_engine_is_wedged(wc))
		goto out;
	wc_write_gsr(wc, wc->gsr_main);
	ret = wc_2p_wait_each(wc);
	if (ret)
		goto out;
	wc_dh_fast_clear(wc->regs, mask, w, h);
	ret = wc_2p_wait_each(wc);
	if (ret)
		goto out;
	wc_dh_control_planes(wc->regs, mask, w, h);
	ret = wc_2p_wait_each(wc);
out:
	wc_dma_unlock(wc);
	return ret;
}

int wc_two_pipe_probe(struct wildcat_device *wc)
{
	struct pci_dev *pdev = to_pci_dev(wc->drm.dev), *fn1;
	struct wc_reinit_state *s;
	unsigned long flags;
	int ret;

	if (wc->num_cougars != 2 || !wc->dma_ok || !wc->truecolor ||
	    pdev->subsystem_device != 0x1044)
		return -ENODEV;
	fn1 = pci_get_slot(pdev->bus, PCI_DEVFN(PCI_SLOT(pdev->devfn), 1));
	if (!fn1 || fn1->driver) {
		pci_dev_put(fn1);
		return -EBUSY;
	}
	s = devm_kzalloc(wc->drm.dev, sizeof(*s), GFP_KERNEL);
	ret = -ENOMEM;
	if (!s)
		goto out;
	s->pdev = pdev;
	s->regs = wc->regs;
	wc->two_pipe_reinit = s;
	spin_lock_irqsave(&wc->irq_lock, flags);
	ret = wc_reinit_snapshot(s);
	spin_unlock_irqrestore(&wc->irq_lock, flags);
	if (!ret)
		ret = wc_reinit_two_pipe_words(s);
	if (ret)
		goto out;

	mutex_lock(&wc->dma_mutex);
	wc_engine_lock(wc);
	wc_ring_drain(wc);
	s->two_pipe = true;
	ret = wc_2p_replay(wc, fn1);
	wc_dma_unlock(wc);
	if (ret)
		goto out;		/* wedge latched: the probe goes on dark */
	WRITE_ONCE(wc->two_pipe, true);
	wc->dual_head = true;
	wc->clkgen_c2_dual = ((u32)wc_reinit_hdr(0x32e8) << 1) & ~1u;
	pci_set_master(pdev);
	ret = wc_ucode_load_passthrough(wc);
	if (ret || wc->raw_dma_blocked) {
		drm_err(&wc->drm, "dual_head: no pass-through microcode (%d): head 1 cannot be drawn\n",
			ret);
		ret = 0;		/* head 0 still has the CPU path */
		goto marked;
	}
	mutex_lock(&wc->dma_mutex);
	wc_engine_lock(wc);
	wc_ring_drain(wc);
	wc_write_gsr(wc, wc->gsr_main);
	if (!wc_2p_wait_each(wc)) {
		wc_2d_machine_state_jfb(wc->regs);
		wc_2p_wait_each(wc);
	}
	wc_dma_unlock(wc);
	wc_dma_warmup(wc);		/* absorb the first-image-write drop */
marked:
	wc_mark_write(pdev, WC_MARK_ACTIVE);
	drm_info(&wc->drm, "dual_head: two pipes, one Cougar per head; 2D only, no hardware vblank\n");
out:
	pci_dev_put(fn1);
	return ret;
}

/* Unload: put the one-pipe board back for the next load or the firmware.  The
 * caller has shut DMA down; interrupt sources stay disabled.  A failed replay
 * leaves the breadcrumb at WEDGED, so the next probe refuses: reboot. */
void wc_two_pipe_teardown(struct wildcat_device *wc)
{
	struct pci_dev *pdev = to_pci_dev(wc->drm.dev);
	struct wc_reinit_state *s = wc->two_pipe_reinit;
	u32 v;
	int ret;

	if (!wc->dual_head || !s || wc_engine_is_wedged(wc))
		return;
	if (sparc64_readl_guarded(wc->regs + 0x3004, &v) ||
	    sparc64_readl_guarded(wc->regs + WC_STATUS, &v))
		return;
	wc_mark_write(pdev, WC_MARK_WEDGED);
	s->two_pipe = false;
	s->error = 0;
	ret = wc_reinit_clocks(s);
	if (!ret)
		ret = wc_reinit_startup(s);
	if (ret) {
		drm_err(&wc->drm, "dual_head: one-pipe restore failed (%d); the board stays two-pipe, reboot\n",
			ret);
		return;
	}
	WRITE_ONCE(wc->two_pipe, false);
	wc->dual_head = false;
	wc_mark_write(pdev, WC_MARK_CLEAR);
	drm_info(&wc->drm, "dual_head: one pipe restored\n");
}

void wc_two_pipe_init(struct wildcat_device *wc)
{
	if (wc->dual_head) {
		debugfs_create_file("wildcat_heads", 0400, wc->drm.debugfs_root,
				    wc, &wc_heads_fops);
		return;		/* never expose topology-changing lab writes */
	}
	if (wc->num_cougars != 2 || !wc->dma_ok ||
	    to_pci_dev(wc->drm.dev)->subsystem_device != 0x1044)
		return;
	debugfs_create_file("wildcat_two_pipe", 0600, wc->drm.debugfs_root,
			    wc, &wc_2p_fops);
}

#else /* !SPARC64_HAVE_GUARDED_MMIO */

int wc_dual_head_wait_idle(struct wildcat_device *wc)
{
	(void)wc;
	return -EOPNOTSUPP;
}

void wc_two_pipe_init(struct wildcat_device *wc)
{
	(void)wc;
}

int wc_two_pipe_probe(struct wildcat_device *wc)
{
	(void)wc;
	return -EOPNOTSUPP;
}

void wc_two_pipe_teardown(struct wildcat_device *wc)
{
	(void)wc;
}

int wc_dual_head_init_planes(struct wildcat_device *wc, unsigned int head,
			     u32 w, u32 h)
{
	(void)wc; (void)head; (void)w; (void)h;
	return -EOPNOTSUPP;
}

#endif
