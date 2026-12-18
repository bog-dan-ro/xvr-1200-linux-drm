// SPDX-License-Identifier: GPL-2.0
#include "wildcat_kms.h"
#include <drm/drm_auth.h>
#include "wildcat_scanout.h"

/* =========================== DMA engine + IRQ =============================
 *
 * RE source: docs/06-dma-and-memory.md sections 6.2-6.5 (RHEL3
 * WCInterruptRoutine/WCQueueDmaDescriptor/WCRemoveCompletedDescriptors +
 * Solaris jfb ifb_dma_start/ifb_dma_intr/ifb_dma_link — the two OSes drive
 * the identical ring protocol).
 *
 * Two submission protocols share the engine and are serialized by dma_mutex:
 *  - wc_dma_submit_sync: ONE control block, synchronous — probe self-tests,
 *    ucode upload, wait-all and the scanout A/B fallback.
 *  - the chained ring (wc_ring_*): many CBs in flight, ISR-reaped — the
 *    async scanout path plus Phase-2 kernel-owned geometry jobs.
 *
 * Interrupt policy: DMA completion (status 0x60000) stays armed while the IRQ
 * exists. DRM demand-arms the routed-subsystem source (0x80000) and the VRT
 * bit in routed ControlStatus (0x8044). We deliberately service ControlStatus
 * under the steady-state gsr_main route instead of copying the RHEL3 ISR's
 * 0x10f01ff broadcast write: that routing is unsafe around FIFO access on this
 * XVR-1200, and every path which enables VRT has already restored gsr_main. */

u32 wc_intr_enable_mask(const struct wildcat_device *wc)
{
	u32 sources = WC_INTR_DMA_GROUP;

	/* swap_vrt_armed is our OWN demand for VRT: an asynchronous swap is
	 * holding the ring until the blanking interval.  vblank_polling is the
	 * opposite arrangement -- the precise poll deliberately masks the source
	 * so the ISR cannot consume the edge first -- and the two never overlap. */
	/* gsr_park_depth: while a routing that write-enables fewer cougars than
	 * gsr_main is installed, the ISR cannot ack every armed leaf and the
	 * top-level source is a level -- so it must not be exposed at all. */
	if ((wc->vblank_irq_enabled || wc->swap_vrt_armed) &&
	    !wc->vblank_polling && !wc->gsr_park_depth && !wc->subsys_stormed &&
	    !wc->texcopy_irq_masked)
		sources |= WC_INTR_SUBSYS;
	/* WC_INTR_TOMCAT is armed only while the thermal guard owns it and no
	 * masked event is still owed to the worker.  Dropping it while pending
	 * is what bounds a source the hardirq cannot clear: the LM75 sits
	 * behind ~237 us of bit-banged I2C and a sleeping mutex. */
	if (wc->thermal_irq_armed && !wc->thermal_irq_pending &&
	    !wc->thermal_irq_stormed)
		sources |= WC_INTR_TOMCAT;
	return WC_INTR_EN(sources);
}

void wc_intr_rearm(struct wildcat_device *wc)
{
	lockdep_assert_held(&wc->irq_lock);
	if (wc_engine_is_wedged(wc))
		return;
	writel(wc_intr_enable_mask(wc), wc->regs + WC_INTR_STATUS);
	readl(wc->regs + WC_INTR_STATUS);	/* posted-write flush */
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

/*
 * The engine may now reach a ring texture copy: defer the routed Cougar IRQ,
 * exactly as the synchronous copy does for its own duration, until a render
 * finish has witnessed the copy (wc_texcopy_witness_locked()).  The worker is
 * what bounds the deferral when no producer drains soon -- a compositor that
 * waits for a vblank EVENT would otherwise wait for its own watchdog.
 * Caller holds irq_lock.
 */
static void wc_texcopy_irq_mask_locked(struct wildcat_device *wc)
{
	if (wc->texcopy_irq_masked)
		return;
	wc->texcopy_irq_masked = true;
	wc->texcopy_masked_at = ktime_get();
	wc_intr_rearm(wc);
	if (!READ_ONCE(wc->dma_stopping))
		queue_work(system_unbound_wq, &wc->texcopy_witness_work);
}

static bool wc_ring_release_held(struct wildcat_device *wc, bool from_vrt)
{
	u32 cb_bus = wc->ring_held_cb;
	u64 seq = wc->ring_held_seq;

	if (!wc->ring_held)
		return false;

	wc->ring_held = false;
	wc->ring_held_cb = 0;
	wc->ring_held_seq = 0;

	/*
	 * GO FIRST.  Everything below is bookkeeping, and every register access
	 * between the blanking edge and this write is latency the FILL spends
	 * outside the window it has to land in.  One mixed frame in ~2400 swaps
	 * was observed with the disarm ahead of it; it is ahead of nothing now.
	 *
	 * Two restart forms.  A FRESH hold (the ring was empty when the FILL
	 * was appended) starts a new chain: CURCB/STATUS1 zeroed, the vendor
	 * ring bring-up form.  A MID-CHAIN hold parked the engine at the
	 * FILL's predecessor (NEXTCB 0, payload done -- the caller checked);
	 * the restart is then exactly the reaper's proven parked-chain kick:
	 * NEXTCB := the FILL, GO, nothing zeroed.
	 */
	if (cb_bus && wc->ring_head != wc->ring_tail) {
		/*
		 * ALWAYS the vendor's fresh-chain start form (Status0/1 := 0,
		 * CB -> NEXTCB, GO): every release now runs against a
		 * four-rung-verified parked engine, so the zeroing is safe --
		 * and the mid-chain kick form was the last asymmetry standing
		 * between the proven synchronous swap and the queued one.
		 */
		writel(0, wc->regs + WC_DMA_CURCB);
		writel(0, wc->regs + WC_DMA_STATUS1);
		writel(cb_bus, wc->regs + WC_DMA_NEXTCB);
		readl(wc->regs + WC_DMA_CTRL);	/* posted-write flush */
		writel(WC_DMA_GO, wc->regs + WC_DMA_CTRL);
		readl(wc->regs + WC_DMA_CTRL);
		wc_dmatrace(wc, WC_DT_RELEASE, wc->ring_held_pos & WC_RING_MASK,
			    cb_bus, from_vrt, wc->ring_held_fresh, 0);
	}

	/*
	 * A queued texture copy is linked behind the FILL and the engine is now
	 * walking towards it.  At least the FILL itself (tens of us) precedes
	 * it, so the interrupt handler's own leaf acknowledgement, a few
	 * microseconds after this GO, still lands before the copy starts.  Every
	 * Cougar read after that waits for the witness.
	 */
	if (wc->texcopy_ring_queued)
		wc_texcopy_irq_mask_locked(wc);

	/*
	 * The swap's sequence publishes when the FILL is actually issued -- the
	 * present is now real (it lands within this blanking interval), and the
	 * asynchronous SUBMIT_SWAP ioctl deliberately did not publish it.
	 */
	if (seq) {
		if (seq > READ_ONCE(wc->submit_seq_render_done))
			WRITE_ONCE(wc->submit_seq_render_done, seq);
		if (seq > READ_ONCE(wc->submit_seq_dma_done))
			WRITE_ONCE(wc->submit_seq_dma_done, seq);
		wake_up_all(&wc->submit_wq);
	}

	wc->swap_async_hold_ns +=
		ktime_to_ns(ktime_sub(ktime_get(), wc->ring_held_at));
	if (from_vrt)
		wc->swap_async_vrt++;
	else
		wc->swap_async_forced++;

	/* AFTER the GO on purpose -- see "GO FIRST" above. */
	drm_dbg(&wc->drm,
		"hold released (%s): cb %08x pos %u tail %u head %u fresh %u seq %llu\n",
		from_vrt ? "VRT" : "forced", cb_bus, wc->ring_held_pos,
		wc->ring_tail, wc->ring_head, wc->ring_held_fresh,
		(unsigned long long)seq);

	/*
	 * VRT stays armed.  It is what keeps the edge history one period apart,
	 * which is the only way a late interrupt can be recognised (see
	 * vrt_period_ns).  75 interrupts a second is nothing next to the ~10 M
	 * this line already carries, and wc_dma_shutdown / the precise poll both
	 * take it back explicitly.
	 */
	return true;
}

/* ---- the pre-wedge DMA event trace (see enum wc_dmatrace_kind) ---------- */

static const char *const wc_dmatrace_names[WC_DT_KINDS] = {
	[WC_DT_NONE]		= "-",
	[WC_DT_KICK_IDLE]	= "kick-idle",
	[WC_DT_LINK]		= "link",
	[WC_DT_KICK_PRODUCER]	= "kick-producer",
	[WC_DT_LINK_HELD]	= "link-held",
	[WC_DT_HOLD]		= "hold",
	[WC_DT_RELEASE]		= "release",
	[WC_DT_KICK_REAPER]	= "kick-reaper",
	[WC_DT_KICK_SYNC]	= "kick-sync",
	[WC_DT_SELECT]		= "select",
	[WC_DT_SWAP]		= "swap",
	[WC_DT_MODESET]		= "modeset",
	[WC_DT_WEDGE]		= "WEDGE",
	[WC_DT_STUCK]		= "stuck",
	[WC_DT_STUCK_TC]	= "stuck-tomcat",
};

/* Oldest first; times relative to the newest entry, in microseconds. */
static void wc_dmatrace_walk(const struct wc_dmatrace_ev *ev, unsigned int pos,
			     void (*emit)(void *ctx, const char *line),
			     void *ctx)
{
	unsigned int n = min_t(unsigned int, pos, WC_DMATRACE_LEN);
	const struct wc_dmatrace_ev *last =
		&ev[(pos - 1) & (WC_DMATRACE_LEN - 1)];
	char line[128];
	unsigned int i;

	if (!pos)
		return;
	for (i = pos - n; i != pos; i++) {
		const struct wc_dmatrace_ev *e = &ev[i & (WC_DMATRACE_LEN - 1)];
		u8 kind = READ_ONCE(e->kind);

		snprintf(line, sizeof(line),
			 "%6u %+11lld us %-13s slot %3u head %5u tail %5u  %08x %08x %08x %08x",
			 i, (long long)div_s64((s64)(e->ns - last->ns), 1000),
			 kind < WC_DT_KINDS ? wc_dmatrace_names[kind] : "?",
			 e->slot, e->head, e->tail, e->a, e->b, e->c, e->d);
		emit(ctx, line);
	}
}

static void wc_dmatrace_emit_seq(void *ctx, const char *line)
{
	seq_printf(ctx, "%s\n", line);
}

void wc_dmatrace_show(struct seq_file *m, const struct wc_dmatrace_ev *ev,
		      unsigned int pos)
{
	wc_dmatrace_walk(ev, pos, wc_dmatrace_emit_seq, m);
}

static void wc_dmatrace_emit_log(void *ctx, const char *line)
{
	struct wildcat_device *wc = ctx;

	drm_err(&wc->drm, "dmatrace %s\n", line);
}

static void wc_dmatrace_dump_worker(struct work_struct *work)
{
	struct wildcat_device *wc =
		container_of(work, struct wildcat_device, dmatrace_dump_work);

	drm_err(&wc->drm,
		"dmatrace: the last %u DMA events before the wedge (a b c d per enum wc_dmatrace_kind):\n",
		min_t(unsigned int, wc->dmatrace_wedge_pos, WC_DMATRACE_LEN));
	wc_dmatrace_walk(wc->dmatrace_wedge, wc->dmatrace_wedge_pos,
			 wc_dmatrace_emit_log, wc);
}

void wc_dmatrace_init(struct wildcat_device *wc)
{
	atomic_set(&wc->dmatrace_pos, 0);
	wc->dmatrace_wedge_valid = false;
	INIT_WORK(&wc->dmatrace_dump_work, wc_dmatrace_dump_worker);
}

void wc_engine_wedge_finish(struct wildcat_device *wc,
			    const char *where, bool newly_wedged)
{
	if (newly_wedged) {
		unsigned long flags;
		u32 pos;

		/* Persist the wedge in the device's own PCI config space so a
		 * later insmod refuses instead of walking into the poisoned
		 * aperture and panicking.  Config writes are pci_poke-guarded
		 * and cannot panic even now.  A board reset clears this mark; a
		 * warm reboot did in the one measured case.  See
		 * docs/03-probe-init-and-safety.md section 3.14.8. */
		wc_mark_write(to_pci_dev(wc->drm.dev), WC_MARK_WEDGED);

		spin_lock_irqsave(&wc->irq_lock, flags);
#ifdef SPARC64_HAVE_GUARDED_MMIO
		/* The Cougar leaf may fail while Python still answers. Mask the
		 * board's sources before returning IRQ_NONE repeatedly: otherwise
		 * Linux disables this shared line before a deferred reset can run.
		 * A failed guarded access leaves the wedge latched. */
		if (READ_ONCE(wc->irq_requested)) {
			u32 flush;

			if (!sparc64_writel_guarded(wc->regs + WC_INTR_STATUS,
						   0x00ffffff))
				sparc64_readl_guarded(wc->regs + WC_INTR_STATUS,
						       &flush);
		}
#endif
		/* Never leave a held chain parked: its waiters would sleep out
		 * their full timeouts before seeing the wedge. */
		wc->ring_held = false;
		wc->ring_held_cb = 0;
		wc->ring_held_seq = 0;
		wc->ring_held_flushed = false;
		wc->swap_vrt_armed = false;
		wc->texcopy_ring_queued = 0;
		for (pos = wc->ring_tail; pos != wc->ring_head; pos++) {
			struct wc_job *job = &wc->ring_job[pos & WC_RING_MASK];

			if (job->type == WC_JOB_GEOMETRY && !job->dma_consumed)
				job->error = -EIO;
		}
		spin_unlock_irqrestore(&wc->irq_lock, flags);
		drm_err(&wc->drm,
			"engine wedged after %s; rejecting new DMA/2D/3D work\n",
			where);
		/* The pre-wedge trace, frozen now and printed from a work item:
		 * this may run in hard interrupt context, and on this board's
		 * 9600-baud console a hundred lines take seconds. */
		wc_dmatrace(wc, WC_DT_WEDGE, 0, 0, 0, 0, 0);
		if (!wc->dmatrace_wedge_valid) {
			memcpy(wc->dmatrace_wedge, wc->dmatrace,
			       sizeof(wc->dmatrace_wedge));
			wc->dmatrace_wedge_pos =
				(unsigned int)atomic_read(&wc->dmatrace_pos);
			wc->dmatrace_wedge_valid = true;
			schedule_work(&wc->dmatrace_dump_work);
		}
	}

	/* WAIT and ring-space sleepers must observe the terminal error now. */
	wake_up_all(&wc->ring_wq);
	wake_up_all(&wc->submit_wq);
	if (newly_wedged)
		wc_recovery_queue(wc);
}

void wc_engine_wedge(struct wildcat_device *wc, const char *where)
{
	bool newly_wedged = atomic_cmpxchg(&wc->engine_wedged, 0, 1) == 0;

	wc_engine_wedge_finish(wc, where, newly_wedged);
}

/*
 * What the engine looked like when a wait gave up: the input FIFO, both
 * Tomcats, the Cougar and PY_CSR.  Called only AFTER a timeout and BEFORE the
 * wedge latches, and every read goes through the guarded accessor, so a unit
 * that stopped answering returns an error instead of a deferred-error panic.
 * This is the evidence docs/06-dma-and-memory.md section 6.7.6 asks for: it
 * said which unit stopped and on what header.
 */
static void wc_stuck_snapshot(struct wildcat_device *wc, u8 site,
			      const char *what)
{
	static const u32 off[7] = {
		WC_PY_GRFSTAT, WC_TC_STAT, WC_STATUS, WC_PY_CSR,
		WC_TC_LAST_VAL_HDR, WC_TC1_STAT, WC_TC1_LAST_VAL_HDR,
	};
	u32 v[7];
	bool bad[7];
	int i;

	for (i = 0; i < 7; i++) {
		v[i] = 0;
		bad[i] = sparc64_readl_guarded(wc->regs + off[i], &v[i]) != 0;
	}
	wc_dmatrace(wc, WC_DT_STUCK, site, v[0], v[1], v[2], v[3]);
	wc_dmatrace(wc, WC_DT_STUCK_TC, site, v[4], v[5], v[6], 0);
	drm_err(&wc->drm,
		"%s: GRFSTAT %08x%s TC_CSR %08x%s CG_CSR %08x%s PY_CSR %08x%s\n",
		what, v[0], bad[0] ? "(fault)" : "", v[1], bad[1] ? "(fault)" : "",
		v[2], bad[2] ? "(fault)" : "", v[3], bad[3] ? "(fault)" : "");
	drm_err(&wc->drm,
		"%s: LAST_VAL_HDR %08x%s, Tomcat 1 TC_CSR %08x%s LAST_VAL_HDR %08x%s\n",
		what, v[4], bad[4] ? "(fault)" : "", v[5], bad[5] ? "(fault)" : "",
		v[6], bad[6] ? "(fault)" : "");
}

/* ---- DMA ring reaper ------------------------------------------------------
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
	 * The held segment has not been started: NEXTCB does not point at the
	 * FILL or anything linked behind it, so the tests below would read
	 * "the engine has advanced past this slot" for every one of them and
	 * retire the whole parked segment unexecuted.  Stop at the boundary;
	 * everything BEFORE it is ordinary in-flight work and retires
	 * normally.
	 */
	while (wc->ring_tail != wc->ring_head &&
	       !(wc->ring_held && wc->ring_tail == wc->ring_held_pos)) {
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
				wc->ring_restart_reaper++;
				wc->ring_restart_addr = link;
				wc->ring_restart_slot = slot;
				wc->ring_restart_at = ktime_get();
				writel(link, wc->regs + WC_DMA_NEXTCB);
				readl(wc->regs + WC_DMA_CTRL);
				writel(WC_DMA_GO, wc->regs + WC_DMA_CTRL);
				readl(wc->regs + WC_DMA_CTRL);
				wc_dmatrace(wc, WC_DT_KICK_REAPER, slot, link,
					    curcb, ctrl, nextcb);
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

	if (!READ_ONCE(wc->ring_ok) || READ_ONCE(wc->dma_stopping) ||
	    wc_engine_is_wedged(wc))
		return;
	spin_lock_irqsave(&wc->irq_lock, flags);
	if (!wc_engine_is_wedged(wc))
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
		 *
		 * DO NOT `continue` past the deadline check: a hold that can
		 * never release (an engine stalled before the boundary) would
		 * otherwise loop here forever under dma_mutex -- a livelock
		 * that starves the whole box while ping still answers.  Fall
		 * through so the 500 ms deadline wedges it loudly instead.
		 */
		if (READ_ONCE(wc->ring_held))
			wc_swap_wait_release(wc, 30000);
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

	/*
	 * NEVER read a wedged engine's registers, even here.  A wedged
	 * Wildcat can stop answering MMIO altogether, and this shared line
	 * keeps firing for the OTHER device -- the panic trace is
	 * exactly this read (`wc_irq+0x9c`) taking the Cheetah deferred error
	 * from the idle CPU.  This closes the post-detection window; the
	 * detection-to-flag gap is closed for the guarded Cougar leaf read below.
	 * Other MMIO accesses still need care if the engine stops answering.
	 */
	if (atomic_read(&wc->engine_wedged))
		return IRQ_NONE;

	spin_lock(&wc->irq_lock);
	if (atomic_read(&wc->engine_wedged)) {
		spin_unlock(&wc->irq_lock);
		return IRQ_NONE;
	}
	status = readl(wc->regs + WC_INTR_STATUS);
	wc->last_irq_status = status;
	/* "Ours" = any real status bit pending (16..23) or the summary bit 0x80.
	 * Gating on 0x80 alone was too strict — DMA-done did not reliably set it,
	 * so our completions were being returned as IRQ_NONE and the wait timed
	 * out. The enable byte (24..31) is always armed, so mask it off here. */
	if (!(status & (WC_INTR_PENDING_MASK | WC_INTR_OURS))) {
		spin_unlock(&wc->irq_lock);
		return IRQ_NONE;	/* shared line, not us */
	}
	wc->intrs++;

	/* The subsystem summary is level-driven by routed ControlStatus. Clear
	 * its leaf flags before acknowledging the top-level source, as jfb does,
	 * otherwise it can immediately reassert. Bit 24 is VRT; bit 28 is the
	 * unrelated paused-DMA indication found in the RHEL3 ISR. */
	if ((status & WC_INTR_SUBSYS) && !wc->texcopy_irq_masked) {
		u32 csr;
		u32 ack;

#ifdef SPARC64_HAVE_GUARDED_MMIO
		/* A wide engine copy can leave the Cougar unable to answer its
		 * VRT leaf before a drain timeout sets engine_wedged.  A plain
		 * readl here then takes an irrecoverable sparc64 bus-error trap.
		 * See docs/11-textures.md section 11.14.6.
		 * The guarded read is only needed for this routed leaf; keep the
		 * common shared-IRQ status read on the ordinary path. */
		if (sparc64_readl_guarded(wc->regs + WC_STATUS, &csr)) {
			bool newly_wedged;

			/* Publish under irq_lock so another IRQ cannot read a dead
			 * Cougar between this failure and the terminal latch. */
			newly_wedged = atomic_cmpxchg(&wc->engine_wedged,
						       0, 1) == 0;
			spin_unlock(&wc->irq_lock);
			wc_engine_wedge_finish(wc, "guarded Cougar IRQ status read",
					       newly_wedged);
			return IRQ_HANDLED;
		}
#else
		csr = readl(wc->regs + WC_STATUS);
#endif
		ack = csr & WC_STATUS_KEEP;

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
				bool ready;

				/*
				 * A mid-chain hold is only releasable once
				 * everything BEFORE the boundary has retired
				 * and the DMA engine is parked: the fragment
				 * flush and its ordered drain-read run as ring
				 * jobs ahead of the FILL, so "the read's CB is
				 * reaped" IS the render-finished condition the
				 * synchronous swap used to poll for.  Not
				 * ready means the frame is still rendering --
				 * take the next edge, exactly like a late one.
				 */
				wc_ring_reap(wc);
				ready = wc->ring_held_flushed &&
					wc->ring_tail == wc->ring_held_pos &&
					!readl(wc->regs + WC_DMA_NEXTCB) &&
					!(readl(wc->regs + WC_DMA_CTRL) &
					  WC_DMA_BUSY) &&
					(readl(wc->regs + WC_STATUS) &
					 WC_STATUS_DONE) &&
					(readl(wc->regs + WC_PY_GRFSTAT) &
					 WC_GRFSTAT_IN_MASK) ==
					WC_GRFSTAT_IN_EMPTY &&
					(readl(wc->regs + WC_TC_STAT) &
					 WC_TC_STAT_IDLE);
				if (late || !ready) {
					/* Hold for the next edge.  A dropped
					 * frame is invisible; a torn one is the
					 * bug this whole mechanism exists to
					 * prevent. */
					if (late)
						wc->swap_async_late++;
					else
						wc->swap_async_notready++;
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
		/*
		 * A level source with nothing pending in the leaf we can reach.
		 * That is the signature of an armed leaf on a cougar the current
		 * routing does not write-enable: we ack, the level stays high,
		 * we re-enter.  Bound it.  It cannot happen while the routing is
		 * sane, because arm-set == ack-set there and every edge carries
		 * a leaf bit.  Measured cost of NOT bounding it: 11 280 843
		 * interrupts in 5 s with the routing parked at 0x010f0101, and
		 * PY_CSR reading 0x8e080080 -- INT_SUBSYS set, every error bit
		 * clear.  See docs/04-display-and-modeset.md section 4.11.
		 */
		if (!(csr & (WC_STATUS_VRT_PEND | WC_STATUS_PAUSE_PEND))) {
			wc->subsys_noleaf++;
			if (++wc->subsys_noleaf_run >= WC_SUBSYS_NOLEAF_MAX &&
			    !wc->subsys_stormed) {
				wc->subsys_stormed = true;
				drm_err(&wc->drm,
					"routed subsystem IRQ masked: %u acks with no leaf, GSR %08x -- a cougar leaf is armed but not write-enabled\n",
					wc->subsys_noleaf_run,
					readl(wc->regs + WC_CG_GSR));
			}
		} else {
			wc->subsys_noleaf_run = 0;
		}
		writel(ack, wc->regs + WC_STATUS);
#ifdef SPARC64_HAVE_GUARDED_MMIO
		/* The posted-write flush reads the same Cougar leaf, and may
		 * come straight after a hold release has started an in-stream
		 * wait the Cougar answers no read during. */
		if (sparc64_readl_guarded(wc->regs + WC_STATUS, &csr)) {
			bool newly_wedged = atomic_cmpxchg(&wc->engine_wedged,
							   0, 1) == 0;

			spin_unlock(&wc->irq_lock);
			wc_engine_wedge_finish(wc, "guarded Cougar IRQ ack flush",
					       newly_wedged);
			return IRQ_HANDLED;
		}
#else
		readl(wc->regs + WC_STATUS);
#endif
	}

	/* Shared board-level group.  jfb gates its LM75 OS-pin handling on this
	 * same bit that the RHEL3 /proc dump names INT_TOMCAT; wc_thermal_irq()
	 * discriminates on the leaf and masks the source if the read has to be
	 * deferred.  Must run BEFORE the acknowledging write below, because that
	 * write is what installs the updated enable byte. */
	if (status & WC_INTR_TOMCAT)
		wc_thermal_irq(wc);

	/* W1C-ack every top-level status bit we saw; preserve demand enables. */
	writel((status & WC_INTR_ACK_MASK) | wc_intr_enable_mask(wc),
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

/* Vblank control is also reached during DRM teardown after a Cougar fault.
 * These infrequent accesses must catch a fault before the IRQ latches it. */
static int wc_vblank_read(struct wildcat_device *wc, u32 reg, u32 *value)
{
#ifdef SPARC64_HAVE_GUARDED_MMIO
	return sparc64_readl_guarded(wc->regs + reg, value);
#else
	*value = readl(wc->regs + reg);
	return 0;
#endif
}

static int wc_vblank_write(struct wildcat_device *wc, u32 reg, u32 value)
{
	u32 flush;

#ifdef SPARC64_HAVE_GUARDED_MMIO
	int ret = sparc64_writel_guarded(wc->regs + reg, value);

	if (ret)
		return ret;
#else
	writel(value, wc->regs + reg);
#endif
	return wc_vblank_read(wc, reg, &flush);
}

int wc_enable_vblank(struct drm_simple_display_pipe *pipe)
{
	struct wildcat_device *wc = to_wildcat(pipe->crtc.dev);
	unsigned long flags;
	u32 csr;
	int ret = -EIO;

	if (wc->dual_head)
		return wc_soft_vblank_enable(pipe);
	if (!READ_ONCE(wc->irq_requested) || READ_ONCE(wc->dma_stopping))
		return -EINVAL;

	spin_lock_irqsave(&wc->irq_lock, flags);
	if (wc_engine_is_wedged(wc))
		goto unlock;
	wc->vblank_irq_enabled = true;
	wc->subsys_stormed = false;	/* a deliberate re-arm clears the latch */
	/* A precise internal poll may already own the same leaf bit. In that
	 * case record DRM's demand but do not clear the edge out from under it;
	 * poll close will preserve bit 16 and expose the top-level source. */
	if (!wc->vblank_polling && !wc->texcopy_irq_masked) {
		ret = wc_vblank_read(wc, WC_STATUS, &csr);
		if (ret)
			goto fault;
		ret = wc_vblank_write(wc, WC_STATUS,
			(csr & WC_STATUS_KEEP) | WC_STATUS_VRT_EN |
			WC_STATUS_VRT_PEND);
		if (ret)
			goto fault;
	} else if (wc->texcopy_irq_masked)
		wc->texcopy_vblank_update = true;
	ret = wc_vblank_write(wc, WC_INTR_STATUS, wc_intr_enable_mask(wc));
	if (ret)
		goto fault;
unlock:
	spin_unlock_irqrestore(&wc->irq_lock, flags);
	return ret;
fault:
	spin_unlock_irqrestore(&wc->irq_lock, flags);
	wc_engine_wedge(wc, "guarded vblank enable");
	return ret;
}

void wc_disable_vblank(struct drm_simple_display_pipe *pipe)
{
	struct wildcat_device *wc = to_wildcat(pipe->crtc.dev);
	unsigned long flags;
	u32 csr;

	if (wc->dual_head) {
		wc_soft_vblank_disable(pipe);
		return;
	}
	if (!READ_ONCE(wc->irq_requested))
		return;

	spin_lock_irqsave(&wc->irq_lock, flags);
	wc->vblank_irq_enabled = false;
	if (wc_engine_is_wedged(wc))
		goto unlock;
	/* Leave a precise internal poll, or an asynchronous swap's own arming,
	 * armed until its paired release. */
	if (!wc->vblank_polling && !wc->swap_vrt_armed &&
	    !wc->texcopy_irq_masked) {
		if (wc_vblank_read(wc, WC_STATUS, &csr))
			goto fault;
		/* Clear pending and drop bit 16, leaving the DMA IRQ armed. */
		if (wc_vblank_write(wc, WC_STATUS,
			(csr & (WC_STATUS_KEEP & ~WC_STATUS_VRT_EN)) |
			WC_STATUS_VRT_PEND))
			goto fault;
	} else if (wc->texcopy_irq_masked)
		wc->texcopy_vblank_update = true;
	if (wc_vblank_write(wc, WC_INTR_STATUS, wc_intr_enable_mask(wc)))
		goto fault;
unlock:
	spin_unlock_irqrestore(&wc->irq_lock, flags);
	return;
fault:
	spin_unlock_irqrestore(&wc->irq_lock, flags);
	wc_engine_wedge(wc, "guarded vblank disable");
}

/* CB and payload words are LITTLE-ENDIAN in host memory — PROVEN on hardware
 * (docs/06-dma-and-memory.md section 6.7): the fence CB word6 (0x40f0)
 * only completes when written LE, and an all-BE probe timed out. The vendor
 * SPARC driver reaches the same LE bytes via a BE->LE DMA mapping; we store LE
 * directly with cpu_to_le32 and use no-swap coherent DMA. The former runtime
 * wc_cb_be/wc_data_be selector bools were dead (never set true) and are gone;
 * every builder now uses cpu_to_le32 unconditionally. See the endian audit
 * (docs/06-dma-and-memory.md section 6.10). */


/*
 * Every engine primitive asserts the engine lock: a ring drain, a dedicated
 * control-block kick, a ring link, the 2D machine restore and the copy witness
 * (docs/06-dma-and-memory.md section 6.7.7).  A miss is counted in
 * wildcat_state and warned about once; it is never fatal, because today
 * dma_mutex still serializes the caller.
 */
void wc_engine_assert_held(struct wildcat_device *wc, const char *where)
{
	if (likely(wc_engine_held(wc)))
		return;
	wc->engine_lock_misses++;
	WARN_ONCE(1, "wildcat: %s ran without the engine lock\n", where);
}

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
static noinline int __wc_dma_kick_wait_locked(struct wildcat_device *wc,
					      dma_addr_t head_bus, const char *where)
{
	unsigned long flags;
	u32 v;
	int ret = 0, i;

	WC_ENGINE_ASSERT(wc);
	if (wc_engine_is_wedged(wc))
		return -EIO;

	wmb();		/* complete chain visible before the engine fetches it */

	spin_lock_irqsave(&wc->irq_lock, flags);
	if (wc_engine_is_wedged(wc)) {
		spin_unlock_irqrestore(&wc->irq_lock, flags);
		return -EIO;
	}
	v = readl(wc->regs + WC_DMA_CTRL);
	if (v & WC_DMA_BUSY) {
		/* engine still busy from a prior transfer — caller drops this
		 * update rather than block (a 3s busy-wait here turned the
		 * occasional engine stall into a hard multi-second freeze). */
		spin_unlock_irqrestore(&wc->irq_lock, flags);
		return -EBUSY;
	}
	/* A drained ring can still have its terminal IRQ pending.  Clear that
	 * event before arming this wait, under the ISR's lock: otherwise the
	 * previous transfer can complete this one and permit premature reuse of
	 * the shared command buffer.  Preserve all non-DMA pending sources. */
	writel(WC_INTR_DMA_GROUP | wc_intr_enable_mask(wc),
	       wc->regs + WC_INTR_STATUS);
	readl(wc->regs + WC_INTR_STATUS);
	reinit_completion(&wc->dma_done);
	WRITE_ONCE(wc->dma_irq_seen, false);
	writel(0, wc->regs + WC_DMA_CURCB);
	writel(0, wc->regs + WC_DMA_STATUS1);
	writel((u32)head_bus, wc->regs + WC_DMA_NEXTCB);
	readl(wc->regs + WC_DMA_CTRL);		/* posted-write flush */
	writel(WC_DMA_GO, wc->regs + WC_DMA_CTRL);
	readl(wc->regs + WC_DMA_CTRL);
	/* b: the immediate caller of this function (a return address inside the
	 * module); c: when that caller is __wc_dma_run_locked(), ITS caller;
	 * d: that transfer's length in bytes.  A wedge dump then names the code
	 * that started the last synchronous chain. */
	wc_dmatrace(wc, WC_DT_KICK_SYNC, 0, (u32)head_bus,
		    (u32)(unsigned long)__builtin_return_address(0),
		    (u32)wc->dma_sync_caller, wc->dma_sync_len);
	wc->dma_sync_caller = 0;
	wc->dma_sync_len = 0;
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
		return wc_engine_is_wedged(wc) ? -EIO : 0;
	/* A guarded IRQ read can latch a wedge while this wait sleeps.  Never
	 * turn the subsequent register-poll fallback into a successful finish. */
	if (wc_engine_is_wedged(wc))
		return -EIO;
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
		bool done;

		spin_lock_irqsave(&wc->irq_lock, flags);
		if (wc_engine_is_wedged(wc)) {
			spin_unlock_irqrestore(&wc->irq_lock, flags);
			return -EIO;
		}
		done = !(readl(wc->regs + WC_DMA_CTRL) & WC_DMA_BUSY) &&
		       !readl(wc->regs + WC_DMA_NEXTCB);
		spin_unlock_irqrestore(&wc->irq_lock, flags);
		if (done)
			break;
		udelay(1);
	}
	if (!i) {
		spin_lock_irqsave(&wc->irq_lock, flags);
		if (wc_engine_is_wedged(wc)) {
			spin_unlock_irqrestore(&wc->irq_lock, flags);
			return -EIO;
		}
		drm_err_ratelimited(&wc->drm,
			"DMA timeout in %s: intr %08x ctrl %08x cur %08x next %08x (head %08x)\n",
			where,
			readl(wc->regs + WC_INTR_STATUS),
			readl(wc->regs + WC_DMA_CTRL),
			readl(wc->regs + WC_DMA_CURCB),
			readl(wc->regs + WC_DMA_NEXTCB), (u32)head_bus);
		spin_unlock_irqrestore(&wc->irq_lock, flags);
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
static noinline int __wc_dma_run_locked(struct wildcat_device *wc, dma_addr_t bus,
					u32 len, u32 tbus, u32 ctrl_extra)
{
	wc_dma_build_cb(wc->cb, bus, len, tbus,
			WC_CB_INT_EN | ctrl_extra, 0);
	wc->dma_sync_caller = (unsigned long)__builtin_return_address(0);
	wc->dma_sync_len = len;
	wc->dma_sync_tbus = tbus;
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
		wc_engine_lock(wc);
		wc_ring_drain(wc);
		if (wc_engine_is_wedged(wc))
			ret = -EIO;
		else
			ret = __wc_dma_run_locked(wc, bus, len, tbus, ctrl_extra);
	}
	wc_dma_unlock(wc);
	return ret;
}

/* The proven JFB ROP fill packet (wc_rop_jfb with src==dst, dir=0),
 * rendered into a DMA buffer as LE words instead of PIO writel()s.
 * Returns the payload length in bytes. */
static u32 wc_build_rop_fill(void *buf, int x, int y, int w, int h,
			     u32 planemask)
{
	u32 *b = buf;
	unsigned int i = 0;

	b[i++] = cpu_to_le32(WC_CG_PACKET_HEADER(22));
	b[i++] = cpu_to_le32(WC_CG_ENVELOPE_OPEN_TOKEN);
	b[i++] = cpu_to_le32(WC_CG_ENVELOPE_OPEN);
	b[i++] = cpu_to_le32(WC_CG_SET_PIPELINE_ROUTING(0xff0303u));	/* spr */
	b[i++] = cpu_to_le32(WC_CG_LOAD_ROUTING_ALL);	/* splr */
	b[i++] = cpu_to_le32(WC_CG_LOAD(0x61, CG_GCR));
	b[i++] = 0;
	b[i++] = cpu_to_le32(WC_CG_2D_FRAGMENT_GROUP);
	b[i++] = cpu_to_le32(WC_CG_ADTST_DEPTH_WRITE);
	b[i++] = cpu_to_le32(WC_ROP_SET);
	b[i++] = cpu_to_le32(planemask);
	b[i++] = 0;
	b[i++] = cpu_to_le32(WC_CG_2D_WINDOW_GROUP);
	b[i++] = cpu_to_le32(WC_COORDS(0, 0));
	b[i++] = 0;
	b[i++] = cpu_to_le32(WC_CG_MSKCTRL_TRUECOLOR);
	b[i++] = cpu_to_le32(WC_JFB_BLIT_MODE);
	b[i++] = cpu_to_le32(WC_JFB_BLIT);	/* dir 0: pure fill */
	b[i++] = cpu_to_le32(WC_COORDS(x, y));	/* dst */
	b[i++] = cpu_to_le32(WC_COORDS(w, h));
	b[i++] = cpu_to_le32(WC_COORDS(x, y));	/* src == dst */
	b[i++] = cpu_to_le32(WC_CG_ENVELOPE_CLOSE);
	b[i++] = cpu_to_le32(WC_CG_ENVELOPE_CLOSE_TOKEN);
	return i * 4;
}

/* ---- host->framebuffer image-write (the DMA scanout primitive) ------------
 *
 * RE: DDX WCFillImageWriteRects @0x169ac + wcSetROP @0x17de3 + wcSetPlanemask
 * @0x17e47. The vendor uploads host pixels into a framebuffer rectangle as a
 * 2D command with the pixels inlined AFTER the primitive word — so it rides
 * the exact FIFO command path proven for the engine. Sequence:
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

/*
 * Dual head: route the image write that follows to one Cougar.  These are the
 * vendor's per-pipe words, DetermineConfiguration3@0x00118280:
 * dwSprWord = mask << 8 | 0x54ff0000 | mask and dwSplrWord = 0x5c000000 | mask,
 * in the PassThrough framing every other packet here uses.  The image-write
 * packets carry no routing of their own; they follow the last one installed.
 */
#define WC_ROUTE_PREFIX_WORDS	7
static unsigned int wc_route_prefix(u32 *b, u32 cougar_mask)
{
	b[0] = cpu_to_le32(WC_CG_PACKET_HEADER(6));
	b[1] = cpu_to_le32(WC_CG_ENVELOPE_OPEN_TOKEN);
	b[2] = cpu_to_le32(WC_CG_ENVELOPE_OPEN);
	b[3] = cpu_to_le32(WC_CG_SET_PIPELINE_ROUTING(0xff0000u |
						     cougar_mask << 8 | cougar_mask));
	b[4] = cpu_to_le32(WC_CG_SET_PIPELINE_LOAD_ROUTING(cougar_mask));
	b[5] = cpu_to_le32(WC_CG_ENVELOPE_CLOSE);
	b[6] = cpu_to_le32(WC_CG_ENVELOPE_CLOSE_TOKEN);
	return WC_ROUTE_PREFIX_WORDS;
}

/* Emit ROP=copy + planemask=all + the image-write header for a w*h rect at
 * (x,y). Returns the word index where pixel data begins (== WC_IMGWR_HDR_WORDS);
 * the caller writes w*h LE pixel words then the 2 trailer words. */
/*
 * The 2D planemask doctrine (ABI 1.46): THE ALPHA PLANE BELONGS TO GL.
 *
 * Every window on this server is a depth-24 visual, so X, the console and
 * every DirtyFB damage flush own the RGB bytes only -- while the GL stack
 * reads real destination alpha back from the glass (alpha_buffer=1; the
 * windowed fbconfigs carry alpha 8).  A full-word 2D write therefore
 * destroys GL state it has no claim to: gl-1.0-polygon-line-aa was the
 * last red test of the whole GL 1.3 profile because the loader's
 * window-system copy landed as a DirtyFB write that zeroed the glass
 * alpha under a client that had just drawn it
 * (docs/12-buffers-and-presentation.md section 12.5).
 *
 * So the X-facing writers -- the KMS damage flush, the EXA upload, the 2D
 * fill and copy ioctls -- carry WC_2D_PLANEMASK and leave bits 31:24
 * alone (the stored word is R,G,B,A ascending = A in the top LE byte).
 * Diagnostic and internal writers (dmatest fills, benchmarks, the tag
 * machinery) keep writing full words, and the 3D paths are untouched.
 */
#define WC_2D_PLANEMASK	0x00ffffffu

static unsigned int wc_image_write_hdr(u32 *b, int x, int y, int w, int h,
				       u32 planemask)
{
	unsigned int i = 0, n = (unsigned int)w * h;

	/* ROP = copy (0x33 is the hw source-copy code, == WC_ROP_COPY>>16) */
	b[i++] = cpu_to_le32(WC_CG_PACKET_HEADER(6));
	b[i++] = cpu_to_le32(WC_CG_ENVELOPE_OPEN_TOKEN);
	b[i++] = cpu_to_le32(WC_CG_ENVELOPE_OPEN);
	b[i++] = cpu_to_le32(WC_CG_LOAD(0x63, CG_DLCTRL));
	b[i++] = cpu_to_le32(WC_ROP_COPY);
	b[i++] = cpu_to_le32(WC_CG_ENVELOPE_CLOSE);
	b[i++] = cpu_to_le32(WC_CG_ENVELOPE_CLOSE_TOKEN);
	/* planemask (see WC_2D_PLANEMASK) */
	b[i++] = cpu_to_le32(WC_CG_PACKET_HEADER(6));
	b[i++] = cpu_to_le32(WC_CG_ENVELOPE_OPEN_TOKEN);
	b[i++] = cpu_to_le32(WC_CG_ENVELOPE_OPEN);
	b[i++] = cpu_to_le32(WC_CG_LOAD(0x63, CG_IMGWRTMASK));
	b[i++] = cpu_to_le32(planemask);
	b[i++] = cpu_to_le32(WC_CG_ENVELOPE_CLOSE);
	b[i++] = cpu_to_le32(WC_CG_ENVELOPE_CLOSE_TOKEN);
	/* image-write primitive + dest rect */
	b[i++] = cpu_to_le32(WC_CG_PACKET_HEADER(n + 7));
	b[i++] = cpu_to_le32(WC_CG_ENVELOPE_OPEN_TOKEN);
	b[i++] = cpu_to_le32(WC_CG_ENVELOPE_OPEN);
	b[i++] = cpu_to_le32(WC_CG_HOST_IMAGE_WRITE);
	b[i++] = cpu_to_le32(((u32)y << 16) | ((u32)x & 0xffff));
	b[i++] = cpu_to_le32(((u32)h << 16) | ((u32)w & 0xffff));
	return i;
}

static u32 wc_build_image_write(void *buf, int x, int y, int w, int h,
				const u32 *src, u32 fill)
{
	u32 *b = buf;
	unsigned int i = wc_image_write_hdr(b, x, y, w, h, U32_MAX);
	unsigned int n = (unsigned int)w * h, p;

	for (p = 0; p < n; p++)
		b[i++] = cpu_to_le32(src ? src[p] : fill);
	b[i++] = cpu_to_le32(WC_CG_ENVELOPE_CLOSE);
	b[i++] = cpu_to_le32(WC_CG_ENVELOPE_CLOSE_TOKEN);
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
static void wc_ring_append_ctrl_locked(struct wildcat_device *wc, u32 len,
				       u32 tbus, enum wc_job_type type,
				       u64 sequence, u32 cb_ctrl)
{
	unsigned int slot = wc->ring_head & WC_RING_MASK;
	struct wc_job *job = &wc->ring_job[slot];
	u32 *cb = (u32 *)&wc->cbring[slot * WC_CB_WORDS];
	u32 cb_bus = (u32)wc->cbring_bus + slot * WC_CB_BYTES;

	WC_ENGINE_ASSERT(wc);
	*job = (struct wc_job) {
		.type = type,
		.sequence = sequence,
	};
	cb[0] = 0;					/* no scatter-gather table */
	cb[1] = cpu_to_le32((u32)wc->slot_bus[slot]);	/* source (payload) */
	cb[2] = cpu_to_le32((len & WC_CB_COUNT_MASK) | WC_CB_INT_EN | cb_ctrl);
	cb[3] = 0;
	cb[4] = 0;
	cb[5] = 0;
	cb[6] = cpu_to_le32(tbus);			/* on-chip destination */
	cb[7] = 0;					/* linkAddress: end of chain */
	wmb();				/* CB visible before the engine fetches it */

	if (wc->ring_held) {
		/*
		 * An asynchronous swap owns the chain from its held FILL
		 * onward.  Link this CB on and leave the engine alone; the VRT
		 * interrupt starts the FILL and the engine then walks into
		 * everything linked behind it, in order.  The ring cannot be
		 * empty here -- the held FILL itself occupies a slot -- so
		 * there is always a predecessor to link from.  CBs BEFORE the
		 * boundary keep executing on their own; only the segment from
		 * the FILL on is parked.
		 */
		unsigned int prev = (wc->ring_head - 1) & WC_RING_MASK;

		wc->cbring[prev * WC_CB_WORDS + 7] = cpu_to_le32(cb_bus);
		wmb();
		wc_dmatrace(wc, WC_DT_LINK_HELD, slot, cb_bus, type, len, 0);
	} else if (wc->ring_head == wc->ring_tail) {
		writel(0, wc->regs + WC_DMA_CURCB);
		writel(0, wc->regs + WC_DMA_STATUS1);
		writel(cb_bus, wc->regs + WC_DMA_NEXTCB);
		readl(wc->regs + WC_DMA_CTRL);		/* posted-write flush */
		writel(WC_DMA_GO, wc->regs + WC_DMA_CTRL);
		readl(wc->regs + WC_DMA_CTRL);
		wc_dmatrace(wc, WC_DT_KICK_IDLE, slot, cb_bus, type, len, 0);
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
			wc->ring_restart_producer++;
			wc->ring_restart_addr = cb_bus;
			wc->ring_restart_slot = wc->ring_head & WC_RING_MASK;
			wc->ring_restart_at = ktime_get();
			writel(cb_bus, wc->regs + WC_DMA_NEXTCB);
			readl(wc->regs + WC_DMA_CTRL);
			writel(WC_DMA_GO, wc->regs + WC_DMA_CTRL);
			readl(wc->regs + WC_DMA_CTRL);
			wc_dmatrace(wc, WC_DT_KICK_PRODUCER, slot, cb_bus,
				    nextcb, curcb, ctrl);
		} else {
			wc_dmatrace(wc, WC_DT_LINK, slot, cb_bus, nextcb, curcb,
				    ctrl);
		}
	}
	wc->ring_head++;
	wc->ring_submitted++;
}

static void wc_ring_append_locked(struct wildcat_device *wc, u32 len, u32 tbus,
				  enum wc_job_type type, u64 sequence)
{
	wc_ring_append_ctrl_locked(wc, len, tbus, type, sequence, 0);
}

/*
 * Append the asynchronous swap's display-select FILL as a HELD BOUNDARY: the
 * control block is built but deliberately NOT linked from its predecessor and
 * the engine is not touched, so the chain executes up to the predecessor and
 * parks.  wc_ring_release_held() -- from the VRT interrupt once everything
 * before the boundary has retired, or forced -- writes NEXTCB and GO, which is
 * the reaper's own proven parked-chain restart.  Everything appended after
 * this links normally and therefore executes after the flip.
 */
static void wc_ring_append_hold_locked(struct wildcat_device *wc, u32 len,
				       u64 sequence, bool flushed, u32 tbus)
{
	unsigned int slot = wc->ring_head & WC_RING_MASK;
	struct wc_job *job = &wc->ring_job[slot];
	u32 *cb = (u32 *)&wc->cbring[slot * WC_CB_WORDS];
	u32 cb_bus = (u32)wc->cbring_bus + slot * WC_CB_BYTES;

	WC_ENGINE_ASSERT(wc);
	*job = (struct wc_job) {
		.type = WC_JOB_SCANOUT,
		.sequence = 0,
	};
	cb[0] = 0;
	cb[1] = cpu_to_le32((u32)wc->slot_bus[slot]);
	cb[2] = cpu_to_le32((len & WC_CB_COUNT_MASK) | WC_CB_INT_EN);
	cb[3] = 0;
	cb[4] = 0;
	cb[5] = 0;
	cb[6] = cpu_to_le32(tbus);
	cb[7] = 0;
	wmb();

	wc->ring_held = true;
	wc->ring_held_cb = cb_bus;
	wc->ring_held_pos = wc->ring_head;
	wc->ring_held_fresh = wc->ring_head == wc->ring_tail;
	wc->ring_held_seq = sequence;
	/* Only a flushed hold may be released; see the field's comment.  The
	 * drained arms hold AFTER their finish pair ran, so they hold flushed;
	 * the worker triplet holds unflushed and its worker sets it. */
	wc->ring_held_flushed = flushed;
	wc->ring_held_at = ktime_get();
	wc_dmatrace(wc, WC_DT_HOLD, slot, cb_bus, wc->ring_held_fresh, len,
		    flushed);
	wc->ring_head++;
	wc->ring_submitted++;
}

void wc_ring_drain(struct wildcat_device *wc);	/* defined below */
static int wc_3d_render_finish_locked(struct wildcat_device *wc);

/*
 * The worker half of swap_queue=3; see the ring_held_flushed comment in
 * wildcat_kms.h and docs/12-buffers-and-presentation.md section 12.4.4.
 * Phase 1 polls WITHOUT
 * dma_mutex -- producers must stay free to append (they park behind the
 * boundary) -- until the engine retires the frame and quiesces on its own:
 * ring at the boundary, DMA parked, WC_STATUS_DONE, GRFSTAT input FIFO
 * empty.  That state is STABLE once reached (appends never start a held
 * chain, and no release path accepts an unflushed hold), so phase 2 takes
 * dma_mutex briefly and runs the dedicated finish pair in exactly the sync
 * path's proven idle context, then marks the hold flushed for the VRT
 * release.
 */
static void wc_swap_flush_worker(struct work_struct *work)
{
	struct wildcat_device *wc =
		container_of(work, struct wildcat_device, swap_flush_work);
	unsigned long flags;
	unsigned int i;
	bool quiesced = false;

	for (i = 0; i < 5000; i++) {
		if (!READ_ONCE(wc->ring_held) ||
		    READ_ONCE(wc->ring_held_flushed) ||
		    wc_engine_is_wedged(wc) || READ_ONCE(wc->dma_stopping))
			return;
		spin_lock_irqsave(&wc->irq_lock, flags);
		wc_ring_reap(wc);
		quiesced = wc->ring_tail == wc->ring_held_pos &&
			   !readl(wc->regs + WC_DMA_NEXTCB) &&
			   !(readl(wc->regs + WC_DMA_CTRL) & WC_DMA_BUSY) &&
			   (readl(wc->regs + WC_STATUS) & WC_STATUS_DONE) &&
			   (readl(wc->regs + WC_PY_GRFSTAT) &
			    WC_GRFSTAT_IN_MASK) == WC_GRFSTAT_IN_EMPTY &&
			   (readl(wc->regs + WC_TC_STAT) & WC_TC_STAT_IDLE);
		spin_unlock_irqrestore(&wc->irq_lock, flags);
		if (quiesced)
			break;
		usleep_range(100, 200);
	}
	if (!quiesced) {
		/* Leave the hold UNFLUSHED: it can never release, and the
		 * next drain times out LOUDLY instead of flipping a frame
		 * with dirty span caches. */
		wc->swap_worker_gaveup++;
		drm_warn(&wc->drm,
			 "swap flush worker: engine never quiesced at the boundary\n");
		return;
	}

	mutex_lock(&wc->dma_mutex);
	if (READ_ONCE(wc->ring_held) && !wc->ring_held_flushed &&
	    wc->ring_tail == wc->ring_held_pos &&
	    !wc_engine_is_wedged(wc) && !READ_ONCE(wc->dma_stopping)) {
		wc_engine_lock(wc);
		wc_write_gsr(wc, wc->gsr_main);
		if (!wc_3d_render_finish_locked(wc)) {
			WRITE_ONCE(wc->ring_held_flushed, true);
			wc->swap_worker_runs++;
		}
	}
	wc_dma_unlock(wc);
}

void wc_swap_flush_work_init(struct wildcat_device *wc)
{
	INIT_WORK(&wc->swap_flush_work, wc_swap_flush_worker);
}

void wc_swap_flush_work_cancel(struct wildcat_device *wc)
{
	cancel_work_sync(&wc->swap_flush_work);
}

/*
 * Before the 3D-to-2D transition, wait until the geometry engine has consumed
 * and finished everything already sent: input FIFO empty, the ladder bit, and
 * Tomcat idle -- the vendor's TCProcessRequestBuffer ladder after DMA has
 * completed (docs/05-2d-engine.md section 5.3.2).  A drained ring says only
 * that the DMA engine pushed its words into the FIFO, and WC_STATUS_DONE only
 * that the Cougar is idle; the Cougar idles between primitives while Tomcat is
 * still transforming a frame's last batch.
 *
 * Without this, the transition's PassThrough packet entered the FIFO behind
 * up to 135 words of an unfinished frame and both Tomcats stopped in REQ error,
 * each with the same word as LAST_VAL_HDR and none the driver emits as a
 * header; nothing moved again (docs/05-2d-engine.md section 5.14.3).
 *
 * Spin briefly -- nearly every transition finds the engine already settled --
 * then sleep.  No frame takes two seconds; a geometry engine that has not
 * drained by then has stopped, and that is a wedge.
 */
#define WC_SETTLE_SPINS		64
#define WC_SETTLE_MS		2000
static int wc_3d_settle_locked(struct wildcat_device *wc)
{
	ktime_t start = 0, deadline = 0;
	unsigned int spin;

	for (spin = 0; ; spin++) {
		u32 grf;

		if (wc_engine_is_wedged(wc))
			return -EIO;
		grf = readl(wc->regs + WC_PY_GRFSTAT);
		if ((grf & WC_GRFSTAT_IN_MASK) == WC_GRFSTAT_IN_EMPTY &&
		    (grf & WC_GRFSTAT_LADDER) &&
		    (readl(wc->regs + WC_TC_STAT) & WC_TC_STAT_IDLE))
			break;
		if (!spin) {
			start = ktime_get();
			deadline = ktime_add_ms(start, WC_SETTLE_MS);
		}
		if (spin < WC_SETTLE_SPINS) {
			udelay(1);
			continue;
		}
		if (ktime_compare(ktime_get(), deadline) >= 0) {
			wc_stuck_snapshot(wc, 4, "3D-to-2D settle timeout");
			wc_engine_wedge(wc, "3D-to-2D settle timeout");
			return -ETIMEDOUT;
		}
		usleep_range(50, 100);
	}
	if (spin) {
		s64 ns = ktime_to_ns(ktime_sub(ktime_get(), start));

		wc->settle_count++;
		wc->settle_ns += ns;
		wc->settle_max_us = max_t(u32, wc->settle_max_us,
					  div_s64(ns, 1000));
	}
	return 0;
}

/* Load the vendor 2D machine state through the direct JFB FIFO.  Caller holds
 * the engine and has drained any ring jobs; the 3D-to-2D caller has also
 * settled the geometry engine.  at_probe only names the wedge reason. */
static int wc_load_2d_machine_locked(struct wildcat_device *wc, bool at_probe)
{
	const char *idle = at_probe ? "probe 2D pre-load idle timeout" :
				      "3D-to-2D pre-restore idle timeout";
	const char *done = at_probe ? "probe 2D machine-state timeout" :
				      "3D-to-2D machine-state timeout";

	WC_ENGINE_ASSERT(wc);
	if (!wc_rop_wait(wc->regs)) {
		wc_stuck_snapshot(wc, 1, idle);
		wc_engine_wedge(wc, idle);
		return -ETIMEDOUT;
	}
	wc_write_gsr(wc, wc->gsr_main);
	wc_2d_machine_state_jfb(wc->regs);
	if (!wc_rop_wait(wc->regs)) {
		wc_stuck_snapshot(wc, 2, done);
		wc_engine_wedge(wc, done);
		return -ETIMEDOUT;
	}
	wc->context3d.machine_3d = false;
	return 0;
}

/* Caller holds dma_mutex and has drained any ring jobs.  RHEL3 emits this
 * transition through the direct JFB FIFO, not inside an image-write DMA
 * payload.  Repeating it on every ordinary 2D command is unnecessary and can
 * reach the geometry-only state before microcode is resident, so gate it on a
 * fragment operation having actually selected 3D state. */
static int wc_restore_2d_machine_locked(struct wildcat_device *wc)
{
	int ret;

	WC_ENGINE_ASSERT(wc);
	if (!wc->context3d.machine_3d)
		return 0;
	ret = wc_3d_settle_locked(wc);
	if (ret)
		return ret;
	return wc_load_2d_machine_locked(wc, false);
}

/*
 * Load the vendor 2D machine state once at probe, after the forwarder is
 * resident and wc_dma_warmup() has absorbed the post-load drop window.
 *
 * The image-write packet carries only its destination x/y.  Window origin,
 * desktop clip, mask control and plane-set mode are whatever was loaded last,
 * and the only other producer of that state, wc_restore_2d_machine_locked(),
 * runs only on a 3D-to-2D transition.  A boot that never started a GL client
 * therefore drew the console on the boot firmware's leftover state: on a cold
 * boot through OpenBoot, every image-write landed 64 rows low in the odd
 * pixel columns while the even ones were exact, and a module reload kept it
 * so -- the state lives in the card.  This is the same 24-word packet
 * (docs/05-2d-engine.md section 5.14.2).  No 3D work can precede it, so there
 * is nothing for the 3D settle to wait for.
 */
int wc_dma_establish_2d(struct wildcat_device *wc)
{
	int ret = -EIO;

	mutex_lock(&wc->dma_mutex);
	if (READ_ONCE(wc->dma_stopping) || wc_engine_is_wedged(wc))
		goto out;
	wc_engine_lock(wc);
	wc_ring_drain(wc);
	if (!wc_engine_is_wedged(wc))
		ret = wc_load_2d_machine_locked(wc, true);
out:
	wc_dma_unlock(wc);
	return ret;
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
				     u32 cougar_mask,
				     struct drm_plane_state *state,
				     const struct drm_rect *rect)
{
	struct drm_shadow_plane_state *shadow = to_drm_shadow_plane_state(state);
	struct drm_framebuffer *fb = state->fb;
	int x1 = rect->x1, y1 = rect->y1;
	int dx = x1 - (state->src_x >> 16);
	int dy = y1 - (state->src_y >> 16);
	unsigned int w = drm_rect_width(rect), h = drm_rect_height(rect);
	unsigned int cap_px = (WC_RING_SLOT_BYTES / 4) - WC_IMGWR_OVERHEAD -
			      (cougar_mask ? WC_ROUTE_PREFIX_WORDS : 0);
	const u32 format = fb->format->format;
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
	wc_engine_lock(wc);
	wc_ring_drain(wc);
	if (wc_engine_is_wedged(wc) || wc_restore_2d_machine_locked(wc))
		goto out;
	for (ry = 0; ry < h; ry += rows_per) {
		unsigned int sr = min(rows_per, h - ry), r, slot, i;
		unsigned long flags;
		u32 *b;
		int ret;

		/* 1. reserve a free slot: reap what's done, sleep only if full */
		ret = wc_ring_reserve_locked(wc, &slot);
		if (ret)
			goto out;

		/* 2. build the strip's image-write into the slot bounce (CPU) */
		b = wc->slot_buf[slot];
		i = cougar_mask ? wc_route_prefix(b, cougar_mask) : 0;
		i += wc_image_write_hdr(b + i, dx, dy + ry, w, sr, WC_2D_PLANEMASK);
		for (r = 0; r < sr; r++) {
			const u32 *s = (const u32 *)((const u8 *)
				shadow->data[0].vaddr +
				(size_t)(y1 + ry + r) * fb->pitches[0] +
				(size_t)x1 * 4);

			wc_fb_row_to_dma(b + i, s, w, format);
			i += w;
		}
		b[i++] = cpu_to_le32(WC_CG_ENVELOPE_CLOSE);
		b[i++] = cpu_to_le32(WC_CG_ENVELOPE_CLOSE_TOKEN);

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
	wc_dma_unlock(wc);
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
	ktime_t t0;

	if (!READ_ONCE(wc->ring_held))
		return;
	/*
	 * Somebody is about to sleep until the blanking edge.  Count it: this
	 * wait is invisible to a cycles profile (the task sleeps) and lands in
	 * whatever bucket the CALLER was in -- measured with a game's
	 * first CLEAR of each frame sat here for most of the hold and the time
	 * was booked as "app + state tracker".
	 */
	wc->hold_waiters++;
	t0 = ktime_get();
	while (READ_ONCE(wc->ring_held) && waited < budget_us) {
		if (wc_engine_is_wedged(wc) || READ_ONCE(wc->dma_stopping))
			break;
		usleep_range(100, 300);
		waited += 100;
	}
	/*
	 * Still held: either the edge never reached us (an interrupt-masking
	 * path owns the source, or the CRTC is not scanning out), or the ISR
	 * kept skipping edges because the boundary was NOT READY -- work
	 * before the FILL still executing.  A forced release must respect the
	 * same readiness the ISR does: writing NEXTCB/GO while the engine is
	 * walking the pre-boundary chain overlaps engines, the corruption the
	 * reaper's BUSY guard exists for.  So first wait for readiness (a
	 * healthy engine always gets there), then find the blanking interval
	 * the precise way the synchronous path does, so a forced release is
	 * atomic too and only a poll timeout tears.  If readiness never
	 * comes, the engine is stuck and the caller's drain will wedge it
	 * properly -- releasing blind would only corrupt on the way down.
	 */
	if (READ_ONCE(wc->ring_held) && !wc_engine_is_wedged(wc)) {
		bool ready = false;
		unsigned int r;
		int i;

		for (r = 0; r < 5000 && READ_ONCE(wc->ring_held); r++) {
			spin_lock_irqsave(&wc->irq_lock, flags);
			wc_ring_reap(wc);
			ready = wc->ring_held_flushed &&
				wc->ring_tail == wc->ring_held_pos &&
				!readl(wc->regs + WC_DMA_NEXTCB) &&
				!(readl(wc->regs + WC_DMA_CTRL) & WC_DMA_BUSY) &&
				(readl(wc->regs + WC_STATUS) & WC_STATUS_DONE) &&
				(readl(wc->regs + WC_PY_GRFSTAT) &
				 WC_GRFSTAT_IN_MASK) == WC_GRFSTAT_IN_EMPTY &&
				(readl(wc->regs + WC_TC_STAT) & WC_TC_STAT_IDLE);
			spin_unlock_irqrestore(&wc->irq_lock, flags);
			if (ready || wc_engine_is_wedged(wc))
				break;
			usleep_range(100, 200);
		}
		if (ready) {
			/* Tearing stops mattering at teardown; land the FILL
			 * in the blanking interval only while scanning out. */
			if (!READ_ONCE(wc->dma_stopping))
				for (i = 40000;
				     i && READ_ONCE(wc->ring_held); i--) {
					if (readl(wc->regs + WC_STATUS) &
					    WC_STATUS_VRT_PEND)
						break;
					udelay(1);
				}
			spin_lock_irqsave(&wc->irq_lock, flags);
			if (wc->ring_held && wc->ring_held_flushed &&
			    wc->ring_tail == wc->ring_held_pos &&
			    !readl(wc->regs + WC_DMA_NEXTCB) &&
			    !(readl(wc->regs + WC_DMA_CTRL) & WC_DMA_BUSY) &&
			    (readl(wc->regs + WC_STATUS) & WC_STATUS_DONE) &&
			    (readl(wc->regs + WC_PY_GRFSTAT) &
			     WC_GRFSTAT_IN_MASK) == WC_GRFSTAT_IN_EMPTY &&
			    (readl(wc->regs + WC_TC_STAT) & WC_TC_STAT_IDLE))
				wc_ring_release_held(wc, false);
			spin_unlock_irqrestore(&wc->irq_lock, flags);
		}
	}
	wc->hold_wait_ns += ktime_to_ns(ktime_sub(ktime_get(), t0));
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
	if (wc_engine_is_wedged(wc))
		goto unlock;
	wc->vrt_period_ns = period_ns;
	wc->vrt_last = 0;
	wc->swap_vrt_armed = true;
	wc->subsys_stormed = false;	/* a deliberate re-arm clears the latch */
	if (!wc->vblank_polling && !wc->texcopy_irq_masked) {
		if (wc_vblank_read(wc, WC_STATUS, &csr) ||
		    wc_vblank_write(wc, WC_STATUS,
			(csr & WC_STATUS_KEEP) | WC_STATUS_VRT_EN |
			WC_STATUS_VRT_PEND) ||
		    wc_vblank_write(wc, WC_INTR_STATUS, wc_intr_enable_mask(wc)))
			goto fault;
	} else if (wc->texcopy_irq_masked)
		wc->texcopy_vblank_update = true;
unlock:
	spin_unlock_irqrestore(&wc->irq_lock, flags);
	return;
fault:
	spin_unlock_irqrestore(&wc->irq_lock, flags);
	wc_engine_wedge(wc, "guarded VRT arm");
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
	if (wc_engine_is_wedged(wc))
		goto unlock;
	if (!wc->vblank_polling && !wc->texcopy_irq_masked &&
	    !wc->vblank_irq_enabled &&
	    READ_ONCE(wc->irq_requested)) {
		if (wc_vblank_read(wc, WC_STATUS, &csr) ||
		    wc_vblank_write(wc, WC_STATUS,
			(csr & (WC_STATUS_KEEP & ~WC_STATUS_VRT_EN)) |
			WC_STATUS_VRT_PEND) ||
		    wc_vblank_write(wc, WC_INTR_STATUS, wc_intr_enable_mask(wc)))
			goto fault;
	} else if (wc->texcopy_irq_masked)
		wc->texcopy_vblank_update = true;
unlock:
	spin_unlock_irqrestore(&wc->irq_lock, flags);
	return;
fault:
	spin_unlock_irqrestore(&wc->irq_lock, flags);
	wc_engine_wedge(wc, "guarded VRT disarm");
}

/*
 * Lift the copy-time deferral of the routed Cougar IRQ and apply the VRT demand
 * that changed meanwhile.  Caller holds irq_lock and knows no copy can still be
 * executing.  Returns -EIO if the guarded Cougar read failed: the wedge is then
 * latched (*newly_wedged says whether by this call), and the caller must drop
 * irq_lock and call wc_engine_wedge_finish().
 */
static int wc_texcopy_irq_unmask_locked(struct wildcat_device *wc,
					bool *newly_wedged)
{
	*newly_wedged = false;
	if (wc->texcopy_irq_masked)
		wc->texcopy_masked_ns += ktime_to_ns(ktime_sub(ktime_get(),
						     wc->texcopy_masked_at));
	wc->texcopy_irq_masked = false;
	if (!wc_engine_is_wedged(wc)) {
		if (wc->texcopy_vblank_update && !wc->vblank_polling) {
			u32 csr;

#ifdef SPARC64_HAVE_GUARDED_MMIO
			if (sparc64_readl_guarded(wc->regs + WC_STATUS, &csr)) {
				*newly_wedged = atomic_cmpxchg(&wc->engine_wedged,
							       0, 1) == 0;
				wc->texcopy_vblank_update = false;
				return -EIO;
			}
#else
			csr = readl(wc->regs + WC_STATUS);
#endif
			csr &= WC_STATUS_KEEP & ~WC_STATUS_VRT_EN;
			if (wc->vblank_irq_enabled || wc->swap_vrt_armed)
				csr |= WC_STATUS_VRT_EN;
			writel(csr | WC_STATUS_VRT_PEND, wc->regs + WC_STATUS);
		}
		wc_intr_rearm(wc);
	}
	wc->texcopy_vblank_update = false;
	return 0;
}

/*
 * Retire every queued ring texture copy with the one completion primitive that
 * is proved to drain through the broadcast pipe: the ordered flush/read render
 * finish (docs/12-buffers-and-presentation.md section 12.4.4).  It runs against
 * the drained ring -- DMA idle, the Cougars possibly still copying -- which is
 * the context the synchronous copy has always run it in.  No Cougar register
 * may be read before it returns, so this is where the routed IRQ comes back.
 *
 * Everything submitted before it is render-finished, so it publishes that too;
 * that is what lets a FRAME behind a queued copy return without draining.
 *
 * Caller holds dma_mutex and has drained the ring.
 */
static void wc_texcopy_witness_locked(struct wildcat_device *wc)
{
	unsigned long flags;
	bool newly_wedged;
	u64 seq;
	int ret;

	lockdep_assert_held(&wc->dma_mutex);
	WC_ENGINE_ASSERT(wc);
	if (!READ_ONCE(wc->texcopy_ring_queued))
		return;
	seq = wc->submit_seq_next;
	ret = -EIO;
	if (!wc_engine_is_wedged(wc)) {
		wc_write_gsr(wc, wc->gsr_main);
		ret = wc_3d_render_finish_locked(wc);
	}
	if (ret == -EBUSY) {
		/* The DMA engine was not idle after all, so nothing ran and the
		 * copy may still be executing: stay deferred and try again. */
		if (!READ_ONCE(wc->dma_stopping))
			queue_work(system_unbound_wq,
				   &wc->texcopy_witness_work);
		return;
	}
	spin_lock_irqsave(&wc->irq_lock, flags);
	wc->texcopy_ring_queued = 0;
	wc->texcopy_ring_witnessed++;
	if (!ret) {
		if (seq > wc->submit_seq_render_done)
			WRITE_ONCE(wc->submit_seq_render_done, seq);
		if (seq > READ_ONCE(wc->submit_seq_dma_done))
			WRITE_ONCE(wc->submit_seq_dma_done, seq);
	}
	if (wc_texcopy_irq_unmask_locked(wc, &newly_wedged)) {
		spin_unlock_irqrestore(&wc->irq_lock, flags);
		wc_engine_wedge_finish(wc, "deferred Cougar vblank update",
				       newly_wedged);
		return;
	}
	spin_unlock_irqrestore(&wc->irq_lock, flags);
	wake_up_all(&wc->submit_wq);
}

/*
 * The bound on the deferral when no producer drains soon.  Waits mutex-free
 * first, reading only DMA registers, so producers keep appending while the copy
 * runs; then drains under dma_mutex, which witnesses.
 *
 * An idle ring means nobody else is coming: witness at once, so a compositor
 * waiting for a vblank event is not left waiting.  A ring that stays busy
 * means producers are active, and the next drain among them -- a compositor
 * swaps every frame -- witnesses for free; taking dma_mutex early then only
 * queues this worker behind that drain and every producer behind this one.
 * So a busy ring is given texcopy_witness_us first.
 */
static unsigned int param_texcopy_witness_us = 20000;
module_param_named(texcopy_witness_us, param_texcopy_witness_us, uint, 0644);
MODULE_PARM_DESC(texcopy_witness_us,
	"how long the copy witness worker leaves a busy ring to its producers before draining it itself (default 20000)");

static void wc_texcopy_witness_worker(struct work_struct *work)
{
	struct wildcat_device *wc =
		container_of(work, struct wildcat_device, texcopy_witness_work);
	ktime_t deadline = ktime_add_us(ktime_get(),
					READ_ONCE(param_texcopy_witness_us));
	unsigned long flags;
	bool idle;

	for (;;) {
		if (!READ_ONCE(wc->texcopy_ring_queued) ||
		    wc_engine_is_wedged(wc) || READ_ONCE(wc->dma_stopping))
			return;
		spin_lock_irqsave(&wc->irq_lock, flags);
		wc_ring_reap(wc);
		idle = wc->ring_head == wc->ring_tail &&
		       !(readl(wc->regs + WC_DMA_CTRL) & WC_DMA_BUSY) &&
		       !readl(wc->regs + WC_DMA_NEXTCB);
		spin_unlock_irqrestore(&wc->irq_lock, flags);
		if (idle || ktime_after(ktime_get(), deadline))
			break;
		usleep_range(200, 400);
	}
	mutex_lock(&wc->dma_mutex);
	if (READ_ONCE(wc->texcopy_ring_queued) && !wc_engine_is_wedged(wc) &&
	    !READ_ONCE(wc->dma_stopping)) {
		wc->texcopy_ring_by_worker++;
		wc_engine_lock(wc);
		wc_ring_drain(wc);
	}
	wc_dma_unlock(wc);
}

void wc_texcopy_witness_init(struct wildcat_device *wc)
{
	INIT_WORK(&wc->texcopy_witness_work, wc_texcopy_witness_worker);
}

void wc_texcopy_witness_cancel(struct wildcat_device *wc)
{
	cancel_work_sync(&wc->texcopy_witness_work);
}

/* A drain for callers that do not hold dma_mutex (the display pipe): the
 * witness a queued copy may need takes the dedicated finish CBs. */
void wc_ring_drain_unlocked(struct wildcat_device *wc)
{
	mutex_lock(&wc->dma_mutex);
	wc_engine_lock(wc);
	wc_ring_drain(wc);
	wc_dma_unlock(wc);
}

void wc_ring_drain(struct wildcat_device *wc)
{
	unsigned long flags;
	ktime_t deadline;
	bool idle = false;
	int spin;

	WC_ENGINE_ASSERT(wc);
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
	 * Hardware-hit while bringing up textures: a wedge turned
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
	 * Stage one: wait for the ring.  Spin first, then sleep on the reaper --
	 * docs/06-dma-and-memory.md section 6.7.5 has the measurements for both
	 * halves and why neither one alone is right.
	 *
	 * The ladder is short on purpose.  The engine is usually within a few
	 * tens of microseconds of done by the time anything drains it, so the
	 * 640 us below covers the whole wait in all but about one drain in ten
	 * thousand; sleeping on the first poll instead makes every drain pay a
	 * wakeup, which the arms that drain many times per frame feel directly.
	 * Past the ladder the wait is long by definition, and then spending a
	 * core to watch an engine that sets the frame rate anyway is what turns
	 * a slow composite into an unusable machine.
	 *
	 * DO NOT put msleep(1) in the tail.  It was here once, and at
	 * CONFIG_HZ=100 msleep(1) is a TEN MILLISECOND minimum -- longer than
	 * the entire frame this drain is waiting for.  ring_wq is woken by the
	 * IRQ reaper on every retired descriptor (every ring CB carries
	 * WC_CB_INT_EN), and wait_event_hrtimeout's fallback bounds a missed
	 * interrupt at 1 ms without rounding up to a jiffy.  The deadline is
	 * real wall time, not an iteration count, so the timeout means what it
	 * says.
	 *
	 * Capture the tail under irq_lock and test it again inside wait_event so
	 * a completion between unlocking and sleeping cannot be lost.  An empty
	 * ring alone is not sufficient: BUSY and NEXTCB must also be clear.
	 */
	deadline = ktime_add_ms(ktime_get(), 500);
	for (spin = 1; ; spin++) {
		ktime_t now, remaining, wait_start;
		u32 ctrl, nextcb, tail;
		int ret;

		spin_lock_irqsave(&wc->irq_lock, flags);
		/* Never read a wedged engine's registers -- see above. */
		if (wc_engine_is_wedged(wc)) {
			spin_unlock_irqrestore(&wc->irq_lock, flags);
			return;
		}
		wc_ring_reap(wc);
		ctrl = readl(wc->regs + WC_DMA_CTRL);
		nextcb = readl(wc->regs + WC_DMA_NEXTCB);
		tail = wc->ring_tail;
		idle = wc->ring_head == wc->ring_tail &&
		       !(ctrl & WC_DMA_BUSY) && !nextcb;
		spin_unlock_irqrestore(&wc->irq_lock, flags);
		if (idle)
			break;
		now = ktime_get();
		if (ktime_compare(now, deadline) >= 0)
			break;
		if (spin < WC_DRAIN_SPINS) {
			/* Counted, because that is the difference between "the
			 * hardware is slow" and "we slept". */
			wc->drain_spins++;
			udelay(10);		/* ~640 us of cheap polling */
			continue;
		}
		remaining = ktime_sub(deadline, now);
		wc->drain_sleeps++;
		wait_start = ktime_get();
		ret = wait_event_hrtimeout(wc->ring_wq,
			READ_ONCE(wc->ring_tail) != tail ||
			wc_engine_is_wedged(wc),
			min_t(ktime_t, remaining, ms_to_ktime(1)));
		wc->drain_wait_ns += ktime_to_ns(ktime_sub(ktime_get(), wait_start));
		if (ret == -ETIME)
			wc->drain_poll_timeouts++;
	}
	if (!idle) {
		u32 next = readl(wc->regs + WC_DMA_NEXTCB);
		u32 cur = readl(wc->regs + WC_DMA_CURCB);

		drm_warn(&wc->drm,
			 "ring drain timeout in %pS: %u in-flight, ctrl %08x next %08x cur %08x%s\n",
			 __builtin_return_address(0),
			 (u32)(wc->ring_head - wc->ring_tail),
			 readl(wc->regs + WC_DMA_CTRL), next, cur,
			 next && next == cur ? "  (NEXTCB == CURCB)" : "");
		/* Both wedges seen so far reported NEXTCB == CURCB, and the only
		 * thing that writes NEXTCB behind the engine's back is a restart
		 * kick.  Say whether one had fired, from where, and how long ago:
		 * that is what decides whether the kick is the cause or a
		 * bystander. */
		drm_warn(&wc->drm,
			 "  restarts %u (producer %u, reaper %u); last wrote NEXTCB %08x for slot %u, %lld ms ago\n",
			 wc->ring_restarts, wc->ring_restart_producer,
			 wc->ring_restart_reaper, wc->ring_restart_addr,
			 wc->ring_restart_slot,
			 wc->ring_restart_at ?
				ktime_to_ms(ktime_sub(ktime_get(),
						      wc->ring_restart_at)) : -1);
		if (!READ_ONCE(wc->dma_stopping)) {
			wc_stuck_snapshot(wc, 3, "ring drain timeout");
			wc_engine_wedge(wc, "ring drain timeout");
		}
		return;
	}
	/*
	 * A ring texture copy may still be executing, and the poll below reads
	 * the Cougar.  Witness it first; if the witness could not run, return
	 * without reading -- its retry is queued.
	 */
	if (READ_ONCE(wc->texcopy_ring_queued)) {
		wc_texcopy_witness_locked(wc);
		if (READ_ONCE(wc->texcopy_ring_queued) || wc_engine_is_wedged(wc))
			return;
	}
	/*
	 * Stage two: a drained ring is not a finished frame.  Source DMA retires
	 * long before a large composite leaves the fragment pipeline, so this is
	 * the wc_rop_wait() every caller used to get here at the end -- and on a
	 * fill-bound frame it is where nearly all of the drain's time sits, one
	 * udelay(1) + MMIO read per microsecond for the whole fill.
	 *
	 * DONE carries no enabled completion interrupt in this driver, so there
	 * is nothing to sleep on and it has to be polled; spin the first
	 * WC_ROP_SPINS microseconds, which covers an ordinary 2D op outright,
	 * then sleep between polls.  docs/06-dma-and-memory.md section 6.7.5.
	 *
	 * Do NOT wedge when it runs out.  wc_rop_wait() returned a failure its
	 * callers ignored, its real budget was ~1e6 * (udelay(1) + an MMIO
		 * read), and a wedge on this board requires a board reset
		 * (docs/06-dma-and-memory.md section 6.7.6).  Keep that tolerant
	 * boundary; just say so, loudly enough that the gate refuses to quote a
	 * timing measured across one.
	 */
	deadline = ktime_add_ms(ktime_get(), 2000);
	for (spin = 1; ; spin++) {
		ktime_t wait_start;

		/* Re-tested every iteration, not just after the sleep: another
		 * thread can wedge the engine while this one polls, and the
		 * read below is exactly the MMIO that then panics. */
		if (wc_engine_is_wedged(wc))
			return;
		if (readl(wc->regs + WC_STATUS) & WC_STATUS_DONE)
			break;
		if (spin < WC_ROP_SPINS) {
			wc->drain_idle_spins++;
			udelay(1);
			continue;
		}
		if (ktime_compare(ktime_get(), deadline) >= 0) {
			wc->drain_idle_timeouts++;
			drm_err_ratelimited(&wc->drm,
				"2D engine still busy 2 s after the ring drained (status %08x); proceeding, as the register poll did\n",
				readl(wc->regs + WC_STATUS));
			return;
		}
		wc->drain_idle_sleeps++;
		wait_start = ktime_get();
		usleep_range(100, 300);
		wc->drain_idle_ns += ktime_to_ns(ktime_sub(ktime_get(), wait_start));
	}
}

/* SYNCHRONOUS DMA scanout (dma_ring=0): upload the damaged rect to IMAGE0 as
 * DMA'd image-write command(s), one strip at a time, waiting for each strip's
 * completion before starting the next. The engine is drained (wc_rop_wait)
 * before and between strips. This is the ring path — CLEAN for isolated
 * single-strip updates but it intermittently STALLS the engine on rapid
 * multi-strip flushes (that is what the ring below fixes). Kept for A/B. */
static void wc_flush_rect32_dma_sync(struct wildcat_device *wc,
				     u32 cougar_mask,
				     struct drm_plane_state *state,
				     const struct drm_rect *rect)
{
	struct drm_shadow_plane_state *shadow = to_drm_shadow_plane_state(state);
	struct drm_framebuffer *fb = state->fb;
	int x1 = rect->x1, y1 = rect->y1;
	int dx = x1 - (state->src_x >> 16);
	int dy = y1 - (state->src_y >> 16);
	unsigned int w = drm_rect_width(rect), h = drm_rect_height(rect);
	/* One image-write stays under the vendor's per-command cap, as in
	 * wc_2d_upload(); the bounce alone would allow five times that. */
	unsigned int cap_px = min_t(unsigned int, WC_IMGWR_MAX_WORDS,
				    WC_DMABUF_SIZE / 4) - WC_IMGWR_OVERHEAD -
			      (cougar_mask ? WC_ROUTE_PREFIX_WORDS : 0);
	const u32 format = fb->format->format;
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
	wc_engine_lock(wc);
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
		unsigned int sr = min(rows_per, h - ry), r;
		u32 *b = wc->dmabuf;
		unsigned int i = 0;
		int ret;

		if (cougar_mask)
			i = wc_route_prefix(b, cougar_mask);
		i += wc_image_write_hdr(b + i, dx, dy + ry, w, sr, WC_2D_PLANEMASK);
		for (r = 0; r < sr; r++) {
			const u32 *s = (const u32 *)((const u8 *)
				shadow->data[0].vaddr +
				(size_t)(y1 + ry + r) * fb->pitches[0] +
				(size_t)x1 * 4);

			wc_fb_row_to_dma(b + i, s, w, format);
			i += w;
		}
		b[i++] = cpu_to_le32(WC_CG_ENVELOPE_CLOSE);
		b[i++] = cpu_to_le32(WC_CG_ENVELOPE_CLOSE_TOKEN);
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
	wc_dma_unlock(wc);
}

/* DMA scanout entry (forward-declared before wildcat_flush_rect): the chained
 * ring (default) or the synchronous per-strip path (dma_ring=0, for A/B). */
/* `cougar_mask` 0: no routing of its own (one pipe).  Else the Cougars of one
 * dual-head pipe, routed by wc_route_prefix() before every strip. */
void wc_flush_rect32_dma(struct wildcat_device *wc, u32 cougar_mask,
				struct drm_plane_state *state,
				const struct drm_rect *rect)
{
	if (param_dma_ring && wc->ring_ok)
		wc_flush_rect32_dma_ring(wc, cougar_mask, state, rect);
	else
		wc_flush_rect32_dma_sync(wc, cougar_mask, state, rect);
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
int wc_2d_op(struct wildcat_device *wc, struct drm_file *submit_file,
	     bool is_copy,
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
	wc_engine_lock(wc);
	/* Legacy SUBMIT_CLEAR always writes IMAGE0.  A private pbuffer has no
	 * legacy clear arm, and a hidden lease owns IMAGE1.  Check before
	 * touching an owner's fast-clear tag; see
	 * docs/12-buffers-and-presentation.md section 12.10.5. */
	ret = wc_3d_select_shared_locked(wc);
	if (ret)
		goto out;
	if (submit_file &&
	    (wc->context3d.target.explicit_base ||
	     wc->context3d.hidden_draw_count ||
	     (wc->context3d.double_buffer_owner &&
	      wc->context3d.double_buffer_owner != submit_file))) {
		ret = -EBUSY;
		goto out;
	}
	/*
	 * Fast clear: this consumer can expose the colour planes to a reader that does
	 * NOT resolve a tag (the CPU BAR0 aperture), or it changes the target the
	 * tag belongs to.  Materialize first.
	 */
	wc_3d_fastclear_retire_locked(wc);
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
		wc_copy_jfb(wc->regs, sx, sy, dx, dy, w, h, WC_2D_PLANEMASK);
	else
		wc_fill_jfb(wc->regs, dx, dy, w, h, rlow_color,
			    WC_ROP_COPY, WC_2D_PLANEMASK);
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
	wc_dma_unlock(wc);
	return ret;
}

/* ---- bounded four-sample silicon gate ---------------------------------- */

static int wc_3d_render_finish_locked(struct wildcat_device *wc);

/*
 * This is deliberately a lab instrument, not production MSAA state.  The
 * complete RHEL3 producer/consumer chain is recorded in
 * docs/10-fragment-pipeline.md section 10.15.  Its first
 * hardware question is whether the fixed multisample store, four link banks
 * and scanout resolver work on this XVR-1200.  Keep the experiment behind
 * msaa_probe=1 and a named debugfs read until that question and cleanup are
 * both answered.
 *
 * At 1024x768, IMAGE1 is a 3 MiB descriptor-backed region and is unused while
 * the production display target is single-buffered on IMAGE0.  Four-sample
 * storage for exactly 32 drawable rows is 86 16-KiB tiles per Cougar, or
 * 2.6875 MiB globally, so it fits entirely inside IMAGE1.  That gives the
 * hardware its required per-Cougar tiled address while also giving the oracle
 * one CPU-visible raw view.  No other mode or buffering state is admitted.
 */
#define WC_MSAA_PROBE_WIDTH	1024u
#define WC_MSAA_PROBE_HEIGHT	32u
#define WC_MSAA_PROBE_SAMPLES	4u
#define WC_MSAA_TILE_BYTES	WC3D_MSAA_TILE_BYTES
#define WC_MSAA_TILE_WORDS	2096u
#define WC_MSAA_LINK_FIXED	0x00f00000u
#define WC_MSAA_LINK_ROUTE	0x010f01ffu
#define WC_MSAA_MODE_4X		WC3D_MSAA_MODE_4X
#define WC_MSAA_MODE_DISABLED	WC3D_MSAA_MODE_DISABLED
#define WC_MSAA_COLOR_ROUTE	WC3D_MSAA_COLOR_ROUTE
#define WC_MSAA_ALPHA_ROUTE	WC3D_MSAA_ALPHA_ROUTE
#define WC_MSAA_CLEANUP_TAG	0x8000004du
#define WC_MSAA_CLEANUP_MODE	0x02000208u
#define WC_MSAA_PANEL_LEFT	BIT(0)
#define WC_MSAA_PANEL_RIGHT	BIT(1)
#define WC_MSAA_CLIENT_WORDS	256u

static const u32 wc_msaa_link_reg[4] = {
	WC_CG_MSLINK0, WC_CG_MSLINK1, WC_CG_MSLINK2, WC_CG_MSLINK3,
};

/* Exact CGJitterOffset8Table@00048400. */
static const u32 wc_msaa_jitter8_packet[134] = {
	WC_CG_PACKET_HEADER(133), WC_CG_ENVELOPE_OPEN_TOKEN, WC_CG_ENVELOPE_OPEN, (WC_CG_OPCODE(WC_CG_OP_LOAD_JITTER_OFFSET_TABLE) | 0x20000u),
	0x53fbb11fu, 0x997d37d5u, 0x53fbb11fu, 0x997d37d5u,
	0x53fbb11fu, 0x997d37d5u, 0x53fbb11fu, 0x997d37d5u,
	0x53fbb11fu, 0x997d37d5u, 0x53fbb11fu, 0x997d37d5u,
	0x53fbb11fu, 0x997d37d5u, 0x53fbb11fu, 0x997d37d5u,
	0x53fbb11fu, 0x997d37d5u, 0x53fbb11fu, 0x997d37d5u,
	0x53fbb11fu, 0x997d37d5u, 0x53fbb11fu, 0x997d37d5u,
	0x53fbb11fu, 0x997d37d5u, 0x53fbb11fu, 0x997d37d5u,
	0x53fbb11fu, 0x997d37d5u, 0x53fbb11fu, 0x997d37d5u,
	0x53fbb11fu, 0x997d37d5u, 0x53fbb11fu, 0x997d37d5u,
	0x53fbb11fu, 0x997d37d5u, 0x53fbb11fu, 0x997d37d5u,
	0x53fbb11fu, 0x997d37d5u, 0x53fbb11fu, 0x997d37d5u,
	0x53fbb11fu, 0x997d37d5u, 0x53fbb11fu, 0x997d37d5u,
	0x53fbb11fu, 0x997d37d5u, 0x53fbb11fu, 0x997d37d5u,
	0x53fbb11fu, 0x997d37d5u, 0x53fbb11fu, 0x997d37d5u,
	0x53fbb11fu, 0x997d37d5u, 0x53fbb11fu, 0x997d37d5u,
	0x53fbb11fu, 0x997d37d5u, 0x53fbb11fu, 0x997d37d5u,
	0x53fbb11fu, 0x997d37d5u, 0x53fbb11fu, 0x997d37d5u,
	0x53fbb11fu, 0x997d37d5u, 0x53fbb11fu, 0x997d37d5u,
	0x53fbb11fu, 0x997d37d5u, 0x53fbb11fu, 0x997d37d5u,
	0x53fbb11fu, 0x997d37d5u, 0x53fbb11fu, 0x997d37d5u,
	0x53fbb11fu, 0x997d37d5u, 0x53fbb11fu, 0x997d37d5u,
	0x53fbb11fu, 0x997d37d5u, 0x53fbb11fu, 0x997d37d5u,
	0x53fbb11fu, 0x997d37d5u, 0x53fbb11fu, 0x997d37d5u,
	0x53fbb11fu, 0x997d37d5u, 0x53fbb11fu, 0x997d37d5u,
	0x53fbb11fu, 0x997d37d5u, 0x53fbb11fu, 0x997d37d5u,
	0x53fbb11fu, 0x997d37d5u, 0x53fbb11fu, 0x997d37d5u,
	0x53fbb11fu, 0x997d37d5u, 0x53fbb11fu, 0x997d37d5u,
	0x53fbb11fu, 0x997d37d5u, 0x53fbb11fu, 0x997d37d5u,
	0x53fbb11fu, 0x997d37d5u, 0x53fbb11fu, 0x997d37d5u,
	0x53fbb11fu, 0x997d37d5u, 0x53fbb11fu, 0x997d37d5u,
	0x53fbb11fu, 0x997d37d5u, 0x53fbb11fu, 0x997d37d5u,
	0x53fbb11fu, 0x997d37d5u, 0x53fbb11fu, 0x997d37d5u,
	WC_CG_ENVELOPE_CLOSE, WC_CG_ENVELOPE_CLOSE_TOKEN,
};


/* Exact CGJitterOffset16Table@000481e0. */
static const u32 wc_msaa_jitter16_packet[134] = {
	WC_CG_PACKET_HEADER(133), WC_CG_ENVELOPE_OPEN_TOKEN, WC_CG_ENVELOPE_OPEN, (WC_CG_OPCODE(WC_CG_OP_LOAD_JITTER_OFFSET_TABLE) | 0x20000u),
	0x7d893296u, 0x277f3890u, 0xcb6512e8u, 0x2d72e44fu,
	0xc894973du, 0xde8ae113u, 0xc59228dcu, 0x3f95c29bu,
	0xcc9283d7u, 0x9539ba4cu, 0x98347782u, 0x319f6ec9u,
	0x2bd16dcbu, 0x42e6346cu, 0xe74311b4u, 0xca9d2cdau,
	0x798816e6u, 0xdc2d2373u, 0x21748ad3u, 0xbc4ed789u,
	0xdd2a963fu, 0x1be0c095u, 0x983611bdu, 0x97c84eb3u,
	0x81dbc890u, 0x1eb6877du, 0x963d7c82u, 0xe14b1be4u,
	0xbe1ac495u, 0x21dc8bd3u, 0x22707b26u, 0xbd4f44e9u,
	0x47e9dc22u, 0xc1646a3fu, 0xe74d9dc2u, 0xd28bc894u,
	0xcb9b12b4u, 0x14b1bd4eu, 0x1fe929d7u, 0x643212bcu,
	0x44b8d126u, 0x6b3dce93u, 0xe74719e0u, 0x9ec9d02eu,
	0xc89c4fb5u, 0x25db9232u, 0xb64dec4bu, 0xdb866130u,
	0x8bdb40e2u, 0x46e4cd6du, 0xed18973fu, 0x2ad6d081u,
	0x369c3d63u, 0x10e51beau, 0xe248e913u, 0xd4252f7eu,
	0x227be840u, 0x2fde15b5u, 0x20dc4fb6u, 0x85d9ca63u,
	0x8cd59b32u, 0x8178963fu, 0xbf1f3a94u, 0x95cac061u,
	0xd329e51cu, 0x68329e37u, 0xed4cb246u, 0xb411eb4bu,
	0x752d6c38u, 0x82779b32u, 0xc190e849u, 0xbe1fb746u,
	0xb3122a74u, 0x25dfdc29u, 0x9ac7b512u, 0x43ed9cc8u,
	0x748db114u, 0xdf223a9bu, 0x792694cdu, 0x923b2f70u,
	0xe21d3c96u, 0xc560bb1bu, 0x60394ab0u, 0x6737ed4eu,
	0x1dba60cdu, 0x36938bd4u, 0x40e69a3cu, 0x9dc1c76bu,
	0x4cef69c5u, 0xc760e21au, 0x88d042efu, 0xc5667f29u,
	0xb2481bedu, 0xb4438dd6u, 0x68ce12e8u, 0x45e37f25u,
	0x6acd633bu, 0x45e01ce6u, 0x25d23e6cu, 0x43bb7885u,
	0x73846c3au, 0x7581da8fu, 0x3b9bbe40u, 0x95c5d02eu,
	0x12ba24d4u, 0x4fbf89d1u, 0x4ce1d986u, 0x379fb248u,
	0x7081dd87u, 0xbb48d68eu, 0x8a734db9u, 0x376e9034u,
	0x3c65bb4bu, 0x257c22d2u, 0x6cc6cb6cu, 0x86db41e1u,
	0xbc12eb14u, 0x21dd768bu, 0x22737b24u, 0x6c3d15bau,
	0x9b32bc48u, 0xe11d3667u, 0x1bb9e043u, 0x6e3c6536u,
	0x287de347u, 0xdd82b648u, 0x66332f7eu, 0x782811b5u,
	WC_CG_ENVELOPE_CLOSE, WC_CG_ENVELOPE_CLOSE_TOKEN,
};


/* Exact CGJitterOffset4Table@00048620, including its PassThrough envelope. */
static const u32 wc_msaa_jitter4_packet[134] = {
	WC_CG_PACKET_HEADER(133), WC_CG_ENVELOPE_OPEN_TOKEN, WC_CG_ENVELOPE_OPEN, 0x6a020000u,
	0x38c773adu, 0xd8827e16u, 0x83377dcau, 0x827e07eau,
	0xc857b23eu, 0x7a84cc32u, 0x3962e6bdu, 0x82e86d06u,
	0xc8277fa3u, 0xc729ad52u, 0x8977c33eu, 0x97f87c02u,
	0x8863c41cu, 0x38729ee5u, 0x8c572ad3u, 0x8fe7621bu,
	0x8b64c31cu, 0x688337dcu, 0x388df762u, 0x389e61e5u,
	0x78e79f30u, 0xc79e0951u, 0xd8276fa0u, 0x8cc63a62u,
	0x7a8306fdu, 0x7ac79f32u, 0x488ec710u, 0xd917a15eu,
	0x6ab6dc33u, 0x8c663ae3u, 0x99452cc2u, 0x08d7ae41u,
	0x88743cd2u, 0x872953cfu, 0x588317edu, 0x8d18f751u,
	0x97e96c02u, 0x9d722af4u, 0xa73851cfu, 0x806c17eau,
	0x389dc543u, 0x36da5cb2u, 0xc718ac41u, 0xc7ad3a42u,
	0x7ad7bf31u, 0x1873d7acu, 0x9871e60cu, 0xc79f521bu,
	0x9b47d31cu, 0x3873adf4u, 0x799cd710u, 0x8973c40du,
	0x94c97c13u, 0x6884cd31u, 0x798cc530u, 0xc837b24fu,
	0xb7723bcfu, 0x17a3cb5eu, 0x8347f83fu, 0xc816a15fu,
	0x48e7be31u, 0x28a570cdu, 0x578d3af2u, 0x78c79e11u,
	0x8b453cd1u, 0x8007da4eu, 0xe892064du, 0x7339aef4u,
	0x7c90ea34u, 0x987c16c0u, 0x927f25ebu, 0x8c600bf4u,
	0x37e9b24eu, 0x877dda12u, 0x377e90eau, 0x66aa3dd2u,
	0xa847c32eu, 0x80da5c25u, 0xc709bf40u, 0x69c79f30u,
	0x9cd70953u, 0x79c6be33u, 0x8d6619f3u, 0x946cea33u,
	0xa863e53cu, 0x0873e6bfu, 0x8136ea6fu, 0xc993064du,
	0xa957c13eu, 0xae61e51bu, 0xba73e62du, 0x8b71c50eu,
	0x89354dc2u, 0x8e3960d4u, 0xe8366fb2u, 0x866bdd32u,
	0x93da265fu, 0x9970d40cu, 0xc773ac19u, 0xc65bbc33u,
	0x8e3963f5u, 0x70bc2ae5u, 0x49f7ad20u, 0x37a34bccu,
	0x63adc42bu, 0x8226db4du, 0x37915debu, 0x8b640ce3u,
	0x926d06fbu, 0x79c5bd33u, 0xac1944c3u, 0xb944c32du,
	0xa66cfa23u, 0x36b3eb5fu, 0xe8a2254eu, 0x38a453cdu,
	0x88d5430cu, 0x588d17f0u, 0xc9365ca0u, 0x39adc441u,
	0xa65cea23u, 0xd9366eb0u, 0x876aec03u, 0x8d631bf5u,
	0xaa7e34c2u, 0x845bce23u, 0x588217eeu, 0x74d9b31fu,
	WC_CG_ENVELOPE_CLOSE, WC_CG_ENVELOPE_CLOSE_TOKEN,
};

/* Exact CGJitterShuffleTable@00048a60. */
static const u32 wc_msaa_shuffle[64] = {
	0x78b0d88fu, 0x4f45cff1u, 0x09950e9eu, 0x1690f66au,
	0x3e079b2au, 0xd1728912u, 0x81254802u, 0xec63fea9u,
	0xe6a6e9c9u, 0x18faade0u, 0x3adda265u, 0xd42d3459u,
	0x7f22bfc0u, 0x1d5e42b8u, 0x52548774u, 0x33b5c56du,
	0xaa640500u, 0x601c3167u, 0x267db26bu, 0xbe369c4bu,
	0x2ed3da75u, 0xb6bcc4d0u, 0x49ebf351u, 0xace87e70u,
	0xef5c469au, 0x84af77ffu, 0xfb11cdf7u, 0xd906f0a7u,
	0x868c1e56u, 0xa3bb8380u, 0x19a10a3bu, 0xf51a4038u,
	0xc88a6f4eu, 0xdb98e517u, 0xa83d8820u, 0x94152968u,
	0xb401dceau, 0x5fc669e7u, 0x0cc7a06eu, 0xed7a66a4u,
	0x08b9f2cau, 0x994185d7u, 0x04244a3fu, 0xaea5bd6cu,
	0x033c965au, 0x27f49fe3u, 0xd6ce1071u, 0x500f141bu,
	0xf9e2c139u, 0xcc9161b3u, 0x8e21ba9du, 0x2b5d13d2u,
	0x82b10de4u, 0x550bb7c3u, 0x288d3576u, 0x1fd537f8u,
	0x32927ccbu, 0xe1abfd4du, 0x9743c27bu, 0x62fc4c5bu,
	0x4753938bu, 0x57587344u, 0xeedf302cu, 0x23792fdeu,
};

static inline void wc_msaa_put(__le32 *dst, u32 *index, u32 word)
{
	dst[(*index)++] = cpu_to_le32(word);
}

/* One exact fixed-store tile: four banks, 524 words per bank. */
static u32 wc_msaa_build_store_tile(__le32 *dst, u32 tile)
{
	u32 bank, i, off, index = 0;

	for (bank = 0; bank < 4; bank++) {
		wc_msaa_put(dst, &index, WC_CG_PACKET_HEADER(98));
		wc_msaa_put(dst, &index, WC_CG_WRITE_GRAPHICS_MEMORY);
		for (i = 0; i < 24; i++) {
			u32 address = 0xf0000000u | (tile << 10) |
				      (bank << 8) | (i << 1);

			wc_msaa_put(dst, &index, address);
			wc_msaa_put(dst, &index, 0x0008ffff);
			wc_msaa_put(dst, &index, address | 1u);
			wc_msaa_put(dst, &index, 0x00000000);
		}
		wc_msaa_put(dst, &index, U32_MAX);

		wc_msaa_put(dst, &index, WC_CG_PACKET_HEADER(98));
		wc_msaa_put(dst, &index, WC_CG_WRITE_GRAPHICS_MEMORY);
		for (off = 0x60; off < 0x90; off++) {
			wc_msaa_put(dst, &index, 0xf0000000u | (tile << 10) |
					      (bank << 8) | off);
			wc_msaa_put(dst, &index, 0xffffff00);
		}
		wc_msaa_put(dst, &index, U32_MAX);

		wc_msaa_put(dst, &index, WC_CG_PACKET_HEADER(98));
		wc_msaa_put(dst, &index, WC_CG_WRITE_GRAPHICS_MEMORY);
		for (off = 0x30; off < 0x60; off++) {
			wc_msaa_put(dst, &index, 0xf0000000u | (tile << 10) |
					      (bank << 8) | off);
			wc_msaa_put(dst, &index, 0x00000000);
		}
		wc_msaa_put(dst, &index, U32_MAX);

		wc_msaa_put(dst, &index, WC_CG_PACKET_HEADER(226));
		wc_msaa_put(dst, &index, WC_CG_WRITE_GRAPHICS_MEMORY);
		for (off = 0x90; off < 0x100; off++) {
			wc_msaa_put(dst, &index, 0xf0000000u | (tile << 10) |
					      (bank << 8) | off);
			wc_msaa_put(dst, &index, 0x00000000);
		}
		wc_msaa_put(dst, &index, U32_MAX);
	}
	return index;
}

static int wc_msaa_submit_words_locked(struct wildcat_device *wc,
				       const u32 *words, u32 count)
{
	__le32 *dst = wc->dmabuf;
	u32 i;

	if (count > WC_DMABUF_SIZE / sizeof(*dst))
		return -E2BIG;
	for (i = 0; i < count; i++)
		dst[i] = cpu_to_le32(words[i]);
	return __wc_dma_run_locked(wc, wc->dmabuf_bus,
				  count * sizeof(*dst), WC_TBUS_FIFO, 0);
}

static int wc_msaa_init_store_locked(struct wildcat_device *wc, u32 base_tile,
				     u32 pitch, u32 blocks, u32 samples)
{
	__le32 *dst = wc->dmabuf;
	const u32 *jitter;
	const u32 capacity = WC_DMABUF_SIZE / sizeof(*dst);
	u32 msbase = WC_CG_MSBUF_BASE_TEMPLATE | (pitch << 16) | base_tile;
	u32 tile, i = 0, n, j;
	int ret;

	/* CGInitMSBuffer: open PassThrough, route both, load the paired bases. */
	wc_msaa_put(dst, &i, WC_CG_PACKET_HEADER(4));
	wc_msaa_put(dst, &i, WC_CG_ENVELOPE_OPEN_TOKEN);
	wc_msaa_put(dst, &i, WC_CG_ENVELOPE_OPEN);
	wc_msaa_put(dst, &i, WC_CG_ROUTING_BROADCAST);
	wc_msaa_put(dst, &i, WC_CG_LOAD_ROUTING_ALL);
	wc_msaa_put(dst, &i, WC_CG_PACKET_HEADER(3));
	wc_msaa_put(dst, &i, WC_CG_LOAD_RANGE(0x64, CG_MSBUFRDBASE, CG_MSBUFWRTBASE));
	wc_msaa_put(dst, &i, msbase);
	wc_msaa_put(dst, &i, msbase);

	for (tile = base_tile; tile < base_tile + blocks; tile++) {
		if (capacity - i < WC_MSAA_TILE_WORDS) {
			ret = __wc_dma_run_locked(wc, wc->dmabuf_bus,
						  i * sizeof(*dst), WC_TBUS_FIFO, 0);
			if (ret)
				return ret;
			i = 0;
		}
		n = wc_msaa_build_store_tile(dst + i, tile);
		if (n != WC_MSAA_TILE_WORDS)
			return -EIO;
		i += n;
	}
	if (capacity - i < 69) {
		ret = __wc_dma_run_locked(wc, wc->dmabuf_bus,
						  i * sizeof(*dst), WC_TBUS_FIFO, 0);
		if (ret)
			return ret;
		i = 0;
	}
	/* Exact 64-word shuffle upload, then close the long PassThrough frame. */
	wc_msaa_put(dst, &i, WC_CG_PACKET_HEADER(65));
	wc_msaa_put(dst, &i, 0x6b020000);
	for (j = 0; j < ARRAY_SIZE(wc_msaa_shuffle); j++)
		wc_msaa_put(dst, &i, wc_msaa_shuffle[j]);
	wc_msaa_put(dst, &i, WC_CG_PACKET_HEADER(2));
	wc_msaa_put(dst, &i, WC_CG_ENVELOPE_CLOSE);
	wc_msaa_put(dst, &i, WC_CG_ENVELOPE_CLOSE_TOKEN);
	ret = __wc_dma_run_locked(wc, wc->dmabuf_bus,
					  i * sizeof(*dst), WC_TBUS_FIFO, 0);
	if (ret)
		return ret;

	/* TCProcessRequestBuffer's exact sample-indexed offset upload. */
	switch (samples) {
	case WC3D_MSAA_SAMPLES_4:
		jitter = wc_msaa_jitter4_packet;
		break;
	case WC3D_MSAA_SAMPLES_8:
		jitter = wc_msaa_jitter8_packet;
		break;
	case WC3D_MSAA_SAMPLES_16:
		jitter = wc_msaa_jitter16_packet;
		break;
	default:
		return -EINVAL;
	}
	return wc_msaa_submit_words_locked(wc, jitter,
					   ARRAY_SIZE(wc_msaa_jitter4_packet));
}

static u32 wc_msaa_misr_sample(struct wildcat_device *wc)
{
	u32 value = 0;
	int i;

	writel(0, wc->regs + WC_MISR);
	for (i = 0; i < 400; i++) {
		value = readl(wc->regs + WC_MISR);
		if (value & BIT(31))
			break;
		usleep_range(200, 400);
	}
	return value;
}

static u32 wc_msaa_raw_hash(struct wildcat_device *wc, u32 start, u32 bytes,
			    u32 sample[8])
{
	u32 hash = 2166136261u;
	u32 off, i;

	/* A raw, sparse signature of descriptor-backed IMAGE1 after initialization. */
	for (off = 0; off < bytes; off += 64) {
		u32 value = readl(wc->fb + start + off);

		hash ^= value;
		hash *= 16777619u;
	}
	for (i = 0; i < 8; i++)
		sample[i] = readl(wc->fb + start + i * sizeof(u32));
	return hash;
}

struct wc_msaa_emit_state {
	__le32 *dst;
	u32 index;
};

struct wc_msaa_panel_stats {
	u32 hash;
	u32 black;
	u32 white;
	u32 intermediate;
	u32 other;
};

static int wc_msaa_emit_le(void *opaque, wc3d_u32 word)
{
	struct wc_msaa_emit_state *state = opaque;

	state->dst[state->index++] = cpu_to_le32(word);
	return 0;
}

static void wc_msaa_stage(struct wildcat_device *wc, int mode,
			  const char *stage)
{
	drm_info(&wc->drm, "MSAA probe mode %d stage %s\n", mode, stage);
}

/*
 * GSR is global to the board and wc_irq reads routed subsystem registers.
 * Match RHEL3's WCSerialSaveSpinlock boundary: no IRQ may observe a temporary
 * broadcast route, and link banks are read only after restoring gsr_main.
 */
static void wc_msaa_route_main(struct wildcat_device *wc)
{
	unsigned long flags;

	spin_lock_irqsave(&wc->irq_lock, flags);
	wc_write_gsr(wc, wc->gsr_main);
	spin_unlock_irqrestore(&wc->irq_lock, flags);
}

static void wc_msaa_snapshot_registers(struct wildcat_device *wc,
				       const u32 link_reg[4],
				       u32 *resolver, u32 link[4],
				       u32 *msctrl, u32 *rd_base,
				       u32 *wr_base)
{
	unsigned long flags;
	int i;

	spin_lock_irqsave(&wc->irq_lock, flags);
	wc_write_gsr(wc, wc->gsr_main);
	*resolver = readl(wc->regs + WC_CG_RESOLVER);
	for (i = 0; i < 4; i++)
		link[i] = readl(wc->regs + link_reg[i]);
	*msctrl = readl(wc->regs + WC_CG_BYTE(CG_MSCTRL));
	*rd_base = readl(wc->regs + WC_CG_BYTE(CG_MSBUFRDBASE));
	*wr_base = readl(wc->regs + WC_CG_BYTE(CG_MSBUFWRTBASE));
	spin_unlock_irqrestore(&wc->irq_lock, flags);
}

static void wc_msaa_enable_routing(struct wildcat_device *wc,
				   const u32 link_reg[4],
				   u32 saved_resolver,
				   u32 active_link[4],
				   u32 *active_resolver)
{
	unsigned long flags;
	int i;

	spin_lock_irqsave(&wc->irq_lock, flags);
	wc_write_gsr(wc, WC_MSAA_LINK_ROUTE);
	for (i = 0; i < 4; i++)
		writel(WC_MSAA_LINK_FIXED, wc->regs + link_reg[i]);
	wc_write_gsr(wc, wc->gsr_main);
	for (i = 0; i < 4; i++)
		active_link[i] = readl(wc->regs + link_reg[i]);
	writel(saved_resolver | BIT(3), wc->regs + WC_CG_RESOLVER);
	*active_resolver = readl(wc->regs + WC_CG_RESOLVER);
	spin_unlock_irqrestore(&wc->irq_lock, flags);
}

static void wc_msaa_restore_routing(struct wildcat_device *wc,
				    const u32 link_reg[4],
				    u32 saved_resolver,
				    const u32 saved_link[4])
{
	unsigned long flags;
	int i;

	spin_lock_irqsave(&wc->irq_lock, flags);
	wc_write_gsr(wc, wc->gsr_main);
	writel(saved_resolver, wc->regs + WC_CG_RESOLVER);
	wc_write_gsr(wc, WC_MSAA_LINK_ROUTE);
	for (i = 0; i < 4; i++)
		writel(saved_link[i], wc->regs + link_reg[i]);
	wc_write_gsr(wc, wc->gsr_main);
	spin_unlock_irqrestore(&wc->irq_lock, flags);
}

static int wc_msaa_submit_exec_table_locked(struct wildcat_device *wc,
					    u32 function_id)
{
	struct wc_msaa_emit_state emit = {
		.dst = wc->dmabuf,
	};
	struct wc3d_writer writer = {
		.emit_word = wc_msaa_emit_le,
		.opaque = &emit,
		.capacity = WC_DMABUF_SIZE / sizeof(__le32),
	};
	wc3d_u32 function_ids[WC3D_EXEC_FUNCTION_COUNT];
	u32 i;
	int ret;

	if (function_id != WC_TC_EXEC_TRI && function_id != WC_TC_EXEC_CULL &&
	    function_id != WC_TC_EXEC_CULL_TEX && function_id != WC_TC_EXEC_STR_PACKED)
		return -EINVAL;
	for (i = 0; i < ARRAY_SIZE(function_ids); i++)
		function_ids[i] = function_id;
	if (wc3d_build_execute_address_table(
		    &writer, wc->ucode_segments[0].code,
		    wc->ucode_segments[0].units * 32, function_ids) ||
	    writer.count != emit.index ||
	    writer.count != WC3D_EXEC_ADDRESS_WORDS)
		return -EIO;
	ret = __wc_dma_run_locked(wc, wc->dmabuf_bus,
				  writer.count * sizeof(__le32),
				  WC_TBUS_FIFO, 0);
	if (ret)
		return ret;
	ret = wc_3d_render_finish_locked(wc);
	if (!ret) {
		wc->context3d.execute_table_emitted = true;
		wc->context3d.execute_table_function = function_id;
	}
	return ret;
}

/*
 * Exact hardware-proved ordinary RGB client state, with only the three multisample
 * selector changes closed by __TC3ValidateFunctions and the primitive-table
 * consumer: 0xb7 raster, 0x9e clip and execution function 0x1a.  Both panels
 * use the same subpixel triangle translated by exactly 512 pixels.
 */
static u32 wc_msaa_build_triangle_client(__le32 *dst, u32 panels,
					 bool multisample)
{
	static const u32 panel_x[2][3] = {
		{ 0xbf6ff000, 0xbf6ff000, 0xbf0ff000 },
		{ 0x3d808000, 0x3d808000, 0x3ee02000 },
	};
	static const u32 vertex_y[3] = {
		0x3f7d4000, 0x3f6deaab, 0x3f7d4000,
	};
	u32 i = 0, j, panel;

	wc_msaa_put(dst, &i, WC_TC_LOAD_TRANSFORM_MATRIX);
	for (j = 0; j < 16; j++)
		wc_msaa_put(dst, &i, (j % 5) == 0 ? WC_F32_ONE : 0);

	wc_msaa_put(dst, &i, WC_TC_LOAD_VIEWPORT);
	wc_msaa_put(dst, &i, 0x44000000);
	wc_msaa_put(dst, &i, 0x4590000a);
	wc_msaa_put(dst, &i, 0x43c00000);
	wc_msaa_put(dst, &i, 0x458c000a);
	wc_msaa_put(dst, &i, 0x4effffff);
	wc_msaa_put(dst, &i, 0x4effffff);
	wc_msaa_put(dst, &i, WC_CG_PACKET_HEADER(11));
	wc_msaa_put(dst, &i, WC_CG_ENVELOPE_OPEN_TOKEN);
	wc_msaa_put(dst, &i, WC_CG_ENVELOPE_OPEN);
	wc_msaa_put(dst, &i, WC_CG_LOAD_RANGE(0x61, CG_VPXOFF, CG_VPYOFF));
	wc_msaa_put(dst, &i, WC_CG_VIEWPORT_ORIGIN);
	wc_msaa_put(dst, &i, WC_CG_VIEWPORT_ORIGIN);
	wc_msaa_put(dst, &i, WC_CG_LOAD(0x64, CG_WNDORG));
	wc_msaa_put(dst, &i, 0x02ff0000);
	wc_msaa_put(dst, &i, WC_CG_LOAD(0x61, CG_GCR));
	wc_msaa_put(dst, &i, WC_CG_GEOMETRY_MODE_BASE);
	wc_msaa_put(dst, &i, WC_CG_ENVELOPE_CLOSE);
	wc_msaa_put(dst, &i, WC_CG_ENVELOPE_CLOSE_TOKEN);

	wc_msaa_put(dst, &i, WC_TC_LOAD_CLIP_MODE);
	wc_msaa_put(dst, &i, WC_TC_CLIP_MODE_DISABLED);
	wc_msaa_put(dst, &i, WC_TC_LOAD_CULL_MODE);
	wc_msaa_put(dst, &i, 0x00000000);
	wc_msaa_put(dst, &i, WC_TC_LOAD_TRI_FUNCTIONS);
	wc_msaa_put(dst, &i, 0x000000d0);
	wc_msaa_put(dst, &i, 0x000000d1);
	wc_msaa_put(dst, &i, 0x000000d1);
	wc_msaa_put(dst, &i, WC_TC_LOAD_PACKED_TRI_FUNCTIONS);
	wc_msaa_put(dst, &i, WC_TC_PACKED_TRI_FUNCTIONS);
	wc_msaa_put(dst, &i, WC_TC_LOAD_POLYGON_OFFSET_FACTOR);
	wc_msaa_put(dst, &i, 0x00000000);
	wc_msaa_put(dst, &i, WC_TC_LOAD_POLYGON_RASTER_MODE);
	wc_msaa_put(dst, &i, 0x00000000);
	wc_msaa_put(dst, &i, 0x00000000);
	wc_msaa_put(dst, &i, WC_TC_LOAD_POINT);
	wc_msaa_put(dst, &i, WC_F32_HALF);
	wc_msaa_put(dst, &i, WC_TC_POINT_MODE_NON_SMOOTH);
	wc_msaa_put(dst, &i, WC_TC_LOAD_VERTEX_MODES);
	wc_msaa_put(dst, &i, (WC_TC_VERTEX_MODE_BASE | WC_TC_VERTEX_MODE_FILL));
	wc_msaa_put(dst, &i, (WC_TC_VERTEX_MODE_BASE | WC_TC_VERTEX_MODE_FILL));
	wc_msaa_put(dst, &i, (WC_TC_VERTEX_MODE_BASE | WC_TC_VERTEX_MODE_FILL));
	wc_msaa_put(dst, &i, (WC_TC_VERTEX_MODE_BASE | WC_TC_VERTEX_MODE_FILL));
	wc_msaa_put(dst, &i, WC_TC_VERTEX_MODE_BASE);
	wc_msaa_put(dst, &i, WC_TC_LOAD_VERTEX_OUTPUT_FUNCTION);
	wc_msaa_put(dst, &i, WC_TC_VERTEX_OUTPUT_FN_PLAIN);
	wc_msaa_put(dst, &i, WC_TC_LOAD_RASTER_OUTPUT_FUNCTIONS);
	wc_msaa_put(dst, &i, multisample ? WC_TC_RASTER_OUTPUT_FN_MSAA : WC_TC_RASTER_OUTPUT_FN);
	wc_msaa_put(dst, &i, multisample ? WC_TC_RASTER_OUTPUT_FN_MSAA : WC_TC_RASTER_OUTPUT_FN);
	wc_msaa_put(dst, &i, WC_TC_LOAD_CLIP_OUTPUT_FUNCTIONS);
	wc_msaa_put(dst, &i, multisample ? WC_TC_CLIP_OUTPUT_FN_MSAA : WC_TC_CLIP_OUTPUT_FN);
	wc_msaa_put(dst, &i, multisample ? WC_TC_CLIP_OUTPUT_FN_MSAA : WC_TC_CLIP_OUTPUT_FN);
	wc_msaa_put(dst, &i, WC_TC_LOAD_EXEC_FUNCTION);
	wc_msaa_put(dst, &i, WC_TC_EXEC_CULL);
	wc_msaa_put(dst, &i, WC_TC_LOAD_CULL_FUNCTIONS);
	wc_msaa_put(dst, &i, WC_TC_CULL_FN_UNTEXTURED);
	wc_msaa_put(dst, &i, WC_TC_CULL_FN_UNTEXTURED);

	for (panel = 0; panel < 2; panel++) {
		if (!(panels & BIT(panel)))
			continue;
		wc_msaa_put(dst, &i, WC_TC_BEGIN_TRIANGLES);
		wc_msaa_put(dst, &i,
			    multisample ? 0x76803403 : 0x74003403);
		for (j = 0; j < 3; j++) {
			wc_msaa_put(dst, &i, WC_F32_ONE);
			wc_msaa_put(dst, &i, WC_F32_ONE);
			wc_msaa_put(dst, &i, WC_F32_ONE);
			wc_msaa_put(dst, &i, panel_x[panel][j]);
			wc_msaa_put(dst, &i, vertex_y[j]);
			wc_msaa_put(dst, &i, 0x00000000);
		}
		wc_msaa_put(dst, &i, WC_TC_PRIMITIVE_TERMINATOR);
	}

	wc_msaa_put(dst, &i, WC_CG_PACKET_HEADER(6));
	wc_msaa_put(dst, &i, WC_CG_ENVELOPE_OPEN_TOKEN);
	wc_msaa_put(dst, &i, WC_CG_ENVELOPE_OPEN);
	wc_msaa_put(dst, &i, 0x63800000);
	wc_msaa_put(dst, &i, 0x00000000);
	wc_msaa_put(dst, &i, WC_CG_ENVELOPE_CLOSE);
	wc_msaa_put(dst, &i, WC_CG_ENVELOPE_CLOSE_TOKEN);
	return i;
}

static u32 wc_msaa_build_normal_client(__le32 *dst,
				       const struct wc3d_target *target)
{
	struct wc_msaa_emit_state emit = { .dst = dst };
	struct wc3d_writer writer = {
		.emit_word = wc_msaa_emit_le,
		.opaque = &emit,
		.capacity = WC_MSAA_CLIENT_WORDS,
	};
	struct wc3d_target slice = *target;
	u32 triangle_words;

	slice.height = WC_MSAA_PROBE_HEIGHT;
	if (wc3d_build_fragment_clear_masked(&writer, &slice,
			WC3D_CLEAR_COLOR, WC_ARGB8_A_MASK, 0,
			U32_MAX, 0) ||
	    wc3d_build_preamble(&writer, target, false) ||
	    writer.count != emit.index)
		return 0;
	triangle_words = wc_msaa_build_triangle_client(
		dst + writer.count, WC_MSAA_PANEL_LEFT | WC_MSAA_PANEL_RIGHT,
		false);
	if (!triangle_words || writer.count + triangle_words > writer.capacity)
		return 0;
	return writer.count + triangle_words;
}

static u32 wc_msaa_build_ms_client(__le32 *dst,
				   const struct wc3d_target *target)
{
	struct wc_msaa_emit_state emit = { .dst = dst };
	struct wc3d_writer writer = {
		.emit_word = wc_msaa_emit_le,
		.opaque = &emit,
		.capacity = WC_MSAA_CLIENT_WORDS,
	};
	u32 triangle_words;

	if (wc3d_build_msaa_clear(&writer, target, WC_MSAA_COLOR_ROUTE,
				   WC_MSAA_ALPHA_ROUTE,
				   WC3D_CLEAR_COLOR | WC3D_CLEAR_DEPTH,
				   WC_ARGB8_A_MASK, WC_CG_DEPTH_MAX_VALUE, U32_MAX, 0,
				   WC_MSAA_MODE_4X,
				   WC_MSAA_PROBE_WIDTH / 2, 0,
				   WC_MSAA_PROBE_WIDTH / 2,
				   WC_MSAA_PROBE_HEIGHT) ||
	    wc3d_build_preamble(&writer, target, false) ||
	    wc3d_build_msaa_state(&writer, WC_CG_ROUTING_BROADCAST,
				     WC_MSAA_MODE_4X, NULL) ||
	    writer.count != emit.index)
		return 0;
	triangle_words = wc_msaa_build_triangle_client(
		dst + writer.count, WC_MSAA_PANEL_RIGHT, true);
	if (!triangle_words || writer.count + triangle_words > writer.capacity)
		return 0;
	return writer.count + triangle_words;
}

static u32 wc_msaa_build_cleanup(__le32 *dst,
				 const struct wc3d_target *target,
				 u32 width, u32 height)
{
	struct wc_msaa_emit_state emit = { .dst = dst };
	struct wc3d_writer writer = {
		.emit_word = wc_msaa_emit_le,
		.opaque = &emit,
		.capacity = WC3D_MSAA_CLEANUP_WORDS,
	};

	if (wc3d_build_msaa_cleanup(&writer, target, WC_MSAA_COLOR_ROUTE,
				     WC_MSAA_ALPHA_ROUTE,
				     WC_MSAA_CLEANUP_TAG,
				     WC_MSAA_CLEANUP_MODE, 0, 0,
				     width, height) ||
	    writer.count != emit.index)
		return 0;
	return writer.count;
}

static int wc_msaa_submit_le_words_locked(struct wildcat_device *wc,
					  const __le32 *words, u32 count)
{
	if (!count || count > WC_DMABUF_SIZE / sizeof(*words))
		return -E2BIG;
	memcpy(wc->dmabuf, words, (size_t)count * sizeof(*words));
	return __wc_dma_run_locked(wc, wc->dmabuf_bus,
				  count * sizeof(*words), WC_TBUS_FIFO, 0);
}

static int wc_msaa_submit_client_locked(struct wildcat_device *wc,
					const __le32 *client, u32 count,
					u32 execute_function)
{
	u32 stream_words;
	bool execute_table, first_use;
	int ret;

	ret = wc_3d_build_stream_locked(
		wc, wc->dmabuf, WC_DMABUF_SIZE / sizeof(__le32),
		(const u32 *)client, count, 0, false, true, execute_function,
		&stream_words, &first_use, &execute_table);
	if (ret)
		return ret;
	ret = __wc_dma_run_locked(wc, wc->dmabuf_bus,
				  stream_words * sizeof(__le32),
				  WC_TBUS_FIFO, 0);
	if (ret)
		return ret;
	wc->context3d.machine_3d = true;
	wc_3d_state_queued_locked(wc, first_use, execute_table,
				  execute_function);
	return wc_3d_render_finish_locked(wc);
}

static bool wc_msaa_misr_stable(struct wildcat_device *wc, u32 *value)
{
	u32 current, previous = wc_msaa_misr_sample(wc);
	int i;

	for (i = 0; i < 4; i++) {
		current = wc_msaa_misr_sample(wc);
		if (current == previous) {
			*value = current;
			return true;
		}
		previous = current;
	}
	*value = previous;
	return false;
}

static void wc_msaa_accumulate_panel(const u8 *image, u32 stride,
				     u32 first_x,
				     struct wc_msaa_panel_stats *stats)
{
	u32 x, y;

	memset(stats, 0, sizeof(*stats));
	stats->hash = 2166136261u;
	for (y = 0; y < WC_MSAA_PROBE_HEIGHT; y++) {
		for (x = first_x; x < first_x + WC_MSAA_PROBE_WIDTH / 2;
		     x++) {
			const u8 *pixel = image + ((size_t)y * stride + x) * 4;
			u8 red = pixel[0], green = pixel[1], blue = pixel[2];
			int component;

			for (component = 0; component < 4; component++) {
				stats->hash ^= pixel[component];
				stats->hash *= 16777619u;
			}
			if (!red && !green && !blue)
				stats->black++;
			else if (red == 0xff && green == 0xff && blue == 0xff)
				stats->white++;
			else if (red == green && green == blue)
				stats->intermediate++;
			else
				stats->other++;
		}
	}
}

static void wc_msaa_capture_panels(struct wildcat_device *wc, u32 image_base,
				   u8 *image,
				   struct wc_msaa_panel_stats *left,
				   struct wc_msaa_panel_stats *right)
{
	size_t bytes = (size_t)wc->stride_px * WC_MSAA_PROBE_HEIGHT * 4;

	memcpy_fromio(image, wc->fb + image_base, bytes);
	wc_msaa_accumulate_panel(image, wc->stride_px, 0, left);
	wc_msaa_accumulate_panel(image, wc->stride_px,
				 WC_MSAA_PROBE_WIDTH / 2, right);
}

/* Exact ordinary control-plane presentation used by the CLOSED RHEL3 swap
 * tail.  The probe holds dma_mutex, so it can select IMAGE1 temporarily
 * without publishing inconsistent context state to another producer. */
static int wc_msaa_select_display_locked(struct wildcat_device *wc, u32 image)
{
	u32 words;
	int ret;

	if (image > 1)
		return -EINVAL;
	ret = wc_3d_build_swap(wc->dmabuf,
			       WC_DMABUF_SIZE / sizeof(__le32), image,
			       wc->width, wc->height, &words);
	if (ret)
		return ret;
	wc_vblank_window_open(wc, true);
	ret = __wc_dma_run_locked(wc, wc->dmabuf_bus,
				  words * sizeof(__le32), WC_TBUS_FIFO, 0);
	wc_vblank_window_close(wc);
	if (ret)
		return ret;
	return wc_3d_render_finish_locked(wc);
}

static int wc_msaa_probe_phase1_run(struct seq_file *m,
				    struct wildcat_device *wc)
{
	static const u32 link_reg[4] = {
		WC_CG_MSLINK0, WC_CG_MSLINK1, WC_CG_MSLINK2, WC_CG_MSLINK3,
	};
	u32 restore[10] = {
		WC_CG_PACKET_HEADER(9), WC_CG_ENVELOPE_OPEN_TOKEN, WC_CG_ENVELOPE_OPEN, WC_CG_LOAD(0x63, CG_MSCTRL), 0,
		WC_CG_LOAD_RANGE(0x64, CG_MSBUFRDBASE, CG_MSBUFWRTBASE), 0, 0, WC_CG_ENVELOPE_CLOSE, WC_CG_ENVELOPE_CLOSE_TOKEN,
	};
	u32 saved_link[4] = { 0 }, active_link[4] = { 0 };
	u32 restored_link[4] = { 0 };
	u32 sample_before[8] = { 0 }, sample_after[8] = { 0 };
	u32 saved_resolver = 0, active_resolver = 0, restored_resolver = 0;
	u32 saved_msctrl = 0, saved_rd_base = 0, saved_wr_base = 0;
	u32 restored_msctrl = 0, restored_rd_base = 0, restored_wr_base = 0;
	u32 image_bytes = 0, image_per_cougar = 0;
	u32 store_per_cougar = 0, store_bytes = 0;
	u32 per_cougar_base = 0, per_cougar_width = 0;
	u32 pitch = 0, rows = 0, blocks = 0;
	u32 base_tile = 0, msbase = 0, raw_before = 0, raw_after = 0;
	u32 misr_before = 0, misr_active = 0, misr_restored = 0;
	bool have_snapshot = false;
	int ret = 0, restore_ret = 0;

	if (!READ_ONCE(param_msaa_probe))
		return -EPERM;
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
		goto out_unlock;
	}
	if (wc_engine_is_wedged(wc)) {
		ret = -EIO;
		goto out_unlock;
	}
	wc_engine_lock(wc);
	wc_ring_drain(wc);
	if (wc_engine_is_wedged(wc)) {
		ret = -EIO;
		goto out_unlock;
	}

	/* Nothing may still be producing fragments while the global links move. */
	wc_msaa_stage(wc, 1, "begin");
	wc_msaa_route_main(wc);
	ret = wc_3d_render_finish_locked(wc);
	if (ret)
		goto out_unlock;
	if (wc_engine_is_wedged(wc)) {
		ret = -EIO;
		goto out_unlock;
	}

	if (!wc->truecolor || wc->width != WC_MSAA_PROBE_WIDTH ||
	    wc->height != 768 || wc->stride_px != WC_MSAA_PROBE_WIDTH ||
	    wc->num_cougars != 2 || !wc->context3d.target.valid ||
	    wc->context3d.target.explicit_base ||
	    wc->context3d.target_owner || wc->render_target_count ||
	    wc->context3d.double_buffered ||
	    wc->context3d.display_image != 0 ||
	    wc->context3d.draw_image != 0) {
		ret = -EINVAL;
		goto out_unlock;
	}

	image_bytes = wc->stride_px * wc->height * sizeof(u32);
	if (!image_bytes || image_bytes % wc->num_cougars ||
	    wc->img1 % wc->num_cougars) {
		ret = -EINVAL;
		goto out_unlock;
	}
	image_per_cougar = image_bytes / wc->num_cougars;
	per_cougar_base = wc->img1 / wc->num_cougars;
	per_cougar_width = DIV_ROUND_UP(wc->width, wc->num_cougars);
	pitch = DIV_ROUND_UP(per_cougar_width, 12u);
	rows = DIV_ROUND_UP(WC_MSAA_PROBE_HEIGHT, 32u);
	blocks = ((pitch * WC_MSAA_PROBE_SAMPLES) >> 1) * rows;
	store_per_cougar = blocks * WC_MSAA_TILE_BYTES;
	store_bytes = store_per_cougar * wc->num_cougars;
	base_tile = per_cougar_base / WC_MSAA_TILE_BYTES;
	msbase = WC_CG_MSBUF_BASE_TEMPLATE | (pitch << 16) | base_tile;
	if (!pitch || pitch > 0xffff || !blocks || (blocks & 1) ||
	    (per_cougar_base & (WC_MSAA_TILE_BYTES - 1)) ||
	    (base_tile & 1) || store_per_cougar > image_per_cougar ||
	    wc->img1 > wc->cpu_vram_bytes || store_bytes > wc->cpu_vram_bytes - wc->img1 ||
	    store_bytes > image_bytes) {
		ret = -ENOSPC;
		goto out_unlock;
	}

	/*
	 * RHEL3's CGInitMSBuffer/CGAllocDynamicMSBuffer use 0x010f01ff for
	 * these four direct MMIO writes.  Snapshot under the per-pipe main
	 * route; a broadcast read has no producer in the complete chain.
	 */
	wc_msaa_snapshot_registers(wc, link_reg, &saved_resolver,
				   saved_link, &saved_msctrl,
				   &saved_rd_base, &saved_wr_base);
	have_snapshot = true;
	if ((saved_resolver & BIT(3)) || saved_link[0] || saved_link[1] ||
	    saved_link[2] || saved_link[3]) {
		ret = -EBUSY;
		goto out_restore;
	}

	misr_before = wc_msaa_misr_sample(wc);
	raw_before = wc_msaa_raw_hash(wc, wc->img1, store_bytes,
				       sample_before);

	wc_msaa_stage(wc, 1, "store-init");
	ret = wc_msaa_init_store_locked(wc, base_tile, pitch, blocks,
					WC3D_MSAA_SAMPLES_4);
	if (ret)
		goto out_restore;
	ret = wc_3d_render_finish_locked(wc);
	if (ret)
		goto out_restore;
	if (wc_engine_is_wedged(wc)) {
		ret = -EIO;
		goto out_restore;
	}
	raw_after = wc_msaa_raw_hash(wc, wc->img1, store_bytes, sample_after);

	wc_msaa_stage(wc, 1, "links-resolver");
	wc_msaa_enable_routing(wc, link_reg, saved_resolver, active_link,
			       &active_resolver);
	misr_active = wc_msaa_misr_sample(wc);

out_restore:
	/* A wedged board can machine-check on the very first recovery read/write. */
	if (have_snapshot && !wc_engine_is_wedged(wc)) {
		wc_msaa_stage(wc, 1, "routing-restore");
		wc_msaa_restore_routing(wc, link_reg, saved_resolver,
					saved_link);

		restore[4] = saved_msctrl;
		restore[6] = saved_rd_base;
		restore[7] = saved_wr_base;
		restore_ret = wc_msaa_submit_words_locked(wc, restore,
						     ARRAY_SIZE(restore));
		if (!restore_ret)
			restore_ret = wc_3d_render_finish_locked(wc);
		if (!restore_ret && !wc_engine_is_wedged(wc)) {
			wc_msaa_snapshot_registers(
				wc, link_reg, &restored_resolver,
				restored_link, &restored_msctrl,
				&restored_rd_base, &restored_wr_base);
			misr_restored = wc_msaa_misr_sample(wc);
			if (restored_resolver != saved_resolver ||
			    restored_msctrl != saved_msctrl ||
			    restored_rd_base != saved_rd_base ||
			    restored_wr_base != saved_wr_base ||
			    memcmp(restored_link, saved_link,
				   sizeof(restored_link)))
				restore_ret = -EIO;
		}
	}
	if (!ret && restore_ret)
		ret = restore_ret;

	if (have_snapshot) {
		seq_printf(m,
			   "layout %ux%u probe_h=%u image1=%08x image_bytes=%08x base_tile=%x pitch=%u blocks=%u store=%08x msbase=%08x\n",
			   wc->width, wc->height, WC_MSAA_PROBE_HEIGHT, wc->img1,
			   image_bytes, base_tile, pitch, blocks, store_bytes,
			   msbase);
		seq_printf(m,
			   "saved resolver=%08x links=%08x,%08x,%08x,%08x msctrl=%08x rd=%08x wr=%08x\n",
			   saved_resolver, saved_link[0], saved_link[1],
			   saved_link[2], saved_link[3], saved_msctrl,
			   saved_rd_base, saved_wr_base);
		if (!ret || active_resolver) {
			seq_printf(m,
				   "active resolver=%08x links=%08x,%08x,%08x,%08x misr=%08x\n",
				   active_resolver, active_link[0], active_link[1],
				   active_link[2], active_link[3], misr_active);
			seq_printf(m,
				   "raw before=%08x after=%08x changed=%u samples-before=%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x samples-after=%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x\n",
				   raw_before, raw_after, raw_before != raw_after,
				   sample_before[0], sample_before[1],
				   sample_before[2], sample_before[3],
				   sample_before[4], sample_before[5],
				   sample_before[6], sample_before[7],
				   sample_after[0], sample_after[1],
				   sample_after[2], sample_after[3],
				   sample_after[4], sample_after[5],
				   sample_after[6], sample_after[7]);
		}
		seq_printf(m,
			   "restored resolver=%08x links=%08x,%08x,%08x,%08x msctrl=%08x rd=%08x wr=%08x misr-before=%08x misr-restored=%08x restore-ret=%d wedged=%u\n",
			   restored_resolver, restored_link[0], restored_link[1],
			   restored_link[2], restored_link[3], restored_msctrl,
			   restored_rd_base, restored_wr_base, misr_before,
			   misr_restored, restore_ret, wc_engine_is_wedged(wc));
	}
out_unlock:
	wc_msaa_stage(wc, 1, ret ? "failed" : "done");
	wc_dma_unlock(wc);
	return ret;
}

int wc_msaa_probe_run(struct seq_file *m, struct wildcat_device *wc)
{
	struct pci_dev *pdev = to_pci_dev(wc->drm.dev);
	struct wc3d_msaa_layout full_layout = { 0 };
	static const u32 link_reg[4] = {
		WC_CG_MSLINK0, WC_CG_MSLINK1, WC_CG_MSLINK2, WC_CG_MSLINK3,
	};
	u32 restore[10] = {
		WC_CG_PACKET_HEADER(9), WC_CG_ENVELOPE_OPEN_TOKEN, WC_CG_ENVELOPE_OPEN, WC_CG_LOAD(0x63, CG_MSCTRL), 0,
		WC_CG_LOAD_RANGE(0x64, CG_MSBUFRDBASE, CG_MSBUFWRTBASE), 0, 0, WC_CG_ENVELOPE_CLOSE, WC_CG_ENVELOPE_CLOSE_TOKEN,
	};
	__le32 *command_storage = NULL;
	__le32 *normal_client = NULL, *ms_client = NULL, *cleanup = NULL;
	struct wc_msaa_panel_stats normal_left = { 0 }, normal_right = { 0 };
	struct wc_msaa_panel_stats active_left = { 0 }, active_right = { 0 };
	struct wc_msaa_panel_stats off_left = { 0 }, off_right = { 0 };
	u32 saved_link[4] = { 0 }, active_link[4] = { 0 };
	u32 restored_link[4] = { 0 };
	u32 sample_before[8] = { 0 }, sample_initialized[8] = { 0 };
	u32 sample_drawn[8] = { 0 }, sample_cleaned[8] = { 0 };
	u32 saved_resolver = 0, active_resolver = 0, restored_resolver = 0;
	u32 saved_msctrl = 0, saved_rd_base = 0, saved_wr_base = 0;
	u32 restored_msctrl = 0, restored_rd_base = 0, restored_wr_base = 0;
	u32 image_bytes = 0, image_per_cougar = 0, draw_image_base = 0;
	u32 store_per_cougar = 0, store_bytes = 0;
	u32 per_cougar_base = 0, per_cougar_width = 0;
	u32 pitch = 0, rows = 0, blocks = 0;
	u32 base_tile = 0, msbase = 0, store_global_base = 0;
	u32 cleanup_height = WC_MSAA_PROBE_HEIGHT;
	u32 raw_before = 0, raw_initialized = 0, raw_drawn = 0, raw_cleaned = 0;
	u32 misr_before = 0, misr_normal = 0, misr_active = 0;
	u32 misr_cleaned = 0, misr_restored = 0;
	u32 normal_words = 0, ms_words = 0, cleanup_words = 0;
	size_t snapshot_bytes = (size_t)WC_MSAA_PROBE_WIDTH *
		WC_MSAA_PROBE_HEIGHT * sizeof(u32);
	u8 *snapshot = NULL, *snapshot0 = NULL, *snapshot1 = NULL;
	u8 *capture = NULL;
	bool have_registers = false, have_image = false;
	bool ms_touched = false, cleanup_done = false;
	bool table_1a_touched = false, table_10_restored = false;
	bool normal_valid = false, active_valid = false, image_restored = false;
	bool image0_exact = false, image1_exact = false;
	bool display_image1 = false, image1_presented = false;
	bool display_restored = false;
	bool raw_available = false;
	bool stable_before = false, stable_normal = false, stable_active = false;
	bool stable_cleaned = false, stable_restored = false;
	bool double_buffer_probe;
	int mode = READ_ONCE(param_msaa_probe);
	int ret = 0, cleanup_ret = 0, table_ret = 0, restore_ret = 0;
	int swap_ret = 0;

	if (!mode)
		return -EPERM;
	if (mode == 1)
		return wc_msaa_probe_phase1_run(m, wc);
	if (mode < 2 || mode > 4)
		return -EINVAL;
	double_buffer_probe = mode == 4;
	if (!wc->dma_ok || READ_ONCE(wc->dma_stopping))
		return -ENODEV;
	if (wc_engine_is_wedged(wc))
		return -EIO;
	if (wc->raw_dma_blocked ||
	    wc->ucode_mode != DRM_WILDCAT_UCODE_GEOMETRY)
		return -EOPNOTSUPP;

	snapshot = kvmalloc(2 * snapshot_bytes, GFP_KERNEL);
	capture = kvmalloc(snapshot_bytes, GFP_KERNEL);
	command_storage = kvmalloc_array(2 * WC_MSAA_CLIENT_WORDS +
					 WC3D_MSAA_CLEANUP_WORDS,
					 sizeof(*command_storage), GFP_KERNEL);
	if (!snapshot || !capture || !command_storage) {
		ret = -ENOMEM;
		goto out_free;
	}
	normal_client = command_storage;
	ms_client = normal_client + WC_MSAA_CLIENT_WORDS;
	cleanup = ms_client + WC_MSAA_CLIENT_WORDS;
	snapshot0 = snapshot;
	snapshot1 = snapshot + snapshot_bytes;

	mutex_lock(&wc->dma_mutex);
	if (READ_ONCE(wc->dma_stopping)) {
		ret = -ENODEV;
		goto out_report;
	}
	if (wc_engine_is_wedged(wc)) {
		ret = -EIO;
		goto out_report;
	}
	wc_engine_lock(wc);
	wc_ring_drain(wc);
	if (wc_engine_is_wedged(wc)) {
		ret = -EIO;
		goto out_report;
	}

	/* Freeze every engine producer before snapshotting the displayed rows. */
	wc_msaa_stage(wc, mode, "begin");
	wc_msaa_route_main(wc);
	ret = wc_3d_render_finish_locked(wc);
	if (ret || wc_engine_is_wedged(wc)) {
		if (!ret)
			ret = -EIO;
		goto out_report;
	}
	if (!wc->truecolor || wc->width != WC_MSAA_PROBE_WIDTH ||
	    wc->height != 768 || wc->stride_px != WC_MSAA_PROBE_WIDTH ||
	    wc->num_cougars != 2 || !wc->context3d.target.valid ||
	    wc->context3d.target.explicit_base ||
	    wc->context3d.target_owner || wc->render_target_count ||
	    wc->img0 > wc->cpu_vram_bytes || snapshot_bytes > wc->cpu_vram_bytes - wc->img0 ||
	    wc->img1 > wc->cpu_vram_bytes || snapshot_bytes > wc->cpu_vram_bytes - wc->img1) {
		ret = -EINVAL;
		goto out_report;
	}
	if (double_buffer_probe) {
		if (!wc->context3d.double_buffered ||
		    wc->context3d.display_image != 0 ||
		    wc->context3d.draw_image != 1 ||
		    !(wc->context3d.target.color_mode & WC3D_COLOR_MODE_IMAGE1) ||
		    !wc->context3d.private_target.valid) {
			ret = -EINVAL;
			goto out_report;
		}
	} else if (wc->context3d.double_buffered ||
		   wc->context3d.display_image != 0 ||
		   wc->context3d.draw_image != 0) {
		ret = -EINVAL;
		goto out_report;
	}

	image_bytes = wc->stride_px * wc->height * sizeof(u32);
	if (!image_bytes || image_bytes % wc->num_cougars ||
	    wc->img1 % wc->num_cougars) {
		ret = -EINVAL;
		goto out_report;
	}
	per_cougar_width = DIV_ROUND_UP(wc->width, wc->num_cougars);
	image_per_cougar = image_bytes / wc->num_cougars;
	if (double_buffer_probe) {
		if (wc3d_plan_msaa_store(
			    &full_layout, wc->width, wc->height,
			    wc->num_cougars, WC_MSAA_PROBE_SAMPLES,
			    pci_resource_len(pdev, 0),
			    wc->context3d.private_target.global_byte_offset)) {
			ret = -ENOSPC;
			goto out_report;
		}
		pitch = full_layout.pitch;
		rows = full_layout.tile_rows;
		blocks = full_layout.blocks_per_cougar;
		store_per_cougar = full_layout.bytes_per_cougar;
		store_bytes = full_layout.total_bytes;
		per_cougar_base = full_layout.per_cougar_byte_offset;
		store_global_base = full_layout.global_byte_offset;
		base_tile = full_layout.base_tile;
		msbase = full_layout.base_word;
		cleanup_height = wc->height;
		draw_image_base = wc->img1;
	} else {
		per_cougar_base = wc->img1 / wc->num_cougars;
		pitch = DIV_ROUND_UP(per_cougar_width, 12u);
		rows = DIV_ROUND_UP(WC_MSAA_PROBE_HEIGHT, 32u);
		blocks = ((pitch * WC_MSAA_PROBE_SAMPLES) >> 1) * rows;
		store_per_cougar = blocks * WC_MSAA_TILE_BYTES;
		store_bytes = store_per_cougar * wc->num_cougars;
		store_global_base = wc->img1;
		base_tile = per_cougar_base / WC_MSAA_TILE_BYTES;
		msbase = WC_CG_MSBUF_BASE_TEMPLATE | (pitch << 16) | base_tile;
		draw_image_base = wc->img0;
		if (!pitch || pitch > 0xffff || !blocks || (blocks & 1) ||
		    (per_cougar_base & (WC_MSAA_TILE_BYTES - 1)) ||
		    (base_tile & 1) || store_per_cougar > image_per_cougar ||
		    wc->img1 > wc->cpu_vram_bytes ||
		    store_bytes > wc->cpu_vram_bytes - wc->img1 ||
		    store_bytes > image_bytes) {
			ret = -ENOSPC;
			goto out_report;
		}
	}
	raw_available = store_global_base <= wc->cpu_vram_bytes &&
		store_bytes <= wc->cpu_vram_bytes - store_global_base;

	wc_msaa_snapshot_registers(wc, link_reg, &saved_resolver,
				   saved_link, &saved_msctrl,
				   &saved_rd_base, &saved_wr_base);
	have_registers = true;
	if ((saved_resolver & BIT(3)) || saved_link[0] || saved_link[1] ||
	    saved_link[2] || saved_link[3]) {
		ret = -EBUSY;
		goto out_restore;
	}

	memcpy_fromio(snapshot0, wc->fb + wc->img0, snapshot_bytes);
	memcpy_fromio(snapshot1, wc->fb + wc->img1, snapshot_bytes);
	have_image = true;
	stable_before = wc_msaa_misr_stable(wc, &misr_before);
	if (raw_available)
		raw_before = wc_msaa_raw_hash(wc, store_global_base,
					      store_bytes, sample_before);

	/* Two byte-identical single-sample panels are the mandatory control. */
	normal_words = wc_msaa_build_normal_client(
		normal_client, &wc->context3d.target);
	if (!normal_words) {
		ret = -EINVAL;
		goto out_restore;
	}
	wc_msaa_stage(wc, mode, "normal-control");
	ret = wc_msaa_submit_client_locked(wc, normal_client, normal_words,
					   0x10);
	if (ret)
		goto out_restore;
	wc_msaa_capture_panels(wc, draw_image_base, capture,
			       &normal_left, &normal_right);
	stable_normal = wc_msaa_misr_stable(wc, &misr_normal);
	normal_valid = normal_left.hash == normal_right.hash &&
		normal_left.white && !normal_left.intermediate &&
		!normal_left.other && normal_left.black == normal_right.black &&
		normal_left.white == normal_right.white &&
		normal_left.intermediate == normal_right.intermediate &&
		normal_left.other == normal_right.other;
	if (!normal_valid) {
		ret = -ENODATA;
		goto out_restore;
	}

	wc_msaa_stage(wc, mode, "store-init");
	ret = wc_msaa_init_store_locked(wc, base_tile, pitch, blocks,
					WC3D_MSAA_SAMPLES_4);
	if (ret)
		goto out_restore;
	ret = wc_3d_render_finish_locked(wc);
	if (ret || wc_engine_is_wedged(wc)) {
		if (!ret)
			ret = -EIO;
		goto out_restore;
	}
	if (raw_available)
		raw_initialized = wc_msaa_raw_hash(
			wc, store_global_base, store_bytes, sample_initialized);

	/*
	 * Direct link MMIO is broadcast-write only.  The helper excludes wc_irq,
	 * restores gsr_main, and only then obtains the per-pipe readback.
	 */
	wc_msaa_stage(wc, mode, "links-resolver");
	wc_msaa_enable_routing(wc, link_reg, saved_resolver, active_link,
			       &active_resolver);

	wc_msaa_stage(wc, mode, "table-1a");
	table_1a_touched = true;
	ret = wc_msaa_submit_exec_table_locked(wc, 0x1a);
	if (ret)
		goto out_restore;
	if (mode == 2)
		goto out_restore;

	ms_words = wc_msaa_build_ms_client(ms_client, &wc->context3d.target);
	if (!ms_words) {
		ret = -EINVAL;
		goto out_restore;
	}
	/* The clear is the first word-bearing operation; cleanup owns it now. */
	ms_touched = true;
	wc_msaa_stage(wc, mode, "ms-draw");
	ret = wc_msaa_submit_client_locked(wc, ms_client, ms_words, 0x1a);
	if (ret)
		goto out_restore;
	wc_msaa_capture_panels(wc, draw_image_base, capture,
			       &active_left, &active_right);
	active_valid = active_left.hash == normal_left.hash &&
		active_left.black == normal_left.black &&
		active_left.white == normal_left.white &&
		active_left.intermediate == normal_left.intermediate &&
		active_left.other == normal_left.other &&
		active_right.hash != normal_right.hash &&
		active_right.intermediate && !active_right.other;
	if (!active_valid) {
		ret = -ENODATA;
		goto out_restore;
	}
	if (raw_available)
		raw_drawn = wc_msaa_raw_hash(wc, store_global_base,
					     store_bytes, sample_drawn);
	if (double_buffer_probe) {
		wc_msaa_stage(wc, mode, "swap-image1");
		swap_ret = wc_msaa_select_display_locked(wc, 1);
		if (swap_ret) {
			ret = swap_ret;
			goto out_restore;
		}
		display_image1 = true;
		image1_presented = true;
		stable_active = wc_msaa_misr_stable(wc, &misr_active);
		if (!stable_before || !stable_active || misr_before == misr_active) {
			ret = -ENODATA;
			goto out_restore;
		}

		wc_msaa_stage(wc, mode, "swap-image0");
		swap_ret = wc_msaa_select_display_locked(wc, 0);
		if (swap_ret) {
			ret = swap_ret;
			goto out_restore;
		}
		display_image1 = false;
		display_restored = true;
	} else {
		stable_active = wc_msaa_misr_stable(wc, &misr_active);
	}

	cleanup_words = wc_msaa_build_cleanup(cleanup,
					      &wc->context3d.target,
					      wc->width, cleanup_height);
	if (!cleanup_words) {
		ret = -EINVAL;
		goto out_restore;
	}
	wc_msaa_stage(wc, mode, "cleanup");
	cleanup_ret = wc_msaa_submit_le_words_locked(wc, cleanup,
						     cleanup_words);
	if (!cleanup_ret)
		cleanup_ret = wc_3d_render_finish_locked(wc);
	if (cleanup_ret) {
		ret = cleanup_ret;
		goto out_restore;
	}
	cleanup_done = true;
	if (raw_available)
		raw_cleaned = wc_msaa_raw_hash(wc, store_global_base,
					       store_bytes, sample_cleaned);
	stable_cleaned = wc_msaa_misr_stable(wc, &misr_cleaned);

out_restore:
	/* Never leave the experimental back image selected for scanout. */
	if (double_buffer_probe && display_image1 &&
	    !wc_engine_is_wedged(wc)) {
		wc_msaa_stage(wc, mode, "swap-image0-recovery");
		swap_ret = wc_msaa_select_display_locked(wc, 0);
		if (!swap_ret) {
			display_image1 = false;
			display_restored = true;
		} else if (!ret) {
			ret = swap_ret;
		}
	}

	/* Hidden MS tags must be retired before resolver/link teardown. */
	if (ms_touched && !cleanup_done && !wc_engine_is_wedged(wc)) {
		cleanup_words = wc_msaa_build_cleanup(
			cleanup, &wc->context3d.target, wc->width,
			cleanup_height);
		if (!cleanup_words)
			cleanup_ret = -EINVAL;
		else
			cleanup_ret = wc_msaa_submit_le_words_locked(
				wc, cleanup, cleanup_words);
		if (!cleanup_ret)
			cleanup_ret = wc_3d_render_finish_locked(wc);
		if (!cleanup_ret)
			cleanup_done = true;
	}
	if (!ret && cleanup_ret)
		ret = cleanup_ret;

	if (table_1a_touched && !wc_engine_is_wedged(wc)) {
		wc_msaa_stage(wc, mode, "table-10");
		table_ret = wc_msaa_submit_exec_table_locked(wc, 0x10);
		if (!table_ret)
			table_10_restored = true;
	}
	if (!ret && table_ret)
		ret = table_ret;

	/* A wedged board can machine-check on the first recovery read/write. */
	if (have_registers && !wc_engine_is_wedged(wc)) {
		wc_msaa_stage(wc, mode, "routing-restore");
		wc_msaa_restore_routing(wc, link_reg, saved_resolver,
					saved_link);

		restore[4] = saved_msctrl;
		restore[6] = saved_rd_base;
		restore[7] = saved_wr_base;
		restore_ret = wc_msaa_submit_words_locked(
			wc, restore, ARRAY_SIZE(restore));
		if (!restore_ret)
			restore_ret = wc_3d_render_finish_locked(wc);
		if (!restore_ret && !wc_engine_is_wedged(wc)) {
			wc_msaa_snapshot_registers(
				wc, link_reg, &restored_resolver,
				restored_link, &restored_msctrl,
				&restored_rd_base, &restored_wr_base);
			if (restored_resolver != saved_resolver ||
			    restored_msctrl != saved_msctrl ||
			    restored_rd_base != saved_rd_base ||
			    restored_wr_base != saved_wr_base ||
			    memcmp(restored_link, saved_link,
				   sizeof(restored_link)))
				restore_ret = -EIO;
		}
	}

	if (have_image && !wc_engine_is_wedged(wc)) {
		wc_msaa_stage(wc, mode, "image-restore");
		wc_msaa_capture_panels(wc, draw_image_base, capture,
				       &off_left, &off_right);
		memcpy_toio(wc->fb + wc->img0, snapshot0, snapshot_bytes);
		(void)readb(wc->fb + wc->img0 + snapshot_bytes - 1);
		memcpy_toio(wc->fb + wc->img1, snapshot1, snapshot_bytes);
		(void)readb(wc->fb + wc->img1 + snapshot_bytes - 1);
		memcpy_fromio(capture, wc->fb + wc->img0, snapshot_bytes);
		image0_exact = !memcmp(snapshot0, capture, snapshot_bytes);
		memcpy_fromio(capture, wc->fb + wc->img1, snapshot_bytes);
		image1_exact = !memcmp(snapshot1, capture, snapshot_bytes);
		image_restored = image0_exact && image1_exact;
		stable_restored = wc_msaa_misr_stable(wc, &misr_restored);
		/* The next real client must reinstall ordinary output state. */
		wc->context3d.bootstrap_emitted = false;
		wc->context3d.execute_table_emitted = false;
		wc->context3d.machine_3d = true;
	}
	if (!ret && restore_ret)
		ret = restore_ret;

out_report:
	seq_printf(m,
		   "phase2 mode=%d layout %ux%u probe_h=%u cleanup_h=%u double=%u draw-base=%08x image1=%08x store-base=%08x base_tile=%x pitch=%u rows=%u blocks=%u store=%08x msbase=%08x normal_words=%u ms_words=%u cleanup_words=%u\n",
		   mode, wc->width, wc->height, WC_MSAA_PROBE_HEIGHT,
		   cleanup_height, double_buffer_probe, draw_image_base, wc->img1,
		   store_global_base, base_tile, pitch, rows, blocks, store_bytes,
		   msbase,
		   normal_words, ms_words, cleanup_words);
	seq_printf(m,
		   "routing link-route=%08x color=%08x alpha=%08x mode4=%08x saved resolver=%08x links=%08x,%08x,%08x,%08x msctrl=%08x rd=%08x wr=%08x\n",
		   WC_MSAA_LINK_ROUTE, WC_MSAA_COLOR_ROUTE,
		   WC_MSAA_ALPHA_ROUTE, WC_MSAA_MODE_4X, saved_resolver,
		   saved_link[0], saved_link[1], saved_link[2], saved_link[3],
		   saved_msctrl, saved_rd_base, saved_wr_base);
	seq_printf(m,
		   "normal left hash=%08x black=%u white=%u intermediate=%u other=%u right hash=%08x black=%u white=%u intermediate=%u other=%u valid=%u\n",
		   normal_left.hash, normal_left.black, normal_left.white,
		   normal_left.intermediate, normal_left.other,
		   normal_right.hash, normal_right.black, normal_right.white,
		   normal_right.intermediate, normal_right.other, normal_valid);
	seq_printf(m,
		   "active resolver=%08x links=%08x,%08x,%08x,%08x left hash=%08x black=%u white=%u intermediate=%u other=%u right hash=%08x black=%u white=%u intermediate=%u other=%u valid=%u\n",
		   active_resolver, active_link[0], active_link[1], active_link[2],
		   active_link[3], active_left.hash, active_left.black,
		   active_left.white, active_left.intermediate, active_left.other,
		   active_right.hash, active_right.black, active_right.white,
		   active_right.intermediate, active_right.other, active_valid);
	seq_printf(m,
		   "presentation image1-presented=%u display0-restored=%u swap-ret=%d\n",
		   image1_presented, display_restored, swap_ret);
	seq_printf(m,
		   "resolver-off left hash=%08x black=%u white=%u intermediate=%u other=%u right hash=%08x black=%u white=%u intermediate=%u other=%u\n",
		   off_left.hash, off_left.black, off_left.white,
		   off_left.intermediate, off_left.other, off_right.hash,
		   off_right.black, off_right.white, off_right.intermediate,
		   off_right.other);
	seq_printf(m,
		   "raw valid=%u before=%08x initialized=%08x drawn=%08x cleaned=%08x init-changed=%u draw-changed=%u cleanup-changed=%u\n",
		   raw_available, raw_before, raw_initialized, raw_drawn, raw_cleaned,
		   raw_before != raw_initialized, raw_initialized != raw_drawn,
		   raw_drawn != raw_cleaned);
	seq_printf(m,
		   "misr before=%08x/%u normal=%08x/%u active=%08x/%u cleaned=%08x/%u restored=%08x/%u active-changed=%u restored-equal=%u\n",
		   misr_before, stable_before, misr_normal, stable_normal,
		   misr_active, stable_active, misr_cleaned, stable_cleaned,
		   misr_restored, stable_restored,
		   stable_normal && stable_active && misr_normal != misr_active,
		   stable_before && stable_restored &&
		   misr_before == misr_restored);
	seq_printf(m,
		   "restored resolver=%08x links=%08x,%08x,%08x,%08x msctrl=%08x rd=%08x wr=%08x image-exact=%u image0-exact=%u image1-exact=%u display0-restored=%u cleanup-done=%u table10-restored=%u cleanup-ret=%d table-ret=%d swap-ret=%d restore-ret=%d ret=%d wedged=%u\n",
		   restored_resolver, restored_link[0], restored_link[1],
		   restored_link[2], restored_link[3], restored_msctrl,
		   restored_rd_base, restored_wr_base, image_restored,
		   image0_exact, image1_exact, display_restored,
		   cleanup_done, table_10_restored, cleanup_ret, table_ret,
		   swap_ret, restore_ret, ret,
		   wc_engine_is_wedged(wc));
	wc_msaa_stage(wc, mode, ret ? "failed" : "done");
	wc_dma_unlock(wc);
out_free:
	kvfree(command_storage);
	kvfree(capture);
	kvfree(snapshot);
	return ret;
}

/* ---- ABI 1.39 native-window four-sample lifetime ----------------------- */

static u64 wc_msaa_target_end(const struct wc3d_target *target)
{
	if (!target->valid)
		return 0;
	return (u64)target->global_byte_offset + target->total_bytes;
}

static int wc_msaa_plan_locked(struct wildcat_device *wc,
			       struct wc3d_msaa_layout *layout, u32 samples)
{
	struct pci_dev *pdev = to_pci_dev(wc->drm.dev);
	u64 reserved_end;

	/* `target.alpha_buffer` is only the bootstrap default, not a separate
	 * allocation.  The owning multisample visual is XRGB and its typed fragment frames
	 * are independently pinned to no destination alpha, so the module-wide
	 * ability to expose ordinary RGBA visuals must not disable this lifetime. */
	if (!wc->truecolor || wc->num_cougars != 2 ||
	    !wc->indirect_exec_enabled || !wc->context3d.display_target.valid ||
	    !wc->context3d.private_target.valid ||
	    wc->context3d.target.explicit_base || wc->context3d.target_owner ||
	    wc->render_target_count ||
	    wc->context3d.target.width != wc->width ||
	    wc->context3d.target.height != wc->height ||
	    wc->context3d.target.stride != wc->stride_px ||
	    !wc->context3d.double_buffered)
		return -EOPNOTSUPP;

	reserved_end = max(wc_msaa_target_end(&wc->context3d.display_target),
			   wc_msaa_target_end(&wc->context3d.private_target));
	if (wc3d_plan_msaa_store(layout, wc->width, wc->height,
				 wc->num_cougars, samples,
				 pci_resource_len(pdev, 0), reserved_end))
		return -ENOSPC;
	return 0;
}

static int wc_msaa_submit_state_locked(struct wildcat_device *wc, u32 msctrl)
{
	struct wc_msaa_emit_state emit = {
		.dst = wc->dmabuf,
	};
	struct wc3d_writer writer = {
		.emit_word = wc_msaa_emit_le,
		.opaque = &emit,
		.capacity = WC_DMABUF_SIZE / sizeof(__le32),
	};
	int ret;

	if (wc3d_build_msaa_state(&writer, WC_CG_ROUTING_BROADCAST, msctrl, NULL) ||
	    writer.count != emit.index ||
	    writer.count != WC3D_MSAA_STATE_WORDS)
		return -EIO;
	ret = __wc_dma_run_locked(wc, wc->dmabuf_bus,
				  writer.count * sizeof(__le32),
				  WC_TBUS_FIFO, 0);
	if (ret)
		return ret;
	return wc_3d_render_finish_locked(wc);
}

static int wc_msaa_restore_registers_locked(struct wildcat_device *wc)
{
	u32 restore[10] = {
		WC_CG_PACKET_HEADER(9), WC_CG_ENVELOPE_OPEN_TOKEN, WC_CG_ENVELOPE_OPEN, WC_CG_LOAD(0x63, CG_MSCTRL),
		wc->context3d.msaa_saved_msctrl,
		WC_CG_LOAD_RANGE(0x64, CG_MSBUFRDBASE, CG_MSBUFWRTBASE),
		wc->context3d.msaa_saved_rd_base,
		wc->context3d.msaa_saved_wr_base,
		WC_CG_ENVELOPE_CLOSE, WC_CG_ENVELOPE_CLOSE_TOKEN,
	};
	int ret;

	ret = wc_msaa_submit_words_locked(wc, restore, ARRAY_SIZE(restore));
	if (ret)
		return ret;
	return wc_3d_render_finish_locked(wc);
}

static void wc_msaa_clear_context_locked(struct wildcat_device *wc)
{
	wc->context3d.msaa_active = false;
	wc->context3d.msaa_owner = NULL;
	wc->context3d.msaa_layout = (struct wc3d_msaa_layout) { 0 };
	wc->context3d.msaa_msctrl = 0;
	wc->context3d.msaa_saved_resolver = 0;
	memset(wc->context3d.msaa_saved_link, 0,
	       sizeof(wc->context3d.msaa_saved_link));
	wc->context3d.msaa_saved_msctrl = 0;
	wc->context3d.msaa_saved_rd_base = 0;
	wc->context3d.msaa_saved_wr_base = 0;
}

static int wc_msaa_enable_locked(struct wildcat_device *wc,
				 struct drm_file *file, u32 samples)
{
	struct wc3d_msaa_layout layout;
	u32 active_link[4] = { 0 }, active_resolver = 0;
	bool routing_enabled = false;
	int ret, restore_ret = 0;

	if (wc->context3d.msaa_active)
		return wc->context3d.msaa_owner == file &&
			wc->context3d.msaa_layout.samples == samples ? 0 : -EBUSY;
	/*
	 * Both facilities own persistent device-global fragment storage.  A
	 * different GL context cannot silently invalidate an accumulation mirror.
	 */
	if (wc->context3d.accum_owner)
		return -EBUSY;
	/* The resolver targets the hidden display image.  It may only be acquired
	 * by the same file that owns that image-selection policy; otherwise one
	 * client could swap or release underneath another client's store. */
	if (wc->context3d.double_buffer_owner != file)
		return -EBUSY;
	ret = wc_msaa_plan_locked(wc, &layout, samples);
	if (ret)
		return ret;

	wc_ring_drain(wc);
	if (wc_engine_is_wedged(wc))
		return -EIO;
	wc_write_gsr(wc, wc->gsr_main);
	if (!wc->context3d.bootstrap_emitted) {
		u32 words, empty = 0;
		bool first, exec;

		/* The first-use SYSTEM image must precede MSAA's persistent
		 * store/routing setup. A first DRAW otherwise loads that image
		 * over live multisample state: cold quad/triangle comparisons
		 * fail, whereas acquiring MSAA after an ordinary batch passes. */
		ret = wc_3d_build_stream_locked(wc, wc->dmabuf,
			WC_DMABUF_SIZE / sizeof(__le32), &empty, 0, 0,
			false, false, WC_TC_EXEC_TRI, &words, &first, &exec);
		if (ret)
			return ret;
		ret = __wc_dma_run_locked(wc, wc->dmabuf_bus,
					  words * sizeof(__le32), WC_TBUS_FIFO, 0);
		if (ret)
			return ret;
		wc->context3d.machine_3d = true;
		wc_3d_state_queued_locked(wc, first, exec, WC_TC_EXEC_TRI);
	}
	ret = wc_3d_render_finish_locked(wc);
	if (ret)
		return ret;

	wc_msaa_snapshot_registers(
		wc, wc_msaa_link_reg, &wc->context3d.msaa_saved_resolver,
		wc->context3d.msaa_saved_link,
		&wc->context3d.msaa_saved_msctrl,
		&wc->context3d.msaa_saved_rd_base,
		&wc->context3d.msaa_saved_wr_base);
	if ((wc->context3d.msaa_saved_resolver & BIT(3)) ||
	    wc->context3d.msaa_saved_link[0] ||
	    wc->context3d.msaa_saved_link[1] ||
	    wc->context3d.msaa_saved_link[2] ||
	    wc->context3d.msaa_saved_link[3]) {
		wc_msaa_clear_context_locked(wc);
		return -EBUSY;
	}

	ret = wc_msaa_init_store_locked(wc, layout.base_tile, layout.pitch,
				layout.blocks_per_cougar, layout.samples);
	if (ret)
		goto fail;
	ret = wc_3d_render_finish_locked(wc);
	if (ret)
		goto fail;

	wc_msaa_enable_routing(wc, wc_msaa_link_reg,
			       wc->context3d.msaa_saved_resolver,
			       active_link, &active_resolver);
	routing_enabled = true;
	/*
	 * RHEL3 writes WC_MSAA_LINK_FIXED only while GSR selects the broadcast
	 * link route; it has no broadcast readback.  active_link[] is sampled
	 * after wc_msaa_enable_routing() restores gsr_main, so it must still
	 * match the saved per-pipe bank, not the value written through the
	 * broadcast bank.  The completed mode-3/mode-4 hardware oracles observe
	 * exactly this split (active resolver bit set, main-route links unchanged).
	 */
	if (!(active_resolver & BIT(3)) ||
	    memcmp(active_link, wc->context3d.msaa_saved_link,
		   sizeof(active_link))) {
		ret = -EIO;
		goto fail;
	}

	/* Storage/resolver lifetime is live, but GL_MULTISAMPLE starts disabled. */
	ret = wc_msaa_submit_state_locked(wc,
					wc3d_msaa_mode_disabled(samples));
	if (ret)
		goto fail;

	wc->context3d.msaa_layout = layout;
	wc->context3d.msaa_msctrl = wc3d_msaa_mode_disabled(samples);
	wc->context3d.msaa_owner = file;
	wc->context3d.msaa_active = true;
	drm_info(&wc->drm,
		 "native %ux MSAA: %ux%u store +%08x..+%08x, base %08x, owner acquired\n",
		 samples, wc->width, wc->height, layout.global_byte_offset,
		 layout.global_byte_offset + layout.total_bytes,
		 layout.base_word);
	return 0;

fail:
	/* No multisample primitive was admitted before ownership was published. */
	if (!wc_engine_is_wedged(wc) && routing_enabled)
		wc_msaa_restore_routing(wc, wc_msaa_link_reg,
					wc->context3d.msaa_saved_resolver,
					wc->context3d.msaa_saved_link);
	if (!wc_engine_is_wedged(wc))
		restore_ret = wc_msaa_restore_registers_locked(wc);
	wc_msaa_clear_context_locked(wc);
	return ret ? ret : restore_ret;
}

static int wc_msaa_disable_locked(struct wildcat_device *wc)
{
	u32 cleanup_words;
	u32 samples = wc->context3d.msaa_layout.samples;
	int ret = 0, cleanup_ret = 0, table_ret = 0, restore_ret = 0;
	bool routing_restored = false;

	if (!wc->context3d.msaa_active)
		return 0;

	wc_ring_drain(wc);
	if (wc_engine_is_wedged(wc))
		return -EIO;
	wc_write_gsr(wc, wc->gsr_main);
	cleanup_ret = wc_3d_render_finish_locked(wc);
	if (!cleanup_ret) {
		cleanup_words = wc_msaa_build_cleanup(
			wc->dmabuf, &wc->context3d.target,
			wc->context3d.target.width,
			wc->context3d.target.height);
		if (!cleanup_words)
			cleanup_ret = -EINVAL;
		else
			cleanup_ret = __wc_dma_run_locked(
				wc, wc->dmabuf_bus,
				cleanup_words * sizeof(__le32), WC_TBUS_FIFO, 0);
		if (!cleanup_ret)
			cleanup_ret = wc_3d_render_finish_locked(wc);
	}
	if (cleanup_ret)
		ret = cleanup_ret;

	if (!wc_engine_is_wedged(wc)) {
		table_ret = wc_msaa_submit_exec_table_locked(wc, 0x10);
		if (table_ret) {
			wc->context3d.execute_table_emitted = false;
			wc->context3d.execute_table_function = 0;
			if (!ret)
				ret = table_ret;
		}
	}

	if (!wc_engine_is_wedged(wc)) {
		wc_msaa_restore_routing(wc, wc_msaa_link_reg,
					wc->context3d.msaa_saved_resolver,
					wc->context3d.msaa_saved_link);
		routing_restored = true;
		restore_ret = wc_msaa_restore_registers_locked(wc);
		if (restore_ret && !ret)
			ret = restore_ret;
	}

	/* Releasing ownership requires the routing/base snapshot to be restored. */
	if (routing_restored && !restore_ret) {
		wc_msaa_clear_context_locked(wc);
		drm_info(&wc->drm,
			 "native %ux MSAA: store/resolver released%s\n",
			 samples,
			 ret ? " after recovered teardown error" : "");
	}
	return ret;
}

int wc_3d_set_msaa(struct wildcat_device *wc, struct drm_file *file,
		   u32 samples)
{
	const struct wildcat_file *priv = file->driver_priv;
	int ret;

	if (!wc->dma_ok || READ_ONCE(wc->dma_stopping))
		return -ENODEV;
	if (wc_engine_is_wedged(wc))
		return -EIO;
	if (wc->raw_dma_blocked ||
	    wc->ucode_mode != DRM_WILDCAT_UCODE_GEOMETRY)
		return -EOPNOTSUPP;
	if (samples != DRM_WILDCAT_MSAA_SAMPLES_NONE &&
	    samples != DRM_WILDCAT_MSAA_SAMPLES_4 &&
	    samples != DRM_WILDCAT_MSAA_SAMPLES_8 &&
	    samples != DRM_WILDCAT_MSAA_SAMPLES_16)
		return -EINVAL;

	mutex_lock(&wc->dma_mutex);
	if (priv->x11_suspended || wc_3d_target_color_only_locked(wc, file)) {
		ret = -EACCES;
		goto out;
	}
	if (wc->scanout_lease.active) {
		ret = -EBUSY;
		goto out;
	}
	wc_engine_lock(wc);
	/*
	 * Fast clear: this consumer can expose the colour planes to a reader that does
	 * NOT resolve a tag (the CPU BAR0 aperture), or it changes the target the
	 * tag belongs to.  Materialize first.
	 */
	wc_3d_fastclear_retire_locked(wc);
	if (READ_ONCE(wc->dma_stopping)) {
		ret = -ENODEV;
		goto out;
	}
	if (wc_engine_is_wedged(wc)) {
		ret = -EIO;
		goto out;
	}
	if (wc->context3d.msaa_active &&
	    wc->context3d.msaa_owner != file) {
		ret = -EBUSY;
		goto out;
	}
	ret = samples ? wc_msaa_enable_locked(wc, file, samples) :
		wc_msaa_disable_locked(wc);
out:
	wc_dma_unlock(wc);
	return ret;
}

int wc_3d_force_msaa_off(struct wildcat_device *wc)
{
	int ret;

	mutex_lock(&wc->dma_mutex);
	wc_engine_lock(wc);
	/*
	 * Fast clear: this consumer can expose the colour planes to a reader that does
	 * NOT resolve a tag (the CPU BAR0 aperture), or it changes the target the
	 * tag belongs to.  Materialize first.
	 */
	wc_3d_fastclear_retire_locked(wc);
	ret = wc_msaa_disable_locked(wc);
	if (ret && wc->context3d.msaa_active) {
		/* A failed cleanup whose routing/base restore nevertheless completed
		 * already cleared msaa_active.  Reaching this branch means hardware
		 * state is still unknown.  Refuse every later operation rather than
		 * publish an ordinary context over live resolver routing, then drop the
		 * closing file pointer unconditionally. */
		if (!wc_engine_is_wedged(wc) && !READ_ONCE(wc->dma_stopping))
			wc_engine_wedge(wc, "native MSAA teardown restore failed");
		wc_msaa_clear_context_locked(wc);
		wc->context3d.execute_table_emitted = false;
		wc->context3d.execute_table_function = 0;
	}
	wc_dma_unlock(wc);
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
	wc_engine_lock(wc);
	/*
	 * Fast clear: this consumer can expose the colour planes to a reader that does
	 * NOT resolve a tag (the CPU BAR0 aperture), or it changes the target the
	 * tag belongs to.  Materialize first.
	 */
	wc_3d_fastclear_retire_locked(wc);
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
		unsigned int i, row;
		u32 *bounce = wc->dmabuf;

		i = wc_image_write_hdr(bounce, dx, dy + ry, w, strip_rows,
				       WC_2D_PLANEMASK);
		for (row = 0; row < strip_rows; row++) {
			const u32 *source = pixels + (size_t)(ry + row) * w;

			wc_fb_row_to_dma(bounce + i, source, w,
					 DRM_FORMAT_HOST_XRGB8888);
			i += w;
		}
		bounce[i++] = cpu_to_le32(WC_CG_ENVELOPE_CLOSE);
		bounce[i++] = cpu_to_le32(WC_CG_ENVELOPE_CLOSE_TOKEN);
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
	wc_dma_unlock(wc);
	return ret;
}

/*
 * Full-target fragment clear.  It follows the current 3D target, so it covers
 * private pbuffers, single-buffered IMAGE0 and hidden IMAGE1 without exposing
 * a target address to userspace.  A clear may be the first 3D command: in that
 * case the builder installs the context/target bootstrap but deliberately
 * leaves the primitive execute table for the first DRAW.
 */
/*
 * Materialize an outstanding fast-clear tag and disarm it, then leave the
 * device in the state it would have been in had the clear been an ordinary
 * fill.  Caller holds dma_mutex.
 *
 * WHO MUST CALL THIS, and who deliberately must NOT.  Measured:
 *
 *   engine readback  - NO.  Proven to resolve a tag (an arm-only clear with no
 *                      fill reads back as the clear colour, every pixel).
 *   swap / present   - NO.  SCANOUT is proven to resolve a tag: with the colour
 *                      existing only as a tag, the display produced MISR
 *                      signatures bit-identical to an ordinary fill's, against a
 *                      passing positive control.  Retiring here would cost
 *                      arm+fill on every frame and make the fast clear a net regression.
 *   a later full-target clear - only when it cannot RE-ARM.  v1 arms the
 *                      whole target, so a clear that arms the union of the
 *                      buffers supersedes the old tag completely and skips the
 *                      fill; this is where the win comes from in a
 *                      clear-every-frame workload.  A clear that cannot carry
 *                      the armed buffers (stencil, a masked colour, another
 *                      file, fastclear turned off) materializes FIRST --
 *                      measured: an ordinary fill under an armed
 *                      tag leaves the expansion restoring RGB but not alpha,
 *                      and a narrower re-arm drops the deferred depth.
 *                      wc3d_fastclear_merge() is the rule; RHEL3
 *                      ICDClear@00010dd4 is the precedent.
 *   anything CPU-visible - YES.  A raw BAR0 aperture read does NOT resolve a
 *                      tag (`2048/2048 differ`), so 2D operations, uploads, CPU
 *                      mappings and the fbdev flush must see real planes.
 *   target / MSAA / double-buffer change, modeset, suspend, file close,
 *   teardown             - YES.  A tag must never outlive the target that armed
 *                      it or the file that owns it; the vendor's own leak is
 *                      exactly this, and rank 4 died with state outstanding
 *                      across a module reload.
 */
/*
 * Note that something wrote the programmed target.  A write into an explicit
 * render target lands in private memory and cannot have changed the back
 * buffer, so it must not make the presenting file's next swap believe there is
 * a new frame to show -- that swap would present a stale back buffer, which is
 * the black flash wc_3d_swap's undrawn check exists to avoid.
 * See docs/12-buffers-and-presentation.md section 12.2.6.
 *
 * Caller holds dma_mutex.
 */
static void wc_scanout_obj_replace(struct drm_gem_object **slot,
				   struct drm_gem_object *obj)
{
	struct drm_gem_object *old = *slot;

	if (obj)
		drm_gem_object_get(obj);
	*slot = obj;
	if (old)
		drm_gem_object_put(old);
}

static struct wc3d_target
wc_scanout_target_image_locked(struct wildcat_device *wc, u8 image)
{
	struct wc3d_target target = wc->context3d.shared_target;

	target.color_mode &= ~WC3D_COLOR_MODE_IMAGE1;
	target.clear_mode &= ~WC3D_COLOR_MODE_IMAGE1;
	if (image) {
		target.color_mode |= WC3D_COLOR_MODE_IMAGE1;
		target.clear_mode |= WC3D_COLOR_MODE_IMAGE1;
	}
	return target;
}

static void wc_scanout_lease_deactivate_locked(struct wildcat_device *wc,
					bool preserve_retired)
{
	struct wc_scanout_lease *lease = &wc->scanout_lease;

	lockdep_assert_held(&wc->dma_mutex);
	if (lease->target) {
		struct wildcat_file *priv = lease->producer->driver_priv;

		lease->target->frame_ready = false;
		lease->target->snapshot_seq = 0;
		priv->render_target_generation++;
	}
	lease->active = false;
	lease->master = NULL;
	lease->producer = NULL;
	lease->target = NULL;
	lease->state = WC_SCANOUT_FRAME_IDLE;
	wc_scanout_obj_replace(&lease->frame_obj, NULL);
	wc_scanout_obj_replace(&lease->presented_obj, NULL);
	if (!preserve_retired) {
		lease->retired_producer = NULL;
		wc_scanout_obj_replace(&lease->retired_obj, NULL);
		lease->retired_target = (struct wc3d_target) { 0 };
	}
	wc->context3d.target_generation++;
	wake_up_all(&wc->scanout_lease_wq);
}

void wc_scanout_lease_drop_locked(struct wildcat_device *wc)
{
	lockdep_assert_held(&wc->render_target_mutex);
	lockdep_assert_held(&wc->dma_mutex);
	if (wc->scanout_lease.active || wc->scanout_lease.retired_obj)
		wc->scanout_lease.revoked++;
	wc_scanout_lease_deactivate_locked(wc, false);
}

/* Wait until PRESENT consumes the previous ready frame. */
static int wc_scanout_lease_wait_draw(struct wildcat_device *wc,
				      struct drm_file *file)
{
	int ret;

	for (;;) {
		mutex_lock(&wc->dma_mutex);
		if (!wc->scanout_lease.active ||
		    wc->scanout_lease.producer != file ||
		    wc->scanout_lease.state != WC_SCANOUT_FRAME_READY) {
			wc_dma_unlock(wc);
			return 0;
		}
		wc_dma_unlock(wc);
		ret = wait_event_interruptible(
			wc->scanout_lease_wq,
			!READ_ONCE(wc->scanout_lease.active) ||
			READ_ONCE(wc->scanout_lease.state) != WC_SCANOUT_FRAME_READY);
		if (ret)
			return ret;
	}
}

static int wc_scanout_lease_draw_allowed_locked(struct wildcat_device *wc,
					 struct drm_file *file)
{
	struct wc_scanout_lease *lease = &wc->scanout_lease;

	if (!lease->active || lease->producer != file)
		return 0;
	if (lease->state == WC_SCANOUT_FRAME_READY)
		return -EBUSY;
	if (!lease->target || !lease->target->attached_obj)
		return -ESTALE;
	return 0;
}

/*
 * The physical IMAGE the programmed display descriptor writes: colour-mode
 * bit 24 (docs/12-buffers-and-presentation.md section 12.3.3).  Meaningful
 * only while no explicit target is programmed.  Caller holds dma_mutex.
 */
static unsigned int wc_3d_programmed_image_locked(const struct wildcat_device *wc)
{
	return (wc->context3d.target.color_mode & WC3D_COLOR_MODE_IMAGE1) ? 1 : 0;
}

void wc_3d_note_drawn_locked(struct wildcat_device *wc,
			     struct drm_file *file)
{
	struct wc_scanout_lease *lease = &wc->scanout_lease;
	struct wc_render_target *target = wc_render_target_bound(wc, file);

	/* All render writes meet here. A different producer invalidates the
	 * previous producer's partial-copy lineage, even on the shared IMAGE. */
	if (!wc->programmed_render_target) {
		unsigned int image = wc->context3d.target.explicit_base ? 2 :
			wc_3d_programmed_image_locked(wc);
		if (wc->snapshot_writer[image] != file) {
			wc->snapshot_writer[image] = file;
			wc->snapshot_generation[image]++;
		}
	}

	/*
	 * The completed-frame token describes the private target before this write.
	 * Consume it while holding the same mutex that serializes TEXCOPY: if the
	 * consumer wins the mutex it copies the complete frame first; if this write
	 * wins, the later copy is refused and consumes the staged GEM backing.
	 */
	if (target) {
		target->frame_ready = false;
		target->snapshot_seq = 0;
	}

	if (lease->active && lease->producer == file) {
		if (lease->state == WC_SCANOUT_FRAME_IDLE) {
			lease->frame_image = wc->context3d.draw_image;
			wc_scanout_obj_replace(&lease->frame_obj,
					   lease->target->attached_obj);
			lease->state = WC_SCANOUT_FRAME_DRAWING;
		}
		wc->context3d.drawn_images |= BIT(wc->context3d.draw_image & 1);
		return;
	}
	/* Once a retired object is reused for an explicit frame, its old display
	 * image no longer names that object's current contents. */
	if (lease->retired_obj && lease->retired_producer == file &&
	    target && target->attached_obj == lease->retired_obj) {
		lease->retired_producer = NULL;
		wc_scanout_obj_replace(&lease->retired_obj, NULL);
		lease->retired_target = (struct wc3d_target) { 0 };
	}
	if (!wc->context3d.explicit_programmed)
		wc->context3d.drawn_images |=
			BIT(wc_3d_programmed_image_locked(wc));
}

int wc_3d_fastclear_retire_locked(struct wildcat_device *wc)
{
	struct drm_file *owner = wc->context3d.fastclear_owner;
	u32 command_words;
	int ret;

	lockdep_assert_held(&wc->dma_mutex);
	if (!wc->context3d.fastclear.armed)
		return 0;
	/*
	 * If the engine is gone we cannot materialize.  Drop the tag rather than
	 * spin: the planes are already unreachable, and keeping it armed would
	 * only make every later consumer retry a submission that cannot work.
	 */
	if (!wc->dma_ok || READ_ONCE(wc->dma_stopping) ||
	    wc_engine_is_wedged(wc) ||
	    wc->ucode_mode != DRM_WILDCAT_UCODE_GEOMETRY) {
		wc->context3d.fastclear.armed = 0;
		wc->context3d.fastclear_owner = NULL;
		return -EIO;
	}

	wc_ring_drain(wc);
	wc_write_gsr(wc, wc->gsr_main);
	ret = wc_3d_build_fastclear_retire_locked(
		wc, wc->dmabuf, WC_DMABUF_SIZE / sizeof(__le32),
		&wc->context3d.target, &wc->context3d.fastclear,
		&command_words);
	if (ret) {
		/* Never leave a half-built frame: drop the tag and say so. */
		wc->context3d.fastclear.armed = 0;
		wc->context3d.fastclear_owner = NULL;
		return ret;
	}
	ret = __wc_dma_run_locked(wc, wc->dmabuf_bus,
				  command_words * sizeof(__le32),
				  WC_TBUS_FIFO, 0);
	/*
	 * Retire the bookkeeping whatever the submission did.  A tag we believe
	 * is armed but cannot materialize is strictly worse than one we have
	 * forgotten: every later consumer would retry the same failing frame.
	 */
	wc->context3d.fastclear.armed = 0;
	wc->context3d.fastclear_owner = NULL;
	if (ret)
		return ret;
	wc->context3d.machine_3d = true;
	wc_3d_note_drawn_locked(wc, owner);
	wc->context3d.fastclear_retired_count++;
	drm_dbg(&wc->drm, "FASTCLEAR retired: %u words\n", command_words);
	return 0;
}

/*
 * The DRAW-side materialize (the submit and copy ioctls call this before they
 * run).  Remember that a draw had to pay for the tag: under fastclear=2 the
 * next clears of this context go the ordinary ring way (see wc_3d_clear).
 */
int wc_3d_fastclear_retire(struct wildcat_device *wc)
{
	int ret;

	mutex_lock(&wc->dma_mutex);
	wc_engine_lock(wc);
	if (wc->context3d.fastclear.armed)
		wc->context3d.fastclear_draw_retired = true;
	ret = wc_3d_fastclear_retire_locked(wc);
	wc_dma_unlock(wc);
	return ret;
}

bool wc_3d_target_color_only_locked(const struct wildcat_device *wc,
				  const struct drm_file *file)
{
	const struct wildcat_file *priv = file->driver_priv;

	/* A suspended X client keeps the colour-only rule on either door: the
	 * legacy binding records it, and an ABI 1.119 extent is policed by the
	 * suspension itself. */
	return (wc->context3d.target_owner == file &&
		wc->context3d.target_owner_color_only) ||
	       (priv && priv->render_target && priv->x11_suspended);
}

/* Both binding locks serialize updates. A render node can only name its
 * own object. A primary-node X11 client may hold an independent extent
 * (ABI 1.119); every other primary-node object uses the legacy binding. */
struct wc_render_target *wc_render_target_bound(struct wildcat_device *wc,
					       const struct drm_file *file)
{
	const struct wildcat_file *priv;

	if (!file)
		return NULL;
	priv = file->driver_priv;
	if (priv->render_target || file->minor->type == DRM_MINOR_RENDER)
		return priv->render_target;
	if (wc->bound_render_target && wc->bound_render_target->owner == file)
		return wc->bound_render_target;
	return NULL;
}

u64 wc_3d_target_generation_locked(struct wildcat_device *wc,
				   const struct drm_file *file)
{
	const struct wildcat_file *priv = file->driver_priv;

	if (priv->render_target || file->minor->type == DRM_MINOR_RENDER)
		return priv->render_target_generation;
	return wc->context3d.target_generation;
}

/* The display IMAGE selector and private target are device-global.  See
 * docs/12-buffers-and-presentation.md sections 12.2 and 12.10.5: a second
 * file can otherwise write another client's target or present its frame. */
bool wc_3d_display_write_allowed_locked(struct wildcat_device *wc,
					struct drm_file *file)
{
	const struct wildcat_file *priv = file->driver_priv;

	/*
	 * A render-node file is never allowed to select the display target.  Its
	 * only writable destination is an explicit private target that the same
	 * drm_file bound through the ABI 1.57 object interface.
	 */
	if (file->minor && file->minor->type == DRM_MINOR_RENDER)
		return priv->render_target != NULL;
	/* An X11 client holding its own extent writes only that. Depth and
	 * stencil are policed by wc_3d_target_color_only_locked(). */
	if (priv->render_target)
		return true;
	if (priv->x11_suspended)
		return wc_3d_target_color_only_locked(wc, file);
	if (wc->context3d.target_owner) {
		if (wc->context3d.target_owner == file)
			return true;
		/*
		 * Another file's explicit target is private memory inside the
		 * pbuffer reservation, disjoint from both display images.  A
		 * render-node binding never bars the presenting file from the
		 * display. Nor does an ABI 1.111 keep-bind, which leaves
		 * the shared target and its buffering as they are; only a
		 * legacy primary-node bind holds the sole binding.
		 */
		if (!wc->context3d.target_owner_coexists)
			return false;
	}
	if (wc->context3d.double_buffer_owner)
		return wc->context3d.double_buffer_owner == file;
	if (priv->x11_client)
		return wc_3d_hidden_draw_has(wc, file);
	if (wc->context3d.hidden_draw_count)
		return wc_3d_hidden_draw_has(wc, file);
	return true;
}

/*
 * IMAGE1 routing is a property of the shared display target: it says which of
 * the two scanout images the presenting file draws into.  An explicit render
 * target is private memory and has no second image, so a swap must not touch
 * its descriptor -- only the programmed copy is refreshed, and only when the
 * shared target is what is programmed.
 *
 * Caller holds dma_mutex.
 */
/*
 * The shared display descriptor routed to the DISPLAYED image instead of the
 * drawn one: GL_FRONT of the exclusive double-buffer owner (ABI 1.112).  The
 * IMAGE1 bit is the only difference -- colour-mode bit 24 selects the image a
 * draw, a clear and a read frame address (section 12.3.3).
 *
 * Caller holds dma_mutex.
 */
static struct wc3d_target wc_3d_front_target_locked(const struct wildcat_device *wc)
{
	struct wc3d_target target = wc->context3d.shared_target;

	target.color_mode &= ~WC3D_COLOR_MODE_IMAGE1;
	target.clear_mode &= ~WC3D_COLOR_MODE_IMAGE1;
	if (wc->context3d.display_image) {
		target.color_mode |= WC3D_COLOR_MODE_IMAGE1;
		target.clear_mode |= WC3D_COLOR_MODE_IMAGE1;
	}
	return target;
}

/* Refresh the programmed copy of whichever descriptor is selected. */
static void wc_3d_reprogram_locked(struct wildcat_device *wc)
{
	if (wc->programmed_render_target)
		wc->context3d.target = wc->programmed_render_target->layout;
	else if (wc->context3d.explicit_programmed)
		wc->context3d.target = wc->context3d.explicit_target;
	else if (wc->context3d.front_programmed)
		wc->context3d.target = wc_3d_front_target_locked(wc);
	else
		wc->context3d.target = wc->context3d.shared_target;
}

/*
 * Does `file` draw into the displayed image (ABI 1.112)?  Only the exclusive
 * owner of a double-buffered display with two distinct images, outside MSAA
 * (whose resolver writes the drawn image) and outside a scanout lease.
 *
 * Caller holds dma_mutex.
 */
static bool wc_3d_draws_front_locked(const struct wildcat_device *wc,
				     const struct drm_file *file)
{
	const struct wildcat_file *priv = file ? file->driver_priv : NULL;

	return priv && priv->draw_front &&
	       wc->context3d.double_buffer_owner == file &&
	       wc->context3d.double_buffered && !wc->context3d.msaa_active &&
	       wc->context3d.display_image <= 1 &&
	       wc->context3d.draw_image <= 1 &&
	       wc->context3d.display_image != wc->context3d.draw_image &&
	       !(wc->scanout_lease.active && wc->scanout_lease.producer == file);
}

static void wc_3d_shared_image1_locked(struct wildcat_device *wc, bool image1)
{
	wc->context3d.shared_target.color_mode &= ~WC3D_COLOR_MODE_IMAGE1;
	wc->context3d.shared_target.clear_mode &= ~WC3D_COLOR_MODE_IMAGE1;
	if (image1) {
		wc->context3d.shared_target.color_mode |= WC3D_COLOR_MODE_IMAGE1;
		wc->context3d.shared_target.clear_mode |= WC3D_COLOR_MODE_IMAGE1;
	}
	wc_3d_reprogram_locked(wc);
}

/*
 * The destination `file` draws into, whatever is programmed at this instant.
 * A render node uses its own layout, except while it holds the scanout lease.
 *
 * Caller holds dma_mutex.
 */
struct wc3d_target wc_3d_target_for_locked(struct wildcat_device *wc,
					   struct drm_file *file)
{
	struct wc_render_target *target = wc_render_target_bound(wc, file);

	if (wc->scanout_lease.active && wc->scanout_lease.producer == file)
		return wc->context3d.shared_target;
	if (target && target->layout.valid)
		return target->layout;
	if (wc->context3d.target_owner && wc->context3d.target_owner == file)
		return wc->context3d.explicit_target;
	if (wc_3d_draws_front_locked(wc, file))
		return wc_3d_front_target_locked(wc);
	return wc->context3d.shared_target;
}

/* Caller holds dma_mutex. */
static bool wc_3d_can_select_behind_swap_locked(struct wildcat_device *wc)
{
	unsigned long flags;
	bool ready;

	if (!READ_ONCE(param_target_switch_queued) ||
	    READ_ONCE(param_swap_queue) || !wc->ring_ok ||
	    READ_ONCE(wc->dma_stopping) || wc_engine_is_wedged(wc) ||
	    !wc->context3d.double_buffer_owner ||
	    wc->context3d.fastclear.armed || wc->context3d.msaa_active)
		return false;

	/*
	 * The default SWAP drained and fragment-finished the outgoing shared
	 * target BEFORE parking this FILL. No pixel work remains to finish.
	 * Only the display-select FILL may be in the ring: later private CLEAR
	 * and DRAW packets can chain behind it, just as a shared target's do.
	 * Selection here changes CPU descriptors, not hardware registers.
	 *
	 * Inspect the hold under irq_lock: it may be released immediately
	 * afterwards, but dma_mutex excludes another producer, and appending
	 * still preserves FILL-before-draw ordering in either case. Never use
	 * this shortcut for a queued/unflushed frame or an armed clear tag.
	 */
	spin_lock_irqsave(&wc->irq_lock, flags);
	ready = wc->ring_held && wc->ring_held_flushed &&
		wc->ring_held_fresh && wc->ring_tail == wc->ring_held_pos &&
		wc->ring_head == wc->ring_held_pos + 1;
	spin_unlock_irqrestore(&wc->irq_lock, flags);
	return ready;
}

/*
 * Program `file`'s own destination before its commands are built. The two
 * destinations live in disjoint memory -- wc3d_plan_target() places the
 * private reservation after every display span -- so this selects between
 * them and allocates nothing.
 *
 * With no render target bound the shared descriptor is always the programmed
 * one and this is a struct copy, which is also how a swap's IMAGE1 routing
 * reaches the builders. See docs/12-buffers-and-presentation.md section 12.2.6.
 * Caller holds dma_mutex.
 */
static int __wc_3d_select_locked(struct wildcat_device *wc, bool want_explicit,
				 bool want_front, struct wc_render_target *render)
{
	unsigned long irq_flags;
	ktime_t start, drained;
	u64 seq;
	int ret;

	if (want_explicit)
		want_front = false;
	if (want_explicit != wc->context3d.explicit_programmed ||
	    render != wc->programmed_render_target) {
		if (render && render->initialized && !wc->context3d.explicit_programmed &&
		    wc_3d_can_select_behind_swap_locked(wc)) {
			wc->context3d.explicit_programmed = true;
			wc->context3d.front_programmed = false;
			wc->programmed_render_target = render;
			wc_3d_reprogram_locked(wc);
			wc->target_switch_queued++;
			wc_dmatrace(wc, WC_DT_SELECT, 0, 1, 0,
				    (u32)wc->context3d.target_generation, 2);
			return 0;
		}
		start = ktime_get();
		/*
		 * Changing the destination of the whole pipeline.  An armed
		 * fast-clear tag describes the outgoing target's planes and has
		 * to be materialized against it, and the previous producer must
		 * land before the next one writes somewhere else -- the same
		 * boundary an explicit bind takes below.
		 */
		wc_3d_fastclear_retire_locked(wc);
		if (READ_ONCE(wc->dma_stopping))
			return -ENODEV;
		if (wc_engine_is_wedged(wc))
			return -EIO;
		wc_ring_drain(wc);
		if (wc_engine_is_wedged(wc))
			return -EIO;
		drained = ktime_get();
		seq = wc->submit_seq_next;
		if (seq && wc->context3d.machine_3d) {
			wc_write_gsr(wc, wc->gsr_main);
			ret = wc_3d_render_finish_locked(wc);
			if (ret)
				return ret;
			spin_lock_irqsave(&wc->irq_lock, irq_flags);
			if (seq > wc->submit_seq_render_done)
				WRITE_ONCE(wc->submit_seq_render_done, seq);
			spin_unlock_irqrestore(&wc->irq_lock, irq_flags);
			wake_up_all(&wc->submit_wq);
		}
		wc->target_switch_count[want_explicit]++;
		wc->target_switch_drain_ns[want_explicit] +=
			ktime_to_ns(ktime_sub(drained, start));
		wc->target_switch_finish_ns[want_explicit] +=
			ktime_to_ns(ktime_sub(ktime_get(), drained));
		wc->context3d.explicit_programmed = want_explicit;
		wc->programmed_render_target = render;
		wc_dmatrace(wc, WC_DT_SELECT, 0, want_explicit, want_front,
			    (u32)wc->context3d.target_generation, 1);
	} else if (want_front != wc->context3d.front_programmed) {
		/*
		 * The other image of the same display target (ABI 1.112).  Every
		 * DRAW, CLEAR and read frame carries its own colour mode, and the
		 * ring keeps them in order, so nothing has to drain -- a swap
		 * re-routes the next draw the same way.  Only an armed fast-clear
		 * tag names the outgoing image's planes and is materialized
		 * there first.
		 */
		wc_3d_fastclear_retire_locked(wc);
		if (READ_ONCE(wc->dma_stopping))
			return -ENODEV;
		if (wc_engine_is_wedged(wc))
			return -EIO;
		wc->front_image_switches++;
	}
	if (want_front != wc->context3d.front_programmed)
		wc_dmatrace(wc, WC_DT_SELECT, 0, want_explicit, want_front,
			    (u32)wc->context3d.target_generation, 0);
	wc->context3d.front_programmed = want_front;
	wc_3d_reprogram_locked(wc);
	return 0;
}

/* Recycled extents must never disclose colour, depth or stencil from the
 * previous owner. Initializing on selection also covers direct READBACK and
 * a first partial DRAW without an application clear. */
static int wc_3d_init_render_target_locked(struct wildcat_device *wc,
					   struct wc_render_target *target)
{
	u32 words;
	bool first_use;
	int ret;

	wc_write_gsr(wc, wc->gsr_main);
	ret = wc_3d_build_clear_locked(wc, wc->dmabuf,
				       WC_DMABUF_SIZE / sizeof(__le32),
				       WC3D_CLEAR_COLOR | WC3D_CLEAR_DEPTH | WC3D_CLEAR_STENCIL,
				       0, WC_CG_DEPTH_MAX_VALUE, U32_MAX,
				       target->layout.alpha_buffer, 0xff00,
				       &words, &first_use);
	if (ret)
		return ret;
	ret = __wc_dma_run_locked(wc, wc->dmabuf_bus, words * sizeof(__le32),
				  WC_TBUS_FIFO, 0);
	if (ret)
		return ret;
	wc->context3d.machine_3d = true;
	wc_3d_state_queued_locked(wc, first_use, false, 0);
	ret = wc_3d_render_finish_locked(wc);
	if (!ret)
		target->initialized = true;
	return ret;
}

int wc_3d_select_target_locked(struct wildcat_device *wc,
			       struct drm_file *file)
{
	struct wc_render_target *render = wc_render_target_bound(wc, file);
	bool want_explicit;
	int ret;

	if (render && (!render->layout.valid ||
		       (wc->scanout_lease.active && wc->scanout_lease.producer == file)))
		render = NULL;
	want_explicit = render || (file && wc->context3d.target_owner == file);
	ret = __wc_3d_select_locked(wc, want_explicit,
				    !want_explicit && wc_3d_draws_front_locked(wc, file),
				    render);
	if (ret || !render || render->initialized)
		return ret;
	return wc_3d_init_render_target_locked(wc, render);
}

int wc_3d_release_render_target_locked(struct wildcat_device *wc,
				       struct wc_render_target *target,
				       bool closing)
{
	int ret = 0;

	if (!target || wc->programmed_render_target != target)
		return 0;
	if (!wc_engine_is_wedged(wc) && !READ_ONCE(wc->dma_stopping)) {
		wc_engine_lock(wc);
		ret = wc_3d_select_shared_locked(wc);
		if (!ret || !closing)
			return ret;
		if (!wc_engine_is_wedged(wc) && !READ_ONCE(wc->dma_stopping))
			wc_engine_wedge(wc, "render target close could not retire its work");
	}
	/* Work is unavailable on a wedged/stopping device. Drop the reference. */
	wc->programmed_render_target = NULL;
	wc->context3d.explicit_programmed = false;
	wc->context3d.front_programmed = false;
	wc_3d_reprogram_locked(wc);
	return ret;
}

/*
 * Program the shared display target.  SWAP, DOUBLE_BUFFER and the 2D engine
 * belong to whoever holds the display and can never write a private target, so
 * they select it outright rather than by file -- and they must select, because
 * otherwise a render client's descriptor stays programmed under them.  That is
 * what left DOUBLE_BUFFER refusing with -EOPNOTSUPP on target.explicit_base
 * after a render client exited.
 *
 * Caller holds dma_mutex.
 */
int wc_3d_select_shared_locked(struct wildcat_device *wc)
{
	return __wc_3d_select_locked(wc, false, false, NULL);
}

int wc_3d_prepare_modeset_locked(struct wildcat_device *wc)
{
	int ret;

	wc_engine_lock(wc);
	if (wc_engine_is_wedged(wc))
		return -EIO;
	ret = wc_3d_fastclear_retire_locked(wc);
	if (ret)
		return ret;
	wc_ring_drain(wc);
	if (wc_engine_is_wedged(wc))
		return -EIO;
	if (wc->context3d.machine_3d && wc->dma_ok &&
	    wc->ucode_mode == DRM_WILDCAT_UCODE_GEOMETRY) {
		wc_write_gsr(wc, wc->gsr_main);
		return wc_3d_render_finish_locked(wc);
	}
	wc_rop_wait(wc->regs);
	return 0;
}

int wc_3d_clear(struct wildcat_device *wc, struct drm_file *file,
		u32 buffers, u32 clear_color, u32 clear_depth,
		u32 color_write_mask, bool alpha_buffer, u32 stencil_word,
		u64 *out_seq)
{
	unsigned long flags;
	u32 command_words;
	u64 seq = 0;
	bool first_use;
	struct wc3d_fastclear_tag fc_tag = { 0 };
	struct wc3d_target fc_target;
	bool armed_tag = false;
	bool ring_clear;
	unsigned int slot = 0;
	__le32 *dst;
	u32 dst_words;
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

retry_lease:
	ret = wc_scanout_lease_wait_draw(wc, file);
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
	if (wc->context3d.msaa_active &&
	    wc->context3d.msaa_owner != file) {
		ret = -EBUSY;
		goto out;
	}
	if ((buffers & ~WC3D_CLEAR_COLOR) &&
	    wc_3d_target_color_only_locked(wc, file)) {
		ret = -EACCES;
		goto out;
	}
	if (!wc_3d_display_write_allowed_locked(wc, file)) {
		ret = file->minor && file->minor->type == DRM_MINOR_RENDER ?
			-EACCES : -EBUSY;
		goto out;
	}
	ret = wc_scanout_lease_draw_allowed_locked(wc, file);
	if (ret == -EBUSY) {
		wc_dma_unlock(wc);
		goto retry_lease;
	}
	if (ret)
		goto out;
	wc_engine_lock(wc);
	ret = wc_3d_select_target_locked(wc, file);
	if (ret)
		goto out;
	if (wc->context3d.draw_image > 1) {
		ret = -EOPNOTSUPP;
		goto out;
	}

	/*
	 * A clear under an ARMED tag.  Either this clear re-arms with the
	 * union of the buffers (carrying the armed values for the ones it does
	 * not clear itself -- byte-identical to the combined clear the hardware
	 * has proved), or the tag is materialized FIRST, the way RHEL3
	 * ICDClear@00010dd4 orders CGFastClearBufferedCleanupWindow before any
	 * clear CGLoadFastClearStructure refused.  An ordinary fill run under
	 * an armed tag corrupts the alpha plane of the later expansion, and a
	 * narrower re-arm drops the deferred buffers it no longer carries; both
	 * measured (tests/probe/glwcfcalpha).  The rule itself lives
	 * in wc3d_fastclear_merge().
	 */
	if (wc->context3d.fastclear.armed) {
		u32 merged_alpha = alpha_buffer;

		if (param_fastclear && !param_fastclear_probe &&
		    !wc->context3d.msaa_active &&
		    wc->context3d.fastclear_owner == file &&
		    !wc3d_fastclear_merge(&wc->context3d.fastclear, &buffers,
					  &clear_color, &clear_depth,
					  &color_write_mask, &merged_alpha,
					  stencil_word))
			alpha_buffer = merged_alpha != 0;
		else
			wc_3d_fastclear_retire_locked(wc);
	}
	/*
	 * A RING job, exactly as DRAW is (wc_3d_submit): reserve a slot, build
	 * the stream into the slot's own coherent buffer, append.  The clear
	 * then chains behind whatever the engine still owes -- including an
	 * asynchronous swap's held display-select FILL -- instead of draining.
	 *
	 * That drain was measured (hold_waiters): a double-buffered
	 * game's first CLEAR of each frame slept in wc_swap_wait_release until
	 * the blanking edge -- 970 sleeps, 5.16 s, of one 44 s Quake III run,
	 * ~12% of its wall time -- and the time was invisible to a cycles
	 * profile, booked upstream as "app + state tracker".  Everything the
	 * old quiesced path guaranteed, the chain guarantees in order, the way
	 * it already does for DRAW; wc_write_gsr beside a live ring is what
	 * wc_3d_submit has always done.
	 *
	 * dma_ring=0 keeps the original drain + dedicated-CB path.
	 */
	ring_clear = wc->ring_ok && !READ_ONCE(wc->dma_stopping);
	if (ring_clear) {
		ret = wc_ring_reserve_locked(wc, &slot);
		if (ret)
			goto out;
		dst = (__le32 *)wc->slot_buf[slot];
		dst_words = WC_RING_SLOT_BYTES / sizeof(__le32);
	} else {
		wc_ring_drain(wc);
		if (wc_engine_is_wedged(wc)) {
			ret = -EIO;
			goto out;
		}
		dst = wc->dmabuf;
		dst_words = WC_DMABUF_SIZE / sizeof(__le32);
	}
	wc_write_gsr(wc, wc->gsr_main);
	first_use = !wc->context3d.bootstrap_emitted;
	fc_target = wc->context3d.target;
	fc_target.alpha_buffer = alpha_buffer;
	if (alpha_buffer) {
		fc_target.color_mode &= ~WC3D_FRAMEBUFFER_MODE_NO_ALPHA;
		fc_target.clear_mode &= ~WC3D_FRAMEBUFFER_MODE_NO_ALPHA;
	} else {
		fc_target.color_mode |= WC3D_FRAMEBUFFER_MODE_NO_ALPHA;
		fc_target.clear_mode |= WC3D_FRAMEBUFFER_MODE_NO_ALPHA;
	}
	/*
	 * Fast-clear ladder steps 3-5.  Default off.  Every probe mode is self-retiring
	 * (it always ends with the untag + CG_FASTCLREN disarm), so a tag can
	 * never outlive this ioctl; a mode that cannot be built falls straight
	 * back to the ordinary clear rather than emitting a partial frame.
	 */
	/*
	 * Fast-clear production path.  An eligible clear arms a tag instead of filling.
	 * A previously armed tag is not retired when this clear re-arms: v1 arms
	 * the whole target, and after the merge above the new tag carries every
	 * buffer the old one did, so it supersedes it completely.  That is where
	 * the win lives -- a clear-every-frame workload never pays a fill at all.
	 */
	ret = -EOPNOTSUPP;
	/*
	 * fastclear=2: a tag only pays when nothing draws before the present
	 * (the DRAW ioctl must otherwise materialize it behind a ring drain --
	 * a synchronous full-surface fill on the client's critical path, on
	 * EVERY frame of a game).  So once a draw has retired this context's
	 * tag, arm no more until a clear again reaches a present untouched
	 * (wc_3d_swap clears the flag).  fastclear=1 arms unconditionally (the
	 * glwcfcalpha probe arm), 0 never does.
	 */
	if (param_fastclear == 2 && wc->context3d.fastclear_draw_retired &&
	    !param_fastclear_probe)
		wc->context3d.fastclear_auto_skipped++;
	if (param_fastclear && !param_fastclear_probe &&
	    !(param_fastclear == 2 && wc->context3d.fastclear_draw_retired) &&
	    !wc->context3d.msaa_active &&
	    (!wc->context3d.fastclear_owner ||
	     wc->context3d.fastclear_owner == file) &&
	    !wc3d_fastclear_tag_init(&fc_tag, &fc_target, buffers, clear_color,
				     clear_depth, color_write_mask,
				     stencil_word)) {
		if (!wc_3d_build_fastclear_arm_locked(
			    wc, dst, dst_words,
			    &fc_target, &fc_tag, first_use, &command_words)) {
			armed_tag = true;
			ret = 0;
		}
	}
	/*
	 * Not re-armed after all (the merge was accepted but the tag or the arm
	 * frame was refused): the ordinary fill below must not run under the
	 * tag.  A no-op unless one is still armed.
	 */
	if (ret && wc->context3d.fastclear.armed)
		wc_3d_fastclear_retire_locked(wc);
	if (ret && param_fastclear_probe)
		ret = wc_3d_build_fastclear_probe_locked(
			wc, dst, dst_words,
			param_fastclear_probe, buffers, clear_color, clear_depth,
			color_write_mask, alpha_buffer, stencil_word,
			&command_words, &first_use);
	/*
	 * Say out loud which path built the stream.  Without this a probe that
	 * silently fell back to the ordinary fill is indistinguishable from a
	 * working tag clear -- both leave the right pixels in the framebuffer,
	 * and the fast-clear registers can carry a stale value from an earlier
	 * run, so neither the pixels nor the registers are a discriminator.
	 */
	if (param_fastclear_probe)
		drm_info(&wc->drm,
			 "FASTCLEAR probe mode %d: %s (%u words, colour %08x)\n",
			 param_fastclear_probe,
			 ret ? "REFUSED -> ordinary clear" : "built",
			 ret ? 0 : command_words, clear_color);
	if (ret)
		ret = wc_3d_build_clear_locked(
			wc, dst, dst_words,
			buffers, clear_color, clear_depth, color_write_mask,
			alpha_buffer, stencil_word, &command_words, &first_use);
	if (ret)
		goto out;
	if (ring_clear) {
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
		wc_ring_append_locked(wc, command_words * sizeof(__le32),
				      WC_TBUS_FIFO, WC_JOB_GEOMETRY, seq);
		spin_unlock_irqrestore(&wc->irq_lock, flags);
	} else {
		ret = __wc_dma_run_locked(wc, wc->dmabuf_bus,
					  command_words * sizeof(__le32),
					  WC_TBUS_FIFO, 0);
		if (ret)
			goto out;
	}
	wc->context3d.machine_3d = true;
	/*
	 * Publish ownership only AFTER the arm frame has actually been
	 * submitted.  The vendor does the same (Solaris sets its owner word
	 * downstream of ogl_ifb_fast_clear's success return); publishing first
	 * would let a consumer retire a tag the engine never saw.
	 */
	if (armed_tag) {
		wc->context3d.fastclear = fc_tag;
		wc->context3d.fastclear.armed = 1;
		wc->context3d.fastclear_armed_count++;
		wc->context3d.fastclear_owner = file;
		wc->context3d.fastclear_generation =
			wc->context3d.target_generation;
	}

	wc_3d_state_queued_locked(wc, first_use, false, 0);
	if (!ring_clear) {
		/* The dedicated run is synchronous: the engine consumed the
		 * stream before __wc_dma_run_locked returned, so the sequence
		 * publishes immediately.  A ring clear's sequence publishes
		 * from the reaper when its CB is consumed, like any DRAW. */
		seq = ++wc->submit_seq_next;
		spin_lock_irqsave(&wc->irq_lock, flags);
		if (seq > READ_ONCE(wc->submit_seq_dma_done))
			WRITE_ONCE(wc->submit_seq_dma_done, seq);
		spin_unlock_irqrestore(&wc->irq_lock, flags);
		wake_up_all(&wc->submit_wq);
	}
	*out_seq = seq;
	wc_3d_note_drawn_locked(wc, file);
	/* drm_dbg, NOT drm_info: this runs once per frame, and this board's
	 * console is ttyS0 at 9600 baud with ignore_loglevel, where a line this
	 * long is ~140 ms of synchronous output INSIDE the ioctl.  See the SWAP
	 * line in wc_3d_swap() for the measurement. */
	drm_dbg(&wc->drm,
		"CLEAR seq %llu: buffers %#x %s IMAGE%u colour %08x mask %08x depth %08x stencil %04x alpha %u%s\n",
		(unsigned long long)seq, buffers,
		wc->context3d.explicit_programmed ? "explicit target, mode" :
		wc->context3d.front_programmed ? "front" : "draw",
		wc_3d_programmed_image_locked(wc),
		clear_color, color_write_mask, clear_depth, stencil_word,
		alpha_buffer, first_use ? " (context bootstrap)" : "");
	ret = 0;
out:
	wc_dma_unlock(wc);
	return ret;
}

/*
 * Typed accumulation operation against the accumulation half of the current
 * kernel-owned target.  Unlike DRAW, this is synchronous: the vendor's
 * operation changes shared fragment state and glAccum's next operation may
 * immediately consume its result, so the ioctl includes the production
 * render-finished boundary before returning.
 */
int wc_3d_accum(struct wildcat_device *wc, struct drm_file *file,
		u32 context_cookie, u32 op, u32 factor_bits,
		const s32 clear[4], u32 color_write_mask,
		bool alpha_buffer, u32 x, u32 y, u32 width, u32 height,
		u64 *out_seq)
{
	const struct wildcat_file *priv = file->driver_priv;
	unsigned long flags;
	u32 command_words;
	u64 seq;
	bool operation_accepted = false;
	bool command_attempted = false;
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
	if (!context_cookie || op > WC3D_ACCUM_ADD || !width || !height)
		return -EINVAL;

	mutex_lock(&wc->dma_mutex);
	if (priv->x11_suspended || wc_3d_target_color_only_locked(wc, file)) {
		ret = -EACCES;
		goto failed;
	}
	if (wc->scanout_lease.active &&
	    wc->scanout_lease.producer == file) {
		ret = -EOPNOTSUPP;
		goto failed;
	}
	if (READ_ONCE(wc->dma_stopping)) {
		ret = -ENODEV;
		goto failed;
	}
	if (wc_engine_is_wedged(wc)) {
		ret = -EIO;
		goto failed;
	}
	/* The RHEL3 accumulation producer has no multisample-store arm. */
	if (wc->context3d.msaa_active) {
		ret = -EBUSY;
		goto failed;
	}
	/*
	 * The accumulation half is persistent device-global memory, unlike a
	 * self-contained draw packet.  CLEAR/LOAD establish one file owner and all
	 * later arithmetic must remain in that same transaction.
	 */
	if (wc->context3d.accum_owner &&
	    wc->context3d.accum_owner != file) {
		ret = -EBUSY;
		goto failed;
	}
	/*
	 * DRI contexts on one screen share a drm_file.  A different context may
	 * replace the whole store with CLEAR/LOAD, but it may never consume or
	 * incrementally alter the previous context's persistent contents.
	 */
	if (wc->context3d.accum_owner == file &&
	    wc->context3d.accum_cookie != context_cookie &&
	    op != WC3D_ACCUM_CLEAR && op != WC3D_ACCUM_LOAD) {
		ret = -EBUSY;
		goto failed;
	}
	if (!wc->context3d.accum_owner && op != WC3D_ACCUM_CLEAR &&
	    op != WC3D_ACCUM_LOAD) {
		ret = -EACCES;
		goto failed;
	}
	/* Hidden-window files draw IMAGE1 without owning presentation. The
	 * persistent accumulation owner/cookie checks above still apply. */
	if (wc->context3d.double_buffered &&
	    wc->context3d.double_buffer_owner != file &&
	    !wc_3d_hidden_draw_has(wc, file)) {
		ret = -EBUSY;
		goto failed;
	}
	/*
	 * An explicit target is a device-global reservation.  Only the file that
	 * bound it may alter either its colour or accumulation half.
	 */
	if (wc->context3d.target_owner && wc->context3d.target_owner != file &&
	    !wc->context3d.target_owner_coexists) {
		ret = -EBUSY;
		goto failed;
	}
	wc_engine_lock(wc);
	ret = wc_3d_select_target_locked(wc, file);
	if (ret)
		goto failed;
	if (wc->context3d.draw_image > 1) {
		ret = -EOPNOTSUPP;
		goto failed;
	}
	operation_accepted = true;

	wc_ring_drain(wc);
	if (wc_engine_is_wedged(wc)) {
		ret = -EIO;
		goto failed;
	}
	wc_write_gsr(wc, wc->gsr_main);
	ret = wc_3d_build_accum_locked(wc, wc->dmabuf,
		WC_DMABUF_SIZE / sizeof(__le32), op, factor_bits, clear,
		color_write_mask, alpha_buffer, x, y, width, height,
		&command_words, &first_use);
	if (ret)
		goto failed;
	command_attempted = true;
	ret = __wc_dma_run_locked(wc, wc->dmabuf_bus,
				  command_words * sizeof(__le32),
				  WC_TBUS_FIFO, 0);
	if (ret)
		goto failed;
	wc->context3d.machine_3d = true;
	wc_3d_state_queued_locked(wc, first_use, false, 0);

	seq = ++wc->submit_seq_next;
	spin_lock_irqsave(&wc->irq_lock, flags);
	if (seq > READ_ONCE(wc->submit_seq_dma_done))
		WRITE_ONCE(wc->submit_seq_dma_done, seq);
	spin_unlock_irqrestore(&wc->irq_lock, flags);
	wake_up_all(&wc->submit_wq);

	/*
	 * ICDAccumHW stops at the operation close and TCProcessRequestBuffer
	 * submits nothing after it, so the operation DMA above stops there too.
	 * Neither a generic dynamic-preamble tail in the same DMA nor a separate
	 * post-finish generic target restore made the RHEL3 MULT form leave the
	 * Sun engine idle; the Sun MULT/ADD form carries its own exact inline
	 * restore inside the operation's PassThrough bracket instead.
	 */
	ret = wc_3d_render_finish_locked(wc);
	if (ret)
		goto failed;
	spin_lock_irqsave(&wc->irq_lock, flags);
	if (seq > READ_ONCE(wc->submit_seq_render_done))
		WRITE_ONCE(wc->submit_seq_render_done, seq);
	spin_unlock_irqrestore(&wc->irq_lock, flags);
	*out_seq = seq;
	wc->accum_ops[op]++;
	if (op == WC3D_ACCUM_CLEAR || op == WC3D_ACCUM_LOAD) {
		wc->context3d.accum_owner = file;
		wc->context3d.accum_cookie = context_cookie;
	}
	if (op == WC3D_ACCUM_RETURN)
		wc_3d_note_drawn_locked(wc, file);
	wake_up_all(&wc->submit_wq);
	drm_dbg(&wc->drm,
		"ACCUM seq %llu: op %u rect %ux%u+%u+%u factor %08x mask %08x alpha %u%s\n",
		(unsigned long long)seq, op, width, height, x, y, factor_bits,
		color_write_mask, alpha_buffer,
		first_use ? " (context bootstrap)" : "");
	ret = 0;
	goto out;

failed:
	/*
	 * Once the operation has reached the DMA boundary its store effects are
	 * unknown on every error path, including a completion timeout.  Do not let
	 * either the old or replacement context consume a possibly partial mirror.
	 */
	if (command_attempted) {
		wc->context3d.accum_owner = NULL;
		wc->context3d.accum_cookie = 0;
	}
	if (operation_accepted)
		wc->accum_failures++;
out:
	wc_dma_unlock(wc);
	return ret;
}

void wc_3d_accum_release(struct wildcat_device *wc, struct drm_file *file,
			 u32 context_cookie)
{
	if (!context_cookie)
		return;
	mutex_lock(&wc->dma_mutex);
	if (wc->context3d.accum_owner == file &&
	    wc->context3d.accum_cookie == context_cookie) {
		wc->context3d.accum_owner = NULL;
		wc->context3d.accum_cookie = 0;
	}
	wc_dma_unlock(wc);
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
	*drain = cpu_to_le32(WC_POISON_WORD);
	*result = cpu_to_le32(WC_POISON_WORD);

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
	visibility = (raw & WC_CG_ADTST_RESET_VISIBILITY) >> 20;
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
 * DDX idle boundaries (proved producer semantics,
 * docs/08-command-stream.md section 8.8.19).  That trailer alone is a host-invisible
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
static int wc_3d_render_finish_chain_locked(struct wildcat_device *wc)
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

	WC_ENGINE_ASSERT(wc);
	ret = wc_3d_build_fragment_flush(command,
					 WC_FINISH_DRAIN_OFFSET /
					 sizeof(*command),
					 wc->num_cougars, &command_words);
	if (ret)
		return ret;
	*drain = cpu_to_le32(WC_POISON_WORD);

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

static bool param_finish_quiet_irq = true;
module_param_named(finish_quiet_irq, param_finish_quiet_irq, bool, 0644);
MODULE_PARM_DESC(finish_quiet_irq,
	"defer the routed Cougar IRQ through the render-finish flush/read chain (default on)");

/*
 * The finish chain ends in a device-to-host read of the Cougar's database,
 * issued once the fragment pipeline has drained.  A routed Cougar status read
 * from the vertical-retrace ISR that lands while that read executes can fail,
 * exactly as it does during an engine copy (docs/11-textures.md section 11.14.6).
 * The failure is transient -- the Cougar answers again a few tens of
 * microseconds later -- but the ISR latches it as a wedge.  Under a compositor
 * that keeps the vblank interrupt armed it struck one finish in a few thousand.
 *
 * So defer the routed IRQ for the chain, as a copy does, and lift it once the
 * read has completed.  The VRT leaf is level-driven: an edge that arrived
 * meanwhile asserts again when the source is re-armed.  When a copy already
 * holds the deferral, leave it to the witness that is running this finish.  A
 * held swap needs the VRT interrupt to be released and is never deferred.
 */
static int wc_3d_render_finish_locked(struct wildcat_device *wc)
{
	unsigned long flags;
	bool newly_wedged, deferred = false;
	int ret;

	if (READ_ONCE(param_finish_quiet_irq) && READ_ONCE(wc->irq_requested)) {
		spin_lock_irqsave(&wc->irq_lock, flags);
		if (!wc_engine_is_wedged(wc) && !wc->texcopy_irq_masked &&
		    !wc->ring_held) {
			wc->texcopy_irq_masked = true;
			wc->texcopy_masked_at = ktime_get();
			wc_intr_rearm(wc);
			deferred = true;
		}
		spin_unlock_irqrestore(&wc->irq_lock, flags);
	}
	ret = wc_3d_render_finish_chain_locked(wc);
	if (!deferred)
		return ret;
	spin_lock_irqsave(&wc->irq_lock, flags);
	if (wc_texcopy_irq_unmask_locked(wc, &newly_wedged)) {
		spin_unlock_irqrestore(&wc->irq_lock, flags);
		wc_engine_wedge_finish(wc, "deferred Cougar vblank update",
				       newly_wedged);
		return -EIO;
	}
	spin_unlock_irqrestore(&wc->irq_lock, flags);
	return ret;
}

/* Restore first-use geometry state without drawing or publishing a fence.
 * The ordered flush/read is required before returning to the 2D machine. */
int wc_dma_recovery_prime(struct wildcat_device *wc)
{
	u32 words, empty = 0;
	bool first, exec;
	int ret;

	mutex_lock(&wc->dma_mutex);
	if (wc_engine_is_wedged(wc)) {
		ret = -EIO;
		goto out;
	}
	wc_engine_lock(wc);
	wc_write_gsr(wc, wc->gsr_main);
	ret = wc_3d_build_stream_locked(wc, wc->dmabuf,
			WC_DMABUF_SIZE / sizeof(__le32), &empty, 0, 0,
			false, false, WC_TC_EXEC_TRI, &words, &first, &exec);
	if (!ret)
		ret = __wc_dma_run_locked(wc, wc->dmabuf_bus,
					 words * sizeof(__le32), WC_TBUS_FIFO, 0);
	if (!ret) {
		wc->context3d.machine_3d = true;
		wc_3d_state_queued_locked(wc, first, exec, WC_TC_EXEC_TRI);
		ret = wc_3d_render_finish_locked(wc);
	}
	if (!ret)
		ret = wc_restore_2d_machine_locked(wc);
	if (!ret)
		wc->recovery_needs_prime = false;
out:
	wc_dma_unlock(wc);
	return ret;
}

/*
 * Drain the fragment pipeline and publish the render-finished sequence for all
 * work submitted so far.  Serialized against every other engine producer.
 */
/*
 * Pacing for the drain-free FRAME: a producer that does not wait for frame
 * callbacks would otherwise queue frame after frame of draws and copies, and the
 * compositor's next target switch drains every one of them -- measured at 25 ms
 * of B.QS's own frame, under Dear ImGui with vsync off.  Wait, outside every
 * lock, until the producer's previous frame's copy has been consumed: one frame
 * in flight, as a second swap waits out the previous hold.  Bounded, and never
 * an error -- this is pacing, not ordering.
 */
static void wc_frame_throttle(struct wildcat_device *wc, u64 seq)
{
	ktime_t t0;

	if (READ_ONCE(wc->submit_seq_dma_done) >= seq)
		return;
	t0 = ktime_get();
	wc_ring_poll(wc);
	wait_event_timeout(wc->submit_wq,
		READ_ONCE(wc->submit_seq_dma_done) >= seq ||
		READ_ONCE(wc->dma_stopping) || wc_engine_is_wedged(wc),
		msecs_to_jiffies(100));
	wc->texcopy_frame_throttled++;
	wc->texcopy_frame_throttle_ns += ktime_to_ns(ktime_sub(ktime_get(), t0));
}

static int wc_3d_render_finish_common(struct wildcat_device *wc,
				      struct drm_file *file, u64 *out_seq,
				      bool frame_boundary)
{
	struct wc_render_target *target;
	unsigned long flags;
	u64 seq, throttle = 0;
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
	/*
	 * A FRAME right behind this producer's own queued SNAPSHOT COPY needs no
	 * drain: the copy follows every draw of the frame (any later write clears
	 * snapshot_seq), and the render finish that witnesses it publishes its
	 * sequence.  frame_ready keeps its meaning -- the target holds a complete
	 * frame -- because every reader of the live target drains first.  A
	 * scanout lease takes the full boundary: PRESENT reads its state.
	 */
	target = wc_render_target_bound(wc, file);
	if (frame_boundary && target && target->snapshot_seq &&
	    !(wc->scanout_lease.active && wc->scanout_lease.producer == file)) {
		*out_seq = target->snapshot_seq;
		throttle = target->frame_throttle_seq;
		target->frame_throttle_seq = target->snapshot_seq;
		target->snapshot_seq = 0;
		if (target->attached_obj)
			target->frame_ready = true;
		wc->texcopy_frame_unblocked++;
		ret = 0;
		goto out;
	}
	/* The drain below retires everything: nothing left to pace against. */
	if (frame_boundary && target)
		target->frame_throttle_seq = 0;
	wc_engine_lock(wc);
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
	if (frame_boundary && target && target->initialized && target->attached_obj)
		target->frame_ready = true;
	if (frame_boundary && wc->scanout_lease.active &&
	    wc->scanout_lease.producer == file &&
	    wc->scanout_lease.state == WC_SCANOUT_FRAME_DRAWING) {
		wc->scanout_lease.state = WC_SCANOUT_FRAME_READY;
		wake_up_all(&wc->scanout_lease_wq);
	}
	wake_up_all(&wc->submit_wq);
out:
	wc_dma_unlock(wc);
	if (throttle)
		wc_frame_throttle(wc, throttle);
	return ret;
}

int wc_3d_render_finish(struct wildcat_device *wc, struct drm_file *file,
			u64 *out_seq)
{
	return wc_3d_render_finish_common(wc, file, out_seq, false);
}

int wc_3d_frame_finish(struct wildcat_device *wc, struct drm_file *file,
		       u64 *out_seq)
{
	return wc_3d_render_finish_common(wc, file, out_seq, true);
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
 * (docs/11-textures.md section 11.2.2).  One transfer then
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
				u32 address, u32 load_mask, u32 map_format,
				u32 host_format, const void *texels)
{
	const struct wc3d_tex_format *f = wc3d_tex_format(host_format);
	const u8 *src = texels;
	u64 left;
	bool first = true;
	int ret;

	if (!f)
		return -EINVAL;
	left = (u64)width * height * depth * f->host_bytes;
	while (left) {
		u32 cmd_words, close_words = 0, padded;
		u32 chunk = left > WC_TEX_CHUNK_TEXEL_BYTES ?
			    WC_TEX_CHUNK_TEXEL_BYTES : (u32)left;

		/* Only the last chunk can end mid-word (ABI 1.92: a one- or
		 * two-byte format); the map's last word is zero-padded, as
		 * C3RestoreMap's (size + 3) & ~3 byte count is. */
		padded = ALIGN(chunk, sizeof(__le32));
		if (first)
			ret = wc_3d_build_tex_upload(wc->dmabuf,
						     WC3D_TEX_OPEN_WORDS +
						     WC3D_TEX_UPLOAD_HDR_WORDS,
						     target, width, height,
						     depth, address,
						     load_mask,
						     wc_tex_cougar_mask(wc),
						     padded / sizeof(__le32),
						     0, 0, 0, 0, map_format,
						     host_format, &cmd_words);
		else
			ret = wc_3d_build_tex_upload_continue(
				wc->dmabuf, 1, padded / sizeof(__le32),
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
		memset((u8 *)wc->dmabuf + cmd_words * sizeof(__le32) + chunk, 0,
		       padded - chunk);
		if (chunk == left) {
			ret = wc_3d_build_tex_close(
				(__le32 *)((u8 *)wc->dmabuf +
					   cmd_words * sizeof(__le32) + padded),
				WC3D_TEX_CLOSE_WORDS, &close_words);
			if (ret)
				return ret;
		}

		wc_dma_build_cb(wc->cb, wc->dmabuf_bus,
				(cmd_words + close_words) * sizeof(__le32) +
				padded,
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

/* ---- The engine's framebuffer-to-texture copy ---------------------------------
 *
 * A colour target is SPLIT across the two Cougars while a sampled texture must
 * be MIRRORED in both, so no target can ever be sampled in place.  The vendor's
 * answer is an engine-side copy -- __TCCopyTexels / ICDCopyTexels, which moves
 * live framebuffer contents into texture memory and never reads a CPU colour
 * shadow -- and its packet is reconstructed in wildcat_texcopy_probe.h
 * (docs/11-textures.md section 11.14.6).
 *
 * wc_tex_copy_locked() runs it for the TEXCOPY and SNAPSHOT COPY ioctls.  The
 * debugfs probe further down runs the same packet as a lab instrument, behind
 * texcopy_probe=1 (docs/15-testing-and-instruments.md section 15.2.5).
 */
struct wc_texcopy_emit {
	__le32 *dst;
	u32 index;
};

/* LAB: __CGSetupPipeLine leaves GCR at zero for a default RGBA8 copy.
 * Preserve the accepted 0x10 stream unless explicitly testing that
 * single word under nofbdev=1; see docs/11-textures.md section 11.14.6. */
static unsigned int param_texcopy_gcr = 0x10;
module_param_named(texcopy_gcr, param_texcopy_gcr, uint, 0644);
MODULE_PARM_DESC(texcopy_gcr,
	"LAB: framebuffer-to-texture load GCR (0 or accepted default 0x10)");
static unsigned int param_texcopy_matrix = 1;
module_param_named(texcopy_matrix, param_texcopy_matrix, uint, 0644);
MODULE_PARM_DESC(texcopy_matrix,
	"LAB: emit the identity/bias matrix before a framebuffer-to-texture copy (default 1)");
static bool param_texcopy_trace;
module_param_named(texcopy_trace, param_texcopy_trace, bool, 0644);
MODULE_PARM_DESC(texcopy_trace,
	"LAB: log framebuffer-to-texture DMA and finish boundaries (default off)");
static bool param_texcopy_quiet_irq = true;
module_param_named(texcopy_quiet_irq, param_texcopy_quiet_irq, bool, 0644);
MODULE_PARM_DESC(texcopy_quiet_irq,
	"defer Cougar IRQ status reads through texture copy and finish (default on)");
static bool param_texcopy_ring = true;
module_param_named(texcopy_ring, param_texcopy_ring, bool, 0644);
MODULE_PARM_DESC(texcopy_ring,
	"queue SNAPSHOT COPY on the ring instead of draining for it (default on; 0 = synchronous copy)");

static int wc_texcopy_emit_le(void *opaque, wc3d_u32 word)
{
	struct wc_texcopy_emit *state = opaque;

	state->dst[state->index++] = cpu_to_le32(word);
	return 0;
}

/* Build the copy packet into `dst`; returns its length in words, or <0. */
static int wc_tex_copy_build(__le32 *dst, u32 dst_words,
			     const struct wc3d_target *source, u32 address,
			     u32 tex_w, u32 tex_h, u32 src_x, u32 src_y,
			     u32 dst_x, u32 dst_y, u32 w, u32 h)
{
	struct wc_texcopy_emit emit = { .dst = dst };
	struct wc3d_writer writer = {
		.emit_word = wc_texcopy_emit_le,
		.opaque = &emit,
		.capacity = dst_words,
	};

	if (wc3d_build_texcopy_probe(&writer, source, address,
				     tex_w, tex_h, src_x, src_y, dst_x, dst_y,
				     w, h, READ_ONCE(param_texcopy_gcr),
				     READ_ONCE(param_texcopy_matrix)))
		return -EINVAL;
	if (writer.count != emit.index)
		return -EIO;
	return emit.index;
}

/* Build and run the copy packet.  Caller holds dma_mutex and has drained. */
static int wc_tex_copy_locked(struct wildcat_device *wc,
			      const struct wc3d_target *source, u32 address,
			      u32 tex_w, u32 tex_h, u32 src_x, u32 src_y,
			      u32 dst_x, u32 dst_y, u32 w, u32 h)
{
	bool quiet_irq = READ_ONCE(param_texcopy_quiet_irq);
	unsigned long flags;
	bool newly_wedged;
	int words, ret;

	words = wc_tex_copy_build(wc->dmabuf, WC_DMABUF_SIZE / sizeof(__le32),
				  source, address, tex_w, tex_h, src_x, src_y,
				  dst_x, dst_y, w, h);
	if (words < 0)
		return words;
	if (quiet_irq) {
		spin_lock_irqsave(&wc->irq_lock, flags);
		if (wc_engine_is_wedged(wc)) {
			spin_unlock_irqrestore(&wc->irq_lock, flags);
			return -EIO;
		}
		wc->texcopy_irq_masked = true;
		wc->texcopy_masked_at = ktime_get();
		wc_intr_rearm(wc);
		spin_unlock_irqrestore(&wc->irq_lock, flags);
	}
	if (READ_ONCE(param_texcopy_trace))
		drm_info(&wc->drm,
			 "texcopy begin: seq %llu source %ux%u route %08x mode %08x base %08x dst %08x %ux%u rect %u,%u -> %u,%u %ux%u\n",
			 (unsigned long long)wc->submit_seq_next,
			 source->width, source->height, source->route,
			 source->color_mode, source->pixel_pitch_base,
			 address, tex_w, tex_h, src_x, src_y, dst_x, dst_y, w, h);
	ret = __wc_dma_run_locked(wc, wc->dmabuf_bus,
				  words * sizeof(__le32), WC_TBUS_FIFO, 0);
	if (READ_ONCE(param_texcopy_trace))
		drm_info(&wc->drm, "texcopy DMA: %d\n", ret);
	if (ret)
		goto out;
	ret = wc_3d_render_finish_locked(wc);
	if (READ_ONCE(param_texcopy_trace))
		drm_info(&wc->drm, "texcopy finish: %d\n", ret);
out:
	if (quiet_irq) {
		spin_lock_irqsave(&wc->irq_lock, flags);
		if (wc_texcopy_irq_unmask_locked(wc, &newly_wedged)) {
			spin_unlock_irqrestore(&wc->irq_lock, flags);
			wc_engine_wedge_finish(wc,
					       "deferred Cougar vblank update",
					       newly_wedged);
			return -EIO;
		}
		spin_unlock_irqrestore(&wc->irq_lock, flags);
	}
	return ret;
}

/* ABI 1.99: a synchronous mipmap writer.  The caller owns dma_mutex; all
 * addresses were checked against live per-file allocations there.  Keep the
 * Cougar leaf IRQ masked until the render finish has witnessed opcode 0x57,
 * just as the engine framebuffer-to-texture copy does. */
int wc_3d_generate_mipmap(struct wildcat_device *wc, struct drm_file *file,
			   u32 width, u32 height, u32 levels,
			   const u32 *address)
{
	struct wc_texcopy_emit emit = { .dst = wc->dmabuf };
	struct wc3d_writer writer = {
		.emit_word = wc_texcopy_emit_le,
		.opaque = &emit,
		.capacity = WC_DMABUF_SIZE / sizeof(__le32),
	};
	struct wc_tex_alloc *al;
	unsigned long flags;
	bool newly_wedged;
	u32 w = width, h = height, i;
	int ret;

	if (!wc->dma_ok || READ_ONCE(wc->dma_stopping))
		return -ENODEV;
	if (wc->raw_dma_blocked ||
	    wc->ucode_mode != DRM_WILDCAT_UCODE_GEOMETRY ||
	    wc->num_cougars != 2)
		return -EOPNOTSUPP;
	if (!address || levels < 2 || levels > DRM_WILDCAT_MIPMAP_MAX_LEVELS ||
	    !wc3d_tex_is_pot(width) || !wc3d_tex_is_pot(height) ||
	    width > 2048 || height > 2048)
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
	for (i = 0; i < levels; i++) {
		al = wc_tex_find(wc, file, address[i]);
		if (!al || al->format != DRM_WILDCAT_TEX_FORMAT_RGBA8 ||
		    al->target != DRM_WILDCAT_TEX_TARGET_2D || al->depth != 1 ||
		    al->width != w || al->height != h ||
		    (w == 1 && h == 1 && i + 1 < levels)) {
			ret = -EINVAL;
			goto out;
		}
		w = max(w >> 1, 1u);
		h = max(h >> 1, 1u);
	}
	wc_engine_lock(wc);
	wc_ring_drain(wc);
	if (wc_engine_is_wedged(wc)) {
		ret = -EIO;
		goto out;
	}
	wc_write_gsr(wc, wc->gsr_main);
	ret = wc_3d_render_finish_locked(wc);
	if (ret)
		goto out;
	ret = wc3d_build_mipmap_probe(&writer, width, height, levels, address);
	if (ret || writer.count != emit.index) {
		ret = -EINVAL;
		goto out;
	}
	spin_lock_irqsave(&wc->irq_lock, flags);
	if (wc_engine_is_wedged(wc)) {
		spin_unlock_irqrestore(&wc->irq_lock, flags);
		ret = -EIO;
		goto out;
	}
	wc->texcopy_irq_masked = true;
	wc->texcopy_masked_at = ktime_get();
	wc_intr_rearm(wc);
	spin_unlock_irqrestore(&wc->irq_lock, flags);
	ret = __wc_dma_run_locked(wc, wc->dmabuf_bus,
				  emit.index * sizeof(__le32), WC_TBUS_FIFO, 0);
	if (!ret)
		ret = wc_3d_render_finish_locked(wc);
	spin_lock_irqsave(&wc->irq_lock, flags);
	if (wc_texcopy_irq_unmask_locked(wc, &newly_wedged)) {
		spin_unlock_irqrestore(&wc->irq_lock, flags);
		wc_engine_wedge_finish(wc, "deferred Cougar mipmap update",
				       newly_wedged);
		ret = -EIO;
		goto out;
	}
	spin_unlock_irqrestore(&wc->irq_lock, flags);
out:
	wc_dma_unlock(wc);
	return ret;
}

/*
 * The copy as a RING job, chained behind the producer's draws exactly as CLEAR
 * and DRAW are -- and so behind an asynchronous swap's held FILL, without
 * waiting for it.  The vendor orders it the same way: ICDCopyTexels submits the
 * client's request buffer and then the copy, with no render finish between
 * (only the open's 0x53000000 wait barrier, in the packet itself).
 *
 * What the engine copy needs that a draw does not is the deferral of every
 * Cougar read while it executes.  The routed IRQ is masked before the append
 * can start the engine on it, or at the release of the hold it is parked
 * behind; wc_texcopy_witness_locked() lifts it.  Caller holds dma_mutex.
 */
static int wc_tex_copy_ring_locked(struct wildcat_device *wc,
				   const struct wc3d_target *source,
				   u32 address, u32 tex_w, u32 tex_h,
				   u32 x, u32 y, u32 dx, u32 dy,
				   u32 w, u32 h, u64 *out_seq)
{
	unsigned long flags;
	unsigned int slot;
	int words, ret;
	u64 seq;

	ret = wc_ring_reserve_locked(wc, &slot);
	if (ret)
		return ret;
	words = wc_tex_copy_build((__le32 *)wc->slot_buf[slot],
				  WC_RING_SLOT_BYTES / sizeof(__le32),
				  source, address, tex_w, tex_h, x, y, dx, dy,
				  w, h);
	if (words < 0)
		return words;
	if (READ_ONCE(wc->dma_stopping))
		return -ENODEV;
	wc_write_gsr(wc, wc->gsr_main);
	seq = ++wc->submit_seq_next;
	spin_lock_irqsave(&wc->irq_lock, flags);
	if (wc_engine_is_wedged(wc)) {
		spin_unlock_irqrestore(&wc->irq_lock, flags);
		return -EIO;
	}
	/* Behind a hold the engine cannot reach the copy until the release,
	 * which masks; otherwise it may start it inside the append. */
	if (!wc->ring_held)
		wc_texcopy_irq_mask_locked(wc);
	wc->texcopy_ring_queued++;
	wc_ring_append_locked(wc, words * sizeof(__le32), WC_TBUS_FIFO,
			      WC_JOB_GEOMETRY, seq);
	spin_unlock_irqrestore(&wc->irq_lock, flags);
	wc->texcopy_ring_jobs++;
	*out_seq = seq;
	return 0;
}

/*
 * ABI 1.60.  Copy `src_owner`'s render target into a texture `file` owns, with
 * the engine.
 *
 * This is composition without a RAM round trip.  The alternative -- read the
 * target back into a shared buffer and have the consumer upload it again --
 * measured ~8 Mpixel/s and put 88% of a compositor's CPU in pixel unpacking,
 * against ~157 Mpixel/s for the hardware's own fill.  The copy stays in VRAM
 * and does the split-across-two-Cougars to mirrored transform in silicon, which
 * is the transform no dma-buf modifier can describe.
 *
 * The caller has already established that it may read the source (it holds a
 * handle the producer attached) and that `address` is its own texture.  What is
 * enforced here is ordering: the producer's drawing must have landed before it
 * is read.  See docs/12-buffers-and-presentation.md section 12.2.6 for how the
 * source target is selected.
 */
int wc_3d_texcopy(struct wildcat_device *wc, struct drm_file *file,
		  struct drm_file *src_owner, struct drm_gem_object *src_obj,
		  u32 address, u32 tex_w, u32 tex_h,
		  u32 src_x, u32 src_y, u32 dst_x, u32 dst_y, u32 w, u32 h)
{
	struct wc_scanout_lease *lease = &wc->scanout_lease;
	struct wc_render_target *live_target = NULL;
	struct wc3d_target source_snapshot;
	const struct wc3d_target *source;
	bool live_frame = false;
	int ret;

	if (!wc->dma_ok || READ_ONCE(wc->dma_stopping))
		return -ENODEV;
	if (wc_engine_is_wedged(wc))
		return -EIO;
	if (wc->raw_dma_blocked ||
	    wc->ucode_mode != DRM_WILDCAT_UCODE_GEOMETRY)
		return -EOPNOTSUPP;
	if (!w || !h || !tex_w || !tex_h)
		return -EINVAL;
	if (dst_x + w < w || dst_y + h < h || src_x + w < w || src_y + h < h)
		return -EINVAL;
	if (dst_x + w > tex_w || dst_y + h > tex_h)
		return -EINVAL;
	if (tex_w > wc_engine_copy_max_width())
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
	/* The multisample store re-points the resolver; a copy under it would
	 * read a surface that is not the one the producer drew. */
	if (wc->context3d.msaa_active) {
		ret = -EBUSY;
		goto out;
	}
	/*
	 * Refuse a live copy with no FRAME token BEFORE selecting the producer's
	 * target.  Selection is not free: switching the programmed destination
	 * drains the ring and waits for the rasterizer, and a windowed compositor
	 * asks for a copy on every frame while the producer usually wins the race
	 * -- 2560 of 2635 attempts were refused in one Quake II run.  Each of those
	 * used to cost two target switches (to the producer and back) for nothing.
	 * These are exactly the conditions tested again below, where the lease
	 * branches pick their source; the re-test there stays authoritative.
	 */
	if (!(lease->active && lease->producer == src_owner &&
	      ((lease->state == WC_SCANOUT_FRAME_READY &&
		lease->frame_obj == src_obj) ||
	       lease->presented_obj == src_obj)) &&
	    !(lease->retired_obj == src_obj &&
	      lease->retired_producer == src_owner)) {
		live_target = wc_render_target_bound(wc, src_owner);
		if (!live_target ||
		    !live_target->frame_ready ||
		    live_target->attached_obj != src_obj) {
			ret = -EBUSY;
			goto out;
		}
	}
	wc_engine_lock(wc);
	ret = wc_3d_select_target_locked(wc, src_owner);
	if (ret)
		goto out;
	/* A leased buffer names one of the two shared images, not the private
	 * reservation its render-target object ordinarily selects.  REVOKE keeps
	 * exactly the compositor's current object/image pair alive for this first
	 * fallback copy. */
	if (lease->active && lease->producer == src_owner &&
	    lease->state == WC_SCANOUT_FRAME_READY &&
	    lease->frame_obj == src_obj) {
		source_snapshot = wc_scanout_target_image_locked(wc,
							 lease->frame_image);
		source = &source_snapshot;
	} else if (lease->active && lease->producer == src_owner &&
		   lease->presented_obj == src_obj) {
		source_snapshot = wc_scanout_target_image_locked(wc,
							 lease->presented_image);
		source = &source_snapshot;
	} else if (lease->retired_obj == src_obj &&
		   lease->retired_producer == src_owner) {
		source_snapshot = lease->retired_target;
		source = &source_snapshot;
	} else {
		/*
		 * A window-system dma-buf does not own the private target's pixels: all
		 * of a producer's rotating buffers share that one scratch allocation.
		 * Copy it only while FRAME still proves this exact attached object is
		 * complete.  If the producer has rebound or started its next draw, refuse
		 * without touching the engine; Mesa then maps the stable buffer which the
		 * producer staged at FRAME.
		 */
		live_target = wc_render_target_bound(wc, src_owner);
		if (!live_target ||
		    !live_target->frame_ready || live_target->attached_obj != src_obj) {
			ret = -EBUSY;
			goto out;
		}
		source = &wc->context3d.target;
		live_frame = true;
	}
	if (!source->valid) {
		ret = -EOPNOTSUPP;
		goto out;
	}
	if (src_x + w > source->width || src_y + h > source->height) {
		ret = -EINVAL;
		goto out;
	}
	/*
	 * A drained ring is not a finished frame, so take the production
	 * boundary explicitly: selection only takes one when it had to switch.
	 */
	wc_ring_drain(wc);
	if (wc_engine_is_wedged(wc)) {
		ret = -EIO;
		goto out;
	}
	wc_write_gsr(wc, wc->gsr_main);
	ret = wc_3d_render_finish_locked(wc);
	if (ret)
		goto out;
	/* Materialize a fast-clear tag: the copy reads the colour planes, and a
	 * tag is not resolved by a texture load. */
	wc_3d_fastclear_retire_locked(wc);
	ret = wc_tex_copy_locked(wc, source, address, tex_w, tex_h, src_x, src_y,
				 dst_x, dst_y, w, h);
	if (!ret && live_frame)
		live_target->frame_ready = true;
out:
	wc_dma_unlock(wc);
	return ret;
}

/*
 * ABI 1.97: the caller's own current target -- the one its DRAWs go to, as
 * wc_3d_select_target_locked picks it -- into one of its textures: the engine
 * copy behind glCopyTexSubImage, the vendor's ICDCopyTexels@0001ee41 in its
 * own context.  Synchronous behind a drain and a render finish, so it follows
 * every draw the caller queued.  The rule for the source is the colour
 * readback's: a render node copies only an explicit target it bound, and an
 * explicit target only by its owner.  `src_y` is the top-origin row of the
 * rectangle's top; texture row dst_y + k takes source row
 * src_y + h - 1 - k (wildcat_texcopy_probe.h).
 */
int wc_3d_texcopy_target(struct wildcat_device *wc, struct drm_file *file,
			 u32 address, u32 tex_w, u32 tex_h, u32 src_x,
			 u32 src_y, u32 dst_x, u32 dst_y, u32 w, u32 h)
{
	const struct wc3d_target *source;
	const struct wc_tex_alloc *dst;
	int ret;

	if (!wc->dma_ok || READ_ONCE(wc->dma_stopping))
		return -ENODEV;
	if (wc_engine_is_wedged(wc))
		return -EIO;
	if (wc->raw_dma_blocked ||
	    wc->ucode_mode != DRM_WILDCAT_UCODE_GEOMETRY)
		return -EOPNOTSUPP;
	if (!w || !h || !tex_w || !tex_h)
		return -EINVAL;
	if (dst_x + w < w || dst_y + h < h || src_x + w < w || src_y + h < h)
		return -EINVAL;
	if (dst_x + w > tex_w || dst_y + h > tex_h)
		return -EINVAL;
	if (tex_w > wc_engine_copy_max_width())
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
	if (file->minor && file->minor->type == DRM_MINOR_RENDER &&
	    !wc_render_target_bound(wc, file)) {
		ret = -EACCES;
		goto out;
	}
	/* The multisample store re-points the resolver (see wc_3d_texcopy). */
	if (wc->context3d.msaa_active) {
		ret = -EBUSY;
		goto out;
	}
	dst = wc_tex_find(wc, file, address);
	if (!dst) {
		ret = -EACCES;
		goto out;
	}
	if (dst->format != DRM_WILDCAT_TEX_FORMAT_RGBA8 ||
	    dst->target != DRM_WILDCAT_TEX_TARGET_2D || dst->depth != 1 ||
	    dst->width != tex_w || dst->height != tex_h) {
		ret = -EINVAL;
		goto out;
	}
	wc_engine_lock(wc);
	ret = wc_3d_select_target_locked(wc, file);
	if (ret)
		goto out;
	source = &wc->context3d.target;
	if (!source->valid ||
	    (source->explicit_base && !wc->programmed_render_target &&
	     wc->context3d.target_owner != file)) {
		ret = -EOPNOTSUPP;
		goto out;
	}
	if (src_x + w > source->width || src_y + h > source->height) {
		ret = -EINVAL;
		goto out;
	}
	wc_ring_drain(wc);
	if (wc_engine_is_wedged(wc)) {
		ret = -EIO;
		goto out;
	}
	wc_write_gsr(wc, wc->gsr_main);
	ret = wc_3d_render_finish_locked(wc);
	if (ret)
		goto out;
	wc_3d_fastclear_retire_locked(wc);
	ret = wc_tex_copy_locked(wc, source, address, tex_w, tex_h, src_x, src_y,
				 dst_x, dst_y, w, h);
out:
	wc_dma_unlock(wc);
	return ret;
}

/*
 * ABI 1.66 snapshot COPY: the calling producer's own bound target into the
 * snapshot texture of the buffer it is about to commit.  The same engine copy as
 * wc_3d_texcopy(), but in the producer's own context: its target is the one
 * selected, so no other file's destination is switched away and back.  Run
 * synchronously behind a drain and a render finish -- the producer's FRAME takes
 * that boundary anyway.  It neither takes nor consumes the FRAME token.
 *
 * A copy that fails after the snapshot was found leaves it holding no frame:
 * whatever the engine did or did not write, it is not this buffer's.
 *
 * Caller holds render_target_mutex, which pins the bound render target; `obj`
 * is referenced by the caller.
 */
int wc_3d_snapshot_copy(struct wildcat_device *wc, struct drm_file *file,
			struct drm_gem_object *obj, u32 width, u32 height,
			u32 *out_grants, struct drm_wildcat_snapshot *damage)
{
	const struct wc3d_target *source;
	struct wc_render_target *bound;
	struct wc_tex_alloc *al = NULL;
	u64 target_generation, snapshot_generation;
	unsigned int i;
	u32 w, h, x = 0, y = 0, cw, ch, image;
	bool partial = false;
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
	/* Texture frees take dma_mutex, which is held: `al` stays valid. */
	spin_lock(&wc->snapshot_lock);
	al = wc_gem_snapshot(obj);
	spin_unlock(&wc->snapshot_lock);
	if (!al) {
		ret = -ENOENT;
		goto out;
	}
	if (al->owner != file) {
		al = NULL;
		ret = -EACCES;
		goto out;
	}
	if (al->width > wc_engine_copy_max_width()) {
		ret = -E2BIG;
		goto out;
	}
	bound = wc_render_target_bound(wc, file);
	if (wc->context3d.msaa_active ||
	    (!wc_3d_hidden_draw_has(wc, file) && !bound)) {
		ret = -EBUSY;
		goto out;
	}
	wc_engine_lock(wc);
	/*
	 * A hidden-image window's snapshot is its band in the hidden image, even
	 * while the same file has an offscreen target bound (ABI 1.111 lets it
	 * keep its lease across that excursion).  Only a render-target object's
	 * owner snapshots its explicit target.
	 */
	if (wc_3d_hidden_draw_has(wc, file) && !bound)
		ret = wc_3d_select_shared_locked(wc);
	else
		ret = wc_3d_select_target_locked(wc, file);
	if (ret)
		goto out;
	source = &wc->context3d.target;
	if (!source->valid || (!source->explicit_base &&
			      !wc_3d_hidden_draw_has(wc, file))) {
		ret = -EOPNOTSUPP;
		goto out;
	}
	image = source->explicit_base ? 2 : wc_3d_programmed_image_locked(wc);
	target_generation = wc_3d_target_generation_locked(wc, file);
	snapshot_generation = wc->programmed_render_target ? bound->cookie :
			      wc->snapshot_generation[image];
	w = min(source->width, al->width);
	h = min(source->height, al->height);
	if (width || height) {
		if (!width || !height || width > w || height > h) {
			ret = -EINVAL;
			goto out;
		}
		w = width;
		h = height;
	}
	cw = w;
	ch = h;
	if (damage) {
		x = damage->reserved[0];
		y = damage->reserved[1];
		cw = damage->reserved[2];
		ch = damage->reserved[3];
		if (x > w || y > h || cw > w - x || ch > h - y ||
		    (!cw != !ch)) {
			ret = -EINVAL;
			goto out;
		}
		partial = al->snapshot_filled && damage->tex_address &&
			  al->snapshot_serial != U32_MAX &&
			  al->snapshot_serial == damage->tex_address &&
			  al->snapshot_width == w && al->snapshot_height == h &&
			  al->snapshot_source == image &&
			  al->snapshot_generation == snapshot_generation &&
			  al->snapshot_target_generation == target_generation;
		if (!partial) {
			x = y = 0;
			cw = w;
			ch = h;
			wc->snapshot_fallback++;
		}
	}
	if (!cw || !ch) {
		ret = 0;
		goto copied;
	}
	/*
	 * texcopy_ring=1: queue the copy behind the frame instead of waiting for
	 * it.  The drain below sat in an asynchronous swap's held FILL until the
	 * next retrace on every frame a compositor had just presented -- 9.3 ms
	 * of an 18.6 ms snapshot ioctl, measured (docs/11-textures.md section
	 * 11.14.6).  The queued swap arms keep the synchronous copy: their hold
	 * may be unflushed, and nothing here may mask the IRQ that releases it.
	 */
	if (READ_ONCE(param_texcopy_ring) && wc->ring_ok &&
	    READ_ONCE(param_texcopy_quiet_irq) && !READ_ONCE(param_swap_queue)) {
		u64 seq;

		/* A tag is not resolved by a texture load; this retire is
		 * synchronous, and a context that draws arms no tags. */
		wc_3d_fastclear_retire_locked(wc);
		if (wc_engine_is_wedged(wc)) {
			ret = -EIO;
			goto out;
		}
		ret = wc_tex_copy_ring_locked(wc, source, al->address,
					      al->width, al->height, x, y, x, h - y - ch,
					      cw, ch, &seq);
		if (!ret && source->explicit_base && bound)
			bound->snapshot_seq = seq;
		goto copied;
	}
	wc_ring_drain(wc);
	if (wc_engine_is_wedged(wc)) {
		ret = -EIO;
		goto out;
	}
	wc_write_gsr(wc, wc->gsr_main);
	ret = wc_3d_render_finish_locked(wc);
	if (ret)
		goto out;
	/* The copy reads the colour planes; a fast-clear tag is not resolved by a
	 * texture load. */
	wc_3d_fastclear_retire_locked(wc);
	ret = wc_tex_copy_locked(wc, source, al->address, al->width, al->height,
				 x, y, x, h - y - ch, cw, ch);
copied:
	if (!ret) {
		wc->snapshot_copies++;
		wc->snapshot_pixels += (u64)cw * ch;
		wc->snapshot_full_pixels += (u64)w * h;
		wc->snapshot_partial += partial;
		if (cw && ch) {
			al->snapshot_previous = al->snapshot_serial;
			/* Saturation makes old tokens unusable; a new allocation starts over. */
			if (wc->snapshot_serial_next < U32_MAX - 1)
				al->snapshot_serial = ++wc->snapshot_serial_next;
			else {
				al->snapshot_serial = 0;
				al->snapshot_previous = 0;
			}
			al->snapshot_width = w;
			al->snapshot_height = h;
			al->snapshot_source = image;
			al->snapshot_generation = snapshot_generation;
			al->snapshot_target_generation = target_generation;
			al->snapshot_box[0] = x;
			al->snapshot_box[1] = y;
			al->snapshot_box[2] = cw;
			al->snapshot_box[3] = ch;
		}
		if (damage) {
			damage->tex_address = al->snapshot_serial;
			damage->flags = al->snapshot_previous;
			damage->reserved[0] = x;
			damage->reserved[1] = y;
			damage->reserved[2] = cw;
			damage->reserved[3] = ch;
		}
		*out_grants = 0;
		for (i = 0; i < ARRAY_SIZE(al->grants); i++)
			*out_grants += al->grants[i] != NULL;
	}
out:
	if (al)
		al->snapshot_filled = !ret;
	wc_dma_unlock(wc);
	return ret;
}

/* Caller holds render_target_mutex, pinning src_target and src_obj. */
int wc_3d_present_copy(struct wildcat_device *wc, struct drm_file *file,
		       struct wc_render_target *src_target,
		       struct drm_gem_object *src_obj,
		       u32 width, u32 height)
{
	const struct wc3d_target *source, *target;
	struct drm_file *src_owner;
	ktime_t entry, locked, selected, prepared, consumed, finished;
	u32 words;
	int ret;

	entry = ktime_get();
	mutex_lock(&wc->dma_mutex);
	locked = ktime_get();
	src_owner = src_target ? src_target->owner : NULL;
	if (!wc->dma_ok || READ_ONCE(wc->dma_stopping)) {
		ret = -ENODEV;
		goto out;
	}
	if (wc_engine_is_wedged(wc)) {
		ret = -EIO;
		goto out;
	}
	if (wc->raw_dma_blocked ||
	    wc->ucode_mode != DRM_WILDCAT_UCODE_GEOMETRY ||
	    !wc->context3d.bootstrap_emitted) {
		ret = -EOPNOTSUPP;
		goto out;
	}
	/*
	 * PRESENT_COPY bootstraps a scanout lease from a committed Wayland buffer.
	 * The private target is one scratch allocation, not storage belonging to
	 * that buffer.  Copying it after the producer has started the next frame can
	 * capture the next clear with none of its geometry -- the observed black
	 * flash -- and used to make the fullscreen transition submit engine work at
	 * an arbitrary mid-frame point.  FRAME is the only proof that this object and
	 * the scratch target still describe the same completed frame.
	 */
	if (!src_owner || src_target != wc_render_target_bound(wc, src_owner) ||
	    src_target->attached_obj != src_obj) {
		ret = -ESTALE;
		goto out;
	}
	/* The committed object is still the live target, but its FRAME boundary
	 * has not reached the kernel yet (or the next target write won the race).
	 * This is transient and distinct from an incompatible engine owner: the
	 * compositor retains the current scanout and retries without issuing any
	 * engine work.  ENODATA, not EAGAIN: libdrm's drmIoctl() retries EAGAIN
	 * for ever (docs/12-buffers-and-presentation.md section 12.12.5). */
	if (!src_target->frame_ready) {
		ret = -ENODATA;
		goto out;
	}
	if (wc->context3d.msaa_active ||
	    wc->context3d.double_buffer_owner != file) {
		ret = -EBUSY;
		goto out;
	}
	source = src_target->layout.valid ? &src_target->layout :
		 &wc->context3d.explicit_target;
	target = &wc->context3d.shared_target;
	if (!source->valid || !source->explicit_base ||
	    !target->valid || target->explicit_base ||
	    !wc->context3d.double_buffered ||
	    wc->context3d.draw_image > 1 ||
	    wc->context3d.display_image > 1 ||
	    wc->context3d.draw_image == wc->context3d.display_image ||
	    source->width != width || source->height != height ||
	    target->width != width || target->height != height ||
	    wc->width != width || wc->height != height ||
	    /* plan_target places the private reservation after all display
	     * planes. Require that proven, disjoint allocation here. */
	    source->global_byte_offset <
			wc->context3d.private_target.global_byte_offset ||
	    (u64)source->global_byte_offset + source->total_bytes >
		(u64)wc->context3d.private_target.global_byte_offset +
			wc->context3d.private_target.total_bytes) {
		ret = -EINVAL;
		goto out;
	}
	wc_engine_lock(wc);
	ret = wc_3d_select_shared_locked(wc);
	if (ret)
		goto out;
	selected = ktime_get();
	wc_3d_fastclear_retire_locked(wc);
	wc_ring_drain(wc);
	if (wc_engine_is_wedged(wc)) {
		ret = -EIO;
		goto out;
	}
	wc_write_gsr(wc, wc->gsr_main);
	ret = wc_3d_render_finish_locked(wc);
	if (ret)
		goto out;
	ret = wc_3d_build_present_copy_locked(wc, wc->dmabuf,
					    WC_DMABUF_SIZE / sizeof(__le32),
					    source, &words);
	if (ret)
		goto out;
	wc->context3d.machine_3d = true;
	prepared = ktime_get();
	ret = __wc_dma_run_locked(wc, wc->dmabuf_bus, words * sizeof(__le32),
				  WC_TBUS_FIFO, 0);
	consumed = ktime_get();
	if (!ret && !wc_rop_wait(wc->regs)) {
		wc_engine_wedge(wc, "present-copy completion timeout");
		ret = -ETIMEDOUT;
	}
	if (!ret) {
		finished = ktime_get();
		wc->context3d.drawn_images |= BIT(wc->context3d.draw_image & 1);
		wc->present_copy_count++;
		wc->present_copy_lock_ns += ktime_to_ns(ktime_sub(locked, entry));
		wc->present_copy_select_ns += ktime_to_ns(ktime_sub(selected, locked));
		wc->present_copy_prepare_ns += ktime_to_ns(ktime_sub(prepared, selected));
		wc->present_copy_dma_ns += ktime_to_ns(ktime_sub(consumed, prepared));
		wc->present_copy_idle_ns += ktime_to_ns(ktime_sub(finished, consumed));
		wc->present_copy_total_ns += ktime_to_ns(ktime_sub(finished, entry));
		/* Fast-clear retirement counts as a target write and consumes the token.
		 * The completed copy re-establishes it for the immediately following
		 * scanout-lease ACQUIRE; a real producer write wins dma_mutex later and
		 * clears it again. */
		src_target->frame_ready = true;
	}
out:
	wc_dma_unlock(wc);
	return ret;
}

/* The bootstrap handoff runs after BQS has copied and swapped the first frame,
 * but before it sends the client another frame callback.  Clear the newly
 * hidden image before routing the render node to it: until this point it may
 * contain desktop pixels from an earlier compositor frame. */
int wc_scanout_lease_acquire(struct wildcat_device *wc,
			     struct drm_file *master,
			     struct wc_render_target *target,
			     struct drm_gem_object *obj,
			     u32 width, u32 height)
{
	struct wc_scanout_lease *lease = &wc->scanout_lease;
	u32 words;
	bool first_use;
	int ret;

	lockdep_assert_held(&wc->render_target_mutex);
	mutex_lock(&wc->dma_mutex);
	if (!wc->dma_ok || READ_ONCE(wc->dma_stopping)) {
		ret = -ENODEV;
		goto out;
	}
	if (wc_engine_is_wedged(wc)) {
		ret = -EIO;
		goto out;
	}
	if (lease->active) {
		ret = lease->master == master && lease->target == target ? 0 : -EBUSY;
		goto out;
	}
	if (wc->raw_dma_blocked ||
	    wc->ucode_mode != DRM_WILDCAT_UCODE_GEOMETRY ||
	    !wc->context3d.bootstrap_emitted) {
		ret = -EOPNOTSUPP;
		goto out;
	}
	if (!target || !target->layout.valid ||
	    target != wc_render_target_bound(wc, target->owner) ||
	    target->attached_obj != obj || !target->frame_ready) {
		ret = -ESTALE;
		goto out;
	}
	if (wc->context3d.double_buffer_owner != master ||
	    wc->context3d.msaa_active || wc->context3d.accum_owner ||
	    !wc->context3d.double_buffered ||
	    !wc->context3d.shared_target.valid ||
	    wc->context3d.shared_target.explicit_base ||
	    target->width != width || target->height != height ||
	    wc->width != width || wc->height != height ||
	    wc->context3d.shared_target.width != width ||
	    wc->context3d.shared_target.height != height ||
	    wc->context3d.draw_image > 1 ||
	    wc->context3d.display_image > 1 ||
	    wc->context3d.draw_image == wc->context3d.display_image) {
		ret = -EINVAL;
		goto out;
	}

	wc_engine_lock(wc);
	/* Do not let the immediate post-bootstrap clear force the held first flip
	 * out in the middle of scanout. */
	wc_swap_wait_release(wc, 30000);
	if (wc_engine_is_wedged(wc)) {
		ret = -EIO;
		goto out;
	}
	ret = wc_3d_select_shared_locked(wc);
	if (ret)
		goto out;
	wc_3d_fastclear_retire_locked(wc);
	wc_ring_drain(wc);
	if (wc_engine_is_wedged(wc)) {
		ret = -EIO;
		goto out;
	}
	wc_write_gsr(wc, wc->gsr_main);
	ret = wc_3d_build_clear_locked(
		wc, wc->dmabuf, WC_DMABUF_SIZE / sizeof(__le32),
		WC3D_CLEAR_COLOR, wc_xrgb_to_rlow(WC_ARGB8_A_MASK), 0,
		U32_MAX, false, 0, &words, &first_use);
	if (ret)
		goto out;
	ret = __wc_dma_run_locked(wc, wc->dmabuf_bus,
				  words * sizeof(__le32), WC_TBUS_FIFO, 0);
	if (ret)
		goto out;
	wc->context3d.machine_3d = true;
	wc_3d_state_queued_locked(wc, first_use, false, 0);

	/* A new grant supersedes any fallback snapshot from an older one. */
	lease->retired_producer = NULL;
	wc_scanout_obj_replace(&lease->retired_obj, NULL);
	lease->retired_target = (struct wc3d_target) { 0 };
	lease->active = true;
	lease->master = master;
	lease->producer = target->owner;
	lease->target = target;
	target->frame_ready = false;
	target->snapshot_seq = 0;
	lease->state = WC_SCANOUT_FRAME_IDLE;
	lease->presented_image = wc->context3d.display_image;
	wc_scanout_obj_replace(&lease->presented_obj, obj);
	wc->context3d.drawn_images &= ~BIT(wc->context3d.draw_image & 1);
	((struct wildcat_file *)target->owner->driver_priv)->render_target_generation++;
	wc->context3d.target_generation++;
	lease->acquired++;
	ret = 0;
out:
	wc_dma_unlock(wc);
	return ret;
}

int wc_scanout_lease_present(struct wildcat_device *wc,
			     struct drm_file *master,
			     struct drm_gem_object *obj,
			     u32 width, u32 height, u64 *out_seq)
{
	struct wc_scanout_lease *lease = &wc->scanout_lease;
	u8 image;
	int ret;

	*out_seq = 0;
	mutex_lock(&wc->dma_mutex);
	if (!lease->active || lease->master != master) {
		ret = -ENOENT;
		goto unlock;
	}
	/* The producer has not reached its FRAME yet.  ENODATA, not EAGAIN,
	 * for the same reason as PRESENT_COPY. */
	if (lease->state != WC_SCANOUT_FRAME_READY) {
		ret = -ENODATA;
		goto unlock;
	}
	if (lease->frame_obj != obj) {
		ret = -ESTALE;
		goto unlock;
	}
	if (wc->width != width || wc->height != height ||
	    !wc->context3d.shared_target.valid ||
	    wc->context3d.shared_target.width != width ||
	    wc->context3d.shared_target.height != height) {
		ret = -EINVAL;
		goto unlock;
	}
	image = lease->frame_image;
	wc_dma_unlock(wc);

	ret = wc_3d_swap(wc, master, out_seq);
	if (ret)
		return ret;

	mutex_lock(&wc->dma_mutex);
	/* A close, modeset or unbind may revoke while wc_3d_swap() temporarily
	 * drops dma_mutex.  The ioctl's GEM reference keeps obj alive; recheck the
	 * capability before publishing the completed transition. */
	if (!lease->active || lease->master != master ||
	    lease->state != WC_SCANOUT_FRAME_READY ||
	    lease->frame_obj != obj) {
		ret = -EIO;
		goto unlock;
	}
	wc_scanout_obj_replace(&lease->presented_obj, lease->frame_obj);
	lease->presented_image = image;
	wc_scanout_obj_replace(&lease->frame_obj, NULL);
	lease->state = WC_SCANOUT_FRAME_IDLE;
	if (lease->target) {
		lease->target->frame_ready = false;
		lease->target->snapshot_seq = 0;
	}
	lease->presented++;
	wake_up_all(&wc->scanout_lease_wq);
	ret = 0;
unlock:
	wc_dma_unlock(wc);
	return ret;
}

int wc_scanout_lease_revoke(struct wildcat_device *wc,
			    struct drm_file *master,
			    struct drm_gem_object *obj, u64 *out_seq)
{
	struct wc_scanout_lease *lease = &wc->scanout_lease;
	int ret = 0;

	*out_seq = 0;

	/* If the compositor has already latched the just-finished buffer, make it
	 * the stable displayed source before falling back to GL composition. */
	mutex_lock(&wc->dma_mutex);
	if (!lease->active) {
		wc_dma_unlock(wc);
		return 0;
	}
	if (lease->master != master) {
		wc_dma_unlock(wc);
		return -EACCES;
	}
	if (obj && lease->state == WC_SCANOUT_FRAME_READY &&
	    lease->frame_obj == obj) {
		wc_dma_unlock(wc);
		ret = wc_scanout_lease_present(wc, master, obj,
					       wc->width, wc->height, out_seq);
		if (ret)
			return ret;
		mutex_lock(&wc->dma_mutex);
	}
	if (obj && lease->presented_obj != obj)
		ret = -ESTALE;

	lease->retired_producer = lease->producer;
	wc_scanout_obj_replace(&lease->retired_obj, lease->presented_obj);
	lease->retired_target = wc_scanout_target_image_locked(
		wc, lease->presented_image);
	lease->revoked++;
	wc_scanout_lease_deactivate_locked(wc, true);
	wc_dma_unlock(wc);
	return ret;
}

static int wc_tex_readback_locked(struct wildcat_device *wc, u32 target,
				  u32 width, u32 height, u32 depth,
				  u32 address, u32 cougar, u32 map_format,
				  u32 host_format, void *out)
{
	const struct wc3d_tex_format *f = wc3d_tex_format(host_format);
	__le32 *cmd = (__le32 *)((u8 *)wc->dmabuf + WC_TEX_CMD_OFFSET);
	u8 *data = (u8 *)wc->dmabuf + WC_TEX_READ_DATA_OFFSET;
	__le32 *cb0 = wc->cb;
	__le32 *cb1 = cb0 + WC_CB_WORDS;
	__le32 *cb2 = cb1 + WC_CB_WORDS;
	dma_addr_t cb1_bus = wc->cb_bus + WC_CB_BYTES;
	dma_addr_t cb2_bus = cb1_bus + WC_CB_BYTES;
	__le32 *close;
	u32 cmd_words, close_words, texel_bytes, read_bytes, close_offset;
	int ret;

	BUILD_BUG_ON((WC3D_TEX_OPEN_WORDS + WC3D_TEX_READBACK_WORDS) *
		     sizeof(__le32) > WC_TEX_READ_DATA_OFFSET);
	BUILD_BUG_ON(3 * WC_CB_BYTES > PAGE_SIZE);
	if (!f)
		return -EINVAL;
	/* C3SaveMap@000266db reads the map's whole size, rounded to a word. */
	texel_bytes = width * height * depth * f->host_bytes;
	read_bytes = ALIGN(texel_bytes, sizeof(__le32));
	close_offset = ALIGN(WC_TEX_READ_DATA_OFFSET + read_bytes, 0x100);
	if (close_offset + WC3D_TEX_CLOSE_WORDS * sizeof(__le32) >
	    WC_DMABUF_SIZE)
		return -E2BIG;
	close = (__le32 *)((u8 *)wc->dmabuf + close_offset);

	/* Cougar 0 owns the allocation and is the one the ABI reads back
	 * (docs/11-textures.md section 11.5.5).  The parameter exists so the
	 * texcopy probe can read the OTHER replica and show the mirroring, which
	 * is the half that packet's transform is inferred from. */
	ret = wc_3d_build_tex_readback(cmd,
				       WC_TEX_READ_DATA_OFFSET / sizeof(__le32),
				       target, width, height, depth, address,
				       cougar, map_format, host_format,
				       &cmd_words);
	if (ret)
		return ret;
	ret = wc_3d_build_tex_close(close, WC3D_TEX_CLOSE_WORDS, &close_words);
	if (ret)
		return ret;
	memset(data, WC_POISON_BYTE, read_bytes);

	wc_dma_build_cb(cb0, wc->dmabuf_bus + WC_TEX_CMD_OFFSET,
			cmd_words * sizeof(__le32), WC_TBUS_FIFO, 0, cb1_bus);
	wc_dma_build_cb(cb1, wc->dmabuf_bus + WC_TEX_READ_DATA_OFFSET,
			read_bytes,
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

/* The 0x42 save has no row origin: it produces the entire map.  For a map
 * larger than the shared bounce, receive that one stream through successive
 * bounded device-to-host descriptors.  The descriptor page holds even the
 * maximum 2048x2048 RGBA8 map at 256 KiB per descriptor. */
#define WC_TEX_READBACK_CHUNK_BYTES	SZ_256K
#define WC_TEX_READBACK_MAX_CHUNKS	DIV_ROUND_UP(WC_TEX_MAX_READBACK_BYTES, \
						 WC_TEX_READBACK_CHUNK_BYTES)

static int wc_tex_readback_large_locked(struct wildcat_device *wc, u32 target,
					       u32 width, u32 height, u32 depth,
					       u32 address, u32 cougar,
					       u32 map_format, u32 host_format,
					       void *out)
{
	struct wc_tex_readback_chunk {
		void *cpu;
		dma_addr_t bus;
		u32 bytes;
	};
	const struct wc3d_tex_format *f = wc3d_tex_format(host_format);
	struct wc_tex_readback_chunk *chunks;
	__le32 *cmd = wc->dmabuf;
	__le32 *close = (__le32 *)((u8 *)wc->dmabuf + WC_TEX_READ_DATA_OFFSET);
	u32 texel_bytes, read_bytes, cmd_words, close_words, count, i;
	int ret = -ENOMEM;

	BUILD_BUG_ON((WC_TEX_READBACK_MAX_CHUNKS + 2) * WC_CB_BYTES > PAGE_SIZE);
	BUILD_BUG_ON((WC3D_TEX_OPEN_WORDS + WC3D_TEX_READBACK_WORDS) *
		     sizeof(__le32) > WC_TEX_READ_DATA_OFFSET);
	texel_bytes = width * height * depth * f->host_bytes;
	read_bytes = ALIGN(texel_bytes, sizeof(__le32));
	count = DIV_ROUND_UP(read_bytes, WC_TEX_READBACK_CHUNK_BYTES);
	if (!count || count > WC_TEX_READBACK_MAX_CHUNKS)
		return -E2BIG;
	chunks = kcalloc(count, sizeof(*chunks), GFP_KERNEL);
	if (!chunks)
		return -ENOMEM;

	for (i = 0; i < count; i++) {
		chunks[i].bytes = min_t(u32, WC_TEX_READBACK_CHUNK_BYTES,
					read_bytes - i * WC_TEX_READBACK_CHUNK_BYTES);
		chunks[i].cpu = dma_alloc_coherent(wc->drm.dev, chunks[i].bytes,
						 &chunks[i].bus, GFP_KERNEL);
		if (!chunks[i].cpu)
			goto out;
	}
	ret = wc_3d_build_tex_readback(cmd,
				       WC_TEX_READ_DATA_OFFSET / sizeof(__le32),
				       target, width, height, depth, address,
				       cougar, map_format, host_format, &cmd_words);
	if (ret)
		goto out;
	ret = wc_3d_build_tex_close(close, WC3D_TEX_CLOSE_WORDS, &close_words);
	if (ret)
		goto out;
	wc_dma_build_cb(wc->cb, wc->dmabuf_bus + WC_TEX_CMD_OFFSET,
			cmd_words * sizeof(__le32), WC_TBUS_FIFO, 0,
			wc->cb_bus + WC_CB_BYTES);
	for (i = 0; i < count; i++)
		wc_dma_build_cb(wc->cb + (i + 1) * WC_CB_WORDS,
				chunks[i].bus, chunks[i].bytes, WC_TBUS_DB_READ,
				WC_CB_READ, wc->cb_bus + (i + 2) * WC_CB_BYTES);
	wc_dma_build_cb(wc->cb + (count + 1) * WC_CB_WORDS,
			wc->dmabuf_bus + WC_TEX_READ_DATA_OFFSET,
			close_words * sizeof(__le32), WC_TBUS_FIFO,
			WC_CB_INT_EN, 0);
	ret = __wc_dma_kick_wait_locked(wc, wc->cb_bus,
					"large texture readback timeout");
	if (ret) {
		drm_err(&wc->drm, "large tex readback: DMA chain failed (%d)\n", ret);
		goto out;
	}
	dma_rmb();
	for (i = 0; i < count; i++)
		memcpy((u8 *)out + i * WC_TEX_READBACK_CHUNK_BYTES,
		       chunks[i].cpu,
		       min_t(u32, chunks[i].bytes,
			     texel_bytes - i * WC_TEX_READBACK_CHUNK_BYTES));
out:
	for (i = 0; i < count; i++)
		if (chunks[i].cpu)
			dma_free_coherent(wc->drm.dev, chunks[i].bytes,
					  chunks[i].cpu, chunks[i].bus);
	kfree(chunks);
	return ret;
}

/* Shared entry: serialize against every other engine producer, drain the
 * asynchronous ring, reassert the known-good route, then run one block. */
/*
 * Texture upload as ORDERED RING JOBS.  The synchronous form
 * below drains the ring first -- which sleeps on the held swap -- and then
 * waits for its own DMA; Quake II's 1.7 dynamic-lightmap uploads per frame
 * cost it ~3 ms of every frame that way (benchprofile.sh, hold waiters).  On
 * the ring the upload takes its place behind the draws already queued and
 * ahead of the draws that follow, which is exactly the ordering the drain
 * bought.  The whole segment (open .. chunks .. close) is appended under
 * dma_mutex, so no other producer's words can land inside it; a chunk is
 * sized to its slot.  Readback keeps the drained synchronous form.
 */
/*
 * `texels` is kernel memory, or NULL with `user_texels` the caller's own: the
 * texels are then copied straight into the ring slots, which saves the whole
 * second copy through a kernel bounce (10% of a compositor's CPU for a window
 * being resized).  It must be the user mapping and not the pages behind it:
 * that is the address the client wrote through, so the sparc64 D-cache cannot
 * alias it (see the ABI 1.28 note on the command stream).  A copy that faults
 * cannot abandon the stream -- a segment left open corrupts the texture
 * machine -- so the rest of the map goes out as zeros and the upload fails.
 */
/*
 * A user rectangle read row by row: `row_bytes` of texels per row, rows
 * `stride` bytes apart.  A packed source is one long row, so it keeps the
 * single copy per ring slot it always had.
 */
struct wc_user_rows {
	const u8 __user *row;
	u64 offset, row_bytes, stride;
};

static bool wc_copy_user_rows(u8 *dst, struct wc_user_rows *c, u32 n)
{
	while (n) {
		u32 take = (u32)min_t(u64, n, c->row_bytes - c->offset);

		if (copy_from_user(dst, c->row + c->offset, take))
			return false;
		dst += take;
		n -= take;
		c->offset += take;
		if (c->offset == c->row_bytes) {
			c->row += c->stride;
			c->offset = 0;
		}
	}
	return true;
}

static int wc_tex_upload_ring_locked(struct wildcat_device *wc, u32 target,
				     u32 width, u32 height, u32 depth,
				     u32 address, u32 map_format,
				     u32 host_format,
				     const struct wc_tex_region *region,
				     const void *texels,
				     const void __user *user_texels)
{
	static const struct wc_tex_region whole;
	const struct wc_tex_region *r = region ? region : &whole;
	const struct wc3d_tex_format *f = wc3d_tex_format(host_format);
	const u32 hdr_max = (WC3D_TEX_OPEN_WORDS + WC3D_TEX_UPLOAD_HDR_WORDS +
			     WC3D_TEX_CLOSE_WORDS) * sizeof(__le32);
	const u32 cap = (WC_RING_SLOT_BYTES - hdr_max) & ~3u;
	const u8 *src = texels;
	const u64 row_bytes = (u64)(r->cols ? r->cols : width) *
			      (f ? f->host_bytes : 4u);
	u64 left = row_bytes * (r->rows ? r->rows : height) * depth;
	struct wc_user_rows user_src = {
		.row = user_texels,
		.row_bytes = r->stride ? row_bytes : left,
		.stride = r->stride ? r->stride : left,
	};
	bool first = true, faulted = false;
	unsigned long flags;
	int ret;

	if (!f)
		return -EINVAL;
	while (left) {
		u32 chunk = left > cap ? cap : (u32)left;
		/* ABI 1.92: only the last chunk can end mid-word; pad it. */
		u32 padded = ALIGN(chunk, sizeof(__le32));
		u32 cmd_words, close_words = 0, len;
		unsigned int slot;
		u8 *dst;

		ret = wc_ring_reserve_locked(wc, &slot);
		if (ret)
			goto broken;
		dst = wc->slot_buf[slot];
		if (first)
			ret = wc_3d_build_tex_upload((__le32 *)dst,
						     WC3D_TEX_OPEN_WORDS +
						     WC3D_TEX_UPLOAD_HDR_WORDS,
						     target, width, height,
						     depth, address,
						     wc_tex_cougar_mask(wc),
						     wc_tex_cougar_mask(wc),
						     padded / sizeof(__le32),
						     r->y, r->rows, r->x, r->cols,
						     map_format, host_format,
						     &cmd_words);
		else
			ret = wc_3d_build_tex_upload_continue(
				(__le32 *)dst, 1, padded / sizeof(__le32),
				&cmd_words);
		if (ret)
			goto broken;
		if (user_texels) {
			if (!faulted &&
			    !wc_copy_user_rows(dst + cmd_words * sizeof(__le32),
					       &user_src, chunk))
				faulted = true;
			if (faulted)
				memset(dst + cmd_words * sizeof(__le32), 0,
				       chunk);
		} else {
			memcpy(dst + cmd_words * sizeof(__le32), src, chunk);
		}
		memset(dst + cmd_words * sizeof(__le32) + chunk, 0,
		       padded - chunk);
		if (chunk == left) {
			ret = wc_3d_build_tex_close(
				(__le32 *)(dst + cmd_words * sizeof(__le32) +
					   padded),
				WC3D_TEX_CLOSE_WORDS, &close_words);
			if (ret)
				goto broken;
		}
		len = (cmd_words + close_words) * sizeof(__le32) + padded;
		spin_lock_irqsave(&wc->irq_lock, flags);
		wc_ring_append_locked(wc, len, WC_TBUS_FIFO, WC_JOB_TEXTURE, 0);
		spin_unlock_irqrestore(&wc->irq_lock, flags);
		if (src)
			src += chunk;
		left -= chunk;
		first = false;
	}
	wc->tex_ring_uploads++;
	return faulted ? -EFAULT : 0;
broken:
	/*
	 * The builders fail only on capacity, which the chunk sizing rules out,
	 * and a reserve fails only when the engine is already gone; but a
	 * segment left open mid-way would corrupt the texture machine, so say
	 * so instead of letting a later draw find out.
	 */
	if (!first)
		wc_engine_wedge(wc, "texture upload segment left open");
	return ret;
}

int wc_tex_transfer(struct wildcat_device *wc, bool upload, u32 target,
		    u32 width, u32 height, u32 depth, u32 address,
		    u32 map_format, u32 host_format, void *buffer)
{
	const struct wc3d_tex_format *f = wc3d_tex_format(host_format);
	u64 texel_bytes;
	int ret;

	if (!f)
		return -EINVAL;
	texel_bytes = ALIGN((u64)width * height * depth * f->host_bytes,
			    sizeof(__le32));

	if (!wc->dma_ok || READ_ONCE(wc->dma_stopping))
		return -ENODEV;
	if (wc_engine_is_wedged(wc))
		return -EIO;
	if (wc->raw_dma_blocked)
		return -EOPNOTSUPP;
	/* Both directions can handle the sampler's full map.  Uploads stream
	 * PassThrough segments; large readbacks chain receive descriptors. */
	if (upload) {
		if (texel_bytes > WC_TEX_MAX_TEXEL_BYTES)
			return -E2BIG;
	} else if (texel_bytes > WC_TEX_MAX_READBACK_BYTES) {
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
	wc_engine_lock(wc);
	if (upload && wc->ring_ok && param_dma_ring) {
		wc_write_gsr(wc, wc->gsr_main);	/* no-op if set */
		ret = wc_tex_upload_ring_locked(wc, target, width, height,
						depth, address, map_format,
						host_format, NULL, buffer,
						NULL);
		goto out;
	}
	wc_ring_drain(wc);
	if (wc_engine_is_wedged(wc)) {
		ret = -EIO;
		goto out;
	}
	wc_write_gsr(wc, wc->gsr_main);
	if (upload)
		ret = wc_tex_upload_locked(wc, target, width, height, depth,
					   address, wc_tex_cougar_mask(wc),
					   map_format, host_format, buffer);
	else if (WC_TEX_READ_DATA_OFFSET + texel_bytes + 0x200 <=
		 WC_DMABUF_SIZE)
		ret = wc_tex_readback_locked(wc, target, width, height, depth,
					     address, 0, map_format,
					     host_format, buffer);
	else
		ret = wc_tex_readback_large_locked(wc, target, width, height,
						   depth, address, 0,
						   map_format, host_format,
						   buffer);
out:
	wc_dma_unlock(wc);
	return ret;
}

/*
 * TEX_UPLOAD from the caller's memory without a kernel bounce, when the ring
 * carries uploads.  *handled is false when it does not, and the caller then
 * stages through wc_tex_transfer().  The caller has already faulted the
 * range in, so a fault under dma_mutex is the exception rather than the rule;
 * none of this driver's mmap or fault paths takes dma_mutex, so one is safe.
 */
int wc_tex_upload_user(struct wildcat_device *wc, u32 target, u32 width,
		       u32 height, u32 depth, u32 address, u32 map_format,
		       u32 host_format, const struct wc_tex_region *region,
		       const void __user *texels, bool *handled)
{
	int ret;

	*handled = false;
	if (!wc->dma_ok || READ_ONCE(wc->dma_stopping))
		return -ENODEV;
	if (wc_engine_is_wedged(wc))
		return -EIO;
	if (wc->raw_dma_blocked)
		return -EOPNOTSUPP;
	if ((u64)width * height * depth * 4 > WC_TEX_MAX_TEXEL_BYTES)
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
	if (!wc->ring_ok || !param_dma_ring) {
		/* A band or a rectangle exists only on the ring path. */
		ret = region->rows ? -EOPNOTSUPP : 0;
		goto out;
	}
	*handled = true;
	wc_engine_lock(wc);
	wc_write_gsr(wc, wc->gsr_main);	/* no-op if set */
	ret = wc_tex_upload_ring_locked(wc, target, width, height, depth,
					address, map_format, host_format,
					region, NULL, texels);
out:
	wc_dma_unlock(wc);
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

	*route = WC_CG_SET_PIPELINE_ROUTING(0xff0000u) | (mask << 8) | mask;
	*mask_word = WC_CG_SET_PIPELINE_LOAD_ROUTING(0) | mask;
}

static int wc_fbmem_upload_locked(struct wildcat_device *wc, u32 cougar,
				  u32 region, u32 word_offset,
				  u32 word_count, const u32 *data)
{
	__le32 *cmd = wc->dmabuf;
	u32 address = wc_fb_engine_address(region, word_offset);
	u32 route, mask_word, i, words = 2u * word_count + 11u;

	wc_fb_route_words(cougar, &route, &mask_word);
	cmd[0] = cpu_to_le32(WC_CG_PACKET_HEADER(words - 1u));
	cmd[1] = cpu_to_le32(WC_CG_ENVELOPE_OPEN_TOKEN);
	cmd[2] = cpu_to_le32(WC_CG_ENVELOPE_OPEN);
	cmd[3] = cpu_to_le32(route);
	cmd[4] = cpu_to_le32(mask_word);
	cmd[5] = cpu_to_le32(WC_CG_WRITE_GRAPHICS_MEMORY);
	cmd[6] = cpu_to_le32(address);
	cmd[7] = cpu_to_le32(2u * word_count + 1u);
	for (i = 0; i < word_count; i++) {
		cmd[8 + 2 * i] = cpu_to_le32(address + i);
		cmd[9 + 2 * i] = cpu_to_le32(data[i]);
	}
	cmd[8 + 2 * word_count] = cpu_to_le32(U32_MAX);
	cmd[9 + 2 * word_count] = cpu_to_le32(WC_CG_ENVELOPE_CLOSE);
	cmd[10 + 2 * word_count] = cpu_to_le32(WC_CG_ENVELOPE_CLOSE_TOKEN);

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
	cmd[0] = cpu_to_le32(WC_CG_PACKET_HEADER(9));
	cmd[1] = cpu_to_le32(WC_CG_ENVELOPE_OPEN_TOKEN);
	cmd[2] = cpu_to_le32(WC_CG_ENVELOPE_OPEN);
	cmd[3] = cpu_to_le32(route);
	cmd[4] = cpu_to_le32(mask_word);
	cmd[5] = cpu_to_le32(WC_CG_OPCODE(WC_CG_OP_READ_GRAPHICS_MEMORY));
	cmd[6] = cpu_to_le32(address);
	cmd[7] = cpu_to_le32(word_count);
	cmd[8] = cpu_to_le32(WC_CG_ENVELOPE_CLOSE);
	cmd[9] = cpu_to_le32(WC_CG_ENVELOPE_CLOSE_TOKEN);
	memset(data, WC_POISON_BYTE, word_count * sizeof(*data));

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
	wc_engine_lock(wc);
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
	wc_dma_unlock(wc);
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
/*
 * LAB: swap_stream_wait=1 replaces the synchronous arm's CPU vblank poll with
 * the vendor's in-stream wait words (wc3d_build_swap_wait()).  Nothing else
 * changes, and the default is off; what the words do on this hardware is
 * docs/12-buffers-and-presentation.md section 12.4.5.
 */
static unsigned int param_swap_wait_drain;
module_param_named(swap_wait_drain, param_swap_wait_drain, uint, 0644);
MODULE_PARM_DESC(swap_wait_drain,
	"LAB, with swap_queue=2/3: 1 = Wait 0x0d ahead of the held FILL; 2 = the vendor's per-Cougar request with only Wait 0x0d, held (default 0)");

static unsigned int param_swap_stream_wait;
module_param_named(swap_stream_wait, param_swap_stream_wait, uint, 0644);
MODULE_PARM_DESC(swap_stream_wait,
	"LAB, with swap_async=0: in-stream wait words instead of the CPU vblank poll; 1 = the vendor's four, 2/3/4 = only Wait 0x0d/0x5e/0x1c, 5/6 = the vendor's per-Cougar request with its vsync patch / only Wait 0x0d (default 0)");

/* LAB: run the vendor-form swap's three pieces.  Caller holds dma_mutex and
 * has drained and finished. */
static int wc_swap_vendor_form_locked(struct wildcat_device *wc, u32 buffer,
				      u32 slots)
{
	__le32 *base = wc->dmabuf;
	const u32 stop_off = 0x400, swap_off = 0x600;
	u32 pre_words, stop_words, swap_words, c;
	int ret;

	ret = wc_3d_build_swap_vendor_pieces(base,
			(__le32 *)((u8 *)base + stop_off),
			(__le32 *)((u8 *)base + swap_off), 0x100,
			&wc->context3d.target, buffer, wc->width, wc->height,
			slots, &pre_words, &stop_words, &swap_words);
	if (ret)
		return ret;
	ret = __wc_dma_run_locked(wc, wc->dmabuf_bus,
				  pre_words * sizeof(__le32), WC_TBUS_FIFO, 0);
	for (c = 1; !ret && c < wc->num_cougars; c++)
		ret = __wc_dma_run_locked(wc, wc->dmabuf_bus + stop_off,
					  stop_words * sizeof(__le32),
					  WC_TBUS_COUGAR(c), 0);
	if (!ret)
		ret = __wc_dma_run_locked(wc, wc->dmabuf_bus + swap_off,
					  swap_words * sizeof(__le32),
					  WC_TBUS_COUGAR(0), 0);
	return ret;
}

/* Where the engine was when the FILL behind the wait had executed: the
 * render finish that follows it returns only after the FILL has drained. */
static void wc_swap_stream_wait_record(struct wildcat_device *wc, ktime_t t0)
{
	const struct drm_display_mode *mode;
	struct wc_scanout_position position;
	u64 ns = ktime_to_ns(ktime_sub(ktime_get(), t0));
	u32 raw;

	wc->swap_wait_runs++;
	wc->swap_wait_ns += ns;
	if (ns > wc->swap_wait_max_ns)
		wc->swap_wait_max_ns = ns;
	if (!wc->pipe.crtc.state || wc_engine_is_wedged(wc))
		return;
	mode = &wc->pipe.crtc.state->adjusted_mode;
#ifdef SPARC64_HAVE_GUARDED_MMIO
	if (sparc64_readl_guarded(wc->regs + WC_CG_FRAME_LINE, &raw)) {
		wc_engine_wedge(wc, "guarded stream-wait scanline read");
		return;
	}
#else
	raw = readl(wc->regs + WC_CG_FRAME_LINE);
#endif
	if (wc_decode_scanout_position(raw, mode->crtc_vdisplay,
				       mode->crtc_vtotal, mode->crtc_htotal,
				       &position))
		return;
	wc->swap_wait_last_vpos = position.vpos;
	if (position.vpos < 0)
		wc->swap_wait_in_blank++;
	else if (position.vpos < mode->crtc_vdisplay / 8)
		wc->swap_wait_after_blank++;
	else
		wc->swap_wait_mid_frame++;
}

int wc_3d_swap(struct wildcat_device *wc, struct drm_file *file,
	       u64 *out_seq)
{
	unsigned long flags;
	u32 completed_image, next_image, swap_words;
	ktime_t tenter, tlock, t0, t1, t2;
	bool queued_async = false;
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
	if (wc->context3d.msaa_active &&
	    wc->context3d.msaa_owner != file) {
		ret = -EBUSY;
		goto out;
	}
	if (wc->context3d.double_buffer_owner != file) {
		ret = -EBUSY;
		goto out;
	}
	if (wc->context3d.explicit_programmed)
		wc->swap_after_explicit++;
	wc_engine_lock(wc);
	ret = wc_3d_select_shared_locked(wc);
	if (ret)
		goto out;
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
	 *
	 * Per image (ABI 1.111): only a draw into the image this swap would
	 * present counts.  A target bind does not clear it, so a hidden-image
	 * frame that ended with an FBO excursion still presents at the
	 * handover swap that makes its file the exclusive owner.
	 */
	if (!(wc->context3d.drawn_images & BIT(wc->context3d.draw_image))) {
		wc->swap_skipped_undrawn++;
		drm_dbg(&wc->drm,
			"SWAP skipped: nothing drawn into IMAGE%u (drawn %#x), IMAGE%u stays displayed\n",
			wc->context3d.draw_image, wc->context3d.drawn_images,
			wc->context3d.display_image);
		completed_image = wc->context3d.display_image;
		next_image = wc->context3d.draw_image;
		ret = 0;
		goto publish;
	}

	/* A tag still armed at the present was never materialized by a draw:
	 * this context is a clear-and-present user, keep arming for it. */
	if (wc->context3d.fastclear.armed)
		wc->context3d.fastclear_draw_retired = false;

	completed_image = wc->context3d.draw_image;
	next_image = completed_image ^ 1;
	wc->swap_img[completed_image & 1]++;
	seq = wc->submit_seq_next;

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
	    wc->vrt_period_ns && wc->vrt_last &&
	    READ_ONCE(param_swap_queue)) {
		unsigned int slot;
		u32 flush_words;
		u32 swap_tbus = WC_TBUS_FIFO;

		/*
		 * FULLY ASYNCHRONOUS (swap_queue=1, ABI 1.47, OPT-IN): the
		 * ioctl queues everything and returns.  The default arm below
		 * drains the ring and runs the dedicated render-finish here
		 * first -- 3.2 ms of every Quake III frame spent waiting for
		 * the engine to chew the frame's tail batches (swap_ns drain,
		 * measured).  Instead the fragment flush and its ordered
		 * drain-read become RING jobs ahead of the FILL: the read's CB
		 * retiring IS the render-finished condition, checked by the
		 * VRT interrupt before it starts the held FILL.
		 *
		 * One presented frame in flight: a previous hold still pending
		 * means the client swaps faster than the refresh; wait it out
		 * (the ≤ refresh-rate throttle).  At game frame rates the
		 * previous FILL landed long ago and this returns immediately.
		 */
		wc_swap_wait_release(wc, 30000);
		if (wc_engine_is_wedged(wc)) {
			ret = -EIO;
			goto out;
		}
		/*
		 * NO GSR WRITE HERE.  The frame's stream is still executing;
		 * GSR is the ROUTE, and touching it mid-stream drops one
		 * Cougar's spans -- the deterministic top-half loss eglgbmswap
		 * kept showing (the two rasterizers split the screen).  The
		 * flush worker writes gsr_main after the quiesce, exactly
		 * where the synchronous arm writes it.
		 */

		/*
		 * swap_queue=2: the CACHE-FLUSH FRAME is chained, the DB READ
		 * is not.  The flush frame (ogl_ifb_flush_cache_sync's
		 * one-pixel read request) actively pushes the Cougar span
		 * caches to the framebuffer -- without it the frame's
		 * last-written rows sit in cache and the display-select FILL
		 * disturbs them (eglgbmswap frame 2 lost its top rows even
		 * with the engine register-idle at release).  It
		 * is plain FIFO words, chainable like any submission.  The DB
		 * READ is what must never chain: it BLOCKS the DMA engine
		 * until fragments drain (the =1 wedge), and its only purpose
		 * -- proving completion -- is served by the VRT release's
		 * register ladder instead (ring consumed to the boundary, DMA
		 * parked, WC_STATUS_DONE, GRFSTAT input FIFO empty: the
		 * vendor's own drain polls, run by the interrupt instead of a
		 * blocked client).
		 */
		/*
		 * CHAINED flush/read belong to the =1 diagnostic ONLY -- both
		 * halves of the triplet wedge mid-chain (=1: the read blocks
		 * the DMA engine; =2b: the flush's read-request word jams
		 * unconsumed).  =2 chains nothing (its partial frames are the
		 * documented dirty-cache negative); =3 chains nothing either
		 * and instead queues the flush worker after the hold below.
		 */
		if (seq && READ_ONCE(param_swap_queue) == 1) {
			ret = wc_ring_reserve_locked(wc, &slot);
			if (ret)
				goto out;
			ret = wc_3d_build_fragment_flush(
				(__le32 *)wc->slot_buf[slot],
				WC_RING_SLOT_BYTES / sizeof(__le32),
				wc->num_cougars, &flush_words);
			if (ret)
				goto out;
			spin_lock_irqsave(&wc->irq_lock, flags);
			wc_ring_append_locked(wc,
					      flush_words * sizeof(__le32),
					      WC_TBUS_FIFO, WC_JOB_SCANOUT, 0);
			spin_unlock_irqrestore(&wc->irq_lock, flags);

			ret = wc_ring_reserve_locked(wc, &slot);
			if (ret)
				goto out;
			spin_lock_irqsave(&wc->irq_lock, flags);
			wc_ring_append_ctrl_locked(wc, sizeof(u32),
						   WC_TBUS_DB_READ,
						   WC_JOB_SCANOUT, 0,
						   WC_CB_READ);
			spin_unlock_irqrestore(&wc->irq_lock, flags);
		}

		/*
		 * swap_wait_drain=2, LAB: the vendor's own request with only Wait
		 * 0x0d, sent the vendor's way -- display preamble on the ordinary
		 * FIFO and a PassToken stop to every other Cougar's FIFO as plain
		 * ring jobs, then the request HELD on the head Cougar's FIFO.  The
		 * question: does that barrier hold the FILL until every Cougar
		 * has landed its frame, which the release's register ladder
		 * cannot see?
		 */
		if (READ_ONCE(param_swap_wait_drain) == 2) {
			u32 pre_words, stop_words, c;
			__le32 *stop;

			ret = wc_ring_reserve_locked(wc, &slot);
			if (ret)
				goto out;
			stop = (__le32 *)(wc->slot_buf[slot] + 0x400);
			ret = wc_3d_build_swap_vendor_pieces(
				(__le32 *)wc->slot_buf[slot], stop,
				(__le32 *)(wc->slot_buf[slot] + 0x800), 0x100,
				&wc->context3d.target, completed_image,
				wc->width, wc->height, 2, &pre_words,
				&stop_words, &swap_words);
			if (ret)
				goto out;
			spin_lock_irqsave(&wc->irq_lock, flags);
			wc_ring_append_locked(wc, pre_words * sizeof(__le32),
					      WC_TBUS_FIFO, WC_JOB_SCANOUT, 0);
			spin_unlock_irqrestore(&wc->irq_lock, flags);
			for (c = 1; c < wc->num_cougars; c++) {
				ret = wc_ring_reserve_locked(wc, &slot);
				if (ret)
					goto out;
				memcpy(wc->slot_buf[slot], stop,
				       stop_words * sizeof(__le32));
				spin_lock_irqsave(&wc->irq_lock, flags);
				wc_ring_append_locked(wc,
						stop_words * sizeof(__le32),
						WC_TBUS_COUGAR(c),
						WC_JOB_SCANOUT, 0);
				spin_unlock_irqrestore(&wc->irq_lock, flags);
			}
			/* The request was built into the preamble's slot,
			 * which the ring now owns; rebuild it in its own. */
			ret = wc_ring_reserve_locked(wc, &slot);
			if (ret)
				goto out;
			ret = wc_3d_build_swap_vendor_pieces(
				(__le32 *)(wc->slot_buf[slot] + 0x800),
				(__le32 *)(wc->slot_buf[slot] + 0x400),
				(__le32 *)wc->slot_buf[slot], 0x100,
				&wc->context3d.target, completed_image,
				wc->width, wc->height, 2, &pre_words,
				&stop_words, &swap_words);
			if (ret)
				goto out;
			swap_tbus = WC_TBUS_COUGAR(0);
			goto hold;
		}
		ret = wc_ring_reserve_locked(wc, &slot);
		if (ret)
			goto out;
		/*
		 * swap_wait_drain=1, LAB: the vendor's Wait 0x0d ahead of the
		 * FILL (CGSwapBuffers' first sync slot).  The question it asks:
		 * does it hold each Cougar until its own rendering has landed --
		 * what the release's one-Cougar register ladder cannot see?
		 */
		if (READ_ONCE(param_swap_wait_drain))
			ret = wc_3d_build_swap_wait_for_target(
				(__le32 *)wc->slot_buf[slot],
				WC_RING_SLOT_BYTES / sizeof(__le32),
				&wc->context3d.target, completed_image,
				wc->width, wc->height, 2, &swap_words);
		else
			ret = wc_3d_build_swap_for_target(
				(__le32 *)wc->slot_buf[slot],
				WC_RING_SLOT_BYTES / sizeof(__le32),
				&wc->context3d.target, completed_image,
				wc->width, wc->height, &swap_words);
		if (ret)
			goto out;
hold:
		spin_lock_irqsave(&wc->irq_lock, flags);
		wc_ring_append_hold_locked(wc, swap_words * sizeof(__le32),
					   seq,
					   READ_ONCE(param_swap_queue) != 3,
					   swap_tbus);
		spin_unlock_irqrestore(&wc->irq_lock, flags);
		if (READ_ONCE(param_swap_queue) == 3)
			queue_work(system_unbound_wq, &wc->swap_flush_work);
		wc->swap_vblank_hits++;
		queued_async = true;
	} else if (param_swap_vblank && param_swap_async && wc->ring_ok &&
		   READ_ONCE(wc->irq_requested) && wc->swap_vrt_armed &&
		   wc->vrt_period_ns && wc->vrt_last) {
		unsigned int slot;

		/*
		 * The PROVEN default: drain and render-finish synchronously,
		 * then hold the FILL as a fresh chain for the VRT interrupt --
		 * exactly the pre-1.47 behaviour (gate b2 green).  The
		 * sequence still publishes below in this ioctl.
		 */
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
		ret = wc_ring_reserve_locked(wc, &slot);
		if (ret)
			goto out;
		ret = wc_3d_build_swap_for_target(
			(__le32 *)wc->slot_buf[slot],
			WC_RING_SLOT_BYTES / sizeof(__le32),
			&wc->context3d.target, completed_image,
			wc->width, wc->height, &swap_words);
		if (ret)
			goto out;
		spin_lock_irqsave(&wc->irq_lock, flags);
		/* Publishing here means the hold carries no sequence; the finish
		 * pair just ran, so the hold is flushed. */
		wc_ring_append_hold_locked(wc, swap_words * sizeof(__le32), 0, true,
					   WC_TBUS_FIFO);
		spin_unlock_irqrestore(&wc->irq_lock, flags);
		wc->swap_vblank_hits++;
		wc->swap_drain_ns += ktime_to_ns(ktime_sub(t1, t0));
		wc->swap_finish_ns += ktime_to_ns(ktime_sub(t2, t1));
	} else {
		/* Three phases, timed apart: whether 122 ms per swap was the
		 * fragment pipeline draining or this driver sleeping was once
		 * never checked. */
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
		 * swap_stream_wait=1, LAB: no CPU poll -- the vendor's in-stream
		 * vertical-blank wait ahead of the FILL, then a render finish
		 * behind it so the time and the scanline at which the engine got
		 * past the FILL can be read off (wc_swap_stream_wait_record()).
		 */
		u32 stream_wait = param_swap_vblank ?
				  READ_ONCE(param_swap_stream_wait) : 0;
		ktime_t tpkt;

		/*
		 * swap_stream_wait=5/6, LAB: the vendor's own request -- its
		 * full vsync patch (5) or only Wait 0x0d (6) -- sent the way
		 * CGSwapBuffers sends it: the stop to every other Cougar's FIFO
		 * first, then the request to the head Cougar's, after our
		 * display preamble on the ordinary FIFO.
		 */
		if (stream_wait == 5 || stream_wait == 6) {
			ret = wc_swap_vendor_form_locked(wc, completed_image,
							 stream_wait - 4);
			if (ret)
				goto out;
			tpkt = ktime_get();
			ret = wc_3d_render_finish_locked(wc);
			if (ret)
				goto out;
			wc_swap_stream_wait_record(wc, tpkt);
			goto sync_done;
		}
		if (stream_wait)
			ret = wc_3d_build_swap_wait_for_target(wc->dmabuf,
				       WC_DMABUF_SIZE / sizeof(__le32),
				       &wc->context3d.target, completed_image,
				       wc->width, wc->height, stream_wait,
				       &swap_words);
		else
			ret = wc_3d_build_swap_for_target(wc->dmabuf,
				       WC_DMABUF_SIZE / sizeof(__le32),
				       &wc->context3d.target, completed_image,
				       wc->width, wc->height, &swap_words);
		if (ret)
			goto out;
		if (param_swap_vblank && !stream_wait) {
			ktime_t tvb = ktime_get();

			if (wc_vblank_window_open(wc, true))
				wc->swap_vblank_hits++;
			else
				wc->swap_vblank_misses++;
			wc->swap_vblank_wait_ns +=
				ktime_to_ns(ktime_sub(ktime_get(), tvb));
		}
		tpkt = ktime_get();
		ret = __wc_dma_run_locked(wc, wc->dmabuf_bus,
					  swap_words * sizeof(__le32),
					  WC_TBUS_FIFO, 0);
		if (param_swap_vblank && !stream_wait)
			wc_vblank_window_close(wc);
		if (ret)
			goto out;
		if (stream_wait) {
			ret = wc_3d_render_finish_locked(wc);
			if (ret)
				goto out;
			wc_swap_stream_wait_record(wc, tpkt);
		}
sync_done:
		wc->swap_drain_ns += ktime_to_ns(ktime_sub(t1, t0));
		wc->swap_finish_ns += ktime_to_ns(ktime_sub(t2, t1));
		wc->swap_packet_ns += ktime_to_ns(ktime_sub(ktime_get(), t2));
	}
	wc->swap_count++;
	wc->swap_lock_ns += ktime_to_ns(ktime_sub(tlock, tenter));
	wc->swap_ioctl_ns += ktime_to_ns(ktime_sub(ktime_get(), tenter));

	wc->context3d.display_image = completed_image;
	wc->context3d.draw_image = next_image;
	wc_3d_shared_image1_locked(wc, next_image);
	wc_dmatrace(wc, WC_DT_SWAP, 0, completed_image, next_image, (u32)seq,
		    queued_async);

	wc->context3d.drawn_images &= ~BIT(next_image);

	/*
	 * A swap_queue swap does NOT publish: its sequence publishes from
	 * wc_ring_release_held when the FILL is actually issued.  A client
	 * that waits the returned sequence blocks until the present -- the
	 * ABI 1.47 contract -- and one that does not is free immediately.
	 * The default arm falls through to the publication below, exactly as
	 * before.
	 */
	if (queued_async) {
		*out_seq = seq;
		drm_dbg(&wc->drm,
			"SWAP seq %llu queued: display IMAGE%u at the edge, next DRAW IMAGE%u (%08x)\n",
			(unsigned long long)seq, completed_image, next_image,
			wc->context3d.target.color_mode);
		ret = 0;
		goto out;
	}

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
	wc_dma_unlock(wc);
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
 * Turning it OFF must establish IMAGE0 over the full screen with the same
 * packet swap uses.  The modeset bookkeeping alone cannot prove that every
 * control-plane pixel selects IMAGE0 after a live layout change.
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
	wc_engine_lock(wc);
	/*
	 * Fast clear: this consumer can expose the colour planes to a reader that does
	 * NOT resolve a tag (the CPU BAR0 aperture), or it changes the target the
	 * tag belongs to.  Materialize first.
	 */
	wc_3d_fastclear_retire_locked(wc);
	if (READ_ONCE(wc->dma_stopping)) {
		ret = -ENODEV;
		goto out;
	}
	if (wc_engine_is_wedged(wc)) {
		ret = -EIO;
		goto out;
	}
	ret = wc_3d_select_shared_locked(wc);
	if (ret)
		goto out;
	/* A private pbuffer has no second physical image to alternate with. */
	if (wc->context3d.target.explicit_base || !wc->context3d.target.valid) {
		ret = -EOPNOTSUPP;
		goto out;
	}
	if (wc->context3d.msaa_active &&
	    wc->context3d.double_buffered != enable) {
		ret = -EBUSY;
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

	/* A modeset resets display_image to zero, but the control planes can
	 * still select IMAGE1 over part of the new layout.  Repainting IMAGE0
	 * cannot repair that: the exit witness changed scanout only after this
	 * full-screen select, with both colour images byte-identical throughout.
	 * Always establish IMAGE0 when leaving double buffering; see
	 * docs/12-buffers-and-presentation.md section 12.3.7. */
	if (!enable) {
		seq = wc->submit_seq_next;
		if (seq) {
			ret = wc_3d_render_finish_locked(wc);
			if (ret)
				goto out;
		}
		ret = wc_3d_build_swap_for_target(wc->dmabuf,
				       WC_DMABUF_SIZE / sizeof(__le32),
				       &wc->context3d.display_target, 0,
				       wc->width, wc->height, &swap_words);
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
	wc_3d_shared_image1_locked(wc, enable);
	drm_dbg(&wc->drm,
		 "3D buffering: %s (display IMAGE%u, draw IMAGE%u, colour mode %08x)\n",
		 enable ? "double" : "single", wc->context3d.display_image,
		 wc->context3d.draw_image,
		 wc->context3d.shared_target.color_mode);
	ret = 0;
out:
	wc_dma_unlock(wc);
	return ret;
}

/* Per-file hidden-draw membership (dma_mutex held by the caller). */
bool wc_3d_hidden_draw_has(const struct wildcat_device *wc,
			   const struct drm_file *file)
{
	const struct wildcat_file *priv = file->driver_priv;

	return priv && priv->hidden_draw && !priv->x11_suspended;
}

int wc_3d_hidden_draw_add(struct wildcat_device *wc, struct drm_file *file)
{
	struct wildcat_file *priv = file->driver_priv;

	if (wc_3d_hidden_draw_has(wc, file))
		return 0;
	priv->hidden_draw = true;
	wc->context3d.hidden_draw_count++;
	return 0;
}

bool wc_3d_hidden_draw_remove(struct wildcat_device *wc,
			      const struct drm_file *file)
{
	struct wildcat_file *priv = file->driver_priv;
	bool active;

	if (!priv || !priv->hidden_draw)
		return false;
	active = !priv->x11_suspended;
	priv->hidden_draw = false;
	if (active)
		wc->context3d.hidden_draw_count--;
	return active;
}

/*
 * Bring the buffering mode in line with who holds what (ABI 1.55).  Called
 * WITHOUT dma_mutex, after the owner/hidden bookkeeping changed:
 *
 *  - an owner keeps the device double-buffered and free to alternate images;
 *  - with no owner but hidden files, the device is double-buffered AND IMAGE0
 *    must be the displayed image -- X paints IMAGE0 and the hidden band lives
 *    in IMAGE1.  If a departing owner left IMAGE1 on the glass, the disable
 *    path's IMAGE0 select runs first, then buffering is re-enabled;
 *  - with neither, the module-parameter default returns.
 */
int wc_3d_settle_buffering(struct wildcat_device *wc)
{
	bool owner, hidden, want;
	u8 display_image;
	int ret;

	mutex_lock(&wc->dma_mutex);
	owner = wc->context3d.double_buffer_owner != NULL;
	hidden = wc->context3d.hidden_draw_count != 0;
	display_image = wc->context3d.display_image;
	wc_dma_unlock(wc);

	want = owner || hidden ||
	       (READ_ONCE(param_double_buffer) &&
		READ_ONCE(param_display_target));
	if (!want)
		return wc_3d_set_double_buffer(wc, false);
	if (!owner && hidden && display_image != 0) {
		ret = wc_3d_set_double_buffer(wc, false);
		if (ret)
			return ret;
	}
	return wc_3d_set_double_buffer(wc, true);
}

/*
 * ABI 1.36 target selection.  The client chooses dimensions, never an address:
 * the legacy primary-node target uses the entire private arena while bound.
 */
int wc_3d_set_target(struct wildcat_device *wc, struct drm_file *file,
		     bool offscreen, u32 width, u32 height,
		     struct wc_render_target *object)
{
	struct pci_dev *pdev = to_pci_dev(wc->drm.dev);
	const struct wildcat_file *priv = file->driver_priv;
	struct wc3d_target target;
	unsigned long irq_flags;
	u64 generation, seq;
	bool keep, color_only, independent;
	int ret;

	if (!wc->dma_ok || READ_ONCE(wc->dma_stopping))
		return -ENODEV;
	if (wc_engine_is_wedged(wc))
		return -EIO;
	if (wc->raw_dma_blocked ||
	    wc->ucode_mode != DRM_WILDCAT_UCODE_GEOMETRY)
		return -EOPNOTSUPP;

	mutex_lock(&wc->dma_mutex);
	wc_3d_trace_target_locked(wc, file,
				  offscreen ? "bind-enter" : "unbind-enter", 0);
	color_only = offscreen ? object && priv->x11_suspended :
				  wc_3d_target_color_only_locked(wc, file);
	independent = color_only;
	if (wc->render_target_count) {
		ret = -EBUSY;
		goto out;
	}
	if (offscreen && priv->x11_suspended && !color_only) {
		ret = -EBUSY;
		goto out;
	}
	/*
	 * ABI 1.111: a bind that must not change the display buffering.  The
	 * file that holds it -- the exclusive owner, or a hidden-image holder --
	 * keeps it across an excursion into its own explicit target, and the
	 * file that ends its own excursion never resets anybody's.  Selecting
	 * an explicit target is a per-file choice (section 12.2.6), so nothing
	 * about the display images has to change for it.
	 *
	 * Before, the bind reset the device to single buffering and cleared
	 * the drawn-since-swap record, so Mesa gave its buffering up first: the
	 * exclusive owner's release put IMAGE0 on the display mid-frame (on
	 * alternate frames that was the half-drawn back), the return drew into
	 * the image holding the previous front, and a handover swap after the
	 * excursion was skipped as "nothing drawn".  See
	 * docs/12-buffers-and-presentation.md section 12.3.8.
	 */
	keep = !independent &&
	       (wc->context3d.double_buffer_owner == file ||
		wc_3d_hidden_draw_has(wc, file) ||
		(!offscreen && wc->context3d.target_owner == file));
	/* Target and IMAGE selection are device-global.  A competing file must
	 * not reset an owner's target during the claim-to-enable interval, and
	 * no file may reset a hidden lease's IMAGE1 routing.  Check before
	 * retiring its tag;
	 * see docs/12-buffers-and-presentation.md section 12.10.5. */
	if (!independent && !keep &&
	    ((wc->context3d.double_buffer_owner &&
	      wc->context3d.double_buffer_owner != file) ||
	     wc->context3d.hidden_draw_count)) {
		ret = -EBUSY;
		goto out;
	}
	wc_engine_lock(wc);
	/*
	 * A suspended X client can use the explicit target alongside the
	 * display client, with its existing colour-only policy.
	 */
	if (independent && !offscreen) {
		/*
		 * This releases the caller's private target. Drop ownership and finish
		 * the switch here rather than leaving it to the next operation:
		 * SWAP and DOUBLE_BUFFER do not select a target, so a deferred
		 * switch left context3d.target holding the explicit descriptor
		 * and DOUBLE_BUFFER refused with -EOPNOTSUPP on
		 * target.explicit_base for the next client of the display.
		 */
		if (wc->context3d.target_owner != file) {
			ret = -EACCES;
			goto out;
		}
		wc->context3d.target_owner = NULL;
		wc->context3d.target_owner_coexists = false;
		wc->context3d.target_owner_color_only = false;
		ret = wc_3d_select_target_locked(wc, file);
		if (ret)
			goto out;
		generation = ++wc->context3d.target_generation;
		drm_dbg(&wc->drm, "3D target gen %llu: independent target unbound\n",
			(unsigned long long)generation);
		ret = 0;
		goto out;
	}
	if ((wc->context3d.target_owner &&
	     wc->context3d.target_owner != file) ||
	    wc->context3d.msaa_active ||
	    (wc->context3d.accum_owner &&
	     wc->context3d.accum_owner != file)) {
		ret = -EBUSY;
		goto out;
	}
	/*
	 * Fast clear: this consumer can expose the colour planes to a reader that does
	 * NOT resolve a tag (the CPU BAR0 aperture), or it changes the target the
	 * tag belongs to.  Materialize first.
	 */
	wc_3d_fastclear_retire_locked(wc);
	if (READ_ONCE(wc->dma_stopping)) {
		ret = -ENODEV;
		goto out;
	}
	if (wc_engine_is_wedged(wc)) {
		ret = -EIO;
		goto out;
	}
	if (!wc->context3d.display_target.valid ||
	    !wc->context3d.private_target.valid) {
		ret = -EOPNOTSUPP;
		goto out;
	}
	if (offscreen) {
		u64 reservation_end;

		if (!independent && !keep && wc->context3d.double_buffered) {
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

	if (independent) {
		/*
		 * Nothing is reprogrammed here, so the presenting file's frame
		 * in flight is not disturbed and needs no boundary: this
		 * records the destination, and the first operation from this
		 * file selects it (wc_3d_select_target_locked).
		 */
		wc->context3d.explicit_target = target;
		wc->context3d.target_owner = file;
		wc->context3d.target_owner_coexists = true;
		wc->context3d.target_owner_color_only = color_only;
		generation = ++wc->context3d.target_generation;
		drm_dbg(&wc->drm,
			"3D target gen %llu: suspended X client bound offscreen %ux%u, BAR0 +%08x, per-Cougar +%08x, PB %08x\n",
			(unsigned long long)generation,
			target.width,
			target.height, target.global_byte_offset,
			target.per_cougar_byte_offset, target.pixel_pitch_base);
		ret = 0;
		goto out;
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

	/*
	 * Accumulation addresses are derived from the target.  The owning Mesa
	 * context invalidates its mirror on the corresponding framebuffer bind.
	 */
	wc->context3d.accum_owner = NULL;
	wc->context3d.accum_cookie = 0;
	if (keep) {
		/*
		 * The boundary above finished the outgoing destination.  The
		 * shared descriptor still carries the IMAGE1 routing of the
		 * drawn image, so the return draws where the file drew before;
		 * double_buffered, display_image, draw_image and drawn_images
		 * are the display's and stay as they are.
		 */
		if (offscreen) {
			wc->context3d.explicit_target = target;
			wc->context3d.target_owner = file;
		} else if (wc->context3d.target_owner == file) {
			wc->context3d.target_owner = NULL;
		}
		wc->context3d.target_owner_coexists = offscreen;
		wc->context3d.target_owner_color_only = false;
		wc->context3d.explicit_programmed = offscreen;
		wc->context3d.front_programmed = false;
		wc->context3d.target = offscreen ? target :
					wc->context3d.shared_target;
		wc->target_keep_buffering++;
		generation = ++wc->context3d.target_generation;
		drm_dbg(&wc->drm,
			"3D target gen %llu: bound %s %ux%u keeping %s buffering (display IMAGE%u, draw IMAGE%u, drawn %#x)\n",
			(unsigned long long)generation,
			offscreen ? "offscreen" : "display",
			wc->context3d.target.width, wc->context3d.target.height,
			wc->context3d.double_buffered ? "double" : "single",
			wc->context3d.display_image, wc->context3d.draw_image,
			wc->context3d.drawn_images);
		ret = 0;
		goto out;
	}
	wc->context3d.target = target;
	wc->context3d.front_programmed = false;
	if (offscreen) {
		wc->context3d.explicit_target = target;
		wc->context3d.explicit_programmed = true;
	} else {
		wc->context3d.shared_target = target;
		wc->context3d.explicit_programmed = false;
	}
	wc->context3d.target_owner = offscreen ? file : NULL;
	wc->context3d.target_owner_coexists = false;
	wc->context3d.target_owner_color_only = false;
	wc->context3d.double_buffered = false;
	wc->context3d.display_image = 0;
	wc->context3d.draw_image = 0;
	generation = ++wc->context3d.target_generation;
	drm_dbg(&wc->drm,
		 "3D target gen %llu: bound %s %ux%u, BAR0 +%08x, per-Cougar +%08x, PB %08x\n",
		 (unsigned long long)generation,
		 offscreen ? "offscreen" : "display", target.width,
		 target.height, target.global_byte_offset,
		 target.per_cougar_byte_offset, target.pixel_pitch_base);
	ret = 0;
out:
	if (!ret)
		wc->bound_render_target = offscreen ? object : NULL;
	wc_3d_trace_target_locked(wc, file,
				  offscreen ? "bind-exit" : "unbind-exit", ret);
	wc_dma_unlock(wc);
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
	/*
	 * The explicit target's pixel base also selects its depth and stencil.
	 * The caller selects the file's layout before this read. Keep the
	 * explicit-readback parameter for diagnosis.
	 */
	if (!wc->context3d.target.valid ||
	    (wc->context3d.target.explicit_base &&
	     !READ_ONCE(param_zs_readback_explicit)) ||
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
			x, gl_y, width, rows, render_command, false,
			&setup_words, &close_words);
		if (ret)
			return ret;

		memset(pixel, WC_POISON_BYTE, pixel_bytes);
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

		/* Readback changes GCR and the colour mode just like a draw.
		 * Invalidate the cached 2D state before the setup can execute. */
		wc->context3d.machine_3d = true;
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
			     u32 width, u32 height, u32 *out,
			     bool opposite_image)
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
			opposite_image,
			&setup_words, &close_words);
		if (ret)
			return ret;

		memset(pixel, WC_POISON_BYTE, pixel_bytes);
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

		/* In particular, hidden-window readback selects IMAGE1. Without
		 * this, text DMA after a read-only GL operation inherits that
		 * selection and skips wc_restore_2d_machine_locked(). */
		wc->context3d.machine_3d = true;
		ret = __wc_dma_kick_wait_locked(wc, wc->cb_bus,
						"colour readback timeout");
		if (ret)
			return ret;
		dma_rmb();

		for (row = 0; row < rows; row++) {
			const __le32 *src = pixel + (rows - 1 - row) * width;
			u32 *dst = out + (done + row) * width;

			for (column = 0; column < width; column++) {
#ifdef __BIG_ENDIAN
				/* DMA bytes are RGBA; canonical ARGB on this CPU
				 * is the same word rotated right by one byte. */
				dst[column] = ror32((__force u32)src[column], 8);
#else
				dst[column] =
					wc_xrgb_to_rlow(le32_to_cpu(src[column]));
#endif
			}
		}
		done += rows;
	}

	return 0;
}

/*
 * The texcopy probe: run the engine-side framebuffer-to-texture copy and say
 * whether it moved the right pixels.  Caller holds dma_mutex and has already taken the
 * texture allocation, because the pool helpers live in wildcat_main.c.
 *
 * Deliberately an ODD, non-power-of-two rectangle at a NON-ZERO destination:
 * a full-texture copy at (0,0) would pass on a packet that ignored both
 * rectangles entirely, which is the failure this exists to catch.
 */
/* The colour readback and the texture readback need not agree on byte order --
 * one reassembles the engine's ordered pixel words, the other memcpy's raw
 * texels.  Measure the relationship instead of assuming it. */
static u32 wc_texcopy_rot(u32 v, unsigned int bytes)
{
	return bytes ? (v << (8 * bytes)) | (v >> (32 - 8 * bytes)) : v;
}

int wc_texcopy_probe_run(struct seq_file *m, struct wildcat_device *wc,
			 u32 address, u32 tex_w, u32 tex_h)
{
	const u32 src_x = 13, src_y = 7, dst_x = 5, dst_y = 9;
	const u32 w = 37, h = 23;
	const struct wc3d_target *t = &wc->context3d.target;
	size_t tex_texels = (size_t)tex_w * tex_h;
	size_t rect_texels = (size_t)w * h;
	u32 *tex = NULL, *fb = NULL, *fill = NULL, *mirror = NULL;
	u32 mirror_diff = 0, control_diff = 0;
	bool mirror_ok = false, control_ok = false;
	u32 still_poison = 0, match[4][2] = { { 0 } };
	u32 match_top = 0, match_flip = 0;
	unsigned int best_rot = 0, best_flip = 0, k;
	u32 first_bad_r = 0, first_bad_c = 0;
	u32 distinct = 0;
	bool have_bad = false, painted = false;
	u32 r, c;
	int ret;

	if (!t->valid) {
		seq_puts(m, "no valid 3D target: nothing to copy from\n");
		return -ENODEV;
	}
	if (src_x + w > t->width || src_y + h > t->height ||
	    dst_x + w > tex_w || dst_y + h > tex_h)
		return -EINVAL;

	tex = kvmalloc_array(tex_texels, sizeof(u32), GFP_KERNEL);
	mirror = kvmalloc_array(tex_texels, sizeof(u32), GFP_KERNEL);
	fb = kvmalloc_array(rect_texels, sizeof(u32), GFP_KERNEL);
	fill = kvmalloc_array(tex_texels, sizeof(u32), GFP_KERNEL);
	if (!tex || !mirror || !fb || !fill) {
		ret = -ENOMEM;
		goto out;
	}

	seq_printf(m,
		   "target %ux%u %s (colour mode %08x, base %08x); texture %ux%u at %08x\n",
		   t->width, t->height,
		   t->explicit_base ? "private" : "display",
		   t->color_mode, t->pixel_pitch_base, tex_w, tex_h, address);
	seq_printf(m, "copy %ux%u from source (%u,%u) to texel (%u,%u)\n",
		   w, h, src_x, src_y, dst_x, dst_y);

	/*
	 * Paint an ASYMMETRIC pattern into the source first.  The first run of
	 * this probe reported a clean pass against an all-zero source rectangle,
	 * which proves only that zeros equal zeros: every orientation matches, a
	 * transposed copy matches, and a packet that ignored the source entirely
	 * would match too.  Three nested rectangles in three colours, none of
	 * them symmetric in x or y, make every one of those distinguishable.
	 *
	 * This draws on the visible screen, inside the source rectangle only.  It
	 * is a lab probe behind texcopy_probe=1; X repaints over it.
	 */
	if (!t->explicit_base) {
		wc_rop_wait(wc->regs);
		wc_fill_jfb(wc->regs, src_x, src_y, w, h,
			    wc_xrgb_to_rlow(0x00204060), WC_ROP_COPY, U32_MAX);
		wc_fill_jfb(wc->regs, src_x + 3, src_y + 2, w - 11, h - 9,
			    wc_xrgb_to_rlow(0x00c08040), WC_ROP_COPY, U32_MAX);
		wc_fill_jfb(wc->regs, src_x + w - 4, src_y, 1, h - 6,
			    wc_xrgb_to_rlow(0x00ff00ff), WC_ROP_COPY, U32_MAX);
		wc_rop_wait(wc->regs);
		painted = true;
	} else {
		seq_puts(m,
			 "source is a private target: cannot paint it from the 2D engine, using its current contents\n");
	}

	/*
	 * Poison first, so "the engine wrote nothing" cannot look like black --
	 * and poison each replica DIFFERENTLY, which is the control for the
	 * mirroring check below.  "Cougar 1 equals Cougar 0" proves nothing if
	 * the readback's replica selector is ignored and both reads return the
	 * same replica; a distinct fill per replica is what makes the selector
	 * demonstrably work before the result is believed.
	 */
	memset(fill, WC_POISON_BYTE, tex_texels * sizeof(u32));
	ret = wc_tex_upload_locked(wc, DRM_WILDCAT_TEX_TARGET_2D, tex_w, tex_h,
				   1, address, 1, 0, 0, fill);
	if (ret) {
		seq_printf(m, "poison upload to Cougar 0 failed (%d)\n", ret);
		goto out;
	}
	memset(fill, WC_TEXCOPY_POISON2_BYTE, tex_texels * sizeof(u32));
	ret = wc_tex_upload_locked(wc, DRM_WILDCAT_TEX_TARGET_2D, tex_w, tex_h,
				   1, address, 2, 0, 0, fill);
	if (ret) {
		seq_printf(m, "poison upload to Cougar 1 failed (%d)\n", ret);
		goto out;
	}
	ret = wc_tex_readback_locked(wc, DRM_WILDCAT_TEX_TARGET_2D, tex_w,
				     tex_h, 1, address, 0, 0, 0, tex);
	if (!ret)
		ret = wc_tex_readback_locked(wc, DRM_WILDCAT_TEX_TARGET_2D,
					     tex_w, tex_h, 1, address, 1, 0,
					     0, mirror);
	if (ret) {
		seq_printf(m, "control readback failed (%d)\n", ret);
		goto out;
	}
	for (r = 0; r < tex_texels; r++)
		if (mirror[r] != tex[r])
			control_diff++;
	control_ok = (control_diff == tex_texels);
	seq_printf(m,
		   "control: per-replica poison %08x / %08x differs in %u of %zu texels%s\n",
		   tex[0], mirror[0], control_diff, tex_texels,
		   control_ok ? " -- the replica selector works" :
				" -- SELECTOR SUSPECT, the mirroring result below is not evidence");
	/* Restore the uniform poison both replicas started from. */
	memset(fill, WC_POISON_BYTE, tex_texels * sizeof(u32));
	ret = wc_tex_upload_locked(wc, DRM_WILDCAT_TEX_TARGET_2D, tex_w, tex_h,
				   1, address, wc_tex_cougar_mask(wc), 0,
				   0, fill);
	if (ret) {
		seq_printf(m, "poison restore failed (%d)\n", ret);
		goto out;
	}

	/* What the engine itself says is in the source rectangle right now. */
	ret = wc_color_readback_locked(wc, src_x, src_y, w, h, fb, false);
	if (ret) {
		seq_printf(m, "source colour readback failed (%d)\n", ret);
		goto out;
	}

	ret = wc_tex_copy_locked(wc, &wc->context3d.target, address,
				 tex_w, tex_h, src_x, src_y,
				 dst_x, dst_y, w, h);
	if (ret) {
		seq_printf(m, "COPY PACKET FAILED (%d)\n", ret);
		goto out;
	}

	ret = wc_tex_readback_locked(wc, DRM_WILDCAT_TEX_TARGET_2D, tex_w,
				     tex_h, 1, address, 0, 0, 0, tex);
	if (ret) {
		seq_printf(m, "texture readback failed (%d)\n", ret);
		goto out;
	}

	/*
	 * The mirrored half.  A texture must be present in BOTH Cougars to be
	 * sampled, while the colour target it came from is split across them, so
	 * "the copy performed the split-to-mirrored transform" is the claim that
	 * actually matters -- and reading only Cougar 0 cannot support it.
	 */
	ret = wc_tex_readback_locked(wc, DRM_WILDCAT_TEX_TARGET_2D, tex_w,
				     tex_h, 1, address, 1, 0, 0, mirror);
	if (ret) {
		seq_printf(m, "second-replica readback failed (%d); mirroring unproven\n",
			   ret);
		mirror_ok = false;
		ret = 0;
	} else {
		mirror_ok = true;
		for (r = 0; r < tex_texels; r++)
			if (mirror[r] != tex[r])
				mirror_diff++;
	}

	for (r = 0; r < tex_texels; r++)
		if (tex[r] == WC_POISON_WORD)
			still_poison++;
	for (r = 0; r < h; r++) {
		for (c = 0; c < w; c++) {
			u32 got = tex[(dst_y + r) * tex_w + dst_x + c];
			u32 want = fb[r * w + c];
			u32 want_flipped = fb[(h - 1 - r) * w + c];

			for (k = 0; k < 4; k++) {
				if (got == wc_texcopy_rot(want, k))
					match[k][0]++;
				if (got == wc_texcopy_rot(want_flipped, k))
					match[k][1]++;
			}
		}
	}
	for (k = 0; k < 4; k++) {
		if (match[k][0] > match[best_rot][best_flip]) {
			best_rot = k;
			best_flip = 0;
		}
		if (match[k][1] > match[best_rot][best_flip]) {
			best_rot = k;
			best_flip = 1;
		}
	}
	match_top = match[0][0];
	match_flip = match[0][1];
	for (r = 0; r < h && !have_bad; r++)
		for (c = 0; c < w && !have_bad; c++)
			if (tex[(dst_y + r) * tex_w + dst_x + c] !=
			    wc_texcopy_rot(fb[(best_flip ? h - 1 - r : r) * w + c],
					   best_rot)) {
				have_bad = true;
				first_bad_r = r;
				first_bad_c = c;
			}

	for (r = 0; r < rect_texels; r++)
		if (fb[r] != fb[0])
			distinct++;

	seq_printf(m,
		   "still poison %u of %zu texels (%zu outside the destination rectangle)\n",
		   still_poison, tex_texels, tex_texels - rect_texels);
	seq_printf(m, "source painted %s, %u of %zu texels differ from the first\n",
		   painted ? "yes" : "no", distinct, rect_texels);
	seq_printf(m, "destination matches source: %u/%zu top-origin, %u/%zu row-flipped (identical byte order)\n",
		   match_top, rect_texels, match_flip, rect_texels);
	seq_printf(m, "best fit: %u/%zu at byte rotation %u, %s\n",
		   match[best_rot][best_flip], rect_texels, best_rot,
		   best_flip ? "row-flipped" : "top-origin");
	for (k = 0; k < 4; k++)
		seq_printf(m, "  rotation %u: %u top-origin, %u row-flipped\n",
			   k, match[k][0], match[k][1]);
	/* Raw words beside the verdict: a byte-order or channel-order
	 * difference has to be visible, not inferred from a count. */
	for (r = 0; r < 3 && r < h; r++)
		seq_printf(m, "  row %u: texture %08x %08x %08x | source %08x %08x %08x\n",
			   r,
			   tex[(dst_y + r) * tex_w + dst_x + 0],
			   tex[(dst_y + r) * tex_w + dst_x + 1],
			   tex[(dst_y + r) * tex_w + dst_x + 2],
			   fb[r * w + 0], fb[r * w + 1], fb[r * w + 2]);
	if (have_bad)
		seq_printf(m, "  first top-origin mismatch at (%u,%u)\n",
			   first_bad_c, first_bad_r);

	/* A uniform source makes every orientation match and proves nothing.
	 * The first run of this probe did exactly that and read as a pass. */
	if (!distinct)
		seq_puts(m,
			 "INCONCLUSIVE: the source rectangle is uniform, so any result matches it\n");
	else if (match_top == rect_texels && match_flip == rect_texels)
		seq_puts(m,
			 "INCONCLUSIVE: both orientations match a pattern that cannot tell them apart\n");
	else if (match[best_rot][best_flip] == rect_texels)
		seq_printf(m,
			   "PASS: the engine copied the framebuffer into texture memory (%s, byte rotation %u)\n",
			   best_flip ? "row-flipped" : "top-origin", best_rot);
	else if (still_poison == tex_texels)
		seq_puts(m, "FAIL: the texture is entirely poison -- the packet moved nothing\n");
	else
		seq_puts(m, "FAIL: the texture changed but does not match the source rectangle\n");
	if (!mirror_ok)
		seq_puts(m, "MIRROR: not read; the second replica is unproven\n");
	else if (mirror_diff)
		seq_printf(m,
			   "MIRROR FAIL: Cougar 1 differs from Cougar 0 in %u of %zu texels -- the copy did NOT mirror\n",
			   mirror_diff, tex_texels);
	else if (!control_ok)
		seq_puts(m,
			 "MIRROR INCONCLUSIVE: the replicas match, but the control did not show the selector distinguishes them\n");
	else
		seq_puts(m,
			 "MIRROR PASS: Cougar 1 is identical to Cougar 0, and the control proved the selector distinguishes them\n");
	ret = 0;
out:
	kvfree(fill);
	kvfree(fb);
	kvfree(mirror);
	kvfree(tex);
	return ret;
}

/*
 * Replace the overlay resident in a Tomcat code slot at run time, as
 * TCProcessRequestBuffer@00033f2f does for a request's segment list: every
 * DMA complete, then the drain ladder -- the input FIFO at its empty
 * baseline, GRFSTAT bit 15, the TC_STAT idle bit -- and only then the code,
 * behind the processor-select words and one load frame.  Unlike the cold load
 * (wc_ucode_send_segment) no init commands and no JFB tail follow: the vendor
 * sends none at run time.  `spins` receives the polls each rung took.
 *
 * Caller holds dma_mutex and has drained the ring.
 */
#define WC_UCODE_SWAP_POLLS	100000u		/* 1 us each: 100 ms per rung */

/* Keep the 1024-width A/B control available for regression testing. */
static unsigned int param_engine_copy_max_width = WC_ENGINE_COPY_MAX_WIDTH;
module_param_named(engine_copy_max_width, param_engine_copy_max_width, uint, 0644);
MODULE_PARM_DESC(engine_copy_max_width,
	"widest texture an engine copy may target (default 2048; 1024 is the regression control)");

unsigned int wc_engine_copy_max_width(void)
{
	return READ_ONCE(param_engine_copy_max_width);
}

/*
 * Whether a depth write leaves segment 12 behind it.  Nothing this driver
 * sends executes segment 12: no vendor selector table ever requests it
 * (docs/07-tomcat-microcode.md section 7.4.3), RHEL3 never loads it, and the
 * whole gate -- games included -- runs with it absent (overlays=0).  So the
 * overlay a depth write swaps in stays resident, and the next write finds it
 * there and swaps nothing.  1 puts segment 12 back after every write, the
 * pre-ABI-1.71 behaviour, for A/B.
 */
static bool param_zs_write_restore;
module_param_named(zs_write_restore, param_zs_write_restore, bool, 0644);
MODULE_PARM_DESC(zs_write_restore,
	"1=reload Tomcat segment 12 after each ZS_WRITE; 0=leave the depth-write overlay resident (default)");

bool wc_zs_write_available(const struct wildcat_device *wc)
{
	return !wc->raw_dma_blocked &&
	       wc->ucode_mode == DRM_WILDCAT_UCODE_GEOMETRY &&
	       wc->ucode_segments[WC3D_ZS_WRITE_OVERLAY].units;
}

static int wc_ucode_swap_segment_locked(struct wildcat_device *wc, u32 id,
					u32 spins[3])
{
	const struct wc_ucode_segment *s;
	__le32 *b = wc->dmabuf;
	u32 bytes, i;
	int ret;

	spins[0] = spins[1] = spins[2] = 0;
	if (wc->ucode_mode != DRM_WILDCAT_UCODE_GEOMETRY ||
	    id >= WC_UCODE_SEGMENT_COUNT)
		return -EINVAL;
	s = &wc->ucode_segments[id];
	if (!s->code || !s->units || s->units > 0xfff ||
	    (s->type != 1 && s->type != 2))
		return -EINVAL;
	if (wc->ucode_resident[s->type] == id)
		return 0;
	bytes = 3 * sizeof(*b) + s->units * 32;
	if (bytes > WC_DMABUF_SIZE)
		return -E2BIG;

	for (i = 0; i < WC_UCODE_SWAP_POLLS; i++) {
		if ((readl(wc->regs + WC_PY_GRFSTAT) & WC_GRFSTAT_IN_MASK) ==
		    WC_GRFSTAT_IN_EMPTY)
			break;
		udelay(1);
	}
	spins[0] = i;
	if (i == WC_UCODE_SWAP_POLLS)
		return -ETIMEDOUT;
	for (i = 0; i < WC_UCODE_SWAP_POLLS; i++) {
		if (readl(wc->regs + WC_PY_GRFSTAT) & WC_GRFSTAT_LADDER)
			break;
		udelay(1);
	}
	spins[1] = i;
	if (i == WC_UCODE_SWAP_POLLS)
		return -ETIMEDOUT;
	for (i = 0; i < WC_UCODE_SWAP_POLLS; i++) {
		if (readl(wc->regs + WC_TC_STAT) & WC_TC_STAT_IDLE)
			break;
		udelay(1);
	}
	spins[2] = i;
	if (i == WC_UCODE_SWAP_POLLS)
		return -ETIMEDOUT;

	b[0] = cpu_to_le32(WC_TC_LOAD_WCS_SYNC);
	b[1] = 0;
	b[2] = cpu_to_le32(WC_TC_OPCODE(WC_TC_OP_LOAD_WCS) | s->units | (s->addr << 12));
	memcpy(&b[3], s->code, s->units * 32);	/* LE file bytes, raw */
	ret = __wc_dma_run_locked(wc, wc->dmabuf_bus, bytes, WC_TBUS_FIFO, 0);
	if (!ret)
		wc->ucode_resident[s->type] = id;
	return ret;
}

/*
 * ABI 1.69/1.101 ZS_WRITE: host depth or stencil words into the selected
 * target plane through the vendor's DrawPixels (wildcat_zs_write.h,
 * docs/10-fragment-pipeline.md section 10.5.4).  `depth` holds height rows of
 * width samples, `stride` samples apart, top row first -- the readback's
 * layout and encoding.
 *
 * The rectangle is walked in column strips of at most WC3D_ZS_WRITE_MAX_WIDTH
 * samples and bands of at most WC_ZSW_BAND_ROWS rows, each its own complete
 * DrawPixels, packed into submissions of up to WC_ZSW_CLIENT_WORDS.  Overlay
 * segment 9 is resident for the whole walk, and the ordinary segment 12 goes
 * back afterwards whatever happened, unless the engine wedged.  Complete when
 * this returns.
 *
 * The band bound is ours, not the vendor's: __TCDrawPixelsDepth sends a whole
 * image as one packet when its buffer holds it, and nothing states how many
 * rows the microcode accepts, so the walk stays at a size far inside any buffer
 * the vendor could have used.
 *
 * Caller holds dma_mutex, has retired any fast-clear tag and drained the ring.
 */
#define WC_ZSW_BAND_ROWS	256u
#define WC_ZSW_CLIENT_WORDS	(128u * 1024u)

static int wc_zs_write_submit_locked(struct wildcat_device *wc,
				     const __le32 *client, u32 client_words)
{
	u32 words;
	bool first_use, exec_table;
	int ret;

	ret = wc_3d_build_stream_locked(wc, wc->dmabuf,
					WC_DMABUF_SIZE / sizeof(__le32),
					(const u32 *)client, client_words, 0,
					false, false, WC_TC_EXEC_TRI, &words,
					&first_use, &exec_table);
	if (ret)
		return ret;
	ret = __wc_dma_run_locked(wc, wc->dmabuf_bus, words * sizeof(__le32),
				  WC_TBUS_FIFO, 0);
	if (ret)
		return ret;
	wc->context3d.machine_3d = true;
	wc_3d_state_queued_locked(wc, first_use, exec_table, WC_TC_EXEC_TRI);
	return 0;
}

static int wc_zs_write_plane_locked(struct wildcat_device *wc, u32 x, u32 y,
				    u32 width, u32 height,
				    const u32 *depth, u32 stride, bool stencil)
{
	const struct wc3d_target *t = &wc->context3d.target;
	struct wc_texcopy_emit emit = { 0 };
	struct wc3d_writer writer = { .emit_word = wc_texcopy_emit_le };
	__le32 *client;
	u32 spins[3], band, column, used = 0;
	int ret, restore;

	BUILD_BUG_ON(wc3d_zs_write_words(WC3D_ZS_WRITE_MAX_WIDTH,
					 WC_ZSW_BAND_ROWS) >
		     WC_ZSW_CLIENT_WORDS);
	BUILD_BUG_ON(wc3d_stencil_write_words(WC3D_ZS_WRITE_MAX_WIDTH,
					 WC_ZSW_BAND_ROWS) >
		     WC_ZSW_CLIENT_WORDS);
	if (!wc->dma_ok || READ_ONCE(wc->dma_stopping))
		return -ENODEV;
	if (wc_engine_is_wedged(wc))
		return -EIO;
	if (!wc_zs_write_available(wc) || !t->valid ||
	    wc->context3d.msaa_active)
		return -EOPNOTSUPP;
	if (!depth || !width || !height || stride < width ||
	    x >= t->width || y >= t->height ||
	    width > t->width - x || height > t->height - y)
		return -EINVAL;

	client = kvmalloc_array(WC_ZSW_CLIENT_WORDS, sizeof(*client),
				GFP_KERNEL);
	if (!client)
		return -ENOMEM;
	ret = wc_ucode_swap_segment_locked(wc, WC3D_ZS_WRITE_OVERLAY, spins);
	if (ret)
		goto out;

	for (band = 0; band < height && !ret; band += WC_ZSW_BAND_ROWS) {
		u32 rows = min(height - band, WC_ZSW_BAND_ROWS);

		for (column = 0; column < width && !ret;
		     column += WC3D_ZS_WRITE_MAX_WIDTH) {
			u32 cols = min(width - column,
				       WC3D_ZS_WRITE_MAX_WIDTH);
			u32 need = stencil ?
				wc3d_stencil_write_words(cols, rows) :
				wc3d_zs_write_words(cols, rows);

			if (used + need > WC_ZSW_CLIENT_WORDS) {
				ret = wc_zs_write_submit_locked(wc, client,
								used);
				used = 0;
				if (ret)
					break;
			}
			emit.dst = client + used;
			emit.index = 0;
			writer.opaque = &emit;
			writer.count = 0;
			writer.capacity = need;
			if (wc3d_build_zs_write_plane(&writer, t, x + column,
						y + band, cols, rows,
						depth + (size_t)band * stride +
						column, stride, 0, 0,
						stencil) ||
			    writer.count != need || emit.index != need) {
				ret = -EINVAL;
				break;
			}
			used += need;
		}
	}
	if (!ret && used)
		ret = wc_zs_write_submit_locked(wc, client, used);
	if (!ret)
		ret = wc_3d_render_finish_locked(wc);
	if (wc_engine_is_wedged(wc)) {
		ret = -EIO;
		goto out;
	}
	if (READ_ONCE(param_zs_write_restore) && wc->ucode_segments[12].units) {
		restore = wc_ucode_swap_segment_locked(wc, 12, spins);
		if (restore)
			drm_err(&wc->drm,
				"ZS_WRITE: restoring Tomcat segment 12 failed (%d)\n",
				restore);
		if (!ret)
			ret = restore;
	}
out:
	kvfree(client);
	return ret;
}

int wc_zs_write_locked(struct wildcat_device *wc, u32 x, u32 y, u32 width,
		       u32 height, const u32 *depth, u32 stride)
{
	return wc_zs_write_plane_locked(wc, x, y, width, height, depth,
					stride, false);
}

int wc_stencil_write_locked(struct wildcat_device *wc, u32 x, u32 y,
			    u32 width, u32 height, const u32 *stencil,
			    u32 stride)
{
	return wc_zs_write_plane_locked(wc, x, y, width, height, stencil,
					stride, true);
}

/*
 * The depth-write lab probe: the first hardware run of the depth DrawPixels
 * stream (wildcat_zs_write.h).  Clears depth to a known value, swaps overlay
 * segment 9 in, writes a 16x16 ramp, swaps the ordinary group-B segment back
 * and reads the WHOLE depth plane back, so a write that landed anywhere --
 * shifted, scaled, flipped -- is found, and one that also touched other
 * samples is caught.  Colour is read around the rectangle before and after:
 * the stream masks the colour planes, and the raster colour it carries is a
 * loud green so an unmasked write shows.  Finally an ordinary clear proves the
 * engine still runs after the swap back.
 *
 * Each ramp word carries its own position -- row + 1 in bits 31:24, column + 1
 * in bits 23:16, 0xa5 in bits 15:8, low byte 0 for a 24-bit plane -- so every
 * written sample says where it came from, in either orientation.
 *
 * Behind zswrite_probe=1 and a named debugfs read, like the texcopy probe
 * (docs/15-testing-and-instruments.md section 15.2.5).  Caller holds
 * dma_mutex.
 */
#define WC_ZSW_MARK	0xa5u

static u32 wc_zsw_ramp(u32 row, u32 column)
{
	return ((row + 1) << 24) | ((column + 1) << 16) | (WC_ZSW_MARK << 8);
}

/* A distinct 24-bit depth word per sample, low byte 0: any misplaced,
 * dropped or repeated sample differs from its neighbours. */
static u32 wc_zsw_hash(size_t s)
{
	u32 v = (u32)s * 2654435761u;

	return (v ^ (v >> 13)) << 8;
}

static int wc_zsw_clear_depth_locked(struct wildcat_device *wc, u32 depth)
{
	u32 words;
	bool first_use;
	int ret;

	ret = wc_3d_build_clear_locked(wc, wc->dmabuf,
				       WC_DMABUF_SIZE / sizeof(__le32),
				       WC3D_CLEAR_DEPTH, 0, depth, 0, false, 0,
				       &words, &first_use);
	if (ret)
		return ret;
	ret = __wc_dma_run_locked(wc, wc->dmabuf_bus, words * sizeof(__le32),
				  WC_TBUS_FIFO, 0);
	if (ret)
		return ret;
	wc->context3d.machine_3d = true;
	wc_3d_state_queued_locked(wc, first_use, false, 0);
	return wc_3d_render_finish_locked(wc);
}

int wc_zswrite_probe_run(struct seq_file *m, struct wildcat_device *wc)
{
	const u32 x = 40, y = 24, w = 16, h = 16, margin = 8;
	const u32 d0 = 0x33333300u, d1 = 0x77777700u;
	const u32 raster_color = 0xff00ff00u;
	const struct wc3d_target *t = &wc->context3d.target;
	const u32 cx = x - margin, cy = y - margin;
	const u32 cw = w + 2 * margin, ch = h + 2 * margin;
	struct wc_texcopy_emit emit = { 0 };
	struct wc3d_writer writer = { .emit_word = wc_texcopy_emit_le };
	u32 *ramp = NULL, *zb = NULL, *cb = NULL, *ca = NULL;
	__le32 *client = NULL;
	size_t samples, s;
	u32 words, spins[3], client_words, i, j;
	u32 not_d0 = 0, changed = 0, hits = 0, exact = 0, flipped = 0;
	u32 other = 0, inside_ok = 0, colour_diff = 0, post_bad = 0;
	u32 min_i = U32_MAX, min_j = U32_MAX, max_i = 0, max_j = 0;
	bool first_use, exec_table;
	ktime_t t0;
	s64 write_us;
	u32 *pattern = NULL, full_bad = 0, rect_bad = 0;
	int ret;

	if (!wc->dma_ok || READ_ONCE(wc->dma_stopping))
		return -ENODEV;
	if (wc_engine_is_wedged(wc)) {
		seq_puts(m, "engine wedged: refusing\n");
		return -EIO;
	}
	if (wc->raw_dma_blocked ||
	    wc->ucode_mode != DRM_WILDCAT_UCODE_GEOMETRY) {
		seq_puts(m, "no resident geometry microcode\n");
		return -EOPNOTSUPP;
	}
	if (!wc->ucode_segments[WC3D_ZS_WRITE_OVERLAY].units) {
		seq_puts(m, "the container has no depth-write overlay\n");
		return -EOPNOTSUPP;
	}
	if (!t->valid || t->explicit_base || x + w + margin > t->width ||
	    y + h + margin > t->height) {
		seq_puts(m, "needs the display 3D target, at least 64x48\n");
		return -ENODEV;
	}

	samples = (size_t)t->width * t->height;
	ramp = kvmalloc_array(w * h, sizeof(u32), GFP_KERNEL);
	zb = kvmalloc_array(samples, sizeof(u32), GFP_KERNEL);
	cb = kvmalloc_array(cw * ch, sizeof(u32), GFP_KERNEL);
	ca = kvmalloc_array(cw * ch, sizeof(u32), GFP_KERNEL);
	client = kvmalloc_array(wc3d_zs_write_words(w, h), sizeof(__le32),
				GFP_KERNEL);
	if (!ramp || !zb || !cb || !ca || !client) {
		ret = -ENOMEM;
		goto out;
	}
	for (i = 0; i < h; i++)
		for (j = 0; j < w; j++)
			ramp[i * w + j] = wc_zsw_ramp(i, j);

	emit.dst = client;
	writer.opaque = &emit;
	writer.capacity = wc3d_zs_write_words(w, h);
	if (wc3d_build_zs_write(&writer, t, x, y, w, h, ramp, w, 0,
				raster_color) ||
	    writer.count != emit.index) {
		seq_puts(m, "stream builder refused the rectangle\n");
		ret = -EINVAL;
		goto out;
	}
	client_words = writer.count;
	seq_printf(m, "target %ux%u, colour mode %08x; rect %ux%u at (%u,%u) top-origin, GL lower-left y %u\n",
		   t->width, t->height, t->color_mode, w, h, x, y,
		   t->height - y - h);
	seq_printf(m, "stream: %u words (%u payload); overlay %u is %u units at %03x\n",
		   client_words, w * h, WC3D_ZS_WRITE_OVERLAY,
		   wc->ucode_segments[WC3D_ZS_WRITE_OVERLAY].units,
		   wc->ucode_segments[WC3D_ZS_WRITE_OVERLAY].addr);

	ret = wc_3d_fastclear_retire_locked(wc);
	if (ret) {
		seq_printf(m, "fast-clear retire failed (%d)\n", ret);
		goto out;
	}
	wc_ring_drain(wc);
	if (wc_engine_is_wedged(wc)) {
		ret = -EIO;
		goto out;
	}
	wc_write_gsr(wc, wc->gsr_main);

	/* 1. The baseline, and the control that the readback sees it. */
	ret = wc_zsw_clear_depth_locked(wc, d0);
	if (ret) {
		seq_printf(m, "baseline depth clear failed (%d)\n", ret);
		goto out;
	}
	ret = wc_depth_readback_locked(wc, 0, 0, t->width, t->height, zb);
	if (ret) {
		seq_printf(m, "baseline depth readback failed (%d)\n", ret);
		goto out;
	}
	for (s = 0; s < samples; s++)
		if (zb[s] != d0)
			not_d0++;
	seq_printf(m, "control: after a clear to %08x, %u of %zu samples differ%s\n",
		   d0, not_d0, samples,
		   not_d0 ? " -- THE BASELINE IS NOT CLEAN" : "");
	ret = wc_color_readback_locked(wc, cx, cy, cw, ch, cb, false);
	if (ret) {
		seq_printf(m, "colour readback (before) failed (%d)\n", ret);
		goto out;
	}

	/* 2. The overlay in. */
	ret = wc_ucode_swap_segment_locked(wc, WC3D_ZS_WRITE_OVERLAY, spins);
	seq_printf(m, "swap 12 -> %u: %d (ladder polls %u/%u/%u)\n",
		   WC3D_ZS_WRITE_OVERLAY, ret, spins[0], spins[1], spins[2]);
	if (ret)
		goto out;

	/* 3. The write. */
	ret = wc_3d_build_stream_locked(wc, wc->dmabuf,
					WC_DMABUF_SIZE / sizeof(__le32),
					(const u32 *)client, client_words, 0,
					false, false, WC_TC_EXEC_TRI, &words,
					&first_use, &exec_table);
	if (ret) {
		seq_printf(m, "stream wrap failed (%d)\n", ret);
		goto restore;
	}
	t0 = ktime_get();
	ret = __wc_dma_run_locked(wc, wc->dmabuf_bus, words * sizeof(__le32),
				  WC_TBUS_FIFO, 0);
	if (!ret) {
		wc->context3d.machine_3d = true;
		wc_3d_state_queued_locked(wc, first_use, exec_table,
					  WC_TC_EXEC_TRI);
		ret = wc_3d_render_finish_locked(wc);
	}
	write_us = ktime_us_delta(ktime_get(), t0);
	seq_printf(m, "depth write: %d after %lld us\n", ret, write_us);
	if (ret) {
		if (wc_engine_is_wedged(wc)) {
			seq_puts(m, "ENGINE WEDGED by the depth write: no restore attempted -- sync and reboot\n");
			goto out;
		}
	}

restore:
	/* 4. Segment 12 back only when asked for (zs_write_restore); by default
	 * the overlay stays resident, and step 7 then shows ordinary rendering
	 * working with it in the group-B slot. */
	if (READ_ONCE(param_zs_write_restore) && wc->ucode_segments[12].units) {
		int restore_ret = wc_ucode_swap_segment_locked(wc, 12, spins);

		seq_printf(m, "swap %u -> 12: %d (ladder polls %u/%u/%u)\n",
			   WC3D_ZS_WRITE_OVERLAY, restore_ret, spins[0],
			   spins[1], spins[2]);
		if (!ret)
			ret = restore_ret;
	} else {
		seq_printf(m, "segment %u stays resident in the group-B slot\n",
			   wc->ucode_resident[2]);
	}
	if (ret)
		goto out;

	/* 5. Where did it land? */
	ret = wc_depth_readback_locked(wc, 0, 0, t->width, t->height, zb);
	if (ret) {
		seq_printf(m, "depth readback (after) failed (%d)\n", ret);
		goto out;
	}
	for (i = 0; i < t->height; i++) {
		for (j = 0; j < t->width; j++) {
			u32 v = zb[(size_t)i * t->width + j];
			u32 r1 = v >> 24, c1 = (v >> 16) & 0xff;

			if (v == d0)
				continue;
			changed++;
			min_i = min(min_i, i);
			max_i = max(max_i, i);
			min_j = min(min_j, j);
			max_j = max(max_j, j);
			if (((v >> 8) & 0xff) == WC_ZSW_MARK && !(v & 0xff) &&
			    r1 >= 1 && r1 <= h && c1 >= 1 && c1 <= w) {
				hits++;
				if (j == x + c1 - 1 && i == y + r1 - 1)
					exact++;
				if (j == x + c1 - 1 && i == y + h - r1)
					flipped++;
			} else if (other++ < 6) {
				seq_printf(m, "  unexpected %08x at (%u,%u)\n",
					   v, j, i);
			}
		}
	}
	for (i = 0; i < h; i++)
		for (j = 0; j < w; j++)
			if (zb[(size_t)(y + i) * t->width + x + j] ==
			    ramp[i * w + j])
				inside_ok++;
	seq_printf(m, "after: %u samples changed", changed);
	if (changed)
		seq_printf(m, ", bounding box (%u,%u)-(%u,%u) [the rect is (%u,%u)-(%u,%u)]",
			   min_j, min_i, max_j, max_i, x, y, x + w - 1,
			   y + h - 1);
	seq_printf(m, "\n  %u carry a ramp word: %u at their own position, %u row-flipped; %u others\n",
		   hits, exact, flipped, other);
	seq_printf(m, "  rect corners: TL %08x TR %08x BL %08x BR %08x\n",
		   zb[(size_t)y * t->width + x],
		   zb[(size_t)y * t->width + x + w - 1],
		   zb[(size_t)(y + h - 1) * t->width + x],
		   zb[(size_t)(y + h - 1) * t->width + x + w - 1]);

	ret = wc_color_readback_locked(wc, cx, cy, cw, ch, ca, false);
	if (ret) {
		seq_printf(m, "colour readback (after) failed (%d)\n", ret);
		goto out;
	}
	for (s = 0; s < (size_t)cw * ch; s++)
		if (ca[s] != cb[s] && colour_diff++ < 3)
			seq_printf(m, "  colour changed at (%zu,%zu): %08x -> %08x\n",
				   cx + s % cw, cy + s / cw, cb[s], ca[s]);
	seq_printf(m, "colour: %u of %u samples around the rect changed\n",
		   colour_diff, cw * ch);

	/* 6. The engine after the swap back: an ordinary clear, read back. */
	ret = wc_zsw_clear_depth_locked(wc, d1);
	if (!ret)
		ret = wc_depth_readback_locked(wc, cx, cy, cw, ch, ca);
	if (ret) {
		seq_printf(m, "post-swap clear/readback failed (%d)\n", ret);
		goto out;
	}
	for (s = 0; s < (size_t)cw * ch; s++)
		if (ca[s] != d1)
			post_bad++;
	seq_printf(m, "post: a clear to %08x after the swap back, %u of %u samples differ\n",
		   d1, post_bad, cw * ch);

	if (!not_d0 && inside_ok == w * h && changed == w * h && !colour_diff &&
	    !post_bad)
		seq_puts(m, "PASS: the ramp is exact, in place, top-origin, nothing else changed, colour untouched, the engine runs after the swap back\n");
	else if (!not_d0 && flipped == w * h && changed == w * h)
		seq_puts(m, "FAIL (orientation): the ramp landed exactly but row-flipped\n");
	else
		seq_puts(m, "FAIL: see the counts above\n");

	/*
	 * 7. The ZS_WRITE walk: the whole target in strips and bands (1920 is
	 * not a multiple of the 124-sample strip, 1080 not of the band), then
	 * an odd rectangle over it that must change itself and nothing else.
	 */
	pattern = kvmalloc_array(samples, sizeof(u32), GFP_KERNEL);
	if (!pattern) {
		ret = -ENOMEM;
		goto out;
	}
	for (s = 0; s < samples; s++)
		pattern[s] = wc_zsw_hash(s);
	t0 = ktime_get();
	ret = wc_zs_write_locked(wc, 0, 0, t->width, t->height, pattern,
				 t->width);
	write_us = ktime_us_delta(ktime_get(), t0);
	if (!ret)
		ret = wc_depth_readback_locked(wc, 0, 0, t->width, t->height,
					       zb);
	if (ret) {
		seq_printf(m, "full-target write/readback failed (%d)\n", ret);
		goto out;
	}
	for (s = 0; s < samples; s++)
		if (zb[s] != pattern[s] && full_bad++ < 3)
			seq_printf(m, "  full: (%zu,%zu) %08x, wrote %08x\n",
				   s % t->width, s / t->width, zb[s],
				   pattern[s]);
	seq_printf(m, "full: %ux%u written in %lld us, %u of %zu samples differ\n",
		   t->width, t->height, write_us, full_bad, samples);
	/* The odd rectangle's words, read from a shifted place in the pattern
	 * buffer (stride = the target width) so they differ from what lies
	 * there now. */
	t0 = ktime_get();
	ret = wc_zs_write_locked(wc, 37, 51, 301, 263,
				 pattern + 7 * t->width + 3, t->width);
	write_us = ktime_us_delta(ktime_get(), t0);
	if (!ret)
		ret = wc_depth_readback_locked(wc, 0, 0, t->width, t->height,
					       zb);
	if (ret) {
		seq_printf(m, "rectangle write/readback failed (%d)\n", ret);
		goto out;
	}
	for (i = 0; i < t->height; i++) {
		for (j = 0; j < t->width; j++) {
			bool in = j >= 37 && j < 37 + 301 &&
				  i >= 51 && i < 51 + 263;
			u32 want = in ?
				pattern[(size_t)(i - 51 + 7) * t->width +
					j - 37 + 3] :
				pattern[(size_t)i * t->width + j];

			if (zb[(size_t)i * t->width + j] != want &&
			    rect_bad++ < 3)
				seq_printf(m, "  rect: (%u,%u) %08x, want %08x (%s)\n",
					   j, i, zb[(size_t)i * t->width + j],
					   want, in ? "inside" : "outside");
		}
	}
	seq_printf(m, "rect: 301x263 at (37,51) written in %lld us, %u of %zu samples wrong\n",
		   write_us, rect_bad, samples);
	seq_printf(m, "%s: the ZS_WRITE walk, full target and odd rectangle\n",
		   !full_bad && !rect_bad ? "WALK PASS" : "WALK FAIL");
	ret = 0;
out:
	kvfree(pattern);
	kvfree(client);
	kvfree(ca);
	kvfree(cb);
	kvfree(zb);
	kvfree(ramp);
	return ret;
}


/*
 * ABI 1.45: one in-framebuffer rectangle copy -- the vendor's ICDCopyPixels
 * frame -- through the same ordered FIFO the draws and the engine readback
 * use, so it lands strictly after every queued draw.  Unlike the readback
 * there is no device-to-host descriptor: the frame is one synchronous FIFO
 * run, and the raster operation is then waited idle the way the 2D upload
 * waits, so a wedge is caught here rather than by the next victim.
 *
 * The caller (the ioctl) holds dma_mutex, has retired any fast-clear tag
 * (the copy both reads and writes the colour planes) and drained the ring.
 */
int wc_copy_rect_locked(struct wildcat_device *wc, u32 src_x, u32 src_y,
			u32 dst_x, u32 dst_y, u32 width, u32 height,
			u32 zoom_x, u32 zoom_y)
{
	u32 words;
	int ret;

	if (!wc->dma_ok || READ_ONCE(wc->dma_stopping))
		return -ENODEV;
	if (wc_engine_is_wedged(wc))
		return -EIO;
	ret = wc_3d_build_copy_locked(wc, wc->dmabuf,
				      WC_DMABUF_SIZE / sizeof(__le32),
				      src_x, src_y, dst_x, dst_y,
				      width, height, zoom_x, zoom_y, &words);
	if (ret)
		return ret;
	/* The copy preamble also replaces shared window/fragment state. */
	wc->context3d.machine_3d = true;
	ret = __wc_dma_run_locked(wc, wc->dmabuf_bus, words * sizeof(__le32),
				  WC_TBUS_FIFO, 0);
	if (ret)
		return ret;
	if (!wc_rop_wait(wc->regs)) {
		wc_engine_wedge(wc, "copy-rect completion timeout");
		return -ETIMEDOUT;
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
		x, y, width, height, WC3D_READBACK_RENDER_COLOR, false,
		&setup_words, &close_words);
	if (ret) {
		drm_err(&wc->drm,
			"readback_probe: %ux%u command build failed at %u,%u (%d)\n",
			width, height, x, y, ret);
		return ret;
	}

	memset(pixel, WC_POISON_BYTE, pixel_bytes);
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

	wc->context3d.machine_3d = true;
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

		if (sample[0] == WC_POISON_BYTE && sample[1] == WC_POISON_BYTE &&
		    sample[2] == WC_POISON_BYTE && sample[3] == WC_POISON_BYTE)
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
int wc_3d_submit(struct wildcat_device *wc, struct drm_file *file,
		 const u32 *cmd_le, u32 n_words, u64 target_generation,
		 bool expected_msaa, u32 execute_function, u32 msctrl,
		 bool x11_front, u64 *out_seq)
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

retry_lease:
	ret = wc_scanout_lease_wait_draw(wc, file);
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
	/* Validation runs on a stable snapshot without holding dma_mutex across
	 * copy_from_user().  Refuse the finished stream if either its target or its
	 * device-global MSAA lifetime changed in that interval. */
	if (wc_3d_target_generation_locked(wc, file) != target_generation) {
		ret = -EAGAIN;
		goto out;
	}
	if (x11_front ?
	    (!drm_is_current_master(file) ||
	     wc->context3d.double_buffer_owner || wc->context3d.msaa_active ||
	     (wc->context3d.target_owner &&
	      !wc->context3d.target_owner_coexists)) :
	    !wc_3d_display_write_allowed_locked(wc, file)) {
		ret = -EBUSY;
		goto out;
	}
	ret = wc_scanout_lease_draw_allowed_locked(wc, file);
	if (ret == -EBUSY) {
		wc_dma_unlock(wc);
		goto retry_lease;
	}
	if (ret)
		goto out;
	wc_engine_lock(wc);
	ret = wc_3d_select_target_locked(wc, file);
	if (ret)
		goto out;
	if (x11_front)
		wc->context3d.target = wc->context3d.display_target;
	if (wc->context3d.msaa_active) {
		if (wc->context3d.msaa_owner != file) {
			ret = -EBUSY;
			goto out;
		}
		if (!expected_msaa) {
			ret = -EAGAIN;
			goto out;
		}
	} else if (expected_msaa) {
		ret = -EAGAIN;
		goto out;
	}
	/* Keep retirement under the same authorization lock as the DRAW.  A
	 * rejected competitor must not materialize the owner's armed tag.  Retain
	 * the draw-retired heuristic from wc_3d_fastclear_retire(): otherwise
	 * fastclear=2 re-arms on every frame and the next draw pays another fill. */
	if (wc->context3d.fastclear.armed)
		wc->context3d.fastclear_draw_retired = true;
	ret = wc_3d_fastclear_retire_locked(wc);
	if (ret)
		goto out;
	ret = wc_ring_reserve_locked(wc, &slot);
	if (ret)
		goto out;
	wc->draw_img[wc->context3d.draw_image & 1]++;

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
					reset_depthvis, expected_msaa,
					execute_function,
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
	wc_3d_note_drawn_locked(wc, file);
	wc->context3d.machine_3d = true;
	if (x11_front)
		wc->x11_front_draws++;
	wc_3d_state_queued_locked(wc, first_use, execute_table,
				  execute_function);
	if (wc->context3d.msaa_active && msctrl)
		wc->context3d.msaa_msctrl = msctrl;
	*out_seq = seq;
	ret = 0;
	if (clear_probe)
		drm_info(&wc->drm,
			 "pbuffer_clear: DRAW seq %llu includes opaque-black full-target %s clear\n",
			 (unsigned long long)seq,
			 clear_probe == 2 ? "colour+depth" : "colour");
	if (execute_table)
		drm_dbg(&wc->drm,
			 "Tomcat execute table: DRAW installed five primitive slots from segment-0 function 0x%x (%u words)\n",
			 execute_function, WC3D_EXEC_ADDRESS_WORDS);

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
	wc_dma_unlock(wc);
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
	u32 *src, *line;
	int ret;

	if (!wc->truecolor || !wc->dma_ok || !wc->stride_px || iter < 1)
		return;
	if ((size_t)h * dst_pitch > wc->cpu_vram_bytes)	/* keep writes in-window */
		return;
	src = vmalloc((size_t)w * h * 4);
	line = kmalloc_array(w, sizeof(*line), GFP_KERNEL);
	if (!src || !line)
		goto out;
	for (i = 0; i < w * h; i++)
		src[i] = 0x00204060 + i * 7;

	/*
	 * CPU path: R/B swap -> private line -> memcpy_toio per row.
	 * fbcon already runs and owns wc->linebuf under dma_mutex.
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

			if (wc_engine_is_wedged(wc) ||
			    READ_ONCE(wc->dma_stopping))
				goto out;
			t1 = ktime_get();
			for (x = 0; x < w; x++)
				line[x] = wc_xrgb_to_dma(s[x]);
			cpu_conv_ns += ktime_to_ns(ktime_sub(ktime_get(), t1));

			t1 = ktime_get();
			memcpy_toio(wc->fb + off, line, (size_t)w * 4);
			cpu_io_ns += ktime_to_ns(ktime_sub(ktime_get(), t1));
			cond_resched();
		}
	cpu_us = ktime_us_delta(ktime_get(), t0) / iter;
	cpu_conv_ns /= iter;
	cpu_io_ns /= iter;

	/* DMA path: R/B swap -> bounce image-write strips -> DMA to FIFO */
	cap_px = min_t(unsigned int, WC_IMGWR_MAX_WORDS,
		       WC_DMABUF_SIZE / 4) - WC_IMGWR_OVERHEAD;
	rows_per = cap_px / w;
	if (!rows_per)
		goto out;
	t0 = ktime_get();
	for (k = 0; k < iter; k++)
		for (ry = 0; ry < h; ry += rows_per) {
			unsigned int sr = min(rows_per, h - ry);
			u32 *b = wc->dmabuf;

			/* Own construction through completion, like the fbcon flush.
			 * Keep the public sync wrapper's drain before EVERY transfer;
			 * holding the buffers must not bypass that ordering boundary. */
			mutex_lock(&wc->dma_mutex);
			if (wc_engine_is_wedged(wc) ||
			    READ_ONCE(wc->dma_stopping)) {
				wc_dma_unlock(wc);
				goto out;
			}
			wc_engine_lock(wc);
			wc_ring_drain(wc);
			if (wc_engine_is_wedged(wc)) {
				wc_dma_unlock(wc);
				goto out;
			}

			t1 = ktime_get();
			i = wc_image_write_hdr(b, 0, ry, w, sr, U32_MAX);
			for (r = 0; r < sr; r++) {
				const u32 *s = src + (size_t)(ry + r) * w;

				for (c = 0; c < w; c++)
					b[i++] = wc_xrgb_to_dma(s[c]);
			}
			b[i++] = cpu_to_le32(WC_CG_ENVELOPE_CLOSE);
			b[i++] = cpu_to_le32(WC_CG_ENVELOPE_CLOSE_TOKEN);
			dma_conv_ns += ktime_to_ns(ktime_sub(ktime_get(), t1));

			t1 = ktime_get();
			ret = __wc_dma_run_locked(wc, wc->dmabuf_bus, i * 4,
					 WC_TBUS_FIFO, 0);
			dma_xfer_ns += ktime_to_ns(ktime_sub(ktime_get(), t1));
			wc_dma_unlock(wc);
			if (ret) {
				drm_err(&wc->drm,
					"dmabench stopped: frame %u strip %u error %d; no throughput result\n",
					k, ry, ret);
				goto out;
			}
			cond_resched();
		}
	dma_us = ktime_us_delta(ktime_get(), t0) / iter;
	dma_conv_ns /= iter;
	dma_xfer_ns /= iter;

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
out:
	kfree(line);
	vfree(src);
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
	if (off + 4 > wc->cpu_vram_bytes) {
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
	if ((size_t)(y0 + h) * dst_pitch > wc->cpu_vram_bytes)
		return;
	if (!wc_rop_wait(wc->regs))
		return;

	i = wc_image_write_hdr(b, 0, y0, w, h, U32_MAX);
	for (r = 0; r < h; r++)
		for (c = 0; c < w; c++)
			b[i++] = cpu_to_le32((r << 16) | c);
	b[i++] = cpu_to_le32(WC_CG_ENVELOPE_CLOSE);
	b[i++] = cpu_to_le32(WC_CG_ENVELOPE_CLOSE_TOKEN);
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
	i = wc_image_write_hdr(b, 0, y0, w, h, U32_MAX);
	for (r = 0; r < h * w; r++)
		b[i++] = 0;
	b[i++] = cpu_to_le32(WC_CG_ENVELOPE_CLOSE);
	b[i++] = cpu_to_le32(WC_CG_ENVELOPE_CLOSE_TOKEN);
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
	mutex_init(&wc->engine_mutex);
	init_completion(&wc->dma_done);
	init_waitqueue_head(&wc->ring_wq);
	wc_swap_flush_work_init(wc);
	wc_texcopy_witness_init(wc);
	wc_dmatrace_init(wc);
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

	/* Scanout ring: WC_RING_SLOTS control blocks (one shared coherent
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
	writel(v & WC_INTR_ACK_MASK, wc->regs + WC_INTR_STATUS);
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
	/* The swap flush worker checks dma_stopping and bails; wait it out
	 * before the ring and the dedicated CBs it touches are torn down. */
	wc_swap_flush_work_cancel(wc);
	wc_texcopy_witness_cancel(wc);
	/* A wedge's trace is evidence: let a pending dump finish, never drop it. */
	flush_work(&wc->dmatrace_dump_work);

	/* Report the wait time actually spent, not a jiffy-based estimate: past
	 * the short spin, drains sleep on completion IRQs with an hrtimer
	 * fallback (docs/06-dma-and-memory.md section 6.7.5), so "spins" and
	 * "sleeps" are the two halves of the answer to whether this driver or
	 * the fragment pipeline owned the time. */
	if (wc->swap_count)
		drm_info(&wc->drm,
			 "3D swap: %u swaps, ioctl avg %llu us = lock %llu + drain %llu + finish %llu + packet %llu; ring drains %u with %u spins and %u sleeps (%llu us, %u missed-IRQ wakeups); raster idle %u spins, %u sleeps (%llu us, %u ran out)\n",
			 wc->swap_count,
			 div_u64(wc->swap_ioctl_ns, wc->swap_count * 1000ull),
			 div_u64(wc->swap_lock_ns, wc->swap_count * 1000ull),
			 div_u64(wc->swap_drain_ns, wc->swap_count * 1000ull),
			 div_u64(wc->swap_finish_ns, wc->swap_count * 1000ull),
			 div_u64(wc->swap_packet_ns, wc->swap_count * 1000ull),
			 wc->drain_calls, wc->drain_spins, wc->drain_sleeps,
			 div_u64(wc->drain_wait_ns, 1000), wc->drain_poll_timeouts,
			 wc->drain_idle_spins, wc->drain_idle_sleeps,
			 div_u64(wc->drain_idle_ns, 1000), wc->drain_idle_timeouts);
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
	wc_engine_lock(wc);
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
	writel(intr & WC_INTR_ACK_MASK, wc->regs + WC_INTR_STATUS);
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
	wc_dma_unlock(wc);

	/* The handler is devm-managed and is released after remove returns. Ensure
	 * no invocation which saw the old ring state is still running first. */
	if (sync_irq) {
		synchronize_irq(pdev->irq);
		wc->irq_requested = false;
	}
	/* Nothing can release a hold or queue a copy now; drop a late witness. */
	wc_texcopy_witness_cancel(wc);
	wc_ucode_clear_geometry(wc);
	dev_info(&pdev->dev, "DMA shutdown complete; PCI bus master disabled\n");
}
