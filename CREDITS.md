# Credits

HuaweiSMC is written by **brkbrlz16** and released under the BSD 3-Clause
License (see [LICENSE](LICENSE)). It builds on, or learned from, the work below.
None of these people or projects endorse HuaweiSMC.

## Code and SDKs used to build the kext

| Project | Used for | License |
|---|---|---|
| [Lilu](https://github.com/acidanthera/Lilu) by vit9696 and the Acidanthera contributors | plugin interface and helper headers | BSD 3-Clause |
| [VirtualSMC](https://github.com/acidanthera/VirtualSMC) by vit9696 and the Acidanthera contributors (its own credits: Apple, netkas, CupertinoNet, Alex Ionescu, 07151129, lvs1974, usr-sse2, joedmru, theopolis, kokke) | VirtualSMC SDK headers for the SMC keys | BSD 3-Clause |
| [MacKernelSDK](https://github.com/acidanthera/MacKernelSDK) by Acidanthera (its own credits: Roman Peshkov, cjiang, ocbuild) | Apple kernel headers and link libraries | Apple Public Source License 2.0 |

The CI build downloads these projects; their license files are included in
every release zip (`licenses/`). The kext compiles in code from the Lilu and
VirtualSMC SDK headers, and their BSD licenses require their notices to be
distributed with it.

**Apple**: macOS, IOKit, IOHIDFamily and the kernel interfaces the kext uses.

## References (knowledge, no code copied)

- **Huawei's own firmware**: the EC register map, the WMI interface and the
  hotkey event codes were worked out from this laptop's ACPI tables (DSDT,
  SSDTs).
- **Linux `huawei-wmi` driver** by Ayman Bagabas: reference for Huawei's WMI
  interface and hotkey event codes.
- **Linux `pinctrl-amd` driver**: reference for the bits of AMD's GPIO pin
  registers (wake and interrupt flags).
- **Linux `ec_sys`**: used on a live USB to confirm EC registers.
- **[YogaSMC](https://github.com/zhen-zen/YogaSMC)** by zhen-zen: the idea of a
  vendor WMI/EC companion kext for laptops, with a settings app.

## Related projects

- **[HuaweiSMCGUI](https://github.com/brkbrlz16/HuaweiSMCGUI)**: the System
  Settings pane, background helper and `hwsmc` tool for this kext.
- **[brkbrlz16/VirtualSMC](https://github.com/brkbrlz16/VirtualSMC)**: the
  author's VirtualSMC fork. Its SMCBatteryManager supplies battery data, the
  macOS charge limit and charger wattage on this laptop.
- **PWRBNotify**: the author's earlier power-button kext. Its code is part of
  HuaweiSMC.

## Development

Developed by brkbrlz16, with **Claude** (Anthropic) as AI contributor for
code, analysis and documentation. All testing on real hardware by brkbrlz16.

## Trademarks

Huawei and MateBook are trademarks of Huawei Technologies Co., Ltd. Apple, Mac
and macOS are trademarks of Apple Inc. This project is not affiliated with or
endorsed by Huawei or Apple.
