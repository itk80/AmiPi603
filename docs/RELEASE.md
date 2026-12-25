# Release notes

## 0.4.0 — USB keyboard, mouse and hubs; Compute Module 5 and eMMC (preview)

- **New: USB keyboard and mouse.** A USB keyboard and a USB mouse on the Pi work as the Amiga's own keyboard and mouse: no driver in AmigaOS, from the first screen on, and the Amiga's keyboard and mouse keep working beside them. Three mouse buttons, Caps Lock, key repeat and Ctrl-Amiga-Amiga as usual.
- **New: USB hubs.** Several devices on one port, also a hub behind a hub. Devices can be plugged in and pulled out while AmigaOS runs.
- **USB storage read and write on the Raspberry Pi 5.** It was read only before.
- **New: the USB socket of Compute Module carriers.** A PiStorm32-lite board made for the Compute Module 4 has one USB socket wired to the module itself; it now works with a Compute Module 4 and a Compute Module 5, with the same hubs, keyboards, mice and storage.
- **New: Compute Module 5.** It starts with the Pi 5 kernel on a carrier made for the Compute Module 4: wired network, the USB socket of the carrier (USB 2.0), and AmigaOS from the module's eMMC.
- **New: AmigaOS from the eMMC of a Compute Module.** A module with eMMC has no SD slot; the firmware now uses the eMMC as the card. Write the card image to the eMMC with `rpiboot`: put the module on a board with a boot jumper, connect it by USB, run `rpiboot`, and write the image to the disk that appears ([steps](https://github.com/itk80/AmiPi603/blob/main/docs/INSTALL.md#compute-module-with-emmc)).
- **Paula sound on HDMI with a PiStorm16** and a Pi 4 or Compute Module 4 (tried by a user on an Amiga 600). Before, the copy of Paula on HDMI was silent there.
- **PiMon 1.1** shows the network address and whether it is Wi-Fi or the cable.
- **AmiPi603Update 1.3.** When a file written to the card does not read back as written, it now says what differs (bytes written and read), that the boot partition is probably full or that the card may be failing, and that the installed file was left as it was.
- **Card Maker writes an image file only.** Writing straight to a card was removed: write the image with Raspberry Pi Imager or balenaEtcher.
- **Updating.** Firmware, drivers and programs changed. From 0.2.6 or later: AmiPi603Update, *Update firmware* and *Update drivers*, then a restart.
- **Limits:** keyboards and mice in boot protocol only (most plain ones; no wheel, no extra keys); a USB 3 hub is used as a USB 2.0 hub, so storage behind it runs at USB 2.0 speed; on a Compute Module while a file is copied to USB storage the mouse may move less smoothly; Wi-Fi on a Compute Module 5 was not tried (the module used has no radio).
- **Tested** on an Amiga 1200 (PAL build), with kernels of the same source built for the tests: a hub with a mouse, a keyboard and a FAT32 stick on a Compute Module 5, a Compute Module 4, a Raspberry Pi 4 and a Raspberry Pi 5; a 4 MiB file written to the stick and read back identical on both Compute Modules; devices swapped while AmigaOS ran on both Compute Modules; HDMI sound on a PiStorm32 with the PiStorm16 change in the kernel. The Pi 5 kernel of this release started a Compute Module 5 from its eMMC over the network. Card Maker 0.4.0 on macOS built a card image.

## 0.3.1 — Wi-Fi on the Raspberry Pi 5, PiWiFi and programs that update on their own (preview)

- **Install-Amelinium.** A script (in Utilities, with an icon on the desktop of new cards) that downloads the Amelinium web browser from Aminet with the system's Python and unpacks its AmigaOS 4 programs into `SYS:Amelinium` (`TO=` for another drawer). The browser itself is not part of AmiPi603. AmiPi603Update lists and updates the script like the programs.
- **The updater takes its list of programs from the release.** `AmiPi603.req` names each program, its version and where it is installed; AmiPi603Update 1.2 shows and installs what is listed there (up to 12), so a later release can add a program without a new updater.
- **Programs are a part of their own.** The sources of AmiPi603Update, PiMon and PiWiFi are in `apps/`. Each program has its own version (`Version` shows it). AmiPi603Update 1.2 lists them with the installed version and the one on GitHub, ticks the newer ones and installs the ones you leave ticked ("Update ticked"; `PROGRAM <name>` or `APPS` from a Shell). No restart is needed. `Update-AmiPi603` takes `PART=DRIVERS` or `PART=APPS`.
- **The parts say what they need.** `AmiPi603.req`, in the zip and as a file of the release, names the versions of the programs and the oldest firmware and drivers its programs, drivers and firmware work with. When the part you chose needs more than is installed, AmiPi603Update proposes to update that too.
- **New: Wi-Fi on the Raspberry Pi 5.** The Pi 5 kernel brings up the Pi's own radio beside the cable: one AmigaOS interface, the cable first, the radio while the cable is away.
- **Every Amiga disk of the card.** Each partition of type 0x76 on the SD card is an Amiga disk with its own RDB, not only the first: `amigappc-sd.device` 1.7 gives them as units 2 to 8. Thanks to dcutugno for the changes (pull requests #6 and #7).
- **Faster memory allocation.** The firmware keeps the two words of the Chip RAM header that AmigaOS reads at every allocation. On the Pi 5 an `AllocVec`/`FreeVec` pair of 64 bytes went from about 8.5 µs to 3.4 µs.
- **New: PiWiFi** (`SYS:Utilities/PiWiFi`): the Wi-Fi networks in reach, join and forget, and DHCP or fixed TCP/IP values for the cable and for Wi-Fi. Fixed values are applied at once; DHCP is done at the start of the system. Card Maker puts it on new cards, with an icon on the desktop. On a Pi 4 or Compute Module 4 the network is chosen at the start (cable or Wi-Fi, in `config.txt`); a card that starts with the cable has no radio for PiWiFi to scan.
- **Updating.** Firmware, drivers and programs changed. From 0.2.6 or later: AmiPi603Update, *Update firmware* and *Update drivers*, then a restart; the new AmiPi603Update, PiWiFi and `Install-Amelinium` come with the drivers. A card made before 0.3.0 has no Pi 5 kernel: make a new card for a Pi 5.
- **Limits:** Wi-Fi on the Pi 5 needs the network name and passphrase once, in PiWiFi; DHCP on a newly joined network is done at the next start. Install-Amelinium needs the network; the browser needs AmiSSL for HTTPS pages.
- **Tested** on an Amiga 1200 (PAL build) with a Raspberry Pi 5 started over the network: Workbench, the wired network with the Wi-Fi code in the kernel, the PiWiFi window and its network list, a start from a card with one Amiga disk with the new firmware and the SD driver of 0.3.0, Install-Amelinium from its icon (Amelinium 2.0.4), AmiPi603Update 1.2 with the program table. A new card made by Card Maker 0.3.1 on macOS started on the Pi 5; there Wi-Fi was joined with PiWiFi, the network moved to Wi-Fi when the cable was pulled, Install-Amelinium fetched the browser and it started, and AmiPi603Update opened. The same card started on a Raspberry Pi 4 Model B: Workbench, the wired network, AmiPi603Update and Install-Amelinium.
- **Not yet tested** with this release: the Compute Module 4; installing this release with AmiPi603Update from 0.3.0; a card with more than one type 0x76 partition (the new card, with one Amiga disk, runs `amigappc-sd.device` 1.7); a card written by Card Maker 0.3.1 on Windows; the NTSC build.

## 0.3.0 — Raspberry Pi 5 and Card Maker (preview)

- **New: Raspberry Pi 5.** The release has two kernels: `AmiPi603.img` for the Pi 4 and Compute Module 4, `AmiPi603-pi5.img` for the Pi 5. Card Maker writes both and a `config.txt` with `[pi4]` and `[pi5]` sections, so one card starts on either Pi. The Pi 5 boots from the SD card with `os_check=0` and uses its own device trees, fetched and checked like the Pi 4 files.
- **New: AmiPi603 Card Maker,** an application that makes the SD card, for Windows and for macOS on Apple silicon. Choose the folder with your AmigaOS 4.1 FE Classic ISO, Kickstart 3.1 A1200 ROM and optional updates, and click *Create card*: it builds the system and saves an image file or writes the card. Everything else it needs is inside. **Recommended:** let Card Maker save an image file (*Write to*: *An image file*) and write that image to the card with Raspberry Pi Imager or balenaEtcher, rather than writing the card directly from Card Maker. The applications are not signed by Apple or Microsoft; [INSTALL.md](INSTALL.md#easiest-way-amipi603-card-maker) shows how to start them the first time.
- **On the Pi 5:** wired Ethernet (RP1), the RTG card with 16, 32 and 8-bit screens on a 1920x1080 HDMI output, Warp3D on the V3D 7.1 GPU, the SD card, USB storage read only, PiMon and AmiPi603Update through the same monitor port as on the Pi 4, and the Paula copy on HDMI with the PAL or NTSC clock of the build.
- **Limits on the Pi 5:** no Wi-Fi; USB storage is read only, plug it in with the power off; the SD card runs at 25 MHz; no AHI driver; network packets are picked up at the vertical blank (no interrupt); the Pi 5 needs its active cooler.
- **AmiPi603Update** also writes `AmiPi603-pi5.img` when the card and the release have it. A card made before 0.3.0 has no Pi 5 kernel: make a new card for a Pi 5.
- **Pi 4:** release builds drop the bridge unit watch (2–4 % faster calls in `ppcbench`) and invalidate the software TLB sparsely (`tlbie` 8.5–10.7 µs → 1.9–3.2 µs; no errors in an 8-minute memory test).
- One source tree builds both kernels. See [PROVENANCE.md](PROVENANCE.md) for the Pi 5 FPGA image.
- **Known:** a Raspberry Pi 5 sometimes does not start AmigaOS at the first power-on. Switch the Amiga off, wait ten seconds and switch it on again; if it keeps happening, check that the Pi 5 sits firmly in the PiStorm.
- **Tested** on an Amiga 1200 (PAL build): Raspberry Pi 5 (2 GB) with the release kernel started over the network: Workbench, wired network, 8-bit screens, Quake with sound on HDMI, PiMon. The same SD card, built by Card Maker, also started AmigaOS on that Raspberry Pi 5 and on a Raspberry Pi 4 Model B. Raspberry Pi 4 Model B over the network: Workbench, PiMon and AmiPi603Update's check; `ppcbench` no slower than 0.2.7.
- **Not yet tested** with this release: the Compute Module 4, the NTSC build, a card written by Card Maker on Windows. The Compute Module 5 is not supported yet; tests are planned.

## 0.2.7 — SDL2 windows, 8-bit screens and a more robust PowerPC (preview)

- **New: SoftComposite.** Programs that draw with SDL2's default renderer (compositing) showed a black or grey window: the RTG card has no compositing hardware, and AmigaOS has no software path for the triangle mode SDL2 uses. SoftComposite does that compositing on the CPU. Heart of Darkness, Death Rally and the Blues Brothers / Prehistorik 2 engine now show their picture. It is installed in `LIBS:Picasso96/` and started from `S:User-Startup`; create `S:SoftComposite.off` to switch it off.
- **New: 8-bit screen modes (CLUT) on the RTG card,** in every resolution. Programs that draw 8-bit pictures, such as the software renderer of Quake for AmigaOS 4, show the right picture instead of a garbled one. The card offers these modes only with this firmware or newer.
- **Fixed: waiting for the vertical blank on RTG screens returned at once.** `WaitBOVP` now waits for the next vertical blank, about 60 times a second, so programs that pace themselves with it get a steady frame rate and leave the CPU to others meanwhile.
- **Fixed in the PowerPC emulation:** a data storage exception could overwrite two registers (r0 and the stack pointer r1) of the interrupted task, a way for a recoverable fault to turn into a crash. In our memory benchmark only one case (calls spread over 64 code pages) became about 3 % slower.
- **PiMon** shows whether a process runs native PowerPC or 68k code. PiMon is now described in [PIMON.md](PIMON.md).
- The remote console can take a screenshot without AmigaOS: `tools/amipi603-console.py <address> shot picture.png`.
- Firmware and drivers changed: update both with AmiPi603Update. `Update-AmiPi603` also installs SoftComposite and adds it to `S:User-Startup`.
- Known: SoftComposite works on the CPU and is slower than compositing hardware. Programs that need Warp3D Nova or OpenGL ES 2 (for example the 3D view of Alien Breed 3D) still do not draw; some games hang when they quit.
- Tested on an Amiga 1200 with a Compute Module 4 (PAL build). Not yet tested: the NTSC build and a Pi 4 Model B with this release.

## 0.2.6 — updater for AmigaOS, network on the Compute Module 4 (preview)

- **New: AmiPi603Update.** A program for AmigaOS 4.1 that fetches the newest release from GitHub and installs the firmware, the drivers or both, without taking the card out. New cards get it in `SYS:Utilities` with an icon on the Workbench. See [INSTALL.md](INSTALL.md#updating-from-amigaos-amipi603update).
- **Fixed: no wired network on a Compute Module 4 started from the card.** The Ethernet PHY was addressed as on the Pi 4 Model B; on a CM4 it sits at another address and was never set up, so AmigaOS got no address from DHCP. The firmware now finds the PHY.
- **Faster 2D graphics.** Screen-to-screen copies and the picture copy to HDMI read ahead; a program probing an unknown instruction no longer holds the CPU for tens of milliseconds. GfxBench2D at 1920x1080x16 on a CM4: about 3500 points, from about 3140.
- `amigappc-sd.device` 1.6 gives AmigaOS the card's FAT boot partition as unit 1 (for the updater). The firmware reports its release number and whether it is a PAL or NTSC build.
- Firmware and the SD driver changed. **Coming from 0.2.5 or older, update once the old way** (`amipi603-update-boot.py` on your computer, then `Update-AmiPi603` in AmigaOS): the old firmware and SD driver do not show AmigaOS the boot partition. From 0.2.6 on AmiPi603Update does both.
- Known: when AmiPi603Update mounts the boot partition, AmigaOS may show "Volume exceeds end of disk". Choose OK; the partition and the file system have the same size, and the written files are read back and compared before they replace the old ones.
- Tested on an Amiga 1200 with a Compute Module 4 (PAL build, firmware update from AmigaOS verified on the card). Not yet tested: the NTSC build, a Pi 4 Model B with this release, and the driver update through the program's window.

## 0.2.5 — boots with the default options (preview)

- **Fixed: AmigaOS did not boot with the options the card builder writes.** The boot stopped on the PiStorm logo, or the Workbench appeared and froze (issues #1 and #3). The Ethernet controller is now brought up at power-on, with or without `rc` in `config.txt`, and no longer while AmigaOS is already running. If a boot still stops, switch the Amiga off and on again.
- The wired network is served by another core, and a failed SD read is repeated before the error reaches AmigaOS.
- Only the firmware changed since 0.2.3: `amipi603-update-boot.py` is enough when the 0.2.3 drivers are installed. Coming from an older version, also run `Update-AmiPi603`.

## 0.2.4 — SD clock check accepts the rate real boards report (preview)

- **0.2.3 could leave the SD card down.** The clock read at takeover was accepted only up to exactly 250000000 Hz. The Raspberry Pi firmware reports the real PLL rate, and some boards say 250000496 Hz; there the SD port refused to start (issue #1). The accepted range is now 10 to 300 MHz.
- Only the firmware changed since 0.2.3: `amipi603-update-boot.py` is enough when the 0.2.3 drivers are installed. Coming from an older version, also run `Update-AmiPi603`.

## 0.2.3 — SD card clock fix and newer graphics drivers (preview)

- **The SD card ran 2.5 times too fast.** The Kickstart-side SD driver changes the controller's clock from 100 to 250 MHz while it loads AmigaOS; the AmiPi603 SD port kept dividing for 100 MHz. A card asked for 25 MHz ran at 62.5 MHz, and "50 MHz high speed" was 125 MHz. Some cards and boards coped; others gave command CRC errors, a boot that worked only sometimes, and a sluggish system (issue #1). The port now reads the clock when AmigaOS takes the card over; the screen log shows `[SD] EMMC2 clock at takeover 250000000 Hz (was 100000000)`. All earlier versions are affected: please update.
- **AmigaPPCRTG.card 53.5.** Complete board information for Picasso96, so tools that ask for it (Ranger's graphics board page, GfxBench2D) no longer crash; faster 16-bit operations.
- **W3D_AmigaPPC.library 53.5.** Fewer and larger batches to the GPU and a quicker texture upload path.
- Firmware and both graphics drivers changed, so update the boot partition **and** run `Update-AmiPi603` in AmigaOS: see [INSTALL.md](INSTALL.md#updating-an-existing-card).

0.2.2, which carried only the SD fix, was withdrawn in favour of this release.

## 0.2.1 — SD card fix (preview)

- **SD cards that fail at 50 MHz.** Some cards, or their contacts, return a data error on the first read after the switch to the 50 MHz high-speed clock. AmiPi603 then reported no disk and AmigaOS 4.1 did not boot (issue #1). The card is now brought up again at 25 MHz; the screen log shows `[SD] high speed: fell back to 25 MHz until reset`.
- Everything else is as in 0.2.0. Existing cards update without reinstalling: see [INSTALL.md](INSTALL.md#updating-an-existing-card). Only the firmware changed; the AmigaOS drivers are the same as in 0.2.0.


## 0.2.0 — USB storage and a larger software TLB (preview)

Source and two sets of prebuilt artifacts: `AmiPi603-0.2.0-ntsc.zip` and `AmiPi603-0.2.0-pal.zip` (they differ only in the Paula clock of the HDMI audio copy). As before, no Raspberry Pi, Cypress, Kickstart or AmigaOS files are included.

### New

- **USB storage.** FAT32 flash drives on the Raspberry Pi's USB-A ports appear on the Workbench under their own label, through the new native `amigappc-usb.device` and the OS4 mounter. Reading, writing, removal and reinsertion while AmigaOS runs. See [USB.md](USB.md).
- **Faster memory-heavy programs.** The emulated 603e software TLB now covers 128 MiB of data pages (was 16 MiB) and 16 MiB of code pages, and the JIT drops dead integer flag updates and unrolls short copy loops. In our MMU benchmark, page-scattered access over 32 MiB became 12 to 79 times faster; GLQuake demo1 went from 33.3 to 34.9 fps.
- **Updating without reinstalling.** `tools/mkcard/amipi603-update-boot.py` updates the firmware on an existing card from your computer, and the `Update-AmiPi603` script in the artifacts updates the AmigaOS drivers; AmigaOS and your settings stay. See [INSTALL.md](INSTALL.md#updating-an-existing-card).
- **Card builder.** Installs `amigappc-usb.device`; no longer leaves the Extras Installer icon in the dock, which made AmiDock complain at every boot.

### Verified on the reference machine (Amiga 1200, PiStorm32-lite, Raspberry Pi 4, NTSC)

- USB: one 2 GB FAT32 stick behind the Pi's internal hub; mounting, 32 MiB read and write with identical read-back, hot-plug.
- MMU benchmark (15 cases, 10 trials each) and GLQuake on the 0.2.0 configuration; all benchmark data checks passed.

### Not yet verified

- Other USB sticks, card readers, superfloppy and 4K-sector media, USB hubs.
- Memory allocation timing: one benchmark case (alloc/free pairs) was slower on the 0.2.0 build in one boot; it varies widely between boots and is under investigation.
- Everything listed as not verified for 0.1.0 below.


## 0.1.0 — first public release (preview)

Source and two sets of prebuilt artifacts: `AmiPi603-0.1.0-ntsc.zip` and `AmiPi603-0.1.0-pal.zip`. They differ only in the Paula clock used for the HDMI audio copy. Each archive holds the firmware image, the `emu68` overlay, the minirom, the AmigaOS 4.1 drivers and two test programs, with SHA-256 sums. No Raspberry Pi, Cypress, Kickstart or AmigaOS files are included; the card builder fetches the Raspberry Pi and Cypress files on your machine and takes AmigaOS and the Kickstart from your own copies.

### Verified on the reference machine (Amiga 1200, PiStorm32-lite, Raspberry Pi 4, NTSC)

- Firmware built from this source tree boots AmigaOS 4.1 Final Edition; RTG, SD, wired Ethernet, Warp3D on V3D and the Paula copy on HDMI work (see [STATUS.md](STATUS.md)).
- Drivers built from this source tree have the same machine code as the builds used for the measurements.
- Wi-Fi firmware loaded from the container appended to the ROM file: chip start and network scan.
- The PAL firmware boots on the same machine.
- A card written with an image from the card builder — made from the original AmigaOS 4.1 Final Edition Classic disc (53.71) with Update 1, 2 and 3 applied by the builder — boots straight into the installed Workbench on the HDMI screen; RTG, SD, the network device and the Paula copy start, and Media Toolbox accepts the card's RDB.
- The system the builder installs matches, file for file, a system installed with the official installer and update installers (8,907 identical files; every remaining difference is explained: rebuilt font indexes, soft links stored as copies, deliberately omitted optional extras).

### Not yet verified

- Joining a Wi-Fi network with the release firmware (earlier development builds did).
- The PAL firmware on a PAL Amiga.
- The card builder on Windows (tested on macOS; it uses only Python and needs no administrator rights).
- Any machine other than the reference one.

Reports on any of these are welcome in the issue tracker.
