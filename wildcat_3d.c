// SPDX-License-Identifier: GPL-2.0
/*
 * Kernel-owned Wildcat first-use context, target planner and preamble builder.
 *
 * The fixed images and portable builder live in wildcat_3d_bootstrap.h so a
 * host oracle can exercise the exact same producer.  This translation unit
 * owns the Linux boundary: all generated command words pass through
 * wc_3d_emit_le() exactly once before entering coherent DMA memory.
 */
#include "wildcat_kms.h"
#include "wildcat_3d_bootstrap.h"



struct wc_3d_emit_state {
	__le32 *dst;
	u32 index;
};

/* Handoff 10 lab arm: omit Solaris's seven-word CG_DSKTPCLPCTRL frame
 * before the ordinary display-select FILL. Other swap experiments are intact. */
static bool param_swap_prefix = true;
module_param_named(swap_prefix, param_swap_prefix, bool, 0644);
MODULE_PARM_DESC(swap_prefix, "Lab: retain the swap CG_DSKTPCLPCTRL prefix (default 1)");

static void wc_3d_swap_prefix(__le32 *dst, u32 offset, u32 *words)
{
	const u32 prefix_words = 7;

	if (READ_ONCE(param_swap_prefix))
		return;
	memmove(dst + offset, dst + offset + prefix_words,
		(*words - offset - prefix_words) * sizeof(*dst));
	*words -= prefix_words;
}

static int wc_3d_emit_le(void *opaque, wc3d_u32 word)
{
	struct wc_3d_emit_state *state = opaque;

	state->dst[state->index++] = cpu_to_le32(word);
	return 0;
}

void wc_3d_trace_target_locked(struct wildcat_device *wc, struct drm_file *file,
			       const char *event, int ret)
{
	if (!READ_ONCE(param_target_trace))
		return;
	drm_info(&wc->drm,
		 "target-trace %s pid=%d comm=%s file=%p owner=%p render=%u explicit=%u gen=%llu display=%ux%u target=%ux%u ret=%d\n",
		 event, task_pid_nr(current), current->comm, file,
		 wc->context3d.target_owner,
		 !!wc->render_target_count,
		 wc->context3d.explicit_programmed,
		 (unsigned long long)wc->context3d.target_generation,
		 wc->width, wc->height, wc->context3d.explicit_target.width,
		 wc->context3d.explicit_target.height, ret);
}

void wc_3d_context_init(struct wildcat_device *wc)
{
	wc->context3d = (struct wc_3d_context) {
		.saved_bdu_valid = false,
	};
	mutex_init(&wc->render_target_mutex);
	INIT_LIST_HEAD(&wc->x11_clients);
	spin_lock_init(&wc->snapshot_lock);
	INIT_WORK(&wc->snapshot_reap_work, wc_snapshot_reap_worker);
	INIT_LIST_HEAD(&wc->render_targets);
	wc->bound_render_target = NULL;
	wc->render_target_cookie_next = 0;
	init_waitqueue_head(&wc->scanout_lease_wq);
}

/* Select a tile-aligned extent inside the current modeset reservation. All
 * allocations include the full per-Cougar pixel and accumulation layouts. */
int wc_render_target_layout_locked(struct wildcat_device *wc,
				   struct wc_render_target *target,
				   const struct wc_render_target *replace,
				   struct wc3d_target *layout)
{
	const struct wc3d_target *arena = &wc->context3d.private_target;
	const struct wc3d_target *display = &wc->context3d.display_target;
	struct pci_dev *pdev = to_pci_dev(wc->drm.dev);
	struct wc_render_target *other;
	u64 next, base = arena->global_byte_offset;
	/*
	 * The arena the mode-set planned holds one display-sized target. A
	 * compositor's full-screen extent would then leave nothing for the
	 * windows beside it, so extents may use all framebuffer memory above the
	 * arena. The native multisample store lives at the top of the same
	 * memory, but it cannot be enabled while any extent is bound, and an
	 * extent cannot bind while it is active.
	 */
	u64 end = max_t(u64, base + arena->total_bytes,
			pci_resource_len(pdev, 0));

	lockdep_assert_held(&wc->render_target_mutex);
	lockdep_assert_held(&wc->dma_mutex);
	if (!arena->valid || !display->valid ||
	    wc->context3d.shared_target.explicit_base)
		return -EOPNOTSUPP;
	if (target->width > display->width || target->height > display->height ||
	    wc3d_plan_target(layout, target->width, target->height, target->width,
			     wc->num_cougars, pci_resource_len(pdev, 0), 0))
		return -EINVAL;

	for (; base + layout->total_bytes <= end; base = next) {
		next = base;
		list_for_each_entry(other, &wc->render_targets, link) {
			const struct wc3d_target *used = &other->layout;
			u64 used_end = (u64)used->global_byte_offset + used->total_bytes;

			if (other != replace && used->valid && base < used_end &&
			    (u64)used->global_byte_offset < base + layout->total_bytes)
				next = max(next, used_end);
		}
		if (next == base) {
			layout->alpha_buffer = arena->alpha_buffer;
			return wc3d_rebase_target(layout, base, end) ? -ENOSPC : 0;
		}
	}
	return -ENOSPC;
}

static void wc_render_targets_replan_locked(struct wildcat_device *wc)
{
	struct wc_render_target *target;

	list_for_each_entry(target, &wc->render_targets, link)
		target->layout.valid = false;
	list_for_each_entry(target, &wc->render_targets, link) {
		struct wildcat_file *priv = target->owner->driver_priv;
		struct wc3d_target layout;

		if (priv->render_target != target)
			continue;
		priv->render_target_generation++;
		target->frame_ready = false;
		target->snapshot_seq = 0;
		target->frame_throttle_seq = 0;
		if (wc_render_target_layout_locked(wc, target, NULL, &layout)) {
			target->initialized = false;
			priv->render_target = NULL;
			wc->render_target_count--;
		} else {
			target->initialized &= layout.global_byte_offset ==
					       target->layout.global_byte_offset;
			target->layout = layout;
		}
	}
	if (!wc->render_target_count)
		wc->render_targets_exclusive = false;
}

/*
 * Re-plan the private VRAM arena after each modeset. It starts after the
 * programmed display/depth/stencil/invalid spans and is bounded by BAR0.
 */
void wc_3d_target_update_locked(struct wildcat_device *wc)
{
	struct pci_dev *pdev = to_pci_dev(wc->drm.dev);
	struct wc3d_target display_target, private_target, target, rebound;
	struct wc_render_target *bound;
	u64 bar0_bytes = pci_resource_len(pdev, 0);
	u64 reservation_end;
	u64 generation;
	bool keep_bound = false;
	int display_ret, private_ret, ret;

	lockdep_assert_held(&wc->render_target_mutex);
	lockdep_assert_held(&wc->dma_mutex);
	display_ret = wc3d_plan_target(&display_target, wc->width, wc->height,
				  wc->stride_px, wc->num_cougars,
				  bar0_bytes, 1);
	private_ret = wc3d_plan_target(&private_target, wc->width, wc->height,
				  wc->stride_px, wc->num_cougars,
				  bar0_bytes, 0);
	if (!private_ret && READ_ONCE(param_pbuffer_bar0_probe) &&
	    !READ_ONCE(param_display_target)) {
		u64 image_span = (u64)wc->stride_px * wc->height * 4;
		u64 image1 = wc3d_align_u64(image_span, 0x1000);

		private_ret = wc3d_rebase_target(&private_target, image1,
						  bar0_bytes);
		if (!private_ret)
			drm_warn(&wc->drm,
				 "LAB pbuffer BAR0 probe: explicit target overlays IMAGE1 at global +%08llx / per-Cougar +%08x (PB %08x); reload before normal use\n",
				 (unsigned long long)image1,
				 private_target.per_cougar_byte_offset,
				 private_target.pixel_pitch_base);
	}
	ret = READ_ONCE(param_display_target) ? display_ret : private_ret;
	target = READ_ONCE(param_display_target) ? display_target : private_target;
	/* Both kinds of display lease survive a modeset.  Keep the owner's
	 * buffering policy as well as the hidden files': Mesa has already enabled
	 * it and need not repeat the request after X changes the CRTC mode.
	 * See docs/12-buffers-and-presentation.md section 12.3.7. */
	if (!ret && READ_ONCE(param_display_target) &&
	    (READ_ONCE(param_double_buffer) ||
	     wc->context3d.hidden_draw_count ||
	     wc->context3d.double_buffer_owner)) {
		target.color_mode |= WC3D_COLOR_MODE_IMAGE1;
		target.clear_mode |= WC3D_COLOR_MODE_IMAGE1;
	}
	display_target.alpha_buffer = READ_ONCE(param_alpha_buffer) ? 1 : 0;
	private_target.alpha_buffer = READ_ONCE(param_alpha_buffer) ? 1 : 0;
	target.alpha_buffer = READ_ONCE(param_alpha_buffer) ? 1 : 0;

	bound = wc->bound_render_target;
	if (bound) {
		bound->frame_ready = false;
		bound->snapshot_seq = 0;
	}
	wc_3d_trace_target_locked(wc, NULL, "modeset-drop", 0);
	/* Every address and both physical image roles are about to be replanned. */
	wc_scanout_lease_drop_locked(wc);
	wc->context3d.display_target = display_target;
	wc->context3d.private_target = private_target;
	/*
	 * A render-target OBJECT survives a modeset.  Preserve its BINDING too
	 * when the same dimensions fit the new mode: its old base is invalid, but
	 * the object carries everything needed to re-plan it into the new private
	 * reservation.  Dropping a compatible binding made the producer discover
	 * the modeset only when its first DRAW returned -EBUSY, visibly losing one
	 * draw at every B.QS fullscreen transition.  An object larger than the new
	 * display remains unbound and follows the established userspace rebind
	 * path; no stale address is ever retained.
	 */
	if (!display_ret && !private_ret && bound && bound->width && bound->height &&
	    bound->width <= display_target.width &&
	    bound->height <= display_target.height &&
	    !wc3d_plan_target(&rebound, bound->width, bound->height,
			       bound->width, wc->num_cougars, bar0_bytes, 0)) {
		reservation_end =
			(u64)private_target.global_byte_offset +
			private_target.total_bytes;
		if (!wc3d_rebase_target(&rebound,
					private_target.global_byte_offset,
					reservation_end)) {
			rebound.alpha_buffer =
				READ_ONCE(param_alpha_buffer) ? 1 : 0;
			keep_bound = true;
		}
	}
	wc->context3d.shared_target = target;
	wc->context3d.explicit_target = keep_bound ? rebound : target;
	wc->context3d.explicit_programmed = false;
	wc->programmed_render_target = NULL;
	wc->context3d.front_programmed = false;
	wc->context3d.target = target;
	wc->context3d.target_owner = keep_bound ? bound->owner : NULL;
	wc->context3d.target_owner_color_only =
		keep_bound && wc->context3d.target_owner_color_only;
	wc->context3d.target_owner_coexists =
		wc->context3d.target_owner_color_only;
	wc_render_targets_replan_locked(wc);
	wc->context3d.bootstrap_emitted = false;
	wc->context3d.execute_table_emitted = false;
	wc->context3d.execute_table_function = 0;
	wc->context3d.saved_bdu_valid = false;
	wc->context3d.msaa_active = false;
	wc->context3d.msaa_owner = NULL;
	wc->context3d.accum_owner = NULL;
	wc->context3d.accum_cookie = 0;
	wc->context3d.msaa_layout = (struct wc3d_msaa_layout) { 0 };
	wc->context3d.msaa_msctrl = 0;
	wc->context3d.msaa_saved_resolver = 0;
	memset(wc->context3d.msaa_saved_link, 0,
	       sizeof(wc->context3d.msaa_saved_link));
	wc->context3d.msaa_saved_msctrl = 0;
	wc->context3d.msaa_saved_rd_base = 0;
	wc->context3d.msaa_saved_wr_base = 0;
	wc->context3d.double_buffered =
		!ret && READ_ONCE(param_display_target) &&
		(READ_ONCE(param_double_buffer) ||
		 wc->context3d.hidden_draw_count ||
		 wc->context3d.double_buffer_owner);
	wc->context3d.display_image = 0;
	wc->context3d.draw_image =
		wc->context3d.double_buffered ? 1 : 0;
	/* Both images were re-laid out: neither holds an undisplayed frame. */
	wc->context3d.drawn_images = 0;
	wc_dmatrace(wc, WC_DT_MODESET, 0, wc->width, wc->height,
		    wc->context3d.double_buffered, keep_bound);
	/* An incompatible object survives logically but loses its binding. */
	if (!keep_bound)
		wc->bound_render_target = NULL;
	generation = ++wc->context3d.target_generation;
	wc->mode_serial++;
	wc_3d_trace_target_locked(wc, NULL, "modeset-done", ret);

	if (ret) {
		drm_info(&wc->drm,
			 "3D target unavailable for %ux%u/%u-cougar layout; SUBMIT remains gated\n",
			 wc->width, wc->height, wc->num_cougars);
		return;
	}
	if (target.color_mode & WC3D_COLOR_MODE_IMAGE1)
		drm_info(&wc->drm,
			 "3D double buffer: display IMAGE0, draw IMAGE1 (colour mode %08x)\n",
			 target.color_mode);
	drm_dbg(&wc->drm,
		"3D target gen %llu: BAR0 +%08x..+%08x, per-cougar +%08x, pitch %u/%u rows %u, PB %08x/%08x\n",
		(unsigned long long)generation, target.global_byte_offset,
		target.global_byte_offset + target.total_bytes,
		target.per_cougar_byte_offset, target.pitch32, target.pitch64,
		target.tile_rows, target.pixel_pitch_base,
		target.accum_pitch_base);
}

void wc_3d_target_update(struct wildcat_device *wc)
{
	mutex_lock(&wc->render_target_mutex);
	mutex_lock(&wc->dma_mutex);
	wc_3d_target_update_locked(wc);
	wc_dma_unlock(wc);
	mutex_unlock(&wc->render_target_mutex);
}

/*
 * Build the privileged prefix directly into a reserved coherent ring slot,
 * then append the already-validated client state/primitive/trailer bytes.
 * Caller holds dma_mutex.  The context is marked initialized only after the
 * caller successfully links this slot into the hardware ring.
 */
int wc_3d_build_stream_locked(struct wildcat_device *wc, __le32 *dst,
			      u32 capacity_words, const u32 *client_le,
			      u32 client_words, u32 clear_probe,
			      bool reset_depthvis, bool use_execute_table,
			      u32 execute_function,
			      u32 *out_words,
			      bool *out_first_use,
			      bool *out_execute_table)
{
	wc3d_u32 function_ids[WC3D_EXEC_FUNCTION_COUNT];
	struct wc_3d_emit_state emit = {
		.dst = dst,
	};
	struct wc3d_writer writer = {
		.emit_word = wc_3d_emit_le,
		.opaque = &emit,
		.capacity = capacity_words,
	};
	bool first_use = !wc->context3d.bootstrap_emitted;
	bool execute_table;
	u32 i;

	static_assert(ARRAY_SIZE(wc3d_system_state) == WC3D_SYSTEM_WORDS);
	static_assert(ARRAY_SIZE(wc3d_bdu_state) == WC3D_BDU_WORDS);
	static_assert(ARRAY_SIZE(wc3d_vertex_state) == WC3D_VERTEX_WORDS);

	*out_words = 0;
	*out_first_use = false;
	*out_execute_table = false;
	/*
	 * ABI 1.42 adds 0x24, the user-clip routine __TC3ValidateFunctions
	 * installs in all five slots (0x79000401) while a plane is enabled.
	 */
	if (execute_function != WC_TC_EXEC_TRI && execute_function != WC_TC_EXEC_CULL &&
	    execute_function != WC_TC_EXEC_CULL_TEX && execute_function != WC_TC_EXEC_STR_PACKED &&
	    execute_function != WC_TC_EXEC_CLIP &&
	    /* ABI 1.44: the lit rows */
	    execute_function != WC_TC_EXEC_LIT && execute_function != WC_TC_EXEC_LIT_TEX &&
	    execute_function != WC_TC_EXEC_LIT_CULL && execute_function != WC_TC_EXEC_LIT_CULL_TEX &&
	    /* ABI 1.48: the complex lit routines' own table images. */
	    execute_function != WC_TC_EXEC_STR && execute_function != WC_TC_EXEC_STR_CULL &&
	    /* ABI 1.51: the non-FILL GL_POLYGON routine, whole-submission
	     * like 0x24 (__TC3FillVertexExecAddressTable's 0x79400401). */
	    execute_function != WC_TC_EXEC_POLYGON)
		return -EINVAL;
	for (i = 0; i < ARRAY_SIZE(function_ids); i++)
		function_ids[i] = execute_function;
	/*
	 * Ordinary client primitives carry their execution function directly in
	 * WC_TC_VERTEX_EXEC_WORD and run correctly without touching live Tomcat
	 * instruction RAM.  Native MSAA is the consumer that needs all five
	 * primitive slots redirected to its selected routine.  Rewriting those
	 * 92 words for an ordinary direct-function draw is redundant.  Keep the
	 * feature available globally, but patch only for a caller that actually
	 * uses the indirect path.
	 */
	execute_table = wc->indirect_exec_enabled && use_execute_table &&
		(!wc->context3d.execute_table_emitted ||
		 wc->context3d.execute_table_function != execute_function);
	if (!wc->context3d.target.valid || !wc->context3d.target.width ||
	    !wc->context3d.target.height || !wc->context3d.target.stride ||
	    wc->context3d.target.num_cougars != wc->num_cougars)
		return -EOPNOTSUPP;
	if (client_words > capacity_words)
		return -E2BIG;
	writer.capacity -= client_words;
	if (wc3d_build_preamble(&writer, &wc->context3d.target, first_use))
		return -E2BIG;
	if (clear_probe &&
	    (wc3d_build_fragment_clear(
		     &writer, &wc->context3d.target,
		     WC3D_CLEAR_COLOR |
		     (clear_probe == 2 ? WC3D_CLEAR_DEPTH : 0),
		     0xff000000, 0xffffff00) ||
	     wc3d_build_preamble(&writer, &wc->context3d.target, false)))
		return -E2BIG;
	if (reset_depthvis &&
	    wc3d_build_depthvis_reset(&writer, 0x80000000))
		return -E2BIG;
	/*
	 * Both vendors patch live instruction slots only after context state is
	 * resident and immediately before primitive commands.  RHEL3 processes
	 * request-list type 3 after pBeginStatePacket; Solaris appends the
	 * equivalent patch to its context/command sequence.
	 */
	if (execute_table &&
	    wc3d_build_execute_address_table(
		    &writer, wc->ucode_segments[0].code,
		    wc->ucode_segments[0].units * 32, function_ids))
		return -E2BIG;
	if (emit.index != writer.count ||
	    writer.count + client_words > capacity_words)
		return -EIO;

	memcpy(dst + writer.count, client_le,
	       (size_t)client_words * sizeof(*dst));
	*out_words = writer.count + client_words;
	*out_first_use = first_use;
	*out_execute_table = execute_table;
	return 0;
}

int wc_3d_build_clear_locked(struct wildcat_device *wc, __le32 *dst,
			     u32 capacity_words, u32 buffers,
			     u32 clear_color, u32 clear_depth,
			     u32 color_write_mask, bool alpha_buffer,
			     u32 stencil_word,
			     u32 *out_words, bool *out_first_use)
{
	struct wc_3d_emit_state emit = {
		.dst = dst,
	};
	struct wc3d_writer writer = {
		.emit_word = wc_3d_emit_le,
		.opaque = &emit,
		.capacity = capacity_words,
	};
	bool first_use = !wc->context3d.bootstrap_emitted;
	struct wc3d_target target_state = wc->context3d.target;
	const struct wc3d_target *target = &target_state;

	target_state.alpha_buffer = alpha_buffer;
	if (alpha_buffer) {
		target_state.color_mode &= ~WC3D_FRAMEBUFFER_MODE_NO_ALPHA;
		target_state.clear_mode &= ~WC3D_FRAMEBUFFER_MODE_NO_ALPHA;
	} else {
		target_state.color_mode |= WC3D_FRAMEBUFFER_MODE_NO_ALPHA;
		target_state.clear_mode |= WC3D_FRAMEBUFFER_MODE_NO_ALPHA;
	}

	*out_words = 0;
	*out_first_use = false;
	if (!target->valid || !target->width || !target->height ||
	    !target->stride ||
	    target->num_cougars != wc->num_cougars)
		return -EOPNOTSUPP;
	if (wc->context3d.msaa_active) {
		/* Clearing a multisample drawable follows ICDClear's CGClearMS arm
		 * even while the live GL_MULTISAMPLE rasterization enable is off.
		 * The target's alpha bit and byte mask carry the RGBA visual. */
		if ((buffers & WC3D_CLEAR_STENCIL) || stencil_word)
			return -EOPNOTSUPP;
		if (wc3d_build_preamble(&writer, target, first_use) ||
		    wc3d_build_msaa_clear(
			    &writer, target, WC3D_MSAA_COLOR_ROUTE,
			    WC3D_MSAA_ALPHA_ROUTE, buffers, clear_color,
			    clear_depth, color_write_mask, 0,
			    WC3D_MSAA_MODE_4X, 0, 0,
			    target->width, target->height) ||
		    wc3d_build_preamble(&writer, target, false))
			return -E2BIG;
	} else if (wc3d_build_preamble(&writer, target, first_use) ||
		   wc3d_build_fragment_clear_masked(&writer, target, buffers,
						clear_color, clear_depth,
						color_write_mask, stencil_word) ||
		   wc3d_build_preamble(&writer, target, false)) {
		return -E2BIG;
	}
	if (emit.index != writer.count)
		return -EIO;
	*out_words = writer.count;
	*out_first_use = first_use;
	return 0;
}

/*
 * Fast-clear ladder steps 3-5 (docs/10-fragment-pipeline.md section 10.17).
 * Builds ONE self-retiring submission on the live display
 * target: preamble, then the selected fast-clear frames, then the preamble
 * again to restore the dynamic state the frames changed (exactly as the
 * ordinary clear does).  Every mode ends with the QUIESCE frame, so the tag is
 * always retired before the ioctl returns and can never be inherited by the
 * next context, the next modeset or the next insmod.
 *
 * The RHEL3 area floor (ICDClear requires the selected area to be at least
 * 90,000 pixels before choosing the fast variant) is deliberately NOT applied
 * here: these are correctness probes, not a performance policy, and a small
 * target is exactly what a focused test wants.  The floor belongs in the
 * production path when it is built.
 */
/* Build the ARM frame for a production fast clear: preamble, arm, preamble. */
int wc_3d_build_fastclear_arm_locked(struct wildcat_device *wc, __le32 *dst,
				     u32 capacity_words,
				     const struct wc3d_target *target,
				     const struct wc3d_fastclear_tag *tag,
				     bool first_use, u32 *out_words)
{
	struct wc_3d_emit_state emit = { .dst = dst };
	struct wc3d_writer writer = {
		.emit_word = wc_3d_emit_le,
		.opaque = &emit,
		.capacity = capacity_words,
	};

	*out_words = 0;
	if (wc3d_build_preamble(&writer, target, first_use) ||
	    wc3d_build_fastclear_arm(&writer, tag) ||
	    wc3d_build_preamble(&writer, target, false))
		return -E2BIG;
	if (emit.index != writer.count)
		return -EIO;
	*out_words = writer.count;
	return 0;
}

/*
 * Build the RETIRE frame: preamble, the deferred fill, the untag + disarm,
 * preamble.  The tag is passed separately from the target so this stays
 * buildable when the target that armed it has already changed.
 */
int wc_3d_build_fastclear_retire_locked(struct wildcat_device *wc, __le32 *dst,
					u32 capacity_words,
					const struct wc3d_target *target,
					const struct wc3d_fastclear_tag *tag,
					u32 *out_words)
{
	struct wc_3d_emit_state emit = { .dst = dst };
	struct wc3d_writer writer = {
		.emit_word = wc_3d_emit_le,
		.opaque = &emit,
		.capacity = capacity_words,
	};

	*out_words = 0;
	/*
	 * A dead or changed target still has to be able to DISARM.  The quiesce
	 * frame is self-contained -- header, bracket, routing, untag, disarm --
	 * so when the target cannot carry a preamble (modeset, teardown, a
	 * target change already in flight) fall back to emitting the quiesce
	 * alone.  Losing the deferred pixels there is correct; leaving the tag
	 * planes armed across a modeset is what killed rank 4.
	 */
	/*
	 * The fill is a tag EXPANSION (it runs with CG_FASTCLREN still armed), so
	 * a TAG EXPANSION (CG_IMGWRTMASK is zero, so it writes only what the tag
	 * expands), so it is safe whether or not anything has drawn.  The only
	 * case that skips it is a target we cannot build a preamble through, and
	 * even there the tag must still be disarmed.
	 */
	if (!target->valid || target->num_cougars != 2) {
		if (wc3d_build_fastclear_quiesce(&writer, tag))
			return -E2BIG;
		if (emit.index != writer.count)
			return -EIO;
		*out_words = writer.count;
		return 0;
	}
	if (wc3d_build_preamble(&writer, target, false) ||
	    wc3d_build_fastclear_fill(&writer, tag) ||
	    wc3d_build_fastclear_quiesce(&writer, tag) ||
	    wc3d_build_preamble(&writer, target, false))
		return -E2BIG;
	if (emit.index != writer.count)
		return -EIO;
	*out_words = writer.count;
	return 0;
}

int wc_3d_build_fastclear_probe_locked(struct wildcat_device *wc, __le32 *dst,
			     u32 capacity_words, u32 mode, u32 buffers,
			     u32 clear_color, u32 clear_depth,
			     u32 color_write_mask, bool alpha_buffer,
			     u32 stencil_word,
			     u32 *out_words, bool *out_first_use)
{
	struct wc_3d_emit_state emit = {
		.dst = dst,
	};
	struct wc3d_writer writer = {
		.emit_word = wc_3d_emit_le,
		.opaque = &emit,
		.capacity = capacity_words,
	};
	bool first_use = !wc->context3d.bootstrap_emitted;
	struct wc3d_target target_state = wc->context3d.target;
	const struct wc3d_target *target = &target_state;
	struct wc3d_fastclear_tag tag;

	target_state.alpha_buffer = alpha_buffer;
	if (alpha_buffer) {
		target_state.color_mode &= ~WC3D_FRAMEBUFFER_MODE_NO_ALPHA;
		target_state.clear_mode &= ~WC3D_FRAMEBUFFER_MODE_NO_ALPHA;
	} else {
		target_state.color_mode |= WC3D_FRAMEBUFFER_MODE_NO_ALPHA;
		target_state.clear_mode |= WC3D_FRAMEBUFFER_MODE_NO_ALPHA;
	}

	*out_words = 0;
	*out_first_use = false;
	if (mode < 1 || mode > 4)
		return -EINVAL;
	if (!target->valid || !target->width || !target->height ||
	    !target->stride || target->num_cougars != wc->num_cougars)
		return -EOPNOTSUPP;
	/* Never mix the tag path with multisample or an offscreen target: the
	 * vendor's MS fast clear is a different frame shape (RHEL3 CGClearMSFC)
	 * and neither vendor arms a pbuffer. */
	if (wc->context3d.msaa_active || target->explicit_base)
		return -EOPNOTSUPP;
	if (wc3d_fastclear_tag_init(&tag, target, buffers, clear_color,
				    clear_depth, color_write_mask, stencil_word))
		return -EOPNOTSUPP;

	if (wc3d_build_preamble(&writer, target, first_use))
		return -E2BIG;
	switch (mode) {
	case 1:
		/* Nothing was ever armed; prove the untag+disarm alone is safe,
		 * then leave the screen in a known state with the ordinary clear. */
		if (wc3d_build_fastclear_quiesce(&writer, &tag) ||
		    wc3d_build_fragment_clear_masked(&writer, target, buffers,
						     clear_color, clear_depth,
						     color_write_mask,
						     stencil_word))
			return -E2BIG;
		break;
	case 2:
		if (wc3d_build_fastclear_arm(&writer, &tag) ||
		    wc3d_build_fastclear_fill(&writer, &tag) ||
		    wc3d_build_fastclear_quiesce(&writer, &tag))
			return -E2BIG;
		break;
	case 3:
		/*
		 * Arm then immediately untag, with no fill.  This is a SAFETY
		 * probe, not the tag-semantics experiment: because the untag
		 * writes a data byte of 0 into the same control planes the arm
		 * set to `sel`, the tag is gone before the ioctl returns, so a
		 * readback afterwards cannot distinguish "the tag mechanism is
		 * inert" from "the untag correctly reverted it".  What it does
		 * prove is that arm-followed-by-untag leaves the device in the
		 * resting state, which is the precondition for mode 4.
		 */
		if (wc3d_build_fastclear_arm(&writer, &tag) ||
		    wc3d_build_fastclear_quiesce(&writer, &tag))
			return -E2BIG;
		break;
	case 4:
		/*
		 * THE experiment (ladder step 5), and the only shape that can
		 * answer it: arm and DO NOT retire.  The tag deliberately
		 * survives this ioctl so the next readback can observe whether
		 * the hardware resolves it.  If the plane then reads as the
		 * clear colour without any fill having run, the tag mechanism
		 * is real on this silicon and the fast clear is worth building; if it reads
		 * as the previous contents, the tag is inert and the fast clear costs an
		 * extra frame for nothing.
		 *
		 * This is the ONLY mode that leaves state behind, so it must be
		 * retired explicitly by a following mode-1 clear.  Never enable
		 * it as a production path and never leave it set across a
		 * modeset, a module unload or a reboot.
		 */
		if (wc3d_build_fastclear_arm(&writer, &tag))
			return -E2BIG;
		break;
	}
	if (wc3d_build_preamble(&writer, target, false))
		return -E2BIG;
	if (emit.index != writer.count)
		return -EIO;
	*out_words = writer.count;
	*out_first_use = first_use;
	return 0;
}

int wc_3d_build_accum_locked(struct wildcat_device *wc, __le32 *dst,
			     u32 capacity_words, u32 op, u32 factor_bits,
			     const s32 clear[4], u32 color_write_mask,
			     bool alpha_buffer, u32 x, u32 y, u32 width,
			     u32 height, u32 *out_words,
			     bool *out_first_use)
{
	struct wc_3d_emit_state emit = {
		.dst = dst,
	};
	struct wc3d_writer writer = {
		.emit_word = wc_3d_emit_le,
		.opaque = &emit,
		.capacity = capacity_words,
	};
	bool first_use = !wc->context3d.bootstrap_emitted;
	struct wc3d_target target_state = wc->context3d.target;
	const struct wc3d_target *target = &target_state;

	target_state.alpha_buffer = alpha_buffer;
	if (alpha_buffer)
		target_state.color_mode &= ~WC3D_FRAMEBUFFER_MODE_NO_ALPHA;
	else
		target_state.color_mode |= WC3D_FRAMEBUFFER_MODE_NO_ALPHA;

	*out_words = 0;
	*out_first_use = false;
	if (!target->valid || !target->width || !target->height ||
	    !target->stride || target->num_cougars != wc->num_cougars ||
	    wc->context3d.msaa_active)
		return -EOPNOTSUPP;
	if (wc3d_build_accum_submission(&writer, target, first_use, op,
					 factor_bits, clear, color_write_mask,
					 x, y, width, height))
		return -E2BIG;
	if (emit.index != writer.count)
		return -EIO;
	*out_words = writer.count;
	*out_first_use = first_use;
	return 0;
}

int wc_3d_build_fragment_flush(__le32 *dst, u32 capacity_words,
			       u32 num_cougars, u32 *out_words)
{
	struct wc_3d_emit_state emit = {
		.dst = dst,
	};
	struct wc3d_writer writer = {
		.emit_word = wc_3d_emit_le,
		.opaque = &emit,
		.capacity = capacity_words,
	};

	*out_words = 0;
	if (capacity_words < WC3D_FRAGMENT_FLUSH_WORDS)
		return -E2BIG;
	if (wc3d_build_fragment_flush_read(&writer, num_cougars))
		return -EINVAL;
	if (emit.index != writer.count ||
	    writer.count != WC3D_FRAGMENT_FLUSH_WORDS)
		return -EIO;
	*out_words = writer.count;
	return 0;
}

int wc_3d_build_swap(__le32 *dst, u32 capacity_words, u32 buffer,
		     u32 width, u32 height, u32 *out_words)
{
	struct wc_3d_emit_state emit = {
		.dst = dst,
	};
	struct wc3d_writer writer = {
		.emit_word = wc_3d_emit_le,
		.opaque = &emit,
		.capacity = capacity_words,
	};

	*out_words = 0;
	if (capacity_words < WC3D_SWAP_WORDS)
		return -E2BIG;
	if (wc3d_build_swap(&writer, buffer, width, height))
		return -EINVAL;
	if (emit.index != writer.count || writer.count != WC3D_SWAP_WORDS)
		return -EIO;
	*out_words = writer.count;
	wc_3d_swap_prefix(dst, 0, out_words);
	return 0;
}

/*
 * The display-select FILL, preceded by the dynamic preamble of the shared
 * display target it presents.
 *
 * The 17 swap words program no colour mode of their own, so the FILL ran with
 * whatever the engine executed last.  With a render-node client drawing into
 * its explicit target, that is often the client's preamble -- colour mode
 * with bit 7, the explicit pixel-buffer bases -- whenever its DRAW lands
 * between the compositor's last DRAW and its SWAP.  Such a FILL does not
 * produce the intended display selection: the scanout signature showed one
 * constant wrong frame, once per such swap (40 of 1598 swaps in one run, the
 * same rate as the frames the MISR caught).  Re-establishing the display
 * target inside the same job makes the FILL independent of who drew last.
 * `target` must be the shared display target (no explicit base).
 */
/*
 * LAB: the RHEL3 swap request as three separately routed pieces -- the shared
 * display target's preamble for the ordinary FIFO, the stop for every Cougar
 * but the head, and the request for the head Cougar's own FIFO
 * (wc3d_build_swap_vendor()).  Each `out_words` is that piece's length.
 */
static int wc_3d_emit_piece(__le32 *dst, u32 capacity_words,
			    int (*build)(struct wc3d_writer *, void *),
			    void *arg, u32 expect, u32 *out_words)
{
	struct wc_3d_emit_state emit = {
		.dst = dst,
	};
	struct wc3d_writer writer = {
		.emit_word = wc_3d_emit_le,
		.opaque = &emit,
		.capacity = capacity_words,
	};

	*out_words = 0;
	if (build(&writer, arg) || emit.index != writer.count ||
	    (expect && writer.count != expect))
		return -EINVAL;
	*out_words = writer.count;
	return 0;
}

struct wc_3d_vendor_swap_args {
	const struct wc3d_target *target;
	u32 buffer, width, height, slots;
};

static int wc_3d_piece_preamble(struct wc3d_writer *w, void *arg)
{
	const struct wc_3d_vendor_swap_args *a = arg;

	return wc3d_build_preamble(w, a->target, false);
}

static int wc_3d_piece_swap(struct wc3d_writer *w, void *arg)
{
	const struct wc_3d_vendor_swap_args *a = arg;

	return wc3d_build_swap_vendor(w, a->buffer, a->width, a->height,
				      a->slots);
}

static int wc_3d_piece_stop(struct wc3d_writer *w, void *arg)
{
	(void)arg;
	return wc3d_build_swap_vendor_stop(w);
}

int wc_3d_build_swap_vendor_pieces(__le32 *preamble, __le32 *stop,
				   __le32 *swap, u32 capacity_words,
				   const struct wc3d_target *target,
				   u32 buffer, u32 width, u32 height, u32 slots,
				   u32 *preamble_words, u32 *stop_words,
				   u32 *swap_words)
{
	struct wc_3d_vendor_swap_args a = {
		.target = target, .buffer = buffer, .width = width,
		.height = height, .slots = slots,
	};

	if (!target || target->explicit_base)
		return -EINVAL;
	return wc_3d_emit_piece(preamble, capacity_words, wc_3d_piece_preamble,
				&a, WC3D_DYNAMIC_PREAMBLE_DISPLAY_WORDS,
				preamble_words) ?:
	       wc_3d_emit_piece(stop, capacity_words, wc_3d_piece_stop, &a,
				WC3D_SWAP_VENDOR_STOP_WORDS, stop_words) ?:
	       wc_3d_emit_piece(swap, capacity_words, wc_3d_piece_swap, &a,
				WC3D_SWAP_VENDOR_WORDS, swap_words);
}

/* LAB: wc_3d_build_swap_for_target() with the vendor's in-stream vertical-
 * blank wait ahead of the FILL (wc3d_build_swap_wait()). */
int wc_3d_build_swap_wait_for_target(__le32 *dst, u32 capacity_words,
				     const struct wc3d_target *target,
				     u32 buffer, u32 width, u32 height,
				     u32 mode, u32 *out_words)
{
	struct wc_3d_emit_state emit = {
		.dst = dst,
	};
	struct wc3d_writer writer = {
		.emit_word = wc_3d_emit_le,
		.opaque = &emit,
		.capacity = capacity_words,
	};

	*out_words = 0;
	if (!target || target->explicit_base)
		return -EINVAL;
	if (capacity_words < WC3D_DYNAMIC_PREAMBLE_DISPLAY_WORDS +
			     WC3D_SWAP_WAIT_WORDS)
		return -E2BIG;
	if (wc3d_build_preamble(&writer, target, false) ||
	    wc3d_build_swap_wait(&writer, buffer, width, height, mode))
		return -EINVAL;
	if (emit.index != writer.count ||
	    writer.count != WC3D_DYNAMIC_PREAMBLE_DISPLAY_WORDS +
			    WC3D_SWAP_WAIT_WORDS)
		return -EIO;
	*out_words = writer.count;
	return 0;
}

int wc_3d_build_swap_for_target(__le32 *dst, u32 capacity_words,
				const struct wc3d_target *target, u32 buffer,
				u32 width, u32 height, u32 *out_words)
{
	struct wc_3d_emit_state emit = {
		.dst = dst,
	};
	struct wc3d_writer writer = {
		.emit_word = wc_3d_emit_le,
		.opaque = &emit,
		.capacity = capacity_words,
	};

	*out_words = 0;
	if (!target || target->explicit_base)
		return -EINVAL;
	if (capacity_words < WC3D_DYNAMIC_PREAMBLE_DISPLAY_WORDS +
			     WC3D_SWAP_WORDS)
		return -E2BIG;
	if (wc3d_build_preamble(&writer, target, false) ||
	    wc3d_build_swap(&writer, buffer, width, height))
		return -EINVAL;
	if (emit.index != writer.count ||
	    writer.count != WC3D_DYNAMIC_PREAMBLE_DISPLAY_WORDS +
			    WC3D_SWAP_WORDS)
		return -EIO;
	*out_words = writer.count;
	wc_3d_swap_prefix(dst, WC3D_DYNAMIC_PREAMBLE_DISPLAY_WORDS, out_words);
	return 0;
}

/*
 * Build the two command sides of the vendor rectangle readback.  The DMA
 * layer inserts the width*height*4-byte descriptor between them.
 * `render_command` is one of WC3D_READBACK_RENDER_{COLOR,DEPTH,STENCIL} --
 * one word, selected by the buffer, and the only thing that differs between
 * the three reads.  Caller holds dma_mutex, keeping the target generation
 * stable.
 */
int wc_3d_build_readback_locked(struct wildcat_device *wc,
				__le32 *setup, u32 setup_capacity,
				__le32 *close, u32 close_capacity,
				u32 x, u32 y, u32 width, u32 height,
				u32 render_command, bool opposite_image,
				u32 *setup_words, u32 *close_words)
{
	struct wc_3d_emit_state setup_emit = {
		.dst = setup,
	};
	struct wc_3d_emit_state close_emit = {
		.dst = close,
	};
	struct wc3d_writer setup_writer = {
		.emit_word = wc_3d_emit_le,
		.opaque = &setup_emit,
		.capacity = setup_capacity,
	};
	struct wc3d_writer close_writer = {
		.emit_word = wc_3d_emit_le,
		.opaque = &close_emit,
		.capacity = close_capacity,
	};
	const struct wc3d_target *target = &wc->context3d.target;
	struct wc3d_target other;

	*setup_words = 0;
	*close_words = 0;
	if (!target->valid || !target->width || !target->height ||
	    !target->stride ||
	    target->num_cougars != wc->num_cougars)
		return -EOPNOTSUPP;
	if (!width || !height || x >= target->width || y >= target->height ||
	    width > target->width - x || height > target->height - y)
		return -EINVAL;
	if (setup_capacity < WC3D_READBACK_SETUP_WORDS ||
	    close_capacity < WC3D_READBACK_CLOSE_WORDS)
		return -E2BIG;
	if (opposite_image) {
		/* The vendor's 0x100/0x200 read selector is relative to the
		 * drawable's IMAGE1 polarity (bit 24).  Keep the draw selector and
		 * polarity, and read the other physical image. */
		if ((target->color_mode & 0x700u) != 0x100u &&
		    (target->color_mode & 0x700u) != 0x200u)
			return -EOPNOTSUPP;
		other = *target;
		other.color_mode ^= 0x300u;
		target = &other;
	}
	if (wc3d_build_readback_rect_setup_render(&setup_writer, target, x, y,
						  width, height,
						  render_command) ||
	    wc3d_build_readback_close(&close_writer))
		return -EIO;
	if (setup_emit.index != setup_writer.count ||
	    close_emit.index != close_writer.count ||
	    setup_writer.count != WC3D_READBACK_SETUP_WORDS ||
	    close_writer.count != WC3D_READBACK_CLOSE_WORDS)
		return -EIO;

	*setup_words = setup_writer.count;
	*close_words = close_writer.count;
	return 0;
}

/*
 * ABI 1.45: the native in-framebuffer copy frame (glCopyPixels' fast arm),
 * built against the live target under dma_mutex.  One FIFO stream, no DMA
 * descriptor between halves -- see wc3d_build_copy() for the word layout and
 * its RE citations.
 */
int wc_3d_build_present_copy_locked(struct wildcat_device *wc, __le32 *dst,
				    u32 capacity_words,
				    const struct wc3d_target *source,
				    u32 *out_words)
{
	struct wc_3d_emit_state emit = { .dst = dst };
	struct wc3d_writer writer = {
		.emit_word = wc_3d_emit_le,
		.opaque = &emit,
		.capacity = capacity_words,
	};
	const struct wc3d_target *target = &wc->context3d.shared_target;

	*out_words = 0;
	/* GCR in the copy disables alpha/depth/blend/texture/scissor tests.
	 * DLCTRL has no enable bit; use the proved COPY default, and reset the
	 * colour write mask. Source: __CGValidateFragmentRegisters, the same
	 * 0x63004000/0x63008000 pairs as wc3c_emit_fragment. */
	if (wc3d_build_preamble(&writer, target, false) ||
	    wc3d_put(&writer, 0x00400008) ||
	    wc3d_put(&writer, 0x5b000002) ||
	    wc3d_put(&writer, 0x5a000000) ||
	    wc3d_put(&writer, 0x63004000) ||
	    wc3d_put(&writer, WC3D_ACCUM_DLCTRL_NORMAL) ||
	    wc3d_put(&writer, 0x63008000) ||
	    wc3d_put(&writer, 0xffffffff) ||
	    wc3d_put(&writer, 0x5a000001) ||
	    wc3d_put(&writer, 0x5b000001) ||
	    wc3d_build_copy_between(&writer, source, target, 0, 0, 0, 0,
				    target->width, target->height,
				    0x00080000, 0x00080000) ||
	    wc3d_build_preamble(&writer, target, false))
		return -EINVAL;
	if (emit.index != writer.count)
		return -EIO;
	*out_words = writer.count;
	return 0;
}

int wc_3d_build_copy_locked(struct wildcat_device *wc, __le32 *dst,
			    u32 capacity_words, u32 src_x, u32 src_y,
			    u32 dst_x, u32 dst_y, u32 width, u32 height,
			    u32 zoom_x, u32 zoom_y, u32 *out_words)
{
	const int zoomed = zoom_x != 0x00080000u || zoom_y != 0x00080000u;
	struct wc_3d_emit_state emit = {
		.dst = dst,
	};
	struct wc3d_writer writer = {
		.emit_word = wc_3d_emit_le,
		.opaque = &emit,
		.capacity = capacity_words,
	};
	const struct wc3d_target *target = &wc->context3d.target;

	*out_words = 0;
	if (!target->valid || !target->width || !target->height ||
	    !target->stride || target->num_cougars != wc->num_cougars)
		return -EOPNOTSUPP;
	if (capacity_words < WC3D_COPY_ZOOM_WORDS)
		return -E2BIG;
	if (wc3d_build_copy(&writer, target, src_x, src_y, dst_x, dst_y,
			    width, height, zoom_x, zoom_y))
		return -EINVAL;
	if (emit.index != writer.count ||
	    writer.count != (zoomed ? WC3D_COPY_ZOOM_WORDS : WC3D_COPY_WORDS))
		return -EIO;
	/*
	 * Bring-up overrides (default 0 = leave the built-in stream alone),
	 * UNZOOMED frames only -- the zoom pair shifts every index past 8.
	 * Word indices in the unzoomed stream: 7/8 = the fixed-point raster
	 * position, 11 = the geometry-control payload, 27/28 = the anchored
	 * float destination.  Disjoint copies only carry the plain anchor in
	 * the floats, which is all the sweep uses.
	 */
	if (!zoomed && READ_ONCE(param_copy_gcr))
		dst[11] = cpu_to_le32((u32)READ_ONCE(param_copy_gcr));
	if (!zoomed && READ_ONCE(param_copy_pos_scale) > 0) {
		u32 sc = (u32)READ_ONCE(param_copy_pos_scale);
		u32 dgl = wc->context3d.target.height - dst_y - height;

		dst[7] = cpu_to_le32((u32)((int)dst_x * (int)sc - (int)sc / 2));
		dst[8] = cpu_to_le32((u32)((int)dgl * (int)sc - (int)sc / 2));
	}
	if (!zoomed && READ_ONCE(param_copy_anchor) > 0) {
		dst[27] = cpu_to_le32(wc3d_f32_bits_uint(
					(u32)READ_ONCE(param_copy_anchor)));
		dst[28] = cpu_to_le32(wc3d_f32_bits_uint(
					(u32)READ_ONCE(param_copy_anchor)));
	}
	BUILD_BUG_ON(WC3D_COPY_WORDS != 38u);
	BUILD_BUG_ON(WC3D_COPY_ZOOM_WORDS != 46u);
	*out_words = writer.count;
	return 0;
}

/*
 * P3 gate 1 texture command blocks.
 *
 * Each emits the PassThrough segment OPEN followed by the vendor block.  The
 * upload caller then appends width*height texel dwords (the upload envelope
 * already accounts for them) and finally wc_3d_build_tex_close(); the readback
 * caller puts the device-to-host descriptor between the two.  Attempt 1 left
 * the bracket out and the engine stalled -- see wildcat_3d_bootstrap.h.
 */
int wc_3d_build_tex_upload(__le32 *dst, u32 capacity_words, u32 target,
			   u32 width, u32 height, u32 depth, u32 address, u32 load_mask,
			   u32 route_mask, u32 payload_words, u32 y, u32 rows,
			   u32 x, u32 cols, u32 map_format, u32 host_format,
			   u32 *out_words)
{
	struct wc_3d_emit_state emit = {
		.dst = dst,
	};
	struct wc3d_writer writer = {
		.emit_word = wc_3d_emit_le,
		.opaque = &emit,
		.capacity = capacity_words,
	};

	*out_words = 0;
	if (capacity_words < WC3D_TEX_OPEN_WORDS + WC3D_TEX_UPLOAD_HDR_WORDS)
		return -E2BIG;
	if (wc3d_build_tex_segment_open(&writer) ||
	    wc3d_build_texture_upload_format(&writer, target, width, height,
					     depth, address, load_mask,
					     route_mask, payload_words, y,
					     rows, x, cols, map_format,
					     host_format))
		return -EINVAL;
	if (emit.index != writer.count ||
	    writer.count != WC3D_TEX_OPEN_WORDS + WC3D_TEX_UPLOAD_HDR_WORDS)
		return -EIO;
	*out_words = writer.count;
	return 0;
}

/* One further texel segment for the same map; see the vendor split quoted in
 * wc3d_build_texture_upload(). */
int wc_3d_build_tex_upload_continue(__le32 *dst, u32 capacity_words,
				    u32 payload_words, u32 *out_words)
{
	struct wc_3d_emit_state emit = {
		.dst = dst,
	};
	struct wc3d_writer writer = {
		.emit_word = wc_3d_emit_le,
		.opaque = &emit,
		.capacity = capacity_words,
	};

	*out_words = 0;
	if (!capacity_words)
		return -E2BIG;
	if (wc3d_build_texture_upload_continue(&writer, payload_words))
		return -EINVAL;
	if (emit.index != writer.count || writer.count != 1)
		return -EIO;
	*out_words = writer.count;
	return 0;
}

int wc_3d_build_tex_close(__le32 *dst, u32 capacity_words, u32 *out_words)
{
	struct wc_3d_emit_state emit = {
		.dst = dst,
	};
	struct wc3d_writer writer = {
		.emit_word = wc_3d_emit_le,
		.opaque = &emit,
		.capacity = capacity_words,
	};

	*out_words = 0;
	if (capacity_words < WC3D_TEX_CLOSE_WORDS)
		return -E2BIG;
	if (wc3d_build_tex_segment_close(&writer))
		return -EINVAL;
	if (emit.index != writer.count ||
	    writer.count != WC3D_TEX_CLOSE_WORDS)
		return -EIO;
	*out_words = writer.count;
	return 0;
}

int wc_3d_build_tex_readback(__le32 *dst, u32 capacity_words, u32 target,
			     u32 width, u32 height, u32 depth, u32 address, u32 cougar,
			     u32 map_format, u32 host_format, u32 *out_words)
{
	struct wc_3d_emit_state emit = {
		.dst = dst,
	};
	struct wc3d_writer writer = {
		.emit_word = wc_3d_emit_le,
		.opaque = &emit,
		.capacity = capacity_words,
	};

	*out_words = 0;
	if (capacity_words < WC3D_TEX_OPEN_WORDS + WC3D_TEX_READBACK_WORDS)
		return -E2BIG;
	if (wc3d_build_tex_segment_open(&writer) ||
	    wc3d_build_texture_readback_format(&writer, target, width, height,
					       depth, address, cougar,
					       map_format, host_format))
		return -EINVAL;
	if (emit.index != writer.count ||
	    writer.count != WC3D_TEX_OPEN_WORDS + WC3D_TEX_READBACK_WORDS)
		return -EIO;
	*out_words = writer.count;
	return 0;
}

void wc_3d_state_queued_locked(struct wildcat_device *wc, bool first_use,
			       bool execute_table, u32 execute_function)
{
	if (first_use)
		wc->context3d.bootstrap_emitted = true;
	if (execute_table) {
		wc->context3d.execute_table_emitted = true;
		wc->context3d.execute_table_function = execute_function;
		wc->execute_table_updates++;
		if (execute_function <
		    ARRAY_SIZE(wc->execute_table_function_updates))
			wc->execute_table_function_updates[execute_function]++;
	}
}
