# HuaweiSMC

Companion kext for a **Huawei MateBook 16 (Ryzen 7 5800H) Hackintosh**. Version 0.2.4 is an early step towards fans, temperatures and charger watts as SMC keys, a native keyboard backlight and Huawei hotkeys on macOS.

It replaces **PWRBNotify**: the power-button code is included unchanged.

## What 0.2.4 does

| Feature | Where |
|---|---|
| Power button (short press = sleep, hold = shutdown dialog) | kext, same as PWRBNotify 1.0 |
| Globe key: tap **Fn** on its own (default) or **Fn+F10** | kext |
| Fn-lock follows *Use F1, F2, etc. keys as standard function keys* | kext |
| Keyboard backlight timeout and mic LED settable from Terminal (the level is status-only: the EC ignores writes, also through Huawei's own `SLIV`) | kext + `hwsmc` tool |
| Mic mute on **Fn+F7**, mic LED follows the mute state | `hwsmc` helper |
| Airplane mode on **Fn+F9** (Wi-Fi + Bluetooth off, restored after) | `hwsmc` helper |
| Slow-charger notification (event 0x296) | `hwsmc` helper |
| Fans, temperatures, charger watts, backlight, Fn-lock in ioreg every 5 s | kext (not SMC yet) |

### Fn-lock and the macOS setting

| macOS "Use F1, F2… as standard function keys" | EC Fn-lock | Huawei PC Manager name |
|---|---|---|
| On | 0 (LED off) | Prioritise functions |
| Off | 1 (LED on) | Prioritise hotkeys |

### How the Fn tap works

A lone Fn tap makes the EC flip its Fn-lock bit and sends nothing else. The kext checks that bit on the power button's existing 100 ms timer (no extra timer, no extra wakeups). When the bit flips, it puts it back and sends a Globe key press. The F-row stays in the mode it had at boot.

After sleep, if the EC changed the bit, the kext quietly restores it without sending Globe.

## Settings (Info.plist, `HuaweiWMI` personality)

| Key | Values | Default |
|---|---|---|
| `GlobeKey` | `FnTap`, `HuaweiKey`, `Off` | `FnTap` |
| `Diagnostics` | `true` / `false` | `true` |
| `FnLockSync` | `true` / `false` | `true` |
| `Controls` | `true` / `false` (accept settings from `hwsmc`) | `true` |
| `Events` | `true` / `false` (send events to the helper) | `true` |

With `HuaweiKey` or `Off`, the Fn-lock bit is never read every tick (it is only written when the macOS setting changes and once after wake).

## The `hwsmc` helper

A small command-line program that also runs as a LaunchAgent. It has no window and does not poll: it waits for kext events and CoreAudio change notifications.

Install: `bash helper/install-helper.sh` (copies `hwsmc` to `/usr/local/bin` and loads the LaunchAgent). Remove: `bash helper/uninstall-helper.sh`. Log: `~/Library/Logs/hwsmc.log`.

```
hwsmc status                 what the kext reports
hwsmc kbdtimeout 0|5|10|15|30|60|300   backlight timeout in seconds (0 = never)
hwsmc micled 0|1             mic LED
hwsmc mic                    toggle mic mute (same as Fn+F7)
hwsmc airplane               toggle airplane mode (same as Fn+F9)
```

## Build

Push to GitHub. The workflow builds on `macos-26-intel` with [MacKernelSDK](https://github.com/acidanthera/MacKernelSDK), compiles the SSDT with `iasl`, and uploads `HuaweiSMC.zip` (kext, `SSDT-HWSMC.aml` and the `helper` folder).

## Install

1. Remove **PWRBNotify.kext** from `EFI/OC/Kexts` and its `Kernel → Add` entry. Both must not be loaded together.
2. Copy `HuaweiSMC.kext` to `EFI/OC/Kexts/` and add it under `Kernel → Add`:
   - `BundlePath`: `HuaweiSMC.kext`
   - `ExecutablePath`: `Contents/MacOS/HuaweiSMC`
   - `PlistPath`: `Contents/Info.plist`
3. Copy `SSDT-HWSMC.aml` to `EFI/OC/ACPI/` and add it under `ACPI → Add`.
4. Reboot.

## Verify

```
hidutil list | grep HuaweiSMC
ioreg -r -c HuaweiSMCPowerButton -l -w0 | grep -E '"(build|gpio-mapped|presses|releases)"'
ioreg -r -c HuaweiSMCWMI -l -w0 | grep -vE 'IOReportLegend|DeviceUsagePairs'
log show --last 10m --predicate 'eventMessage CONTAINS "HuaweiSMC"'
```

In the `HuaweiSMCWMI` output, look for `ssdt-hwsmc = Yes`, `globe-mode`, `fan-left-rpm`, `charger-watts`, `temperatures-c`, `kbd-backlight-timeout` and the `events-*` counters.

## How the kext talks to the EC (0.2.3)

The kext reads and writes EC registers directly through macOS's own EC driver
(`readAddressSpace` / `writeAddressSpace` on the `PNP0C09` device). Earlier
versions went through helper methods in `SSDT-HWSMC`, but after a wake every
value returned by those methods went bad, while the firmware's own methods kept
working.

`SSDT-HWSMC.aml` is now **optional**. If it is installed, the kext calls one of
its methods every 5 s only as evidence (`ssdt-probe-ping`: 23130 = fine, 0 =
the SSDT problem is back after a wake).

EC0 sits under `PCI0/LPC0` and is registered after the kext starts, so the
kext keeps looking for it once a second (0.2.4); until then the Fn tap uses the
SSDT path if it is installed. `hwsmc status` shows `ec-direct`, `ec-path`,
`ec-found-after-tries` and, under
`acpi-calls`, the counts and last result for `ECread` / `ECwrite`.

## Requirements

- macOS 26 (build 25G241), SMBIOS `MacBookPro16,2`, OpenCore
- `SSDT-HWSMC.aml` is optional since 0.2.3 (diagnostics only)

## Disclaimer

Machine-specific: GPIO address, EC fields and WMI event codes come from this laptop's firmware. Use at your own risk.

## Credits

- [Acidanthera](https://github.com/acidanthera/MacKernelSDK) – MacKernelSDK
- Apple – IOKit and IOHID
- Linux `huawei-wmi` driver – reference for the Huawei WMI interface
- Built with Claude (Anthropic) as AI contributor
