# HuaweiSMC

Companion kext for a **Huawei MateBook 16 (Ryzen 7 5800H) Hackintosh**. Version 0.3 adds fans and EC temperatures as SMC keys (VirtualSMC plugin), on top of Huawei hotkeys, Fn-lock and the Globe key.

It replaces **PWRBNotify**: the power-button code is included unchanged.

## What 0.3.7 does

| Feature | Where |
|---|---|
| Power button (short press = sleep, hold = shutdown dialog) | kext, same as PWRBNotify 1.0 |
| Globe key: tap **Fn** on its own (default) or **Fn+F10** | kext |
| Fn-lock follows *Use F1, F2, etc. keys as standard function keys* | kext |
| Keyboard backlight timeout and mic LED settable from Terminal (the level is status-only: the EC ignores writes, also through Huawei's own `SLIV`) | kext + `hwsmc` tool |
| Mic mute on **Fn+F7**, mic LED follows the mute state | `hwsmc` helper |
| Airplane mode on **Fn+F9** (Wi-Fi + Bluetooth off, restored after) | `hwsmc` helper |
| Slow-charger notification (event 0x296) | `hwsmc` helper |
| Huawei key (**Fn+F10**): status notification (battery, charger, mode, CPU, fans, charge limit); will open the HuaweiSMC app once it exists. Ignored when `GlobeKey` is `HuaweiKey` | `hwsmc` helper |
| Performance mode needs at least 20% battery, as in PC Manager | `hwsmc` helper |
| Fan speeds and DDR / mainboard temperatures as SMC keys (Stats, iStat) | kext (VirtualSMC plugin) |
| Fans, temperatures, charger watts, backlight, Fn-lock, charge thresholds in ioreg every 5 s | kext (`Diagnostics`) |
| The same snapshot once on request (`HWSMC-Refresh`), used by the helper, so it works with `Diagnostics` off | kext |

### Fn-lock and the macOS setting

| macOS "Use F1, F2… as standard function keys" | EC Fn-lock | Huawei PC Manager name |
|---|---|---|
| On | 0 (LED off) | Prioritise functions |
| Off | 1 (LED on) | Prioritise hotkeys |

### How the Fn tap works

**0.3.7 test:** after a Globe tap the EC can stay in hotkey mode even though
the Fn-lock bit was put back, until an Fn+F-key combo is pressed. `hwsmc fnfix
0|1|2|3` switches between ways of undoing the tap, live (not saved; `FnFix` in
Info.plist sets the default): 0 = put the bit back at once (old), 1 = put it back
500 ms later, 2 = leave the bit, flip FNMD (bit 0) instead, 3 = put it back, then
flip FNMD and back. None of 0-3 fixed it (0.3.6 results).

**0.3.7 test:** `hwsmc fnfix 4` sends Globe on a tap and writes nothing; `hwsmc
fnbits 0..3` then sets bit 0 (FNMD) and bit 1 (FNLE) by hand, to map what the
EC does in the state a tap leaves it in.

A lone Fn tap makes the EC flip its Fn-lock bit and sends nothing else. The kext checks that bit on the power button's existing 100 ms timer (no extra timer, no extra wakeups). When the bit flips, it puts it back and sends a Globe key press. The F-row stays in the mode it had at boot.

After sleep, if the EC changed the bit, the kext quietly restores it without sending Globe.

## SMC keys (0.3)

| Key | Type | Value |
|---|---|---|
| `FNum` | ui8 | 2 |
| `F0Ac`, `F1Ac` | fpe2 | left / right fan rpm |
| `F0Mn`, `F1Mn` | fpe2 | 0 (the fans can stop) |
| `F0Mx`, `F1Mx` | fpe2 | `FanMaxRPMLeft` / `FanMaxRPMRight` (default 4500 / 4400, measured in performance mode) |
| `TM0P` | sp78 | DDR temperature (EC 0x17) |
| `Tm0P` | sp78 | mainboard temperature (EC 0x19) |

CPU, battery and GPU temperatures are not duplicated: AMDRyzenCPUPowerManagement,
SMCBatteryManager and SMCRadeonSensors already publish them.

VirtualSMC may read keys from inside a spinlock, where the EC can't be accessed,
so the kext keeps a cache: refreshed every 2 s while an app has read a key in the
last 10 s, otherwise every 30 s (6 EC byte reads each time). The fans can only
be read, not controlled (the firmware has no fan control interface).

The kext now needs **Lilu** and **VirtualSMC** loaded before it (OpenCore
`Kernel → Add` order: Lilu, VirtualSMC, ..., HuaweiSMC).

## Settings (Info.plist, `HuaweiWMI` personality)

| Key | Values | Default |
|---|---|---|
| `GlobeKey` | `FnTap`, `HuaweiKey`, `Off` | `FnTap` |
| `Diagnostics` | `true` / `false` | `true` |
| `FnLockSync` | `true` / `false` | `true` |
| `Controls` | `true` / `false` (accept settings from `hwsmc`) | `true` |
| `Events` | `true` / `false` (send events to the helper) | `true` |
| `SMCKeys` | `true` / `false` (VirtualSMC plugin) | `true` |
| `FanMaxRPMLeft`, `FanMaxRPMRight` | 1000-10000 (reported fan maximum; `FanMaxRPM` sets both) | `4500`, `4400` |

With `HuaweiKey` or `Off`, the Fn-lock bit is never read every tick (it is only written when the macOS setting changes and once after wake).

## The `hwsmc` helper

A small command-line program that also runs as a LaunchAgent. It has no window and does not poll: it waits for kext events and CoreAudio change notifications.

Install: `bash helper/install-helper.sh` (copies `hwsmc` to `/usr/local/bin` and loads the LaunchAgent). Remove: `bash helper/uninstall-helper.sh`. Log: `~/Library/Logs/hwsmc.log`.

```
hwsmc status                 what the kext reports
hwsmc kbdtimeout 0|5|10|15|30|60|300   backlight timeout in seconds (0 = never)
hwsmc micled 0|1             mic LED
hwsmc chargelimit off|50..100  kext-enforced charge limit (see below)
hwsmc perf on|off|status       Huawei performance mode
hwsmc mic                    toggle mic mute (same as Fn+F7)
hwsmc airplane               toggle airplane mode (same as Fn+F9)
```

## Build

Push to GitHub. The workflow builds on `macos-26-intel` with [MacKernelSDK](https://github.com/acidanthera/MacKernelSDK) and the [Lilu](https://github.com/acidanthera/Lilu) / [VirtualSMC](https://github.com/acidanthera/VirtualSMC) SDK headers, and uploads `HuaweiSMC.zip` (kext and the `helper` folder).

## Install

1. Remove **PWRBNotify.kext** from `EFI/OC/Kexts` and its `Kernel → Add` entry. Both must not be loaded together.
2. Copy `HuaweiSMC.kext` to `EFI/OC/Kexts/` and add it under `Kernel → Add`:
   - `BundlePath`: `HuaweiSMC.kext`
   - `ExecutablePath`: `Contents/MacOS/HuaweiSMC`
   - `PlistPath`: `Contents/Info.plist`
3. Reboot. (Versions up to 0.2.4 used `SSDT-HWSMC.aml`; remove it and its `ACPI → Add` entry.)

## Verify

```
hidutil list | grep HuaweiSMC
ioreg -r -c HuaweiSMCPowerButton -l -w0 | grep -E '"(build|gpio-mapped|presses|releases)"'
ioreg -r -c HuaweiSMCWMI -l -w0 | grep -vE 'IOReportLegend|DeviceUsagePairs'
log show --last 10m --predicate 'eventMessage CONTAINS "HuaweiSMC"'
```

In the `HuaweiSMCWMI` output, look for `ssdt-hwsmc = Yes`, `globe-mode`, `fan-left-rpm`, `charger-watts`, `temperatures-c`, `kbd-backlight-timeout` and the `events-*` counters.

## How the kext talks to the EC

The kext reads and writes EC registers directly through macOS's own EC driver
(`readAddressSpace` / `writeAddressSpace` on EC0, `PNP0C09`). EC0 is registered
after the kext starts, so the kext looks for it once a second until found
(normally the first try).

Up to 0.2.4 the kext used helper methods in an SSDT (`SSDT-HWSMC`). After a
wake, every value those methods returned went bad (constants included), while
the firmware's own ACPI methods and direct EC access kept working. So the SSDT
is gone.

Wakes are taken from macOS power notifications. For 2 s after a wake, an
Fn-lock change is put back quietly (no Globe key).

`charge-start-pct` / `charge-stop-pct` show the charge thresholds the EC holds
(set by macOS through SSDT-CHLS, or by Huawei PC Manager).

### Performance mode (0.3.3)

`hwsmc perf on|off|status` switches Huawei's performance mode through the
firmware's own `STUB` method, the same call PC Manager makes. The firmware sets
the APU power limit itself: 45 W balanced, 54 W performance. It only works on
AC; on battery the firmware refuses (event 0x2A6, the helper shows a
notification). If RyzenStatus also sets power limits, whichever writes last wins.

Like PC Manager, the helper also requires at least 20% battery (0.3.7):
`hwsmc perf on` refuses below that, and if Fn+P turns it on below 20% the daemon
switches back to balanced and shows a notification. The firmware turns
performance mode off on sleep and restart, as in Windows. Fn+P works natively.

### Optional charge control

`hwsmc chargelimit 50..100` makes the kext own the charge limit; `hwsmc
chargelimit off` hands it back to macOS. It is **off by default** and then the
kext never writes the thresholds. While it is on:

- the kext re-applies its limit every 5 s if anything else changed it (the
  CHLS path writes at every boot), so **macOS's charge limit setting is ignored**
- start = stop - 5; 100 means 95/100 (Huawei fixed-full mode)
- it never writes 0/0, which would switch the EC to Huawei's smart mode (40/70)
- the helper remembers the setting and sends it again at each login

`charge-control` shows the active limit (0 = off), `charge-reapplied` how often
it had to be put back.

`hwsmc status` shows `ec-direct`, `ec-path`, `wake-notifier` and, under
`acpi-calls`, the counts and last result for `ECread` / `ECwrite`.

## Requirements

- macOS 26 (build 25G241), SMBIOS `MacBookPro16,2`, OpenCore
- No SSDT needed (since 0.2.5)
- Lilu and VirtualSMC (since 0.3)

## Disclaimer

Machine-specific: GPIO address, EC fields and WMI event codes come from this laptop's firmware. Use at your own risk.

## Credits

- [Acidanthera](https://github.com/acidanthera) – MacKernelSDK, Lilu, VirtualSMC SDK
- Apple – IOKit and IOHID
- Linux `huawei-wmi` driver – reference for the Huawei WMI interface
- Built with Claude (Anthropic) as AI contributor
