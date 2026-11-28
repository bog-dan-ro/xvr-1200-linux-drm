# Out-of-tree build for the wildcat DRM/KMS driver (wildcat_kms.ko).
#
# Cross-compiled on the dev host against the same kernel tree the blade runs.
# Deploy copies the module to /root/wildcat/ on the blade —
# NEVER into /lib/modules, so it can only be loaded manually.  See README.md
# for the source-file layout and the on-target build.

ifneq ($(KERNELRELEASE),)
# wildcat_kms.ko = DRM/KMS driver for the Sun XVR-1200 (3DLabs Wildcat 4).
# Needs CONFIG_DRM* in the kernel.  Composite module — one object per concern.
#
# The blade's kernel is built CONFIG_DEBUG_INFO_NONE=y, so nothing in it carries
# DWARF and perf can only name module functions from kallsyms — no lines, no
# inlines.  Build just this module with -g: it costs nothing at run time (the
# loader does not map .debug_*) and it is what makes a profile attributable.
ccflags-y += -g
obj-m := wildcat_kms.o
wildcat_kms-y := wildcat_main.o wildcat_i2c.o wildcat_modeset.o \
		 wildcat_display.o wildcat_dma.o wildcat_ucode.o \
		 wildcat_cursor.o wildcat_3d.o wildcat_gem.o wildcat_recovery.o \
		 wildcat_two_pipe.o
else

# Cross-build for the blade by default.  ARCH/CROSS_COMPILE are set ONLY when
# building against that tree: a native build -- DKMS on the target, or any
# KDIR= pointing at the running kernel -- must not inherit a sparc64 cross
# toolchain that either is not installed or is not what the kernel was built
# with.  `make KDIR=/lib/modules/$(uname -r)/build` therefore just works.
# Cross-build objdir.  Overridable:
#
#   make DEV_KDIR=$(HOME)/work/blade/wildcat/xvr-1200/build-<release>
#
# The default is an objdir configured as the kernel that boots on the blade
# (6.12.115-smp-blade since 2026-11-06), so `make deploy` produces a module the
# blade loads.  The objdir's release string is stamped into every module and a
# mismatch is refused outright:
#
#   wildcat_kms: version magic '6.12.101-blade SMP mod_unload '
#                should be '6.12.101-smp-blade SMP mod_unload '
#
# When the blade boots a new kernel, build a matching objdir like this and
# point the default at it:
#
#   cp <blade>:/boot/config-<release> <objdir>/.config
#   make -C linux-<version> O=<objdir> ARCH=sparc CROSS_COMPILE=sparc64-linux-gnu- \
#        LOCALVERSION= olddefconfig modules_prepare
#   scp <blade>:/usr/src/linux-headers-<release>/Module.symvers <objdir>/
#
# linux-<version> must carry the Blade patches the booting kernel was built
# with (the guarded MMIO API among them); modpost reports any missing export.
#
# Building on the blade itself against its own headers works too and needs no
# objdir at all -- see the KDIR note below.
#
# This went unnoticed for weeks because the vermagic is compiled into a hidden
# .module-common.o in THIS directory and incremental builds reuse it, so modules
# kept loading with a stamp the tree no longer produced.  The first `make clean`
# exposed it.  Check the artefact, not the build:
#
#   strings wildcat_kms.ko | grep ^vermagic=
#
DEV_KDIR      ?= $(HOME)/work/blade/wildcat/xvr-1200/build-6.12.115-smp-blade
KDIR          ?= $(DEV_KDIR)
ifeq ($(KDIR),$(DEV_KDIR))
ARCH          ?= sparc
CROSS_COMPILE ?= sparc64-linux-gnu-
# SET (to empty), not left unset, and passed to the kernel's make rather than
# exported: scripts/setlocalversion appends the scm suffix when LOCALVERSION is
# unset, and linux-6.12.101 carries the execmem fix uncommitted, so the release
# would become ...-dirty and the module refused for the same reason as above.
# Nothing else in this Makefile, and nothing DKMS or debian/rules runs, sees it.
KBUILD_LOCALVER := LOCALVERSION=
endif
# Pass ARCH/CROSS_COMPILE only when they have a value.  Handing the kernel
# `ARCH=` explicitly is not the same as leaving it unset: it beats the kernel
# Makefile's `ARCH ?= $(SUBARCH)` and the build dies on `arch//Makefile: No
# such file or directory`, which is what a native `make KDIR=/lib/modules/
# $(uname -r)/build` on the blade used to do.
KBUILD_ARCH   := $(if $(ARCH),ARCH=$(ARCH))
KBUILD_CROSS  := $(if $(CROSS_COMPILE),CROSS_COMPILE=$(CROSS_COMPILE))
# The blade takes its address by DHCP, so this drifts.  It was root@192.168.0.195
# and answered nothing for long enough that `make deploy`/`gate-deploy` had to be
# given BLADE= by hand every time.  Override it rather than working around it.
BLADE         ?= root@192.168.0.25
SSH_OPTS      ?= -i $(HOME)/.ssh/claude_netblade -o IdentitiesOnly=yes -o PKCS11Provider=none -o BatchMode=yes
HOSTCC        ?= cc
HOSTCFLAGS    ?= -O2 -std=gnu11 -Wall -Wextra -Werror
ORACLE_BIN    := tests/wc3d_bootstrap_dump
CLIENT_ORACLE := tests/check_wc3d_client
SCANOUT_ORACLE := tests/check_wc_scanout
MSAA_ORACLE   := tests/check_wc3d_msaa
ACCUM_ORACLE  := tests/check_wc3d_accum
PLL_ORACLE    := tests/check_wc_pll
FASTCLR_ORACLE := tests/check_wc3d_fastclear
ZSW_ORACLE    := tests/check_wc3d_zs_write
BAR_ORACLE    := tests/check_wc_bar_guard
# The Mesa Gallium driver carries byte-identical copies of the client emitter
# and of the Cougar register map it includes.
MESA_CLIENT   := ../mesa/src/gallium/drivers/wildcat/wildcat_3d_client.h
MESA_COUGAR   := ../mesa/src/gallium/drivers/wildcat/wildcat_cougar_regs.h
# wildcat_drm.h is vendored TWICE in the Mesa tree: the driver's own copy and
# the one everything actually #includes, "drm-uapi/wildcat_drm.h".  Nothing
# checked either, and the second has already sat an ABI revision behind the
# kernel for exactly that reason -- 00_COMMON.md section 7 names it.  Both are
# cmp'd below now.
MESA_UAPI     := ../mesa/include/drm-uapi/wildcat_drm.h
MESA_DRM      := ../mesa/src/gallium/drivers/wildcat/wildcat_drm.h

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) $(KBUILD_ARCH) $(KBUILD_CROSS) $(KBUILD_LOCALVER) modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) $(KBUILD_ARCH) $(KBUILD_CROSS) $(KBUILD_LOCALVER) clean
	$(RM) $(ORACLE_BIN) $(CLIENT_ORACLE) $(SCANOUT_ORACLE) $(MSAA_ORACLE) \
		$(ACCUM_ORACLE) $(PLL_ORACLE) $(FASTCLR_ORACLE) $(ZSW_ORACLE) $(BAR_ORACLE)

$(ORACLE_BIN): tests/wc3d_bootstrap_dump.c wildcat_3d_bootstrap.h wildcat_cougar_regs.h
	$(HOSTCC) $(HOSTCFLAGS) -I. -o $@ $<

$(CLIENT_ORACLE): tests/check_wc3d_client.c wildcat_3d_client.h \
		 wildcat_cougar_regs.h
	$(HOSTCC) $(HOSTCFLAGS) -I. -o $@ $<

$(SCANOUT_ORACLE): tests/check_wc_scanout.c wildcat_scanout.h
	$(HOSTCC) $(HOSTCFLAGS) -I. -o $@ $<

$(MSAA_ORACLE): tests/check_wc3d_msaa.c wildcat_3d_bootstrap.h wildcat_cougar_regs.h
	$(HOSTCC) $(HOSTCFLAGS) -I. -o $@ $<

$(ACCUM_ORACLE): tests/check_wc3d_accum.c wildcat_3d_bootstrap.h wildcat_cougar_regs.h
	$(HOSTCC) $(HOSTCFLAGS) -I. -o $@ $<

$(PLL_ORACLE): tests/check_wc_pll.c wildcat_pll.h
	$(HOSTCC) $(HOSTCFLAGS) -I. -o $@ $<

$(FASTCLR_ORACLE): tests/check_wc3d_fastclear.c wildcat_3d_bootstrap.h wildcat_cougar_regs.h
	$(HOSTCC) $(HOSTCFLAGS) -I. -o $@ $<

$(ZSW_ORACLE): tests/check_wc3d_zs_write.c wildcat_zs_write.h \
	      wildcat_3d_bootstrap.h wildcat_cougar_regs.h
	$(HOSTCC) $(HOSTCFLAGS) -I. -o $@ $<

# The kernel-prefix oracle, client-emitter oracle, pure scanout-position oracle,
# and a check that none of Mesa's FOUR vendored copies -- the client emitter,
# the Cougar register map and the two copies of the ABI header -- has drifted.
oracle: $(ORACLE_BIN) $(CLIENT_ORACLE) $(SCANOUT_ORACLE) $(MSAA_ORACLE) \
	$(ACCUM_ORACLE) $(PLL_ORACLE) $(FASTCLR_ORACLE) $(ZSW_ORACLE)
	python3 tests/check_wc3d_bootstrap.py ./$(ORACLE_BIN)
	./$(CLIENT_ORACLE)
	./$(SCANOUT_ORACLE)
	./$(MSAA_ORACLE)
	./$(ACCUM_ORACLE)
	./$(PLL_ORACLE)
	./$(FASTCLR_ORACLE)
	./$(ZSW_ORACLE)
	@if [ -f $(MESA_CLIENT) ]; then \
		cmp wildcat_3d_client.h $(MESA_CLIENT) && \
		echo "PASS: Mesa's vendored client emitter matches"; \
	else \
		echo "SKIP: $(MESA_CLIENT) is absent"; \
	fi
	@if [ -f $(MESA_COUGAR) ]; then \
		cmp wildcat_cougar_regs.h $(MESA_COUGAR) && \
		echo "PASS: Mesa's vendored Cougar register map matches"; \
	else \
		echo "SKIP: $(MESA_COUGAR) is absent"; \
	fi
	@if [ -f $(MESA_UAPI) ]; then \
		cmp wildcat_drm.h $(MESA_UAPI) && \
		echo "PASS: Mesa's drm-uapi/wildcat_drm.h matches"; \
	else \
		echo "SKIP: $(MESA_UAPI) is absent"; \
	fi
	@if [ -f $(MESA_DRM) ]; then \
		cmp wildcat_drm.h $(MESA_DRM) && \
		echo "PASS: Mesa's driver copy of wildcat_drm.h matches"; \
	else \
		echo "SKIP: $(MESA_DRM) is absent"; \
	fi
	$(MAKE) regaudit-check

# Which Cougar registers does anything in this tree actually drive?
#
# regaudit.py parses wildcat_cougar_regs.h for the map and the bank formula, then
# decodes every bank-load word in drm-wildcat/ and the Mesa driver -- raw
# literals and WC_CG_LOAD() expressions alike -- and classifies each register
# DRIVEN-GL / DRIVEN-2D / BOOTSTRAP-ONLY / VALIDATOR-ONLY / TEST-ONLY / NEVER.
# `make regaudit` prints the whole report; regaudit-check is the gate form: it
# fails if a word in the 0x61-0x64 range does not decode, which is what catches
# a mistyped register name or a bank/offset pair that fell outside its window.
regaudit:
	python3 tests/regaudit.py

regaudit-check:
	@python3 tests/regaudit.py > /dev/null && 		echo "PASS: every Cougar bank word in the tree decodes"

.PHONY: regaudit regaudit-check

# Gate the command streams the Mesa Gallium driver emits.  DUMP is the output of
#   WILDCAT_NATIVE=1 WILDCAT_NO_SUBMIT=1 WILDCAT_DUMP_STREAM=1 \
#       wildcat-triangle-probe /dev/dri/card0 modeset [fragment]
# captured on the blade.  That run reaches no engine, so it is always safe.
mesa-stream-check:
	@test -n "$(DUMP)" || { echo "usage: make mesa-stream-check DUMP=<file>"; exit 2; }
	python3 tests/check_mesa_draw_stream.py $(DUMP)

# Capture BOTH arms from the blade and check them, in one command.
#
# This exists because the manual form above is why the gate rotted: capturing a
# dump by hand is a step nobody takes, so the checker drifted three ABI
# revisions behind the driver and reported 14 failures against a correct one for
# weeks.  The probe reaches no engine under WILDCAT_NO_SUBMIT, so this is safe
# with X up or down and needs no DRM master.
MESA_DUMP_DIR ?= /tmp
mesa-stream-gate:
	@set -e; 	for arm in "" fragment; do 		echo "### stream gate arm: $${arm:-default}"; 		ssh $(SSH_OPTS) $(BLADE) "cd /root/mesa && meson devenv -C b-wildcat 			env WILDCAT_NATIVE=1 WILDCAT_NO_SUBMIT=1 WILDCAT_DUMP_STREAM=1 			/root/mesa/b-wildcat/src/gallium/targets/dri/wildcat-triangle-probe 			/dev/dri/card0 modeset $$arm" > $(MESA_DUMP_DIR)/wcstream$${arm}.txt 2>&1; 		python3 tests/check_mesa_draw_stream.py $(MESA_DUMP_DIR)/wcstream$${arm}.txt; 	done

.PHONY: mesa-stream-check mesa-stream-gate

# ---- test framework -----------------------------------------------------
#
# ONLY PROVEN TESTS LIVE HERE.  These are the regression gate: everything a
# `make test` runs has passed on hardware and is expected to keep passing.
# Bring-up scratchpads for unimplemented functionality live in tests/probe/
# and are deliberately NOT wired into make -- see tests/probe/README.md.  Run
# them by hand on the blade with `/root/wildcat/tests/run-suite.sh probe`.
#
#   make test-host   dev-host only: command-stream oracles, no hardware
#   make test-drm    on the blade: kernel ABI + engine (2D, 3D submit, texture)
#   make test-fb     on the blade: /dev/fb0 console path
#   make test-depth  on the blade: slower depth-test + post-3D 2D gate
#   make test        test-host + test-drm + test-fb  -- the re-runnable gate
#
# The on-target groups SKIP cleanly when the module is not loaded.
# test-deploy pushes and natively rebuilds the test binaries on the blade
# (they link libdrm, so they are built there rather than cross-compiled).
#
# run-suite.sh also carries an XFAIL list, so a regression test that becomes
# known-broken stays visible instead of being deleted: it reports XFAIL when it
# fails and XPASS -- which fails the gate -- if it starts passing again.  The
# list is empty today.

ON_TARGET_TESTS := wildcat_info wcrendernode wcrendertarget wcrendersubmit wcpresentcopy wctexcopy wcsnapwide wcsnapdamage wc2dtest wc2dupload wc3dtest wc3dfog wc3dtex wc3dtexsub wc3ddepth \
		   wc3dstipple wc3dlogicop wc3dstencil wc3dngon wc3dspec wc3dlights \
		   wcauth wcreadback wcx11policy \
		   wcswapmisr wcvblank wcdisplay wcdual wc3dscene wc3dbatch
# Needs EGL/GBM/GL, so it cannot join the plain loop below.  The group includes
# the real EGL window double-buffer gate and the ABI 1.36 staged FBO gate;
# every member runs inside the Mesa devenv with explicit native mode.
GL_TESTS        := eglgbmswap glnativeblend glnativefbo
GL_TEST_LIBS    := -ldrm -lgbm -lEGL -lGL -lm
# GLX benchmarks: full-screen double-buffered GL clients that report a frame
# rate rather than pass/fail, so they are MEASURED by gaterun.sh (beside
# glwcscene and Quake III) and are deliberately not in run-suite.sh's tiers.
# Plain GLX + Xlib, so they need neither libdrm nor GBM.
GLX_BENCHES     := matrix_square_rotating planet_asteroid_belt_bench glwcpace
GLX_BENCH_LIBS  := -lGL -lX11 -lXrandr -lm
# Wayland EGL clients.  Their xdg-shell glue is wayland-scanner output, so it is
# generated on the target at deploy time rather than committed; the protocol XML
# comes from wayland-protocols.  gaterun.sh runs these under a compositor with X
# down, so they are not part of run-suite.sh's tiers either.
WAYLAND_TESTS   := wcwaylandgl
TEST_SRCS       := $(addprefix tests/,$(addsuffix .c,$(ON_TARGET_TESTS) $(GL_TESTS) $(GLX_BENCHES) $(WAYLAND_TESTS)))
TEST_HDRS       := wildcat_bar_guard.h wildcat_drm.h wildcat_3d_client.h wildcat_3d_bootstrap.h \
		   wildcat_cougar_regs.h

$(BAR_ORACLE): tests/check_wc_bar_guard.c wildcat_bar_guard.h
	$(HOSTCC) $(HOSTCFLAGS) -I. -o $@ $<

test-host: oracle $(BAR_ORACLE)
	./$(BAR_ORACLE)
	python3 tests/check_geomprobe_guard.py

test-deploy:
	ssh $(SSH_OPTS) $(BLADE) 'mkdir -p /root/wildcat/tests'
	scp $(SSH_OPTS) $(TEST_SRCS) tests/run-suite.sh tests/fbgrad.py \
		$(BLADE):/root/wildcat/tests/
	scp $(SSH_OPTS) $(TEST_HDRS) $(BLADE):/root/wildcat/
	ssh $(SSH_OPTS) $(BLADE) 'cd /root/wildcat && chmod +x tests/run-suite.sh && \
		for t in $(ON_TARGET_TESTS); do \
			gcc -O2 -Wall -Wno-unused-const-variable \
			    -I/usr/include/libdrm -o $$t tests/$$t.c -ldrm -lpthread -lm || exit 1; \
		done && \
		for t in $(GL_TESTS); do \
			gcc -O2 -Wall -Wextra -I/usr/include/libdrm -o $$t tests/$$t.c \
			    $(GL_TEST_LIBS) || exit 1; \
		done && \
		for t in $(GLX_BENCHES); do \
			gcc -O2 -Wall -Wextra -std=c99 -o $$t tests/$$t.c \
			    $(GLX_BENCH_LIBS) || exit 1; \
		done && \
		if pkg-config --exists wayland-client wayland-egl wayland-protocols; then \
			xml=$$(pkg-config --variable=pkgdatadir wayland-protocols)/stable/xdg-shell/xdg-shell.xml && \
			wayland-scanner client-header $$xml tests/xdg-shell-client-protocol.h && \
			wayland-scanner private-code $$xml tests/xdg-shell-protocol.c && \
			for t in $(WAYLAND_TESTS); do \
				gcc -O2 -Wall -Itests -o $$t tests/$$t.c \
				    tests/xdg-shell-protocol.c \
				    $$(pkg-config --cflags --libs wayland-client wayland-egl egl gl) \
				    || exit 1; \
			done; \
		else \
			echo "wayland-protocols absent: $(WAYLAND_TESTS) not built"; \
		fi && echo "test binaries rebuilt"'

test-depth: test-deploy
	ssh $(SSH_OPTS) $(BLADE) '/root/wildcat/tests/run-suite.sh depth'

test-drm test-fb: test-%: test-deploy
	ssh $(SSH_OPTS) $(BLADE) '/root/wildcat/tests/run-suite.sh $*'

test: test-host test-deploy
	ssh $(SSH_OPTS) $(BLADE) '/root/wildcat/tests/run-suite.sh regression'

# Bring-up probes.  Deliberately not part of `make test` (see
# tests/probe/README.md) -- but they still have to reach the blade and be built
# there, and doing that by hand is how a probe ends up compiled against a stale
# copy of the ABI header.  This target always refreshes /root/wildcat/*.h too.
#
# Two directories are involved on purpose.  A probe is BUILT in
# /root/wildcat/tests/probe/, which mirrors the repo so its
# `#include "../../wildcat_drm.h"` resolves to the freshly copied header; the
# binary is then installed into /root/wildcat/probe/, which is where
# run-suite.sh looks (its DIR is /root/wildcat).  Building directly in the
# latter would resolve that include one level too high.
#
#   make probe-deploy                    just the default list
#   make probe-deploy PROBES="wcclear"    one probe
PROBES ?= wc3dmultitex wc3dtexdraw wchiddenhold wczswrite wc3dmipmap wcpixelpaths \
	  wc3dstrip wc3dline wc3dedge wc3dfogcull
# Probes that are real GL clients, so they link EGL/GL and cannot share the
# plain -ldrm rule above.  glnativemultitex is the Mesa multitexture gate: the
# two-unit path through the state tracker, its compiled fragment program and the
# vbuf backend's recognizer, which no direct-DRM probe can reach.
GL_PROBES ?= glnativetriangle glnativetexdraw glnativepolyoffset \
	      glnativedrawpixels glnativereadpixels glnativescissor \
	      glnativemultitex glnativetexborder eglgbmtriangle
# Probes that are GLX clients on the scanout, so they link X11 rather than
# EGL/GBM.  glwcfog is the hardware-fog gate: piglit's fog tests run in a small
# window or an FBO and therefore never reach the native path at all, so this is
# the only thing that can say whether fog puts the right pixels on the screen.
# glwcstipple is the same for the hardware polygon stipple (ABI 1.33): the mask
# format is pinned by two vendor binaries, but which hardware pixel row 0 lands
# on is not in either of them, so it is measured.
# glwclogicop and glwcstencil are the ABI 1.34 pair.  Their direct siblings
# tests/wc3dlogicop and tests/wc3dstencil pin the HARDWARE rule; these two cover
# the Mesa layer above it, which is where the risk actually is -- enum
# pipe_logicop is not in X11 GX order, enum pipe_stencil_op has two more values
# than the hardware has codes, the stencil reference is separate pipe state, and
# glReadPixels(GL_STENCIL_INDEX) has to come back from the hardware planes rather
# than from softpipe's stale shadow.
# glwctexenv is the ABI 1.35 one: the fixed-function texture environment read
# out of the fragment program rather than guessed.  It covers three modes x six
# legacy base formats x both spellings of the primary colour (an FS constant or
# a COLOR varying), 36 checks, and it found two defects that had no test at all
# -- GL_BLEND rendered as GL_MODULATE, and GL_REPLACE over RGB/LUMINANCE/ALPHA
# doing the same.
# glwcmsaa is the ABI 1.39 gate.  It selects the exact four-sample FBConfig and
# verifies edge pixels, sample coverage, alpha-to-coverage, the kernel-owned
# store/MSCTRL state, contender exclusion, swaps and context teardown.
# Needs X UP, unlike the EGL probes above.
# glwcfcalpha is the A8 clear-under-tag gate: a colour tag followed by a
# depth-only clear, and a colour+depth tag superseded by a colour-only one.
# glwcwindow is the C4 windowed-read gate: a single-visual window at (0,0)
# (piglit's position, on the render band) and at (200,300), per-phase unique
# colours -- reads must be this frame's, not one window-system copy behind.
# glwchidden is the C1 delivery/ownership probe.  run_glwchidden.sh pairs it
# with raw holders and compares IMAGE0 outside its window.
# glwcpacked is the ABI 1.72 packed-vertex gate: GL_UNSIGNED_BYTE colours with
# 2D/3D positions, untextured, textured, BGRA and blended; WILDCAT_PACKED_VERTEX=0
# is its float-layout control.
# glwctwopass draws each polygon twice in different primitive classes (Quake II's
# two-pass lightmap path) and reads whether the second pass darkened every pixel.
# glwcquads draws filled quads and quad strips natively and, with
# WILDCAT_NATIVE_QUADS=0, as triangle lists; gaterun.sh compares the two runs'
# region hashes.  glwcstrips does the same for triangle strips and fans
# (ABI 1.108, WILDCAT_NATIVE_STRIPS=0); wc3dstrip is their raw-ioctl first
# execution, list against strip pixel for pixel, X down.  glwclines compares
# points and lines on the geometry engine (and ABI 1.109's native line strips
# and loops) with WILDCAT_HWTL_POINTS_LINES=0; wc3dline is the raw-ioctl
# first execution of the line strip and loop headers, X down.  wc3dedge is the
# raw-ioctl first execution of the edge-flagged polygon (ABI 1.110), X down;
# glwcedge checks GL edge flags and long unfilled polygons through Mesa
# against exact same-run references, with WILDCAT_NATIVE_EDGES=0 as control.
# glwcclamp measures where the engine clamps an out-of-range vertex colour
# (per vertex, as GL requires, or after interpolation); WILDCAT_COLOR_CLAMP=0
# drops the host clamp so the engine's own answer is what it reads.
# glwcflat measures GL_FLAT against GL's provoking-vertex rule per primitive
# mode; WILDCAT_HW_FLAT=2 takes every arm to the Cougar flat bit (ABI 1.75).
# glwcoffset reads back the depth glPolygonOffset adds on each path; the gate
# runs it on the engine and on the draw module and compares.  glwcarrays draws
# the vertex formats and multi-draw calls the engine used to refuse or drop.
# glwclstipple checks GL line stipple on independent lines by the Cougar.
# glwctexfmt draws every native texel format (ABI 1.92); the gate compares it
# against an all-RGBA8 run.  glwccombine sweeps GL_COMBINE (ABI 1.93).
# glwcmip names the mip level each unit samples (ABI 1.94).  glwccopytex times
# glCopyTexSubImage and checks the copied texels.
GLX_PROBES ?= glwcfog glwcstipple glwclogicop glwcstencil glwctexenv \
	      glxnativepbuffer glwcmsaa glwcaccum glwcfcalpha glwcclip glwcpoly glwctexgen glwclight \
	      glwccopy glwcla glwccube glwcwindow glwchidden glwcwindows glwcocclude glwcpresent glwcscene glwcoffdepth \
	      glwcpushback glwcpacked glwcxyzw glwcclamp glwcquads glwcstrips glwclines glwcedge glwcflat glwcoffset \
	      glwctwopass glwcarrays glwclstipple glwctexfmt glwccombine glwcmip glwccopytex glwcmipmapgen \
	      glwcbitmap glwcfrontread glwczscopy glwcdrawtex glwcpolysmooth glwcmsaa8 glwcmsaa16 glwcmsaaalpha \
	      glwcdbswitch glwcexclusive glwcpartial glwctfp
probe-deploy:
	ssh $(SSH_OPTS) $(BLADE) 'mkdir -p /root/wildcat/tests/probe'
	scp $(SSH_OPTS) $(addprefix tests/probe/,$(addsuffix .c,$(PROBES) $(GL_PROBES) $(GLX_PROBES))) \
		tests/probe/wcfbgrab.c tests/probe/wccrtcprobe.c tests/probe/compare_glwcxyzw.py \
		$(BLADE):/root/wildcat/tests/probe/
	scp $(SSH_OPTS) tests/run-suite.sh $(BLADE):/root/wildcat/tests/
	scp $(SSH_OPTS) $(TEST_HDRS) $(BLADE):/root/wildcat/
	ssh $(SSH_OPTS) $(BLADE) 'mkdir -p /root/wildcat/probe && \
		cd /root/wildcat/tests/probe && \
		for p in $(PROBES); do \
			gcc -O2 -Wall -Wextra -Wno-unused-const-variable \
			    -I/usr/include/libdrm -o $$p $$p.c -ldrm -lm || exit 1; \
			cp $$p /root/wildcat/probe/$$p; \
		done && \
		for p in $(GL_PROBES); do \
			gcc -O2 -Wall -Wextra -Wno-unused-const-variable \
			    -I/usr/include/libdrm -o $$p $$p.c \
			    $(GL_TEST_LIBS) || exit 1; \
			cp $$p /root/wildcat/probe/$$p; \
		done && \
		for p in $(GLX_PROBES); do \
			gcc -O2 -Wall -Wextra -std=c99 -I/usr/include/libdrm \
			    -o $$p $$p.c $(GLX_BENCH_LIBS) -ldrm || exit 1; \
			cp $$p /root/wildcat/probe/$$p; \
		done && \
		gcc -O2 -Wall -Wextra -std=c99 -o wcfbgrab-word wcfbgrab.c && \
		cp wcfbgrab-word /root/wildcat/probe/wcfbgrab-word && \
		gcc -O2 -Wall -Wextra -std=gnu99 -I/usr/include/libdrm \
		    -o wccrtcprobe wccrtcprobe.c -ldrm && \
		cp wccrtcprobe /root/wildcat/probe/wccrtcprobe && \
		cp wccrtcprobe /root/wildcat/bench/wccrtcprobe && \
		echo "probes rebuilt: $(PROBES) $(GL_PROBES) $(GLX_PROBES) wcfbgrab-word wccrtcprobe"'

# Ship the gate/benchmark HARNESS scripts (tests/probe/*.sh).
#
# This target exists because nothing shipped them.  probe-deploy copies the *.c
# probes and run-suite.sh; the .sh harness -- gaterun.sh and everything it calls
# -- was hand-copied, so the blade's copy silently rotted.  Once, the
# blade was running a gaterun.sh with SEVEN arms while the repo's had NINE: the
# matrix_square_rotating (fog instrument) and planet_asteroid_belt_bench (lit /
# display-list) arms that 00_COMMON.md section 5 makes mandatory had been
# missing from every gate run since they were added, and the gate still exited 0
# and printed numbers.  A gate that silently covers less than it claims is worse
# than no gate.  Same failure mode the mesa-stream-gate comment above describes.
#
# Two destinations on purpose: gaterun.sh is invoked as /root/wildcat/probe/
# gaterun.sh, but it calls its helpers by absolute /root/wildcat/bench/ paths
# (benchlock.sh, q3vogons.sh, q2baseline.sh).  Everything goes to both, from the
# one source of truth in the repo, so the two copies cannot drift apart.
GATE_SCRIPTS := $(wildcard tests/probe/*.sh)
PIGLIT_SCRIPTS := tests/piglit/piglitrun.sh
gate-deploy:
	@test -n "$(GATE_SCRIPTS)" || { echo "no tests/probe/*.sh found"; exit 2; }
	ssh $(SSH_OPTS) $(BLADE) 'mkdir -p /root/wildcat/probe /root/wildcat/bench'
	scp $(SSH_OPTS) $(GATE_SCRIPTS) $(BLADE):/root/wildcat/probe/
	scp $(SSH_OPTS) $(GATE_SCRIPTS) $(BLADE):/root/wildcat/bench/
	scp $(SSH_OPTS) $(PIGLIT_SCRIPTS) $(BLADE):/root/wildcat/probe/
	scp $(SSH_OPTS) $(PIGLIT_SCRIPTS) $(BLADE):/root/wildcat/bench/
	ssh $(SSH_OPTS) $(BLADE) 'chmod +x /root/wildcat/probe/*.sh /root/wildcat/bench/*.sh && \
		echo "gate harness deployed: $(notdir $(GATE_SCRIPTS))"'

.PHONY: test test-host test-deploy test-drm test-fb test-depth probe-deploy gate-deploy

# Cross-build and copy the module to the blade (does NOT load it).
deploy: all
	ssh $(SSH_OPTS) $(BLADE) 'mkdir -p /root/wildcat'
	scp $(SSH_OPTS) wildcat_kms.ko $(BLADE):/root/wildcat/

load: deploy
	ssh $(SSH_OPTS) $(BLADE) 'sync && insmod /root/wildcat/wildcat_kms.ko && sync && sleep 1 && \
		dmesg | tail -40 && echo "--- /dev/dri ---" && ls -l /dev/dri/ 2>&1'
	$(MAKE) perf-symbols

# Make this module's symbols resolvable by perf.
#
# The module is deliberately NEVER installed into /lib/modules (see the top of
# this file), which is also the only place perf looks for module files.  So a
# profile shows [wildcat_kms] with raw offsets like 0x6ea8 and no function names
# -- even though the .ko is built with -g and carries full DWARF, and even
# though /proc/kallsyms has every symbol.  It is a file-location problem, not a
# debug-info problem, and rebuilding does not fix it.
#
# Registering the .ko by build-id in perf's cache fixes it without putting
# anything in /lib/modules.  Re-run after every deploy: the cache is keyed on
# build-id, so a rebuilt module needs adding again.
#
# When reporting, ALSO pass --kallsyms=/proc/kallsyms, or the kernel proper
# collapses into a single bogus `_start` bucket on sparc64:
#
#   perf report -i perf.data --kallsyms=/proc/kallsyms
perf-symbols:
	ssh $(SSH_OPTS) $(BLADE) 'perf buildid-cache --add /root/wildcat/wildcat_kms.ko && \
		echo "perf: wildcat_kms registered ($$(readelf -nW /root/wildcat/wildcat_kms.ko | \
		sed -n "s/.*Build ID: //p"))"'

.PHONY: perf-symbols

unload:
	ssh $(SSH_OPTS) $(BLADE) 'sync && rmmod wildcat_kms && sync && dmesg | tail -5'

image:
	scp $(SSH_OPTS) $(KDIR)/arch/sparc/boot/image $(BLADE):/boot/vmlinux-6.12.95-blade

.PHONY: all clean oracle mesa-stream-check deploy load unload image
endif
