// SPDX-License-Identifier: GPL-2.0
#include "wildcat_kms.h"

/* ========================= M10: DMA engine + IRQ ===========================
 *
 * RE source: findings/phase6_kernel/phase6_dma_ring_irq_spec.md (RHEL3
 * WCInterruptRoutine/WCQueueDmaDescriptor/WCRemoveCompletedDescriptors +
 * Solaris jfb ifb_dma_start/ifb_dma_intr/ifb_dma_link — the two OSes drive
 * the identical ring protocol).
 *
 * Two submission protocols share the engine and are serialized by dma_mutex:
 *  - wc_dma_submit_sync: ONE control block, synchronous — probe self-tests,
 *    ucode upload, wait-all and the scanout A/B fallback.
 *  - the M11 chained ring (wc_ring_*): many CBs in flight, ISR-reaped — the
 *    async scanout path plus Phase-2 kernel-owned geometry jobs.
 *
 * Interrupt policy: DMA completion (status 0x60000) stays armed while the IRQ
 * exists. DRM demand-arms the routed-subsystem source (0x80000) and the VRT
 * bit in routed ControlStatus (0x8044). We deliberately service ControlStatus
 * under the steady-state gsr_main route instead of copying the RHEL3 ISR's
 * 0x10f01ff broadcast write: that routing is unsafe around FIFO access on this
 * XVR-1200, and every path which enables VRT has already restored gsr_main. */

static u32 wc_intr_enable_mask(const struct wildcat_device *wc)
{
	u32 sources = WC_INTR_DMA_GROUP;

	/* swap_vrt_armed is our OWN demand for VRT: an asynchronous swap is
	 * holding the ring until the blanking interval.  vblank_polling is the
	 * opposite arrangement -- the precise poll deliberately masks the source
	 * so the ISR cannot consume the edge first -- and the two never overlap. */
	if ((wc->vblank_irq_enabled || wc->swap_vrt_armed) && !wc->vblank_polling)
		sources |= WC_INTR_SUBSYS;
	return WC_INTR_EN(sources);
}

/*
 * Start a held chain.  Caller holds irq_lock.
 *
 * The hold exists so the display-select FILL lands in the blanking interval;
 * everything the client queued behind it is linked already, so one GO releases
 * the whole frame in the right order.  Returns true if a hold was released.
 */
/* Defined with the drain below; both are sleeping-context helpers. */
static void wc_swap_wait_release(struct wildcat_device *wc,
				 unsigned int budget_us);

static bool wc_ring_release_held(struct wildcat_device *wc, bool from_vrt)
{
	u32 cb_bus = wc->ring_held_cb;

	if (!wc->ring_held)
		return false;

	wc->ring_held = false;
	wc->ring_held_cb = 0;

	/*
	 * GO FIRST.  Everything below is bookkeeping, and every register access
	 * between the blanking edge and this write is latency the FILL spends
	 * outside the window it has to land in.  One mixed frame in ~2400 swaps
	 * was observed with the disarm ahead of it; it is ahead of nothing now.
	 *
	 * Fresh chain: the swap is always the first CB, because wc_3d_swap
	 * drained the ring before appending it.
	 */
	if (cb_bus && wc->ring_head != wc->ring_tail) {
		writel(0, wc->regs + WC_DMA_CURCB);
		writel(0, wc->regs + WC_DMA_STATUS1);
		writel(cb_bus, wc->regs + WC_DMA_NEXTCB);
		readl(wc->regs + WC_DMA_CTRL);	/* posted-write flush */
		writel(WC_DMA_GO, wc->regs + WC_DMA_CTRL);
		readl(wc->regs + WC_DMA_CTRL);
	}

	wc->swap_async_hold_ns +=
		ktime_to_ns(ktime_sub(ktime_get(), wc->ring_held_at));
	if (from_vrt)
		wc->swap_async_vrt++;
	else
		wc->swap_async_forced++;

	/*
	 * VRT stays armed.  It is what keeps the edge history one period apart,
	 * which is the only way a late interrupt can be recognised (see
	 * vrt_period_ns).  75 interrupts a second is nothing next to the ~10 M
	 * this line already carries, and wc_dma_shutdown / the precise poll both
	 * take it back explicitly.
	 */
	return true;
}

static void wc_engine_wedge(struct wildcat_device *wc, const char *where)
{
	if (atomic_cmpxchg(&wc->engine_wedged, 0, 1) == 0) {
		unsigned long flags;
		u32 pos;

		spin_lock_irqsave(&wc->irq_lock, flags);
		/* Never leave a held chain parked: its waiters would sleep out
		 * their full timeouts before seeing the wedge. */
		wc->ring_held = false;
		wc->ring_held_cb = 0;
		wc->swap_vrt_armed = false;
		for (pos = wc->ring_tail; pos != wc->ring_head; pos++) {
			struct wc_job *job = &wc->ring_job[pos & WC_RING_MASK];

			if (job->type == WC_JOB_GEOMETRY && !job->dma_consumed)
				job->error = -EIO;
		}
		spin_unlock_irqrestore(&wc->irq_lock, flags);
		drm_err(&wc->drm,
			"engine wedged after %s; rejecting new DMA/2D/3D work\n",
			where);
	}

	/* WAIT and ring-space sleepers must observe the terminal error now. */
	wake_up_all(&wc->ring_wq);
	wake_up_all(&wc->submit_wq);
}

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
	bool submit_advanced = false;

	/*
	 * A HELD chain has not been started, so NEXTCB does not point at any of
	 * its control blocks and the tests below would read "the engine has
	 * advanced past this slot" for every one of them and retire the whole
	 * frame unexecuted.  Nothing can have completed; say so.
	 */
	if (wc->ring_held)
		return;

	while (wc->ring_tail != wc->ring_head) {
		unsigned int slot = wc->ring_tail & WC_RING_MASK;
		struct wc_job *job = &wc->ring_job[slot];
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
		if (job->type == WC_JOB_GEOMETRY && job->sequence) {
			/*
			 * This is the vendor-proved host event: the DMA engine has
			 * consumed this slot's terminal CB, so its coherent source may
			 * be reused.  It is not evidence that Cougar's resolver has
			 * finished the draw.
		 */
			job->dma_consumed = true;
			if (!job->error && !wc_engine_is_wedged(wc) &&
			    job->sequence > READ_ONCE(wc->submit_seq_dma_done)) {
				WRITE_ONCE(wc->submit_seq_dma_done, job->sequence);
				submit_advanced = true;
			}
		}
		WRITE_ONCE(wc->ring_tail, wc->ring_tail + 1);
		wc->ring_reaped++;
		advanced = true;
	}
	if (advanced)
		wake_up_all(&wc->ring_wq);
	if (submit_advanced)
		wake_up_all(&wc->submit_wq);
}

/* Process-context fallback for a missed completion IRQ (not a render poll). */
void wc_ring_poll(struct wildcat_device *wc)
{
	unsigned long flags;

	if (!READ_ONCE(wc->ring_ok) || READ_ONCE(wc->dma_stopping))
		return;
	spin_lock_irqsave(&wc->irq_lock, flags);
	wc_ring_reap(wc);
	spin_unlock_irqrestore(&wc->irq_lock, flags);
}

/*
 * Reserve ring_head's slot while the caller holds dma_mutex.  IRQ retirement
 * is preferred, but the 10 ms wakeups also run wc_ring_reap so one lost IRQ
 * cannot manufacture a permanent full ring.  A genuine 500 ms stall wedges
 * the runtime engine and stops all new work.
 */
static int wc_ring_reserve_locked(struct wildcat_device *wc,
				  unsigned int *slot)
{
	unsigned long deadline = jiffies + msecs_to_jiffies(500);
	unsigned long flags;
	bool counted = false;

	for (;;) {
		if (READ_ONCE(wc->dma_stopping) || !READ_ONCE(wc->ring_ok))
			return -ENODEV;
		if (wc_engine_is_wedged(wc))
			return -EIO;

		spin_lock_irqsave(&wc->irq_lock, flags);
		wc_ring_reap(wc);
		if ((u32)(wc->ring_head - wc->ring_tail) < WC_RING_SLOTS) {
			*slot = wc->ring_head & WC_RING_MASK;
			spin_unlock_irqrestore(&wc->irq_lock, flags);
			return 0;
		}
		spin_unlock_irqrestore(&wc->irq_lock, flags);

		if (!counted) {
			wc->ring_full_waits++;
			counted = true;
		}
		/*
		 * Every slot is queued behind a swap that has not been released
		 * yet.  Waiting for the edge is right and normally short, but it
		 * must not be able to reach the wedge below, so give it a
		 * bounded wait of its own and then force.
		 */
		if (READ_ONCE(wc->ring_held)) {
			wc_swap_wait_release(wc, 30000);
			continue;
		}
		if (time_after_eq(jiffies, deadline)) {
			wc->ring_timeouts++;
			drm_err_ratelimited(&wc->drm,
				"DMA ring stall: %u in-flight, ctrl %08x next %08x cur %08x\n",
				(u32)(READ_ONCE(wc->ring_head) -
				      READ_ONCE(wc->ring_tail)),
				readl(wc->regs + WC_DMA_CTRL),
				readl(wc->regs + WC_DMA_NEXTCB),
				readl(wc->regs + WC_DMA_CURCB));
			wc_engine_wedge(wc, "ring-space timeout");
			return -ETIMEDOUT;
		}

		wait_event_timeout(wc->ring_wq,
			(u32)(READ_ONCE(wc->ring_head) -
			      READ_ONCE(wc->ring_tail)) < WC_RING_SLOTS ||
			READ_ONCE(wc->dma_stopping) || wc_engine_is_wedged(wc),
			msecs_to_jiffies(10));
	}
}

static irqreturn_t wc_irq(int irq, void *arg)
{
	struct wildcat_device *wc = arg;
	bool vblank = false, vblank_for_drm = false;
	ktime_t entered = ktime_get();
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

	/* The subsystem summary is level-driven by routed ControlStatus. Clear
	 * its leaf flags before acknowledging the top-level source, as jfb does,
	 * otherwise it can immediately reassert. Bit 24 is VRT; bit 28 is the
	 * unrelated paused-DMA indication found in the RHEL3 ISR. */
	if (status & WC_INTR_SUBSYS) {
		u32 csr = readl(wc->regs + WC_STATUS);
		u32 ack = csr & WC_STATUS_KEEP;

		if (wc->vblank_irq_enabled || wc->swap_vrt_armed)
			ack |= WC_STATUS_VRT_EN;
		if (csr & WC_STATUS_VRT_PEND) {
			u32 since = wc->vrt_last ? (u32)ktime_to_ns(
				ktime_sub(entered, wc->vrt_last)) : 0u;

			ack |= WC_STATUS_VRT_PEND;
			wc->vblank_intrs++;
			vblank = true;
			vblank_for_drm = wc->vblank_irq_enabled;

			if (since)
				wc->vrt_period_samples++;
			wc->vrt_last = entered;

			/*
			 * We are inside the blanking interval NOW -- unless this
			 * edge was serviced late, which shows up as an interval
			 * materially longer than a period.  Release before the
			 * acknowledgements below, not after: the FILL has ~530 us
			 * to land and every register access first is spent out of
			 * it.
			 */
			if (wc->ring_held) {
				/* No previous edge and no known period means no
				 * way to tell; wc_3d_swap does not arm a hold in
				 * that state, so this cannot normally be hit. */
				bool late = !since || !wc->vrt_period_ns ||
					since > wc->vrt_period_ns + 150000u;

				if (late) {
					/* Hold for the next edge.  A dropped
					 * frame is invisible; a torn one is the
					 * bug this whole mechanism exists to
					 * prevent. */
					wc->swap_async_late++;
				} else {
					u32 took;

					wc_ring_release_held(wc, true);
					took = (u32)ktime_to_ns(
						ktime_sub(ktime_get(), entered));
					wc->swap_isr_ns += took;
					if (took > wc->swap_isr_max_ns)
						wc->swap_isr_max_ns = took;
				}
			}
		}
		if (csr & WC_STATUS_PAUSE_PEND) {
			ack |= WC_STATUS_PAUSE_PEND;
			wc->pause_intrs++;
		}
		writel(ack, wc->regs + WC_STATUS);
		readl(wc->regs + WC_STATUS);
	}

	/* W1C-ack every top-level status bit we saw; preserve demand enables. */
	writel((status & 0x00ffffff) | wc_intr_enable_mask(wc),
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
	/* Only DRM's own demand produces a DRM vblank event.  An asynchronous
	 * swap arms VRT for itself, and feeding those edges to
	 * drm_crtc_handle_vblank() would advance an MSC nobody enabled. */
	if (vblank && vblank_for_drm && drm_dev_has_vblank(&wc->drm))
		drm_crtc_handle_vblank(&wc->pipe.crtc);
	return IRQ_HANDLED;
}

int wc_enable_vblank(struct drm_simple_display_pipe *pipe)
{
	struct wildcat_device *wc = to_wildcat(pipe->crtc.dev);
	unsigned long flags;
	u32 csr;

	if (!READ_ONCE(wc->irq_requested) || READ_ONCE(wc->dma_stopping))
		return -EINVAL;

	spin_lock_irqsave(&wc->irq_lock, flags);
	wc->vblank_irq_enabled = true;
	/* A precise internal poll may already own the same leaf bit. In that
	 * case record DRM's demand but do not clear the edge out from under it;
	 * poll close will preserve bit 16 and expose the top-level source. */
	if (!wc->vblank_polling) {
		csr = readl(wc->regs + WC_STATUS);
		writel((csr & WC_STATUS_KEEP) | WC_STATUS_VRT_EN |
		       WC_STATUS_VRT_PEND, wc->regs + WC_STATUS);
	}
	writel(wc_intr_enable_mask(wc), wc->regs + WC_INTR_STATUS);
	readl(wc->regs + WC_INTR_STATUS);
	spin_unlock_irqrestore(&wc->irq_lock, flags);
	return 0;
}

void wc_disable_vblank(struct drm_simple_display_pipe *pipe)
{
	struct wildcat_device *wc = to_wildcat(pipe->crtc.dev);
	unsigned long flags;
	u32 csr;

	if (!READ_ONCE(wc->irq_requested))
		return;

	spin_lock_irqsave(&wc->irq_lock, flags);
	wc->vblank_irq_enabled = false;
	/* Leave a precise internal poll, or an asynchronous swap's own arming,
	 * armed until its paired release. */
	if (!wc->vblank_polling && !wc->swap_vrt_armed) {
		csr = readl(wc->regs + WC_STATUS);
		/* Clear pending and drop bit 16, leaving the DMA IRQ armed. */
		writel((csr & (WC_STATUS_KEEP & ~WC_STATUS_VRT_EN)) |
		       WC_STATUS_VRT_PEND, wc->regs + WC_STATUS);
	}
	writel(wc_intr_enable_mask(wc), wc->regs + WC_INTR_STATUS);
	readl(wc->regs + WC_INTR_STATUS);
	spin_unlock_irqrestore(&wc->irq_lock, flags);
}

/* CB and payload words are LITTLE-ENDIAN in host memory — PROVEN on hardware
 * (findings/phase6_kms/phase6_m10_dma_ring.md): the fence CB word6 (0x40f0)
 * only completes when written LE, and an all-BE probe timed out. The vendor
 * SPARC driver reaches the same LE bytes via a BE->LE DMA mapping; we store LE
 * directly with cpu_to_le32 and use no-swap coherent DMA. The former runtime
 * wc_cb_be/wc_data_be selector bools were dead (never set true) and are gone;
 * every builder now uses cpu_to_le32 unconditionally. See the endian audit
 * (findings/phase6_kms/drm_wildcat_endian_audit.tsv). */


static void wc_dma_build_cb(__le32 *cb, dma_addr_t bus, u32 len, u32 tbus,
			    u32 ctrl, dma_addr_t link)
{
	cb[0] = 0;					/* no scatter table */
	cb[1] = cpu_to_le32((u32)bus);
	cb[2] = cpu_to_le32((len & WC_CB_COUNT_MASK) | ctrl);
	cb[3] = 0;					/* no run/skip */
	cb[4] = 0;
	cb[5] = 0;
	cb[6] = cpu_to_le32(tbus);
	cb[7] = cpu_to_le32((u32)link);
}

/*
 * Start a prepared control-block chain and wait for its terminal interrupt
 * (with the existing bounded register-poll fallback).  The caller holds
 * dma_mutex, has drained the asynchronous ring, and has put WC_CB_INT_EN only
 * on the chain's terminal descriptor.
 */
static int __wc_dma_kick_wait_locked(struct wildcat_device *wc,
				     dma_addr_t head_bus, const char *where)
{
	unsigned long flags;
	u32 v;
	int ret = 0, i;

	if (wc_engine_is_wedged(wc))
		return -EIO;

	wmb();		/* complete chain visible before the engine fetches it */

	reinit_completion(&wc->dma_done);
	WRITE_ONCE(wc->dma_irq_seen, false);

	spin_lock_irqsave(&wc->irq_lock, flags);
	v = readl(wc->regs + WC_DMA_CTRL);
	if (v & WC_DMA_BUSY) {
		/* engine still busy from a prior transfer — caller drops this
		 * update rather than block (a 3s busy-wait here turned the
		 * occasional engine stall into a hard multi-second freeze). */
		spin_unlock_irqrestore(&wc->irq_lock, flags);
		return -EBUSY;
	}
	writel(0, wc->regs + WC_DMA_CURCB);
	writel(0, wc->regs + WC_DMA_STATUS1);
	writel((u32)head_bus, wc->regs + WC_DMA_NEXTCB);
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
	    wait_for_completion_timeout(&wc->dma_done, msecs_to_jiffies(100)))
		return 0;		/* completed via interrupt */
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
			"DMA timeout in %s: intr %08x ctrl %08x cur %08x next %08x (head %08x)\n",
			where,
			readl(wc->regs + WC_INTR_STATUS),
			readl(wc->regs + WC_DMA_CTRL),
			readl(wc->regs + WC_DMA_CURCB),
			readl(wc->regs + WC_DMA_NEXTCB), (u32)head_bus);
		ret = -ETIMEDOUT;
		wc_engine_wedge(wc, where);
	}
	return ret;
}

/*
 * Build one legacy single control block for [bus,len] -> tbus, start the
 * engine, and wait for DMA consumption. The caller holds dma_mutex and has
 * drained the chained ring.
 */
static int __wc_dma_run_locked(struct wildcat_device *wc, dma_addr_t bus,
			       u32 len, u32 tbus, u32 ctrl_extra)
{
	wc_dma_build_cb(wc->cb, bus, len, tbus,
			WC_CB_INT_EN | ctrl_extra, 0);
	return __wc_dma_kick_wait_locked(wc, wc->cb_bus,
					 "synchronous DMA timeout");
}

/* Submit one transfer described by a single control block and wait for its
 * completion (IRQ-signalled, register-poll fallback). bus/len describe the
 * (coherent) host buffer, tbus the on-chip destination, ctrl_extra ORs
 * additional control bits (WC_CB_READ). Serialized against every other engine
 * producer by dma_mutex. Probe self-tests, ucode upload, wait-all and the
 * synchronous scanout A/B path use this; it drains the async ring first.
 */
int wc_dma_submit_sync(struct wildcat_device *wc, dma_addr_t bus,
		       u32 len, u32 tbus, u32 ctrl_extra)
{
	int ret;

	if (!wc->dma_ok || READ_ONCE(wc->dma_stopping))
		return -ENODEV;
	if (wc_engine_is_wedged(wc))
		return -EIO;

	mutex_lock(&wc->dma_mutex);
	if (READ_ONCE(wc->dma_stopping))
		ret = -ENODEV;
	else if (wc_engine_is_wedged(wc))
		ret = -EIO;
	else {
		/*
		 * Runtime geometry now uses the shared ring asynchronously.  Drain
		 * it before a legacy single-CB transfer so the two hardware queue
		 * protocols can never overlap.
		 */
		wc_ring_drain(wc);
		if (wc_engine_is_wedged(wc))
			ret = -EIO;
		else
			ret = __wc_dma_run_locked(wc, bus, len, tbus, ctrl_extra);
	}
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

	b[i++] = cpu_to_le32(0x00400016);
	b[i++] = cpu_to_le32(0x5b000002);
	b[i++] = cpu_to_le32(0x5a000000);
	b[i++] = cpu_to_le32(0x54ff0303);	/* spr */
	b[i++] = cpu_to_le32(0x5c0000ff);	/* splr */
	b[i++] = cpu_to_le32(WC_CG_LOAD(0x61, CG_GCR));
	b[i++] = 0;
	b[i++] = cpu_to_le32(WC_CG_2D_FRAGMENT_GROUP);
	b[i++] = cpu_to_le32(0x80000000);
	b[i++] = cpu_to_le32(WC_ROP_SET);
	b[i++] = cpu_to_le32(planemask);
	b[i++] = 0;
	b[i++] = cpu_to_le32(WC_CG_2D_WINDOW_GROUP);
	b[i++] = cpu_to_le32(WC_COORDS(0, 0));
	b[i++] = 0;
	b[i++] = cpu_to_le32(0x00030000);
	b[i++] = cpu_to_le32(0x2200010d);
	b[i++] = cpu_to_le32(0x33f01000);	/* dir 0: pure fill */
	b[i++] = cpu_to_le32(WC_COORDS(x, y));	/* dst */
	b[i++] = cpu_to_le32(WC_COORDS(w, h));
	b[i++] = cpu_to_le32(WC_COORDS(x, y));	/* src == dst */
	b[i++] = cpu_to_le32(0x5a000001);
	b[i++] = cpu_to_le32(0x5b000001);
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
 * `fill` (test use). The caller restores 2D machine state through the PIO port
 * before submitting this byte-identical DMA payload. Returns the byte length
 * built into buf. */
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
	b[i++] = cpu_to_le32(WC_CG_LOAD(0x63, CG_DLCTRL));
	b[i++] = cpu_to_le32(WC_ROP_COPY);
	b[i++] = cpu_to_le32(0x5a000001);
	b[i++] = cpu_to_le32(0x5b000001);
	/* planemask = all */
	b[i++] = cpu_to_le32(0x00400006);
	b[i++] = cpu_to_le32(0x5b000002);
	b[i++] = cpu_to_le32(0x5a000000);
	b[i++] = cpu_to_le32(WC_CG_LOAD(0x63, CG_IMGWRTMASK));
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
static void wc_ring_append_locked(struct wildcat_device *wc, u32 len, u32 tbus,
				  enum wc_job_type type, u64 sequence)
{
	unsigned int slot = wc->ring_head & WC_RING_MASK;
	struct wc_job *job = &wc->ring_job[slot];
	u32 *cb = (u32 *)&wc->cbring[slot * WC_CB_WORDS];
	u32 cb_bus = (u32)wc->cbring_bus + slot * WC_CB_BYTES;

	*job = (struct wc_job) {
		.type = type,
		.sequence = sequence,
	};
	cb[0] = 0;					/* no scatter-gather table */
	cb[1] = cpu_to_le32((u32)wc->slot_bus[slot]);	/* source (payload) */
	cb[2] = cpu_to_le32((len & WC_CB_COUNT_MASK) | WC_CB_INT_EN);
	cb[3] = 0;
	cb[4] = 0;
	cb[5] = 0;
	cb[6] = cpu_to_le32(tbus);			/* on-chip destination */
	cb[7] = 0;					/* linkAddress: end of chain */
	wmb();				/* CB visible before the engine fetches it */

	if (wc->ring_held) {
		/*
		 * An asynchronous swap owns the chain until the blanking
		 * interval.  Link this CB on and leave the engine alone; the
		 * VRT interrupt starts everything at once, in order.  The
		 * link-race re-check below is meaningless here for the same
		 * reason -- the engine cannot have drained a chain it was
		 * never given.
		 */
		if (wc->ring_head != wc->ring_tail) {
			unsigned int prev = (wc->ring_head - 1) & WC_RING_MASK;

			wc->cbring[prev * WC_CB_WORDS + 7] = cpu_to_le32(cb_bus);
			wmb();
		} else {
			wc->ring_held_cb = cb_bus;
		}
	} else if (wc->ring_head == wc->ring_tail) {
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

void wc_ring_drain(struct wildcat_device *wc);	/* defined below */

/* Caller holds dma_mutex and has drained any ring jobs.  RHEL3 emits this
 * transition through the direct JFB FIFO, not inside an image-write DMA
 * payload.  Repeating it on every ordinary 2D command is unnecessary and can
 * reach the geometry-only state before microcode is resident, so gate it on a
 * fragment operation having actually selected 3D state. */
static int wc_restore_2d_machine_locked(struct wildcat_device *wc)
{
	if (!wc->context3d.machine_3d)
		return 0;
	if (!wc_rop_wait(wc->regs)) {
		wc_engine_wedge(wc, "3D-to-2D pre-restore idle timeout");
		return -ETIMEDOUT;
	}
	wc_write_gsr(wc, wc->gsr_main);
	wc_2d_machine_state_jfb(wc->regs);
	if (!wc_rop_wait(wc->regs)) {
		wc_engine_wedge(wc, "3D-to-2D machine-state timeout");
		return -ETIMEDOUT;
	}
	wc->context3d.machine_3d = false;
	return 0;
}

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
	if (READ_ONCE(wc->dma_stopping) || wc_engine_is_wedged(wc))
		goto out;
	wc_ring_drain(wc);
	if (wc_engine_is_wedged(wc) || wc_restore_2d_machine_locked(wc))
		goto out;
	for (ry = 0; ry < h; ry += rows_per) {
		unsigned int sr = min(rows_per, h - ry), r, c, slot, i;
		unsigned long flags;
		u32 *b;
		int ret;

		/* 1. reserve a free slot: reap what's done, sleep only if full */
		ret = wc_ring_reserve_locked(wc, &slot);
		if (ret)
			goto out;

		/* 2. build the strip's image-write into the slot bounce (CPU) */
		b = wc->slot_buf[slot];
		i = wc_image_write_hdr(b, x1, y1 + ry, w, sr);
		for (r = 0; r < sr; r++) {
			const u32 *s = (const u32 *)((const u8 *)
				shadow->data[0].vaddr +
				(size_t)(y1 + ry + r) * fb->pitches[0] +
				(size_t)x1 * 4);
			for (c = 0; c < w; c++)
				b[i++] = wc_xrgb_to_dma(s[c]);
		}
		b[i++] = cpu_to_le32(0x5a000001);
		b[i++] = cpu_to_le32(0x5b000001);

		/* 3. append to the chain — the engine pipelines it, no wait */
		if (READ_ONCE(wc->dma_stopping) || wc_engine_is_wedged(wc))
			goto out;
		spin_lock_irqsave(&wc->irq_lock, flags);
		wc_ring_append_locked(wc, i * 4, WC_TBUS_FIFO,
				      WC_JOB_SCANOUT, 0);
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
/*
 * Wait for an asynchronous swap's hold to be released by the VRT interrupt, and
 * force it if the edge does not arrive.
 *
 * Sleeping context only.  `budget_us` is generous against one refresh period --
 * 30 ms covers 75 Hz and 60 Hz with room -- because the normal case is that the
 * edge arrives well inside it and this returns having slept once.  Forcing is
 * the same trade the synchronous poll already made on timeout: a tear beats a
 * dropped frame, and here it also beats a stalled producer.
 */
static void wc_swap_wait_release(struct wildcat_device *wc, unsigned int budget_us)
{
	unsigned long flags;
	unsigned int waited = 0;

	if (!READ_ONCE(wc->ring_held))
		return;
	while (READ_ONCE(wc->ring_held) && waited < budget_us) {
		if (wc_engine_is_wedged(wc) || READ_ONCE(wc->dma_stopping))
			break;
		usleep_range(100, 300);
		waited += 100;
	}
	/*
	 * Still held: the edge never reached us -- an interrupt-masking path owns
	 * the source, or the CRTC is not scanning out.  Do not simply let go
	 * mid-frame; find the interval the precise way the synchronous path
	 * does, so a forced release is atomic too and only a poll timeout tears.
	 */
	if (READ_ONCE(wc->ring_held) && !wc_engine_is_wedged(wc) &&
	    !READ_ONCE(wc->dma_stopping)) {
		int i;

		for (i = 40000; i && READ_ONCE(wc->ring_held); i--) {
			if (readl(wc->regs + WC_STATUS) & WC_STATUS_VRT_PEND)
				break;
			udelay(1);
		}
	}
	spin_lock_irqsave(&wc->irq_lock, flags);
	if (wc->ring_held)
		wc_ring_release_held(wc, false);
	spin_unlock_irqrestore(&wc->irq_lock, flags);
}

/*
 * Release a held chain from outside this file.
 *
 * The precise vblank poll (wc_vblank_window_open) MASKS the routed subsystem
 * interrupt so the ISR cannot consume the edge before it does.  A chain held by
 * an asynchronous swap has nothing else to release it, so it must be let go
 * before that poll starts -- and it is safe to, because the poll's caller is
 * about to own the blanking interval itself.
 */
void wc_swap_release_hold(struct wildcat_device *wc)
{
	wc_swap_wait_release(wc, 30000);
}

/*
 * Arm VRT for the asynchronous swap, from the moment the display comes up.
 *
 * Two things have to be true before a held chain can be released safely, and
 * both are established here rather than discovered later:
 *
 *  - the refresh period must be KNOWN, so that an interval longer than one
 *    period identifies an interrupt serviced too late to still be inside the
 *    blanking window.  It is computed from the mode that was just programmed,
 *    not measured: measuring needs edges, and the edges that matter most are the
 *    first ones after a modeset.  That gap is exactly where the one mixed frame
 *    per ~2000 swaps came from -- it was always the first run after a mode
 *    change, never a later one.
 *
 *  - there must be a PREVIOUS serviced edge to measure against, which means VRT
 *    stays armed while the display is up instead of only while a swap waits.
 *    60-75 interrupts a second is nothing on a line that already carries ten
 *    million.
 */
void wc_vrt_arm(struct wildcat_device *wc, u32 period_ns)
{
	unsigned long flags;
	u32 csr;

	if (!READ_ONCE(wc->irq_requested))
		return;
	spin_lock_irqsave(&wc->irq_lock, flags);
	wc->vrt_period_ns = period_ns;
	wc->vrt_last = 0;
	wc->swap_vrt_armed = true;
	if (!wc->vblank_polling) {
		csr = readl(wc->regs + WC_STATUS);
		writel((csr & WC_STATUS_KEEP) | WC_STATUS_VRT_EN |
		       WC_STATUS_VRT_PEND, wc->regs + WC_STATUS);
		readl(wc->regs + WC_STATUS);
		writel(wc_intr_enable_mask(wc), wc->regs + WC_INTR_STATUS);
		readl(wc->regs + WC_INTR_STATUS);
	}
	spin_unlock_irqrestore(&wc->irq_lock, flags);
}

void wc_vrt_disarm(struct wildcat_device *wc)
{
	unsigned long flags;
	u32 csr;

	wc_swap_release_hold(wc);
	spin_lock_irqsave(&wc->irq_lock, flags);
	wc->swap_vrt_armed = false;
	wc->vrt_period_ns = 0;
	wc->vrt_last = 0;
	if (!wc->vblank_polling && !wc->vblank_irq_enabled &&
	    READ_ONCE(wc->irq_requested)) {
		csr = readl(wc->regs + WC_STATUS);
		writel((csr & (WC_STATUS_KEEP & ~WC_STATUS_VRT_EN)) |
		       WC_STATUS_VRT_PEND, wc->regs + WC_STATUS);
		readl(wc->regs + WC_STATUS);
		writel(wc_intr_enable_mask(wc), wc->regs + WC_INTR_STATUS);
		readl(wc->regs + WC_INTR_STATUS);
	}
	spin_unlock_irqrestore(&wc->irq_lock, flags);
}

void wc_ring_drain(struct wildcat_device *wc)
{
	unsigned long flags;
	ktime_t deadline;
	int spin;

	if (!wc->ring_ok)
		return;
	/*
	 * NEVER touch engine registers once the engine is wedged -- not even on
	 * the teardown path.  A wedged Wildcat can stop answering MMIO
	 * altogether, and the reads below then take a Cheetah deferred error
	 * trap ("Bus error response from system bus"), which is an unrecoverable
	 * kernel panic:
	 *
	 *   wc_ring_drain+0x120 <- wildcat_pipe_disable <- drm_simple_kms_crtc_disable
	 *   <- drm_atomic_helper_shutdown <- wildcat_pci_shutdown
	 *
	 * Hardware-hit 2026-07-31 while bringing up P3 textures: a wedge turned
	 * every subsequent `reboot` into a panic needing a manual power cycle.
	 * This used to run anyway when dma_stopping was set, on the theory that
	 * teardown must drain so no in-flight CB still reads coherent slot
	 * memory.  A wedged engine cannot be drained by definition -- the drain
	 * always times out -- and what actually protects that memory is
	 * wc_dma_shutdown() clearing PCI bus mastering immediately afterwards.
	 */
	if (wc_engine_is_wedged(wc))
		return;
	/* A held chain never drains on its own -- it has not been started. */
	wc_swap_wait_release(wc, 30000);
	if (wc_engine_is_wedged(wc))
		return;
	wc->drain_calls++;
	/*
	 * DO NOT put msleep(1) in this loop.
	 *
	 * It was here, and at CONFIG_HZ=100 msleep(1) is a TEN MILLISECOND
	 * minimum -- longer than the entire frame this drain is waiting for.
	 * Every SWAP and every FINISH calls this, so any frame that still had
	 * work queued when it got here paid a full 10 ms tick.  It stayed
	 * invisible for as long as the GL client waited for source-consumed
	 * after every single draw, because that kept the ring empty and the
	 * first poll below almost always found it idle; the moment the client
	 * stopped doing that, a 4000-triangle frame went from 3.6 to 19.7 ms
	 * and the 16 ms was one msleep.
	 *
	 * So: spin briefly first -- the engine is usually within a few tens of
	 * microseconds of done by the time anything drains it -- then fall back
	 * to usleep_range(), which is hrtimer-backed and therefore NOT rounded
	 * up to a jiffy.  The deadline is real wall time, not an iteration
	 * count, so the timeout means what it says.
	 */
	deadline = ktime_add_ms(ktime_get(), 500);
	for (spin = 1; ; spin++) {
		bool idle;
		u32 ctrl, nextcb;

		spin_lock_irqsave(&wc->irq_lock, flags);
		wc_ring_reap(wc);
		ctrl = readl(wc->regs + WC_DMA_CTRL);
		nextcb = readl(wc->regs + WC_DMA_NEXTCB);
		idle = wc->ring_head == wc->ring_tail &&
		       !(ctrl & WC_DMA_BUSY) && !nextcb;
		spin_unlock_irqrestore(&wc->irq_lock, flags);
		if (idle) {
			spin = 0;
			break;
		}
		if (ktime_after(ktime_get(), deadline))
			break;
		/* Counted, because that is the difference between "the hardware
		 * is slow" and "we slept". */
		wc->drain_sleeps++;
		if (spin < 64)
			udelay(10);		/* ~640 us of cheap polling */
		else
			usleep_range(50, 200);
	}
	if (spin) {
		drm_warn(&wc->drm,
			 "ring drain timeout: %u in-flight, ctrl %08x next %08x cur %08x\n",
			 (u32)(wc->ring_head - wc->ring_tail),
			 readl(wc->regs + WC_DMA_CTRL),
			 readl(wc->regs + WC_DMA_NEXTCB),
			 readl(wc->regs + WC_DMA_CURCB));
		if (!READ_ONCE(wc->dma_stopping))
			wc_engine_wedge(wc, "ring drain timeout");
	}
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

	if (!w || !h || wc_engine_is_wedged(wc) ||
	    READ_ONCE(wc->dma_stopping))
		return;
	if (!shadow->data[0].vaddr) {		/* nothing mapped -> would zero-fill */
		drm_err_ratelimited(&wc->drm, "dma flush: no shadow vaddr\n");
		return;
	}
	mutex_lock(&wc->dma_mutex);
	if (READ_ONCE(wc->dma_stopping) || wc_engine_is_wedged(wc))
		goto out;
	wc_ring_drain(wc);
	if (wc_engine_is_wedged(wc) || wc_restore_2d_machine_locked(wc))
		goto out;
	if (param_dma_drain)
		wc_rop_wait(wc->regs);		/* engine idle before we push */
	rows_per = cap_px / w;			/* whole rows per DMA */
	if (rows_per == 0) {
		/* rect wider than the bounce (can't happen: w<=1920 << cap).
		 * Guard against a bounce overflow rather than recurse. */
		drm_err_ratelimited(&wc->drm,
			"dma_scanout: rect width %u exceeds bounce capacity, dropping\n",
			w);
		goto out;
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
				b[i++] = wc_xrgb_to_dma(s[c]);
		}
		b[i++] = cpu_to_le32(0x5a000001);
		b[i++] = cpu_to_le32(0x5b000001);
		ret = __wc_dma_run_locked(wc, wc->dmabuf_bus, i * 4,
					  WC_TBUS_FIFO, 0);
		if (ret) {
			drm_err_ratelimited(&wc->drm,
				"dma flush submit %d (rect %ux%u @%d,%d strip@%u/%u)\n",
				ret, w, sr, x1, y1 + ry, ry, h);
			if (ret == -EIO || ret == -ENODEV)
				break;
		}
		if (param_dma_drain && !wc_engine_is_wedged(wc))
			wc_rop_wait(wc->regs);	/* let the engine drain the FIFO */
	}
	if (param_dma_scanout > 1)		/* verbose: log every flush */
		dev_info_ratelimited(wc->drm.dev,
			"dma flush rect %ux%u @%d,%d (rows_per %u, drain %d)\n",
			w, h, x1, y1, rows_per, param_dma_drain);
out:
	mutex_unlock(&wc->dma_mutex);
}

/* DMA scanout entry (forward-declared before wildcat_flush_rect): the chained
 * ring (default) or the synchronous per-strip path (dma_ring=0, for A/B). */
void wc_flush_rect32_dma(struct wildcat_device *wc,
				struct drm_plane_state *state,
				const struct drm_rect *rect)
{
	if (param_dma_ring && wc->ring_ok)
		wc_flush_rect32_dma_ring(wc, state, rect);
	else
		wc_flush_rect32_dma_sync(wc, state, rect);
}

/* ---- accelerated 2D on the active scanout (DRM_IOCTL_WILDCAT_2D) ----------
 *
 * Draw ONE whitelisted 2D-engine primitive — a solid colour FILL (Rectangle2D
 * with a foreground colour) or an overlap-safe screen->screen COPY — directly
 * into the current scanout surface (IMAGE0 after the truecolor modeset). The
 * caller (wildcat_2d_ioctl) has already validated the op, the rectangle bounds
 * against the live mode, and that the target GEM handle is the framebuffer on
 * the CRTC; this routine owns the hardware sequencing:
 *   - dma_mutex serializes against BOTH scanout paths (the ring flush and the
 *     synchronous submit both take it), so a 2D op never interleaves with a
 *     scanout DMA on the shared FIFO;
 *   - wc_ring_drain() guarantees no in-flight scanout CB is still feeding the
 *     FIFO (TBus 0x6000) before we push PIO command words to the same FIFO;
 *   - GSR is re-asserted to the known-good gsr_main (== boot 0x010f0103) before
 *     any FIFO write — a mis-routed FIFO write is a fatal machine check, and
 *     the broadcast 0x010f01ff is never used here;
 *   - both waits are bounded (wc_rop_wait caps its spin), so a wedged engine
 *     returns -ETIMEDOUT instead of hanging.
 * These are small fixed command packets (no inline pixels, no host DMA), so PIO
 * is used directly — the same path wc_fast_clear / the 8bpp heal-copy already
 * drive. `rlow_color` is the hardware red-low pixel value (FILL only). */
int wc_2d_op(struct wildcat_device *wc, bool is_copy,
	     u32 dx, u32 dy, u32 w, u32 h, u32 sx, u32 sy, u32 rlow_color,
	     u64 *out_seq)
{
	unsigned long flags;
	int ret = 0;

	if (out_seq)
		*out_seq = 0;
	if (wc_engine_is_wedged(wc))
		return -EIO;

	mutex_lock(&wc->dma_mutex);
	if (READ_ONCE(wc->dma_stopping)) {
		ret = -ENODEV;
		goto out;
	}
	if (wc_engine_is_wedged(wc)) {
		ret = -EIO;
		goto out;
	}
	wc_ring_drain(wc);			/* no scanout DMA on the FIFO */
	if (wc_engine_is_wedged(wc)) {
		ret = -EIO;
		goto out;
	}
	if (!wc_rop_wait(wc->regs)) {		/* engine idle before we push */
		ret = -ETIMEDOUT;
		wc_engine_wedge(wc, "2D pre-submit idle timeout");
		goto out;
	}
	wc_write_gsr(wc, wc->gsr_main);		/* known-good routing (no-op if set) */
	ret = wc_restore_2d_machine_locked(wc);
	if (ret)
		goto out;
	if (is_copy)
		wc_copy_jfb(wc->regs, sx, sy, dx, dy, w, h);
	else
		wc_fill_jfb(wc->regs, dx, dy, w, h, rlow_color,
			    WC_ROP_COPY, 0xffffffff);
	if (!wc_rop_wait(wc->regs)) {		/* op retired */
		ret = -ETIMEDOUT;
		wc_engine_wedge(wc, "2D completion timeout");
		goto out;
	}
	if (out_seq) {
		u64 seq = ++wc->submit_seq_next;

		/*
		 * CLEAR is PIO rather than a ring job, but reaches the same ABI
		 * source-consumed boundary synchronously after wc_rop_wait().
		 * Serialize publication with the IRQ reaper's DRAW updates.
		 */
		spin_lock_irqsave(&wc->irq_lock, flags);
		if (seq > READ_ONCE(wc->submit_seq_dma_done))
			WRITE_ONCE(wc->submit_seq_dma_done, seq);
		spin_unlock_irqrestore(&wc->irq_lock, flags);
		*out_seq = seq;
		wake_up_all(&wc->submit_wq);
	}
out:
	mutex_unlock(&wc->dma_mutex);
	return ret;
}

/*
 * Upload packed native-endian XRGB8888 rows through the RHEL3
 * 0x31701080 image-write primitive.  The ioctl has already copied `pixels`
 * into page-aligned kernel storage and proved the active-scanout ownership.
 *
 * The 2 MiB shared bounce is larger than the vendor command-buffer envelope;
 * obey the stricter 0x17f3c-word limit and split only between complete rows.
 * Each synchronous DMA return makes the bounce reusable.  The final ROP wait
 * is the separate render-retired boundary promised by ABI 1.38.
 */
int wc_2d_upload(struct wildcat_device *wc, u32 dx, u32 dy, u32 w, u32 h,
		 const u32 *pixels)
{
	const unsigned int max_words =
		min_t(unsigned int, WC_IMGWR_MAX_WORDS,
		      WC_DMABUF_SIZE / sizeof(u32));
	const unsigned int cap_px = max_words - WC_IMGWR_OVERHEAD;
	unsigned int rows_per, ry;
	int ret = 0;

	if (!pixels || !w || !h)
		return -EINVAL;
	if (!wc->dma_ok || wc->raw_dma_blocked ||
	    READ_ONCE(wc->dma_stopping))
		return -EOPNOTSUPP;
	if (wc_engine_is_wedged(wc))
		return -EIO;
	rows_per = cap_px / w;
	if (!rows_per)
		return -E2BIG;

	mutex_lock(&wc->dma_mutex);
	if (READ_ONCE(wc->dma_stopping)) {
		ret = -ENODEV;
		goto out;
	}
	if (wc_engine_is_wedged(wc)) {
		ret = -EIO;
		goto out;
	}
	wc_ring_drain(wc);
	if (wc_engine_is_wedged(wc)) {
		ret = -EIO;
		goto out;
	}
	if (!wc_rop_wait(wc->regs)) {
		ret = -ETIMEDOUT;
		wc_engine_wedge(wc, "2D upload pre-submit idle timeout");
		goto out;
	}
	wc_write_gsr(wc, wc->gsr_main);
	ret = wc_restore_2d_machine_locked(wc);
	if (ret)
		goto out;

	for (ry = 0; ry < h; ry += rows_per) {
		unsigned int strip_rows = min(rows_per, h - ry);
		unsigned int i, row, column;
		u32 *bounce = wc->dmabuf;

		i = wc_image_write_hdr(bounce, dx, dy + ry, w, strip_rows);
		for (row = 0; row < strip_rows; row++) {
			const u32 *source = pixels + (size_t)(ry + row) * w;

			for (column = 0; column < w; column++)
				bounce[i++] = wc_xrgb_to_dma(source[column]);
		}
		bounce[i++] = cpu_to_le32(0x5a000001);
		bounce[i++] = cpu_to_le32(0x5b000001);
		if (WARN_ON_ONCE(i > max_words)) {
			ret = -E2BIG;
			goto out;
		}
		ret = __wc_dma_run_locked(wc, wc->dmabuf_bus,
					  i * sizeof(u32), WC_TBUS_FIFO, 0);
		if (ret)
			goto out;
	}

	if (!wc_rop_wait(wc->regs)) {
		ret = -ETIMEDOUT;
		wc_engine_wedge(wc, "2D upload completion timeout");
	}
out:
	mutex_unlock(&wc->dma_mutex);
	return ret;
}

/*
 * Full-target fragment clear.  It follows the current 3D target, so it covers
 * private pbuffers, single-buffered IMAGE0 and hidden IMAGE1 without exposing
 * a target address to userspace.  A clear may be the first 3D command: in that
 * case the builder installs the context/target bootstrap but deliberately
 * leaves the primitive execute table for the first DRAW.
 */
int wc_3d_clear(struct wildcat_device *wc, u32 buffers, u32 clear_color,
		u32 clear_depth, u32 color_write_mask, bool alpha_buffer,
		u32 stencil_word, u64 *out_seq)
{
	unsigned long flags;
	u32 command_words;
	u64 seq;
	bool first_use;
	int ret;

	*out_seq = 0;
	if (!wc->dma_ok || READ_ONCE(wc->dma_stopping))
		return -ENODEV;
	if (wc_engine_is_wedged(wc))
		return -EIO;
	if (wc->raw_dma_blocked ||
	    wc->ucode_mode != DRM_WILDCAT_UCODE_GEOMETRY)
		return -EOPNOTSUPP;
	if (!buffers ||
	    (buffers & ~(WC3D_CLEAR_COLOR | WC3D_CLEAR_DEPTH |
			 WC3D_CLEAR_STENCIL)))
		return -EINVAL;

	mutex_lock(&wc->dma_mutex);
	if (READ_ONCE(wc->dma_stopping)) {
		ret = -ENODEV;
		goto out;
	}
	if (wc_engine_is_wedged(wc)) {
		ret = -EIO;
		goto out;
	}
	if (wc->context3d.draw_image > 1) {
		ret = -EOPNOTSUPP;
		goto out;
	}

	wc_ring_drain(wc);
	if (wc_engine_is_wedged(wc)) {
		ret = -EIO;
		goto out;
	}
	wc_write_gsr(wc, wc->gsr_main);
	ret = wc_3d_build_clear_locked(
		wc, wc->dmabuf, WC_DMABUF_SIZE / sizeof(__le32),
		buffers, clear_color, clear_depth, color_write_mask, alpha_buffer,
		stencil_word, &command_words, &first_use);
	if (ret)
		goto out;
	ret = __wc_dma_run_locked(wc, wc->dmabuf_bus,
				  command_words * sizeof(__le32),
				  WC_TBUS_FIFO, 0);
	if (ret)
		goto out;
	wc->context3d.machine_3d = true;

	wc_3d_state_queued_locked(wc, first_use, false);
	seq = ++wc->submit_seq_next;
	spin_lock_irqsave(&wc->irq_lock, flags);
	if (seq > READ_ONCE(wc->submit_seq_dma_done))
		WRITE_ONCE(wc->submit_seq_dma_done, seq);
	spin_unlock_irqrestore(&wc->irq_lock, flags);
	*out_seq = seq;
	wc->context3d.drawn_since_swap = true;
	wake_up_all(&wc->submit_wq);
	/* drm_dbg, NOT drm_info: this runs once per frame, and this board's
	 * console is ttyS0 at 9600 baud with ignore_loglevel, where a line this
	 * long is ~140 ms of synchronous output INSIDE the ioctl.  See the SWAP
	 * line in wc_3d_swap() for the measurement. */
	drm_dbg(&wc->drm,
		"CLEAR seq %llu: buffers %#x draw IMAGE%u colour %08x mask %08x depth %08x stencil %04x alpha %u%s\n",
		(unsigned long long)seq, buffers, wc->context3d.draw_image,
		clear_color, color_write_mask, clear_depth, stencil_word,
		alpha_buffer, first_use ? " (context bootstrap)" : "");
	ret = 0;
out:
	mutex_unlock(&wc->dma_mutex);
	return ret;
}

/*
 * DEBUG (occlusion_probe=1): safe Solaris depth-visibility measurement.
 *
 * The DRAW prefix first emits ogl_ifb_eval_occlusion_test's exact reset
 * packet.  After source-DMA retirement, this function mirrors
 * jfb_save_depthvis_one_screen:
 *
 *   Cougar flush command -> one-word TBus 0x8000 drain ->
 *   one-word alpha/depth register read from TBus 0x82dc
 *
 * All three operations form one ordered DMA chain.  This avoids the old
 * RHEL3 PIO reconstruction, its broadcast-GSR writes and its repeated-use
 * hang.  Caller holds dma_mutex after wc_ring_drain().
 */
#define WC_DEPTHVIS_DRAIN_OFFSET	0x100
#define WC_DEPTHVIS_RESULT_OFFSET	0x104
#define WC_TBUS_ALPHA_DEPTH		0x82dc
static int wc_depthvis_probe_locked(struct wildcat_device *wc, u64 seq)
{
	__le32 *command = wc->dmabuf;
	__le32 *drain = (__le32 *)((u8 *)wc->dmabuf +
				   WC_DEPTHVIS_DRAIN_OFFSET);
	__le32 *result = (__le32 *)((u8 *)wc->dmabuf +
				    WC_DEPTHVIS_RESULT_OFFSET);
	__le32 *cb0 = wc->cb;
	__le32 *cb1 = cb0 + WC_CB_WORDS;
	__le32 *cb2 = cb1 + WC_CB_WORDS;
	dma_addr_t cb1_bus = wc->cb_bus + WC_CB_BYTES;
	dma_addr_t cb2_bus = cb1_bus + WC_CB_BYTES;
	u32 command_words, raw, visibility;
	int ret;

	BUILD_BUG_ON(WC3D_FRAGMENT_FLUSH_WORDS * sizeof(__le32) >
		     WC_DEPTHVIS_DRAIN_OFFSET);
	BUILD_BUG_ON(3 * WC_CB_BYTES > PAGE_SIZE);

	ret = wc_3d_build_fragment_flush(command,
					 WC_DEPTHVIS_DRAIN_OFFSET /
					 sizeof(*command),
					 wc->num_cougars, &command_words);
	if (ret)
		return ret;
	*drain = cpu_to_le32(0xa5a5a5a5);
	*result = cpu_to_le32(0xa5a5a5a5);

	wc_dma_build_cb(cb0, wc->dmabuf_bus,
			command_words * sizeof(__le32),
			WC_TBUS_FIFO, 0, cb1_bus);
	wc_dma_build_cb(cb1,
			wc->dmabuf_bus + WC_DEPTHVIS_DRAIN_OFFSET,
			sizeof(*drain), WC_TBUS_DB_READ, WC_CB_READ, cb2_bus);
	wc_dma_build_cb(cb2,
			wc->dmabuf_bus + WC_DEPTHVIS_RESULT_OFFSET,
			sizeof(*result), WC_TBUS_ALPHA_DEPTH,
			WC_CB_READ | WC_CB_INT_EN, 0);

	ret = __wc_dma_kick_wait_locked(wc, wc->cb_bus,
					 "depth-visibility readback timeout");
	if (ret) {
		drm_err(&wc->drm,
			"depthvis_probe: ordered DMA chain failed (%d)\n", ret);
		return ret;
	}
	dma_rmb();
	raw = le32_to_cpu(*result);
	visibility = (raw & 0x00f00000) >> 20;
	drm_info(&wc->drm,
		 "depthvis_probe: DRAW seq %llu alpha/depth %08x visibility 0x%x (%s), drain %08x\n",
		 (unsigned long long)seq, raw, visibility,
		 visibility ? "samples passed" : "no samples passed",
		 le32_to_cpu(*drain));
	return 0;
}

/*
 * Production render-finished boundary (DRM_WILDCAT_SUBMIT_FINISH).
 *
 * Every DRAW already ends in the validator-enforced seven-word
 * `0x63800000, 0` trailer, which both vendors emit at their GL flush/finish and
 * DDX idle boundaries (proved producer semantics, findings
 * kernel_3d_completion_semantics 2.2/6).  That trailer alone is a host-invisible
 * command; retiring its DMA proves only that the source slot is reusable.
 *
 * This adds the second half of the vendor's strongest finish shape, Solaris
 * `ogl_ifb_flush_cache_sync`: a device-to-host read whose data the engine can
 * only produce after the preceding fragment work has drained.  The command side
 * is `jfb_flush_one_screen`'s one-pixel broadcast request; the payload side is
 * one 32-bit ordered read from TBus 0x8000.  Only the read descriptor
 * interrupts, so the completion cannot be reported before its bytes land.
 *
 * Honest limits: this is a fragment-pipeline drain, observed on hardware to
 * order after rasterization (the same chain reads post-draw visibility state).
 * It says nothing about display scanout having shown the result.
 *
 * Caller holds dma_mutex and has drained the asynchronous ring.
 */
#define WC_FINISH_DRAIN_OFFSET	0x100
static int wc_3d_render_finish_locked(struct wildcat_device *wc)
{
	__le32 *command = wc->dmabuf;
	__le32 *drain = (__le32 *)((u8 *)wc->dmabuf + WC_FINISH_DRAIN_OFFSET);
	__le32 *cb0 = wc->cb;
	__le32 *cb1 = cb0 + WC_CB_WORDS;
	dma_addr_t cb1_bus = wc->cb_bus + WC_CB_BYTES;
	u32 command_words;
	int ret;

	BUILD_BUG_ON(WC3D_FRAGMENT_FLUSH_WORDS * sizeof(__le32) >
		     WC_FINISH_DRAIN_OFFSET);
	BUILD_BUG_ON(2 * WC_CB_BYTES > PAGE_SIZE);

	ret = wc_3d_build_fragment_flush(command,
					 WC_FINISH_DRAIN_OFFSET /
					 sizeof(*command),
					 wc->num_cougars, &command_words);
	if (ret)
		return ret;
	*drain = cpu_to_le32(0xa5a5a5a5);

	wc_dma_build_cb(cb0, wc->dmabuf_bus,
			command_words * sizeof(__le32),
			WC_TBUS_FIFO, 0, cb1_bus);
	wc_dma_build_cb(cb1, wc->dmabuf_bus + WC_FINISH_DRAIN_OFFSET,
			sizeof(*drain), WC_TBUS_DB_READ,
			WC_CB_READ | WC_CB_INT_EN, 0);

	ret = __wc_dma_kick_wait_locked(wc, wc->cb_bus,
					"render-finish drain timeout");
	if (ret) {
		drm_err(&wc->drm,
			"render finish: ordered flush/read chain failed (%d)\n",
			ret);
		return ret;
	}
	dma_rmb();
	return 0;
}

/*
 * Drain the fragment pipeline and publish the render-finished sequence for all
 * work submitted so far.  Serialized against every other engine producer.
 */
int wc_3d_render_finish(struct wildcat_device *wc, u64 *out_seq)
{
	unsigned long flags;
	u64 seq;
	int ret;

	*out_seq = 0;
	if (!wc->dma_ok || READ_ONCE(wc->dma_stopping))
		return -ENODEV;
	if (wc_engine_is_wedged(wc))
		return -EIO;
	if (wc->raw_dma_blocked || wc->ucode_mode != DRM_WILDCAT_UCODE_GEOMETRY)
		return -EOPNOTSUPP;

	mutex_lock(&wc->dma_mutex);
	if (READ_ONCE(wc->dma_stopping)) {
		ret = -ENODEV;
		goto out;
	}
	if (wc_engine_is_wedged(wc)) {
		ret = -EIO;
		goto out;
	}
	seq = wc->submit_seq_next;
	if (!seq) {			/* nothing was ever submitted */
		ret = 0;
		goto out;
	}
	wc_ring_drain(wc);		/* prior source DMA retired first */
	if (wc_engine_is_wedged(wc)) {
		ret = -EIO;
		goto out;
	}
	wc_write_gsr(wc, wc->gsr_main);	/* known-good per-head route */
	ret = wc_3d_render_finish_locked(wc);
	if (ret)
		goto out;

	spin_lock_irqsave(&wc->irq_lock, flags);
	if (seq > wc->submit_seq_render_done)
		WRITE_ONCE(wc->submit_seq_render_done, seq);
	if (seq > READ_ONCE(wc->submit_seq_dma_done))
		WRITE_ONCE(wc->submit_seq_dma_done, seq);
	spin_unlock_irqrestore(&wc->irq_lock, flags);
	*out_seq = seq;
	wake_up_all(&wc->submit_wq);
out:
	mutex_unlock(&wc->dma_mutex);
	return ret;
}

/* ---- P3 texture memory, gate 1 ----------------------------------------- *
 *
 * Upload:   one CB.  Command words and texel dwords are contiguous in the
 *           bounce buffer and both go to WC_TBUS_FIFO, exactly as RHEL3
 *           C3RestoreMap does it (dwFlags 8: immediate words and dwByteCount
 *           payload both land on TBus 0x6000 because bit 0 and bit 0x8000 are
 *           clear -- WCDmaTransfer @00036db4).
 * Readback: two CBs.  Command words to WC_TBUS_FIFO, then a device-to-host
 *           read of width*height*4 bytes from WC_TBUS_DB_READ, which is the
 *           target C3SaveMap's second CGStartDma selects with dwFlags 0x125
 *           (bit 0 set -> 0x8000, bit 2 set -> read).  Same ordered chain
 *           shape as wc_depthvis_probe_locked.
 *
 * Texel byte order: the command stream carries the client's R,G,B,A byte
 * sequence verbatim -- every copy arm of the vendor's __TCDrawPixelsTiles is a
 * plain memcpy with no swizzle or swap.  We therefore memcpy the staging bytes
 * and do NOT byte-swap them, while command WORDS keep their single
 * cpu_to_le32.  Identical wire bytes on both endians; same rule
 * wc_build_image_write already follows.
 */
#define WC_TEX_CMD_OFFSET	0
#define WC_TEX_READ_DATA_OFFSET	0x100
/* Kept in step with the -E2BIG gate in wc_tex_transfer() for the readback
 * direction, which lands the whole map in the bounce in one go. */
static_assert(WC_TEX_CHUNK_TEXEL_BYTES ==
	      WC_DMABUF_SIZE - WC_TEX_READ_DATA_OFFSET - 0x200);

/* Cougar set the texels are broadcast to.  In the bounded single-head case the
 * per-Cougar route word and the load mask coincide: C3TexSetMasks yields
 * loadMask 3 for numCougars 2 / DualDisplay 1 / allocMode 0, and
 * WCDrmInit's dwSubsystemMask for head 0 with SubsystemBitsPerHead 2 is also 3
 * (findings p3_texture_word_level_spec sections 3 and 5b).  One transfer then
 * writes both Cougars at the same texture address -- the mirrored layout. */
static u32 wc_tex_cougar_mask(struct wildcat_device *wc)
{
	return (1u << wc->num_cougars) - 1u;
}

/*
 * Upload one map, in as many PassThrough segments as the bounce buffer needs.
 *
 * The vendor's own split is quoted in wc3d_build_texture_upload(): the FIRST
 * segment carries the command header plus as many texels as fit, and each
 * further segment is one bare envelope word plus more texels, with no second
 * header -- the map's configuration and address are established once and the
 * engine keeps consuming texel words for it.  C3RestoreMap@0002699f splits at
 * the 22-bit segment count field; we split at the bounce buffer, which is
 * smaller, and the protocol is the same either way.
 *
 * A texture that fits in one chunk -- every texture any game here uses -- takes
 * exactly the single-kick path this function has always taken.
 */
static int wc_tex_upload_locked(struct wildcat_device *wc, u32 target,
				u32 width, u32 height, u32 depth,
				u32 address, const void *texels)
{
	const u8 *src = texels;
	u64 left = (u64)width * height * depth * 4;
	bool first = true;
	int ret;

	while (left) {
		u32 cmd_words, close_words = 0;
		u32 chunk = left > WC_TEX_CHUNK_TEXEL_BYTES ?
			    WC_TEX_CHUNK_TEXEL_BYTES : (u32)left;

		if (first)
			ret = wc_3d_build_tex_upload(wc->dmabuf,
						     WC3D_TEX_OPEN_WORDS +
						     WC3D_TEX_UPLOAD_HDR_WORDS,
						     target, width, height,
						     depth, address,
						     wc_tex_cougar_mask(wc),
						     wc_tex_cougar_mask(wc),
						     chunk / sizeof(__le32),
						     &cmd_words);
		else
			ret = wc_3d_build_tex_upload_continue(
				wc->dmabuf, 1, chunk / sizeof(__le32),
				&cmd_words);
		if (ret)
			return ret;
		/*
		 * The payload MUST start at the word after the envelope: that
		 * word describes one contiguous block of header-plus-texels, so
		 * a gap would be parsed as commands.  The segment close follows
		 * the last texel of the LAST chunk only.
		 */
		memcpy((u8 *)wc->dmabuf + cmd_words * sizeof(__le32), src,
		       chunk);
		if (chunk == left) {
			ret = wc_3d_build_tex_close(
				(__le32 *)((u8 *)wc->dmabuf +
					   cmd_words * sizeof(__le32) + chunk),
				WC3D_TEX_CLOSE_WORDS, &close_words);
			if (ret)
				return ret;
		}

		wc_dma_build_cb(wc->cb, wc->dmabuf_bus,
				(cmd_words + close_words) * sizeof(__le32) +
				chunk,
				WC_TBUS_FIFO, WC_CB_INT_EN, 0);
		ret = __wc_dma_kick_wait_locked(wc, wc->cb_bus,
						"texture upload timeout");
		if (ret) {
			drm_err(&wc->drm, "tex upload: DMA failed (%d)\n", ret);
			return ret;
		}
		src += chunk;
		left -= chunk;
		first = false;
	}
	return 0;
}

static int wc_tex_readback_locked(struct wildcat_device *wc, u32 target,
				  u32 width, u32 height, u32 depth,
				  u32 address, void *out)
{
	__le32 *cmd = (__le32 *)((u8 *)wc->dmabuf + WC_TEX_CMD_OFFSET);
	u8 *data = (u8 *)wc->dmabuf + WC_TEX_READ_DATA_OFFSET;
	__le32 *cb0 = wc->cb;
	__le32 *cb1 = cb0 + WC_CB_WORDS;
	__le32 *cb2 = cb1 + WC_CB_WORDS;
	dma_addr_t cb1_bus = wc->cb_bus + WC_CB_BYTES;
	dma_addr_t cb2_bus = cb1_bus + WC_CB_BYTES;
	__le32 *close;
	u32 cmd_words, close_words, texel_bytes, close_offset;
	int ret;

	BUILD_BUG_ON((WC3D_TEX_OPEN_WORDS + WC3D_TEX_READBACK_WORDS) *
		     sizeof(__le32) > WC_TEX_READ_DATA_OFFSET);
	BUILD_BUG_ON(3 * WC_CB_BYTES > PAGE_SIZE);
	texel_bytes = width * height * depth * 4;
	close_offset = ALIGN(WC_TEX_READ_DATA_OFFSET + texel_bytes, 0x100);
	if (close_offset + WC3D_TEX_CLOSE_WORDS * sizeof(__le32) >
	    WC_DMABUF_SIZE)
		return -E2BIG;
	close = (__le32 *)((u8 *)wc->dmabuf + close_offset);

	/* readMask is 1 for the bounded case: Cougar 0 owns the allocation and
	 * is the one read back (findings p3_texture_word_level_spec section 3). */
	ret = wc_3d_build_tex_readback(cmd,
				       WC_TEX_READ_DATA_OFFSET / sizeof(__le32),
				       target, width, height, depth, address, 0,
				       &cmd_words);
	if (ret)
		return ret;
	ret = wc_3d_build_tex_close(close, WC3D_TEX_CLOSE_WORDS, &close_words);
	if (ret)
		return ret;
	memset(data, 0xa5, texel_bytes);

	wc_dma_build_cb(cb0, wc->dmabuf_bus + WC_TEX_CMD_OFFSET,
			cmd_words * sizeof(__le32), WC_TBUS_FIFO, 0, cb1_bus);
	wc_dma_build_cb(cb1, wc->dmabuf_bus + WC_TEX_READ_DATA_OFFSET,
			texel_bytes,
			WC_TBUS_DB_READ, WC_CB_READ, cb2_bus);
	wc_dma_build_cb(cb2, wc->dmabuf_bus + close_offset,
			close_words * sizeof(__le32), WC_TBUS_FIFO,
			WC_CB_INT_EN, 0);

	ret = __wc_dma_kick_wait_locked(wc, wc->cb_bus,
					"texture readback timeout");
	if (ret) {
		drm_err(&wc->drm, "tex readback: DMA chain failed (%d)\n", ret);
		return ret;
	}
	dma_rmb();
	memcpy(out, data, texel_bytes);
	return 0;
}

/* Shared entry: serialize against every other engine producer, drain the
 * asynchronous ring, reassert the known-good route, then run one block. */
int wc_tex_transfer(struct wildcat_device *wc, bool upload, u32 target,
		    u32 width, u32 height, u32 depth, u32 address, void *buffer)
{
	u64 texel_bytes = (u64)width * height * depth * 4;
	int ret;

	if (!wc->dma_ok || READ_ONCE(wc->dma_stopping))
		return -ENODEV;
	if (wc_engine_is_wedged(wc))
		return -EIO;
	if (wc->raw_dma_blocked)
		return -EOPNOTSUPP;
	/*
	 * The two directions have different ceilings.  A readback lands the
	 * whole map in the bounce in one device-to-host transfer, so it is
	 * bounded by the bounce; an upload streams the map as several segments,
	 * so it is bounded only by what the sampler can describe.
	 */
	if (upload) {
		if (texel_bytes > WC_TEX_MAX_TEXEL_BYTES)
			return -E2BIG;
	} else if (texel_bytes > WC_TEX_MAX_READBACK_BYTES ||
		   WC_TEX_READ_DATA_OFFSET + texel_bytes + 0x200 >
		   WC_DMABUF_SIZE) {
		return -E2BIG;
	}

	mutex_lock(&wc->dma_mutex);
	if (READ_ONCE(wc->dma_stopping)) {
		ret = -ENODEV;
		goto out;
	}
	if (wc_engine_is_wedged(wc)) {
		ret = -EIO;
		goto out;
	}
	wc_ring_drain(wc);
	if (wc_engine_is_wedged(wc)) {
		ret = -EIO;
		goto out;
	}
	wc_write_gsr(wc, wc->gsr_main);
	ret = upload ?
		wc_tex_upload_locked(wc, target, width, height, depth, address,
				     buffer) :
		wc_tex_readback_locked(wc, target, width, height, depth, address,
				       buffer);
out:
	mutex_unlock(&wc->dma_mutex);
	return ret;
}

/* ---- Solaris jfb framebuffer state-store/state-load transfer ----------- *
 *
 * Fully typed oracle chain:
 *   ifb_pm_save_fb_mem@0011bbdc
 *     -> ifb_save_graphics_state@0011aca8 (opcode 0x59000000)
 *   ifb_pm_restore_fb_mem@0011c258
 *     -> ifb_restore_graphics_state@0011ade0 (opcode 0x58000000)
 *
 * jfb passes the fbmem allocator's nonzero global byte offset divided by four,
 * divides the allocation word count across four address-bit-selected regions,
 * and repeats the transfer for every Cougar.  Hardware proves that these eight
 * Cougar/region routes are independent and that each low address has a
 * 0x400000-word period; they are an engine representation, not a linear CPU
 * BAR0 layout.
 *
 * STORE is command -> device-to-host DB read.  LOAD consumes address/data
 * pairs followed by 0xffffffff, then the ordinary two-word segment close.
 * The first word's count is total packet words minus one, exactly as jfb's
 * `dwWordCount + 9 | 0x00400000` once dwWordCount is 2*N+1.
 */
#define WC_FB_READ_DATA_OFFSET	0x100u

static u32 wc_fb_engine_address(u32 region, u32 word_offset)
{
	return BIT(28u + region) | word_offset;
}

static void wc_fb_route_words(u32 cougar, u32 *route, u32 *mask_word)
{
	u32 mask = BIT(cougar);

	*route = 0x54ff0000u | (mask << 8) | mask;
	*mask_word = 0x5c000000u | mask;
}

static int wc_fbmem_upload_locked(struct wildcat_device *wc, u32 cougar,
				  u32 region, u32 word_offset,
				  u32 word_count, const u32 *data)
{
	__le32 *cmd = wc->dmabuf;
	u32 address = wc_fb_engine_address(region, word_offset);
	u32 route, mask_word, i, words = 2u * word_count + 11u;

	wc_fb_route_words(cougar, &route, &mask_word);
	cmd[0] = cpu_to_le32(0x00400000u | (words - 1u));
	cmd[1] = cpu_to_le32(0x5b000002u);
	cmd[2] = cpu_to_le32(0x5a000000u);
	cmd[3] = cpu_to_le32(route);
	cmd[4] = cpu_to_le32(mask_word);
	cmd[5] = cpu_to_le32(0x58000000u);
	cmd[6] = cpu_to_le32(address);
	cmd[7] = cpu_to_le32(2u * word_count + 1u);
	for (i = 0; i < word_count; i++) {
		cmd[8 + 2 * i] = cpu_to_le32(address + i);
		cmd[9 + 2 * i] = cpu_to_le32(data[i]);
	}
	cmd[8 + 2 * word_count] = cpu_to_le32(0xffffffffu);
	cmd[9 + 2 * word_count] = cpu_to_le32(0x5a000001u);
	cmd[10 + 2 * word_count] = cpu_to_le32(0x5b000001u);

	wc_dma_build_cb(wc->cb, wc->dmabuf_bus, words * sizeof(*cmd),
			WC_TBUS_FIFO, WC_CB_INT_EN, 0);
	return __wc_dma_kick_wait_locked(wc, wc->cb_bus,
					"framebuffer state-load timeout");
}

static int wc_fbmem_readback_locked(struct wildcat_device *wc, u32 cougar,
				    u32 region, u32 word_offset,
				    u32 word_count, u32 *out)
{
	__le32 *cmd = wc->dmabuf;
	__le32 *data = (__le32 *)((u8 *)wc->dmabuf +
					 WC_FB_READ_DATA_OFFSET);
	__le32 *cb0 = wc->cb;
	__le32 *cb1 = cb0 + WC_CB_WORDS;
	dma_addr_t cb1_bus = wc->cb_bus + WC_CB_BYTES;
	u32 address = wc_fb_engine_address(region, word_offset);
	u32 route, mask_word, i;
	int ret;

	wc_fb_route_words(cougar, &route, &mask_word);
	cmd[0] = cpu_to_le32(0x00400009u);
	cmd[1] = cpu_to_le32(0x5b000002u);
	cmd[2] = cpu_to_le32(0x5a000000u);
	cmd[3] = cpu_to_le32(route);
	cmd[4] = cpu_to_le32(mask_word);
	cmd[5] = cpu_to_le32(0x59000000u);
	cmd[6] = cpu_to_le32(address);
	cmd[7] = cpu_to_le32(word_count);
	cmd[8] = cpu_to_le32(0x5a000001u);
	cmd[9] = cpu_to_le32(0x5b000001u);
	memset(data, 0xa5, word_count * sizeof(*data));

	wc_dma_build_cb(cb0, wc->dmabuf_bus, 10 * sizeof(*cmd),
			WC_TBUS_FIFO, 0, cb1_bus);
	wc_dma_build_cb(cb1, wc->dmabuf_bus + WC_FB_READ_DATA_OFFSET,
			word_count * sizeof(*data), WC_TBUS_DB_READ,
			WC_CB_READ | WC_CB_INT_EN, 0);
	ret = __wc_dma_kick_wait_locked(wc, wc->cb_bus,
					"framebuffer state-store timeout");
	if (ret)
		return ret;
	dma_rmb();
	for (i = 0; i < word_count; i++)
		out[i] = le32_to_cpu(data[i]);
	return 0;
}

int wc_fbmem_transfer(struct wildcat_device *wc, bool upload, u32 cougar,
		      u32 region, u32 word_offset, u32 word_count,
		      u32 *buffer)
{
	int ret;

	if (!wc->dma_ok || READ_ONCE(wc->dma_stopping))
		return -ENODEV;
	if (wc_engine_is_wedged(wc))
		return -EIO;
	if (wc->raw_dma_blocked ||
	    wc->ucode_mode != DRM_WILDCAT_UCODE_GEOMETRY)
		return -EOPNOTSUPP;
	if (cougar >= wc->num_cougars || region >= 4 ||
	    word_count < WC_FB_MIN_TRANSFER_WORDS ||
	    word_count > WC_FB_MAX_TRANSFER_WORDS ||
	    (word_count & (WC_FB_MIN_TRANSFER_WORDS - 1u)) ||
	    (word_offset & (WC_FB_WORD_ALIGNMENT - 1u)) ||
	    word_count > WC_FB_ADDRESS_WINDOW_WORDS -
			 (word_offset & (WC_FB_ADDRESS_WINDOW_WORDS - 1u)))
		return -EINVAL;

	mutex_lock(&wc->dma_mutex);
	if (READ_ONCE(wc->dma_stopping)) {
		ret = -ENODEV;
		goto out;
	}
	if (wc_engine_is_wedged(wc)) {
		ret = -EIO;
		goto out;
	}
	wc_ring_drain(wc);
	if (wc_engine_is_wedged(wc)) {
		ret = -EIO;
		goto out;
	}
	wc_write_gsr(wc, wc->gsr_main);
	ret = upload ?
		wc_fbmem_upload_locked(wc, cougar, region, word_offset,
					 word_count, buffer) :
		wc_fbmem_readback_locked(wc, cougar, region, word_offset,
					   word_count, buffer);
	if (!ret)
		wc->context3d.machine_3d = true;
out:
	mutex_unlock(&wc->dma_mutex);
	return ret;
}

/*
 * Present one completed physical IMAGE buffer without copying it.
 *
 * DRAW and SWAP share dma_mutex, so the target colour mode cannot change while
 * a stream is being built or queued.  The asynchronous geometry ring is
 * drained first, then the production fragment-dependent read establishes the
 * render-finished boundary.  Only after that read completes do we submit the
 * exact vendor bank-0x64/control-plane packet selecting the completed draw
 * image.  State toggles only after that packet's DMA has retired.
 */
int wc_3d_swap(struct wildcat_device *wc, u64 *out_seq)
{
	unsigned long flags;
	u32 completed_image, next_image, swap_words;
	ktime_t tenter, tlock, t0, t1, t2;
	u64 seq;
	int ret;

	*out_seq = 0;
	if (!wc->dma_ok || READ_ONCE(wc->dma_stopping))
		return -ENODEV;
	if (wc_engine_is_wedged(wc))
		return -EIO;
	if (wc->raw_dma_blocked ||
	    wc->ucode_mode != DRM_WILDCAT_UCODE_GEOMETRY)
		return -EOPNOTSUPP;

	tenter = ktime_get();
	mutex_lock(&wc->dma_mutex);
	tlock = ktime_get();
	if (READ_ONCE(wc->dma_stopping)) {
		ret = -ENODEV;
		goto out;
	}
	if (wc_engine_is_wedged(wc)) {
		ret = -EIO;
		goto out;
	}
	if (!wc->context3d.double_buffered ||
	    wc->context3d.target.explicit_base ||
	    !wc->context3d.target.valid ||
	    wc->context3d.target.width != wc->width ||
	    wc->context3d.target.height != wc->height ||
	    wc->context3d.draw_image > 1 ||
	    wc->context3d.display_image > 1 ||
	    wc->context3d.draw_image == wc->context3d.display_image) {
		ret = -EOPNOTSUPP;
		goto out;
	}

	/*
	 * Nothing was drawn since the last swap, so there is no new frame.
	 *
	 * Flipping anyway would present the OTHER image, whose contents are
	 * whatever was drawn into it two frames ago -- or nothing at all, which
	 * is what a client sees as a black flash.  GL leaves the back buffer
	 * undefined after a swap, so both answers are legal, but a driver that
	 * implements the swap as a COPY appears to preserve it and this one does
	 * not, which is why an application that swaps without redrawing looks
	 * fine elsewhere and blinks here.  Quake II does exactly that while a map
	 * loads: the console and the LOADING plaque alternated with black.
	 *
	 * Presenting the same image again is both cheaper and closer to what the
	 * application meant: no new frame, no change on screen.
	 */
	if (!wc->context3d.drawn_since_swap) {
		wc->swap_skipped_undrawn++;
		ret = 0;
		goto publish;
	}

	completed_image = wc->context3d.draw_image;
	next_image = completed_image ^ 1;
	wc->swap_img[completed_image & 1]++;
	seq = wc->submit_seq_next;

	/* Three phases, timed apart: whether 122 ms per swap is the fragment
	 * pipeline draining or this driver sleeping was never checked. */
	t0 = ktime_get();
	wc_ring_drain(wc);
	t1 = ktime_get();
	if (wc_engine_is_wedged(wc)) {
		ret = -EIO;
		goto out;
	}
	wc_write_gsr(wc, wc->gsr_main);
	if (seq) {
		ret = wc_3d_render_finish_locked(wc);
		if (ret)
			goto out;
	}
	t2 = ktime_get();

	/*
	 * Land the display-select FILL inside vertical blanking.
	 *
	 * Selection is a control-plane FILL over the screen rectangle, not a
	 * register write, so it is NOT atomic with respect to scanout: issued
	 * mid-frame it switches part way down, leaving the top sourcing the old
	 * plane -- which is now the draw target and about to be overwritten.
	 * Measured with wcswapmisr (two solid colours, 100ms/swap, so most frames
	 * contain no switch at all): ~10% of scanned-out frames were a MIXTURE of
	 * both planes, against exactly two signatures for an atomic switch. In
	 * ioquake3 that split region shows the frame without whatever is drawn
	 * last -- the menu text -- which is the reported flicker.
	 *
	 * The window is ~650us at 1280x1024 and this FILL is tens of us, so it
	 * fits with room to spare.
	 *
	 * ASYNCHRONOUSLY (param_swap_async, the default): build the FILL into a
	 * ring slot, link it, and leave the chain HELD for the VRT interrupt to
	 * start.  The interval is then spent by the CLIENT building its next
	 * frame instead of by this thread inside the ioctl -- 5.9 ms of every
	 * Quake III frame, measured -- and anything the client submits meanwhile
	 * links behind the FILL, so the ordering that used to come from the
	 * client blocking now comes from the engine's own chain.
	 *
	 * SYNCHRONOUSLY (param_swap_async=0): the original precise poll, kept as
	 * the A/B arm and the fallback for anything the interrupt cannot serve.
	 */
	/*
	 * Hold only when a late edge would be RECOGNISABLE: VRT armed since the
	 * modeset, its period known from that mode, and at least one edge already
	 * serviced to measure the next interval against.  Anything else takes the
	 * synchronous poll, which is proved atomic and costs only the first swap
	 * after a mode change.
	 */
	if (param_swap_vblank && param_swap_async && wc->ring_ok &&
	    READ_ONCE(wc->irq_requested) && wc->swap_vrt_armed &&
	    wc->vrt_period_ns && wc->vrt_last) {
		unsigned int slot;

		ret = wc_ring_reserve_locked(wc, &slot);
		if (ret)
			goto out;
		ret = wc_3d_build_swap((__le32 *)wc->slot_buf[slot],
				       WC_RING_SLOT_BYTES / sizeof(__le32),
				       completed_image, wc->width, wc->height,
				       &swap_words);
		if (ret)
			goto out;

		spin_lock_irqsave(&wc->irq_lock, flags);
		/*
		 * Hold the chain and queue the FILL into it.  Setting ring_held
		 * BEFORE the append is what makes wc_ring_append_locked link the
		 * control block without starting the engine, and what makes
		 * every later append link behind it.  wc_ring_release_held() --
		 * from the interrupt, or forced by a producer that cannot wait
		 * -- is the only thing that starts it.  VRT is armed already;
		 * it has been since the modeset.
		 */
		wc->ring_held = true;
		wc->ring_held_cb = 0;
		wc->ring_held_at = ktime_get();
		wc_ring_append_locked(wc, swap_words * sizeof(__le32),
				      WC_TBUS_FIFO, WC_JOB_SCANOUT, 0);
		spin_unlock_irqrestore(&wc->irq_lock, flags);
		wc->swap_vblank_hits++;
	} else {
		ret = wc_3d_build_swap(wc->dmabuf,
				       WC_DMABUF_SIZE / sizeof(__le32),
				       completed_image, wc->width, wc->height,
				       &swap_words);
		if (ret)
			goto out;
		if (param_swap_vblank) {
			ktime_t tvb = ktime_get();

			if (wc_vblank_window_open(wc, true))
				wc->swap_vblank_hits++;
			else
				wc->swap_vblank_misses++;
			wc->swap_vblank_wait_ns +=
				ktime_to_ns(ktime_sub(ktime_get(), tvb));
		}
		ret = __wc_dma_run_locked(wc, wc->dmabuf_bus,
					  swap_words * sizeof(__le32),
					  WC_TBUS_FIFO, 0);
		if (param_swap_vblank)
			wc_vblank_window_close(wc);
		if (ret)
			goto out;
	}
	wc->swap_count++;
	wc->swap_drain_ns += ktime_to_ns(ktime_sub(t1, t0));
	wc->swap_finish_ns += ktime_to_ns(ktime_sub(t2, t1));
	wc->swap_packet_ns += ktime_to_ns(ktime_sub(ktime_get(), t2));
	wc->swap_lock_ns += ktime_to_ns(ktime_sub(tlock, tenter));
	wc->swap_ioctl_ns += ktime_to_ns(ktime_sub(ktime_get(), tenter));

	wc->context3d.display_image = completed_image;
	wc->context3d.draw_image = next_image;
	wc->context3d.target.color_mode &= ~WC3D_COLOR_MODE_IMAGE1;
	wc->context3d.target.clear_mode &= ~WC3D_COLOR_MODE_IMAGE1;
	if (next_image) {
		wc->context3d.target.color_mode |= WC3D_COLOR_MODE_IMAGE1;
		wc->context3d.target.clear_mode |= WC3D_COLOR_MODE_IMAGE1;
	}

	wc->context3d.drawn_since_swap = false;

publish:
	/* Reached both by a real swap and by the undrawn short-circuit above; the
	 * client is waiting on this sequence either way, so it must always be
	 * published or a swap that presented nothing would hang the waiter. */
	if (!seq)
		seq = wc->submit_seq_next;
	spin_lock_irqsave(&wc->irq_lock, flags);
	if (seq > READ_ONCE(wc->submit_seq_render_done))
		WRITE_ONCE(wc->submit_seq_render_done, seq);
	if (seq > READ_ONCE(wc->submit_seq_dma_done))
		WRITE_ONCE(wc->submit_seq_dma_done, seq);
	spin_unlock_irqrestore(&wc->irq_lock, flags);
	*out_seq = seq;
	wake_up_all(&wc->submit_wq);
	/*
	 * drm_dbg, NOT drm_info.  This was the whole of the "29% of frame time in
	 * SWAP, 122 ms per swap" figure, and it was not the hardware draining
	 * fragments: the work inside this function times at 42 us, while the
	 * SUBMIT_SWAP handler around it timed at 119 ms.  The difference was this
	 * one printk, because the board's console is `console=ttyS0,9600` with
	 * `ignore_loglevel`, so ~140 characters is ~146 ms of synchronous serial
	 * output -- emitted while holding dma_mutex.
	 *
	 * The lesson generalises: at 9600 baud, ANY per-frame printk costs more
	 * than the frame.  Per-operation logging in this driver must be drm_dbg
	 * (gated on drm.debug, so free unless asked for), never drm_info.
	 */
	drm_dbg(&wc->drm,
		"SWAP seq %llu: display IMAGE%u, next DRAW IMAGE%u (%08x)\n",
		(unsigned long long)seq, completed_image, next_image,
		wc->context3d.target.color_mode);
	ret = 0;
out:
	mutex_unlock(&wc->dma_mutex);
	return ret;
}

/*
 * Switch the display target between single and double buffering at runtime.
 *
 * Same ordering discipline as wc_3d_swap(): drain the asynchronous geometry
 * ring, establish the render-finished boundary, and only then queue the
 * control-plane packet.  The colour-mode bits are re-emitted with every DRAW,
 * so no bootstrap invalidation is needed -- swap does not do one either.
 *
 * Turning it OFF has one extra obligation: if IMAGE1 is the buffer currently
 * being displayed, we would otherwise start drawing into IMAGE0 while the
 * screen still shows the other one.  So select IMAGE0 for display first, with
 * the same packet swap uses.
 */
int wc_3d_set_double_buffer(struct wildcat_device *wc, bool enable)
{
	u32 swap_words;
	u64 seq;
	int ret;

	if (!wc->dma_ok || READ_ONCE(wc->dma_stopping))
		return -ENODEV;
	if (wc_engine_is_wedged(wc))
		return -EIO;
	if (wc->raw_dma_blocked ||
	    wc->ucode_mode != DRM_WILDCAT_UCODE_GEOMETRY)
		return -EOPNOTSUPP;

	mutex_lock(&wc->dma_mutex);
	if (READ_ONCE(wc->dma_stopping)) {
		ret = -ENODEV;
		goto out;
	}
	if (wc_engine_is_wedged(wc)) {
		ret = -EIO;
		goto out;
	}
	/* A private pbuffer has no second physical image to alternate with. */
	if (wc->context3d.target.explicit_base || !wc->context3d.target.valid) {
		ret = -EOPNOTSUPP;
		goto out;
	}
	if (wc->context3d.double_buffered == enable) {
		ret = 0;			/* idempotent */
		goto out;
	}

	wc_ring_drain(wc);
	if (wc_engine_is_wedged(wc)) {
		ret = -EIO;
		goto out;
	}
	wc_write_gsr(wc, wc->gsr_main);

	if (!enable && wc->context3d.display_image != 0) {
		seq = wc->submit_seq_next;
		if (seq) {
			ret = wc_3d_render_finish_locked(wc);
			if (ret)
				goto out;
		}
		ret = wc_3d_build_swap(wc->dmabuf,
				       WC_DMABUF_SIZE / sizeof(__le32),
				       0, wc->width, wc->height, &swap_words);
		if (ret)
			goto out;
		ret = __wc_dma_run_locked(wc, wc->dmabuf_bus,
					  swap_words * sizeof(__le32),
					  WC_TBUS_FIFO, 0);
		if (ret)
			goto out;
	}

	wc->context3d.double_buffered = enable;
	wc->context3d.display_image = 0;
	wc->context3d.draw_image = enable ? 1 : 0;
	wc->context3d.target.color_mode &= ~WC3D_COLOR_MODE_IMAGE1;
	wc->context3d.target.clear_mode &= ~WC3D_COLOR_MODE_IMAGE1;
	if (enable) {
		wc->context3d.target.color_mode |= WC3D_COLOR_MODE_IMAGE1;
		wc->context3d.target.clear_mode |= WC3D_COLOR_MODE_IMAGE1;
	}
	drm_info(&wc->drm,
		 "3D buffering: %s (display IMAGE%u, draw IMAGE%u, colour mode %08x)\n",
		 enable ? "double" : "single", wc->context3d.display_image,
		 wc->context3d.draw_image, wc->context3d.target.color_mode);
	ret = 0;
out:
	mutex_unlock(&wc->dma_mutex);
	return ret;
}

/*
 * ABI 1.36 target selection.  The client chooses dimensions, never an address:
 * every explicit target is a layout-compatible view rebased onto the one
 * kernel reservation made at modeset.  Switching drains the old target before
 * publishing the new one, and file ownership prevents two clients from
 * changing the device-global target underneath each other.
 */
int wc_3d_set_target(struct wildcat_device *wc, struct drm_file *file,
		     bool offscreen, u32 width, u32 height)
{
	struct pci_dev *pdev = to_pci_dev(wc->drm.dev);
	struct wc3d_target target;
	unsigned long irq_flags;
	u64 generation, seq;
	int ret;

	if (!wc->dma_ok || READ_ONCE(wc->dma_stopping))
		return -ENODEV;
	if (wc_engine_is_wedged(wc))
		return -EIO;
	if (wc->raw_dma_blocked ||
	    wc->ucode_mode != DRM_WILDCAT_UCODE_GEOMETRY)
		return -EOPNOTSUPP;

	mutex_lock(&wc->dma_mutex);
	if (READ_ONCE(wc->dma_stopping)) {
		ret = -ENODEV;
		goto out;
	}
	if (wc_engine_is_wedged(wc)) {
		ret = -EIO;
		goto out;
	}
	if (wc->context3d.target_owner &&
	    wc->context3d.target_owner != file) {
		ret = -EBUSY;
		goto out;
	}
	if (!wc->context3d.display_target.valid ||
	    !wc->context3d.private_target.valid) {
		ret = -EOPNOTSUPP;
		goto out;
	}
	if (offscreen) {
		u64 reservation_end;

		if (wc->context3d.double_buffered) {
			ret = -EBUSY;
			goto out;
		}
		if (!width || !height ||
		    width > wc->context3d.display_target.width ||
		    height > wc->context3d.display_target.height) {
			ret = -EINVAL;
			goto out;
		}
		ret = wc3d_plan_target(&target, width, height, width,
					 wc->num_cougars,
					 pci_resource_len(pdev, 0), 0);
		if (ret) {
			ret = -EINVAL;
			goto out;
		}
		reservation_end =
			(u64)wc->context3d.private_target.global_byte_offset +
			wc->context3d.private_target.total_bytes;
		ret = wc3d_rebase_target(
			&target,
			wc->context3d.private_target.global_byte_offset,
			reservation_end);
		if (ret) {
			ret = -ENOSPC;
			goto out;
		}
		target.alpha_buffer = READ_ONCE(param_alpha_buffer) ? 1 : 0;
	} else {
		if (width || height) {
			ret = -EINVAL;
			goto out;
		}
		target = wc->context3d.display_target;
	}

	wc_ring_drain(wc);
	if (wc_engine_is_wedged(wc)) {
		ret = -EIO;
		goto out;
	}
	seq = wc->submit_seq_next;
	if (seq && wc->context3d.machine_3d) {
		wc_write_gsr(wc, wc->gsr_main);
		ret = wc_3d_render_finish_locked(wc);
		if (ret)
			goto out;
		spin_lock_irqsave(&wc->irq_lock, irq_flags);
		if (seq > wc->submit_seq_render_done)
			WRITE_ONCE(wc->submit_seq_render_done, seq);
		spin_unlock_irqrestore(&wc->irq_lock, irq_flags);
		wake_up_all(&wc->submit_wq);
	}

	wc->context3d.target = target;
	wc->context3d.target_owner = offscreen ? file : NULL;
	wc->context3d.double_buffered = false;
	wc->context3d.display_image = 0;
	wc->context3d.draw_image = 0;
	wc->context3d.drawn_since_swap = false;
	generation = ++wc->context3d.target_generation;
	drm_dbg(&wc->drm,
		 "3D target gen %llu: bound %s %ux%u, BAR0 +%08x, per-Cougar +%08x, PB %08x\n",
		 (unsigned long long)generation,
		 offscreen ? "offscreen" : "display", target.width,
		 target.height, target.global_byte_offset,
		 target.per_cougar_byte_offset, target.pixel_pitch_base);
	ret = 0;
out:
	mutex_unlock(&wc->dma_mutex);
	return ret;
}

/*
 * Return the live display target's depth words in top-first row order.
 *
 * The hardware packet addresses a GL lower-left rectangle and returns its
 * rows bottom-first.  The ioctl uses the existing display/readback convention
 * instead, so each bounded DMA chunk is addressed from its lower edge and
 * reversed while being copied into the caller's native-u32 buffer.
 *
 * Caller holds dma_mutex and has drained the asynchronous ring.
 */
static int wc_zs_readback_locked(struct wildcat_device *wc, u32 x, u32 y,
				 u32 width, u32 height, u32 render_command,
				 u32 *out)
{
	enum {
		WC_DEPTH_READBACK_SETUP_OFFSET = 0,
		WC_DEPTH_READBACK_PIXEL_OFFSET = 0x100,
	};
	__le32 *setup = (__le32 *)((u8 *)wc->dmabuf +
				  WC_DEPTH_READBACK_SETUP_OFFSET);
	__le32 *pixel = (__le32 *)((u8 *)wc->dmabuf +
				  WC_DEPTH_READBACK_PIXEL_OFFSET);
	__le32 *cb0 = wc->cb;
	__le32 *cb1 = cb0 + WC_CB_WORDS;
	__le32 *cb2 = cb1 + WC_CB_WORDS;
	dma_addr_t cb1_bus = wc->cb_bus + WC_CB_BYTES;
	dma_addr_t cb2_bus = cb1_bus + WC_CB_BYTES;
	u32 done = 0;

	if (!out || !wc->dma_ok || READ_ONCE(wc->dma_stopping))
		return -ENODEV;
	if (wc_engine_is_wedged(wc))
		return -EIO;
	if (!wc->context3d.target.valid ||
	    wc->context3d.target.explicit_base ||
	    !width || !height || width > WC_READBACK_MAX_WIDTH ||
	    x >= wc->context3d.target.width ||
	    y >= wc->context3d.target.height ||
	    width > wc->context3d.target.width - x ||
	    height > wc->context3d.target.height - y)
		return -EINVAL;

	BUILD_BUG_ON(WC3D_READBACK_SETUP_WORDS * sizeof(__le32) >
		     WC_DEPTH_READBACK_PIXEL_OFFSET);
	BUILD_BUG_ON(ALIGN(WC_DEPTH_READBACK_PIXEL_OFFSET +
			   WC_READBACK_MAX_WIDTH *
			   WC_READBACK_MAX_HEIGHT * sizeof(__le32),
			   0x100) +
		     WC3D_READBACK_CLOSE_WORDS * sizeof(__le32) >
		     WC_DMABUF_SIZE);
	BUILD_BUG_ON(3 * WC_CB_BYTES > PAGE_SIZE);

	while (done < height) {
		u32 rows = min(height - done, WC_READBACK_MAX_HEIGHT);
		u32 pixel_words = width * rows;
		u32 pixel_bytes = pixel_words * sizeof(__le32);
		u32 close_offset = ALIGN(WC_DEPTH_READBACK_PIXEL_OFFSET +
					 pixel_bytes, 0x100);
		__le32 *close = (__le32 *)((u8 *)wc->dmabuf + close_offset);
		u32 gl_y, setup_words, close_words, row, column;
		int ret;

		/* y is top-origin; the builder consumes the lower GL edge. */
		gl_y = wc->context3d.target.height - (y + done + rows);
		ret = wc_3d_build_readback_locked(
			wc, setup, WC3D_READBACK_SETUP_WORDS,
			close, WC3D_READBACK_CLOSE_WORDS,
			x, gl_y, width, rows, render_command,
			&setup_words, &close_words);
		if (ret)
			return ret;

		memset(pixel, 0xa5, pixel_bytes);
		wc_dma_build_cb(cb0,
				wc->dmabuf_bus + WC_DEPTH_READBACK_SETUP_OFFSET,
				setup_words * sizeof(__le32), WC_TBUS_FIFO, 0,
				cb1_bus);
		wc_dma_build_cb(cb1,
				wc->dmabuf_bus + WC_DEPTH_READBACK_PIXEL_OFFSET,
				pixel_bytes, WC_TBUS_DB_READ, WC_CB_READ,
				cb2_bus);
		wc_dma_build_cb(cb2, wc->dmabuf_bus + close_offset,
				close_words * sizeof(__le32), WC_TBUS_FIFO,
				WC_CB_INT_EN, 0);

		ret = __wc_dma_kick_wait_locked(wc, wc->cb_bus,
						 "depth/stencil readback timeout");
		if (ret)
			return ret;
		dma_rmb();

		for (row = 0; row < rows; row++) {
			const __le32 *src = pixel + (rows - 1 - row) * width;
			u32 *dst = out + (done + row) * width;

			for (column = 0; column < width; column++)
				dst[column] = le32_to_cpu(src[column]);
		}
		done += rows;
	}

	return 0;
}

int wc_depth_readback_locked(struct wildcat_device *wc, u32 x, u32 y,
			     u32 width, u32 height, u32 *out)
{
	return wc_zs_readback_locked(wc, x, y, width, height,
				     WC3D_READBACK_RENDER_DEPTH, out);
}

/*
 * The stencil planes, ABI 1.34.  Byte for byte the depth read with one word
 * changed: __TCReadPixels@0013cf4c composes the read render command as
 * 0x4B......02 with B selecting the buffer, and its four-byte-per-pixel forms
 * are 0x43001002 for depth and 0x44001002 for stencil.  Everything else about
 * the operation -- the setup frame, the device-to-host DB descriptor, the close
 * frame, the bottom-up row flip -- is identical, which is why this is a
 * one-line wrapper and not a second implementation.
 *
 * Returns one native-endian u32 per sample holding the 8-bit stencil value.
 *
 * WHY IT MATTERS: without it, a software draw that consumes stencil after
 * native stencil writes reads a stale shadow with no way to refresh it, and
 * hardware stencil could only ever be half-correct.  This is the sync point
 * Mesa's zs ownership tracking needs.
 */
int wc_stencil_readback_locked(struct wildcat_device *wc, u32 x, u32 y,
			       u32 width, u32 height, u32 *out)
{
	return wc_zs_readback_locked(wc, x, y, width, height,
				     WC3D_READBACK_RENDER_STENCIL, out);
}

/*
 * Return the selected target's colour pixels in top-first row order,
 * using the vendor's ordered engine readback rather than a CPU aperture read.
 *
 * WHY THIS EXISTS.  The aperture read in wildcat_readback_ioctl() is a CPU
 * load from BAR0 after wc_ring_drain().  A drained ring means the command was
 * consumed, not that the rasterizer's pixel writes are visible to a PCI read,
 * and four conformance tests behave exactly as if they were not
 * (gl-1.0-read-cache-stress-test returns the PREVIOUS quad's colour for the
 * fourth quad).  RHEL3 never reads colour pixels with the CPU: ICDReadPixels
 * (kernel 0001e6e5) processes the client's queued command buffer and then
 * issues a three-phase ordered DMA -- PassThrough open, a DB-read descriptor
 * carrying the 17-word read frame, close -- so the ENGINE performs the read,
 * in the same FIFO and therefore behind the draws.
 *
 * The command frame is the one already in this tree and already
 * hardware-proven by readback_probe: wc3d_build_readback_rect_setup() with
 * WC3D_READBACK_RENDER_COLOR.  That word is derived, not guessed --
 * __CGSetupICDPixels (DRI 000f7cf6) maps GL_RGBA to bFormatIndex 8,
 * __CGColorFormatUB[8] = 0x00f08000 (DRI 0022d560+0x20), and __TCReadPixels
 * ORs in 0x41000002: 0x41f08002 exactly.
 *
 * BYTE ORDER.  The DMA delivers [R,G,B,A] ascending -- proved twice over: the
 * DRI's post-read conversion table is deliberately NOT consulted for
 * bTypeIndex 1 (GL_UNSIGNED_BYTE) in __TCReadPixelsRGBtoRGB, and
 * wc_present_readback_locked() below already reassembles these bytes that way.
 * le32_to_cpu() of [R,G,B,A] is the red-low permutation, so the same
 * wc_xrgb_to_rlow() the aperture path uses produces canonical ARGB8888.
 *
 * ROW ORDER.  The packet addresses a GL lower-left rectangle and returns its
 * rows bottom-first; the ioctl speaks top-first, so each bounded chunk is
 * addressed from its lower edge and reversed on the way out -- identical to
 * wc_depth_readback_locked() above.
 *
 * Caller holds dma_mutex and has drained the asynchronous ring.
 */
int wc_color_readback_locked(struct wildcat_device *wc, u32 x, u32 y,
			     u32 width, u32 height, u32 *out)
{
	enum {
		WC_COLOR_READBACK_SETUP_OFFSET = 0,
		WC_COLOR_READBACK_PIXEL_OFFSET = 0x100,
	};
	__le32 *setup = (__le32 *)((u8 *)wc->dmabuf +
				   WC_COLOR_READBACK_SETUP_OFFSET);
	__le32 *pixel = (__le32 *)((u8 *)wc->dmabuf +
				   WC_COLOR_READBACK_PIXEL_OFFSET);
	__le32 *cb0 = wc->cb;
	__le32 *cb1 = cb0 + WC_CB_WORDS;
	__le32 *cb2 = cb1 + WC_CB_WORDS;
	dma_addr_t cb1_bus = wc->cb_bus + WC_CB_BYTES;
	dma_addr_t cb2_bus = cb1_bus + WC_CB_BYTES;
	u32 done = 0;

	if (!out || !wc->dma_ok || READ_ONCE(wc->dma_stopping))
		return -ENODEV;
	if (wc_engine_is_wedged(wc))
		return -EIO;
	if (!wc->context3d.target.valid ||
	    !width || !height || width > WC_READBACK_MAX_WIDTH ||
	    x >= wc->context3d.target.width ||
	    y >= wc->context3d.target.height ||
	    width > wc->context3d.target.width - x ||
	    height > wc->context3d.target.height - y)
		return -EINVAL;

	BUILD_BUG_ON(WC3D_READBACK_SETUP_WORDS * sizeof(__le32) >
		     WC_COLOR_READBACK_PIXEL_OFFSET);
	BUILD_BUG_ON(ALIGN(WC_COLOR_READBACK_PIXEL_OFFSET +
			   WC_READBACK_MAX_WIDTH *
			   WC_READBACK_MAX_HEIGHT * sizeof(__le32),
			   0x100) +
		     WC3D_READBACK_CLOSE_WORDS * sizeof(__le32) >
		     WC_DMABUF_SIZE);
	BUILD_BUG_ON(3 * WC_CB_BYTES > PAGE_SIZE);

	while (done < height) {
		u32 rows = min(height - done, WC_READBACK_MAX_HEIGHT);
		u32 pixel_words = width * rows;
		u32 pixel_bytes = pixel_words * sizeof(__le32);
		u32 close_offset = ALIGN(WC_COLOR_READBACK_PIXEL_OFFSET +
					 pixel_bytes, 0x100);
		__le32 *close = (__le32 *)((u8 *)wc->dmabuf + close_offset);
		u32 gl_y, setup_words, close_words, row, column;
		int ret;

		/* y is top-origin; the builder consumes the lower GL edge. */
		gl_y = wc->context3d.target.height - (y + done + rows);
		ret = wc_3d_build_readback_locked(
			wc, setup, WC3D_READBACK_SETUP_WORDS,
			close, WC3D_READBACK_CLOSE_WORDS,
			x, gl_y, width, rows, WC3D_READBACK_RENDER_COLOR,
			&setup_words, &close_words);
		if (ret)
			return ret;

		memset(pixel, 0xa5, pixel_bytes);
		wc_dma_build_cb(cb0,
				wc->dmabuf_bus + WC_COLOR_READBACK_SETUP_OFFSET,
				setup_words * sizeof(__le32), WC_TBUS_FIFO, 0,
				cb1_bus);
		wc_dma_build_cb(cb1,
				wc->dmabuf_bus + WC_COLOR_READBACK_PIXEL_OFFSET,
				pixel_bytes, WC_TBUS_DB_READ, WC_CB_READ,
				cb2_bus);
		wc_dma_build_cb(cb2, wc->dmabuf_bus + close_offset,
				close_words * sizeof(__le32), WC_TBUS_FIFO,
				WC_CB_INT_EN, 0);

		ret = __wc_dma_kick_wait_locked(wc, wc->cb_bus,
						"colour readback timeout");
		if (ret)
			return ret;
		dma_rmb();

		for (row = 0; row < rows; row++) {
			const __le32 *src = pixel + (rows - 1 - row) * width;
			u32 *dst = out + (done + row) * width;

			for (column = 0; column < width; column++)
				dst[column] =
					wc_xrgb_to_rlow(le32_to_cpu(src[column]));
		}
		done += rows;
	}

	return 0;
}

/*
 * Copy only the returned diagnostic rectangle into the matching centre of
 * linear IMAGE0.  ReadPixels rows arrive in GL bottom-up order, while scanout
 * rows are top-down.  IMAGE0's proved byte order is [R,G,B,X], staged through
 * the same LE line buffer as the normal CPU flush.
 */
static int wc_present_readback_locked(struct wildcat_device *wc,
				      const u8 *pixel,
				      u32 x, u32 y,
				      u32 width, u32 height)
{
	u32 dst_x, dst_y, row, column;
	size_t flush_offset;

	if (!wc->truecolor || !wc->linebuf ||
	    x >= wc->width || y >= wc->height ||
	    width > wc->width - x || height > wc->height - y)
		return -EOPNOTSUPP;
	dst_x = x;
	dst_y = wc->height - y - height;

	for (row = 0; row < height; row++) {
		const u8 *source =
			pixel + (size_t)(height - 1 - row) * width * 4;
		size_t offset = wc->img0 +
			((size_t)(dst_y + row) * wc->stride_px + dst_x) * 4;

		for (column = 0; column < width; column++) {
			const u8 *rgba = source + column * 4;
			u32 red_low = (u32)rgba[2] << 16 |
				      (u32)rgba[1] << 8 | rgba[0];

			wc->linebuf[column] = cpu_to_le32(red_low);
		}
		memcpy_toio(wc->fb + offset, wc->linebuf,
			    (size_t)width * 4);
	}

	/* Flush the final posted PCI write before reporting presentation. */
	flush_offset = wc->img0 +
		((size_t)(dst_y + height - 1) * wc->stride_px +
		 dst_x + width - 1) * 4;
	readl(wc->fb + flush_offset);
	drm_info(&wc->drm,
		 "present_probe: copied pbuffer %ux%u to IMAGE0 at %u,%u\n",
		 width, height, dst_x, dst_y);
	return 0;
}

/*
 * DEBUG (readback_probe=N): mirror RHEL3's ordered ICDReadPixels operation
 * for a bounded rectangle using three control blocks in the synchronous
 * coherent page:
 *
 *   setup commands -> contiguous device-to-host DB read -> close commands
 *
 * Only the close CB interrupts, so dma_done cannot report the setup or pixel
 * descriptor as terminal.  For default-packed RGBA/ubyte, RHEL3's
 * __CGSetupICDPixels makes runPitch == runBytes == width*4, so WCDmaTransfer
 * selects this same contiguous descriptor for any height.  Caller holds
 * dma_mutex after wc_ring_drain().
 */
static int wc_readback_probe_locked(struct wildcat_device *wc, u32 x, u32 y,
				    u32 width, u32 height, u64 seq,
				    bool present)
{
	enum {
		WC_READBACK_SETUP_OFFSET = 0,
		WC_READBACK_PIXEL_OFFSET = 0x100,
	};
	__le32 *setup = (__le32 *)((u8 *)wc->dmabuf +
				  WC_READBACK_SETUP_OFFSET);
	u8 *pixel = (u8 *)wc->dmabuf + WC_READBACK_PIXEL_OFFSET;
	__le32 *close;
	__le32 *cb0 = wc->cb;
	__le32 *cb1 = cb0 + WC_CB_WORDS;
	__le32 *cb2 = cb1 + WC_CB_WORDS;
	dma_addr_t cb1_bus = wc->cb_bus + WC_CB_BYTES;
	dma_addr_t cb2_bus = cb1_bus + WC_CB_BYTES;
	const u8 *middle, *last;
	u8 minimum[4] = { 0xff, 0xff, 0xff, 0xff };
	u8 maximum[4] = { 0, 0, 0, 0 };
	u32 setup_words, close_words, pixel_count, pixel_bytes, close_offset;
	u32 hash = 2166136261u;
	u32 untouched = 0;
	unsigned int i, component;
	int ret;

	if (!width || !height ||
	    width > WC_READBACK_MAX_WIDTH ||
	    height > WC_READBACK_MAX_HEIGHT)
		return -EINVAL;
	pixel_count = width * height;
	pixel_bytes = pixel_count * 4;
	close_offset = ALIGN(WC_READBACK_PIXEL_OFFSET + pixel_bytes, 0x100);
	close = (__le32 *)((u8 *)wc->dmabuf + close_offset);

	BUILD_BUG_ON(WC3D_READBACK_SETUP_WORDS * sizeof(__le32) >
		     WC_READBACK_PIXEL_OFFSET);
	BUILD_BUG_ON(ALIGN(WC_READBACK_PIXEL_OFFSET +
			   WC_READBACK_MAX_WIDTH *
			   WC_READBACK_MAX_HEIGHT * 4,
			   0x100) +
		     WC3D_READBACK_CLOSE_WORDS * sizeof(__le32) >
		     WC_DMABUF_SIZE);
	BUILD_BUG_ON(3 * WC_CB_BYTES > PAGE_SIZE);

	ret = wc_3d_build_readback_locked(
		wc, setup, WC3D_READBACK_SETUP_WORDS,
		close, WC3D_READBACK_CLOSE_WORDS,
		x, y, width, height, WC3D_READBACK_RENDER_COLOR,
		&setup_words, &close_words);
	if (ret) {
		drm_err(&wc->drm,
			"readback_probe: %ux%u command build failed at %u,%u (%d)\n",
			width, height, x, y, ret);
		return ret;
	}

	memset(pixel, 0xa5, pixel_bytes);
	wc_dma_build_cb(cb0,
			wc->dmabuf_bus + WC_READBACK_SETUP_OFFSET,
			setup_words * sizeof(__le32), WC_TBUS_FIFO, 0,
			cb1_bus);
	wc_dma_build_cb(cb1,
			wc->dmabuf_bus + WC_READBACK_PIXEL_OFFSET, pixel_bytes,
			WC_TBUS_DB_READ, WC_CB_READ, cb2_bus);
	wc_dma_build_cb(cb2,
			wc->dmabuf_bus + close_offset,
			close_words * sizeof(__le32), WC_TBUS_FIFO,
			WC_CB_INT_EN, 0);

	ret = __wc_dma_kick_wait_locked(wc, wc->cb_bus,
					 "RGBA rectangle readback timeout");
	if (ret) {
		drm_err(&wc->drm,
			"readback_probe: ordered DMA chain failed (%d)\n", ret);
		return ret;
	}
	dma_rmb();
	for (i = 0; i < pixel_bytes; i++) {
		hash ^= pixel[i];
		hash *= 16777619u;
	}
	for (i = 0; i < pixel_count; i++) {
		const u8 *sample = pixel + i * 4;

		if (sample[0] == 0xa5 && sample[1] == 0xa5 &&
		    sample[2] == 0xa5 && sample[3] == 0xa5)
			untouched++;
		for (component = 0; component < 4; component++) {
			minimum[component] =
				min(minimum[component], sample[component]);
			maximum[component] =
				max(maximum[component], sample[component]);
		}
	}
	middle = pixel + ((height / 2) * width + width / 2) * 4;
	last = pixel + (pixel_count - 1) * 4;
	drm_info(&wc->drm,
		 "readback_probe: DRAW seq %llu DMA-consumed; pbuffer GL(%u,%u) %ux%u fnv1a %08x untouched %u/%u\n",
		 (unsigned long long)seq, x, y, width, height, hash,
		 untouched, pixel_count);
	drm_info(&wc->drm,
		 "readback_probe: RGBA range %02x%02x%02x%02x..%02x%02x%02x%02x samples %02x%02x%02x%02x/%02x%02x%02x%02x/%02x%02x%02x%02x\n",
		 minimum[0], minimum[1], minimum[2], minimum[3],
		 maximum[0], maximum[1], maximum[2], maximum[3],
		 pixel[0], pixel[1], pixel[2], pixel[3],
		 middle[0], middle[1], middle[2], middle[3],
		 last[0], last[1], last[2], last[3]);
	if (present) {
		ret = wc_present_readback_locked(wc, pixel, x, y,
						 width, height);
		if (ret) {
			drm_err(&wc->drm,
				"present_probe: IMAGE0 copy failed (%d)\n", ret);
			return ret;
		}
	}
	return 0;
}

/*
 * Native 3D command-stream submit (DRM_IOCTL_WILDCAT_SUBMIT / DRAW).
 * `cmd_le` is an already-validated little-endian Tomcat stream.  The kernel
 * copies it into one coherent ring slot, stamps a slot-bound geometry job and
 * returns after linking the CB.  The IRQ-first reaper publishes out_sequence
 * only when hardware has consumed that terminal CB and the source slot is safe
 * to reuse.
 *
 * This intentionally does NOT call wc_rop_wait or call that DMA event a render
 * finish: Solaris ifb_dma_intr and RHEL WCProcessDPCChain prove host-buffer
 * retirement, while ordinary Solaris glFinish separately emits the shared
 * 0x63800000 flush trailer.  A resolver-finished sequence remains future work.
 *
 * dma_mutex is the single producer lock across geometry, scanout, 2D and the
 * legacy synchronous path.  GSR is reasserted before the slot is linked; a
 * misrouted FIFO write is fatal.  Requires the resident geometry dispatcher.
 */
int wc_3d_submit(struct wildcat_device *wc, const u32 *cmd_le, u32 n_words,
		 u64 *out_seq)
{
	unsigned long flags;
	unsigned int slot;
	u32 len, stream_words;
	u64 seq;
	bool execute_table, first_use, reset_depthvis;
	int clear_probe, present_mode, readback_dim, ret;

	*out_seq = 0;
	if (!wc->dma_ok || !wc->ring_ok || READ_ONCE(wc->dma_stopping))
		return -ENODEV;
	if (wc_engine_is_wedged(wc))
		return -EIO;
	if (wc->raw_dma_blocked || wc->ucode_mode != DRM_WILDCAT_UCODE_GEOMETRY)
		return -EOPNOTSUPP;
	if (!n_words ||
	    n_words > WC_RING_SLOT_BYTES / sizeof(u32) -
		      WC3D_MAX_DRAW_PREFIX_WORDS)
		return -EINVAL;
	ret = wc_thermal_guard(wc);
	if (ret)
		return ret;

	mutex_lock(&wc->dma_mutex);
	if (READ_ONCE(wc->dma_stopping)) {
		ret = -ENODEV;
		goto out;
	}
	if (wc_engine_is_wedged(wc)) {
		ret = -EIO;
		goto out;
	}
	ret = wc_ring_reserve_locked(wc, &slot);
	if (ret)
		goto out;
	wc->draw_img[wc->context3d.draw_image & 1]++;
	wc->context3d.drawn_since_swap = true;

	clear_probe = READ_ONCE(param_pbuffer_clear);
	if (clear_probe < 0 || clear_probe > 2) {
		ret = -EINVAL;
		goto out;
	}
	reset_depthvis = READ_ONCE(param_occlusion_probe) != 0;
	wc_write_gsr(wc, wc->gsr_main);		/* known-good per-head route */
	ret = wc_3d_build_stream_locked(wc, wc->slot_buf[slot],
					WC_RING_SLOT_BYTES / sizeof(u32),
					cmd_le, n_words, clear_probe,
					reset_depthvis,
					&stream_words,
					&first_use,
					&execute_table);
	if (ret)
		goto out;
	len = stream_words * sizeof(u32);
	if (READ_ONCE(wc->dma_stopping)) {
		ret = -ENODEV;
		goto out;
	}
	if (wc_engine_is_wedged(wc)) {
		ret = -EIO;
		goto out;
	}
	seq = ++wc->submit_seq_next;

	spin_lock_irqsave(&wc->irq_lock, flags);
	wc_ring_append_locked(wc, len, WC_TBUS_FIFO, WC_JOB_GEOMETRY, seq);
	spin_unlock_irqrestore(&wc->irq_lock, flags);
	wc->context3d.machine_3d = true;
	wc_3d_state_queued_locked(wc, first_use, execute_table);
	*out_seq = seq;
	ret = 0;
	if (clear_probe)
		drm_info(&wc->drm,
			 "pbuffer_clear: DRAW seq %llu includes opaque-black full-target %s clear\n",
			 (unsigned long long)seq,
			 clear_probe == 2 ? "colour+depth" : "colour");
	if (execute_table)
		drm_info(&wc->drm,
			 "Tomcat execute table: DRAW installed five primitive slots from segment-0 function 0x10 (%u words)\n",
			 WC3D_EXEC_ADDRESS_WORDS);

	if (reset_depthvis) {
		/*
		 * Explicit diagnostic exception: the Solaris visibility readback
		 * must follow the DRAW in the same ordered engine timeline.
		 */
		wc_ring_drain(wc);
		if (wc_engine_is_wedged(wc)) {
			ret = -EIO;
			goto out;
		}
		ret = wc_depthvis_probe_locked(wc, seq);
		if (ret)
			goto out;
	}

	readback_dim = READ_ONCE(param_readback_probe);
	if (readback_dim > 0 && !wc->context3d.target.explicit_base) {
		/*
		 * The probes name an explicit READ pixel-buffer base, which a
		 * display target does not have.  Its result is the scanout.
		 */
		drm_info_once(&wc->drm,
			      "readback_probe: skipped for the display target; observe IMAGE0 directly\n");
		readback_dim = 0;
	}
	if (readback_dim > 0) {
		u32 size = readback_dim;
		u32 width = size;
		u32 x, y, height;

		/*
		 * Explicit debug exception: retire the DRAW source DMA before
		 * issuing the ordered vendor pbuffer readback chain.  Its result
		 * is logged only; no render-finished sequence is published.
		 */
		present_mode = READ_ONCE(param_present_probe);
		if (present_mode < 0 || present_mode > 3) {
			drm_err(&wc->drm,
				"present_probe: invalid mode %d (expected 0..3)\n",
				present_mode);
			ret = -EINVAL;
			goto out;
		}
		if (present_mode >= 2)
			width = wc->context3d.target.width;
		if (width > WC_READBACK_MAX_WIDTH ||
		    size > WC_READBACK_MAX_HEIGHT ||
		    width > wc->context3d.target.width ||
		    size > wc->context3d.target.height) {
			drm_err(&wc->drm,
				"readback_probe: invalid rectangle %ux%u (max %ux%u)\n",
				width, size, WC_READBACK_MAX_WIDTH,
				WC_READBACK_MAX_HEIGHT);
			ret = -EINVAL;
			goto out;
		}
		x = wc->context3d.target.width / 2 - width / 2;
		y = present_mode == 3 ? 0 :
		    wc->context3d.target.height / 2 - size / 2;
		wc_ring_drain(wc);
		if (wc_engine_is_wedged(wc)) {
			ret = -EIO;
			goto out;
		}
		do {
			height = present_mode == 3 ?
				 min(size,
				     wc->context3d.target.height - y) :
				 size;
			ret = wc_readback_probe_locked(wc, x, y, width,
						       height, seq,
						       present_mode != 0);
			if (ret)
				goto out;
			y += height;
		} while (present_mode == 3 &&
			 y < wc->context3d.target.height);
	}
out:
	mutex_unlock(&wc->dma_mutex);
	return ret;
}

/* dmabench: one-boot A/B of the two full-frame scanout paths. */
void wc_dma_bench(struct wildcat_device *wc)
{
	unsigned int w = wc->width, h = wc->height, x, y, r, c, ry, i, k;
	u32 dst_pitch = wc->stride_px * 4;
	unsigned int cap_px, rows_per;
	int iter = param_dmabench;
	ktime_t t0, t1;
	s64 cpu_us, dma_us;
	s64 cpu_conv_ns = 0, cpu_io_ns = 0, dma_conv_ns = 0, dma_xfer_ns = 0;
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

	/*
	 * CPU path: R/B swap -> linebuf -> memcpy_toio per row.
	 *
	 * Split the row into its two halves.  The whole point of the A/B is to
	 * know whether the pixel conversion or the transport is the cost, and
	 * on sparc64 memcpy_toio is a byte-at-a-time writeb loop
	 * (asm/io_64.h), so the answer is not obvious from the totals.  One
	 * ktime_get() per half-row is ~100 ns against a row that takes
	 * hundreds of microseconds.
	 */
	t0 = ktime_get();
	for (k = 0; k < iter; k++)
		for (y = 0; y < h; y++) {
			const u32 *s = src + (size_t)y * w;
			size_t off = wc->img0 + (size_t)y * dst_pitch;

			t1 = ktime_get();
			for (x = 0; x < w; x++)
				wc->linebuf[x] = wc_xrgb_to_dma(s[x]);
			cpu_conv_ns += ktime_to_ns(ktime_sub(ktime_get(), t1));

			t1 = ktime_get();
			memcpy_toio(wc->fb + off, wc->linebuf, (size_t)w * 4);
			cpu_io_ns += ktime_to_ns(ktime_sub(ktime_get(), t1));
		}
	cpu_us = ktime_us_delta(ktime_get(), t0) / iter;
	cpu_conv_ns /= iter;
	cpu_io_ns /= iter;

	/* DMA path: R/B swap -> bounce image-write strips -> DMA to FIFO */
	cap_px = (WC_DMABUF_SIZE / 4) - WC_IMGWR_OVERHEAD;
	rows_per = cap_px / w;
	t0 = ktime_get();
	for (k = 0; k < iter; k++)
		for (ry = 0; ry < h; ry += rows_per) {
			unsigned int sr = min(rows_per, h - ry);
			u32 *b = wc->dmabuf;

			t1 = ktime_get();
			i = wc_image_write_hdr(b, 0, ry, w, sr);
			for (r = 0; r < sr; r++) {
				const u32 *s = src + (size_t)(ry + r) * w;

				for (c = 0; c < w; c++)
					b[i++] = wc_xrgb_to_dma(s[c]);
			}
			b[i++] = cpu_to_le32(0x5a000001);
			b[i++] = cpu_to_le32(0x5b000001);
			dma_conv_ns += ktime_to_ns(ktime_sub(ktime_get(), t1));

			t1 = ktime_get();
			wc_dma_submit_sync(wc, wc->dmabuf_bus, i * 4,
					   WC_TBUS_FIFO, 0);
			dma_xfer_ns += ktime_to_ns(ktime_sub(ktime_get(), t1));
		}
	dma_us = ktime_us_delta(ktime_get(), t0) / iter;
	dma_conv_ns /= iter;
	dma_xfer_ns /= iter;

	vfree(src);
	drm_info(&wc->drm,
		 "dmabench full-frame %ux%u (%d iters): CPU %lld us, DMA %lld us -> %s %lld%%\n",
		 w, h, iter, cpu_us, dma_us,
		 dma_us < cpu_us ? "DMA faster by" : "DMA slower by",
		 dma_us < cpu_us ? (cpu_us - dma_us) * 100 / cpu_us
				 : (dma_us - cpu_us) * 100 / max_t(s64, cpu_us, 1));
	drm_info(&wc->drm,
		 "dmabench split: CPU convert %lld us (%lld%%) + memcpy_toio %lld us (%lld%%), %lld ns/px conv; DMA convert %lld us (%lld%%) + transfer %lld us (%lld%%), %lld ns/px conv\n",
		 cpu_conv_ns / 1000, cpu_conv_ns / 10 / max_t(s64, cpu_us, 1),
		 cpu_io_ns / 1000, cpu_io_ns / 10 / max_t(s64, cpu_us, 1),
		 cpu_conv_ns / max_t(s64, (s64)w * h, 1),
		 dma_conv_ns / 1000, dma_conv_ns / 10 / max_t(s64, dma_us, 1),
		 dma_xfer_ns / 1000, dma_xfer_ns / 10 / max_t(s64, dma_us, 1),
		 dma_conv_ns / max_t(s64, (s64)w * h, 1));
}

/* dmatest=1: the vendor's own no-op DMA — 4 bytes from a zeroed host page to
 * the TBus null sink 0x40f0 (WCWaitForAllDMAsToComplete's fence, control word
 * 0x4000004). Proves fetch/execute/complete/interrupt without touching any
 * visible state. */
void wc_dma_fence_test(struct wildcat_device *wc)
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

void wc_dma_fifo_test(struct wildcat_device *wc)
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
void wc_dma_image_test(struct wildcat_device *wc)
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
void wc_dma_wide_test(struct wildcat_device *wc)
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

/* Prime the engine past the post-microcode-load drop window: the first few
 * raw image-writes after a ucode load are swallowed while the geometry stage
 * starts (1 under pass-through, a few under full geometry).  Best-effort only —
 * we prime the synchronous submit path with a handful of throwaway writes to a
 * bottom-corner rect so the console's first small flush isn't half-painted.
 *
 * Deliberately does NOT disable raw DMA: the real scanout path is the DMA RING
 * (wc_flush_rect32_dma), which is hardware-validated byte-exact under both
 * pass-through and full geometry (geomprobe 0/1260) and additionally self-heals
 * via the deferred-io full-frame first flush.  ucode=0 (no forwarder resident)
 * is already covered by the raw_dma_blocked gate set in wc_ucode_load. */
void wc_dma_warmup(struct wildcat_device *wc)
{
	u32 len;
	int y, i;

	if (!wc->truecolor || !wc->stride_px || wc->height < 64)
		return;
	y = wc->height - 40;
	for (i = 0; i < 6; i++) {
		if (!wc_rop_wait(wc->regs))
			return;
		len = wc_build_image_write(wc->dmabuf, 0, y, 32, 32, NULL, 0);
		wc_dma_submit_sync(wc, wc->dmabuf_bus, len, WC_TBUS_FIFO, 0);
		wc_rop_wait(wc->regs);
	}
}


void wc_dma_init(struct wildcat_device *wc, struct pci_dev *pdev)
{
	unsigned long flags;
	u32 v;
	int ret;

	/* Scanout may begin as soon as DRM registers, before firmware loading.
	 * Permit raw DMA packets only after pass-through upload succeeds. */
	wc->raw_dma_blocked = true;
	spin_lock_init(&wc->irq_lock);
	mutex_init(&wc->dma_mutex);
	init_completion(&wc->dma_done);
	init_waitqueue_head(&wc->ring_wq);
	init_waitqueue_head(&wc->submit_wq);	/* native 3D DMA-consumed fence */
	atomic_set(&wc->engine_wedged, 0);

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

	/* Ack anything stale, then arm DMA. VRT is demand-armed by DRM. */
	spin_lock_irqsave(&wc->irq_lock, flags);
	v = readl(wc->regs + WC_INTR_STATUS);
	writel(v & 0x00ffffff, wc->regs + WC_INTR_STATUS);
	writel(wc_intr_enable_mask(wc), wc->regs + WC_INTR_STATUS);
	readl(wc->regs + WC_INTR_STATUS);
	spin_unlock_irqrestore(&wc->irq_lock, flags);

	wc->dma_ok = true;
	dev_info(&pdev->dev,
		 "DMA up: irq %u, CB @%08x, bounce %uK; scanout ring %s (%u x %uK)\n",
		 pdev->irq, (u32)wc->cb_bus, WC_DMABUF_SIZE / 1024,
		 wc->ring_ok ? "on" : "off (sync fallback)",
		 WC_RING_SLOTS, WC_RING_SLOT_BYTES / 1024);
}


/* Stop every path that can touch host memory before devres releases the IRQ
 * and coherent CB/bounce allocations.  In particular, an empty software ring
 * is not sufficient: NEXTCB reaches zero before DMA_CTRL.BUSY necessarily
 * clears.  A stale bus master continuing after dmam_free_coherent() explains
 * the delayed, unrelated socket-filter/RCU crashes seen after old unloads. */
void wc_dma_shutdown(struct wildcat_device *wc, struct pci_dev *pdev)
{
	unsigned long flags;
	u32 intr;
	bool sync_irq = wc->irq_requested;
	int i;

	WRITE_ONCE(wc->dma_stopping, true);

	/* Where SUBMIT_SWAP's time actually went, reported once per module life
	 * because there is nowhere else to put it: a per-swap print would bury
	 * the log at 3 swaps a second.  drain_sleeps * 10 ms is the floor those
	 * msleep(1) calls cost at CONFIG_HZ=100, which is what makes it possible
	 * to say whether the fragment pipeline or this driver owned the time. */
	if (wc->swap_count)
		drm_info(&wc->drm,
			 "3D swap: %u swaps, ioctl avg %llu us = lock %llu + drain %llu + finish %llu + packet %llu; ring drains %u with %u sleeps (>= %u ms slept)\n",
			 wc->swap_count,
			 div_u64(wc->swap_ioctl_ns, wc->swap_count * 1000ull),
			 div_u64(wc->swap_lock_ns, wc->swap_count * 1000ull),
			 div_u64(wc->swap_drain_ns, wc->swap_count * 1000ull),
			 div_u64(wc->swap_finish_ns, wc->swap_count * 1000ull),
			 div_u64(wc->swap_packet_ns, wc->swap_count * 1000ull),
			 wc->drain_calls, wc->drain_sleeps,
			 wc->drain_sleeps * (1000u / HZ));
	if (wc->swap_handler_count)
		drm_info(&wc->drm,
			 "3D swap: SUBMIT_SWAP handler %u calls, avg %llu us (client-side was 100 ms/swap)\n",
			 wc->swap_handler_count,
			 div_u64(wc->swap_handler_ns,
				 wc->swap_handler_count * 1000ull));
	if (wc->draw_img[0] || wc->draw_img[1])
		drm_info(&wc->drm,
			 "3D images: DRAW into IMAGE0 %u / IMAGE1 %u; SWAP completed IMAGE0 %u / IMAGE1 %u; 2D scanout writes to IMAGE0 %u (%u suppressed under a double-buffered client)\n",
			 wc->draw_img[0], wc->draw_img[1],
			 wc->swap_img[0], wc->swap_img[1],
			 wc->scanout_writes, wc->scanout_writes_suppressed);
	if (wc->wait_count)
		drm_info(&wc->drm,
			 "3D wait: %u waits, avg %llu us, %u slept (>= %u ms slept)\n",
			 wc->wait_count,
			 div_u64(wc->wait_ns, wc->wait_count * 1000ull),
			 wc->wait_sleeps, wc->wait_sleeps * (1000u / HZ));

	/* Wait out any submitter which entered before dma_stopping, then keep the
	 * producer mutex until bus mastering is gone. */
	mutex_lock(&wc->dma_mutex);
	if (wc->dma_ok)
		wc_ring_drain(wc);

	/*
	 * A wedged engine may no longer answer MMIO at all; touching it here
	 * risks the same unrecoverable Cheetah bus-error panic documented in
	 * wc_ring_drain().  Skip straight to the hard safety boundary --
	 * pci_clear_master() is what actually stops the board following a stale
	 * control block into memory devres is about to free, and it is a
	 * host-bridge operation, not a card register write.
	 */
	if (wc_engine_is_wedged(wc)) {
		drm_warn(&wc->drm,
			 "engine wedged at shutdown; skipping register teardown\n");
		goto clear_master;
	}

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
clear_master:

	/* This is the hard safety boundary: after clearing PCI MASTER the board
	 * cannot follow a stale CB into memory which devres is about to free. */
	pci_clear_master(pdev);

	spin_lock_irqsave(&wc->irq_lock, flags);
	if (!wc_engine_is_wedged(wc)) {
		writel(0, wc->regs + WC_DMA_NEXTCB);
		writel(0, wc->regs + WC_DMA_CURCB);
		writel(0, wc->regs + WC_DMA_STATUS1);
		readl(wc->regs + WC_DMA_CTRL);
	}
	wc->ring_ok = false;
	wc->dma_ok = false;
	wc->vblank_irq_enabled = false;
	wc->vblank_polling = false;
	/* Bus mastering is already off, so this cannot start anything; drop the
	 * hold so nothing waits on an interrupt that will never be serviced. */
	wc->ring_held = false;
	wc->ring_held_cb = 0;
	wc->swap_vrt_armed = false;
	wc->vrt_last = 0;
	wc->vrt_period_ns = 0;
	wc->vrt_period_samples = 0;
	spin_unlock_irqrestore(&wc->irq_lock, flags);
	mutex_unlock(&wc->dma_mutex);

	/* The handler is devm-managed and is released after remove returns. Ensure
	 * no invocation which saw the old ring state is still running first. */
	if (sync_irq) {
		synchronize_irq(pdev->irq);
		wc->irq_requested = false;
	}
	wc_ucode_clear_geometry(wc);
	dev_info(&pdev->dev, "DMA shutdown complete; PCI bus master disabled\n");
}
