// SPDX-License-Identifier: GPL-2.0
/* Solaris board initialization for responsive-aperture DMA wedges. */
#include "wildcat_kms.h"
#include "wildcat_reinit.h"

static bool auto_recover;
module_param(auto_recover, bool, 0444);
MODULE_PARM_DESC(auto_recover, "Opt-in full vendor reinitialization after a DMA wedge; requires guarded MMIO and released GPU resources");

#ifdef SPARC64_HAVE_GUARDED_MMIO
static void wc_recovery_worker(struct work_struct *work)
{
	struct wildcat_device *wc = container_of(work, struct wildcat_device,
					       recovery_work);
	struct pci_dev *pdev = to_pci_dev(wc->drm.dev), *fn1;
	struct wc_reinit_state *s = wc->reinit;
	unsigned long flags;
	u32 old_ucode, value;
	bool thermal;
	int ret;

	if (!READ_ONCE(wc->recovery_ready) || READ_ONCE(wc->dma_stopping) ||
	    !atomic_read(&wc->engine_wedged))
		return;
	fn1 = pci_get_slot(pdev->bus, PCI_DEVFN(PCI_SLOT(pdev->devfn), 1));
	if (!fn1 || fn1->driver) {
		pci_dev_put(fn1);
		return;
	}
	/* The gate is independent of the hardware wedge flag: the worker alone
	 * may submit initialization commands after hardware becomes responsive. */
	WRITE_ONCE(wc->recovery_task, current);
	WRITE_ONCE(wc->recovery_active, true);
	wc_swap_flush_work_cancel(wc);
	wc_texcopy_witness_cancel(wc);
	drm_modeset_lock_all(&wc->drm);
	mutex_lock(&wc->render_target_mutex);
	mutex_lock(&wc->dma_mutex);
	wc_engine_lock(wc);
	ret = -EBUSY;
	if (wc->tex.num_allocs || !list_empty(&wc->render_targets) ||
	    wc->scanout_lease.active || wc->context3d.target_owner ||
	    wc->context3d.double_buffer_owner || wc->context3d.hidden_draw_count ||
	    wc->context3d.msaa_owner || wc->context3d.accum_owner ||
	    wc->context3d.fastclear_owner)
		goto unlock_resources;

	/* Never write a failed aperture. These guarded reads precede all reset
	 * writes; a failed probe leaves the breadcrumb and wedge latch intact. */
	ret = sparc64_readl_guarded(wc->regs + 0x3004, &value);
	if (!ret)
		ret = sparc64_readl_guarded(wc->regs + WC_STATUS, &value);
	if (ret)
		goto unlock_resources;

	old_ucode = wc->ucode_mode;
	thermal = READ_ONCE(wc->thermal_monitor_active);
	/* Stop I2C workers before changing their clock source. The wedged flag
	 * keeps the IRQ out of MMIO while its in-flight handler finishes. */
	wc_thermal_monitor_stop(wc, true);
	synchronize_irq(pdev->irq);
	pci_clear_master(pdev);
	pci_clear_master(fn1);
	wc_mark_write(pdev, WC_MARK_WEDGED);
	drm_warn(&wc->drm, "recovery: attempt %u, full vendor initialization\n",
		 ++wc->recovery_attempts);
	s->error = 0;
	ret = wc_reinit_clocks(s);
	if (!ret)
		ret = wc_reinit_startup(s);
	if (ret)
		goto unlock_resources;

	wc_ucode_clear_geometry(wc);
	spin_lock_irqsave(&wc->irq_lock, flags);
	/* No outstanding fence may turn successful when a later reset-era
	 * sequence advances the monotonic completion counters. */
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
	wc->gsr_shadow = 0;	/* the reinitialization rewrote it */
	wc->dma_irq_seen = false;
	/* Reloading firmware must not retain the old first-use or saved BDU. */
	wc->context3d = (struct wc_3d_context) { 0 };
	wc->ucode_mode = DRM_WILDCAT_UCODE_NONE;
	wc->raw_dma_blocked = true;
	wc->recovery_needs_prime = true;
	atomic_set(&wc->engine_wedged, 0);
	writel(wc_intr_enable_mask(wc), wc->regs + WC_INTR_STATUS);
	readl(wc->regs + WC_INTR_STATUS);
	spin_unlock_irqrestore(&wc->irq_lock, flags);
	pci_set_master(pdev);
	wc_dma_unlock(wc);
	mutex_unlock(&wc->render_target_mutex);
	wake_up_all(&wc->submit_wq);
	wake_up_all(&wc->ring_wq);

	wc_ucode_load(wc);
	ret = atomic_read(&wc->engine_wedged) || wc->raw_dma_blocked ||
	      (old_ucode && wc->ucode_mode != old_ucode) ? -EIO : 0;
	if (!ret)
		ret = wc_display_recover(wc);
	if (!ret)
		wc_dma_lifecycle_probe(wc);
	/* nofbdev may leave the CRTC disabled while direct clients have installed
	 * a target via SET_TARGET. Re-plan that target before priming it. */
	if (!ret && !wc->context3d.target.valid && wc->width && wc->height)
		wc_3d_target_update(wc);
	if (!ret && wc->ucode_mode == DRM_WILDCAT_UCODE_GEOMETRY &&
	    wc->context3d.target.valid && !wc->context3d.bootstrap_emitted)
		ret = wc_dma_recovery_prime(wc);
	if (!ret && atomic_read(&wc->engine_wedged))
		ret = -EIO;
	if (!ret) {
		wc_mark_write(pdev, WC_MARK_ACTIVE);
		wc->recovery_successes++;
		drm_info(&wc->drm, "recovery: firmware, display and DMA restored\n");
	} else {
		atomic_set(&wc->engine_wedged, 1);
		pci_clear_master(pdev);
		wc_mark_write(pdev, WC_MARK_WEDGED);
	}
	if (thermal && !ret)
		wc_thermal_monitor_start(wc);
	goto done;

unlock_resources:
	wc_dma_unlock(wc);
	mutex_unlock(&wc->render_target_mutex);
done:
	wc->recovery_result = ret;
	if (ret)
		drm_warn(&wc->drm, "recovery: %s (%d)\n",
			 ret == -EBUSY ? "waiting for GPU resources to be released" :
			 "failed; wedge remains latched", ret);
	drm_modeset_unlock_all(&wc->drm);
	WRITE_ONCE(wc->recovery_active, false);
	if (!ret) {
		spin_lock_irqsave(&wc->irq_lock, flags);
		wc_intr_rearm(wc);
		spin_unlock_irqrestore(&wc->irq_lock, flags);
	}
	WRITE_ONCE(wc->recovery_task, NULL);
	wake_up_all(&wc->submit_wq);
	wake_up_all(&wc->ring_wq);
	pci_dev_put(fn1);
}
#endif

void wc_recovery_init(struct wildcat_device *wc)
{
#ifdef SPARC64_HAVE_GUARDED_MMIO
	struct pci_dev *pdev = to_pci_dev(wc->drm.dev);
	struct wc_reinit_state *s;
	unsigned long flags;
	int ret;

	INIT_WORK(&wc->recovery_work, wc_recovery_worker);
	if (!auto_recover || !wc->dma_ok || pdev->subsystem_vendor != 0x3d3d ||
	    pdev->subsystem_device != 0x1044 || wc->num_cougars != 2)
		return;
	s = devm_kzalloc(wc->drm.dev, sizeof(*s), GFP_KERNEL);
	if (!s)
		return;
	s->pdev = pdev;
	s->regs = wc->regs;
	/* Probe before DRM registration; only the requested DMA IRQ can run.
	 * Park that handler while snapshot temporarily selects each Cougar. */
	spin_lock_irqsave(&wc->irq_lock, flags);
	ret = wc_reinit_snapshot(s);
	spin_unlock_irqrestore(&wc->irq_lock, flags);
	if (ret) {
		drm_warn(&wc->drm, "recovery: healthy snapshot rejected (%d)\n", ret);
		return;
	}
	wc->reinit = s;
	drm_info(&wc->drm, "recovery: vendor reset snapshot captured (opt-in)\n");
#else
	if (auto_recover)
		drm_warn(&wc->drm, "recovery requires SPARC64 guarded MMIO support\n");
#endif
}

void wc_recovery_start(struct wildcat_device *wc)
{
	WRITE_ONCE(wc->recovery_ready, wc->reinit != NULL);
	wc_recovery_queue(wc);
}

void wc_recovery_queue(struct wildcat_device *wc)
{
#ifdef SPARC64_HAVE_GUARDED_MMIO
	if (READ_ONCE(wc->recovery_ready) &&
	    !READ_ONCE(wc->recovery_active) && !READ_ONCE(wc->dma_stopping) &&
	    atomic_read(&wc->engine_wedged))
		queue_work(system_unbound_wq, &wc->recovery_work);
#endif
}

void wc_recovery_stop(struct wildcat_device *wc)
{
	WRITE_ONCE(wc->recovery_ready, false);
#ifdef SPARC64_HAVE_GUARDED_MMIO
	cancel_work_sync(&wc->recovery_work);
#endif
}
