# Pi USB storage, keyboards, mice and hubs

From 0.4.0: USB hubs (also a hub behind a hub), USB keyboards and USB mice. A keyboard and a mouse are shown to the
Amiga as its own keyboard and mouse, so they need no driver and work beside the Amiga's own. Boot protocol only: no
wheel and no extra keys. A USB 3 hub is used as a USB 2.0 hub. Storage is read and write on every supported Pi; on a
board made for a Compute Module the one USB socket (USB 2.0, the controller of the module itself) is used.

The Pi 4 USB-A ports are handled by the ARM PCIe/VL805/xHCI/Bulk-Only backend.
AmigaOS sees `amigappc-usb.device`, a native removable block device. This is not
an OS4 host-controller driver. The existing OS4 mounter and CrossDOS supply
partition mounting, FAT32 long filenames and volume labels.

Verified on the reference machine with a 2 GB FAT32 stick: automatic mounting with
the stick's own volume label, reading (about 3.6 MB/s), writing (about 0.5 MB/s,
file read back identical), and removal and reinsertion while AmigaOS runs.
Other sticks, card readers, superfloppy media and 4K-block devices are untested.
`PPC_USB` is **ON** in `tools/build/build-firmware.sh`; build with `PPC_USB=OFF`
to leave the USB controller untouched, or `PPC_USB_READ_ONLY=ON` to refuse writes. Build the native drivers
with the normal SDK/toolbox recipe in `tools/build/build-drivers.sh`; this now
also produces `amigappc-usb.device`. The card builder installs this artifact in
Kickstart and adds its module line. Older artifact sets without it remain usable
without USB support. Use owned FE Update 1–3 media so mounter.library is present.
Do not add USB to diskboot.config or create duplicate DOSDrivers mount files.

Public raw units 0..255 are stable topology/LUN slots (first detected storage
LUN = unit 0). The device task polls media changes every 15 VBlanks, costing
one MMIO read when unchanged. Mounted filesystem aliases start at 256 and bind
a specific insertion; stale handles can never access replacement media. OS4
chooses DOS names from the `USB` prefix hint; use `Info` to discover the actual
name, for example USB256:. The volume label comes from the medium, not that DOS
name. Removing busy media can leave a retained volume until its files/locks
are closed. Do not remove media during writes.

Acceptance checks for other sticks and setups, booting OS4 from SD:

1. Keep a working USB-OFF firmware and backup the active KickLayout. Boot the
   new read-only build without a stick. SD boot, sound and graphics should work.
2. Insert the FAT32 stick, inspect `usb state` using the remote console and run
   `Version amigappc-usb.device`, `Info`, then `List "USB DISK:"` (substitute
   your stick's label). Expect the existing label and long filenames.
3. Reboot with USB writes enabled. Copy a disposable file from RAM: to the
   displayed USB volume and back; compare the contents on both systems.
   Close files/windows, change to RAM:, and run `Dismount USB256:` using the
   actual DOS name from Info (no SOFT/FORCE). Remove only after successful
   filesystem shutdown and cache flush. Repeat with
   another MBR stick, a FAT32 superfloppy, and a 4K-block device if available.
4. Observe removal and reinsert, including a different medium. The public raw
   unit is stable in the same socket; mounted aliases change. Old open handles
   must report media changed, never read or write the replacement.
5. Repeat while SD file copies and audio/graphics are active. Capture console
   counters and report stalls, errors, SD delay, audio underruns and any boot
   regression. Model timings are not hardware deadline measurements.

Rollback: restore the USB-OFF firmware; comment the USB MODULE line in the
active KickLayout if needed. No FAT driver or USB-specific User-Startup entry
is installed. `USB_AUTOMOUNT=0` when building the native driver isolates raw
block-device tests. This version remains resident until reboot.
