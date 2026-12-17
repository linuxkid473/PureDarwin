<!-- SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause -->
# Darwin 25 on the Raspberry Pi 3B (BCM2837): port notes

Branch `pd-arm-pi3b`, based on `main` at `2be95d0e3`.

## Status in one paragraph

Darwin 25.5.0 (`xnu-12377.121.6`, `RELEASE_ARM64_BCM2837`) boots to a zsh prompt on QEMU's emulated
`raspi3b`, and a USB keyboard works there through a new in-tree DesignWare OTG host driver. **None of it has run on a real
Raspberry Pi.** "Done" in this project means seen working on real hardware, so everything below is partial:
see [What is and is not verified](#what-is-and-is-not-verified).

## What was done

| Area | Change |
|---|---|
| xnu board support | New `BCM2837` board: `pexpert/arm64/BCM2837.h`, `board_config.h` block, `MASTER.arm64.bcm2837`, machine flags in `cmake/MakeInc.def.in` (`-mcpu=cortex-a53+nocrypto -mfix-cortex-a53-835769`), cache-line sizes in `proc_reg.h`, `SUN50I \|\| BCM2837` guards in `arm_init.c`, `model_dep.c`, `serial_console.c`. |
| Timer interrupt | `sleh.c`: the Pi 3 routes the ARM generic timer through the BCM2836 "QA7" local controller (0x40000000), not a GIC. The CNTV interrupt is enabled at boot and decoded from `IRQ_SOURCE` in `sleh_irq`. |
| DRAM base | `pmap.c`: DRAM starts at physical 0 on the Pi, so only a zero *size* is an error there. |
| Interrupt controller kext | `PDArmPlatformExpert` recognises the `bcm2837-io` arm-io node and starts `PDBcm2835IC` (not a GIC); `PDBcm2835IC` finds the peripheral base from the `ranges` property. |
| USB | New kext `PDDwcOtg`: DesignWare OTG host driver (DMA mode, polling thread) with its own tiny hub and HID stack, publishing a HID device into IOHIDFamily. See [USB driver](#usb-driver-pddwcotg). |
| Console | `pe_serial.c` (BCM2837 only): program PL011 115200 8N1 for the 48 MHz clock when the divisor is zero, and stop waiting on a TX FIFO that never drains. |
| Timebase | `pe_identify_machine.c` (BCM2837 only): fallback timebase 19.2 MHz instead of 24 MHz. `CNTFRQ_EL0` is still used first. |
| Nix | `nix/boards.nix` (`kcBase` for the 4K-page layout), `nix/pkgs/toolchain/kc-arm64-bcm2837.nix` (rewritten on the t8010 pattern), `nix/image-contents.nix` (`ramdisk-arm64-bcm2837`), `nix/arm64.nix` (kext install allow-list: add `PDDwcOtg.kext`). |
| SD driver | `PDBcm2835SD` restored from the `20.5` tag. **Not built, not wired into any collection, not ported to main's APIs.** It drives the Arasan EMMC controller; see the quirk audit for why the Pi 3B SD slot is on SDHOST. |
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
model gaps were not solved and that route was abandoned. They are kept for the record.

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

## What is and is not verified

Verified **in QEMU only**: boot to shell (`uname -a`, `hw.ncpu` 1), serial and framebuffer consoles, 1920x1080 framebuffer,
timer interrupt routing, ramdisk root, mailbox USB power-on, root hub + hub + keyboard enumeration, report descriptor,
typed text (`uname -a`, `echo USB-KBD-OK`) executed by the shell through the USB path. See `evidence/`.

**Not verified / not done:**

* Anything on a real Pi 3B. In particular **split transactions** (the LAN9514 hub is high-speed with the keyboard below it on a real
  board; QEMU's dwc2 model has none), the USB PHY configuration (kept from the core's reset state; `GUSBCFG` is logged at boot so
  a first run shows it), FIFO and AXI behaviour.
* The real boot path (firmware, then pftf UEFI, then `BOOTAA64.EFI`). Only QEMU's `-kernel` shortcut was run. `image-arm64-bcm2837`
  is unchanged.
* SD card boot (this image is ramdisk-root only), SMP (`cpus=1`), Cortex-A53 erratum 843419 (linker fix not applied).
* The ramdisk userland was not scanned for AES/SHA/PMULL instructions (the kernel collection was: none).
* Remaining boot warnings: `pe_arm_map_interrupt_controller: failed to find the interrupt-controller`,
  `pe_arm_init_debug: failed to find cpu-debug-interface`, `gPanicBase is still not initialized`, launchd
  `os_assumes failure (code 0x2)`, `hw.model` reads `QEMU Virtual ARM64`. `PDBcm2835IC` still logs the BCM2835 base constant.

The full list of Pi 3B specifics, each with its source and status, is in [`QUIRK-AUDIT.md`](QUIRK-AUDIT.md).

## Process notes

No disk was written to during this work. Build output stayed on the external volume. The loader and QEMU are separate
projects; their changes are carried here as patches. `docs/pi3b/` is documentation only and is not built.
