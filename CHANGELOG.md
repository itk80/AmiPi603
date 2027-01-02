# Changelog

The most important changes of each release. The full notes, with what was tested and what is known, are in [docs/RELEASE.md](docs/RELEASE.md).

## Unreleased
- Card Maker: **System** (DH0) and **Work** (DH1) are PFS3 partitions with 600 buffers, so that large files no longer load slowly (a seek to the end of a 50 MB file on FFS took half a second). The latest `pfs3aio` from Aminet goes into the RDB and into `L:`. `--ffs` gives FFS partitions as before. Cards already made are not changed; see [docs/INSTALL.md](docs/INSTALL.md).

## 0.4.1
- 1584 MiB of memory for AmigaOS, without Zorro cards, on the Raspberry Pi 5, Compute Module 5, Raspberry Pi 4 and Compute Module 4 with 2 GB or more. A Pi 4 with 1 GB keeps 512 MiB.
- A 3D driver over Mesa on the same boards: MiniGL programs reach the GPU through Mesa's V3D driver on the ARM (`minigl.library` in `Libs/AmiPi603/`, loaded by `C:GLLib`; the system's MiniGL stays). Quake II 156 against 30 frames per second at 640x480 on a Compute Module 5; Quake III Arena runs (124 frames per second there, 47 on a Compute Module 4).
- AmiPi603Update 1.4 writes the archive of the 3D driver with the firmware and installs a release zip from a disk, a USB drive for example, without a network ("From file...", or `FILE` from a Shell).
- Fixed: the firmware's view of memory ended far past the board's memory, on the Pi 5 and the Pi 4.
- Fixed: on the Pi 4 the firmware waited for ever when the VideoCore did not answer; the on-screen log now ends at the first change of the display.
- AmiPi603Update: "Update all..." asks whether to update the firmware too; before, it always did.
- Fixed: AmiPi603Update could read a firmware file back before AmigaOS had written all of it, and refuse a good file ("does not read back").
- New program: PiBench (Workbench) and GuestBench (Shell), the benchmark that was the separate ppc-mmu-bench project, with three new tests: integer work (G13), floating point work (G14) and a call of 68k code from PowerPC code (G15).
- Install-Amelinium 1.1 puts the browser's icon on the desktop.
- PiWiFi is now PiNet (1.2). It sets the clock from a time server as soon as the network is there, and then every six hours: a board without a clock chip starts with an old date, and AmiPi603Update then fails with a certificate error. The time server of the Time preferences is asked first, pool.ntp.org second; the time zone is the one of the Timezone preferences, and a change there corrects the clock at once.
- PiNet shows the address, netmask, gateway and name server a link got from DHCP.
- Updating renames the program: the old PiWiFi file goes, its icon and its line in `S:Network-Startup` move to PiNet.

## 0.4.0
- USB keyboards and mice (boot protocol) as the Amiga's own keyboard and mouse, on every supported Pi.
- USB hubs, nested too; devices can be plugged in and out while AmigaOS runs.
- USB storage read and write on the Raspberry Pi 5.
- USB socket of Compute Module carriers (Compute Module 4 and 5).
- Compute Module 5: wired network, AmigaOS from the eMMC.
- Paula copy on HDMI with a PiStorm16.
- PiMon 1.1: network address, Wi-Fi or cable. AmiPi603Update 1.3: clear message when a written file does not read back.
- Card Maker saves an image file only.

## 0.3.1
- Wi-Fi on the Raspberry Pi 5 beside the cable; PiWiFi: networks, join, forget, DHCP or fixed TCP/IP values.
- Programs have their own versions; AmiPi603Update 1.2 shows installed and released versions and updates the ticked ones; the list of programs comes from the release (`AmiPi603.req`).
- Install-Amelinium: fetches the Amelinium browser from Aminet.
- Faster memory allocation: the Chip RAM header bounds are kept in the firmware.
- OS4 finds every one of those disks: where another unit follows, `amigappc-sd.device` hides the "last disk" bits of the RDB from diskboot, which otherwise stopped there. The card is not written. Also fixes the loopback build of the driver.
- Every type 0x76 partition of the card is an Amiga disk (own RDB), not only the first: `amigappc-sd.device` 1.7 units 2 to 8 (up to 7 more), the firmware tells their sizes on ports 0x4c and 0x50, each with its own 32-bit sector numbers (no 128 GiB limit). Update firmware and driver together. Unit 0 and the boot partition on unit 1 stay as before.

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
