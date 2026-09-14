# Bring-up probes — NOT the regression gate

Everything in this directory is a scratchpad for functionality that is **not
implemented, not proven on hardware, or both**. These are diagnostics: they are
expected to fail, they are deliberately *not* wired into `make test`, and a
failure here means nothing about whether the driver regressed.

Run them by hand on the blade:

```sh
/root/wildcat/tests/run-suite.sh probe      # every probe group
/root/wildcat/tests/run-suite.sh xorg       # one group
/root/wildcat/tests/run-suite.sh mesa       # needs WILDCAT_MESA=1
```

| Probe | Needs | What it is for |
|---|---|---|
| `wcclear.c` | module loaded | reproducer for the open "any 3D op kills 2D" bug — see docs/05-2d-engine.md section 5.14. Issues one `WILDCAT_CLEAR` and nothing else; run `wc2dtest` before and after |
| `wchiddenhold.c`, `glwchidden.c`, `run_glwchidden.sh` | dedicated 1024×768 X desktop, Mesa devenv | Hidden-image resource failure gate. Eight independent DRM files exhaust the table, or one file holds accumulation ownership; a windowed GL client must still deliver clear and quad pixels while a BAR0 IMAGE0 comparison requires zero changes outside its window. The holder-release repaint and two-context checks cover lease lifetime. `gaterun.sh` runs both modes. |
| `glwcocclude.c`, `run_glwcocclude.sh`; `wchiddenhold --target` | otherwise empty 1024×768 X desktop, Mesa devenv | Fullscreen ownership and X-capture witness. `double` loses a top X window and omits the GL quad from `XGetImage`; `late` maps that window after the first native swap and sees it absent on the glass; `competitor` holds another DRM file's exclusive claim and requires competing hidden lease, COPY, legacy CLEAR, TARGET, native clear and swap requests to be denied, while recording the still-undelivered GL fallback; `--target` checks that a second file cannot clear the first file's private pbuffer reservation; `single` loses the GL quad. The 1023×768 `windowed` control passes through the hidden-image composition path. See docs/12-buffers-and-presentation.md section 12.10.5. Build the C probes at their source-relative header paths and run the script manually; only the competitor isolation arm is a green sub-gate, not full occlusion coverage. |
| `wc3dtexdraw.c` | module loaded, `display_target=1 double_buffer=0 pbuffer_clear=0` | texture SAMPLING bring-up: binds an uploaded texture to unit 0 and draws a textured quad. The DRAW completes but no correct textured pixel has appeared yet, and the disable path breaks a proven untextured triangle — see docs/11-textures.md section 11.6. Run one sub-gate at a time: `wc3dtexdraw /dev/dri/card0 sample` / `restore` |
| `wc3dmultitex.c` | module loaded, `display_target=1 double_buffer=0 pbuffer_clear=0` | ABI 1.24 multitexture. Everything it sends but the vertex LAYOUT is proven RE (docs/11-textures.md section 11.11); the layout is a hypothesis — that a packed vertex declaring four coordinate floats feeds `[0..1]` to unit 0 and `[2..3]` to unit 1. Two textures varying along different screen axes make every failure mode a different picture. Run `wc3dmultitex /dev/dri/card0 same` (the one-coordinate control) before `split` |
| `x11scancheck.c` | a live X server | X11 scanout integrity vs the IMAGE0 aperture |
| `x11windowcheck.c` | a live X server + xterm | compare a window's server-side pixels with IMAGE0 |
| `x11typestress.c` | a live X server + xterm | XTEST type/backspace storm; catches stale glyphs |
| `glnativetriangle.c` | Mesa + native Gallium driver | real GL through the native path |
| `eglgbmtriangle.c` | Mesa + EGL/GBM | EGL window surface (blocked: GBM is broken big-endian) |
| `glxtriangle.c` | Xorg + GLX | GLX path (no GLX under Xorg yet — submission is master-only) |
| `wcvisprobe.c` | nothing (pure CPU) | establishes on hardware what the byte-permutation primitives do: BMASK/BSHUFFLE's byte numbering, ALIGNADDR/FALIGNDATA, and ASI_PRIMARY_LITTLE loads/stores. The evidence every VIS mask constant rests on. `gcc -O2 -mcpu=ultrasparc3 -mvis2` |
| `wcasibench.c` | module loaded (for the command-BO and aperture domains) | the ASI/VIS correctness-and-performance matrix for the word-stream transforms this stack actually performs — command swap, scanout rotate, readback conversion, texture swizzle, stream copy. Validates every variant bit-exact before timing anything. See docs/16-testing-and-instruments.md section 16.11 |
| `wcapread.c` | module loaded | read-only aperture diagnostic: varies mapping protection, memcpy chunk size and BAR0 offset one at a time. Found that BAR0 read bandwidth depends on the *offset* (three quantised rates) while writes do not. `wcapread [reps [sec]]` or `wcapread sweep` |
| `glwcfcalpha.c` | Xorg + GLX, alpha visual | the clear-under-tag gate: a colour tag followed by an ordinary depth-only clear, and a colour+depth tag superseded by a colour-only one, must still materialize the whole deferred clear. Found the Piglit `draw-pixels` alpha defect; run it at `fastclear=1` and `fastclear=0` on the same build. A `gaterun.sh` arm |
| `benchlock.sh` | — | not a probe: the mandatory wrapper for any timed run. Exclusive host-wide `flock`, refuses to start if a game/perf/test client is live, records the environment, and brackets the run with kernel-log snapshots |

**Gated from here, in place:** `glnativetexborder.c`, the same
treatment `glnativemultitex.c` gets -- it stays in this directory but
`run-suite.sh` runs it as a `reg` gate, because it passed on hardware the day it
was written.  It measures where the sampler stops returning texels and starts
returning the border colour, in texel units, on both axes, and it is worth
reading for its method: each axis is swept twice over identical geometry, once
with `CLAMP_TO_EDGE` and once with `CLAMP_TO_BORDER`, and the *control* sweep's
interior texel transitions supply the window-pixel-to-coordinate map, so the
verdict rests on no assumption about the viewport transform.  It had to: this
FBO's attachment is the single 1280x1024 target, clip x +-1 covers 1280 pixels
rather than the 1024-pixel viewport, and the first version of the probe silently
measured a boundary that lay outside the framebuffer -- which reads exactly like
the hardware bug it was hunting.  It also disproved one: `texwrap 1d bordercolor`
was a 1D `wrap_t` bug in the driver, not a misplaced border region.

**Promoted out of here:** `wc3dscene.c` -> `tests/wc3dscene.c`. It
is still primarily a benchmark -- it is what measured the fill rate (417.4
MPixel/s, 104% of spec) and the triangle-rate ceiling -- but `-F N -C` is a real
pass/fail gate: draw N viewport-filling quads of distinct colours and verify
every sampled pixel and all four corners are the last quad's colour, read
straight out of BAR0.  Moving it to `tests/` also fixes a trap: from
`tests/probe/` its `#include "../wildcat_drm.h"` resolved to a **stale ABI 1.7
header**, and every probe there dies at `GET_INFO` with a bare "Invalid
argument" until that copy is refreshed.

**Promoted out of here:** `eglgbmswap.c` -> `tests/eglgbmswap.c`. It
had looked like a 6-failure driver bug; it was being run without
`WILDCAT_NATIVE`, so it never left the softpipe bootstrap, and it also asserted
a fixed IMAGE phase rather than the invariant.

`wcvblank.c` -> `tests/wcvblank.c` after 120 consecutive 60 Hz VRT
waits and repeated event-driven page flips passed on the XVR-1200, including
restoration of the original framebuffer and a clean kernel log.

**Promotion rule:** the day a probe passes on hardware, move its source back to
`tests/`, add it to `ON_TARGET_TESTS` in the Makefile and to a regression group
in `run-suite.sh`, and say so in the commit message. That is the only way in.
