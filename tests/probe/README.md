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

### ⚠ `wc3ddepth.c` is a different case — an OPEN REGRESSION, not unimplemented

It is here because it fails **and** because it is destructive, not because the
feature is missing. Two separate facts, both established 2026-07-31:

1. **It fails.** `DRAW` is rejected with `EINVAL` before reaching the engine
   (`rc=3`). Reproduced identically at `bf07541` "Add blend and alpha-test
   fragment state" (ABI 1.6) and on ABI 1.7, on a clean boot — so it is
   pre-existing and was **not** caused by the texture work. It passed when the
   depth milestone was completed, so something between then and `bf07541`
   broke it. **This is worth chasing.**
2. **It corrupts display state.** After it runs, every pixel-comparing test
   fails (`wc2dtest` 11/22, `wc3dtest` 10/2) and **a module reload does not
   recover it** — only a reboot does. So it cannot share a session with the
   gate at all, which is why it is not merely marked XFAIL.

Run it alone, then reboot:

```sh
/root/wildcat/tests/run-suite.sh depth
reboot
```

| Probe | Needs | What it is for |
|---|---|---|
| `wc3ddepth.c` | display target params | **open regression**, see above; destructive |
| `x11scancheck.c` | a live X server | X11 scanout integrity vs the IMAGE0 aperture |
| `x11windowcheck.c` | a live X server + xterm | compare a window's server-side pixels with IMAGE0 |
| `x11typestress.c` | a live X server + xterm | XTEST type/backspace storm; catches stale glyphs |
| `glnativetriangle.c` | Mesa + native Gallium driver | real GL through the native path |
| `eglgbmtriangle.c` | Mesa + EGL/GBM | EGL window surface (blocked: GBM is broken big-endian) |
| `eglgbmswap.c` | Mesa + EGL/GBM | EGL double-buffer swap gate |
| `glxtriangle.c` | Xorg + GLX | GLX path (no GLX under Xorg yet — submission is master-only) |

**Promotion rule:** the day a probe passes on hardware, move its source back to
`tests/`, add it to `ON_TARGET_TESTS` in the Makefile and to a regression group
in `run-suite.sh`, and say so in the commit message. That is the only way in.
