<!-- SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause -->
# VideoCore IV (vc4) on the Raspberry Pi 3B: plan

Status 2026-12-22: licence option A (clean room, MIT) chosen. Stage 1 is partly done: the empty `PDDRMvc4` builds, is in
the BCM2837 collection (0x67e000 bytes left below the kernel) and, in QEMU on one core, matches the V3D node and the
desktop boots. The `withVc4Drm` Mesa is not done. Nothing has run on a real Pi.

The stock device tree has the V3D node `disabled` and xnu-loader drops such nodes, so the card's tree has to be patched
(`scripts/enable-v3d-dtb.py`, run by `make-sdcard-boot.sh`).

One QEMU boot on four cores panicked (ticket spinlock timeout) after reaching the desktop. It was not repeated or
compared with the old collection, so whether this change matters for it is unknown.

## What exists

| Piece | State |
|---|---|
| LinuxKPI and DRM | `src/Kernel/fbsdkpi` (FreeBSD linuxkpi, drm-kmod core, PD's `/dev/dri`). Runs on arm64 for `PDDRMmsm` and `PDDRMpanfrost`, device-tree matched through `PDDRMPlatformDevice.cpp`. Added to the BCM2837 collection on this branch. |
| Closest precedent | `PDDRMpanfrost`: a clean-room driver of about 900 lines over an MIT uapi, opt-in by boot-arg. |
| vc4 code in the tree | `PDDRMvc4`: matching only, with Mesa's MIT files vendored but not compiled. No Mesa vc4 build yet. |
| Compositor | neuswc with `ARGON_GFX=cpu` (pixman). Its GL renderer (`neuwld/gl.c`) tries core 3.2, then 3.1, then falls back to GL 2.1 with GLSL 1.20. |
| Mesa | 26.1.6, `nix/pkgs/mesa/mesa.nix`, one `with<Driver>Drm` switch per GPU. No vc4 switch. |
| KC space | 0x9c3000 bytes (about 9.8 MB) free below the kernel in the current BCM2837 collection. |

## Licence (decision needed)

The Linux vc4 kernel driver is GPL-2.0. **It has not been read for this plan.**

Mesa 26.1.6 carries, under the MIT licence (Copyright Broadcom), a mirror of the kernel driver's hard parts for its
simulator, in `src/gallium/drivers/vc4/kernel/` (about 3300 lines): command-list and shader validation and relocation
(`vc4_validate.c`, `vc4_validate_shaders.c`), render command list generation (`vc4_render_cl.c`), the binner list copy
(`vc4_gem.c`), `vc4_packet.h` and `vc4_drv.h`. The uapi `include/drm-uapi/vc4_drm.h` is MIT too, and
`vc4_simulator.c` shows the submit sequence.

* **A (recommended):** `PDDRMvc4` = those MIT files vendored with their notices, plus new PureDarwin code written from
  Broadcom's *VideoCore IV 3D Architecture Reference Guide* (VideoCoreIV-AG100-R, not yet in `refs/`). No GPL code.
* **B:** port the Linux driver as an optional GPL-2.0 kext. More complete, but GPL code linked into an APSL-2.0 kernel
  is a licence conflict (the FSF lists APSL 2.0 as GPL-incompatible).

Under A, new code is needed for: power and clock over the firmware mailbox, physically contiguous buffer objects
(the GPU has no MMU), `GET_PARAM`/create/mmap/wait ioctls, starting and waiting on the two control-list threads,
binner overflow memory, and V3D cache flushes.

## Stages

1. **Build only.** `withVc4Drm` Mesa (gallium `vc4`); PD DRM core and an empty `PDDRMvc4` (boot-arg `pdvc4=1`) in the
   BCM2837 collection. Check: it builds, `kc-check` passes, QEMU still boots to the desktop.
2. **Probe.** Power V3D, read `IDENT0..2`, publish `/dev/dri/renderD128`. Check on the board: the ident string on screen.
3. **First job.** Buffers, submit, wait; a `pdgltri`-style triangle read back. Check on the board: renderer `vc4`, correct pixels.
4. **Compositor on vc4.** `ARGON_GFX=gl`, frames read back and copied to the firmware framebuffer. Check on the board:
   the neuswc log names vc4, keyboard, mouse and SD boot still work.
5. **Speed.** V3D renders into scanout directly (two buffers flipped over the mailbox, exposed as the flip pair neuswc
   already uses). Interrupts instead of polling if needed.

## Limits and risks

* **QEMU has no V3D.** Stages 2 to 5 can only be verified on the board, from photos of the screen.
* **Only compositing moves to the GPU.** vc4 is GL 2.1 / GLES 2.0, and Onyx2D asks for GLES 3.0, so apps keep drawing
  on the CPU. How much faster the desktop feels is unknown until stage 4.
* neuswc's blur shader may not fit a vc4 fragment shader; the renderer fails to start if it does not link.
* Reading frames back from uncached memory is slow on an A53; stage 4 may be no faster than pixman until stage 5.
* Contiguous memory on 1 GB may fragment; a pool reserved at boot is likely needed.
* The firmware mailbox has no lock between kexts and this adds a third user: add one in stage 2.
* The build VM has about 20 GB free; stage 1 rebuilds Mesa.

## Status, 2026-12-22

Built, and run in QEMU with a stand-in V3D (it answers IDENT and finishes every list at once, drawing nothing): the driver
attaches, reserves 128 MB of buffer memory, and neuswc's jobs from Mesa's vc4 pass the checks and are submitted. No job
has run on a real V3D yet. On the board: `gpuinfo` prints the render node, the compositor's renderer and the driver's log
lines. `argon_gfx=cpu` in the boot-args composites on the CPU instead.
