# wildcat_kms — Sun XVR-1200 / 3DLabs Wildcat 4 DRM/KMS driver

Out-of-tree Linux DRM/KMS driver for the Sun XVR-1200 (3DLabs Wildcat 4,
PCI `3d3d:07a2`) on sparc64. Builds the single module `wildcat_kms.ko`.

Report all XVR-1200 DRM/KMS driver issues in the [Sun issue tracker](https://github.com/bog-dan-ro/sun/issues).

Truecolor XRGB8888 KMS scanout, full hardware mode-set, DMA-ring scanout, a
hardware cursor, LM75 thermal + DDC/EDID, and Tomcat microcode upload. Reverse-
engineered from the Solaris/RHEL3 vendor drivers. This repo includes the
[register definitions](wildcat_regs.h) and the
[Cougar command definitions](wildcat_cougar_regs.h). The parent Wildcat
project's hardware chapters record the reverse-engineering evidence.

Truecolor exposes a 256-entry `GAMMA_LUT` and legacy `drmModeCrtcSetGamma`.
Each 16-bit channel is converted to the DAC's 10-bit lane; a NULL LUT bypasses
the table. The RGB332 fallback keeps its fixed palette and offers no gamma.

`WILDCAT_DPMS` is an atomic connector enum: 0 On, 1 Standby, 2 Suspend, 3 Off.
It retains the CRTC timing and framebuffer while selecting the hardware sync
enables and VTG blank bit. The DDX uses this property because DRM's standard
legacy DPMS property collapses all three non-On states into CRTC shutdown.

The framebuffer dimension cap is 4096x4096. Mode admission separately checks
the descriptor ladder and hidden/private 3D reservation against BAR0; the CPU
window ends at the programmed FB_INVALID base. Generator/readback checks pass
at 1920x1600 and 2304x1024. The test monitor does not advertise those modes.
Interlace remains rejected after a 1080i trial produced a blank picture despite
stable internal signatures. Stereo and composite sync are also rejected.

## Source layout

The module is split by concern; `wildcat_kms.h` ties the units together.

| file | contents |
|---|---|
| `wildcat_kms.h`     | shared internal header: `struct wildcat_device`, module-param & data externs, cross-file prototypes, the common include set. |
| `wildcat_regs.h`    | RE'd hardware register offsets, ROP/2D-engine helpers, CLUT/layout helpers (also used by the tools). |
| `wildcat_cougar_regs.h` | the Cougar register map (`CG_*`, verbatim from the vendor kernel's own `/proc` dump), the four command-stream bank windows and the `WC_CG_LOAD()` word formula, with ~45 build-time assertions pinning every bank word this tree emits. Included by `wildcat_regs.h` for the kernel and by `wildcat_3d_client.h` for userspace, and vendored into Mesa. |
| `wildcat_drm.h`     | userspace ABI (UAPI): `DRM_IOCTL_WILDCAT_GET_INFO` (read-only discovery) + `DRM_IOCTL_WILDCAT_2D` (hardware solid FILL / overlap-safe COPY on the active scanout; DRM_MASTER, whitelisted kernel-built packets, no raw FIFO words). |
| `wildcat_main.c`    | PCI probe/remove/shutdown, `drm_driver`, fops, the GET_INFO ioctl, module parameters, module glue. |
| `wildcat_modeset.c` | video PLL, GSR/CMC programming, the full hardware mode-set (`wc_modeset`, ported from Solaris 9 jfb). |
| `wildcat_display.c` | primary-plane scanout (XRGB8888 / RGB332 convert + flush), the simple display pipe, connector, framebuffer/mode_config. |
| `wildcat_dma.c`     | DMA engine + IRQ, the chained scanout ring, the image-write primitive, probe self-tests, DMA setup/teardown. |
| `wildcat_ucode.c`   | Tomcat microcode upload — pass-through (`ucode=1`) and full geometry (`ucode=2`) TCAT containers. |
| `wildcat_cursor.c`  | 32×32 hardware cursor sprite plane. |
| `wildcat_i2c.c`     | bit-banged I2C (thermal sensor + monitor DDC) and the LM75 hwmon channel. |

Notable module parameters (`int`; see `modinfo wildcat_kms.ko` for all):
`truecolor=1`, `dma=1`, `dma_scanout=1` (DMA ring), `dma_ring=1`,
`ucode=1` (0=none, 1=pass-through, 2=full geometry), `dmatest`, `dmabench`.

## tests/

Userspace helpers and diagnostics, compiled **on the target** (not part of the
module build):

| file | build (on target) | purpose |
|---|---|---|
| `wildcat_info.c`   | `gcc -I/usr/include/libdrm -o wildcat_info wildcat_info.c` | print device/firmware info via `DRM_IOCTL_WILDCAT_GET_INFO`. |
| `x11scancheck.c`   | `gcc -O2 -o x11scancheck x11scancheck.c -lX11` | scanout integrity: draw full-frame + glyph-sized updates, read IMAGE0 back over BAR0, PASS/FAIL. |
| `x11windowcheck.c` | `gcc -O2 -o x11windowcheck x11windowcheck.c -lX11` | compare a live X window's server pixels against the IMAGE0 aperture (non-destructive). |
| `x11typestress.c`  | `gcc -O2 -o x11typestress x11typestress.c -lXtst -lX11` | XTEST type/backspace storm — reproduces the glyph/erase path in a live xterm. |
| `glxtriangle.c`    | `gcc -o glxtriangle glxtriangle.c -lGL -lX11` | GLX OpenGL triangle — Mesa GL-over-X smoke test. |
| `eglgbmtriangle.c` | `gcc -o eglgbmtriangle eglgbmtriangle.c -lEGL -lGL -lgbm` | EGL + GBM headless OpenGL triangle (no X). |
| `wcmode.c`         | `gcc -I/usr/include/libdrm -o wcmode wcmode.c -ldrm` | raw KMS modeset test: dumb XRGB8888 buffer + SMPTE bars + SetCrtc. |
| `wcdisplay.c` | `gcc -O2 -Wall -Wextra -I/usr/include/libdrm -o wcdisplay wcdisplay.c -ldrm` | regression: atomic/legacy gamma, exact identity and inverse scanout signatures, malformed LUT rejection, persistence and all four DPMS states. X down; uses DRM and debugfs, no user BAR mapping. `large` and `wide` are explicit raster lab modes, outside the default regression. |
| `wc2dtest.c`       | `gcc -O2 -I/usr/include/libdrm -o wc2dtest wc2dtest.c -ldrm` | 2D-accel validator (DRM master): SetCrtc a scanout, drive `DRM_IOCTL_WILDCAT_2D` FILL/COPY, verify via BAR0 guard-pattern readback (fills, every copy direction, overlap, boundary, negative, ordering). 33/0 on hardware. |
| `wcreg.c`          | `gcc -o wcreg wcreg.c` | BAR1 register peek/poke/dump via sysfs `resource` mmap (LE↔BE swab). |
| `wcconfig.c`       | `gcc -o wcconfig wcconfig.c` | `fbconfig -prconf`-style report (FRU/config; mmaps BARs + `/dev/mem`, root). |
| `fbgrad.py`        | — (python3) | `/dev/fb0` gradient painter. |
| `regaudit.py`      | — (python3, dev host) | `make regaudit`: decode every Cougar bank-load word in `drm-wildcat/` and the Mesa driver through `wildcat_cougar_regs.h`, and classify each register DRIVEN-GL / DRIVEN-2D / BOOTSTRAP-ONLY / VALIDATOR-ONLY / TEST-ONLY / NEVER. Answers "what silicon do we still never touch?" without grepping hex. `--sites` dumps one line per decoded site, which is how a refactor proves it changed no command word. |

## Building the driver

### Cross-compile on the dev host (default)

Build against the **same** kernel tree the blade runs (`6.12.95-blade`):

```sh
make                            # -> wildcat_kms.ko (KDIR defaults to ../build-sparc64)
make deploy BLADE=root@<ip>     # cross-build + scp to blade:/root/wildcat/ (does NOT load)
```

### Native build on the target (blade)

Copy the driver sources (`wildcat_*.c`, `wildcat_*.h`, `Makefile`) into
`/root/wildcat/kmsbuild/` on the blade and build against the running kernel:

```sh
cd /root/wildcat/kmsbuild
make -C /lib/modules/$(uname -r)/build M=$PWD modules   # -> /root/wildcat/kmsbuild/wildcat_kms.ko
```

Caveat on the current blade kernel tree: its host tools (`fixdep`, `modpost`, …)
are cross-built **x86** ELF, so a native `make modules` fails with *"Exec format
error"*. Fix once by removing them so they rebuild native:

```sh
find /lib/modules/$(uname -r)/build/scripts -type f -perm -u+x \
  -exec sh -c 'file "$1" | grep -q "ELF.*x86" && rm -f "$1"' _ {} \;
```
Do **not** run `make modules_prepare` on this tree — it infinite-recurses.

## Deploying to the target

The target is a Debian sparc64 machine. `BLADE` in the Makefile still defaults to
the old address, so pass it explicitly:

    make BLADE=root@<target> test-deploy     # tests/*.c  -> /root/wildcat, built there
    make BLADE=root@<target> probe-deploy    # tests/probe/*.c, likewise
    make BLADE=root@<target> gate-deploy     # tests/probe/*.sh -> probe/ and bench/

All three compile on the target, so it needs a toolchain and the headers the probes
link against: `libdrm-dev libgbm-dev libegl-dev libxrandr-dev mesa-common-dev`
alongside `build-essential`. The driver's own interface headers come from the
`xvr-1200-drm-dev` package, in `/usr/include/xvr-1200/`.

⚠ `test-deploy` and `probe-deploy` still copy their own `wildcat_drm.h` and friends
to `/root/wildcat/`. Mesa and the Xorg driver stopped vendoring those in favour of
the kernel package's copy; the harness is the last place that has not, and it can
drift from the kernel exactly the way they did.

### Before profiling or measuring, take the display server down

With no X running, the direct-DRM tests (`wc3dscene`, the `wc3d*` family) own the
scanout and **what they render lands on the screen**. That is not cosmetic: a GL
client left on a display manager's greeter display renders on the software
rasterizer, shows nothing, and still reports the hardware renderer string — so the
profile looks plausible and measures the wrong thing entirely. Seeing the frame is
the cheapest guard against measuring softpipe. `glwcscene` is the matched GL arm and
wants its own server on a private display, never the greeter's.

Profiling also needs the detached debug symbols installed: the driver is linked into
the gallium megadriver with hidden visibility, so the shipped library carries none of
its symbols. See `docs/15-testing-and-instruments.md` section 15.12.

## Loading

`wildcat_kms` is never installed under `/lib/modules` and has no
`MODULE_DEVICE_TABLE`, so it never autoloads. Load it by hand:

```sh
insmod /root/wildcat/wildcat_kms.ko      # defaults: truecolor, DMA ring, ucode=1
```

The console and Xorg (`modesetting` DDX) then come up on `/dev/dri/card0`.

Live `rmmod wildcat_kms` followed by `insmod` is supported on the Blade's
patched `6.12.98-blade` kernel, including the default fbdev/fbcon console. The
reload crash was a sparc64 module-memory bug, not a wildcat fbdev teardown bug;
the permanent kernel fix completed 107 clean validation cycles, including 17
with this driver and default fbdev. The parent project's *Probe, initialisation,
reset and safety* chapter, section 3.13, records the allocator fix and validation.

Older unpatched 6.12 kernels can still corrupt module memory during repeated
load/unload cycles and retain the historical one-load-per-boot restriction.
`nofbdev=1` remains available when `/dev/fb0` and the monitor console are not
wanted, but it is no longer a reload workaround on the fixed kernel.

## Firmware

Tomcat microcode is Sun's property (**not redistributable**). Place the blobs
under `/lib/firmware/wildcat/`:

- `jfb_pt.ucode` — pass-through (`ucode=1`; enables 2D-over-DMA scanout).
- `jfb.ucode`    — full geometry container (`ucode=2`).

Both soft-fail if absent — the 2D console still works without them.

## Opt-in recovery after a DMA wedge

On the measured single-pipe XVR-1200, `auto_recover=1` enables a full Solaris
board reinitialization after a responsive-aperture DMA timeout. It requires a
kernel exporting `SPARC64_HAVE_GUARDED_MMIO`. Recovery reloads firmware, restores
KMS and the hardware cursor, discards failed DMA work, and invalidates pre-reset
fences. It waits for GPU resource owners to release or close before resetting.
The operation that encountered the wedge returns an error; applications must
recreate their work. Default is off, and poisoned-aperture wedges still require
reboot recovery. See [recovery experiments](tests/recovery/README.md).

### Opt-in dual head (ABI 1.113)

`dual_head=1` selects two independent KMS heads, one Cougar per head. The
parameter defaults to zero. Use the normal development module parameters plus
`dual_head=1`; do not combine it with `auto_recover=1` (module insertion is
refused before PCI binding). Each head's descriptor ladder must fit 64 MiB.

Dual head supports **2D scanout only**. Use a software-rendered Wayland DRM
compositor, or Xorg's `modesetting` driver with `Option "AccelMethod" "none"`.
The `wildcat` Xorg DDX requires the single-head private engine API and refuses
this topology with a configuration message. `GET_INFO.features2` reports
`DRM_WILDCAT_FEATURE2_DUAL_HEAD`; consumers should use this bit to recognize the
topology. Native GL on two heads requires separate driver work.

Dumb buffers, PRIME, framebuffer damage, gamma, all four `WILDCAT_DPMS` states
and a hardware cursor are available per head. Vblank and flip events are paced
by separate software timers at each mode's refresh rate; these events do not
promise hardware synchronization or tear-free uploads. Private ioctls other
than GET_INFO and the two RAM GEM operations return `EOPNOTSUPP` on primary,
render and compat fds, even when their arguments are malformed.

`wcdual` requires both monitors connected and no display server. It checks
independent measured pixel clocks and per-Cougar MISR references, private ioctl
rejection, mode admission, upload isolation, gamma, DPMS, cursor isolation and
per-head event pacing. Its only hardware diagnostics are the read-only,
guarded and serialized `wildcat_heads` debugfs file. Always check RAM-only
`wildcat_health` first; never access hardware diagnostics after a wedge.

`tests/probe/dualrun.sh` runs the controlled trial under the benchmark lock and
restores dual head off on every healthy exit. The full development gate adds
this arm before its single-head workloads, while the TV is awake. Both monitors must stay connected.

Atomic changes to a primary plane's source viewport repaint the new view even
when the framebuffer and damage blob are unchanged. Mode changes wait for both
Cougars to finish under the producer locks, using guarded status reads. Uploads
resume after the mode is successfully installed; ordinary plane updates defer
to the mode-enable upload while descriptors are being changed.
