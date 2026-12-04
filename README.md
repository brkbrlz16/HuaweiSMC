# HuaweiSMC

Companion kext for a **Huawei MateBook 16 (Ryzen 7 5800H) Hackintosh**. Version 0.1 is the first step towards fans, temperatures and charger watts as SMC keys, a native keyboard backlight and Huawei hotkeys on macOS.

It replaces **PWRBNotify**: the power-button code is included unchanged.

## What 0.1 does

| Feature | State |
|---|---|
| Power button (short press = sleep, hold = shutdown dialog) | Same as PWRBNotify 1.0 |
| Globe key | Tap **Fn** on its own (default), or **Fn+F10** (the Huawei key) |
| Huawei hotkey events (mic Fn+F7, airplane Fn+F9, Huawei key, slow charger) | Counted and logged, no action yet |
| Fans, temperatures, charger watts, backlight level and timeout, Fn-lock | Shown in ioreg every 5 s (for checking, not SMC yet) |

### How the Fn tap works

A lone Fn tap makes the EC flip its Fn-lock bit and sends nothing else. The kext checks that bit on the power button's existing 100 ms timer (no extra timer, no extra wakeups). When the bit flips, it puts it back and sends a Globe key press. The F-row stays in the mode it had at boot.

After sleep, if the EC changed the bit, the kext quietly restores it without sending Globe.

## Settings (Info.plist, `HuaweiWMI` personality)

| Key | Values | Default |
|---|---|---|
| `GlobeKey` | `FnTap`, `HuaweiKey`, `Off` | `FnTap` |
| `Diagnostics` | `true` / `false` | `true` |

With `HuaweiKey` or `Off`, the Fn-lock bit is never read.

## Build

Push to GitHub. The workflow builds on `macos-26-intel` with [MacKernelSDK](https://github.com/acidanthera/MacKernelSDK), compiles the SSDT with `iasl`, and uploads `HuaweiSMC.zip` (kext + `SSDT-HWSMC.aml`).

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

## Requirements

- macOS 26 (build 25G241), SMBIOS `MacBookPro16,2`, OpenCore
- `SSDT-HWSMC.aml` (without it, only the power button and `HuaweiKey` mode work)

## Disclaimer

Machine-specific: GPIO address, EC fields and WMI event codes come from this laptop's firmware. Use at your own risk.

## Credits

- [Acidanthera](https://github.com/acidanthera/MacKernelSDK) – MacKernelSDK
- Apple – IOKit and IOHID
- Linux `huawei-wmi` driver – reference for the Huawei WMI interface
- Built with Claude (Anthropic) as AI contributor
