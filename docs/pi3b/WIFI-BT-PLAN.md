<!-- SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause -->
# Plan: Wi-Fi and Bluetooth on the Pi 3B, with native menus

Written 2026-12-23. Nothing here is implemented. Hardware facts marked **check** are from memory and must be confirmed
before code is written.

## Where it was left (2026-12-23)

Work stopped partway. The branch holds a first pass at phase 1 (an SDHOST backend for the SD card) and the start of
phase 2 (`PDBcm2835Wifi`, SDIO on the Arasan controller). **None of it has been built or run.** `PDBcm2835Wifi` has no
build files or Info.plist yet. Do not put a kernel from this branch on a card without testing the SD boot first.

## Start a session with this

Branch `pd-arm-pi3b-wifi-bt` from `pd-arm-pi3b-gpu-video`, in its own worktree. Read this file, `README.md`,
`QUIRK-AUDIT.md` and `DUALBOOT.md`. Rules that still hold: new code is MIT or BSD; check each file's licence before
reading it; do not read GPL-only drivers; test in QEMU where it can show anything; never claim a result that was not
seen on the board; no push unless asked.

## What already exists

| Layer | State |
|---|---|
| Wi-Fi menu (`MenuBar/WiFiMenu.m`) and Settings pane | written; the menu hides when there is no Wi-Fi interface |
| `wifiutil` / `pdwifi` | joins and scans through `apple80211` ioctls; `wifiutil` is in the images |
| `IO80211Family` | OpenBSD `net80211` with the `apple80211` ioctls |
| `pdbluetoothd`, `btutil` | Bluetooth **LE** HID host on Apache NimBLE. It talks to `PDUSBBluetooth`, which is built for x86 only. Check that the daemon builds for arm64 and is in the Pi image |
| Bluetooth menu and Settings pane | **none** |

So Wi-Fi needs drivers and no new interface; Bluetooth needs a transport and an interface.

## The hardware (check all of it)

* One Broadcom/Cypress BCM43438: Wi-Fi over SDIO, Bluetooth over a UART, shared antenna.
* The SD card uses the Arasan EMMC controller today (`PDBcm2835SD`), which is the one wired to the Wi-Fi chip. The card
  has to move to the other controller, SDHOST, first.
* The Bluetooth half uses UART0 (PL011), which is where the serial console is configured.
* Power-on lines for both halves are on the firmware's GPIO expander, set through the mailbox.
* Both halves need firmware files loaded by the driver. Their licence allows redistributing the binaries but they are
  not open source: copy them from the Raspberry Pi OS already on the card, and do not commit them.

## Phase 0: hardware facts from documentation (no baseline run)

The owner decided not to record the chip under Raspberry Pi OS first. Take the facts marked **check** from public
documentation (datasheets, Raspberry Pi documentation, permissively licensed drivers), note the source of each, and
iterate on the board until it works. Recording the running system stays an option if something cannot be found that way.

## Phase 1: SD card on SDHOST

* New driver or a second backend in `PDBcm2835SD`. Candidate reference: FreeBSD's `bcm2835_sdhost` (**check** that it
  exists and is BSD licensed). QEMU `raspi3b` models SDHOST, so this can be booted there.
* This is the boot device. Keep the Arasan path behind a boot-arg until SDHOST has booted the board many times.
* Done when: the board boots and writes files from SDHOST, and speed is no worse (measure before and after).

## Phase 2: SDIO on the freed Arasan controller

SDIO commands (CMD5, CMD52, CMD53), the card interrupt, GPIO 34-39 and the chip's power line. Done when the driver reads
the chip ID over SDIO.

## Phase 3: Wi-Fi

* The chip is "FullMAC": its own firmware does the 802.11 work. Candidate to port: OpenBSD `bwfm` (`bwfm.c` and
  `if_bwfm_sdio.c`, believed ISC, **check**). It already sits on OpenBSD's `net80211`, which is what
  `IO80211Family` is built from.
* Upload firmware and NVRAM, bring up `en1`, map scan, join and WPA2 onto the `apple80211` requests `pdwifi` sends.
* Done when: the menu appears by itself, lists networks, joins one with a password, gets an address, survives a reboot,
  and Ethernet still works. Report throughput.

## Phase 4: Bluetooth transport (independent of phases 1 to 3)

* Move any serial console to the mini UART.
* New kext: HCI over UART (H4) on PL011, offering the **same user client** as `PDUSBBluetooth`
  (`PDBluetoothHCI.h`), so `pdbluetoothd` needs no change to its transport logic. Load the chip's patch file, then
  raise the baud rate.
* Done when: `btutil` scans and pairs a Bluetooth LE keyboard or mouse, and it types or moves after a reboot.

## Phase 5: Bluetooth in the menu bar and Settings

`BluetoothMenu.m` beside `WiFiMenu.m`: switch, paired devices with state, nearby devices, pairing code prompt, a link to
a Settings pane. It talks to `pdbluetoothd` (see `pdbt_xpc.h`). Like the Wi-Fi menu, it hides without hardware.

## Decisions for the owner

* **LE only or also classic?** `pdbluetoothd` does LE HID. Classic keyboards and mice, and any audio device, need a
  classic stack, which is a much larger job (and audio needs a sound driver, which the port does not have).
* **Firmware files:** copied per card from Raspberry Pi OS (recommended), or shipped in the image with their licence.

## How to split the work

Two sessions can run at once, on separate branches: phases 1 to 3 (storage, then Wi-Fi) and phases 4 and 5
(Bluetooth). They meet only in `kc-arm64-bcm2837.nix` and the image recipe.

## Testing

QEMU has no BCM43438, so drivers are tested there against small stand-ins (as was done for VCHIQ) and finally on the
board. On the board, Ethernet and SSH already work: files can be swapped over SSH without moving the card. Replacing the
kernel that way (mounting the boot partition from PureDarwin) has not been tried.
