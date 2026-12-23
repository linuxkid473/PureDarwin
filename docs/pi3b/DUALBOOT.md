<!-- SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause -->
# Dual boot: PureDarwin and Raspberry Pi OS on one card

One 64 GB card (62534975488 bytes) with a text menu at power-on. PureDarwin has been started from the menu on the board.
Raspberry Pi OS has not been re-checked since the last PureDarwin update.

## Partitions

| GPT | First sector | Holds |
|---|---|---|
| 1 | as in the PureDarwin image | firmware, `u-boot.bin`, `boot.scr`, the menu |
| 2 | 526336 | PureDarwin root (ext4), about 16 GB |
| 3 | 31250432 | Raspberry Pi OS boot (FAT) |
| 4 | 32299008 | PureDarwin boot: its own `config.txt`, loader and `initrd.cpio`. **New kernels go here.** |
| 5 | 32823296 | Raspberry Pi OS root (ext4), the rest of the card |

The MBR is hybrid, so that the Pi firmware can find the FAT partitions.

## How the menu starts a system

U-Boot (GPL-2.0, supplied by whoever makes the card; no part of it is in this repository) runs
[`scripts/dualboot/boot.cmd`](scripts/dualboot/boot.cmd). Each choice writes the wanted partition number into the
BCM2837 `PM_RSTS` register and resets through the watchdog, and the firmware then boots that partition as if it were the
only one. The number's bits go into bits 0, 2, 4 and so on: partition 3 is `0x5`, partition 4 is `0x10`.

`config.txt` on partition 1:

```
arm_64bit=1
kernel=u-boot.bin
hdmi_force_hotplug=1
disable_overscan=1
force_turbo=1
hdmi_group=1
hdmi_mode=4
enable_uart=1
```

## Making one

1. `scripts/dualboot/mkscr.py boot.cmd boot.scr` wraps the menu script for U-Boot.
2. Put `u-boot.bin`, `boot.scr`, the `pi3` loader as `pd-loader.img` and the `config.txt` above on a copy of partition 1.
3. Cut a Raspberry Pi OS image into its boot and root partitions. Set `root=PARTUUID=` in `cmdline.txt` and both
   entries in `/etc/fstab` to the GUIDs that `layout.py` assigns, and remove `resize` from `cmdline.txt`.
4. Write Pi OS boot to sector 31250432, PureDarwin's original boot partition to 32299008 and Pi OS root to 32823296.
5. `scripts/dualboot/layout.py <disk> <bytes> --check`, then without `--check`, writes the GPT and hybrid MBR.
6. Write the menu partition last, so the card boots as before until everything else is in place.

`layout.py` expects a PureDarwin card already on the disk (boot partition of 524288 sectors, root ending below sector
31250432). Its sector numbers are for this card size.

## Do not

* Do not write a whole PureDarwin image to this card: it erases Raspberry Pi OS.
* Do not put a kernel on partition 1: that replaces the menu with a direct boot.
