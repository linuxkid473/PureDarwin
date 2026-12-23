# SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause
setenv bootmenu_0 'PureDarwin=run pd'
setenv bootmenu_1 'Raspberry Pi OS=run pios'
setenv bootmenu_delay 8
# each choice restarts the Pi and has the firmware boot that system's own partition (PM_RSTS holds its number,
# then the watchdog resets), so both start exactly as they would on a card of their own
setenv pd 'echo Restarting into PureDarwin; mw.l 0x3f100020 0x5a000010; mw.l 0x3f100024 0x5a00000a; mw.l 0x3f10001c 0x5a000020; sleep 5'
setenv pios 'echo Restarting into Raspberry Pi OS; mw.l 0x3f100020 0x5a000005; mw.l 0x3f100024 0x5a00000a; mw.l 0x3f10001c 0x5a000020; sleep 5'
bootmenu 8
