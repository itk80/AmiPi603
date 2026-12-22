# Changelog

The most important changes of each release. The full notes, with what was tested and what is known, are in [docs/RELEASE.md](docs/RELEASE.md).

## 0.3.0
- Raspberry Pi 5: one card for the Pi 4 and the Pi 5; network (wired), RTG 16/32/8-bit, Warp3D on V3D 7.1, SD, USB read only, PiMon, Paula copy on HDMI.
- One firmware source tree for both Pis; the release has a Pi 5 kernel (AmiPi603-pi5.img) next to AmiPi603.img.
- AmiPi603Update also updates the Pi 5 kernel on a card that has it.
- AmiPi603 Card Maker: an application for Windows and macOS (Apple silicon) that makes the SD card.
- Pi 4: no bridge unit watch in release builds, sparse TLB invalidation.

## 0.2.7
- SDL2 windows show their picture: new SoftComposite does the compositing the RTG card lacks.
- 8-bit (CLUT) screen modes on the RTG card; Quake's software renderer draws correctly.
- Vertical blank waits on RTG screens work (about 60 a second).
- PowerPC emulation: an exception no longer overwrites r0 and the stack pointer of the interrupted task.
- PiMon shows PPC or 68k for each process; documented in docs/PIMON.md.
- Remote console screenshot without AmigaOS.

## 0.2.6
- AmiPi603Update: update firmware and drivers from AmigaOS.
- Wired network on a Compute Module 4 started from the card.
- Faster 2D graphics (GfxBench2D about 3500 from about 3140 at 1920x1080x16).

## 0.2.5
- AmigaOS boots with the options the card builder writes.

## 0.2.4
- SD clock check accepts the rates real boards report.

## 0.2.3
- SD card clock fixed (ran 2.5 times too fast); AmigaPPCRTG.card and W3D_AmigaPPC.library 53.5.

## 0.2.1
- SD cards that fail at 50 MHz fall back to 25 MHz.

## 0.2.0
- USB storage, a larger software TLB, updating without reinstalling.

## 0.1.0
- First public release.
