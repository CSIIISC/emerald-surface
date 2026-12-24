# EmeraldSDHC (Surface Go 2 internal eMMC fork)

[![Build Status](https://github.com/CSIIISC/emerald-surface/actions/workflows/main.yml/badge.svg?branch=master)](https://github.com/CSIIISC/emerald-surface/actions)

Patched fork of [Acidanthera EmeraldSDHC](https://github.com/acidanthera/EmeraldSDHC) to make the internal Intel eMMC controller in the Microsoft Surface Go 2 work as boot storage for macOS.

Target controller: Intel `8086:9D2B` (Surface Go 2, PCI `00:1e.4`, ACPI `\_SB.PCI0.PEMC`).

## Status

- Work in progress.
- Tested on: Surface Go 2, Pentium Gold 4425Y, 4 GB RAM, 64 GB Hynix eMMC, macOS 12.7.6.
- The kext attaches, detects the eMMC, and reads/writes blocks. Full macOS install from internal storage is being tested.

## What this fork changes

- Fixes `IOPCIClassMatch` mask so the kext matches class `0x080500`.
- Powers on the controller through ACPI by calling `_PS0` on the PCI device's `acpi-path`.
- Uses polled interrupts on a 5 ms timer, because this controller has no hardware interrupt.
- Uses 12-byte 64-bit ADMA2 descriptors when the controller supports them.
- Forces MMC/eMMC mode instead of SD detection.
- Adds fallbacks for base clock, voltage, and eMMC hardware reset.
- Disables preset values and enables all interrupt signal lines.

## Build

This project builds on GitHub Actions (`macos-15-intel`). No Mac is needed to compile.

1. Push a commit to this repository.
2. Open the Actions tab and wait for the `CI` run to finish.
3. Download the `EmeraldSDHC-kexts` artifact.
4. Use `EmeraldSDHC-Debug.zip` for testing.

## Install

1. Copy `EmeraldSDHC.kext` to `EFI/OC/Kexts/` on your OpenCore USB.
2. Add the kext to `config.plist` under `Kernel -> Add`.
3. Boot with these args:

   `keepsyms=1 debug=0x100 amfi=0x80 -igfxbls -v -emsdhcdbg -emsdhcdbgio`

4. In the macOS installer, erase the internal disk as `Mac OS Extended (Journaled)` with `GUID Partition Map`.
5. Install macOS to the internal disk.

## Logs

After boot, run:

`dmesg | grep -i emerald | head -80`

Save the output to the USB if you want to debug it yourself.
This project is provided as-is, with no promise of support.

## Credits

- Apple for macOS.
- [Goldfish64](https://github.com/Goldfish64) and Acidanthera for the original EmeraldSDHC.
- SD Association and JEDEC for the specifications.
- CSIIISC for the Surface Go 2 patches.

## License

BSD 3-Clause. See `LICENSE.txt`. The original copyright belongs to Goldfish64; this fork keeps it and adds the changes above.
