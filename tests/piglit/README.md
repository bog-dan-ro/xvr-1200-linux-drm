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
