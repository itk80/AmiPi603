# Building

Run the commands from the repository root. Use the toolbox image on Linux or Docker Desktop. Two inputs are not in this repository and are not downloaded by the build scripts: the AmigaOS 4 SDK (from Hyperion Entertainment), and the Picasso96 card driver headers `boardinfo.h` and `settings.h` (for example from the `platforms/amiga/rtg/rtg_driver_amiga` directory of the PiStorm project). The prebuilt release artifacts were produced with exactly these scripts.

```sh
docker build -t amipi603-toolbox -f docker/Dockerfile .
```

Set `SDK_SOURCE` and `P96_SOURCE` to the corresponding local input directories, then launch the toolbox:

```sh
docker run --rm -it -v "$PWD:/work" -v "$SDK_SOURCE:/sdk:ro" \
  -v "$P96_SOURCE:/p96:ro" \
  -w /work amipi603-toolbox bash
```

This mounts source at `/work`, your SDK at `/sdk` and the Picasso96 headers at `/p96`. The SDK mount must expose `base/Include/include_h` and `newlib-53.87/newlib/include`. In the container:

```sh
cd /work
SDK=/sdk P96=/p96 sh tools/build/build-drivers.sh
sh tools/build/build-minirom.sh
```

The driver builder emits all five product binaries plus `w3dtest` and `chipread` in `build/artifacts`. The network source is `drivers/net/os4_wifi.c`. In development it was built by a separate network script, not by the SD-only script. The minirom builder emits only our minirom, never a combined Kickstart ROM.

## Firmware

The copied upstream CMake project uses GNU AArch64 and PowerPC cross tools. Set the toolchain executables to the installed GCC 15 names if your distribution does not provide unversioned aliases. The toolbox creates the big-endian AArch64 stubs header required by the upstream build. Release builds use `AMIPI603_SKIP_BOOT_FILES=ON`: Pi boot firmware is obtained later by the card builder and is never packaged in our binary archive.

```sh
sh tools/build/build-firmware.sh                     # NTSC Amiga, Paula copy starts by itself
PAULA_CLOCK=3546895 sh tools/build/build-firmware.sh # PAL Amiga
```

The script holds the exact configuration of the reference hardware (PowerPC 603e in system mode, Blizzard PPC board model with 512 MB, software TLB of 8 ways with 4096 data and 512 instruction sets, USB storage, V3D, HDMI audio, Paula copy) and writes `build/artifacts/AmiPi603.img` and `emu68.dtbo`, and with `PI5=ON` (the default) the Raspberry Pi 5 kernel `AmiPi603-pi5.img` from the same tree (`PI5=OFF` skips it). It refuses to produce an image with embedded Wi-Fi files.

`3579545` is the NTSC Paula clock, matching the reference A1200. Use `3546895` for PAL. Do not select a clock merely from the HDMI monitor refresh rate. `AUTOSTART=OFF sh tools/build/build-firmware.sh` builds the manual variant, enabled later through the console. Record the clock and autostart setting in each artifact's release metadata. The feature flags above include the HDMI sink, listen-only Paula path and V3D backend.

The release firmware reads the Cypress Wi-Fi files from the AP603WF1 container the card builder appends to `rom-bppc.bin`; see [FIRMWARE.md](FIRMWARE.md). `-DWIFI_FIRMWARE_DIR=...` (embedding the files) is meant for private builds only: do not distribute such an image.

Upstream CMake still uses its historical internal target names. The published firmware artifact is renamed AmiPi603. 

## Updating Emu68

`firmware/` is the source tree of Emu68 with the AmiPi603 changes. It has no Git history of Emu68, so merge in a clone of Emu68, where Git knows the common base, and copy the result back:

```sh
git clone https://github.com/michalsc/Emu68 emu68-merge && cd emu68-merge
git checkout -b amipi603 v26.0                      # the base named in NOTICE
git rm -rq . && cp -R <AmiPi603>/firmware/. . && git add -Af && git commit -m "AmiPi603"
git merge <new Emu68 tag>                           # resolve, build, test, commit
git archive HEAD | tar x -C <AmiPi603>/firmware     # into an emptied firmware/
```

Then name the new base in `NOTICE` and in the first line of the recipe above. To keep the next merge small, leave the files of Emu68 as they are where possible: put AmiPi603 code into its own files and call it from a short block under `#if PPC_SYSTEM_MODE`, `PPC_BRIDGE` or `PPC_BOARD`, or under `globals.blizzard_ppc`. Do not reformat or reorder upstream code.

| Part | Files of Emu68 | AmiPi603 additions |
|---|---|---|
| PowerPC engine | `src/PPC_*.cpp`, `include/PPC.h`, `include/emu68/ppc/` | `PPC_MMU.cpp`, `PPC_Bridge.cpp`, and in `include/emu68/ppc/`: `system_*`, `decrementer.hpp`, `fault_search.hpp`, `flag_liveness.hpp`, `fprf.hpp`, `stream_loop.hpp` |
| Raspberry Pi 5 | `src/bcm2712/start_bcm2712.c`, `support_bcm2712.c`, `bcm2712_*`, `src/pistorm/ps_bcm2712_*.c` | `src/bcm2712/ppc_*` (`ppc_support_screen.inc` and `ppc_support_monitor.inc` belong to `support_bcm2712.c`), `pi5_*`, `v71_*`, `v3d71.c` |
| Pi 4 bus code | `src/pistorm/ps_protocol.c`, `src/raspi/` | hooks in these files |
| Board and devices | - | `src/boards/`, `src/usb/` |

## Card Maker

AmiPi603 Card Maker (`tools/mkcard/amipi603-card.py`) is built for each release, after the PAL and NTSC release folders exist, on a Mac with Python 3.12 and Tk (for example Homebrew `python-tk@3.12`) and Docker:

```sh
sh tools/build/build-card-app.sh <folder with AmiPi603-X-pal and AmiPi603-X-ntsc> <X>
```

It copies both release folders and the pinned Raspberry Pi and Wi-Fi files (downloaded and checked against `tools/mkcard/firmware-pins.json`) into the app, builds the macOS app with PyInstaller and the Windows executable with PyInstaller under Wine (Docker image `tobix/pywine:3.11`), and writes `AmiPi603-Card-Maker-X-macos.zip`, `AmiPi603-Card-Maker-X-windows.exe` and `SHA256SUMS-card-maker.txt` to `build/card-app/out`. Check each build without a window: `<app or exe> --selftest <folder with your ISO, Kickstart and updates> <new image file>` builds a card image with the bundled files. Card Maker carries one release, so a new release needs a new Card Maker; cards already in use are updated from AmigaOS with AmiPi603Update.

## Release steps

1. Firmware for NTSC and PAL (each with `AmiPi603-pi5.img`), drivers and minirom as above; package each variant folder with its `README.txt` and `SHA256SUMS.txt`.
2. Card Maker for that version, as above, and its `--selftest` on both builds.
3. Host verification below, then the release notes and the changelog.
4. Publish the two variant archives, the two Card Maker files and `SHA256SUMS-card-maker.txt` together.
5. End the release notes with: "AmiPi603 is built on [Emu68](https://github.com/michalsc/Emu68) by Michal Schulz and [PiStorm](https://github.com/captain-amygdala/pistorm) by Claude Schwarz."

## Host verification

A C/C++ compiler, Clang with AArch64 big-endian support, CMake, Python and a POSIX shell are needed for the native suites. Run from the exported tree:

```sh
sh tests/run-host.sh
python3 -m pip install -r tools/mkcard/requirements.txt
python3 -B tests/mkcard/test_mkcard.py
```

The PowerPC engine has a test of its own on QEMU, to run after changes to it and after an update of Emu68. It is not part of `run-host.sh` because it builds two kernels first, which takes some minutes:

```sh
sh tests/ppc-qemu/run.sh                 # engine settings of the Pi 4 and the Pi 5 kernels
SEEDS="5 6 7" sh tests/ppc-qemu/run.sh pi5
```

It runs 630 random instruction tests and programs per seed on the engine and on `qemu-ppc`, and privileged tests (exceptions, address translation, mode switches, decrementer, changed code) against `system.expected`. The kernels have neither PiStorm nor the Blizzard board: board events, the bus and the Pi 5 hardware need an Amiga. Two things are left out on purpose. The class of a denormalized single in FPSCR: qemu-ppc reports the one of the number as a double. And `fmadds` and its relatives where the double lies exactly between two singles: Emu68 rounds twice, and the last place can be off by one.

Optional reference checks accept `MESA_SOURCE` pointing to the `src` directory of Mesa revision `5719eb72fdfa70add61954c51e066b7d3642c729`. Mesa sources are not bundled. `W3D_INTERFACE_TABLE` can supply an independent local interface table; its absence skips only those comparisons. `PAULA_BUS_BASELINE` can supply an older bus source for object comparison. Optional music fixtures belong under `tests/reference/mods`. Missing references produce explicit SKIP output, not passes. The approved inherited headers are present, so their firmware call-site compilation checks run again.

## Inherited inputs and hardware acceptance

The AROS files, WarpOS header and PiStorm FPGA images are included byte for byte from Emu68 61a61f7 (tlsf.c from v26.0). See NOTICE and [PROVENANCE.md](PROVENANCE.md). No Pi boot or Cypress payloads are added to the release artifact directory. Follow [FIRMWARE.md](FIRMWARE.md) for the network-boot container check before declaring the new loader hardware-validated.
