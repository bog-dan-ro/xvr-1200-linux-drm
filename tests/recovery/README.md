# Guarded XVR-1200 recovery experiments

These helpers are excluded from the ordinary regression suite. They deliberately
alter hardware state and need an idle Blade, serial access, and reboot recovery.
Build against the running kernel, which must export the SPARC64 guarded MMIO API:

```sh
make -C ../../../linux-6.12.111 O=../build-6.12.111-smp-blade \
  ARCH=sparc CROSS_COMPILE=sparc64-linux-gnu- LOCALVERSION= \
  M="$PWD" modules
```

Copy modules only to `/root/wildcat/`. Do not install them in `/lib/modules`.

* `wildcat_reinit_probe`: load with both PCI functions unbound and the board
  healthy. It saves the measured memory/PLL and two Cougar DDR configurations.
  Writing `1` to its `parameters/trigger`, still with both functions unbound,
  replays the complete vendor initialization. Success does not prove DMA or
  firmware execution; validate both with KMS and pixel tests. It shares the
  exact `wildcat_reinit.h` sequence with the driver.
* `tomatillo_reset_probe`: `trigger=1` pulses the measured PBM control bit 8
  for 10 ms, requiring both functions unbound and the config breadcrumb `5b`.
  The canary survives: this is not established as PCI RST#. The explicit
  `lab_bound=1` exception was used only with idle, manually loaded, nofbdev
  Wildcat KMS to reproduce a hardware DMA wedge for the recovery experiment.
* `wildcat_guarded_bar_probe`: guarded reads of known apertures; see its source
  for its parameters. A successful read does not prove subsequent writes safe.
* `wc_recovery_hold.c`: userspace texture owner used to verify that recovery
  returns `-EBUSY` while a client owns GPU resources and retries on close.
  Its source gives the on-Blade build command. It drops DRM master so a second
  test client can set up scanout; press Enter to close the allocation owner.

## Driver recovery

`auto_recover=1` captures healthy state at probe and queues a recovery worker
when the engine wedges. Default is off. Only the measured 1044 header, two
Cougars and single-pipe memory/PLL configuration are accepted. Kernels without
`SPARC64_HAVE_GUARDED_MMIO` cannot enable it.

The worker first requires clients to release textures, render targets, scanout
leases and persistent 3D ownership. It probes Python/Cougar through guarded
reads before destructive writes, disables bus mastering, runs vendor clocks
and machine startup, discards the old DMA chain, reloads firmware, restores
KMS/cursor, and primes geometry/2D state. Pre-reset nonzero fences return `-EIO`;
sequence allocation remains monotonic. Release/close paths retry a deferred
recovery. A failed attempt stays wedged; there is no endless reset loop.

`wildcat_recover` reports attempt/success/result counters. Setting the existing
`unwedge=1` lab knob makes a read queue this same worker; it no longer clears
only the software latch. Wedged/recovering reads suppress the register report.

Hardware evidence is in `findings/PCI_recovery.md` sections 6.8 onward and
`findings/phase8_go_wild/raw/reinit_probe_2026-10-02/` in the parent repository.
Responsive DMA-timeout recovery passed; poisoned-aperture recovery and seamless
preservation of live application GPU resources are not established.

## Release validation, 2026-10-02

Candidate build ID `b8523c847bd2ce2ad77eb3299203b47484fdb60b` passed the full
`pci-recovery-v4-20261002` gate on `6.12.111-smp-blade`, with `auto_recover=1`
and the ordinary `nofbdev=0` configuration. Native regression was 33/33, Mesa
13/13, multitexture 7/7; Wayland, fullscreen/windowed B.QS games, MISR,
GL pixel and resource-lifecycle gates passed. Native Piglit `wildcat_gl13.py`
finished 2089 pass, 161 skip, zero fail/crash/timeout/warn, total 2250.
The operator's native ImGui stock reproducer also completed 600 frames at
54.1 fps after a clean boot. This validates ordinary rendering with the
guards; it does not establish poisoned-aperture recovery.
