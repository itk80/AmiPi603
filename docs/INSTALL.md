# Installation

Build or obtain the artifacts listed in [BUILD.md](BUILD.md). Keep your existing working card and use a spare card for initial testing.

## Easiest way: AmiPi603 Card Maker

Download `AmiPi603-Card-Maker-<version>-windows.exe` or `-macos.zip` from the release. It contains everything AmiPi603 needs (PAL and NTSC firmware, drivers, the pinned Raspberry Pi and Wi-Fi files), so nothing else is downloaded or installed.

1. Put your AmigaOS 4.1 Final Edition Classic ISO, your Kickstart 3.1 A1200 ROM file and, optionally, the official Final Edition Update 1, 2 and 3 archives in one folder.
2. Start Card Maker (see *First start* below). Click **Choose folder…**. It finds the ISO, lists Kickstart ROMs with the tested A1200 3.1 ROM first, and recognises the updates and their order by checksum.
3. Choose PAL or NTSC, the size of the empty Work partition, and Ethernet or Wi-Fi. A Wi-Fi network name and password are written only to `config.txt` on the card.
4. Click **Create image** and choose where to save the image file. Building takes a few minutes.
5. Write the image to the SD card with Raspberry Pi Imager (*Use custom*, without its OS customisation) or balenaEtcher. Everything on the card is erased.

**First start.** The applications are not signed by Apple or Microsoft. On macOS, open the app once, then allow it in System Settings, Privacy & Security, **Open Anyway**. On Windows, if SmartScreen appears, choose **More info**, **Run anyway**. Download them only from the [AmiPi603 release page](https://github.com/itk80/AmiPi603/releases); `SHA256SUMS-card-maker.txt` there holds their checksums. The macOS app needs a Mac with Apple silicon; on an Intel Mac use the command-line builder.

Card Maker does not write to the card itself; it only saves the image file. On Linux, use the command-line builder below.

The command-line builder below gives the same card and every option.

## Inputs

- Your AmigaOS 4.1 Final Edition Classic ISO, including its System tree, Installation-Files, FastFileSystem, KickLayout-A1200, diskboot.config and RTG monitor/icon.
- Optional official Hyperion Final Edition Update 1, Update 2 53.14 and Update 3 53.34 LHA archives you own. These are not included or downloaded by AmiPi603.
- Your 512 KiB Kickstart 3.x dump. The tested board used Kickstart 3.1.
- The unpacked release folder (`AmiPi603-0.4.1-pal` or `AmiPi603-0.4.1-ntsc` from the release zip), passed as `--artifacts`. It must directly contain `AmiPi603.img`, `minirom.bin`, `emu68.dtbo`, `AmigaPPCRTG.card`, `W3D_AmigaPPC.library`, `amigappc-sd.device`, `amigappc-net.device` and `wifistatus`. Windows "Extract All" can create a nested `AmiPi603-0.4.1-pal\AmiPi603-0.4.1-pal` folder: use the inner one. `missing release artifact: amigappc-sd.device` means `--artifacts` points to the wrong folder.
- Internet access for the pinned official Raspberry Pi boot and Cypress Wi-Fi files (about 3.3 MB) and the PFS3 handler `pfs3aio` from Aminet (76 KB), or an offline folder prepared as below. The Raspberry Pi and Cypress files are not redistributed by AmiPi603; the builder fetches them on your machine.

## Windows

Install Python 3.11 or 3.12 and open PowerShell in the extracted source directory:

```powershell
py -3.12 -m pip install -r tools/mkcard/requirements.txt
py -3.12 tools/mkcard/amipi603-mkcard.py --iso "OS4FE.iso" --kickstart "kick31.rom" --artifacts "AmiPi603-0.4.1-pal" --output "AmiPi603.img" --install-mb 2048
```

Use `python3` on macOS/Linux. The builder downloads each required file from its official repository (`raspberrypi/firmware`, `RPi-Distro/firmware-nonfree`) at the exact revision recorded in `tools/mkcard/firmware-pins.json` and checks its SHA-256; no branch names and no unchecked fallback are used. The pinned files are the ones the reference A1200 runs with. Allow free space for the ISO extraction and several copies of the final image.

The card boots directly into an installed AmigaOS 4.1 system. **Do not run the OS4 installer on this card.**

The image builder does not open physical drives, invoke a shell or mount filesystems, and needs no root privileges. It refuses to overwrite an existing output. `--system-mb` defaults to 2048 (`--live-mb` remains an alias); `--install-mb 2048` adds an empty 2048 MiB DH1 Work. The ISO reader supports ISO9660 with Rock Ridge or Joliet and rejects unsupported links, relocation, interleaving and multi-extent files. The owned Classic ISO is exercised by the optional local test. Native Windows execution remains an acceptance test.

## Optional official OS4 updates

Repeat `--update FILE.lha` in installation order. For example, on Windows:

```powershell
py -3.12 tools/mkcard/amipi603-mkcard.py --iso "OS4FE.iso" --kickstart "kick31.rom" --artifacts "AmiPi603-0.4.1-pal" --output "AmiPi603-updated.img" --update "AmigaOS4.1FinalEditionUpdate1.lha" --update "AmigaOS4.1FinalEditionUpdate2-53.14.lha" --update "AmigaOS4.1FinalEditionUpdate3-53.34.lha"
```

Read and accept the terms accompanying your owned updates before using them. The builder applies each archive to the temporary installed volume root as a Classic Blizzard PPC installation. It never runs the supplied installer or scripts. Our drivers, monitor, network configuration, Warp3D selection and SD KickLayout/diskboot entries are applied **after all updates**. The resulting DH0 contains the installed, updated system at its root; input media and archives are unchanged. Without `--update`, the card contains the installed FE CD system without official updates.

Only these reviewed revisions are accepted, by whole-archive SHA-256 (filenames may differ):

| Update | Archive SHA-256 |
| --- | --- |
| 1 | `30674350d8cd4bff2d1d205369cc20345eb4d3450cb90231326c27159ec93396` |
| 2, 53.14 | `7d9ebb5e9c6e5ae6f28b260c3ad03a4128d927bd9fec15f4ae6e751d55484365` |
| 3, 53.34 | `12c4cdba16e2c3caf692f84d690d83765e8a27f2af022038b9a5892c6d1ce818` |

Every update copies Workbench and WorkbenchClassic to the system directory and Kickstart and KickstartClassic into its Kickstart directory. SDK and other machine packages are omitted. Top-level installer catalogs and user-interface resources are not system packages; locale catalogs inside selected packages are copied normally.

| Update | Additional Classic operations |
| --- | --- |
| 1 | Copy Preinstall Python modules first. Install MUI2016R1 only if muimaster.library is absent or below 21.1. Repair shared-library aliases, rename the underscored Installation Utility and Media Toolbox files when present, remove Utilities/CatComp, and append mounter.library to each existing Classic KickLayout if missing. |
| 2 | Require version.library 53.15 or newer. Copy Preinstall; back up Startup-Sequence and each existing generic/Classic KickLayout with `-preUpd2`. The Classic package replaces Startup-Sequence; **Classic KickLayouts are not edited or replaced by this update**. Install MUI2020R3 below 21.200 (or if absent), repair zlib/png aliases and the same underscored names, and remove CatComp. |
| 3 | Require version.library 53.18 or newer (Update 2 with its hotfix). Install MUI5 below 21.210 (or if absent). Remove the three zlib aliases plus libz.so.1.2.3 and libz.so.1.2.11, recreate the aliases for libz.so.1.2.13, and copy ChangeLog.guide and its icon to the system root. |

The MUI thresholds above follow the reviewed installers, not the bundled library versions: Update 2 contains 21.210 and Update 3 contains 21.227. Consequently Update 3 normally retains the MUI installed by Update 2. The installers impose no upper version.library bound; the tool does not invent one or sort the supplied updates. Supply them in the intended order to avoid downgrading files.

Shared-library soft links are represented by byte-identical **real copies**, supported by the image writer on all host platforms. This uses extra space and lacks link identity: replacing a target manually later will not refresh those copies. Update 1 also creates copies for the bzip2, fontconfig and harfbuzz aliases. Existing image-writer limitations remain: content is preserved, but Amiga protection bits, file comments and original timestamps are not reproduced. The comparison manifest checks paths, sizes and content hashes only.

LHA decompression is implemented in pure Python (lh0/lh5/lh6/lh7); no 7z, native extension or new pip dependency is needed for card creation. Unknown archive revisions, missing prerequisites, unreadable version tags, corrupt archives and unsupported extraction features stop the build before a final image is created. GUI-only actions, temporary running-system assigns and reboot requests have no persistent offline equivalent and are intentionally not run. No Classic package step requires executing Amiga code on the host.

Host checks: `python -B -m unittest discover -s tests/mkcard -v`. The optional local archive test compares every extracted file against 7z when the three owned archives and 7z are available; set `AMIPI603_OS4_ARCHIVES` to their folder. It skips otherwise. Tests contain only synthetic fixtures. Hardware boot and Windows execution still require acceptance testing.

## Offline use

On a machine with Internet access, fill a folder once:

```powershell
py -3.12 tools/mkcard/firmware_fetch.py --cache-dir firmware-cache
```

Copy the folder to the offline machine and add `--firmware-dir firmware-cache --offline` to the card command. Each pinned file in the folder is used only if its SHA-256 matches the pin. Without `--offline`, `--firmware-dir` works as a reusable cache that is filled on the first run.

`pfs3aio` is not pinned: every run without `--offline` downloads the latest one from Aminet over https, and the builder prints its version and SHA-256. It checks that the archive is intact and holds a PFS3 handler, not who built it. With `--offline` it uses the copy in the folder. See [FIRMWARE.md](FIRMWARE.md) for the pins.

## Cards made with 0.4.1 or earlier: large files load slowly

Their partitions are FFS, which needs one disk read for every 36 KB it skips in a file. A program that opens a large file and jumps inside it (Quake II does, for every file in its `pak0.pak`) then loads for a long time. More buffers keep those blocks in memory. Add this line to `S:User-Startup`:

```
AddBuffers DH0: 3000 >NIL:
```

It helps for files up to about 110 MB and takes 1.5 MB of memory. The first jump through a file is as slow as before. Updating the card does not add the line.

## Image contents

The MBR has a 126 MiB FAT32 boot partition starting at 1 MiB and a type 0x76 Amiga partition starting at 128 MiB. The Amiga area contains an RDB, the PFS3 handler `pfs3aio`, the ISO-supplied FastFileSystem, bootable PFS3 DH0 **System** (priority 5), and optional empty PFS3 DH1 **Work**. Both partitions have 600 buffers, MaxTransfer 0xFFFFFF, Mask 0x7FFFFFFE and names of up to 106 characters. `L:pfs3aio` is there for Media Toolbox, to make PFS3 partitions on further disks or to format one again. FastFileSystem stays in the RDB, so that an FFS (DOS7) partition added to the card later works too. `--ffs` makes DH0 and DH1 as FFS (DOS7) partitions without `pfs3aio`, as cards of 0.4.1 and earlier. The official installer leaves naming to its interactive Format step; this tool chooses `System`. Eight cylinders (2 MiB) are reserved for RDB structures and the filesystem within the requested system area. RDB metadata is ordered as Media Toolbox expects: RDSK, all PART blocks, FSHD blocks, then LSEG blocks. Reordering changes only block locations, their pointers, HighRDSKBlock and checksums; geometry, flags, partition environments and filesystem payload are retained.

DH0 has `C/`, `Devs/`, `Libs/`, `Kickstart/`, `Prefs/`, `S/`, `Storage/`, `Utilities/`, `MUI/`, `SObjs/` and the normal OS `System/` utilities drawer at the volume root. There is no enclosing Live `System/` directory, no CD root installer or Installation-Files/Installation-Support tree, and no first-boot post-install wizard.

The builder copies the CD system to the root, installs the target-volume Startup-Sequence and User-Startup, disk icon and RTG desktop defaults, clears the CD's active monitors and retains Storage/Monitors. It configures the A1200 layout with IDEFIX and CyberStorm SCSI disabled, BootVGA enabled, and the floppy workaround disabled (working DF0 assumed). Base-page and GREX options remain at their installer defaults. It completes the shared-library aliases as real copies and removes the Post-Install entry from the supplied WBStartup preferences. Transient CDPostInstall files and the optional InstallExtras launcher are omitted. Fonts remain as supplied by the disc; OS font-index regeneration is not simulated. Locale and input settings stay at the disc's defaults and can be changed in the OS4 Preferences. On the first boot the startup script opens Workbench on the HDMI (RTG) screen at 1024×768, 16 bit, and saves that choice; change it later in Prefs/ScreenMode.

Official updates are then applied in the supplied order. Our SD module and diskboot entries, RTG card and monitor, Warp3D driver/selection, network device/configuration and wifistatus are applied last. The only active monitor installed by the builder is AmigaPPCRTG. A hardware boot of this installed layout is still required; the earlier successful Live-card boot does not validate this changed layout.

With a release that has `AmiPi603-pi5.img` (0.3.0 and later) the FAT also holds that kernel, `cmdline-pi5.txt`, the Pi 5 device trees `bcm2712-rpi-5-b.dtb` and `bcm2712d0-rpi-5-b.dtb`, and a `config.txt` with `[pi4]`, `[pi5]` and `[all]` sections; the Pi chooses its section by itself. FAT contains Pi 4 `start4.elf`, `fixup4.dat`, `bcm2711-rpi-4-b.dtb`, `overlays/disable-bt.dtbo`, `LICENCE.broadcom`, `COPYING.linux`, our image and overlay, the three unchanged Wi-Fi files and the complete source `debian/copyright` as `CYPRESS-COPYRIGHT.txt`. A SHA256SUMS.json receipt records selected file digests. Pi 4 EEPROM boot does not require the older Pi bootcode.bin path.

`rom-bppc.bin` begins with your Kickstart and our minirom padded to 512 KiB each, followed by the AP603WF1 container. Its first 1 MiB is byte-identical to the combined ROM without Wi-Fi. The container adds names, lengths and SHA-256 plus zero padding; it never edits payload bytes. Do not redistribute generated ROMs or card images containing your licensed system material.

## Boot choices

`config.txt` is the configuration the reference A1200 runs with:

```
kernel=AmiPi603.img
initramfs rom-bppc.bin
arm_64bit=1
disable_splash=1
avoid_warnings=1
gpu_mem=32
enable_uart=1
dtoverlay=disable-bt
dtoverlay=emu68,ethernet,ppc_enable,blizzard_ppc,int2_gate,ppc_tb_mul=12
```

`--network wifi` leaves out `ethernet`; `--console` adds `rc` (the remote console has no authentication: use it only on a trusted network). The OS4 network device exposes one selected backend, not two simultaneous interfaces.

For Wi-Fi, add `dtparam=wifi_ssid=` followed by your network name and `dtparam=wifi_psk=` followed by your passphrase to config.txt, after the `dtoverlay=emu68` line. Credentials are not accepted on the builder command line or recorded in its receipts. A missing or invalid Wi-Fi container reports `firmware missing` and leaves Wi-Fi off; wired Ethernet does not need it.

The release firmware starts the Paula copy on HDMI by itself once OS4 and its RTG display are up. The Paula clock (NTSC or PAL) is chosen when the firmware is built; see [BUILD.md](BUILD.md).

## Write and boot

Use Raspberry Pi Imager's custom-image option or balenaEtcher, select the spare SD card and complete its write/verify step. Boot the A1200 directly into the installed system and verify RTG, SD, network and Paula audio. **Do not run the OS4 installer on DH0 or DH1.** DH1, when requested, is an empty Work data volume. Keep the existing working card until hardware acceptance is complete.

## Compute Module with eMMC

A Compute Module with eMMC has no SD slot: the eMMC is the card. Write the same image to it.

1. Put the module on a board that can start it as a USB device (a Compute Module IO board or another carrier with a boot jumper or switch, often marked `BOOT` or `nRPIBOOT`), set the jumper and connect the board's USB device port to your computer.
2. Run `rpiboot` from Raspberry Pi's [usbboot](https://github.com/raspberrypi/usbboot) (on Windows: the "rpiboot" installer). The eMMC shows up as a disk.
3. Write the card image to that disk with Raspberry Pi Imager's custom-image option or balenaEtcher, as for an SD card.
4. Remove the jumper, move the module to the PiStorm32-lite board and start the Amiga.

## Updating from AmigaOS: AmiPi603Update

From AmiPi603 0.2.6 on, an installed system updates itself. Start **AmiPi603Update** from its icon on the Workbench
(or `SYS:Utilities/AmiPi603Update`). It needs the network and AmiSSL 5.25 or newer (part of Final Edition Update 3).

The window shows the newest release on GitHub, the installed firmware and drivers, and a table of the programs:
the version of each one that is installed (from the file's own version text, as `Version` shows it) and the version
in the release on GitHub. Programs that are newer on GitHub are ticked; change the ticks as you like. Four buttons:

| Button | What it does |
|---|---|
| Update firmware | Writes `AmiPi603.img`, `overlays/emu68.dtbo` and the minirom part of `rom-bppc.bin` to the card's boot partition. Your Kickstart, the Wi-Fi files and `config.txt` stay. The previous files are kept as `*.prev`. |
| Update drivers | Runs the release's `Update-AmiPi603 PART=DRIVERS`: the drivers in `Kickstart/`, `Libs/` and `Devs/`. The first run keeps the old ones in `SYS:AmiPi603-backup/`. |
| Update ticked | Installs the ticked programs (AmiPi603Update, PiMon, PiNet, `wifistatus`, `Install-Amelinium`, PiBench, GuestBench) and no others. No restart is needed. |
| Update all... | All programs and the drivers. It asks first whether to update the firmware too; without your yes the firmware stays as it is. |

After a firmware or driver update switch the Amiga off and on.

**The clock.** PiNet sets it from the network, in the time zone of AmigaOS. A new system has none set and shows the wrong
hour: choose your zone in `Prefs/Timezone` and press **Save**. PiNet then corrects the clock within a few seconds.

Without a network, or to install a release you downloaded on another computer (from AmiPi603Update 1.4 on): copy the
release zip, `AmiPi603-<version>-pal.zip` or `AmiPi603-<version>-ntsc.zip`, as it is to a USB drive (FAT32), plug it into
the Pi, press **From file...** and choose the zip. The table then shows the versions in the file; the buttons work as before.
The zip keeps its name and is not unpacked by hand. The updater checks every file against the SHA-256 list inside the
zip: that finds a damaged copy, it does not tell where the zip came from, so take it from the release page. The updater of
0.4.0 (1.3) does not have the button: unpack `AmiPi603Update` from the zip, copy it to the USB drive too and start it from there.

Firmware and drivers carry the number of the release; each program has a version of its own. Nothing has to be
updated together. Each release carries `AmiPi603.req`, in the zip and as a small file next to it, which names the
versions of its programs and the oldest firmware and drivers its parts work with. When you choose one part and it needs a newer firmware or
newer drivers than the ones installed, the program says which and offers to update those too; you can also keep to
your choice or cancel. The programs themselves keep working on older firmware and drivers and say what is missing.
A release before 0.3.1 has no `AmiPi603.req`: the table shows "-" for it and its programs come with its drivers.

How it works, and what it sends:

- It asks `api.github.com` for the newest release of `itk80/AmiPi603` and downloads the zip for your Amiga (PAL or NTSC, as the running firmware says). TLS certificates are checked.
- The zip is compared with the SHA-256 GitHub publishes for it before anything is installed. Each firmware file is written under a new name, read back and compared, and only then replaces the old one.
- The boot partition appears as `AMIPI603:` while the program works (unit 1 of `amigappc-sd.device`, CrossDOS). AmigaOS may warn "Volume exceeds end of disk"; choose OK.
- On a card that does not start the Pi (network boot, no `start4.elf`) the firmware is left alone.
- After an update, the next start of the program downloads a small file `ok-<version>.txt` from the release once. Its download count on GitHub tells how many updates worked. Nothing else is sent, and no data about you or your machine.

From a Shell, without the window:

```
AmiPi603Update CHECK              ; show the newest and the installed versions, program by program
AmiPi603Update FIRMWARE           ; or DRIVERS, APPS (all programs), or ALL (all three, the firmware too)
AmiPi603Update DRIVERS APPS       ; everything but the firmware
AmiPi603Update PROGRAM PiNet      ; one program only
AmiPi603Update APPS FORCE         ; just the programs, whatever the release says they need
AmiPi603Update DOWNLOAD           ; fetch, check and unpack to T: only
AmiPi603Update ALL TAG v0.2.6     ; a named release instead of the newest
AmiPi603Update ALL FILE USB256:AmiPi603-0.4.1-pal.zip   ; the release zip on a disk, no network
```

From a Shell the program does not ask: when the chosen part needs more, it says so and stops, unless `FORCE` is given.
`PAL` or `NTSC` chooses the zip by hand. A system installed before 0.2.6 gets the program with `Update-AmiPi603`
(below); it then needs firmware 0.2.6 or newer to update the firmware.

## Updating an existing card

A new AmiPi603 version does not need a new card or a reinstalled AmigaOS. Unpack the new artifacts, then:

1. **Firmware, on your computer.** Insert the card; your computer mounts its boot partition (`AMIPI603`). Run:

   ```sh
   python3 tools/mkcard/amipi603-update-boot.py --boot <the mounted AMIPI603 partition> --artifacts AmiPi603-0.4.1-ntsc
   ```

   On Windows use the drive letter, for example `py -3.12 tools/mkcard/amipi603-update-boot.py --boot E:\ --artifacts AmiPi603-0.4.1-ntsc`.
   It replaces the firmware, the overlay and the minirom part of `rom-bppc.bin`, keeps your Kickstart, the Wi-Fi files
   and `config.txt`, and leaves the previous files next to them as `*.prev`. Eject the card safely and put it back in the Pi.
2. **Drivers, in AmigaOS.** Copy the artifacts folder to the Amiga (a FAT32 USB stick works with 0.2.0; with 0.1.0 use
   the network or another disk), then in a Shell:

   ```
   CD <the artifacts folder>
   Execute Update-AmiPi603
   ```

   The first run keeps the drivers in place in `SYS:AmiPi603-backup/`. Turn the Amiga off and on afterwards.

To go back, copy the files from `SYS:AmiPi603-backup/` to their places (the script's header lists them) and rename the
`*.prev` files on the boot partition back.

## USB storage

The artifact set includes `amigappc-usb.device`; the card builder installs it
as a Kickstart module. Plug a FAT32 USB stick into one of the Pi's USB-A ports:
it appears on the Workbench under its own label. A USB hub, a USB keyboard and a USB mouse work on the same ports, with no driver in AmigaOS. The OS4 mounter from Update 1–3
does the mounting; no diskboot.config entry, DOSDriver file or User-Startup
helper is needed. Close files before pulling the stick. See [USB.md](USB.md).
