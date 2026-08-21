# piglit material for the Wildcat conformance profile

The piglit tree itself lives on the blade at `/root/work/piglit` (upstream
`https://gitlab.freedesktop.org/mesa/piglit.git`).  What is kept here is the
part that is ours, because none of it is upstream and all of it has been lost
or nearly lost once:

| file | what it is |
|---|---|
| `wildcat_gl13.py` | the curated GL 1.0-1.3 profile -- the conformance criterion. Copy it to `<piglit>/tests/wildcat_gl13.py`; it is *untracked* there, so a `git clean -xdf` in that tree deletes it |
| `piglit-local.diff` | local fixes to piglit's own sources, see below. Re-apply after any rebase of the piglit tree |
| `piglitrun.sh` | the on-blade runner (`piglitrun.sh <profile> <result-name>`) |
| `piglit_triage.py` | groups a result set's failures by cause |
| `*.txt` | iteration subsets: small named test lists for fast loops |

## piglit-local.diff -- three fixes to piglit, not to the driver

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

These are piglit bugs on a big-endian GL 1.3 host, not driver bugs.  Keep them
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
coverage" (findings/profile/line_aa_quality_2026-08-21.md).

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

## wc-flat-color-quad.c — the single-buffered readback bisect

Not a conformance test, and deliberately not in `wildcat_gl13.py`.  It draws the
same full-viewport blue quad ten times over a white clear, varying ONE piece of
state per arm, and reports the centre pixel.  Two arms are controls: a clear-only
arm (a white clear MUST read white) and a plainest-possible per-vertex-coloured
quad.  The clear-only control is what collapsed a long chain of colour-path
hypotheses into one fact -- see
`findings/profile/single_buffered_readback_2026-08-21.md`.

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
