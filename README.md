# HuaweiSMC

A kext that brings the hardware features of the **Huawei MateBook 16
(AMD Ryzen 7 5800H)** to macOS on an OpenCore Hackintosh: Huawei's hotkeys, the
Fn key as Globe, fans and sensors, charging control and the power button.

It is written for this one laptop model (its EC registers, WMI interface and
GPIO pins). On other hardware it does nothing useful and may do harm.

> Not affiliated with or endorsed by Huawei or Apple.

The settings pane, background helper and `hwsmc` command are in the companion
project **[HuaweiSMCGUI](https://github.com/brkbrlz16/HuaweiSMCGUI)**.

## Features

- **Power button**: short press sleeps, holding it shows the shutdown dialog
- **Globe key**: tap Fn on its own (default), or use the Huawei key (Fn+F10)
- **Fn-lock** follows *Use F1, F2, etc. keys as standard function keys*
- **Huawei hotkeys** passed to the helper: mic mute (F7), airplane mode (F9),
  Huawei key (F10), performance mode (Fn+P), slow charger
- **Fans and temperatures** as SMC keys (`F0Ac`, `F1Ac`, `F0Tg`, `F1Tg`, `TM0P`, `Tm0P`), plus
  battery power (`PPBR`), for apps such as Stats or iStat Menus
- **Charging**: optional custom charge limit (kept in NVRAM, applied from
  boot), *Charge to Full Once*, charger wattage and port
- **Keyboard**: backlight level (read-only) and timeout, mic LED, Fn key
  priority (shared with Huawei PC Manager in Windows)
- **Battery details**: capacity, health, cycles, cell voltages, manufacture
  date, serial
- **Performance mode** through Huawei's own firmware method (as PC Manager does)
- **Wake causes** (0.7.0): after sleep, the kext asks the laptop's embedded
  controller (EC) what woke it and gives macOS the name if it has none
  (`EC.PowerButton`, `EC.LidOpen`, `XHC0`, `XHC1`). The screen lights up by itself for the
  power button, and for the fingerprint reader when no other device is in a
  bottom USB port. Other wakes are left to macOS, so a dropped Bluetooth
  connection stays dark. Unclear causes stay blank. No polling: it runs only
  after a wake.
- **Shutdown and wake log**: the EC's own log, read once at startup, and the
  last 8 wakes (dark wakes included). `hwsmc log` prints both. The EC's clock
  runs slow, so its times are rough.
- **Shutdown cause** (0.7.1): macOS's "Previous shutdown cause" (SMC key
  `MSSD`) becomes 3 after a forced power-off instead of VirtualSMC's fixed 5.
  macOS usually asks before the EC answers, so the value AppleSMC stored
  (`ShutdownCause`) is corrected too, in time for `pmset -g log` (0.7.2). The
  kernel's own log line still says 5 then. Everything else stays 5.
- Switches in `Info.plist`: `WakeScreen` (lighting the screen), `ECLog`
  (reading the EC's log; without it no wake or shutdown cause can be found) and `WakeRecord`
  (all of the wake part, in the `PowerButton` section)
- **CPU Tuning relay**: passes the settings pane's CPU Tuning requests to
  HuaweiSMCGUI's root service, which applies them through DrogaBox's
  AMDRyzenCPUPowerManagement kext

## Requirements

- Huawei MateBook 16 (Ryzen 7 5800H), macOS 26 (Tahoe), OpenCore
- [Lilu](https://github.com/acidanthera/Lilu) and
  [VirtualSMC](https://github.com/acidanthera/VirtualSMC), loaded before
  HuaweiSMC
- Recommended: [brkbrlz16/VirtualSMC](https://github.com/brkbrlz16/VirtualSMC)
  (SMCBatteryManager with this laptop's charge limit, charger wattage and
  battery data) and [HuaweiSMCGUI](https://github.com/brkbrlz16/HuaweiSMCGUI)
- No SSDT needed

## Install

1. Download `HuaweiSMC.zip` from Releases (or the latest Actions build) and copy
   `HuaweiSMC.kext` to `EFI/OC/Kexts/`.
2. Add it under `Kernel → Add`, after Lilu and VirtualSMC:
   `BundlePath` `HuaweiSMC.kext`, `ExecutablePath` `Contents/MacOS/HuaweiSMC`,
   `PlistPath` `Contents/Info.plist`.
3. Remove PWRBNotify.kext and SSDT-HWSMC if you used them; HuaweiSMC replaces both.
4. Restart, then install HuaweiSMCGUI.

Check it loaded: `ioreg -rc HuaweiSMCWMI | grep build`

## Settings

In the kext's `Info.plist` (`HuaweiWMI` personality):

| Key | Values | Default |
|---|---|---|
| `GlobeKey` | `FnTap`, `HuaweiKey`, `Off` | `FnTap` |
| `FnLockSync` | `true`, `false` | `true` |
| `SMCKeys` | `true`, `false` | `true` |
| `Controls` | `true`, `false` (accept settings from the helper and pane) | `true` |
| `Events` | `true`, `false` (send hotkeys to the helper) | `true` |
| `Diagnostics` | `true`, `false` (publish values in ioreg every 5 s) | `false` |
| `ECLog` | `true`, `false` (read the EC's shutdown and wake log) | `true` |
| `WakeRecord` | `true`, `false` (record each wake; in the `PowerButton` personality) | `true` |
| `FanMaxRPMLeft`, `FanMaxRPMRight` | reported fan maximum | `4500`, `4400` |

Everything else is set from System Settings → HuaweiSMC, or with `hwsmc`.

## Known limitations

- **Fn tap as Globe**: after a lone Fn tap the EC keeps its own Fn-lock until
  the next Fn+F-key combo. Set `GlobeKey` to `HuaweiKey` if that bothers you.
- **Keyboard backlight level** can only be read: the EC ignores writes, including
  through Huawei's own WMI method. F3 changes it.
- **EC log**: reading an entry writes its number to the EC, as Huawei's own
  method does. The newest entry is read twice first, and reading stops for good
  if that changes the log. The GPIO and ACPI registers are only read.
- **Fans** can only be read: the firmware has no fan-control interface.
- **Custom charge limit** overrides macOS's own charge limit while it is on.
- The EC can keep the charge thresholds without enforcing them after a restart
  or sleep. HuaweiSMC therefore rewrites its custom limit at startup, after
  every wake and on every change. macOS's own limit is re-armed by
  [brkbrlz16/VirtualSMC](https://github.com/brkbrlz16/VirtualSMC).

## Build

GitHub Actions builds it on `macos-26-intel` with MacKernelSDK and the Lilu and
VirtualSMC SDKs. The workflow uploads `HuaweiSMC.zip`: the kext, LICENSE,
CREDITS.md and the licenses of those SDKs.

## License and credits

BSD 3-Clause, see [LICENSE](LICENSE). Credits, third-party licenses and
references are in [CREDITS.md](CREDITS.md).
