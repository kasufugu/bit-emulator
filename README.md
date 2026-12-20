# BitEmulator

BitEmulator is a series of lightweight Android emulators, forked from the
[EX Emulators](https://github.com/Rakashazi/emu-ex-plus-alpha) by Robert Broglia
(Rakashazi). The focus is simple: pick a ROM and play right away, with a
minimal UI and low audio/video latency. Settings are available when you need
them, folded into Simple / Normal / Advanced menu levels.

This repository contains the source code for the BitEmulator apps. It is built
on three components inherited from upstream:

1. Imagine, a platform abstraction library
2. EmuFramework, a common application framework library
3. The emulator applications themselves

## Apps

| App | System | Core | Status |
|-----|--------|------|--------|
| BitNES | NES / Famicom Disk System | FCEUX | Released (free + Pro) |
| BitGBC | Game Boy / Game Boy Color | Gambatte | Released (free + Pro) |
| BitGBA | Game Boy Advance | VBA-M | Released (free + Pro) |
| BitN64 | Nintendo 64 | Mupen64Plus-Next (paraLLEl-RDP) | Released (free) |
| BitSaturn | Sega Saturn | BitSaturn core (based on Mednafen) | Released (free + Pro) |

The apps are distributed on Google Play under the
[BitEmulator developer page](https://play.google.com/store/apps/dev?id=8267217498858465657).

## Free and Pro

Core gameplay is the same in both versions: save states, rewind, fast-forward
and touch controls are not restricted. The free version has no ads.

The Pro version is a one-time purchase that adds convenience features and
supports development:

- **Auto Backup** — automatically back up the game you just played when you
  close it or switch to another game.
- **BitN64 high resolution** — 2x / 4x rendering resolution and SSAA
  (BitN64 Pro only; 1x accurate rendering is available in the free version).
  BitN64 Pro is currently in review and not yet released.

## Backup and Restore

Both the free and Pro versions can back up and restore save data
(battery saves, save states, thumbnails and screenshots) for all games at
once, to a folder of your choice — for example a folder in Google Drive or
another storage app, selected through the system folder picker
(Options > File Paths > Backup). Restoring asks for confirmation before
overwriting local files. The apps themselves have no network access;
where the backup folder lives is up to you.

## Requirements

Android 7.0 or later. BitN64 requires a 64-bit (arm64) device.

## Building

See `imagine/doc/INSTALL` and `imagine/doc/INSTALL-Android` for the Imagine
SDK setup, then `EmuFramework/doc/INSTALL` for building EmuFramework and the
apps. Each app is built from its own directory (for example `NES.emu/`)
with its makefile.

## License and branding

The source code is licensed under the GPL as described in the respective
license files (`COPYING.GPL` and the license files in each component).
Emulator cores keep their own licenses. See also `NOTICE.md`.

The BitEmulator name, app icons, and other branding assets are not covered
by the GPL and remain the property of KasuFugu Family; they may not be used
to imply endorsement of, or to brand, derivative works. If you redistribute
a modified version, please change the name and icons.

## Credits

BitEmulator is a fork of the EX Emulators by Robert Broglia (Rakashazi).
Thanks to the upstream project and to the authors of the emulator cores
used in each app. The upstream README is kept as `README-upstream.md`.
