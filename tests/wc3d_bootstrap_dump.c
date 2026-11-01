// SPDX-License-Identifier: GPL-2.0
/*
 * Host harness for the portable kernel-owned Wildcat bootstrap builder.
 *
 * stdout is the exact little-endian byte stream.  Machine-readable planner
 * metadata goes to stderr so the Python oracle can verify allocation fields
 * which do not appear directly in the command stream.
 */
#define _DEFAULT_SOURCE

#include <endian.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../wildcat_3d_bootstrap.h"

struct dump_state {
	uint32_t words[WC3D_MAX_PREAMBLE_WORDS];
	uint32_t count;
};

static int dump_emit_le(void *opaque, wc3d_u32 word)
{
	struct dump_state *state = opaque;

	if (state->count >= WC3D_MAX_PREAMBLE_WORDS)
		return -1;
	state->words[state->count++] = htole32(word);
	return 0;
}

static int load_file(const char *path, uint8_t **data, uint32_t *size)
{
	FILE *file;
	uint8_t *buffer;
	long length;

	file = fopen(path, "rb");
	if (!file)
		return -1;
	if (fseek(file, 0, SEEK_END) || (length = ftell(file)) < 0 ||
	    (uint64_t)length > UINT32_MAX || fseek(file, 0, SEEK_SET)) {
		fclose(file);
		return -1;
	}
	buffer = malloc((size_t)length);
	if (!buffer) {
		fclose(file);
		return -1;
	}
	if (fread(buffer, 1, (size_t)length, file) != (size_t)length ||
	    fclose(file)) {
		free(buffer);
		return -1;
	}
	*data = buffer;
	*size = (uint32_t)length;
	return 0;
}

int main(int argc, char **argv)
{
	enum {
		DUMP_FIRST_USE,
		DUMP_DYNAMIC,
		DUMP_REBASED_DYNAMIC,
		DUMP_SMALL_DYNAMIC,
		DUMP_SMALL_READBACK_32X32,
		DUMP_PBUFFER_CLEAR,
		DUMP_FIRST_USE_CLEAR,
		DUMP_DEPTHVIS_RESET,
		DUMP_FRAGMENT_FLUSH,
		DUMP_FIRST_USE_CLEAR_DEPTHVIS,
		DUMP_IFB_INIT,
		DUMP_IFB_INIT_FIRST,
		DUMP_IFB_INIT_FRAME_0,
		DUMP_IFB_INIT_FRAME_1,
		DUMP_IFB_INIT_FRAME_2,
		DUMP_IFB_INIT_FRAME_3,
		DUMP_READBACK_1X1,
		DUMP_READBACK_16X16,
		DUMP_READBACK_1280X16,
		DUMP_COPY_16X16,
		DUMP_COPY_UP_16X16,
		DUMP_COPY_RIGHT_16X16,
		DUMP_COPY_ZOOM_OVERLAP_16X16,
		DUMP_COPY_NEG_BOTH_16X16,
		DUMP_DISPLAY_COPY_16X16,
		DUMP_PRESENT_COPY_16X16,
		DUMP_PRESENT_COPY_IMAGE1_16X16,
		DUMP_EXEC_ADDRESS_TABLE,
		DUMP_FIRST_USE_CLEAR_DEPTHVIS_EXEC,
		DUMP_DISPLAY_FIRST_USE,
		DUMP_DISPLAY_DYNAMIC,
		DUMP_DISPLAY_CLEAR,
		DUMP_DISPLAY_MASKED_CLEAR,
		DUMP_DISPLAY_DEPTH_CLEAR,
		DUMP_DISPLAY_DEPTH_ONLY,
		DUMP_DISPLAY_STENCIL_CLEAR,
		DUMP_DISPLAY_STENCIL_READBACK_16X16,
		DUMP_DISPLAY_CLEAR_IMAGE1,
		DUMP_DISPLAY_FIRST_CLEAR_IMAGE1,
		DUMP_DISPLAY_DEPTH_READBACK_16X16,
		DUMP_SWAP_IMAGE0,
		DUMP_SWAP_IMAGE1,
	} mode = DUMP_FIRST_USE;
	static const uint32_t frame_offset[] = { 0, 2, 27, 46 };
	static const uint32_t frame_words[] = { 2, 25, 19, 17 };
	static const uint32_t function_ids[WC3D_EXEC_FUNCTION_COUNT] = {
		0x10, 0x10, 0x10, 0x10, 0x10,
	};
	uint8_t synthetic_segment[0xc00];
	uint8_t *loaded_segment = NULL;
	const uint8_t *exec_segment = synthetic_segment;
	uint32_t exec_segment_bytes = sizeof(synthetic_segment);
	struct wc3d_target target;
	struct dump_state state = { 0 };
	struct wc3d_writer writer = {
		.emit_word = dump_emit_le,
		.opaque = &state,
		.capacity = WC3D_MAX_PREAMBLE_WORDS,
	};
	size_t index;
	size_t written;

	for (index = 0; index < sizeof(synthetic_segment); index++)
		synthetic_segment[index] = (uint8_t)(index * 37u + 11u);

	if (argc > 3)
		return 1;
	if (argc == 2) {
		if (!strcmp(argv[1], "dynamic"))
			mode = DUMP_DYNAMIC;
		else if (!strcmp(argv[1], "rebased-dynamic"))
			mode = DUMP_REBASED_DYNAMIC;
		else if (!strcmp(argv[1], "small-dynamic"))
			mode = DUMP_SMALL_DYNAMIC;
		else if (!strcmp(argv[1], "small-readback-32x32"))
			mode = DUMP_SMALL_READBACK_32X32;
		else if (!strcmp(argv[1], "pbuffer-clear"))
			mode = DUMP_PBUFFER_CLEAR;
		else if (!strcmp(argv[1], "first-use-clear"))
			mode = DUMP_FIRST_USE_CLEAR;
		else if (!strcmp(argv[1], "depthvis-reset"))
			mode = DUMP_DEPTHVIS_RESET;
		else if (!strcmp(argv[1], "fragment-flush"))
			mode = DUMP_FRAGMENT_FLUSH;
		else if (!strcmp(argv[1], "first-use-clear-depthvis"))
			mode = DUMP_FIRST_USE_CLEAR_DEPTHVIS;
		else if (!strcmp(argv[1], "ifb-init"))
			mode = DUMP_IFB_INIT;
		else if (!strcmp(argv[1], "ifb-init-first"))
			mode = DUMP_IFB_INIT_FIRST;
		else if (!strcmp(argv[1], "ifb-init-frame-0"))
			mode = DUMP_IFB_INIT_FRAME_0;
		else if (!strcmp(argv[1], "ifb-init-frame-1"))
			mode = DUMP_IFB_INIT_FRAME_1;
		else if (!strcmp(argv[1], "ifb-init-frame-2"))
			mode = DUMP_IFB_INIT_FRAME_2;
		else if (!strcmp(argv[1], "ifb-init-frame-3"))
			mode = DUMP_IFB_INIT_FRAME_3;
		else if (!strcmp(argv[1], "readback-1x1"))
			mode = DUMP_READBACK_1X1;
		else if (!strcmp(argv[1], "readback-16x16"))
			mode = DUMP_READBACK_16X16;
		else if (!strcmp(argv[1], "readback-1280x16"))
			mode = DUMP_READBACK_1280X16;
		else if (!strcmp(argv[1], "copy-16x16"))
			mode = DUMP_COPY_16X16;
		else if (!strcmp(argv[1], "copy-up-16x16"))
			mode = DUMP_COPY_UP_16X16;
		else if (!strcmp(argv[1], "copy-right-16x16"))
			mode = DUMP_COPY_RIGHT_16X16;
		else if (!strcmp(argv[1], "copy-zoom-overlap-16x16"))
			mode = DUMP_COPY_ZOOM_OVERLAP_16X16;
		else if (!strcmp(argv[1], "copy-neg-both-16x16"))
			mode = DUMP_COPY_NEG_BOTH_16X16;
		else if (!strcmp(argv[1], "display-copy-16x16"))
			mode = DUMP_DISPLAY_COPY_16X16;
		else if (!strcmp(argv[1], "present-copy-16x16"))
			mode = DUMP_PRESENT_COPY_16X16;
		else if (!strcmp(argv[1], "present-copy-image1-16x16"))
			mode = DUMP_PRESENT_COPY_IMAGE1_16X16;
		else if (!strcmp(argv[1], "execute-address-table"))
			mode = DUMP_EXEC_ADDRESS_TABLE;
		else if (!strcmp(argv[1], "first-use-clear-depthvis-exec"))
			mode = DUMP_FIRST_USE_CLEAR_DEPTHVIS_EXEC;
		else if (!strcmp(argv[1], "display-first-use"))
			mode = DUMP_DISPLAY_FIRST_USE;
		else if (!strcmp(argv[1], "display-dynamic"))
			mode = DUMP_DISPLAY_DYNAMIC;
		else if (!strcmp(argv[1], "display-clear"))
			mode = DUMP_DISPLAY_CLEAR;
		else if (!strcmp(argv[1], "display-masked-clear"))
			mode = DUMP_DISPLAY_MASKED_CLEAR;
		else if (!strcmp(argv[1], "display-depth-clear"))
			mode = DUMP_DISPLAY_DEPTH_CLEAR;
		else if (!strcmp(argv[1], "display-depth-only"))
			mode = DUMP_DISPLAY_DEPTH_ONLY;
		else if (!strcmp(argv[1], "display-stencil-clear"))
			mode = DUMP_DISPLAY_STENCIL_CLEAR;
		else if (!strcmp(argv[1], "display-stencil-readback-16x16"))
			mode = DUMP_DISPLAY_STENCIL_READBACK_16X16;
		else if (!strcmp(argv[1], "display-clear-image1"))
			mode = DUMP_DISPLAY_CLEAR_IMAGE1;
		else if (!strcmp(argv[1], "display-first-clear-image1"))
			mode = DUMP_DISPLAY_FIRST_CLEAR_IMAGE1;
		else if (!strcmp(argv[1], "display-depth-readback-16x16"))
			mode = DUMP_DISPLAY_DEPTH_READBACK_16X16;
		else if (!strcmp(argv[1], "swap-image0"))
			mode = DUMP_SWAP_IMAGE0;
		else if (!strcmp(argv[1], "swap-image1"))
			mode = DUMP_SWAP_IMAGE1;
		else
			return 1;
	}
	if (argc == 3) {
		if (strcmp(argv[1], "execute-address-table") ||
		    load_file(argv[2], &loaded_segment, &exec_segment_bytes))
			return 1;
		mode = DUMP_EXEC_ADDRESS_TABLE;
		exec_segment = loaded_segment;
	}
	if (mode == DUMP_SMALL_DYNAMIC || mode == DUMP_SMALL_READBACK_32X32) {
		if (wc3d_plan_target(&target, 256, 128, 256, 2, 0x08000000,
				     0) ||
		    wc3d_rebase_target(&target, 0x02000000, 0x03e00000))
			return 2;
	} else {
		if (wc3d_plan_target(&target, 1280, 1024, 2048, 2,
				     0x08000000,
				     mode == DUMP_DISPLAY_FIRST_USE ||
				     mode == DUMP_DISPLAY_DYNAMIC ||
				     mode == DUMP_DISPLAY_CLEAR ||
				     mode == DUMP_DISPLAY_MASKED_CLEAR ||
				     mode == DUMP_DISPLAY_DEPTH_CLEAR ||
				     mode == DUMP_DISPLAY_DEPTH_ONLY ||
				     mode == DUMP_DISPLAY_STENCIL_CLEAR ||
				     mode == DUMP_DISPLAY_STENCIL_READBACK_16X16 ||
				     mode == DUMP_DISPLAY_CLEAR_IMAGE1 ||
				     mode == DUMP_DISPLAY_FIRST_CLEAR_IMAGE1 ||
				     mode == DUMP_DISPLAY_DEPTH_READBACK_16X16 ||
				     mode == DUMP_DISPLAY_COPY_16X16 ||
				     mode == DUMP_PRESENT_COPY_16X16 ||
				     mode == DUMP_PRESENT_COPY_IMAGE1_16X16))
			return 2;
		if (mode == DUMP_REBASED_DYNAMIC &&
		    wc3d_rebase_target(&target, 0x00800000, 0x08000000))
			return 2;
	}
	if (mode == DUMP_DISPLAY_CLEAR_IMAGE1 ||
	    mode == DUMP_DISPLAY_FIRST_CLEAR_IMAGE1 ||
	    mode == DUMP_PRESENT_COPY_IMAGE1_16X16) {
		target.color_mode |= WC3D_COLOR_MODE_IMAGE1;
		target.clear_mode |= WC3D_COLOR_MODE_IMAGE1;
	}
	if (mode == DUMP_PRESENT_COPY_16X16 ||
	    mode == DUMP_PRESENT_COPY_IMAGE1_16X16) {
		struct wc3d_target source;

		if (wc3d_plan_target(&source, 256, 128, 256, 2, 0x08000000, 0) ||
		    wc3d_rebase_target(&source, 0x02000000, 0x03e00000))
			return 2;
		/* Source bounds must not accidentally use the larger display. */
		if (!wc3d_build_copy_between(&writer, &source, &target,
					     250, 48, 112, 48, 16, 16,
					     0x00080000, 0x00080000) ||
		    !wc3d_build_copy_between(&writer, &source, &target,
					     112, 120, 112, 48, 16, 16,
					     0x00080000, 0x00080000) ||
		    !wc3d_build_copy_between(&writer, &source, &target,
					     112, 48, 1270, 48, 16, 16,
					     0x00080000, 0x00080000) || writer.count)
			return 3;
		/* Equal coordinates are disjoint memory, not an identity copy. */
		if (wc3d_build_copy_between(&writer, &source, &target,
					    112, 48, 112, 48, 16, 16,
					    0x00080000, 0x00080000))
			return 3;
	} else if (mode == DUMP_COPY_16X16 || mode == DUMP_DISPLAY_COPY_16X16) {
		if (wc3d_build_copy(&writer, &target, 112, 48, 300, 200, 16, 16,
				    0x00080000, 0x00080000))
			return 3;
	} else if (mode == DUMP_COPY_UP_16X16) {
		/* top-origin: the destination 8 rows above the source */
		if (wc3d_build_copy(&writer, &target, 100, 100, 100, 92, 16, 16,
				    0x00080000, 0x00080000))
			return 3;
	} else if (mode == DUMP_COPY_RIGHT_16X16) {
		if (wc3d_build_copy(&writer, &target, 100, 100, 108, 100, 16, 16,
				    0x00080000, 0x00080000))
			return 3;
	} else if (mode == DUMP_COPY_ZOOM_OVERLAP_16X16) {
		if (wc3d_build_copy(&writer, &target, 100, 100, 108, 100, 16, 16,
				    0x00100000, 0x00080000))
			return 3;
	} else if (mode == DUMP_COPY_NEG_BOTH_16X16) {
		if (wc3d_build_copy(&writer, &target, 100, 100, 300, 200, 16, 16,
				    (uint32_t)-0x00100000,
				    (uint32_t)-0x00100000))
			return 3;
	} else if (mode == DUMP_SMALL_READBACK_32X32) {
		if (wc3d_build_readback_rect_setup(&writer, &target,
					       112, 48, 32, 32) ||
		    wc3d_build_readback_close(&writer))
			return 3;
	} else if (mode == DUMP_REBASED_DYNAMIC ||
		   mode == DUMP_SMALL_DYNAMIC) {
		if (wc3d_build_preamble(&writer, &target, 0))
			return 3;
	} else if (mode == DUMP_EXEC_ADDRESS_TABLE) {
		if (wc3d_build_execute_address_table(&writer, exec_segment,
						     exec_segment_bytes,
						     function_ids)) {
			free(loaded_segment);
			return 3;
		}
	} else if (mode == DUMP_FIRST_USE_CLEAR_DEPTHVIS_EXEC) {
		if (wc3d_build_preamble(&writer, &target, 1) ||
		    wc3d_build_pbuffer_clear(&writer, &target, 0xff000000) ||
		    wc3d_build_preamble(&writer, &target, 0) ||
		    wc3d_build_depthvis_reset(&writer, 0x80000000) ||
		    wc3d_build_execute_address_table(&writer, exec_segment,
						     exec_segment_bytes,
						     function_ids)) {
			free(loaded_segment);
			return 3;
		}
	} else if (mode == DUMP_DISPLAY_FIRST_USE) {
		if (wc3d_build_preamble(&writer, &target, 1))
			return 3;
	} else if (mode == DUMP_DISPLAY_DYNAMIC) {
		if (wc3d_build_preamble(&writer, &target, 0))
			return 3;
	} else if (mode == DUMP_DISPLAY_CLEAR) {
		if (wc3d_build_pbuffer_clear(&writer, &target, 0xff000000))
			return 3;
	} else if (mode == DUMP_DISPLAY_MASKED_CLEAR) {
		if (wc3d_build_fragment_clear_masked(
			    &writer, &target, WC3D_CLEAR_COLOR,
			    0x44332211, 0x00000000, 0xff00ff00, 0))
			return 3;
	} else if (mode == DUMP_DISPLAY_DEPTH_CLEAR) {
		if (wc3d_build_fragment_clear(
			    &writer, &target,
			    WC3D_CLEAR_COLOR | WC3D_CLEAR_DEPTH,
			    0xff000000, 0xffffff00))
			return 3;
	} else if (mode == DUMP_DISPLAY_DEPTH_ONLY) {
		if (wc3d_build_fragment_clear(
			    &writer, &target, WC3D_CLEAR_DEPTH,
			    0x00000000, 0x7fffff80))
			return 3;
	} else if (mode == DUMP_DISPLAY_STENCIL_CLEAR) {
		/* ABI 1.34: colour + depth + stencil, value 0x5a through a
		 * 0xff write-enable mask, so CG_STEN reads 0x0000ff5a. */
		if (wc3d_build_fragment_clear_masked(
			    &writer, &target,
			    WC3D_CLEAR_COLOR | WC3D_CLEAR_DEPTH |
			    WC3D_CLEAR_STENCIL,
			    0xff000000, 0xffffff00, 0xffffffff, 0xff5a))
			return 3;
	} else if (mode == DUMP_DISPLAY_STENCIL_READBACK_16X16) {
		if (wc3d_build_stencil_readback_rect_setup(&writer, &target,
							  0, 0, 16, 16) ||
		    wc3d_build_readback_close(&writer))
			return 3;
	} else if (mode == DUMP_DISPLAY_CLEAR_IMAGE1) {
		if (wc3d_build_pbuffer_clear(&writer, &target, 0xff000000))
			return 3;
	} else if (mode == DUMP_DISPLAY_FIRST_CLEAR_IMAGE1) {
		if (wc3d_build_preamble(&writer, &target, 1) ||
		    wc3d_build_pbuffer_clear(&writer, &target, 0xff000000) ||
		    wc3d_build_preamble(&writer, &target, 0))
			return 3;
	} else if (mode == DUMP_DISPLAY_DEPTH_READBACK_16X16) {
		if (wc3d_build_depth_readback_rect_setup(
			    &writer, &target, 632, 504, 16, 16) ||
		    wc3d_build_readback_close(&writer))
			return 3;
	} else if (mode == DUMP_SWAP_IMAGE0 || mode == DUMP_SWAP_IMAGE1) {
		if (wc3d_build_swap(&writer, mode == DUMP_SWAP_IMAGE1,
				    target.width, target.height))
			return 3;
	} else if (mode == DUMP_PBUFFER_CLEAR) {
		if (wc3d_build_pbuffer_clear(&writer, &target, 0xff000000))
			return 3;
	} else if (mode == DUMP_FIRST_USE_CLEAR) {
		if (wc3d_build_preamble(&writer, &target, 1) ||
		    wc3d_build_pbuffer_clear(&writer, &target, 0xff000000) ||
		    wc3d_build_preamble(&writer, &target, 0))
			return 3;
	} else if (mode == DUMP_DEPTHVIS_RESET) {
		if (wc3d_build_depthvis_reset(&writer, 0x80000000))
			return 3;
	} else if (mode == DUMP_FRAGMENT_FLUSH) {
		if (wc3d_build_fragment_flush_read(&writer, 2))
			return 3;
	} else if (mode == DUMP_FIRST_USE_CLEAR_DEPTHVIS) {
		if (wc3d_build_preamble(&writer, &target, 1) ||
		    wc3d_build_pbuffer_clear(&writer, &target, 0xff000000) ||
		    wc3d_build_preamble(&writer, &target, 0) ||
		    wc3d_build_depthvis_reset(&writer, 0x80000000))
			return 3;
	} else if (mode == DUMP_IFB_INIT) {
		if (wc3d_put_ifb_init_orphan(&writer))
			return 3;
	} else if (mode == DUMP_READBACK_1X1) {
		if (wc3d_build_readback_setup(&writer, &target, 640, 512) ||
		    wc3d_build_readback_close(&writer))
			return 3;
	} else if (mode == DUMP_READBACK_16X16) {
		if (wc3d_build_readback_rect_setup(&writer, &target,
						    632, 504, 16, 16) ||
		    wc3d_build_readback_close(&writer))
			return 3;
	} else if (mode == DUMP_READBACK_1280X16) {
		if (wc3d_build_readback_rect_setup(&writer, &target,
						    0, 504, 1280, 16) ||
		    wc3d_build_readback_close(&writer))
			return 3;
	} else if (mode >= DUMP_IFB_INIT_FRAME_0) {
		uint32_t frame = mode - DUMP_IFB_INIT_FRAME_0;

		if (wc3d_put_array(&writer,
				   wc3d_ifb_init_orphan_state + frame_offset[frame],
				   frame_words[frame]))
			return 3;
	} else {
		if (mode == DUMP_IFB_INIT_FIRST &&
		    wc3d_put_ifb_init_orphan(&writer))
			return 3;
		if (wc3d_build_preamble(&writer, &target,
					 mode != DUMP_DYNAMIC))
			return 3;
	}
	free(loaded_segment);
	if (writer.count != state.count)
		return 4;

	fprintf(stderr,
		"words=%u width=%u height=%u global_byte_offset=%08x "
		"per_cougar_byte_offset=%08x "
		"color_bytes_per_cougar=%08x accum_bytes_per_cougar=%08x "
		"total_bytes=%08x pitch32=%u pitch64=%u tile_rows=%u "
		"pixel_pitch_base=%08x accum_pitch_base=%08x\n",
		writer.count, target.width, target.height,
		target.global_byte_offset,
		target.per_cougar_byte_offset, target.color_bytes_per_cougar,
		target.accum_bytes_per_cougar, target.total_bytes,
		target.pitch32, target.pitch64, target.tile_rows,
		target.pixel_pitch_base, target.accum_pitch_base);

	written = fwrite(state.words, sizeof(state.words[0]), state.count,
			 stdout);
	if (written != state.count || fflush(stdout))
		return 5;
	return 0;
}
