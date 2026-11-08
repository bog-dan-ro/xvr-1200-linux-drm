# piglit material for the Wildcat conformance profile

The piglit tree itself lives on the blade at `/root/work/piglit` (upstream
`https://gitlab.freedesktop.org/mesa/piglit.git`).  What is kept here is the
part that is ours, because none of it is upstream and all of it has been lost
or nearly lost once:

| file | what it is |
|---|---|
| `wildcat_gl13.py` | the curated GL 1.0-1.3 profile -- the conformance criterion. Copy it to `<piglit>/tests/wildcat_gl13.py`; it is *untracked* there, so a `git clean -xdf` in that tree deletes it |
| `wc-polygon-stipple.c` | the polygon-stipple pattern test (ABI 1.33). Not in the profile -- see below |
| `piglit-local.diff` | local fixes to piglit's own sources, see below. Re-apply after any rebase of the piglit tree |
| `piglitrun.sh` | the on-blade runner (`piglitrun.sh <profile> <result-name>`) |
| `piglit_triage.py` | groups a result set's failures by cause |
| `*.txt` | iteration subsets: small named test lists for fast loops |

## piglit-local.diff -- eleven fixes to piglit, not to the driver

**`tests/texturing/streaming-texture-leak.c` -- big-endian.**  The texture is
filled by storing the host int `0x0000ff00` and uploaded as
`GL_RGBA`/`GL_UNSIGNED_BYTE`, so the driver reads the bytes `00 ff 00 00`
(green, which is what the test then expects) only on a little-endian host.  On
sparc64 the same int is `00 00 ff 00` -- blue -- and the test failed against its
own expectation while the driver sampled exactly what it had been handed.  The
patch writes the texel as bytes.

**`tests/util/piglit-shader.c` -- NULL GLSL version.**
`GL_SHADING_LANGUAGE_VERSION` is a GL 2.0 query, so a 1.3 context correctly
rejects it and `glGetString` returns NULL.  `piglit_require_GLSL()` lets such a
context through anyway, because Mesa advertises `GL_ARB_shader_objects` and
`GL_ARB_shading_language_100` unconditionally, so `strncmp` on that NULL
segfaulted every test that asked for a GLSL version.  The patch reports "no
GLSL" and lets the caller's version check skip the test.

**`tests/gbm/gbm-multi-plane.c`** -- one-line build fix.

**`tests/general/depth-clear-with-copy.c` -- two GL-3-era assumptions (,
verified: PASS natively with and without `-fbo`, and on the softpipe control arm).**
The profile's one `crash` was this test aborting on its own
`assert(glCheckFramebufferStatus == GL_FRAMEBUFFER_COMPLETE)`, for two reasons
in sequence, both properties of a GL 1.3 host rather than driver defects:

1. it asks `glTexStorage2D` for `GL_DEPTH_COMPONENT24` at piglit's default
   160x160 window size, which is NPOT, and this host has no
   `ARB_texture_non_power_of_two` -- Mesa raises `GL_INVALID_VALUE` ("invalid
   width, height or depth") and the attachment is empty.  The patch sets a
   128x128 window so the test runs for real instead of skipping;
2. its framebuffer is depth-only, and without `ARB_ES2_compatibility` Mesa
   reports `GL_FRAMEBUFFER_INCOMPLETE_DRAW_BUFFER` (0x8cdb) while the draw/read
   buffer still names `COLOR_ATTACHMENT0` -- measured with a nine-shape probe:
   every depth-only texture/renderbuffer shape is 0x8cdb, depth+colour is
   COMPLETE, identically on both arms.  The patch adds `glDrawBuffer(GL_NONE)`
   and `glReadBuffer(GL_NONE)`, the idiom piglit's own `fbo-depth-*` tests use.

The test requires `ARB_copy_image` and `ARB_framebuffer_object` and never NPOT
or ES2 compatibility, so both are missing requirements in the test.  The
depth-only FBO, `glCopyImageSubData` and the depth readback all run through
softpipe here.

**`tests/spec/gl-1.1/xor-copypixels.c` -- a probe point on the Gouraud diagonal.**
Its "did the copy do something" check reads (3W/4, H/2), whose source pixel sits exactly on the
test pattern fan's shared diagonal, where GREEN interpolates to 0.0 -- the point is (bl+tr)/2 of
a red/green/blue/yellow fan -- and the check calls any zero channel a failure.  A rasterizer that
hits the diagonal dead on, as this hardware does, therefore fails a bit-correct copy; softpipe's
rounding happens to give 1/255 there, which is why the control arm never tripped.  The patch
probes at H/4 instead, where the interpolated colour is (0.5, 0.25, 0.25) on any conformant
rasterizer.  Verified PASS on both arms, both forms.  Found the day ABI 1.45's native copy made
the first (GL_COPY) copy read the real rendering rather than a CPU shadow.

**`tests/general/push-pop-color-material.c` -- big-endian.**  The
colours are `GLuint` word constants (`green = 0xff00ff00`) passed to
`glColor4ubv` through `(GLubyte *)&`, which is byte-order dependent: on sparc64
green reads as R=ff,G=00,B=ff,A=00 -- magenta with alpha 0 -- and blue as
yellow, while red (`0xff0000ff`) happens to survive.  That is exactly the
recorded failure (magenta where green, yellow where blue, red passing), so the
driver rendered precisely what it was handed.  The patch uses `GLubyte`
arrays.  With correct colours the test PASSES on both arms -- Mesa 26.1.4's
fix for the issue the test was written for (mesa #7122, glPopAttrib vs
GL_COLOR_MATERIAL) is present and working; there was no driver or Mesa bug
here at all.

**`tests/texturing/cubemap-mismatch.c` -- NPOT without requiring NPOT.**
The mismatched face sizes include `64/3 = 21`; without
`GL_ARB_texture_non_power_of_two` the GL *requires* `GL_INVALID_VALUE` for
that (GL 1.x sizes are `2^n + 2*border`), so Mesa's refusal is correct and the
test failed its own no-error check.  The subject of the test is the per-face
size MISMATCH, which a power-of-two third size preserves, so the patch uses
`w/4` when NPOT is absent (and `w/3`, unchanged, when present).  PASSES both
arms.  Piglit's own `cubemap npot` test does the extension check and duly
skips here; this one forgot.

**`tests/texturing/texsubimage-depth-formats.c` -- same NPOT assumption.**
Four of its five sizes (6x12, 8x14, 12x22, 130x64) are NPOT
and die on the same correct `GL_INVALID_VALUE`, cascading into
`glTexSubImage2D` errors against the stale 16x32 texture.  The patch skips
NPOT sizes when the extension is absent, printing a per-size `skip` line; the
POT 16x32 iterations still run for all four depth formats and PASS on both
arms.

**`tests/spec/arb_framebuffer_object/framebuffer-blit-levels.c`,
`negative-readpixels-no-rb.c` -- depth/stencil-only FBOs before GL 4.1.**  Both use
framebuffers whose only attachment is depth or depth/stencil while the draw and read
selectors still name `COLOR_ATTACHMENT0`.  Without GL 4.1 or `ARB_ES2_compatibility`
Mesa applies the older rule: such a framebuffer is `INCOMPLETE_DRAW_BUFFER`/`_READ_BUFFER`,
so `framebuffer-blit-levels {draw,read} {depth,stencil}` blitted and read nothing
(`GL_INVALID_FRAMEBUFFER_OPERATION`) and `negative-readpixels-no-rb` got that error
instead of the `GL_INVALID_OPERATION` it tests for.  The patch sets both selectors to
`GL_NONE` on every depth/stencil-only framebuffer `framebuffer-blit-levels` binds
(including the one the test names with its texture id), and on
`negative-readpixels-no-rb`'s depth-only phase when the old rule applies, restoring
`COLOR_ATTACHMENT0` before its colour phase.

**`tests/spec/arb_framebuffer_object/framebuffer-blit-oblong.c` -- NPOT without requiring
NPOT.**  It sizes the blit to 3/4 of `GL_MAX_TEXTURE_SIZE` -- 1536 here, never a power of
two -- and without `ARB_texture_non_power_of_two` that texture is `GL_INVALID_VALUE`.  The
work-around it tests is about precision at a large n, so without NPOT the patch takes the
largest legal size, the maximum itself (1x2048 and 2048x1 here).

The three are the seven failures `findings/final_push/fbo_groups_2026-11-07.md` section 3
measured in both modes.  Verified on the blade with piglit `-1+sparc64.2` (Debian patch
`fbo-gl13-depth-only-npot.patch`, the same hunks): all nine variants of the three tests
PASS natively and on `WILDCAT_NATIVE=0` (2026-11-08).

The committed diff now also carries the `tests/general/CMakeLists.gl.txt` hunk that builds the
three `wc-*` executables below, reconciling the blade tree's previously uncommitted edit.

These are piglit bugs on a big-endian, NPOT-less GL 1.3 host, not driver bugs.  Keep them
separate from driver findings: a result set is only quotable if it records which
of them were applied.

## After rebasing the piglit tree

1. re-apply `piglit-local.diff` (`git apply` in the piglit tree)
2. copy `wildcat_gl13.py` back into `<piglit>/tests/`
3. rebuild, then take a FRESH baseline -- upstream adds and removes tests inside
   the groups the profile keeps, so pass/fail totals from before a rebase are
   not comparable with totals from after one

## wc-line-smooth-profile.c — the AA-line coverage instrument

Not a conformance test, and deliberately not in `wildcat_gl13.py`.  It prints the
per-row coverage of one `GL_LINE_SMOOTH` line at several widths, then the same
geometry split into segments, then an aliased control — which is what separated
`line-smooth-coverage`'s failure into "our filter" versus "splitting loses
coverage" (docs/10-fragment-pipeline.md section 10.14).

It lives inside piglit because piglit already owns the FBO, the ortho projection
and the visual the failing tests use.  An ad-hoc GLX probe drawing into a
full-screen window measured something else entirely.

To build it on the blade, copy it into piglit and add one line:

    cp wc-line-smooth-profile.c /root/work/piglit/tests/general/
    # in tests/general/CMakeLists.gl.txt, beside line-smooth-coverage:
    piglit_add_executable (wc-line-smooth-profile wc-line-smooth-profile.c)
    cd /root/work/piglit && cmake . && make wc-line-smooth-profile

    cd /root/mesa && meson devenv -C b-wildcat \
        env WILDCAT_NATIVE=1 DISPLAY=:1 \
        /root/work/piglit/bin/wc-line-smooth-profile -auto -fbo

A fully covered row of 0.5 grey reads 127.  With the vendor-default line mode the
profile is a single 127 on the centre row; with the xorg.conf `AALineQuality=1`
value 0x8991 (module parameter `line_aa_quality=1`) it is 24/79/24 across three.

## wc-polygon-stipple.c — the stipple pattern test, and the FBO that caught a bug

Not in `wildcat_gl13.py`, for the same reason as the two below: adding a test to
the profile makes every earlier pass/fail count incomparable.

It exists because the profile's ONLY polygon-stipple coverage is
`spec@!opengl 1.0@gl-1.0-no-op-paths`, and that test sets all-ones and all-zeros
— two masks that are identical under every row order, bit order and anchor. It
cannot fail if the mask is mapped wrongly, and ABI 1.33 put a mask on the wire.

This one draws a real asymmetric 32x32 pattern over four tiles and checks GL's
window-coordinate rule, with all-ones/all-zeros as controls. Crucially it
**reports the map** — it lights one GL row and one GL column at a time and says
which came back — so a wrong mapping is named rather than merely detected.

⚠ **It earned its place on its first run.** ABI 1.33's row transform passed every
check `tests/probe/glwcstipple` could make and was still wrong: that probe
measures the scanout, the scanout is 1024x768, and **768 is a multiple of 32**,
which hides the difference between the real rule and two wrong ones. This test's
default drawable is **80x80** — not a multiple of 32, and under `-fbo` also
un-flipped — and it came back `GL row r lights row (r+16)`, where 16 is
`(768-80) mod 32`. See docs/10-fragment-pipeline.md section 10.12
section 4.

Build it on the blade the same way as the two below:

    cp wc-polygon-stipple.c /root/work/piglit/tests/general/
    # in tests/general/CMakeLists.gl.txt:
    piglit_add_executable (wc-polygon-stipple wc-polygon-stipple.c)
    cd /root/work/piglit && cmake . && make wc-polygon-stipple

    cd /root/mesa && meson devenv -C b-wildcat \
        env WILDCAT_NATIVE=1 DISPLAY=:1 WILDCAT_PSTIPPLE=1 \
        /root/work/piglit/bin/wc-polygon-stipple -auto -fbo

Run it BOTH ways: `WILDCAT_PSTIPPLE=0` is the reference arm and must also pass —
that is what says the test is right rather than the driver being self-consistent.

## wc-flat-color-quad.c — the single-buffered readback bisect

Not a conformance test, and deliberately not in `wildcat_gl13.py`.  It draws the
same full-viewport blue quad ten times over a white clear, varying ONE piece of
state per arm, and reports the centre pixel.  Two arms are controls: a clear-only
arm (a white clear MUST read white) and a plainest-possible per-vertex-coloured
quad.  The clear-only control is what collapsed a long chain of colour-path
hypotheses into one fact -- see
docs/12-buffers-and-presentation.md section 12.9.

    WC_DB=0|1   single- or double-buffered visual  (this is the axis that matters)
    WC_W/WC_H   framebuffer size, default piglit's 160x160

Build it the same way as `wc-line-smooth-profile`:

    cp wc-flat-color-quad.c /root/work/piglit/tests/general/
    # in tests/general/CMakeLists.gl.txt, beside line-smooth-coverage:
    piglit_add_executable (wc-flat-color-quad wc-flat-color-quad.c)
    cd /root/work/piglit && cmake . && make wc-flat-color-quad

    cd /root/mesa && meson devenv -C b-wildcat \
        env WILDCAT_NATIVE=1 DISPLAY=:1 WC_DB=0 \
        /root/work/piglit/bin/wc-flat-color-quad -auto

Today every arm reads black with `WC_DB=0` and every arm is correct with
`WC_DB=1`, at every size including full-screen.
