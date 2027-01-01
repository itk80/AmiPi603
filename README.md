<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/images/logo-dark.svg">
    <img src="docs/images/logo-light.svg" alt="AmiPi603" width="460">
  </picture>
</p>

# AmiPi603

> **Future development** — New features will be added to [AmiPi Direct](https://github.com/itk80/AmiPiDirect).

AmiPi603 runs AmigaOS 4.1 Final Edition (Classic) on an Amiga 1200 with a PiStorm32-lite and a Raspberry Pi 4 (or Compute Module 4), from 0.3.0 a Raspberry Pi 5 or, from 0.4.0, a Compute Module 5. Its Emu68-based firmware emulates a Blizzard PPC accelerator with a PowerPC 603e in system mode, including an MMU, and supplies native OS4 graphics, storage and network drivers. This is a separate project from Emu68.

AmiPi603 is built on the work of others: [Emu68](https://github.com/michalsc/Emu68) by Michal Schulz, the 68k JIT and firmware this project extends, and the [PiStorm](https://github.com/captain-amygdala/pistorm) by Claude Schwarz, the adapter that puts a Raspberry Pi in the Amiga's CPU socket, here in its [PiStorm32-lite](https://github.com/PiStorm/pistorm32-lite-hardware) form for the Amiga 1200.

## What's new in 0.4.1

- **1584 MiB of memory for AmigaOS,** three times as much as before, without Zorro cards (Pi with 2 GB or more).
- **A new 3D driver.** Quake II runs at 156 frames per second in 640x480 on a Compute Module 5, against 30 before. Quake III Arena runs too: 124 on a Compute Module 5, 47 on a Compute Module 4.
- **PiNet** (PiWiFi until now) sets the clock from the network.
- **Updates from a USB drive,** and a clear question before the firmware is touched.
- **AmiPi603 Card Maker** makes the card image for the Pi 4, Compute Module 4 and 5 and Pi 5: [Windows](https://github.com/itk80/AmiPi603/releases/download/v0.4.1/AmiPi603-Card-Maker-0.4.1-windows.exe) · [macOS, Apple silicon](https://github.com/itk80/AmiPi603/releases/download/v0.4.1/AmiPi603-Card-Maker-0.4.1-macos.zip) · [how to use it](docs/INSTALL.md#easiest-way-amipi603-card-maker)
- [Release notes](docs/RELEASE.md)

## Earlier: 0.4.0

- **USB keyboard and mouse** work as the Amiga's own, with no driver in AmigaOS, beside the Amiga's keyboard and mouse.
- **USB hubs,** also a hub behind a hub; plug devices in and out while AmigaOS runs.
- **USB storage read and write on the Raspberry Pi 5.**
- **Compute Module 5,** and AmigaOS from the **eMMC** of a Compute Module; the USB socket of Compute Module carriers now works. A module with eMMC is written with `rpiboot`: [how](docs/INSTALL.md#compute-module-with-emmc).
- **Paula sound on HDMI with a PiStorm16.**
- PiMon 1.1 shows the network address; AmiPi603Update 1.3 explains a failed write.

## Earlier: 0.3.1

- **Wi-Fi on the Raspberry Pi 5,** beside the cable, and **PiNet**, a program that lists the networks in reach, joins and forgets them and sets DHCP or fixed TCP/IP values.
- **Programs update on their own.** AmiPi603Update 1.2 shows the installed and the released version of each program and installs the ones you tick; a release can add programs without a new updater.
- **Install-Amelinium** fetches the Amelinium web browser from Aminet (icon on the desktop of new cards).
- Every type 0x76 partition of the SD card is an Amiga disk; faster memory allocation.

## Earlier: 0.2.7

- SDL2 programs in windows show their picture: the new SoftComposite does the compositing the RTG card lacks.
- 8-bit (CLUT) screen modes on the RTG card; Quake's software renderer draws correctly.
- Waiting for the vertical blank on RTG screens works, and an exception no longer overwrites registers of the interrupted task.
- PiMon shows whether a process runs PowerPC or 68k code ([PiMon](docs/PIMON.md)).

[Changelog](CHANGELOG.md) · [Release notes](docs/RELEASE.md) · [Download](https://github.com/itk80/AmiPi603/releases/latest) · [Project page](https://itk80.github.io/AmiPi603/) · [Compatibility](docs/COMPATIBILITY.md)

## Why this project exists

AmiPi603 started from a simple wish: to run AmigaOS 4.1 on my own Amiga 1200 with a PiStorm card. I did not want to invest in PowerPC accelerator cards, which have become hard to find. What turned the idea into a full project was my fascination with how ingenious Emu68 and the PiStorm are — the idea that a Raspberry Pi sitting in the CPU socket can become the processor of a classic Amiga.

## What is included

| Product | Source | Purpose |
|---|---|---|
| AmiPi603 firmware | `firmware/src/PPC_MMU.cpp`, `PPC_*.cpp` | PowerPC 603e system emulation, MMU, exceptions and execution alongside the 68k core. |
| Blizzard PPC board | `firmware/src/boards/blizzardppc.c` | Board registers, reset, interrupts, memory and MapROM. |
| Replacement minirom | `firmware/minirom/minirom.S` | Original minimal board startup firmware; no original Blizzard flash image. |
| RTG board | `firmware/src/boards/rtg.c` | HDMI framebuffer and 2D operations. |
| AmigaPPCRTG.card | `drivers/rtg/card.c` | Native OS4 Picasso96 graphics driver, 16, 32 and 8-bit (CLUT) screens. |
| SoftComposite | `drivers/rtg/softcomp.c` | Compositing on the CPU for the RTG card, so SDL2 windows show their picture. |
| W3D_AmigaPPC.library | `drivers/warp3d/driver.c` | Native Warp3D driver, with command encoding in `enc.c`. |
| V3D and software 3D | `firmware/src/boards/rtg3d*.c`, `firmware/src/raspi/v3d*.c` | GPU backend and software rasterizer. |
| HDMI audio / Paula copy | `firmware/src/raspi/hdmi_audio*.c`, `paula_*.c` | HDMI audio and a listen-only model of Paula writes; the physical Paula remains active. |
| SD port | `firmware/src/boards/sdcard.c` | Host SD controller and guest block port. |
| amigappc-sd.device | `drivers/sd/os4_device.c` | Native OS4 SD device, including a Chip RAM bounce buffer. |
| Pi USB storage | `firmware/src/usb/`, `drivers/usb/os4_device.c` | USB flash drives on the Pi's USB-A ports as a native removable block device; FAT32 mounted by the OS4 mounter and CrossDOS; see [USB](docs/USB.md). |
| Network ports | `firmware/src/wifi/`, `firmware/src/raspi/genet.c`, `firmware/src/boards/wifi_port.c` | Pi Wi-Fi and wired Ethernet backend, selected at boot. |
| amigappc-net.device | `drivers/net/os4_wifi.c` | One native SANA-II device for the selected network port. |
| wifistatus | `drivers/net/wifistatus.c` | Read wireless status and request scan/refresh operations. |
| Remote console | `firmware/src/raspi/rc.c`, `tools/amipi603-console.py` | UDP diagnostics and control. |
| PiMon | `apps/pimon/pimon.c` | Monitor of the Pi, the AmigaOS tasks (PPC or 68k) and the system; see [PiMon](docs/PIMON.md). |
| AmiPi603Update | `apps/update/AmiPi603Update.c` | Updates firmware, drivers and programs from AmigaOS, together or one part at a time. |
| PiNet | `apps/pinet/pinet.c` | Wi-Fi networks, the TCP/IP values of the cable and of Wi-Fi (those from DHCP shown), and the clock set from a time server; from the Workbench, with a part that stays in the background. Called PiWiFi up to 0.4.0. |
| PiBench, GuestBench | `apps/pibench/` | Timings of memory access, address translation, allocation, task switches, integer and floating point work and calls of 68k code; every test checks its own result. PiBench is the Workbench program, GuestBench the Shell command (JSON Lines). |
| AmiPi603 Card Maker | `tools/mkcard/amipi603-card.py` | Application for Windows and macOS that makes the SD card from your own ISO and Kickstart. |
| Card image builder | `tools/mkcard/amipi603-mkcard.py` | The same from the command line. |
| Tests and toolbox | `tests/`, `docker/Dockerfile` | Host checks, hardware probes and cross-build environment. |

## Requirements

Amiga 1200, PiStorm32-lite, Raspberry Pi 4, Compute Module 4 or Raspberry Pi 5, Kickstart 3.x, and your own AmigaOS 4.1 Final Edition Classic installation media. The original AmigaOS 4.1 Final Edition for Classic is available from Hyperion Entertainment as a [direct download](https://www.hyperion-entertainment.com/index.php/where-to-buy/direct-downloads). Optionally, supply official Hyperion Final Edition update archives you own (Update 1, Update 2 53.14 and Update 3 53.34). The image builder currently expects a 512 KiB Kickstart dump (the tested setup used 3.1). OS4, its SDK, Kickstart, original accelerator firmware and commercial software are not included. Compiled release artifacts are required. The card builder downloads checksum-pinned Pi boot and Cypress Wi-Fi firmware on your machine, or reads the same verified files from an offline folder. These third-party firmware files are not included in our release archives. This source export does not contain a ready-to-write card image.

## Installation

**Easiest:** download AmiPi603 Card Maker for Windows or macOS (Apple silicon) from the release, put your AmigaOS 4.1 FE Classic ISO, Kickstart 3.1 A1200 ROM and optional official updates in one folder, choose that folder, save an image file and write it to the SD card with Raspberry Pi Imager or balenaEtcher; see [INSTALL.md](docs/INSTALL.md#easiest-way-amipi603-card-maker).

Command line: Download the release artifacts for your Amiga (`AmiPi603-0.4.1-ntsc.zip` or `AmiPi603-0.4.1-pal.zip`: they differ only in the Paula clock used for the HDMI audio copy; the NTSC build is tested on the reference A1200, the PAL build has been booted there but not yet tested on a PAL Amiga), then follow [INSTALL.md](docs/INSTALL.md). The image builder creates an installed system on DH0, applies optional owned updates, then adds AmiPi603 drivers. It boots directly into AmigaOS 4.1; do not run the OS4 installer on the card. Optional DH1 is an empty Work volume. On Windows, install Python 3.11 or 3.12 and use the Python launcher:

```powershell
py -3.12 -m pip install -r tools/mkcard/requirements.txt
py -3.12 tools/mkcard/amipi603-mkcard.py --iso "OS4FE.iso" --kickstart "kick31.rom" --artifacts "AmiPi603-0.4.1-pal" --output "AmiPi603.img" --install-mb 2048
```

`--artifacts` is the unpacked release folder that directly contains `amigappc-sd.device`, `AmiPi603.img` and the other release files (use `AmiPi603-0.4.1-ntsc` for the NTSC build). Windows "Extract All" can create a nested `AmiPi603-0.4.1-pal\AmiPi603-0.4.1-pal` folder: use the inner one. `missing release artifact: amigappc-sd.device` means this path points to the wrong folder.

Write the resulting image with Raspberry Pi Imager or balenaEtcher. Building an image file needs no administrator privileges. Writing a physical card is a separate step.

## Updating

An installed system updates itself from AmigaOS: start **AmiPi603Update** from its icon on the Workbench. It fetches the newest release from GitHub, checks it, and installs the firmware, the drivers or both; then switch the Amiga off and on. See [docs/INSTALL.md](docs/INSTALL.md#updating-from-amigaos-amipi603update). Systems installed before 0.2.6 update once the old way, described in the same file.

## Status

Development hardware results include Warp3D `w3dtest` **157/157**, GLQuake OS4 **34.9 fps** with the 0.2.0 configuration, and a locally corrected BlitzQuake 68k build **23.9 fps** at 640×480, 16-bit, without sound. The corrected third-party game is not distributed. SD reads into Chip RAM reached **1.75 MB/s** in a 419,460-byte transfer. Paula audio over the Pi's HDMI output was confirmed by ear, including automatic restart across an RTG mode change. A FAT32 USB stick read at about **3.6 MB/s** and wrote at about **0.5 MB/s** (32 MiB, old 2 GB stick). The larger software TLB of 0.2.0 made page-scattered memory access over 32 MiB **12 to 79 times faster** than in 0.1.0 in our MMU benchmark.

These are individual runs on one machine, with build and session differences; they are not general performance guarantees. See the dated [results and qualifications](docs/STATUS.md).

## Known limitations

Hardware validation covers one A1200 with a PiStorm32-lite, tested with a Raspberry Pi 4 Model B, a Raspberry Pi 5, a Compute Module 4 and a Compute Module 5 (on a board made for the Compute Module 4). USB keyboards and mice work in boot protocol only (no wheel); a USB 3 hub is used as a USB 2.0 hub. On the Pi 5: the SD card runs at 25 MHz, the Pi 5 needs a working cooler, and audio is the Paula copy on HDMI (no AHI driver). Other models are not claimed. Paula copying cannot observe all custom-chip DMA writes to Chip RAM; it is not a cycle-exact audio capture. The 3D backends share some global resources and have rendering limits. Wi-Fi uses verified chip firmware appended after the ROM in the user-generated initramfs; the release image contains no embedded Wi-Fi blobs. The remote console is unauthenticated and is intended for a trusted network. Wi-Fi joined a network with the release firmware on a Raspberry Pi 5 (0.3.1). Not yet verified: the same on a Pi 4 or Compute Module, the NTSC build on an NTSC Amiga, and Card Maker on a Windows computer (it was run under Wine). See the [release notes](docs/RELEASE.md) and the [changelog](CHANGELOG.md).

## Credits

AmiPi603 would not exist without these projects:

- [Emu68](https://github.com/michalsc/Emu68) by Michal Schulz and its contributors: the 68k JIT, the bare-metal Raspberry Pi firmware and the PiStorm bus code that AmiPi603's PowerPC emulation is built into, together with the AROS files, the WarpOS header and the PiStorm FPGA images it ships. Full Emu68 credits are preserved in [AUTHORS](firmware/AUTHORS).
- [PiStorm](https://github.com/captain-amygdala/pistorm) by Claude Schwarz and its community: the hardware idea and the Picasso96 card headers the RTG driver uses.
- [PiStorm32-lite](https://github.com/PiStorm/pistorm32-lite-hardware): the Amiga 1200 adapter AmiPi603 runs on.

Thanks also to the WiFiPi.device, Mesa, Raspberry Pi and other dependency authors identified in [NOTICE](NOTICE).

## Licence

Our code is MPL-2.0; see [LICENSE](LICENSE). Third-party code retains its own notices and terms, described in [NOTICE](NOTICE). AmiPi603 problems belong in the [AmiPi603 repository](https://github.com/itk80/AmiPi603), not upstream Emu68.

Parts of this project were developed with the help of AI coding assistants.
