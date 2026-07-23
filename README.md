# wildcat_kms — Sun XVR-1200 / 3DLabs Wildcat 4 DRM/KMS driver

Out-of-tree Linux DRM/KMS driver for the Sun XVR-1200 (3DLabs Wildcat 4,
PCI `3d3d:07a2`) on sparc64. Builds the single module `wildcat_kms.ko`.

Truecolor XRGB8888 KMS scanout, full hardware mode-set, DMA-ring scanout, a
hardware cursor, LM75 thermal + DDC/EDID, and Tomcat microcode upload. Reverse-
engineered from the Solaris/RHEL3 vendor drivers — see `../findings/` for the
RE trail.

## Source layout

The module is split by concern; `wildcat_kms.h` ties the units together.

| file | contents |
|---|---|
| `wildcat_kms.h`     | shared internal header: `struct wildcat_device`, module-param & data externs, cross-file prototypes, the common include set. |
| `wildcat_regs.h`    | RE'd hardware register offsets, ROP/2D-engine helpers, CLUT/layout helpers (also used by the tools). |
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
| `wc2dtest.c`       | `gcc -O2 -I/usr/include/libdrm -o wc2dtest wc2dtest.c -ldrm` | 2D-accel validator (DRM master): SetCrtc a scanout, drive `DRM_IOCTL_WILDCAT_2D` FILL/COPY, verify via BAR0 guard-pattern readback (fills, every copy direction, overlap, boundary, negative, ordering). 33/0 on hardware. |
| `wcreg.c`          | `gcc -o wcreg wcreg.c` | BAR1 register peek/poke/dump via sysfs `resource` mmap (LE↔BE swab). |
| `wcconfig.c`       | `gcc -o wcconfig wcconfig.c` | `fbconfig -prconf`-style report (FRU/config; mmaps BARs + `/dev/mem`, root). |
| `fbgrad.py`        | — (python3) | `/dev/fb0` gradient painter. |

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

## Loading

`wildcat_kms` is never installed under `/lib/modules` and has no
`MODULE_DEVICE_TABLE`, so it never autoloads. Load it by hand:

```sh
insmod /root/wildcat/wildcat_kms.ko      # defaults: truecolor, DMA ring, ucode=1
```

The console and Xorg (`modesetting` DDX) then come up on `/dev/dri/card0`.

> ⚠️ **Reboot between loads — unless you use `nofbdev=1`.** With the default
> fbdev console, a live `rmmod` + `insmod` oopses the machine in the driver-core
> `bus_for_each_dev → driver_bound → klist_add_tail` walk (a use-after-free of a
> recycled `device_private`). Root cause: the **fbdev/fbcon console handover** —
> each load takes the VT console over to `wildcatdrmfb` and each unload hands it
> back, and repeating that corrupts driver-core device state on this kernel. So
> either reboot between loads, **or** load with `nofbdev=1` for the dev loop:
>
> ```sh
> insmod /root/wildcat/wildcat_kms.ko nofbdev=1   # no /dev/fb0, no monitor console
> ```
>
> `nofbdev=1` skips fbdev entirely (no `/dev/fb0`, no framebuffer console) and
> makes reloads *far* more likely to succeed, but it is **not** guaranteed clean:
> a plain `nofbdev=1` insmod/rmmod loop can still hit the driver-core
> `klist_add_tail`/`device_private` recycle oops within a few cycles (2026-07-23
> retest — see `findings/phase6_kernel/phase6_reload_race.md` "Correction
> 2026-07-23"). The safe rule remains **one `insmod` per boot**; use `nofbdev=1`
> for quicker dev iteration, but reboot if a reload misbehaves. Drop it (and
> reboot between loads) when you need `/dev/fb0` or the monitor console.
> The crash is a kernel-side fbcon/console-handover fragility that this driver
> only triggers — see `findings/phase6_kernel/phase6_reload_race.md`.

## Firmware

Tomcat microcode is Sun's property (**not redistributable**). Place the blobs
under `/lib/firmware/wildcat/`:

- `jfb_pt.ucode` — pass-through (`ucode=1`; enables 2D-over-DMA scanout).
- `jfb.ucode`    — full geometry container (`ucode=2`).

Both soft-fail if absent — the 2D console still works without them.
