#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Build an AmiPi603 SD image from your own AmigaOS 4.1 ISO and the release artifacts."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import sys
import tempfile
import tarfile
import firmware_fetch
import os4_updates
import os4_install
import rdb_order
import wifi_container
from iso9660 import ISO, amiga_name

MIB = 1024 * 1024
BOOT_START = 2048
AMIGA_START = 128 * 2048
BOOT_SECTORS = 126 * 2048
BOOT_FILES = tuple(firmware_fetch.PINS['boot'])
USB_DRIVER = 'amigappc-usb.device'  # optional in older release artifact sets
# S/User-Startup: SoftComposite starts in the background; *>NIL: keeps the startup console from staying open
SOFTCOMPOSITE_BLOCK = (';BEGIN AmiPi603 SoftComposite\n'
                       'If EXISTS LIBS:Picasso96/SoftComposite\n'
                       '  If NOT EXISTS S:SoftComposite.off\n'
                       '    Run >NIL: <NIL: *>NIL: LIBS:Picasso96/SoftComposite\n'
                       '  EndIf\n'
                       'EndIf\n'
                       ';END AmiPi603 SoftComposite\n')
# S/Network-Startup: PiNet stays in the background and puts fixed TCP/IP values in when the link changes
PINET_WATCH = 'Run >NIL: SYS:Utilities/PiNet WATCH\n'
# S/User-Startup: the 3D driver over Mesa. GLLib loads the library where the firmware has the GL host (a Pi 5 or
# Compute Module 5) and does nothing elsewhere; the system's own MiniGL in Libs/ stays as it is.
GL_BLOCK = (';BEGIN AmiPi603 GL\n'
            'If EXISTS LIBS:AmiPi603/minigl.library\n'
            '  If NOT EXISTS S:AmiPi603GL.off\n'
            '    C:GLLib >NIL: LIBS:AmiPi603/minigl.library\n'
            '  EndIf\n'
            'EndIf\n'
            ';END AmiPi603 GL\n')
GL_ARCHIVE = 'AmiPi603-gl.tgz'    # optional release artifact: Mesa and its server for the firmware's GL host
ROM_FILE_MAX = 16 * 1024 * 1024   # the Pi's loader takes a ROM file of 16 MiB; one of 24 MiB did not start
DRIVERS = {
    'amigappc-sd.device': 'Kickstart/amigappc-sd.device',
    'AmigaPPCRTG.card': 'Libs/Picasso96/AmigaPPCRTG.card',
    'W3D_AmigaPPC.library': 'Libs/Warp3D/HWDrivers/W3D_AmigaPPC.library',
    'amigappc-net.device': 'Devs/Networks/amigappc-net.device',
    'wifistatus': 'C/wifistatus',
}


def find(base, relative):
    """Resolve existing ISO names case-insensitively without changing their case."""
    for component in relative.split('/'):
        matches = [p for p in base.iterdir() if p.name.casefold() == component.casefold()]
        if len(matches) != 1:
            raise ValueError('required ISO path missing or ambiguous: ' + relative)
        base = matches[0]
    return base


def directory(base, relative):
    for component in relative.split('/'):
        matches = [p for p in base.iterdir() if p.name.casefold() == component.casefold()]
        if len(matches) > 1:
            raise ValueError('ambiguous directory: ' + relative)
        base = matches[0] if matches else base / component
        base.mkdir(exist_ok=True)
    return base


def host_path(path):
    # Extended Windows paths preserve Amiga names such as AUX in the temporary tree.
    value = str(path.resolve())
    if os.name == 'nt' and not value.startswith('\\\\?\\'):
        if value.startswith('\\\\'):
            value = '\\\\?\\UNC\\' + value[2:]
        else:
            value = '\\\\?\\' + value
    return Path(value)


def monitor_icon(data):
    """Replace classic DiskObject ToolTypes, retaining the original image data."""
    if len(data) < 78 or data[:2] != b'\xe3\x10':
        raise ValueError('unsupported monitor icon')
    render, selected = struct.unpack_from('>II', data, 22)
    deftool, tooltypes, _, _, drawer = struct.unpack_from('>IIIII', data, 50)
    pos = 78 + (56 if drawer else 0)
    for present in (render, selected):
        if present:
            width, height, depth, pixels = struct.unpack_from('>HHHI', data, pos + 4)
            pos += 20 + (depth * height * ((width + 15) // 16 * 2) if pixels else 0)
    if deftool:
        pos += 4 + struct.unpack_from('>I', data, pos)[0]
    end = pos
    if tooltypes:
        count = struct.unpack_from('>I', data, end)[0] // 4 - 1
        end += 4
        if not 0 <= count <= 1024:
            raise ValueError('invalid monitor ToolTypes')
        for _ in range(count):
            end += 4 + struct.unpack_from('>I', data, end)[0]
    if end > len(data):
        raise ValueError('truncated monitor icon')
    tips = ['BOARDTYPE=AmigaPPCRTG', 'IGNOREMASK=Yes', 'SOFTSPRITE=Yes', 'CMPLENGTH=11',
            'VSYNCMIN=49', 'VSYNCMAX=76', 'HSYNCMIN=15000', 'HSYNCMAX=100000']
    tips += ['MODE=' + m + '@60' for m in ('640x480', '800x600', '1024x768', '1280x720', '1280x1024', '1920x1080')]
    head = bytearray(data[:pos])
    head[54:58] = struct.pack('>I', 1)
    return head + struct.pack('>I', (len(tips) + 1) * 4) + b''.join(
        struct.pack('>I', len(t) + 1) + t.encode() + b'\0' for t in tips) + data[end:]


FIRST_BOOT_SCREEN = '''; AmiPi603: on the first boot open Workbench on the HDMI (RTG) screen
If NOT EXISTS ENVARC:Sys/screenmode.prefs
  C:BuildScreenModePrefs 1024 768 16 DEFAULT
  Copy >NIL: ENV:Sys/screenmode.prefs ENVARC:Sys/ QUIET
EndIf
'''


def install(system, artifacts, disc):
    kick = find(system, 'Kickstart')
    layout = find(kick, 'KickLayout-A1200')
    text = layout.read_text(encoding='latin-1')
    module = 'MODULE Kickstart/amigappc-sd.device'
    if module not in text:
        lines = []
        inserted = 0
        for line in text.splitlines():
            lines.append(line)
            if line.strip().casefold() == 'module kickstart/a1200/scsi.device_ppc.kmod':
                lines.append(module)
                inserted += 1
        if not inserted:
            raise ValueError('Classic A1200 IDE module anchor not found in KickLayout-A1200')
        text = '\n'.join(lines) + '\n'
    usb = artifacts / USB_DRIVER
    if usb.exists():
        if not usb.is_file() or not usb.stat().st_size:
            raise ValueError('USB driver artifact is empty or not a file')
        usb_module = 'MODULE Kickstart/' + USB_DRIVER
        active = {line.strip().casefold() for line in text.splitlines() if not line.lstrip().startswith(';')}
        if usb_module.casefold() not in active:
            text = text.rstrip() + '\n' + usb_module + '\n'
        shutil.copyfile(usb, directory(system, 'Kickstart') / USB_DRIVER)
    # Keep AmigaOS text files in the same format on every host.
    layout.write_text(text, encoding='latin-1', newline='\n')
    config = find(kick, 'diskboot.config')
    text = config.read_text(encoding='latin-1')
    # "device units flags": units 0 to 8 (the first Amiga partition, the FAT boot partition and up to 7 more
    # type 0x76 partitions), flag 1 = mount hard disks. An older "1 1" entry only scanned unit 0.
    entry = 'amigappc-sd.device 9 1'
    lines = [entry if line.split()[:1] == ['amigappc-sd.device'] else line for line in text.splitlines()]
    if entry not in lines:
        lines.append(entry)
    text = '\n'.join(lines) + '\n'
    config.write_text(text, encoding='latin-1', newline='\n')
    for name, destination in DRIVERS.items():
        parent, name_on_disk = destination.rsplit('/', 1)
        shutil.copyfile(artifacts / name, directory(system, parent) / name_on_disk)
    # The updater, the monitor and the network tool, in release artifact sets from 0.2.6/0.2.7/0.3.1 on: in Utilities,
    # each with the user's own icon of a system tool placed by Workbench, and left out on the desktop.
    for tool, icon_of in (('AmiPi603Update', 'System/AmiUpdate/AmiUpdate.info'), ('PiMon', 'Utilities/ShowConfig.info'),
                          ('PiNet', 'Prefs/Internet.info'),
                          ('Install-Amelinium', None),        # a script with the icon that comes with it
                          ('PiBench', None)):
        if not (artifacts / tool).is_file():
            continue
        utilities = directory(system, 'Utilities')
        shutil.copyfile(artifacts / tool, utilities / tool)
        icon = bytearray((find(system, icon_of) if icon_of else artifacts / (tool + '.info')).read_bytes())
        if len(icon) < 78 or icon[:2] != b'\xe3\x10':
            raise ValueError('unsupported icon ' + (icon_of or tool))
        struct.pack_into('>II', icon, 58, 0x80000000, 0x80000000)  # NO_ICON_POSITION
        (utilities / (tool + '.info')).write_bytes(bytes(icon))
        backdrop = system / '.backdrop'
        lines = backdrop.read_text(encoding='latin-1').splitlines() if backdrop.is_file() else []
        if ':Utilities/' + tool not in lines:
            lines.append(':Utilities/' + tool)
        backdrop.write_text('\n'.join(lines) + '\n', encoding='latin-1', newline='\n')
    if (artifacts / 'GuestBench').is_file():      # PiBench from a Shell, in artifact sets that have it
        shutil.copyfile(artifacts / 'GuestBench', directory(system, 'C') / 'GuestBench')
    if (artifacts / 'PiNet').is_file():
        network = find(system, 'S/Network-Startup')
        text = network.read_text(encoding='latin-1')
        if 'PiNet WATCH' not in text:
            network.write_text(text.rstrip('\n') + '\n\n' + PINET_WATCH, encoding='latin-1', newline='\n')
    # SoftComposite, in release artifact sets from 0.2.7 on: compositing for SDL2 windows, started from S/User-Startup
    if (artifacts / 'SoftComposite').is_file():
        shutil.copyfile(artifacts / 'SoftComposite', directory(system, 'Libs/Picasso96') / 'SoftComposite')
        user = find(system, 'S/User-Startup')
        text = user.read_text(encoding='latin-1')
        if SOFTCOMPOSITE_BLOCK.splitlines()[0] not in text:
            user.write_text(text.rstrip('\n') + '\n\n' + SOFTCOMPOSITE_BLOCK, encoding='latin-1', newline='\n')
    # The 3D driver over Mesa, in release artifact sets from 0.4.1 on
    if (artifacts / 'minigl.library').is_file() and (artifacts / 'GLLib').is_file():
        shutil.copyfile(artifacts / 'minigl.library', directory(system, 'Libs/AmiPi603') / 'minigl.library')
        shutil.copyfile(artifacts / 'GLLib', directory(system, 'C') / 'GLLib')
        user = find(system, 'S/User-Startup')
        text = user.read_text(encoding='latin-1')
        if GL_BLOCK.splitlines()[0] not in text:
            user.write_text(text.rstrip('\n') + '\n\n' + GL_BLOCK, encoding='latin-1', newline='\n')
    monitors = find(system, 'Devs/Monitors')
    shutil.copyfile(find(disc, 'Installation-Files/RTG'), monitors / 'AmigaPPCRTG')
    (monitors / 'AmigaPPCRTG.info').write_bytes(monitor_icon(find(disc, 'Installation-Files/RTG.info').read_bytes()))
    interfaces = directory(system, 'Devs/NetInterfaces')
    (interfaces / 'AmigaPPCNet').write_text(
        'device=amigappc-net.device\nunit=0\nconfigure=dhcp\n', encoding='ascii', newline='\n')
    # First boot only: put Workbench on the RTG (HDMI) screen, 1024x768x16, with the user's own copy of the
    # tool the Live CD uses for the same purpose; IPrefs then opens Workbench there.
    shutil.copyfile(find(disc, 'Installation-Support/BuildScreenModePrefs'), find(system, 'C') / 'BuildScreenModePrefs')
    startup = find(system, 'S/Startup-Sequence')
    text = startup.read_text(encoding='latin-1')
    if FIRST_BOOT_SCREEN not in text:
        if '\nIPrefs\n' not in text:
            raise ValueError('IPrefs line not found in S/Startup-Sequence')
        text = text.replace('\nIPrefs\n', '\n' + FIRST_BOOT_SCREEN + 'IPrefs\n', 1)
        startup.write_text(text, encoding='latin-1', newline='\n')
    saved_env = directory(system, 'Prefs/Env-Archive/Warp3D')
    (saved_env / 'HWDriver').write_text('W3D_AmigaPPC.library\n', encoding='ascii', newline='\n')
    for item in saved_env.iterdir():
        if item.name.casefold() == 'cpudriver':
            item.unlink()  # Only the temporary extracted copy is changed.
    return find(system, 'L/FastFileSystem')


PI5_KERNEL = 'AmiPi603-pi5.img'   # optional release artifact: with it the card also starts on a Pi 5


def boot_tree(args, target, files):
    (target / 'overlays').mkdir()
    for name, data in files.items():
        # Device-tree overlays from the Raspberry Pi firmware go to overlays/, everything else to the root.
        (target / ('overlays/' + name if name.endswith('.dtbo') else name)).write_bytes(data)
    firmware_hashes = {name: hashlib.sha256(data).hexdigest() for name, data in files.items()}
    (target / 'SHA256SUMS.json').write_text(json.dumps(firmware_hashes, indent=2) + '\n', newline='\n')
    shutil.copyfile(args.artifacts / 'AmiPi603.img', target / 'AmiPi603.img')
    shutil.copyfile(args.artifacts / 'emu68.dtbo', target / 'overlays/emu68.dtbo')
    kick = args.kickstart.read_bytes()
    mini = (args.artifacts / 'minirom.bin').read_bytes()
    if len(kick) != 512 * 1024 or not 2 <= len(mini) < 512 * 1024 or mini[:2] != b'\x11\x11':
        raise ValueError('expected 512 KiB Kickstart and an AmiPi603 minirom')
    rom = kick + mini + b'\xff' * (512 * 1024 - len(mini))
    image = wifi_container.append(rom, {name: files[name] for name in wifi_container.NAMES})
    wifi_container.parse(image)
    if (args.artifacts / GL_ARCHIVE).is_file():
        # Behind the ROM and the Wi-Fi files, on a 4096-byte boundary: the Pi 5 kernel looks for it there, the
        # Pi 4 kernel leaves it out
        archive = (args.artifacts / GL_ARCHIVE).read_bytes()
        if archive[:3] != b'\x1f\x8b\x08' or len(image) % 4096 or len(image) + len(archive) > ROM_FILE_MAX:
            raise ValueError('expected a gzip archive that fits behind the ROM: ' + GL_ARCHIVE)
        if any(image[at:at + 3] == archive[:3] for at in range(wifi_container.ROM_SIZE, len(image), 4096)):
            raise ValueError('a Wi-Fi file looks like the start of the archive')   # the kernels find it by these bytes
        image += archive
    (target / 'rom-bppc.bin').write_bytes(image)
    # The configuration the reference A1200 runs with; only the network and console choices vary.
    options = ['emu68']
    if args.console:
        options.append('rc')  # remote console: no authentication, enable only on a trusted network
    if args.network == 'ethernet':
        options.append('ethernet')
    options += ['ppc_enable', 'blizzard_ppc', 'int2_gate', 'ppc_tb_mul=12']
    if (args.artifacts / PI5_KERNEL).is_file():
        # One card for both: the Pi firmware reads [pi4] or [pi5] by itself, then [all].
        shutil.copyfile(args.artifacts / PI5_KERNEL, target / PI5_KERNEL)
        (target / 'cmdline-pi5.txt').write_text('buptest=0\n', encoding='ascii', newline='\n')
        config = """# AmiPi603 for an Amiga 1200 with a PiStorm32-lite and a Raspberry Pi 4, CM4 or Pi 5
# The Pi firmware takes the section of the Pi it runs on.
[pi4]
kernel=AmiPi603.img
gpu_mem=32
enable_uart=1
dtoverlay=disable-bt

[pi5]
kernel=AmiPi603-pi5.img
cmdline=cmdline-pi5.txt
# The Pi 5 boot loader would otherwise look for a Pi 5 Linux and refuse this card
os_check=0
framebuffer_depth=32
framebuffer_ignore_alpha=1
framebuffer_width=1920
framebuffer_height=1080
total_mem=2048
dtparam=pciex1

[all]
initramfs rom-bppc.bin
arm_64bit=1
disable_splash=1
avoid_warnings=1
dtoverlay=""" + ','.join(options) + """
# Wi-Fi instead of wired Ethernet: remove 'ethernet' above and add on separate lines
#   dtparam=wifi_ssid=<your network name>
#   dtparam=wifi_psk=<its passphrase>
# Treat this card as sensitive when credentials are present. Do not share it.
"""
    else:
        config = """# AmiPi603 for Raspberry Pi 4 in a PiStorm32-lite (Amiga 1200)
kernel=AmiPi603.img
initramfs rom-bppc.bin
arm_64bit=1
disable_splash=1
avoid_warnings=1
gpu_mem=32
enable_uart=1
dtoverlay=disable-bt
dtoverlay=""" + ','.join(options) + """
# Wi-Fi instead of wired Ethernet: remove 'ethernet' above and add on separate lines
#   dtparam=wifi_ssid=<your network name>
#   dtparam=wifi_psk=<its passphrase>
# Treat this card as sensitive when credentials are present. Do not share it.
# The Paula copy on HDMI starts by itself with the release firmware (built with PPC_PAULA_HDMI_AUTOSTART=ON).
"""
    wifi = getattr(args, 'wifi', None)
    if wifi:
        # From the card wizard only (never the command line): written to this card and nowhere else
        config += 'dtparam=wifi_ssid=%s\ndtparam=wifi_psk=%s\n' % wifi
    (target / 'config.txt').write_text(config, encoding='ascii', newline='\n')


def fat_image(path, source):
    from pyfatfs.PyFat import PyFat
    from pyfatfs.PyFatFS import PyFatFS
    path.touch()
    fat = PyFat()
    fat.mkfs(str(path), fat_type=PyFat.FAT_TYPE_FAT32, size=BOOT_SECTORS * 512, label='AMIPI603')
    fat.close()
    # pyfatfs gives the plain short name to the first file that asks for it. The Pi 4 firmware finds a name that fits
    # 8.3 by its short name, so those files go first: AmiPi603-pi5.img must not become AMIPI603.IMG.
    def order(p):
        stem, _, ext = p.name.partition('.')
        return len(stem) > 8 or len(ext) > 3 or '.' in ext, p
    with PyFatFS(str(path)) as fs:
        for p in sorted(source.rglob('*'), key=order):
            rel = p.relative_to(source).as_posix()
            if p.is_dir():
                fs.makedirs(rel, recreate=True)
            else:
                fs.writebytes(rel, p.read_bytes())
    with PyFatFS(str(path), read_only=True) as fs:
        for p in source.rglob('*'):
            if p.is_file() and fs.readbytes(p.relative_to(source).as_posix()) != p.read_bytes():
                raise ValueError('FAT readback mismatch')


# Both partitions, in decimal: rdbtool reads these values with int()
PARTITION_ENV = ['num_buffer=600', 'max_transfer=%d' % 0xFFFFFF, 'mask=%d' % 0x7FFFFFFE]
NAME_SIZE = 107     # PFS3: names of up to 106 characters (amitools formats with 31 unless told)


def format_volume(path, part, name, pfs):
    from amitools.tools import xdftool
    if not pfs:     # FFS
        result = xdftool.main([str(path), 'open', 'part=' + part, '+', 'format', name, 'DOS7'])
        if result not in (0, None):
            raise ValueError('amitools returned ' + str(result))
        return
    from amitools.fs.FSString import FSString
    from amitools.fs.blkdev.BlkDevFactory import BlkDevFactory
    from amitools.fs.pfs3.PFS3Volume import PFS3Volume
    blkdev = BlkDevFactory().open(str(path), options={'part': part})
    try:
        volume = PFS3Volume(blkdev)
        volume.create(FSString(name), fnsize=NAME_SIZE)
        volume.close()
    finally:
        blkdev.close()


def amiga_image(path, tree, ffs, live, install_mb, pfs=None):
    """pfs: (handler file, its version) for PFS3 volumes, None for FFS volumes."""
    from amitools.tools import rdbtool, xdftool
    def run(function, args):
        result = function([str(path)] + args)
        if result not in (0, None):
            raise ValueError('amitools returned ' + str(result))
    dostype = 'PFS3' if pfs else 'DOS7'
    commands = ['create', f'chs={(live + install_mb) * 4},16,32', '+', 'init', 'rdb_cyls=8']
    if pfs:
        commands += ['+', 'fsadd', str(pfs[0]), 'dostype=PFS3', 'version=' + pfs[1]]
    # FastFileSystem stays in the RDB with PFS3 too: a DOS7 partition added to this disk later mounts and boots
    commands += ['+', 'fsadd', str(ffs), 'dostype=DOS7', 'version=53.2', '+', 'add',
                 f'size={live - 2}MiB' if install_mb else 'size=100%', 'name=DH0', 'dostype=' + dostype,
                 'bootable=true', 'pri=5'] + PARTITION_ENV
    if install_mb:
        commands += ['+', 'add', f'size={install_mb}MiB', 'name=DH1', 'dostype=' + dostype] + PARTITION_ENV
    run(rdbtool.main, commands)
    rdb_order.reorder(path)
    format_volume(path, 'DH0', os4_install.VOLUME_NAME, pfs)
    for p in sorted(tree.iterdir()):
        run(xdftool.main, ['open', 'part=DH0', '+', 'write', str(p)])
    # Workbench starts a script from its icon only with the script bit set (0x40; read, write, execute, delete stay allowed)
    if (tree / 'Utilities' / 'Install-Amelinium').is_file():
        run(xdftool.main, ['open', 'part=DH0', '+', 'protect', 'Utilities/Install-Amelinium', '0x40'])
    # Restore escaped host names; deepest first so parent paths are still the host names.
    escaped = sorted((p.relative_to(tree).as_posix() for p in tree.rglob('*') if amiga_name(p.name) != p.name),
                     key=lambda rel: -rel.count('/'))
    renames = ['open', 'part=DH0']
    for rel in escaped:
        parent, _, name = rel.rpartition('/')
        renames += ['+', 'rename', rel, (parent + '/' if parent else '') + amiga_name(name)]
    if escaped:
        run(xdftool.main, renames)
    if install_mb:
        format_volume(path, 'DH1', 'Work', pfs)


def build(args):
    if args.output.exists() or args.output.is_symlink():
        raise ValueError('output already exists; choose a new image filename')
    if not args.output.parent.is_dir() or args.system_mb < 32 or args.install_mb < 0 or (0 < args.install_mb < 16):
        raise ValueError('invalid output directory or partition size')
    if args.system_mb + args.install_mb > 128000:
        raise ValueError('image exceeds supported 128000 MiB limit')
    for name in (*DRIVERS, 'AmiPi603.img', 'minirom.bin', 'emu68.dtbo'):
        if not (args.artifacts / name).is_file() or not (args.artifacts / name).stat().st_size:
            raise ValueError('missing release artifact: ' + name)
    # Keep temporary files on the output filesystem; publish only after all image checks.
    with tempfile.TemporaryDirectory(prefix='amipi603-', dir=args.output.parent) as tmp:
        tmp = Path(tmp)
        tree, boot = tmp / 'iso', tmp / 'boot'
        boot.mkdir()
        cache = args.firmware_dir if args.firmware_dir else tmp / 'firmware-cache'
        files = firmware_fetch.collect(cache, offline=args.offline)
        ISO(args.iso).extract(tree)
        system = os4_install.prepare(tree, tmp / 'system')
        os4_updates.apply_updates(system, getattr(args, 'update', []))
        ffs = install(system, args.artifacts, tree)
        pfs = None
        if not args.ffs:
            data, version = firmware_fetch.handler(cache, offline=args.offline)
            (tmp / 'pfs3aio').write_bytes(data)
            (directory(system, 'L') / 'pfs3aio').write_bytes(data)    # for Media Toolbox, to format further disks
            pfs = tmp / 'pfs3aio', version
        boot_tree(args, boot, files)
        fat_image(tmp / 'boot.fat', boot)
        amiga_image(tmp / 'amiga.hdf', system, ffs, args.system_mb, args.install_mb, pfs)
        sectors = (tmp / 'amiga.hdf').stat().st_size // 512
        mbr = bytearray(512)
        for offset, kind, start, count in ((446, 0x0c, BOOT_START, BOOT_SECTORS), (462, 0x76, AMIGA_START, sectors)):
            mbr[offset:offset + 16] = struct.pack('<B3sB3sII', 0, b'\xfe\xff\xff', kind, b'\xfe\xff\xff', start, count)
        mbr[510:] = b'\x55\xaa'
        image = tmp / 'card.img'
        with image.open('wb') as out:
            out.truncate((AMIGA_START + sectors) * 512)
            out.write(mbr)
            for source, start in ((tmp / 'boot.fat', BOOT_START), (tmp / 'amiga.hdf', AMIGA_START)):
                out.seek(start * 512)
                with source.open('rb') as inp:
                    shutil.copyfileobj(inp, out, MIB)
        # Exclusive destination creation avoids replacing an existing file after a race.
        try:
            with args.output.open('xb') as out:
                try:
                    with image.open('rb') as inp:
                        shutil.copyfileobj(inp, out, MIB)
                except BaseException:
                    out.close()
                    args.output.unlink()
                    raise
        except FileExistsError:
            raise ValueError('output appeared during build; left untouched') from None
    print('Created image:', args.output.name)
    print('Write this image with Raspberry Pi Imager or balenaEtcher. It contains your licensed OS and ROM.')


def check_wifi(ssid, psk):
    """config.txt keeps one value per line and splits overlay parameters at commas."""
    for name, value in (('network name', ssid), ('password', psk)):
        if not value or value != value.strip() or ',' in value or not all(32 <= ord(c) < 127 for c in value):
            raise ValueError('Wi-Fi %s: use plain ASCII without commas or leading/trailing spaces' % name)
    if not 8 <= len(psk) <= 63:
        raise ValueError('Wi-Fi password: 8 to 63 characters')


def main(argv=None, wifi=None):
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('iso', 'kickstart', 'artifacts', 'output'):
        parser.add_argument('--' + name, type=Path, required=True)
    parser.add_argument('--firmware-dir', type=Path, help='directory of the pinned official files (filled on first online run, reusable offline)')
    parser.add_argument('--offline', action='store_true', help='forbid downloads; requires --firmware-dir')
    parser.add_argument('--update', type=Path, action='append', default=[], metavar='FILE.lha',
                        help='owned official OS4 update; repeat in installation order (before AmiPi603 drivers)')
    parser.add_argument('--system-mb', '--live-mb', dest='system_mb', type=int, default=2048,
                        help='DH0 system area in MiB (includes 2 MiB of RDB reservation)')
    parser.add_argument('--install-mb', type=int, default=0, help='optional empty DH1, in MiB')
    parser.add_argument('--network', choices=('ethernet', 'wifi'), default='ethernet')
    parser.add_argument('--console', action='store_true')
    parser.add_argument('--ffs', action='store_true',
                        help='FFS (DOS\\7) partitions instead of PFS3, as cards of 0.4.1 and earlier')
    args = parser.parse_args(argv)
    args.update = [host_path(path) for path in args.update]
    for name in ('iso', 'kickstart', 'artifacts', 'firmware_dir', 'output'):
        if getattr(args, name) is not None:
            setattr(args, name, host_path(getattr(args, name)))
    if args.offline and args.firmware_dir is None:
        parser.error('--offline requires --firmware-dir')
    if wifi:
        check_wifi(*wifi)
        args.network, args.wifi = 'wifi', wifi
    try:
        build(args)
    except (OSError, ValueError, ImportError, struct.error, tarfile.TarError) as error:
        parser.exit(1, 'Image build failed: ' + str(error) + '\n')


if __name__ == '__main__':
    main()
