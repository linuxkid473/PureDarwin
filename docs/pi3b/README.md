<!-- SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause -->
# Darwin 25 on the Raspberry Pi 3B (BCM2837): port notes

Branch `pd-arm-pi3b` holds all of the port and has `main` up to `03eebbd96` merged in (2026-12-24). On the board that
build was reported working as intended. It was built from these branches, each on top of the one before:
`pd-arm-pi3b-vc4` (GPU, Ethernet, console boot), `pd-arm-pi3b-gpu-video` and `pd-arm-pi3b-native-video` (hardware video),
`pd-arm-pi3b-perf` (speed and memory).

## Status in one paragraph

Darwin 25.5.0 (`xnu-12377.121.6`, `RELEASE_ARM64_BCM2837`) boots on a **real Raspberry Pi 3B** from its SD card to the
**Argon desktop**, with USB keyboard and mouse input (2026-12-22). It was brought up in QEMU's `raspi3b` first; see
[Real hardware](#real-hardware) for what was and was not checked on the board, and the sections below for the QEMU work.

On `pd-arm-pi3b-vc4` the board boots to a text console, has wired Ethernet, and `desktop` starts an Argon desktop
composited on the VideoCore IV; see [VideoCore IV, Ethernet and the console](#videocore-iv-ethernet-and-the-console).

On `pd-arm-pi3b-gpu-video` it also plays H.264 video decoded by the VideoCore; see
[Video and desktop speed](#video-and-desktop-speed-branch-pd-arm-pi3b-gpu-video).

On `pd-arm-pi3b-perf` the VideoCore's display composites the 1080p desktop, window drags run at 52 to 60 frames a second,
about 350 MiB of memory is free, and scrolling, the login screen and drawing are faster; see the sections from
[Desktop speed at 1080p](#desktop-speed-at-1080p-branch-pd-arm-pi3b-perf) on. Typing into a large text view is still slow.

Apps draw OpenGL ES 2.0 and OpenGL 2.1 on the VideoCore IV, and SuperTux is in the image to show it; see
[OpenGL in apps](#opengl-in-apps).

## Real hardware

One Pi 3B, HDMI display, Logitech keyboard, a USB mouse, 64 GB card. Results are from the screen; no serial log was taken.

**Seen working:** firmware and loader start, HDMI framebuffer (1080p, then 720p), SD card as root, Argon desktop, the
LAN9514 hub (5 ports), keyboard and mouse behind it through split transactions. With `force_turbo=1`, 720p and `cpus=1`
removed (all three changed together) the desktop went from unusably slow to "much more bearable".

**Bugs found only on hardware, both fixed in `PDDwcOtg`:**

* Panic in `bzero` (`DC ZVA`) on the DMA buffer, which was mapped Device (`kIOMapInhibitCache`). It is now write-combined
  (Normal Non-Cacheable) with `dsb sy` barriers. QEMU does not raise this alignment fault.
* No USB at all. The firmware needs about 540 ms to power the block up and the driver waited 200 ms, then programmed a
  core the firmware was still setting up (`HCFG`/`GUSBCFG` changed afterwards, control transfers never halted). It now
  watches the message buffer for up to 3 s (`PDBcm2835SD` shares the mailbox and can take the reply), leaves the FIFO
  entry of others alone, and sets `HFIR` for a high-speed port. These changed in two steps together with retry and
  logging, so the effect of the `HFIR` and `HCFG` changes alone was not isolated.

**Stuck Enter key (fixed):** one tap repeated until Terminal was quit. The driver now tracks the interrupt data toggle
itself instead of reading it back from `HCTSIZ`, and asks a boot keyboard to resend its state every 100 ms (`SET_IDLE`).
Confirmed gone on the board. Both changed together, so which one was the cure is not known.

**Boot path used:** not the pftf UEFI route. The Pi firmware loads the `pi3` loader as `kernel8.img` with the kernel
collection and boot-args in an initrd, as QEMU `-kernel` does. `scripts/make-sdcard-boot.sh` builds such a card image (it
is a cleaned-up form of the commands used; the script itself has not been run on hardware).

**Debugging without a serial cable:** boot with a `boot-uuid=` that matches nothing. The kernel waits for root with the
text console on screen, and `PDDwcOtg` prints a status line every 5 s until it has two HID interfaces (at most 60 lines).

**Not checked on the board:** stability over time, hot plug, serial output, other boards, keyboards or cards. (This
section is the first boot; the next one is what came after.)

## VideoCore IV, Ethernet and the console

Results are from the screen of one Pi 3B (2026-12-22); no serial log.

### Seen working on the board

* Desktop composited by the VideoCore IV through `PDDRMvc4` and Mesa's vc4, four cores. 5100 GPU jobs with none lost or
  retried once caches were maintained around each job.
* Compositing straight into the firmware framebuffer: about twice as fast as reading frames back (by eye).
* Firmware hardware cursor: the pointer moves without any repaint.
* Sending a window's picture to the GPU only when it changes: dragging is much better (by eye; not re-measured).
* Boot to a text console, `desktop` to start the desktop. Once the account has a password the console asks for it.
* Ethernet on the LAN9514: DHCP from a home router and `ping` to the internet.

### How it fits together

| Piece | Where | Notes |
|---|---|---|
| V3D driver | `src/Kernel/Extensions/PDDRMvc4` | MIT, over Mesa's MIT validator. Boot-arg `pdvc4=1`. The V3D is powered by mailbox tag `0x38030`, power domain 11; `ENABLE_QPU` is refused by this firmware. |
| Coherency | same | `dc cvac`/`civac` around every job; the write-combined kernel mappings cannot be relied on. |
| Screen and cursor | `include/uapi/pd_vc4_scanout.h` | Two private ioctls: the framebuffer as a buffer (`0x0f`), the firmware cursor (`0x10`, mailbox tags `0x8010`/`0x8011`). |
| Compositor | `neuswc`, `neuwld` | `wld_gl_buffer_changed` tracks what each window changed. |
| Ethernet | `PDDwcOtg/PDDwcOtgLan.cpp`, `PDDwcOtgNet.cpp` | On the existing USB host driver; register values and bring-up order from FreeBSD's `if_smsc` (BSD-2-Clause). The MAC address comes from the firmware. `IONetworkingFamily` must be in the collection, and a subclass must be built with `__PRIVATE_SPI__` like the family, or its vtable is wrong and the kernel panics. |

Switches: boot-args `argon_gfx=cpu` (CPU compositing), `argon_direct=0` (read frames back), `argon_stats=1`. Environment
variables for `neuswc`, settable in `/etc/neuswc.env`: `ARGON_HW_CURSOR=0`, `ARGON_GFX_REUPLOAD=1` (send everything that
is drawn again, to rule the change tracking out if a window looks stale), `ARGON_GFX_STATS=1`, `ARGON_GFX_TRACE=1`.
`gpuinfo` prints what is compositing.

### Making a card

```bash
nix build .#image-arm64-bcm2837-desktop .#kc.arm64.bcm2837.release
docs/pi3b/scripts/grow-root.sh card-root.img 16000000000        # on Linux, on a copy of the image
docs/pi3b/scripts/make-sdcard-boot.sh card-root.img card.img xnu-loader.Image kernel boot-args.txt firmware/
sudo dd if=card.img of=/dev/rdiskN bs=4m                        # erases the card: check N
sudo python3 docs/pi3b/scripts/free-rest-of-card.py /dev/rdiskN <card size in bytes>
```

The last step moves the GPT's backup to the end of the card, so the space after Darwin's partition can be used.

### Measured while dragging, before the change tracking

About 5 frames a second: roughly 90 ms of compositor CPU per frame, of which writing to the screen was 4-5 ms. Per GPU
job: cache maintenance 2-3.5 ms, bin 0.1 ms, render 0.6-2.8 ms. The upload trace showed the wallpaper and the window
being sent again on every frame, with single uploads of up to 34 ms.

### Not verified, or not done

* Swap. `/System/Volumes/VM` now exists and the compressor may use 512 MB, but no swap file has been seen. A memory
  pressure run in QEMU panicked once (ticket spinlock timeout); a second run with a longer timeout did not finish.
* `crashreporterd` dies at start on this board (`EXC_GUARD` on a Mach port, cause not found) and launchd restarted it
  for ever. The Pi image now disables it.
* Ethernet: throughput, unplugging the cable, long runs.
* 1080p for the console with a 720p desktop: not done. (A second system was added later: [`DUALBOOT.md`](DUALBOOT.md).)

## Video and desktop speed (branch `pd-arm-pi3b-gpu-video`)

Board results are from one Pi 3B on 2026-12-23: numbers were taken over SSH, the rest is what was seen on the screen.
QEMU has no V3D, no VCHIQ and no video decoder, so none of the hardware paths can be shown there.

### Sound

The headphone jack is `coreaudiod`'s "Headphones" device. There is no kext of its own for it: the firmware's audio
service (`AUDS`, over VCHIQ) plays what `coreaudiod` sends through `/dev/pdvchiq`, 48 kHz 16-bit stereo, and the volume
is applied in the mix. `playvideo`'s window plays the film's audio track; its `--cpu`, `--software` and `--fullscreen`
modes still run `ffplay`/`ffmpeg` with `-an`. HDMI audio is not done.

### Playing a video

```bash
playvideo /Users/Shared/video.mp4
```

This opens `pdvideo` (branch `pd-arm-pi3b-native-video`), an ordinary window with the film in it and the controls under
it. The VideoCore decodes H.264 and converts each picture to BGRX at the window's size; the pixels land in a V3D buffer,
and the compositor gets that buffer as a dma-buf, so the picture is part of the window. The audio track plays through CoreAudio
(see "Sound" below); there is no software fallback for the picture. The firmware needs memory for decoding: `gpu_mem=128` in `config.txt` (see
"Display layers" below).

| Control | On screen | Key |
|---|---|---|
| Pause, play | button, or click the picture | Space |
| Seek | click or drag the bar | Left/Right 10 s, Up/Down 60 s, Home |
| Full screen | | f |
| Quit | X button, or the window's close button | q, Esc |

A seek lands on a key frame, so it can go several seconds further than asked.

| Option of `playvideo` | What happens |
|---|---|
| (none) | `pdvideo` window |
| `--fullscreen` | the VideoCore's own layer over the whole screen, no controls |
| `--cpu` | `ffplay` window, hardware decode, drawn by llvmpipe |
| `--software` | `ffplay` window, decoded on the CPU, drawn by the vc4 Mesa |

`pdvideo` also takes `--autoexit`, `--stats`, and `--control`, which reads commands from stdin for tests over SSH: `p`
pause, `r`/`l` seek, `h` start, `f` full screen, `d` write the window's picture to `/tmp/pdvideo.ppm`, `q`, and
`size <w> <h>`.

#### Measured on the board (720x480 H.264, 25 fps, window 704x502)

With the old driver, the one on the card:

| | |
|---|---|
| `playvideo`, 26.3 s | 654 pictures, 24.89 a second, 0 dropped |
| Conversion and transfer of one picture | 24.5 ms average, 58.7 ms worst |
| `pdvideo` CPU | 66% of one core |
| Compositor | 124 to 126 updates in 5 s, 22.6 ms CPU an update |

* Nearly all of the 24.5 ms is the driver copying the picture out of an uncached buffer (1.35 MB in 22 to 27 ms). The
  buffer is now cached. **That kernel collection builds but has not been installed or booted.**
* **Large windows drop pictures with the old driver.** A 37 s run that changed size several times, up to 1024x716,
  dropped 32. One large window on its own was not measured.
* Without the window marked opaque the compositor made about 97 updates in 5 s, so one picture in five was not shown.
* With three buffers the player waited for the compositor to give one back and dropped about one in five; it has four.
* Before this, `ffplay` in a window dropped 19 of about 375 pictures (480x320, vc4) and 171 with llvmpipe.

Seen in a dump of the window's buffer: the picture, its colours and the control bar. Pause, seek, start, resize and full
screen were driven with `--control`. **Not tried by anyone:** the pointer and the keys, the title bar, moving,
overlapping, minimising, and dragging an edge to resize. QEMU cannot show any of this (no VCHIQ, no V3D).

Decoding alone, 200 frames of the 480x320 file with `ffmpeg -benchmark`:

| | wall time | CPU time |
|---|---|---|
| `h264_pdvc` (VideoCore) | 0.97 s (206 fps) | 1.1 s |
| `h264` (four A53 cores) | 0.78 s (256 fps) | 2.3 s |
| `h264_pdvc` and conversion to BGRA | 1.42 s (141 fps) | 1.6 s |

So at this size the hardware decoder halves the CPU time but is not faster. **Its output has not been compared with the
software decoder's on the board.** H.264 output is exact, so these two should print the same checksum:

```bash
ffmpeg -c:v h264_pdvc -i video.mp4 -frames:v 100 -an -f md5 -
```

```bash
ffmpeg -c:v h264 -i video.mp4 -frames:v 100 -an -pix_fmt yuv420p -f md5 -
```

### How hardware H.264 fits together

| Piece | Where |
|---|---|
| VCHIQ, one service at a time, `/dev/pdvchiq` | `src/Kernel/Extensions/PDBcm2835VCHIQ` (MIT; protocol after FreeBSD's BSD-licensed vchiq). Idle until opened; boot-arg `pdvchiq=0` removes it. The device node is made by a thread that waits for `IOBSD`: devfs is not ready when the driver starts. |
| Decoder `h264_pdvc` in FFmpeg | `nix/pkgs/apps/patches/ffmpeg-pdvcdec.c` (MIT; message layouts after the Raspberry Pi `userland` MMAL headers, BSD-3-Clause). No fallback to software: it fails if the firmware does. |
| Layer output | decoder option `-overlay 1`: the output port is opaque (`OPQV`), each picture's handle goes to `ril.video_render` at its time. The caller gets blank frames. Used by `playvideo --fullscreen`. |
| Window player | `src/Userspace/pdvideo` (`mmal.c` and `mmal.h` MIT, `pdvideo.c` MPL-2.0 OR BSD-2-Clause), `nix/pkgs/apps/pdvideo.nix`. Opaque pictures go to `ril.isp`, whose BGRX output is received into a vc4 buffer object. FFmpeg (LGPL) only reads the file. |
| Command | `/usr/bin/playvideo`, written by `nix/arm64.nix` |

Two faults found on the way, both fixed: after an error FFmpeg kept calling the decoder for ever (it now ends the
stream), and in layer mode a burst of pictures overflowed the queue of blank frames ("invalid data found").

No GPL Linux driver was read for any of this.

### Compositor, driver and toolkit changes

| Change | Where | Checked |
|---|---|---|
| Window corner and shadow masks keep a texture each; title text a texture per glyph | `neuwld/gl.c` | not timed |
| No cache maintenance for buffers the CPU never mapped | `PDDRMvc4` | not timed |
| No blur behind translucent windows on vc4; boot-arg `argon_blur=1` restores it | `neuswc`, `nix/arm64.nix` | not timed |
| Jobs that draw into the screen wait for the vertical blank (mailbox tag `0x0004800e`), against tearing. Turned off by itself if the firmware refuses or takes over 100 ms | `PDDRMvc4` | **unknown** whether the wait works on the board |
| Desktop selection rectangle repaints only the strips that changed, not the wallpaper | `Userspace/Finder/FinderView.m` | QEMU: draws and clears correctly; speed not timed |
| Queued pointer motion is coalesced, as on macOS, so menus do not work through a backlog | `AppKit/NSDisplay.m` | QEMU: menu works; speed not timed |

With `argon_stats=1`, `/var/log/neuswc.log` gets an `ARGON-GL presents ... uploads` line every 5 s, and the driver's
per-job lines give flushed KB and time spent waiting for the vertical blank (`sudo dmesg | grep vc4`).

### Still open

* Tearing, selection lag and menu lag have not been reported on since the change.
* Video: the cached driver buffer on the board; a large window's frame rate after it; a by-hand check of the controls.
  The `pdvideo` package builds and the changed decoder compiles; the whole image was not built with them.
* Window dragging has not been measured against Linux on the same board, which was the aim.
* Keyboard, mouse and Raspberry Pi OS have not been re-checked item by item after the update. Ethernet and SSH work.

## Restart and power off

The Pi 3 has no PSCI, so `reboot(2)` unmounted everything, had no way to reset the board and ended in the panic
`Halt/Restart Timed Out`. `PDArmPlatformExpert` now uses the BCM2837 watchdog (`PM_RSTC`, `PM_RSTS`, `PM_WDOG`):

* Restart clears the partition number in `PM_RSTS` and does a full reset, so a dual-boot card returns to its menu.
* Power off sets partition 63, which tells the firmware to stay halted.
* A panic does not reset: it stays on the screen.

`shutdown -r` was seen to restart in QEMU. Power off, the menu bar's Restart and Shut Down, and all of it on the
board are **not verified**.

A card can be updated from a running PureDarwin: `sudo mount -t msdos /dev/disk0s4 DIR`, then replace
`EFI/BOOT/kernel` inside `initrd.cpio`, keeping the old file.

## Updating a card without reflashing

Only what changed needs writing, and the account and files on the card stay.

1. Mount the old and new images read-only on Linux and run
   `scripts/card-update/card-delta.py <old root> <new root> <out dir> [<file> <path on the card>...]`. It copies the
   changed files and a `todo.json`, and leaves `/Users`, `/var` and the account files alone. Nothing is deleted.
2. With the card in a Mac, on the right partition (check size, protocol and partition offset first):
   `e2fsck -p`, then `scripts/card-update/apply-delta.py <ext4 partition> <delta dir> <backup dir>`, which saves what it
   replaces, writes with `debugfs` and reads every file back. Finish with `e2fsck -fn`. Needs `e2fsprogs` and `sudo`.
3. The kernel is separate: replace `EFI/BOOT/kernel` inside `initrd.cpio` on PureDarwin's boot partition, keeping the
   card's `boot-args.txt`.

To compare with what a card has now, keep the delta you last applied; the next one only needs the entries that differ.

A single file can also be replaced over SSH: PureDarwin runs `sshd`, so `scp` it to `/tmp` and `sudo cp` it into place.
The image has no `base64`. `sudo` asked no password on the test card, so an SSH key to that account is full root. PureDarwin's SSH host key differs from Raspberry Pi OS's on the same address: keep it in its
own file (`-o UserKnownHostsFile=...`).

## Dual boot with Raspberry Pi OS

The partitions, the boot menu and the scripts are in [`DUALBOOT.md`](DUALBOOT.md).

## Wi-Fi and Bluetooth

Not started. The plan is in [`WIFI-BT-PLAN.md`](WIFI-BT-PLAN.md).

## Testing the desktop in QEMU

* Boot-arg `argon_gfx=cpu` to see anything: the fake V3D finishes jobs without drawing them.
* A loaded emulator can panic with `Ticket spinlock ... timeout`. Boot-arg `slto_us=10000000` got past it.
* The window that failed to appear on the board (the player, drawn by a Mesa without vc4) appears in QEMU: a client's GPU
  path cannot be tested there.

## What was done

| Area | Change |
|---|---|
| xnu board support | New `BCM2837` board: `pexpert/arm64/BCM2837.h`, `board_config.h` block, `MASTER.arm64.bcm2837`, machine flags in `cmake/MakeInc.def.in` (`-mcpu=cortex-a53+nocrypto -mfix-cortex-a53-835769`), cache-line sizes in `proc_reg.h`, `SUN50I \|\| BCM2837` guards in `arm_init.c`, `model_dep.c`, `serial_console.c`. |
| Timer interrupt | `sleh.c`: the Pi 3 routes the ARM generic timer through the BCM2836 "QA7" local controller (0x40000000), not a GIC. The CNTV interrupt is enabled at boot and decoded from `IRQ_SOURCE` in `sleh_irq`. |
| DRAM base | `pmap.c`: DRAM starts at physical 0 on the Pi, so only a zero *size* is an error there. |
| Interrupt controller kext | `PDArmPlatformExpert` recognises the `bcm2837-io` arm-io node and starts `PDBcm2835IC` (not a GIC); `PDBcm2835IC` finds the peripheral base from the `ranges` property. |
| USB | New kext `PDDwcOtg`: DesignWare OTG host driver (DMA mode, polling thread) with its own tiny hub and HID stack, publishing a HID device into IOHIDFamily. See [USB driver](#usb-driver-pddwcotg). |
| Console | `pe_serial.c` (BCM2837 only): program PL011 115200 8N1 for the 48 MHz clock when the divisor is zero, and stop waiting on a TX FIFO that never drains. |
| SMP | Cores 1-3 are released through the firmware spin table, with per-core timer interrupts and IPIs over the BCM2836 local mailboxes. Works in QEMU; see [Four CPUs](#four-cpus-qemu). |
| Framebuffer mapping | `pmap.c` (BCM2837 only): write-combine on a physical address outside DRAM is Normal Non-Cacheable. Upstream gives Device-GRE there, which faults on a Cortex-A53 for the unaligned 16-byte stores `memmove` makes into the GPU framebuffer (SIGBUS in the compositor). |
| Timebase | `pe_identify_machine.c` (BCM2837 only): fallback timebase 19.2 MHz instead of 24 MHz. `CNTFRQ_EL0` is still used first. |
| Nix | `nix/boards.nix` (`kcBase` for the 4K-page layout), `nix/pkgs/toolchain/kc-arm64-bcm2837.nix` (rewritten on the t8010 pattern), `nix/image-contents.nix` (`ramdisk-arm64-bcm2837` and `image-arm64-bcm2837-desktop`), `nix/arm64.nix` (kext install allow-list: `PDDwcOtg.kext`, `PDBcm2835SD.kext`). |
| SD card | `PDBcm2835SD` (restored from the `20.5` tag, ported). Arasan EMMC host, GPIO 48-53 switched to ALT3, EMMC base clock asked from the firmware over the mailbox, PIO transfers. Works in QEMU; see [SD card and Argon desktop](#sd-card-and-argon-desktop-qemu). |
| Loader | Patch against `PureDarwin/xnu-loader` in [`loader/`](loader/): a `pi3` platform (see below). |
| QEMU | Four patches in [`qemu/`](qemu/); only `0001` is needed. |
| Helper scripts / evidence | [`scripts/`](scripts/), [`evidence/`](evidence/). |

### Corrections to earlier assumptions

* Restoring the three Pi 3 pieces from `20.5` is not enough on current `main`: `board_config.h`, `pe_init`/startup paths and
  the 20.5 `MASTER.arm64.bcm2837` are all stale against xnu-12377. The board had to be ported (above).
* The kernel collection must be linked at `kcBase fffffff006000000` (4K-page layout the loader expects). Linked at the
  16K base the kernel faulted walking the Mach-O header.
* The collection needs `pthread`, `amfi`, `Sandbox`, the codeless `com.apple.kpi.*` bundles (taken from the xnu tree with
  the version string filled in) and `IOHIDFamily`, or boot panics.
* `main`'s `image-arm64-bcm2837` still uses the qemuvirt (`arm64-virt`) loader. It was **not** changed here.

## Boot path used (QEMU only)

```
QEMU raspi3b -kernel xnu-loader.Image  (loader built with platform "pi3": 4K pages, text_offset 0x80000)
             -dtb    bcm2710-rpi-3-b.dtb  (stock Pi 3B tree, from the pftf RPi3 UEFI v1.53.1 release)
             -initrd initrd.cpio  { EFI/BOOT/kernel, EFI/BOOT/boot-args.txt, ramdisk.img.gz }
             -device usb-kbd,bus=usb-bus.0
```

boot-args: `-v debug=0x218 -nogzalloc_mode keepsyms=1 serial=3 rd=md0 hid-legacy-shim=1 cpus=1 gopconsole=1`
(root is the ext4 ramdisk `md0`; one CPU; framebuffer console).

Loader changes ([`loader/xnu-loader-pi3.patch`](loader/xnu-loader-pi3.patch), BSD-3-Clause like the loader):
`pi3` platform, PL011 at 0x3F201000 forced (the stock tree's `stdout-path` is the mini-UART), io type `bcm2837-io`, and a
framebuffer obtained from the GPU over the property mailbox (channel 8, tags 0x40003/0x48003/4/5/6/0x40001/0x40008),
because the Pi device trees have no `simple-framebuffer`. It asks for 1920x1080 when the GPU reports the 640x480 default
and falls back to the reported size if refused. The returned framebuffer address is a bus address and is masked with
`& 0x3FFFFFFF`.

### Build

On an aarch64-linux Nix (an OrbStack/Linux VM on Apple Silicon works; the Mac itself cannot build aarch64-linux):

```bash
nix build .#ramdisk-arm64-bcm2837      # kernel, kexts, kernel collection, ramdisk
```

then `scripts/make-initrd.sh` packs the result and `scripts/start-vm.sh` (or the QEMU command in `scripts/run-pi3b-direct.sh`)
boots it. The scripts hard-code the author's `/Volumes/Untitled/PD-pi3-port` paths: edit `B=` at the top.

QEMU: 11.1.4 (GPL-2.0-only; a host tool, nothing from it is in the image), configured `--target-list=aarch64-softmmu --disable-pvg`
(`--disable-pvg` because the macOS 27 SDK no longer has the ParavirtualizedGraphics types `apple-gfx.m` uses).
Patch `qemu/0001-bcm2835-property-fb-bus-alias.patch` makes the mailbox return the framebuffer *bus* address with the 0xC0000000
alias, as the real firmware does. Patches 0002-0004 were attempts to boot from the emulated SD card through UEFI; the SD
model gaps were not solved and that route was abandoned. They are kept for the record. `qemu/0005`-`0007` are test stand-ins for hardware QEMU does not have: a V3D that
answers and finishes every list without drawing (`PD_FAKE_V3D=1`), the firmware cursor tags (logged to stderr), and a
`usb-net` that behaves like the LAN9514 (`-device usb-net,netdev=n0,lan9514=on`). Passing against them shows the driver
agrees with the stand-in, not with the chip.

## USB driver (PDDwcOtg)

* Registers: `dwc_otgreg.h` is **vendored unmodified** from FreeBSD `sys/dev/usb/controller/dwc_otgreg.h`
  (`SPDX-License-Identifier: BSD-2-Clause`), provenance in `NOTICE-dwc_otgreg.txt`. The rest of the driver is new
  (MPL-2.0 OR BSD-2-Clause). Linux `dwc2` was **not read**. Nothing was copied from vendor Synopsys packages. FreeBSD's
  `dwc_otg.c` (BSD-2-Clause, PIO/FIFO mode) was read for register-sequence behaviour; this driver uses DMA mode.
* Hardware facts: BCM2835 ARM Peripherals datasheet (DMA masters use bus addresses, 0xC0000000 = uncached alias, USB is a
  Synopsys DWC OTG with internal DMA and 8 host channels, `GAHBCFG[4:1]` repurposed), BCM2836 Quad-A7 control
  datasheet, Raspberry Pi firmware wiki "Mailbox property interface" (USB power-on is tag 0x28001, device 3).
* Flow: map regs at ARM phys `0x3F980000` and the mailbox at `0x3F00B880`; power the USB block on via the mailbox; allocate a
  16 KiB uncached physically contiguous DMA buffer below 1 GiB; core reset, force host mode, FIFOs, port power; a kernel
  thread polls the root port. Enumerates hubs (class 9) and HID interfaces, fetches the report descriptor, publishes a
  `PDDwcOtgHIDNub` and feeds reports into IOHIDFamily's legacy shim, which reaches the console tty.
* A low/full-speed device behind a high-speed hub uses split transactions (`splitTransact`). **That path has never run.**

## SD card and Argon desktop (QEMU)

What was added after the first milestone (ramdisk root, serial/framebuffer shell):

* **SD driver.** `PDBcm2835SD` finds the peripheral base from `/arm-io` `ranges` (the Pi 3 tree has no `peripheral-base`), matches the
  DT `compatible` strings `brcm,bcm2835-mmc` / `brcm,bcm2835-sdhci`, asks the firmware for the EMMC base clock
  (mailbox property tags 0x38001 set clock state and 0x30002 get clock rate, clock id 1) and falls back to programming the clock
  manager only if the firmware does not answer. It then switches GPIO 48-53 to ALT3 so the card slot, which is wired to SDHOST by
  default, goes to the EMMC controller. Result in QEMU: card found, `/dev/disk0`, `disk0s1` (ESP), `disk0s2` (ext4 root).
  The datasheet we have documents only the Arasan EMMC controller (SDHOST is not in it), which is why this route was chosen; the
  on-board WiFi shares that controller, so WiFi is not available while the SD card uses it.
* **Root by UUID.** The image boot-args carry `boot-uuid=<root partition UUID>`; the loader turns that into an IOMedia match and
  the kernel logs `BSD root: disk0s2`.
* **Kernel collection.** Added `PDBcm2835SD`, `AppleFileSystemDriver`, `msdosfs`, `PDIOSurface`, `PDWatchdog`, `PDDiskImages2`,
  `PDLifs`, `PDKeyStore`. **Order matters:** the collection builder resolves a superclass only from kexts listed *before* the
  kext, so a kext deriving from `IOStorageFamily` or `IOGraphicsFamily` classes must be listed after them. Listing `PDIOSurface`
  and `PDBcm2835SD` too early gave a data abort in `OSMetaClass::postModLoad` (a metaclass whose superclass link pointed into code).
* **Image.** `nix build .#image-arm64-bcm2837-desktop` assembles the Yoga desktop recipe's userland (neuswc composites on the CPU into
  `IOGOPFramebuffer`, `ARGON_GFX=cpu`, libGL from the msm Mesa bundle drawing with llvmpipe) on the BCM2837 collection:
  GPT, 256 MB ESP, 4 GiB ext4 root. A cold build is about 247 derivations (LLVM 21, Mesa, Swift toolchain, Wine, ...) and took about
  1.5 hours on a 9-core arm64 Linux VM. **The ESP in this image carries the generic arm64 loader, not the `pi3` one**, so the disk is
  not bootable on a real Pi yet; QEMU boots the kernel collection and boot-args from an initrd instead (below).
* **Booting it.** `scripts/make-initrd-sdroot.sh <kernel> <boot-args.txt> <out.cpio>` packs just the collection and boot-args;
  `scripts/run-desktop-vm.sh <name> <sd.img> <initrd.cpio> [cocoa|none]` pads the card to a power of two and starts QEMU with
  `-drive if=sd`, a USB hub with a keyboard and a mouse behind it, and a serial socket. First boot reaches the login window in about
  two to three minutes of emulated time and the desktop about a minute and a half after the account is created.
* **First boot** asks for a password for the default account (the image has none); a throwaway test value was typed through the
  emulated USB keyboard, in the guest only.

Evidence: `evidence/MILESTONE-5-sd-card-mounted-console.log`, `MILESTONE-6-argon-loginwindow-from-sd.png`,
`MILESTONE-7-argon-desktop-from-sd.png`, `MILESTONE-8-argon-terminal-uname-from-sd.png` (`uname -a` typed into Terminal.app over USB).

### Debugging notes worth keeping

* Compositor `SIGBUS` at `_platform_memmove + 376`: the faulting instruction was `str q0, [x0]` to an 8-byte-aligned address, i.e. an
  alignment fault on **Device** memory. xnu's `pmap` maps `VM_WIMG_WCOMB` as Device-GRE when the physical address is outside DRAM,
  and the Pi's framebuffer is. Apple and Oryon cores tolerate it; a Cortex-A53 does not. QEMU's TCG reproduced it faithfully.
* QEMU's CPRMAN model does not set `CM_EMMCCTL.BUSY`, so poking the clock manager directly ("clock never started") fails there. The
  clock manager is not in the public datasheet either, so asking the firmware is the better path on real hardware as well.
* QEMU's GPIO model switches the SD slot from SDHOST to the EMMC controller when GPIO 48-53 are set to ALT3, as the real board does.
  QEMU patches `0002`-`0004` (SD on SDHCI by environment variable, SDHOST fixes) were **not needed** for this and are kept only as a record.

## Four CPUs (QEMU)

The image boots with `cpus=1` by default (the safe setting while there is no real hardware result); remove that boot-arg, or
use `cpus=4`, to run all four cores. In QEMU `hw.ncpu` and `hw.activecpu` read 4, the Argon desktop runs, and eight busy
processes showed about 2.6 CPUs of work with a load average of 3.6, so work really is scheduled across cores.

How it works:

* **Release.** The Pi firmware's stub parks cores 1-3 in a `wfe` loop that polls a 64-bit flag at physical `0xd8 + 8 * core` and
  branches to a non-zero value with the MMU off. QEMU's `raspi3b` copies that protocol. `PDArmCPU::startCPU` uses the existing
  mmu-off trampoline and writes its address there (`pd_bcm2837_spin_release` in `sleh.c`), then `sev`. If the device tree names
  `/psci` (TF-A under pftf UEFI) the existing PSCI `CPU_ON` path is used instead.
* **Interrupts.** The Pi 3 has no GIC. Each core's virtual-timer interrupt and mailbox 0 are routed to IRQ in the BCM2836
  ARM-local controller (`pd_bcm2837_cpu_setup`). The core number comes from `MPIDR_EL1` Aff0 because the local controller's
  registers are banked by it.
* **IPIs.** A scheduler IPI sets a bit in the target core's mailbox 0 (`0x40000080 + 0x10 * core`); the IRQ handler sees the
  mailbox source bit, writes the value back to the clear register (`0x400000C0 + 0x10 * core`) and calls `cpu_signal_handler`.
* **Linking.** The four `pd_bcm2837_*` functions exist as stubs in every arm64 kernel, so the shared platform kext links on all
  boards, and they are listed in `config/Unsupported.arm64.exports`. Without that export the kext's import resolved to nothing
  and the first call panicked.

Not verified: cores 1-3 on a real Pi. In particular the Cortex-A53's SMP coherency bit has to be set before the cores' caches are
shared; the stock firmware stub is expected to do that, nothing here checks it. If a real boot hangs after the
`PD-CPU: PSCI CPU_ON` lines, boot with `cpus=1`. Also untested: CPU hotplug and sleep, cluster-wide cache maintenance beyond what
the generic code does, and timing under real contention (QEMU runs the four cores on one host thread).

## What is and is not verified

Verified in QEMU: boot to shell (`uname -a`, `hw.ncpu` 1), serial and framebuffer consoles, 1920x1080 framebuffer,
timer interrupt routing, ramdisk root, mailbox USB power-on, root hub + hub + keyboard + mouse enumeration, report descriptors,
typed text reaching the shell and the Argon login window and Terminal.app through the USB path, SD card identification and reads,
GPT + ext4 root by UUID, launchd, loginwindow, neuswc CPU compositing, Dock, menu bar, Terminal.app. See `evidence/`.

The list below is for `pd-arm-pi3b`; GPU and Ethernet have moved on since, see above.

**Not verified / not done:**

* Real-hardware gaps are listed under [Real hardware](#real-hardware).
* Memory use and speed of the desktop on the board (llvmpipe, 1 GB): not measured.
* Cortex-A53 erratum 843419 (linker fix not applied), GPU acceleration (none: CPU compositing only), WiFi (shares the EMMC
  controller), audio, a battery-backed clock (the guest clock starts at 1 Jan 1970/2026).
* The ramdisk userland was not scanned for AES/SHA/PMULL instructions (the kernel collection was: none).
* Remaining noise: `crashreporterd` is killed by an `EXC_GUARD` repeatedly during boot, `com.apple.trustd.agent` fails to bootstrap,
  `pe_arm_map_interrupt_controller: failed to find the interrupt-controller`, `pe_arm_init_debug: failed to find cpu-debug-interface`,
  `gPanicBase is still not initialized`, launchd `os_assumes failure (code 0x2)`, `hw.model` reads `QEMU Virtual ARM64`.
  `PDBcm2835IC` still logs the BCM2835 base constant. None was investigated.
* Licence flag for maintainers: `bcm2835_emmc_bringup.[ch]` (restored from `20.5`) carries `SPDX-License-Identifier: GPL-2.0-or-later OR MIT`,
  not the project's `MPL-2.0 OR BSD-2-Clause`. It was not written here; decide whether to relicense or replace it before upstreaming.

The full list of Pi 3B specifics, each with its source and status, is in [`QUIRK-AUDIT.md`](QUIRK-AUDIT.md).

## Process notes

No disk was written to during this work. Build output stayed on the external volume. The loader and QEMU are separate
projects; their changes are carried here as patches. `docs/pi3b/` is documentation only and is not built.

## Desktop speed at 1080p (branch `pd-arm-pi3b-perf`)

Measured on the board at 1920x1080 on 2026-12-23, with timing switches `PD_DOCK_BENCH=1` (Dock) and
`PD_TYPE_BENCH=1` (Text Editor types into a maximised window by itself).

| | Before | After |
|---|---|---|
| One Dock redraw | 87 to 97 ms | 10 to 13 ms |
| Dock name label, each hover of a sweep | about 74 ms | only once the pointer rests (0.15 s) |
| Text Editor, drawing one typed character | 150 to 230 ms | 30 to 50 ms |
| Compositor CPU for that character | about 200 ms | about 110 ms |

* Dock: the shadow and bar are drawn once into a bitmap (they were 75 of the 87 ms).
* AppKit: a text change marks the changed paragraph, or from it down when lines move, not the whole text view.
  `setDocumentEdited:` does nothing when the value is unchanged (it redrew the whole window on every keystroke).
  Text Editor updates its status line when typing pauses: AppKit redraws the rectangle around all dirty parts, and a
  line at the top with the status at the bottom was the whole window.
* Held keys no longer pile up repeats in an app that is busy. **Not tried with a keyboard.**
* **GPU window buffers** (WindowServer, on by default, `ARGON_WS_DMABUF=0` to turn off): an ordinary window of 256 KB
  or more is drawn into V3D buffers that the compositor samples in place. Typing in the maximised editor, the
  compositor then uploaded nothing and took 69 to 81 ms of CPU a frame instead of 93 to 124; the editor's own draw time
  was about the same (45 to 53 ms).
* The pool is 192 MB and the desktop alone holds about 90 MB at 1080p. A buffer marked `VC4_PD_CREATE_SPARE` is given
  only while the pool keeps the named number of MB free (the window library asks for 56), else the window stays in
  shared memory. The compositor segfaults in vc4 Mesa when it is refused an allocation, which happened once with 128 MB
  and no reserve. Its texture cache still has no limit of its own.
* **Window dragging** (`PD_DRAG_BENCH=1`: Text Editor carries a 900x600 window in a circle, a Terminal behind it):
  from about 6.5 to about 18 frames a second, compositor CPU a frame from about 94 ms to 29 ms. Typing into the
  maximised editor went from 69 to 81 ms of compositor CPU a frame to about 35 ms. Three causes, all in neuwld's `gl.c`:
  * Mesa's vc4 samples a linear import through a tiled shadow that it copies again, whole, before **every draw call**
    that reads it (each rounded corner was one). An imported window is now drawn once a frame into the compositor's
    own texture.
  * A draw without a scissor makes vc4 load and store every tile of the screen. Each draw is now scissored.
  * One general shader did mask and tint work on every pixel. Plain copies and fills have their own.
  A composited frame was read back and looked right (orientation, shadows, corners). `swcsnap` draws on the CPU and
  leaves GPU buffer windows out of its picture.
* **Solid windows** (`ARGON_WS_OPAQUE=0` to turn off): AppKit tells WindowServer when a window draws every pixel,
  WindowServer declares an opaque region for ordinary windows with no blur or fade, and the compositor draws no shadow
  under it. A composited frame looked right, but **no speed change was measured**: the same drag, switched on and off
  twice each, took about 31 ms of compositor CPU a frame either way. It has **not been confirmed that the region
  reaches the compositor** (`WAYLAND_DEBUG=1` printed no `set_opaque_region`, not followed up).
* Left: the point above, and kernel job submission is still synchronous.
* AppKit compiles against the headers of the installed WindowServer package, so after `message.h` changes, rebuild that
  package first.
* A restart can be done without hands: `sudo shutdown -r`, then `sudo /usr/bin/desktop` over SSH (the image logs
  `user` in by itself). To boot to the login screen instead, see [Login screen](#login-screen-branch-pd-arm-pi3b-perf).
* The vc4 behaviour notes this was steered by were written by a second agent that read the GPL-2.0 Linux driver and
  passed on behaviour only, no code; the implementer read none of it. Its remaining suggestions are not done:
  asynchronous GPU jobs, write-combined buffers, page flipping.

## Display layers (branch `pd-arm-pi3b-perf`)

The VideoCore's display composites the desktop (`neuswc/libswc/layers_vc4.h`). Each window is a picture the firmware
holds and an element of its own, through the firmware's `DISP` VCHIQ service. Moving a window changes where its
element is and draws nothing. A changed window has only its changed rows composed (shadow and rounded corners, on the
CPU) and sent. On by default when `/dev/pdvchiq` is there; the boot-arg `argon_layers=0` turns it off. What goes
with it:

* AppKit's windows are shared memory, not V3D buffers (`pd-user-session` sets `ARGON_WS_DMABUF=0`, and pdvideo follows
  it). A program that draws its window with OpenGL does hand over V3D buffers, see [OpenGL in apps](#opengl-in-apps).
* `gpu_mem=128`. With 76 the firmware ran out of picture memory once a film played.
* The VCHIQ driver serves several processes, and a command and its bulk transfer go in one ioctl.
* WindowServer copies the changed rectangles of a window, not their bounding box, and NSTextView's caret redraws only
  itself. Each blink used to mark the whole text view.
* Zoom, the selection overlay, or no picture memory left put the screen back on the GPU path until it can return.

Measured on the board at 1920x1080 on 2026-12-24:

| | GPU composited | Layers |
|---|---|---|
| Window drag (`PD_DRAG_BENCH=1`) | about 20 frames a second | 52 to 60 |
| 704x470 film in a window | 24 fps | 24.2 fps, 22 to 27 dropped in 45 s |
| Compositor time for a typed character, maximised editor | about 35 ms CPU | 3 to 6 ms a frame |
| Compositor time for a Dock hover (`PD_DOCK_BENCH=1`) | not measured | 2 ms a frame (the Dock's own draw is 11 ms) |

Not 60 frames a second:

* The editor's own drawing of a typed character in a maximised window still takes 20 to 60 ms (AppKit).
* A change to a whole 1920x1080 window: copying and sending 8 MB takes some 70 ms (memory copies run at about
  600 MB/s), before the app's own drawing.

Not tried: a real pointer or keyboard (menus, dragging a window with a title strip the compositor draws, title
buttons), and many large windows at once.

## Memory (branch `pd-arm-pi3b-perf`)

With the 1080p desktop up (Dock, menu bar, Finder, a Terminal) the board had about 84 MB free. It now has about
345 to 360 MiB of 946 MiB, as `fastfetch` counts it. The goal was 400; it was dropped short of that.

| Change | What it gave back |
|---|---|
| Loader: the initrd the firmware parks at 128 MB stays usable RAM, so the kernel goes at 2 MB instead of 150 MB (`loader/xnu-loader-pi3.patch`) | 148 MB |
| PDDRMvc4: 32 MB of pool instead of 192, the rest allocated on demand up to the same 192 MB (since then 160 MB again, for [OpenGL in apps](#opengl-in-apps)) | most of what the desktop does not use |
| `gpu_mem=76` instead of 128 in `config.txt` (given back for the display layers below) | 52 MB |
| Dock draws no desktop behind Finder's (a lock in `$XDG_RUNTIME_DIR` tells it) | two full screen windows and a picture |
| WindowServer frees a still window's spare frames after 3 s | up to 16 MB per full screen window |
| loginwindow drains the decoded wallpaper | 16 MB |

The pool is for the buffers every job makes and drops. User buffers of 1 MB and more are allocated on their own
first: with them filling the pool, each job had to allocate its lists and dragging a window fell from 18 to 14
frames a second. As it is, the drag benchmark does about 20 frames a second at 28 ms of compositor CPU a frame,
and a 704x470 film plays at 24 fps. Not tried: films above 704x470 with `gpu_mem=76`, and many large windows at
once, where an allocation of contiguous memory could fail (mesa does not survive that).

The loader change is in `kernel8.img` on the card's boot partition, not in the kernel collection. The card keeps
`kernel8.img.prev` and `config.txt.gpu128`.

About This PureDarwin, Settings and `fastfetch` name the GPU as Broadcom VideoCore IV (found by its driver, it is
no PCI device), and the machine takes its name from the firmware's device tree instead of "PureDarwin Virtual
Machine".

## Drawing and text speed (branch `pd-arm-pi3b-perf`)

Onyx2D and AppKit changes, built with their usual flags, measured on the Pi 3B before and after:

| What | Before | After |
|---|---|---|
| 300 filled ellipses | 6.9 s | 0.47 s |
| Image scaled up to 1280x720, 4 times | 906 ms | 235 ms |
| 600 strings drawn at a point | 1.08 s | 0.68 s |
| 300 strings drawn in a rect | 1.10 s | 0.48 s |
| 5 app starts that measure one string | 19.3 s | 4.6 s |
| 10 characters typed into a 60 line text view | 0.97 s | 1.02 s (no gain) |

The causes: the rasteriser wrote every short edge into each pixel up to the right of the viewport;
Onyx2D never said which characters a font has, so AppKit searched every installed font (which also
means fallback fonts, Japanese for one, now work); each string was laid out again on every draw; kerning
was looked up in the font tables for every pair. Span blending, halving and bilinear scaling use NEON.
Against the old rendering only the right edge of shrunk images differs: the old span reader subtracted
from an unsigned width there and read pixels outside the row.

Building the system library and frameworks at `-O3` was tried and dropped: with libSystem optimised
`libcommonCrypto` returned zeros and crashed, and `libsystem_c` no longer exported `digittoint`.

On the card the previous binaries are kept as `Onyx2D.prefonts` and `AppKit.prefonts`.

## Scrolling (branch `pd-arm-pi3b-perf`)

A wheel step in System Information or Settings redrew the whole window: every string was laid out twice, preferences
were read again from disk, and Settings rebuilt its wallpaper banner on every step because the cache key held a
colour's description. Now:

* AppKit, CoreGraphics and CoreText are compiled with `-O2 -fno-strict-aliasing`. They had no `-O` flag.
* The two views move the pixels already on screen (`scrollRect:by:`) and draw only the uncovered strip. Wheel steps
  that queue up behind a draw are taken in one move. The Settings banner is redrawn once scrolling stops.
* AppKit keeps string sizes, skips strings outside the clip, and looks up each font's name once.

On the board, with a timer scrolling by itself: System Information went from about 2 to 21 steps a second, Settings from
2 to 13. `PD_NO_COPY_SCROLL=1` turns the pixel copy off; `PD_SETTINGS_TRACE=1` logs Settings' draw times. Activity,
Disks and Logs were not looked at.

## Wheel scrolling, selection and terminal output

Measured on the board at 1920x1080 on 2026-12-25 with injected wheel and mouse events, Terminal and Text Editor
maximised.

| | Before | After |
|---|---|---|
| Terminal, redraw of the whole 244x68 grid | about 350 ms | 35 to 45 ms |
| Terminal, redraw for one wheel step | the whole grid | 5 to 7 ms |
| Terminal, selection drag, frames while dragging | about 2 a second | about 30 |
| Terminal, `seq 2000` | 6.0 s | 1.3 s |
| libvterm, one line of output | 1.05 ms | 0.15 ms |
| Text Editor, processor time for 40 wheel notches in a second | 10.7 s | 1.9 s |

* Terminal draws runs of ASCII as glyphs, not one laid out string per run. It redraws the rows whose contents differ
  from what is on screen, and moves the pixels of rows that only moved. Output is looked at 30 times a second at most.
* libvterm is patched (`nix/pkgs/apps/patches/libvterm-ring-scroll.patch`): a full screen scroll turns a ring of rows
  and moves no cells.
* AppKit draws invalid rectangles that lie far apart one at a time, `NSLayoutManager` leaves out the runs outside what
  is redrawn, and wheel notches that queue behind a draw are taken in one move.
* The compositor composes a band on four cores, with NEON, and sends it from a second thread while the next is
  composed.
* `PD_TERM_TRACE=1` logs Terminal's draw times.

Still not 60 frames a second: a change to a whole 1920x1080 window takes the compositor about 50 ms, so a maximised
window scrolls at up to about 20 frames a second. Text Editor finishes about 2 s behind a fast flick of the wheel, and
takes about a minute to open a 3000 line file. **Not tried with a real mouse.**

## Login screen (branch `pd-arm-pi3b-perf`)

The Pi image boots to a text console: `nix/arm64.nix` writes `/etc/pd-boot-to-console`. Remove that file to boot to the
login screen. If `/Library/Preferences/com.apple.loginwindow.plist` names an `autoLoginUser`, that account is logged in
without asking; move the file away to be asked for the password.

Each key typed into the password field redrew the whole screen and rescaled the wallpaper: about 920 ms a key at 1080p.
The wallpaper is now built once at screen size and a key redraws the field alone: about 37 ms.

## Dock magnification (branch `pd-arm-pi3b-perf`)

After an app was launched and quit, the Dock stopped magnifying. AppKit told the window server about a window only on
`-close`, not when it was released. A window's number is its address, so the next window allocated there took over the
old surface. `-dealloc` now destroys it. On the board, magnification worked after 6 of 6 launch-and-quit cycles.

## Board and GPU names (branch `pd-arm-pi3b-perf`)

`sysctl hw.model` still says `QEMU Virtual ARM64` on the board. About This PureDarwin, Settings, `fastfetch` and System
Information read the board's name from the firmware's device tree (`pd,board-model`, `pd,board-compatible`) instead,
and name the GPU from its driver (`PDDRMvc4`). System Information's text report was checked, not its window for this.

## OpenGL in apps

Every app gets the vc4 Mesa from `/usr/lib` (`vc4GlArm64Bundle`): OpenGL ES 2.0 and OpenGL 2.1, which is all the
VideoCore IV does. Without the render node (`pdvc4=1` missing, QEMU) the same Mesa has llvmpipe. Before this the apps'
Mesa had no vc4 driver and only the compositor's did.

Measured on the board at 1920x1080 on 2026-12-25, windows composited as display layers, checked with screenshots:

| Program | What it draws through | Frames a second |
|---|---|---|
| `pdglwin 640 480` | Wayland and EGL, OpenGL ES 2.0 | 75 |
| `pdglwin 800 600` | the same | 52 |
| `pdglview 640 480` | `NSOpenGLView`, OpenGL 2.1 | 31 |
| `pdglview 640 480 10 layer` | the same in a layer-backed view | 13 |
| SuperTux, first level, 800x600 | SDL2, OpenGL ES 2.0 | about 17 to 27 |
| SuperTux, first level, 1920x1000 | the same | 5 to 8 |

`GL_RENDERER` is `VC4 V3D 2.1` in the first four. The two tests are in `src/Userspace/Tests/pdglwin`.

What it took:

* **Wrong clear colours.** The V3D takes the clear colours up at `TILE_RENDERING_MODE_CONFIG`, and the render list
  sent them after it: each frame was cleared to the colour of the job before, whoever's that was (16 of 16 frames
  wrong in a test that clears to a new colour each time, 0 of 16 after).
* **Display layers read V3D buffers.** The compositor maps a client's buffer and composes the layer from it. Clients
  are offered linear buffers only while layers are on (`dmabuf_gl.c`, neuwld's `gl.c`).
* **Buffers the V3D can use have to be in one piece**, it has no MMU, and Mesa crashes when one is refused. After a
  few minutes the kernel could not find 2 MB in one piece with 330 MB free. `PDDRMvc4` now takes 160 MB while it
  attaches; `pdvc4_mb=` in the boot-args sets another size (16 to 192). SuperTux needs 80 MB, 92 at 1920x1000. That
  memory is gone for everything else: the desktop has some 128 MB less free than under
  [Memory](#memory-branch-pd-arm-pi3b-perf). Two copies of SuperTux at once do not fit.
* **Cache maintenance on textures.** Every job cleaned every page of every texture it read, 7 ms of 17 MB in SuperTux.
  Mesa now drops its mapping of a texture it has filled (`mesa-vc4-darwin.patch`) and the driver leaves alone what
  nobody has mapped.

SuperTux (`nix/pkgs/apps/supertux.nix`, `/Applications/SuperTux.app`, 332 MB) is built for OpenGL ES 2.0, with its
OpenGL renderer and an 800x600 window as the defaults. "Fancy Effects", the ripples of water, are off: with them the
level ran at 5 to 9 frames a second. Joysticks and add-on downloads are not built in.

Where the time goes at 800x600: 12 ms of a frame is the V3D, the game takes 70% of a core and the compositor, which
copies each frame and sends it to the firmware, about as much.

Not tried: the game from a logged-in user's desktop (it was started with `open` and by hand in a root session), its
sound, a real keyboard, long play, other games, and OpenGL while a film plays.

## Measuring and testing on the board

There is no DTrace or `sample`. Built-in timers: `PD_DOCK_BENCH=1` (Dock), `PD_TYPE_BENCH=1` (Text Editor types by
itself), `PD_DRAG_BENCH=1` (Text Editor moves a window).

A rebuilt framework can be tried without installing it: copy its `.framework` directory somewhere such as `/tmp/fix`,
replace the binary inside, and start a program with `DYLD_FRAMEWORK_PATH=/tmp/fix`. Plain libraries take
`DYLD_LIBRARY_PATH`. Overriding `libSystem.B.dylib` that way trips an assertion in `dyld` even with an unchanged copy, so
it says nothing about the library being tested.

Before installing, keep the old binary beside the new one, and put the new one in place with `mv`, not by writing over
a file that is mapped.

## Not verified on this branch

* The desktop after logging in, with the drawing changes of the last section installed. Settings, System Information
  and Text Editor drew correctly before the restart, and the board booted to the login screen after it.
* Menus, window dragging by hand and title buttons with a real pointer under display layers.
* The speed changes on any board or architecture other than the Pi 3B.
