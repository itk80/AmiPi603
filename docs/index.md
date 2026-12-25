<p align="center"><img src="images/logo-light.svg" alt="AmiPi603" width="460"></p>

# AmiPi603

AmiPi603 runs AmigaOS 4.1 Final Edition on an Amiga 1200 with a PiStorm32-lite and a Raspberry Pi 4, Compute Module 4, Raspberry Pi 5 (from 0.3.0) or Compute Module 5 (from 0.4.0). The Pi emulates a PowerPC 603e on a Blizzard PPC board; the Amiga's own chipset, Paula and drives stay in use. Graphics go out through the Pi's HDMI port (an RTG card with 2D acceleration and Warp3D on the Pi's GPU), and the SD card, USB storage and wired network of the Pi are available to AmigaOS (Wi-Fi is supported, but joining a network with the release firmware is not yet verified).

**Latest release: [0.4.0](https://github.com/itk80/AmiPi603/releases/tag/v0.4.0)** — USB keyboard, mouse and hubs, the Compute Module 5 and AmigaOS from its eMMC. [What's new](https://github.com/itk80/AmiPi603/blob/main/CHANGELOG.md) · [Full release notes](RELEASE.md)

## What you need

- An Amiga 1200 with a PiStorm32-lite and a Raspberry Pi 4, Compute Module 4, Raspberry Pi 5 or Compute Module 5 (the Pi 5 and the Compute Module 5 need cooling).
- Your own AmigaOS 4.1 Final Edition Classic installation media, and optionally the official Final Edition updates you own.
- A 512 KiB Kickstart 3.x dump.
- A microSD card for the Pi.

AmigaOS, the Kickstart and the Raspberry Pi firmware are not included: Card Maker takes AmigaOS and the Kickstart from your copies. It carries the unchanged Raspberry Pi and Wi-Fi chip files with their licences; the command-line builder fetches them on your computer.

## Getting started

1. Download **AmiPi603 Card Maker**: [Windows](https://github.com/itk80/AmiPi603/releases/download/v0.4.0/AmiPi603-Card-Maker-0.4.0-windows.exe) or [macOS, Apple silicon](https://github.com/itk80/AmiPi603/releases/download/v0.4.0/AmiPi603-Card-Maker-0.4.0-macos.zip).
2. Put your AmigaOS 4.1 FE Classic ISO, your Kickstart 3.1 A1200 ROM file and any official updates in one folder.
3. Start Card Maker, choose that folder, PAL or NTSC and the network, choose **An image file** under *Write to* and click **Create card**.
4. Write the image to the SD card with Raspberry Pi Imager or balenaEtcher. This is recommended over writing the card directly from Card Maker.
5. Put the card in the Pi and switch the Amiga on. AmigaOS starts straight into the Workbench on the HDMI screen. The same card is made for a Pi 4 and a Pi 5.

The applications are not signed by Apple or Microsoft, so the system asks before the first start: see [Installation](INSTALL.md#easiest-way-amipi603-card-maker), which also covers Linux, Intel Macs and the command line.

Later releases install themselves from AmigaOS: start **AmiPi603Update** from its icon on the Workbench.

## What works

- AmigaOS 4.1 FE with Updates 1–3 on the HDMI screen, up to 1920x1080 in 16 or 32 bits, and 8-bit screens with a palette.
- Warp3D (MiniGL games such as GLQuake) on the Pi's GPU.
- SDL2 programs in windows, through SoftComposite.
- Paula sound copied to HDMI, the physical Paula stays active.
- SD card or eMMC, USB flash drives, keyboards, mice and hubs on the Pi's ports, and the wired network.
- [PiMon](PIMON.md), a monitor of the Pi, the AmigaOS tasks and the system.

Which games and programs were tested, and how they behave: [Compatibility](COMPATIBILITY.md).

![PiMon on AmiPi603 0.2.7](images/pimon.png)

## Questions

**PAL or NTSC?** Use the one that matches your Amiga. The two differ only in the Paula clock of the sound copy on HDMI; video works with both.

**Raspberry Pi 4 or Compute Module 4?** Both use the same firmware. 0.3.0 was started on a Raspberry Pi 4 Model B; 0.2.6 and 0.2.7 were tested on a Compute Module 4.

**Raspberry Pi 5?** From 0.3.0 the same card starts on a Pi 5 with its own kernel. Wired Ethernet and, from 0.3.1, Wi-Fi; USB storage read and write, USB keyboard, mouse and hubs; the Pi 5 needs its active cooler; see the [release notes](RELEASE.md).

**Compute Module 5?** Yes, from 0.4.0, on a PiStorm32-lite board made for the Compute Module 4: wired network, the board's USB socket and AmigaOS from the module's eMMC. Write the card image to the eMMC with `rpiboot`; see [Installation](INSTALL.md#compute-module-with-emmc).

**An SDL2 program shows a black window.** Since 0.2.7 SoftComposite draws SDL2 windows; it is started from `S:User-Startup`. If you installed an older release by hand, run `Update-AmiPi603` or AmiPi603Update. To switch SoftComposite off, create the file `S:SoftComposite.off`.

**A program needs an 8-bit screen.** 8-bit modes (CLUT) appear in the screen mode list from 0.2.7 on, with both the firmware and the RTG card of that release.

**Does it run programs for Warp3D Nova or OpenGL ES 2?** No. Warp3D (the classic one, through MiniGL) is supported; Nova and `ogles2.library` are not.

**Something goes wrong. What should I send?** Start PiMon and choose *Save report* (or `PiMon REPORT` in a Shell). The file holds the firmware log: read it before you post it. Report problems on the [issue tracker](https://github.com/itk80/AmiPi603/issues).

## More

[Installation](INSTALL.md) · [Compatibility](COMPATIBILITY.md) · [PiMon](PIMON.md) · [Release notes](RELEASE.md) · [Status and measurements](STATUS.md) · [USB storage](USB.md) · [Remote console](CONSOLE.md) · [Building from source](BUILD.md) · [Architecture](ARCHITECTURE.md) · [Source code](https://github.com/itk80/AmiPi603)

## Built on the work of others

- [Emu68](https://github.com/michalsc/Emu68) by Michal Schulz: the 68k JIT and Raspberry Pi firmware that AmiPi603's PowerPC emulation is built into.
- [PiStorm](https://github.com/captain-amygdala/pistorm) by Claude Schwarz: the adapter that makes a Raspberry Pi the CPU of a classic Amiga.
- [PiStorm32-lite](https://github.com/PiStorm/pistorm32-lite-hardware): its Amiga 1200 version, the hardware AmiPi603 runs on.

Please report AmiPi603 problems on the [AmiPi603 issue tracker](https://github.com/itk80/AmiPi603/issues), not to these projects.

AmiPi603 is free software under the Mozilla Public License 2.0. It is not affiliated with Hyperion Entertainment, the PiStorm project or Raspberry Pi Ltd.
