# HuaweiSMC

Companion kext for a **Huawei MateBook 16 (Ryzen 7 5800H) Hackintosh**. Version 0.3 adds fans and EC temperatures as SMC keys (VirtualSMC plugin), on top of Huawei hotkeys, Fn-lock and the Globe key.

It replaces **PWRBNotify**: the power-button code is included unchanged.

## What it does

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
| The same snapshot once on request (`HWSMC-Refresh`: 1 = EC values, 2 = also battery details), used by the helper and the settings pane, so it works with `Diagnostics` off | kext |
| Battery power as SMC key `PPBR` (Stats, iStat), from the EC's battery voltage and current (0.4) | kext (VirtualSMC plugin) |
| Which USB-C port (upper / lower) the charger is on, and its voltage (`power` in `hwsmc status`) (0.4.1) | kext |
| `hwsmc ecdump`: read-only dump of all 256 EC registers (0.4.1) | kext + `hwsmc` |
| The power limits the firmware asks for (STAPM / slow / fast, `fw-power-limits-w`) (0.4) | kext |
| `hwsmc fnpriority functions\|hotkeys`: PC Manager's Fn key priority (FNMD), kept by the EC and shared with Windows (0.4) | kext + `hwsmc` |
| Battery details on request: design / full / remaining capacity, health, cycles, manufacture date, serial, cell voltages, firmware health value, name (`battery-details`) (0.4) | kext |

### Fn-lock and the macOS setting

| macOS "Use F1, F2… as standard function keys" | EC Fn-lock (FNLE, bit 1) |
|---|---|
| On | 0 (LED off) |
| Off | 1 (LED on) |

This holds with PC Manager's **Prioritise functions** (FNMD, bit 0 = 1). That
setting is separate: `hwsmc fnpriority functions|hotkeys` sets it, the EC keeps
it, and Windows uses the same value. With **Prioritise hotkeys** the macOS
checkbox acts reversed.

### How the Fn tap works

A lone Fn tap makes the EC flip its Fn-lock bit and sends nothing else. The kext checks that bit on the power button's existing 100 ms timer (no extra timer, no extra wakeups). When the bit flips, it puts it back and sends a Globe key press, so the LED goes off again.

**Known limitation (tested in 0.3.6/0.3.7, not fixable):** the EC keeps its own
internal Fn-lock state. After a lone Fn tap it is locked: Fn is ignored and the
F-row acts as hotkeys whether Fn is held or not (F3 toggles the backlight,
etc.). Writing the Fn bits back only changes the LED (FNLE, bit 1) or which way
the lock goes (FNMD, bit 0); no write releases the lock. The first Fn+F-key
combo does, after which everything is normal again. If that matters, set
`GlobeKey` to `HuaweiKey`: Fn then stays Huawei's normal Fn-lock and Globe is
Fn+F10.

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
| `PPBR` | flt | power drawn from the battery, W (0 on AC, like a real Mac) |

`PDTR` (power in) and `PSTR` (system total) were in 0.4.0 but removed in 0.4.1:
the EC's USB-C port current does not follow the load, so there is no real
charger input reading yet.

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
| `Diagnostics` | `true` / `false` | `false` (0.4.8) |
| `FnLockSync` | `true` / `false` | `true` |
| `Controls` | `true` / `false` (accept settings from `hwsmc`) | `true` |
| `Events` | `true` / `false` (send events to the helper) | `true` |
| `SMCKeys` | `true` / `false` (VirtualSMC plugin) | `true` |
| `FanMaxRPMLeft`, `FanMaxRPMRight` | 1000-10000 (reported fan maximum; `FanMaxRPM` sets both) | `4500`, `4400` |

With `HuaweiKey` or `Off`, the Fn-lock bit is never read every tick (it is only written when the macOS setting changes and once after wake).

## Helper, settings pane and installer

Since 0.4.3 the `hwsmc` helper lives in the **HuaweiSMCGUI** project, together
with the System Settings pane. Both are installed by its `HuaweiSMC.pkg`
installer. This repo builds only the kext (it goes to your EFI).

## Build

Push to GitHub. The workflow builds on `macos-26-intel` with [MacKernelSDK](https://github.com/acidanthera/MacKernelSDK) and the [Lilu](https://github.com/acidanthera/Lilu) / [VirtualSMC](https://github.com/acidanthera/VirtualSMC) SDK headers, and uploads `HuaweiSMC.zip` (the kext).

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

In the `HuaweiSMCWMI` output, look for `ec-direct = 1`, `globe-mode`, `fan-left-rpm`, `charger-watts`, `temperatures-c`, `kbd-backlight-timeout` and the `events-*` counters.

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
(set by macOS through the VirtualSMC fork's CHLS key, by Huawei PC Manager, or
by `hwsmc chargelimit` when charge control is on).

### Performance mode (0.3.3)

`hwsmc perf on|off|status` switches Huawei's performance mode through the
firmware's own `STUB` method, the same call PC Manager makes. The firmware sets
the APU power limit itself: 45 W balanced, 54 W performance. It only works on
AC; on battery the firmware refuses (event 0x2A6, the helper shows a
notification). If RyzenStatus also sets power limits, whichever writes last wins.

Like PC Manager, the helper also requires at least 20% battery (0.3.5):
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
- 0.4.3: the kext stores it in an NVRAM variable
  (`8C3F5E2A-4B1D-4E7A-9F60-48574D534D43:hwsmc-charge-limit`) and applies it
  from boot, before login, so it survives sleep and restarts. `charge-limit-store`
  shows whether that worked. If NVRAM isn't kept by the firmware / OpenCore,
  the helper still re-applies its own copy at each login (fallback)
- 0.4.4: the NVRAM write happens on the kext's own timer (a write made directly
  from System Settings' request was refused: the pane's process isn't
  privileged), and turning the custom limit off puts back what macOS asks for
  (its last request through the VirtualSMC fork, or 95/100) instead of leaving
  the custom thresholds in the EC
- 0.4.5: the kext also publishes the VirtualSMC fork's charge-limit state as
  `macos-charge-limit`, for the settings pane (its sandbox can't read the fork)
- 0.4.6: SMCBatteryManager doesn't register as a service, so IOKit matching
  can't find it; the kext now finds it by walking the registry (used for
  `macos-charge-limit` and when turning the custom limit off)
- 0.4.7: "Charge to Full Now" (`HWSMC-ChargeToFull`, shown as `charge-to-full`):
  charges to 100% once, then the custom limit applies again by itself (when the
  battery is full or the charger is unplugged). `HWSMC-HelperRequest` lets the
  settings pane ask the helper for things (1 = uninstall)
  - "full" means the EC's fully-charged bit, remaining = full charge capacity,
    or 95%+ (where the VirtualSMC fork reports "fully charged") with no charge
    current for a minute; progress in `charge-to-full-status`
  - the keyboard backlight level (F3) is watched and sent to the helper
    (events 0xC010..0xC012); `HWSMC-KbdLevel` tests whether it can be set
    (`hwsmc kbdlevel`), result in `kbd-level-test`
- 0.4.8: clean-up. Removed the backlight write tests (`HWSMC-KbdLevel`,
  `HWSMC-KbdFW`: the EC ignores both routes) and the debugging values
  `probe-raw-04` and `mic-led-ec`; the backlight level is kept current by the
  F3 watcher only. `Diagnostics` is off by default: the helper, `hwsmc status`
  and the settings pane ask for fresh values themselves (`HWSMC-Refresh`)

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

