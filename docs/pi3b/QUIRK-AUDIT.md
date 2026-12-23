# Raspberry Pi 3B quirk audit (status as of 2026-12-17)

Legend: VERIFIED-EMU = seen working in patched QEMU raspi3b only. DOC = checked against public documentation, nothing run on a Pi.
UNVERIFIED = needs real hardware. No row below is "done" in the handoff sense (seen working on a real Pi 3B).

| # | Quirk | Evidence / action | Status |
|---|-------|-------------------|--------|
| 1 | Peripherals at ARM phys 0x3F000000 (bus 0x7E000000), USB 0x3F980000, mailbox 0x3F00B880, local ctl 0x40000000 | BCM2835 + BCM2836 datasheets (refs/docs), stock bcm2710-rpi-3-b DT `ranges`. Driver hardcodes USB/mailbox addresses (fine for Pi 3B/3B+, not for other boards) | DOC |
| 2 | DMA masters need bus addresses; 0xC0000000 alias = uncached | Datasheet. PDDwcOtg uses an uncached physically-contiguous buffer and `(phys & 0x3FFFFFFF) \| 0xC0000000`; framebuffer address from mailbox is masked `& 0x3FFFFFFF` in the loader | VERIFIED-EMU (QEMU needed a patch to return bus alias) |
| 3 | USB controller needs powering through the firmware mailbox (property tag 0x28001, device 3) | raspberrypi/firmware mailbox wiki (refs/docs). Driver does it, QEMU answers state=1 | VERIFIED-EMU |
| 4 | Core is Synopsys DWC OTG with internal DMA, 8 host channels, dynamic FIFO RAM, GAHBCFG[4:1] repurposed (AXI burst/wait-for-writes) | BCM2835 datasheet. Driver sets DMAEN + bit 4, FIFOs programmed. QEMU reports 8 channels | VERIFIED-EMU (register sequence); real FIFO/AXI behaviour UNVERIFIED |
| 5 | Keyboard is behind the on-board LAN9514 high-speed hub, so a FS/LS keyboard needs split transactions | Stock DT (usb1@1 hub child). Split code written from USB 2.0 sec 8.4.2 and FreeBSD (BSD-2-Clause) behaviour. Full-speed keyboard and mouse enumerate and give input on a real Pi 3B; a stuck Enter key was fixed (software data toggle + SET_IDLE) | VERIFIED on Pi 3B |
| 6 | PHY configuration after core reset | Core reset state kept (FreeBSD sets PHY explicitly per config, no Pi default found). Driver now logs GUSBCFG so a first run on a real Pi shows it on screen | UNVERIFIED |
| 7 | UART0 (PL011) belongs to Bluetooth by default; GPIO14/15 carry the mini UART, which is off unless enabled | Raspberry Pi docs PR / Gentoo wiki. User has no UART anyway; console is the framebuffer | DOC |
| 8 | PL011 may be left disabled with a zero baud divisor, so the TX FIFO never drains and xnu's unbounded `while(!transmit_ready)` would hang the boot | FIXED in pexpert/arm/pe_serial.c (BCM2837 only): program 115200 from a 48 MHz clock if both divisors are 0, and drop characters after ~1M full-FIFO polls. Boot in QEMU unaffected | FIX BUILT, boots in QEMU; hang itself UNVERIFIED on Pi |
| 9 | Arch timer: crystal 19.2 MHz; CNTFRQ_EL0 set by firmware stub | Leiradella Pi stubs write-up + MediaTek ATF rpi3 BL1 commit say 19.2 MHz; one seL4 thread says 54 MHz (unresolved, likely Pi 4). xnu uses CNTFRQ_EL0 first (QEMU gives 62.5 MHz, so that path is live); fallback changed 24 MHz -> 19.2 MHz for BCM2837 | DOC (fallback only) |
| 10 | BCM2837 Cortex-A53 has no crypto extensions | Reports of Pi 3 /proc/cpuinfo flags (fp asimd evtstrm crc32 cpuid); a 2016 Debian thread disputes whether the instructions trap. Static scan of the built kernel collection for AESE/AESD/AESMC/AESIMC/PMULL: none; 4 SHA-pattern hits are data. xnu reports FEAT_AES/SHA = 0. Userland (ramdisk) NOT scanned | VERIFIED-EMU (kernel only) |
| 11 | Cortex-A53 errata 835769 / 843419 | Kernel built with -mfix-cortex-a53-835769 (Arm erratum notice, cat. A). 843419 is a linker fix; kc/ld64 does not apply it | 835769 DOC; 843419 NOT handled |
| 12 | Pi 3B SD card is on SDHOST (GPIO48-53), WiFi on the Arasan EMMC | Linux bcm2837-rpi-3-b.dts comments (sdhost for SD, sdhci for SDIO WiFi). The datasheet we have documents only the Arasan EMMC, so the driver switches GPIO 48-53 to ALT3 (documented) and uses the EMMC controller, with the base clock from the firmware mailbox (tags 0x38001/0x30002). Card found, read and mounted as ext4 root in QEMU | VERIFIED on Pi 3B (firmware reports 200 MHz, 64 GB card mounted as root); WiFi unavailable while in use |
| 13 | Secondary cores are parked by the firmware stub on a spin table (0xd8 + 8*core) unless TF-A provides PSCI | QEMU's raspi board copies the stub's protocol. Cores 1-3 released, per-core timer IRQ and mailbox IPIs implemented, 4 CPUs scheduling work and the desktop running in QEMU. A53 SMP-enable (coherency) not checked; default boot-args still `cpus=1` | VERIFIED-EMU; a real Pi 3B boots and runs the desktop with `cpus=1` removed, core count not checked |
| 14 | Interrupt routing: GPU/USB IRQ 9 on armctrl (0x7E00B200), timers on QA7 local controller | PD-QA7 timer route works in QEMU (CNTV). USB driver polls, no IRQ needed. PDBcm2835IC log still prints a wrong base constant | VERIFIED-EMU (timer) |
| 15 | Boot path on real hardware | Firmware loads the `pi3` loader Image and an initrd (`scripts/make-sdcard-boot.sh`), no UEFI. The pftf UEFI + BOOTAA64.EFI route is still untried | VERIFIED on Pi 3B (direct route) |
| 16 | Write-combined mappings of non-DRAM memory (the GPU framebuffer) must be Normal Non-Cacheable on a Cortex-A53 | xnu's pmap used Device-GRE; the compositor took SIGBUS (alignment fault, `str q0,[x0]` in memmove). Fixed in `pmap.c` for BCM2837; the same reasoning is the one Linux's `pgprot_writecombine` follows | VERIFIED-EMU (fault reproduced and fixed in QEMU) |
| 17 | The clock manager (CPRMAN) is not in the public datasheet; EMMC clock is owned by the firmware | The driver asks the firmware (mailbox clock id 1) and only falls back to the old direct programming. QEMU's CPRMAN also does not model the BUSY bit | VERIFIED-EMU (mailbox path); real firmware answer UNVERIFIED |
| 18 | Kernel collection kext order: a superclass is resolved only from kexts listed earlier | Found by a postModLoad data abort with PDIOSurface and PDBcm2835SD listed before IOGraphicsFamily/IOStorageFamily; fixed in `kc-arm64-bcm2837.nix` | VERIFIED-EMU |
| 19 | The nix disk image ESP carries the generic arm64 loader, not the `pi3` one, and the Pi 3 boot ROM needs an MBR | `scripts/make-sdcard-boot.sh` adds the firmware files and a hybrid MBR after the build; the nix image itself is unchanged | WORKAROUND |
| 20 | No battery-backed clock on the Pi | Guest time starts at the epoch; the desktop shows 1 Jan. Wired Ethernet works now (row 24); setting the clock over NTP was not tried | NOT done |
| 21 | Kernel symbols a kext links against must be in `config/Unsupported.arm64.exports` | The `pd_bcm2837_*` hooks were first missing there; the kext's stub bound to nothing and the boot CPU panicked on the first call (panic caller = return address after the call) | VERIFIED-EMU |
| 22 | DC ZVA and unaligned accesses fault on Device memory (USB DMA buffer) | Panic on the real Pi, not in QEMU. Buffer now write-combined | VERIFIED on Pi 3B |
| 23 | Firmware USB power-on takes about 540 ms, and the property mailbox is shared between drivers | Watch the response word in the buffer, wait up to 3 s | VERIFIED on Pi 3B; mailbox access is still not locked between kexts |
| 24 | The Ethernet is a LAN9514 USB function with no EEPROM | MAC address from mailbox tag 0x00010003; FreeBSD `if_smsc` order of bring-up | VERIFIED on Pi 3B (DHCP, ping) |
| 25 | The V3D is powered through mailbox tag 0x38030, domain 11; `ENABLE_QPU` (0x30012) is refused and `IDENT0` reads 0xdeadbeef until powered | Photos of the board's screen | VERIFIED on Pi 3B |
| 26 | The V3D is not coherent with the CPU's caches, and write-combined kernel mappings do not make it so | Clean and invalidate around each job | VERIFIED on Pi 3B |
| 27 | The firmware has a hardware cursor (tags 0x8010, 0x8011), 64x64 ARGB | `PDDRMvc4` cursor ioctl | VERIFIED on Pi 3B |

## Added on `pd-arm-pi3b-gpu-video` (2026-12-23)

| Quirk | Source | Status |
|---|---|---|
| Video decode is reached through VCHIQ (shared memory, doorbells, mailbox channel 3) and the firmware's `mmal` service | FreeBSD vchiq and Raspberry Pi `userland` (BSD) | decodes on the board; output not compared |
| `gpu_mem` must be raised for the decoder (76 used) | Raspberry Pi documentation | set on the card; a 704x470 film played at 76, larger films not tried |
| Mailbox tag `0x0004800e` waits for the vertical blank | general knowledge of the firmware interface, not in the public wiki list | not confirmed on the board |
| Reading an uncached buffer is slow (about 56 MB/s), which limited the VCHIQ bulk receive. The buffer is cached and cleaned around each transfer | timed on the board (the old buffer); ARM cache maintenance rules | the cached buffer is **not booted** |
| `ril.isp` takes the decoder's opaque pictures passed on by the host | Raspberry Pi `userland` (BSD), tried | works on the board |
