# SPDX-License-Identifier: MPL-2.0
"""Synthetic ISO/card checks. No system files, ROMs or firmware are included."""
import contextlib
import copy
import tarfile
from unittest.mock import patch
import hashlib
import importlib.util
import io
import json
from pathlib import Path
import struct
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tools/mkcard'))
spec = importlib.util.spec_from_file_location('mkcard', ROOT / 'tools/mkcard/amipi603-mkcard.py')
m = importlib.util.module_from_spec(spec)
spec.loader.exec_module(m)


def both(n):
    return struct.pack('<I', n) + struct.pack('>I', n)


def fixture(path, files):
    """Minimal ISO9660 + Rock Ridge writer used only for synthetic fixtures."""
    directories = {''}
    for name in files:
        p = Path(name).parent
        while str(p) != '.':
            directories.add(p.as_posix())
            p = p.parent
    dirs = sorted(directories, key=lambda x: (x.count('/'), x))
    sectors = {name: 20 + i for i, name in enumerate(dirs)}
    next_sector = 20 + len(dirs)
    for name, data in files.items():
        sectors[name] = next_sector
        next_sector += (len(data) + 2047) // 2048
    image = bytearray((next_sector + 1) * 2048)
    def record(name, extent, size, isdir, su=b''):
        raw = name if isinstance(name, bytes) else name.upper().encode() + (b'' if isdir else b';1')
        if isinstance(name, str):
            rr = name.encode()
            su += b'NM' + bytes([5 + len(rr), 1, 0]) + rr
        length = 33 + len(raw) + (len(raw) % 2 == 0) + len(su)
        b = bytearray(length)
        b[0] = length
        b[2:10] = both(extent)
        b[10:18] = both(size)
        b[25] = 2 if isdir else 0
        b[28:32] = b'\x01\x00\x00\x01'
        b[32] = len(raw)
        b[33:33 + len(raw)] = raw
        b[length - len(su):] = su
        return b
    for directory in dirs:
        parent = Path(directory).parent.as_posix()
        parent = '' if parent == '.' else parent
        block = record(b'\x00', sectors[directory], 2048, True, b'SP\x07\x01\xbe\xef\x00')
        block += record(b'\x01', sectors.get(parent, sectors['']), 2048, True)
        for name in sorted(set(dirs) | set(files)):
            if not name or Path(name).parent.as_posix() != (directory or '.'):
                continue
            block += record(Path(name).name, sectors[name], 2048 if name in directories else len(files[name]), name in directories)
        if len(block) > 2048:
            raise ValueError('fixture directory too large')
        image[sectors[directory] * 2048:sectors[directory] * 2048 + len(block)] = block
    for name, data in files.items():
        image[sectors[name] * 2048:sectors[name] * 2048 + len(data)] = data
    pvd = bytearray(2048)
    pvd[:7] = b'\x01CD001\x01'
    pvd[80:88] = both(len(image) // 2048)
    pvd[128:132] = b'\x00\x08\x08\x00'
    pvd[156:190] = record(b'\x00', sectors[''], 2048, True)
    image[16 * 2048:17 * 2048] = pvd
    image[17 * 2048:17 * 2048 + 7] = b'\xffCD001\x01'
    path.write_bytes(image)


class CardTests(unittest.TestCase):
    def test_complete_updated_image(self):
        self.check_complete_image(0, with_updates=True)

    def test_complete_image(self):
        for install_mb in (0, 16):
            with self.subTest(install_mb=install_mb):
                self.check_complete_image(install_mb)

    def test_one_card_for_pi4_and_pi5(self):
        self.check_complete_image(0, pi5=True)

    def test_ffs_image(self):
        self.check_complete_image(16, ffs_volumes=True)

    def test_wifi_from_wizard(self):
        self.check_complete_image(0, wifi=('Home Net', 'secret-pass'))

    def test_legacy_artifacts_without_usb(self):
        self.check_complete_image(0, with_usb=False)

    def check_complete_image(self, install_mb, with_updates=False, with_usb=True, wifi=None, pi5=False,
                             ffs_volumes=False):
        from pyfatfs.PyFatFS import PyFatFS
        from amitools.tools import xdftool
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            artifacts, boot = tmp / 'artifacts', tmp / 'boot'
            artifacts.mkdir(); boot.mkdir()
            for name in (*m.DRIVERS, 'AmiPi603.img', 'emu68.dtbo'):
                (artifacts / name).write_bytes(('synthetic ' + name).encode())
            if with_usb:
                (artifacts / m.USB_DRIVER).write_bytes(b'synthetic USB native device')
                (artifacts / 'SoftComposite').write_bytes(b'synthetic SoftComposite')   # release sets from 0.2.7
                (artifacts / 'PiNet').write_bytes(b'synthetic PiNet')                 # release sets from 0.3.1
                (artifacts / 'Install-Amelinium').write_bytes(b'; synthetic script\n')
                (artifacts / 'Install-Amelinium.info').write_bytes(b'\xe3\x10' + bytes(76))
                (artifacts / 'minigl.library').write_bytes(b'synthetic GL library')       # release sets from 0.4.1
                (artifacts / 'GLLib').write_bytes(b'synthetic GLLib')
                (artifacts / m.GL_ARCHIVE).write_bytes(b'\x1f\x8b\x08synthetic archive')
            (artifacts / 'minirom.bin').write_bytes(b'\x11\x11synthetic minirom')
            if pi5:
                (artifacts / m.PI5_KERNEL).write_bytes(b'synthetic Pi 5 kernel')
            (tmp / 'kick.rom').write_bytes(bytes(512 * 1024))
            from test_updates import archive
            handler = b'\x00\x00\x03\xf3$VER: Professional-File-System-III 19.2 PFS3AIO-VERSION (fixture)\0' + bytes(700)
            if not ffs_volumes:
                archive(boot / m.firmware_fetch.HANDLER_ARCHIVE, {'pfs3aio': handler})
            long_name = 'Prefs/A preferences file with a name longer than thirty one characters.prefs'
            pins = copy.deepcopy(m.firmware_fetch.PINS)
            fixtures = {}
            for group, entries in pins.items():
                for name, pin in entries.items():
                    data = ('synthetic fixture only: ' + name).encode()
                    fixtures[name] = data
                    (boot / name).write_bytes(data)
                    pin['sha256'] = hashlib.sha256(data).hexdigest()
            replacement = patch.object(m.firmware_fetch, 'PINS', pins)
            replacement.start()
            self.addCleanup(replacement.stop)
            icon = bytearray(78); icon[:2] = b'\xe3\x10'
            files = {'System/Kickstart/KickLayout-A1200': b'MODULE Kickstart/A1200/scsi.device_ppc.kmod\n',
                     'System/Kickstart/diskboot.config': b'example.device 1 1\n',
                     'System/L/FastFileSystem': b'synthetic filesystem payload' + bytes(100),
                     'System/Devs/Monitors/CVisionPPC': b'synthetic monitor',
                     'System/Devs/Monitors/CVisionPPC.info': bytes(icon),
                     'System/S/Startup-Sequence': b'Echo synthetic fixture\n',
                     'System/S/Network-Startup': b'AddNetInterface QUIET x\n',
                     'System/Prefs/Internet.info': bytes(icon),
                     # Names Windows forbids must survive into the Amiga image unchanged.
                     'System/Prefs/Env-Archive/MUI/<<Global>>.prefs': b'synthetic MUI prefs',
                     'System/Odd|Dir/a?b*"c%41': b'nested escaped names',
                     'System/' + long_name: b'synthetic long name'}
            from test_install import disc_extras
            files.update(disc_extras())
            if with_updates:
                files['System/Libs/version.library'] = b'$VER: version.library 53.14 (fixture)\0'
            fixture(tmp / 'fixture.iso', files)
            image = tmp / 'card.img'
            args = ['--iso', str(tmp / 'fixture.iso'), '--kickstart', str(tmp / 'kick.rom'), '--artifacts', str(artifacts),
                    '--firmware-dir', str(boot), '--offline', '--output', str(image), ('--system-mb' if with_updates else '--live-mb'), '32', '--install-mb', str(install_mb)]
            if ffs_volumes:
                args.append('--ffs')
            if with_updates:
                from test_updates import package_files
                identities = {}
                for number in (1, 2, 3):
                    update = tmp / f'update{number}.lha'
                    payloads = package_files(number)
                    prefix = f'AmigaOS 4.1 Final Edition Update {number}/Content/Workbench/'
                    for target in m.DRIVERS.values():
                        payloads[prefix + target] = b'superseded driver fixture'
                    identities[archive(update, payloads)] = number
                    args += ['--update', str(update)]
                replacement = patch.dict(m.os4_updates.ARCHIVES, identities, clear=True)
                replacement.start()
                self.addCleanup(replacement.stop)
            with contextlib.redirect_stdout(io.StringIO()) as log:
                try:
                    m.main(args, wifi=wifi)
                except BaseException:
                    print(log.getvalue(), file=sys.stderr)
                    raise
            with image.open('rb') as f:
                mbr = f.read(512)
                self.assertEqual(mbr[510:], b'\x55\xaa')
                self.assertEqual((mbr[450], mbr[466]), (0x0c, 0x76))
                self.assertEqual(struct.unpack_from('<II', mbr, 454), (2048, 126 * 2048))
                start, count = struct.unpack_from('<II', mbr, 470)
                self.assertEqual(start, 128 * 2048)
                self.assertEqual(image.stat().st_size, (start + count) * 512)
                f.seek(start * 512)
                hdf = tmp / 'disk.hdf'; hdf.write_bytes(f.read(count * 512))
            with PyFatFS(str(image), offset=2048 * 512, read_only=True) as fat:
                self.assertEqual(fat.readbytes('AmiPi603.img'), (artifacts / 'AmiPi603.img').read_bytes())
                initramfs = fat.readbytes('rom-bppc.bin')
                rom = bytes(512 * 1024) + (artifacts / 'minirom.bin').read_bytes()
                rom += b'\xff' * (1024 * 1024 - len(rom))
                self.assertEqual(initramfs[:1024 * 1024], rom)
                if with_usb:    # the archive of the GL host follows the ROM and the Wi-Fi files, on a 4096-byte boundary
                    archive = (artifacts / m.GL_ARCHIVE).read_bytes()
                    self.assertTrue(initramfs.endswith(archive))
                    initramfs = initramfs[:-len(archive)]
                    self.assertEqual(len(initramfs) % 4096, 0)
                self.assertEqual(m.wifi_container.parse(initramfs), {n: fixtures[n] for n in m.wifi_container.NAMES})
                self.assertIn(b'initramfs rom-bppc.bin', fat.readbytes('config.txt'))
                config = fat.readbytes('config.txt')
                self.assertNotIn(b'\r', config)
                self.assertNotIn(b'\r', fat.readbytes('SHA256SUMS.json'))
                # The reference configuration: Bluetooth off, wired network, PPC board, interrupt gate, timebase.
                if pi5:
                    # One card: the Pi firmware picks [pi4] or [pi5], then [all]; Pi 5 files are present
                    self.assertEqual(fat.readbytes(m.PI5_KERNEL), b'synthetic Pi 5 kernel')
                    self.assertEqual(fat.readbytes('cmdline-pi5.txt'), b'buptest=0\n')
                    for name in ('bcm2712-rpi-5-b.dtb', 'bcm2712d0-rpi-5-b.dtb'):
                        self.assertEqual(fat.readbytes(name), fixtures[name])
                    text = config.decode()
                    pi4, rest = text.split('[pi4]\n', 1)[1].split('[pi5]\n', 1)
                    pi5s, common = rest.split('[all]\n', 1)
                    self.assertIn('kernel=AmiPi603.img\n', pi4)
                    self.assertIn('dtoverlay=disable-bt\n', pi4)
                    self.assertIn('kernel=AmiPi603-pi5.img\n', pi5s)
                    self.assertIn('os_check=0\n', pi5s)
                    self.assertIn('cmdline=cmdline-pi5.txt\n', pi5s)
                    self.assertIn('initramfs rom-bppc.bin\n', common)
                    self.assertIn('dtoverlay=emu68,ethernet,ppc_enable,blizzard_ppc,int2_gate,ppc_tb_mul=12\n', common)
                    self.assertNotIn('kernel=', common)
                    return
                if wifi:
                    self.assertIn(b'dtoverlay=disable-bt\ndtoverlay=emu68,ppc_enable,blizzard_ppc,int2_gate,ppc_tb_mul=12\n', config)
                    self.assertTrue(config.endswith(b'dtparam=wifi_ssid=Home Net\ndtparam=wifi_psk=secret-pass\n'))
                    return
                self.assertIn(b'dtoverlay=disable-bt\ndtoverlay=emu68,ethernet,ppc_enable,blizzard_ppc,int2_gate,ppc_tb_mul=12\n', config)
                self.assertNotIn(b'emu68,rc', config)
                self.assertEqual(fat.readbytes('overlays/disable-bt.dtbo'), fixtures['disable-bt.dtbo'])
                self.assertEqual(fat.readbytes('overlays/emu68.dtbo'), (artifacts / 'emu68.dtbo').read_bytes())
                for name, data in fixtures.items():
                    self.assertEqual(fat.readbytes(('overlays/' + name) if name.endswith('.dtbo') else name), data)
            with hdf.open('rb') as stream:
                blocks, order = m.rdb_order.layout(stream)
            self.assertEqual(order, list(range(len(order))))
            self.assertEqual(blocks[1][:4], b'PART')
            self.assertEqual(blocks[2 if not install_mb else 3][:4], b'FSHD')
            dos_type = 0x444f5307 if ffs_volumes else 0x50465303
            raw = hdf.read_bytes()
            self.assertEqual(raw[:4], b'RDSK')
            self.assertEqual(sum(struct.unpack('>128I', raw[:512])) & 0xffffffff, 0)
            systems = {}    # DOS type: (version, payload) of each FileSysHeader
            header = struct.unpack_from('>I', raw, 32)[0]
            while header != 0xffffffff:
                fs_block = raw[header * 512:(header + 1) * 512]
                self.assertEqual(fs_block[:4], b'FSHD')
                segment = struct.unpack_from('>I', fs_block, 72)[0]
                payload = b''
                while segment != 0xffffffff:
                    block = raw[segment * 512:(segment + 1) * 512]
                    self.assertEqual(block[:4], b'LSEG')
                    words = struct.unpack_from('>I', block, 4)[0]
                    payload += block[20:words * 4]
                    segment = struct.unpack_from('>I', block, 16)[0]
                kind, version = struct.unpack_from('>II', fs_block, 32)
                systems[kind] = (version, payload)
                header = struct.unpack_from('>I', fs_block, 16)[0]
            original = files['System/L/FastFileSystem']
            self.assertEqual(systems[0x444f5307][1][:len(original)], original)
            if ffs_volumes:
                self.assertEqual(set(systems), {0x444f5307})
            else:
                self.assertEqual(set(systems), {0x444f5307, 0x50465303})
                self.assertEqual(systems[0x50465303][0], 19 << 16 | 2)
                self.assertEqual(systems[0x50465303][1][:len(handler)], handler)
            # Follow linked partition blocks and verify DOS7, boot priority and non-overlap.
            part = struct.unpack_from('>I', raw, 28)[0]
            parts = []
            while part != 0xffffffff:
                block = raw[part * 512:(part + 1) * 512]
                self.assertEqual(block[:4], b'PART')
                self.assertEqual(sum(struct.unpack('>128I', block)) & 0xffffffff, 0)
                name = block[37:37 + block[36]].decode()
                env = struct.unpack_from('>20I', block, 128)
                self.assertEqual(env[16], dos_type)
                # block size in longs, buffers, MaxTransfer and Mask
                self.assertEqual((env[1], env[11], env[13], env[14]), (128, 600, 0xFFFFFF, 0x7FFFFFFE))
                if name == 'DH0':
                    self.assertTrue(struct.unpack_from('>I', block, 20)[0] & 1)
                parts.append((name, env[9], env[10], env[15]))
                part = struct.unpack_from('>I', block, 16)[0]
            self.assertEqual([x[0] for x in parts], ['DH0', 'DH1'] if install_mb else ['DH0'])
            self.assertEqual(parts[0][3], 5)
            if install_mb:
                self.assertLess(parts[0][2], parts[1][1])
            updated_layout = b';\n; Update 1\nMODULE Kickstart/mounter.library\n' if with_updates else b''
            expected_files = [(target, (artifacts / name).read_bytes()) for name, target in m.DRIVERS.items()]
            if with_usb:
                expected_files += [('Kickstart/' + m.USB_DRIVER, b'synthetic USB native device'),
                                   ('Libs/Picasso96/SoftComposite', b'synthetic SoftComposite'),
                                   ('Utilities/PiNet', b'synthetic PiNet'),
                                   ('Utilities/Install-Amelinium', b'; synthetic script\n'),
                                   ('Libs/AmiPi603/minigl.library', b'synthetic GL library'), ('C/GLLib', b'synthetic GLLib'),
                                   ('S/Network-Startup', b'AddNetInterface QUIET x\n\n' + m.PINET_WATCH.encode())]
                if not with_updates:
                    expected_files += [('S/User-Startup', b'installed User-Startup\n\n' + m.SOFTCOMPOSITE_BLOCK.encode()
                                        + b'\n' + m.GL_BLOCK.encode())]
            if with_updates:
                expected_files += [('Libs/version.library', b'$VER: version.library 53.21 (fixture)\0'),
                                   ('S/Startup-Sequence', b'classic startup\n' + m.FIRST_BOOT_SCREEN.encode() + b'IPrefs\n'),
                                   ('C/BuildScreenModePrefs', b'synthetic screen mode tool'),
                                   ('S/Startup-Sequence-preUpd2', files['Installation-Files/Startup-Sequence']),
                                   ('SObjs/libz.so', b'new zlib'),
                                   ('Kickstart/KickLayout-A1200-preUpd2', files['System/Kickstart/KickLayout-A1200'] + updated_layout)]
            for relative, expected in expected_files + [('Kickstart/amigappc-sd.device', (artifacts / 'amigappc-sd.device').read_bytes()),
                    ('Devs/NetInterfaces/AmigaPPCNet', b'device=amigappc-net.device\nunit=0\nconfigure=dhcp\n'),
                    ('Prefs/Env-Archive/Warp3D/HWDriver', b'W3D_AmigaPPC.library\n'),
                    ('Kickstart/KickLayout-A1200', b'MODULE Kickstart/A1200/scsi.device_ppc.kmod\nMODULE Kickstart/amigappc-sd.device\n' + updated_layout + (b'MODULE Kickstart/amigappc-usb.device\n' if with_usb else b'')),
                    ('Kickstart/diskboot.config', b'example.device 1 1\namigappc-sd.device 9 1\n'),
                    ('Prefs/Env-Archive/MUI/<<Global>>.prefs', b'synthetic MUI prefs'),
                    ('Odd|Dir/a?b*"c%41', b'nested escaped names'), (long_name, b'synthetic long name')]:
                extracted = tmp / 'readback'
                with contextlib.redirect_stdout(io.StringIO()):
                    result = xdftool.main([str(hdf), 'open', 'part=DH0', '+', 'read', relative, str(extracted)])
                self.assertEqual(result, 0)
                self.assertEqual(extracted.read_bytes(), expected)
                extracted.unlink()
            from amitools.fs.VolumeFactory import open_volume
            from amitools.fs.blkdev.BlkDevFactory import BlkDevFactory
            for part, name in [('DH0', 'System')] + ([('DH1', 'Work')] if install_mb else []):
                blkdev = BlkDevFactory().open(str(hdf), read_only=True, options={'part': part})
                volume = open_volume(blkdev)
                self.assertEqual(volume.get_volume_name().get_unicode(), name)
                self.assertEqual(getattr(volume, 'is_pfs3', False), not ffs_volumes)
                volume.close(); blkdev.close()
                if not ffs_volumes:
                    with contextlib.redirect_stdout(io.StringIO()) as checked:
                        self.assertIn(xdftool.main([str(hdf), 'open', 'part=' + part, '+', 'fsck']), (0, None),
                                      checked.getvalue())
            if not ffs_volumes:
                extracted = tmp / 'readback'
                with contextlib.redirect_stdout(io.StringIO()):
                    self.assertEqual(xdftool.main([str(hdf), 'open', 'part=DH0', '+', 'read', 'L/pfs3aio', str(extracted)]), 0)
                self.assertEqual(extracted.read_bytes(), handler)
                extracted.unlink()
            if with_usb:    # the script bit lets Workbench start the script from its icon
                listing = io.StringIO()
                with contextlib.redirect_stdout(listing):
                    self.assertEqual(xdftool.main([str(hdf), 'open', 'part=DH0', '+', 'list', 'Utilities']), 0)
                self.assertRegex(listing.getvalue(), r'Install-Amelinium\s.*-s--rwed')
            # Existing output and a mismatched boot checksum must fail safely.
            with self.assertRaises(SystemExit), contextlib.redirect_stderr(io.StringIO()):
                m.main(args)
            image.unlink()
            if with_updates:
                # Failure in the third update must discard all temporary changes:
                # no final image, unchanged ISO and unchanged release artifacts.
                iso_digest = hashlib.sha256((tmp / 'fixture.iso').read_bytes()).digest()
                update = tmp / 'update3.lha'
                update.write_bytes(update.read_bytes()[:-10])
                m.os4_updates.ARCHIVES[hashlib.sha256(update.read_bytes()).hexdigest()] = 3
                with self.assertRaises(SystemExit), contextlib.redirect_stderr(io.StringIO()), contextlib.redirect_stdout(io.StringIO()):
                    m.main(args)
                self.assertFalse(image.exists())
                self.assertEqual(hashlib.sha256((tmp / 'fixture.iso').read_bytes()).digest(), iso_digest)
                self.assertEqual((artifacts / 'amigappc-sd.device').read_bytes(), b'synthetic amigappc-sd.device')
            (boot / 'start4.elf').write_bytes(b'corrupt')
            with self.assertRaises(SystemExit), contextlib.redirect_stderr(io.StringIO()):
                m.main(args)
            self.assertFalse(image.exists())

    def test_dock_without_extras_installer(self):
        import sys
        sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools/mkcard'))
        import os4_install
        entry = lambda name, path: (b'\n\t\t\t<dict>\n\t\t\t\t<key>Name</key>\n\t\t\t\t<string>' + name +
            b'</string>\n\t\t\t\t<key>FileName</key>\n\t\t\t\t<string>' + path +
            b'</string>\n\t\t\t\t<key>DndAtOnce</key>\n\t\t\t\t<bool>FALSE</bool>\n\t\t\t</dict>')
        keep = entry(b'Shell', b'SYS:System/Shell') + entry(b'Separator', b'SYS:Utilities/Dockies/Separator.docky')
        xml = b'<array>' + entry(b'Extras Installer', b'SYS:Utilities/InstallExtras/Extras Installer') + keep + b'</array>'
        self.assertEqual(os4_install.without_extras_installer(xml), b'<array>' + keep + b'</array>')
        self.assertEqual(os4_install.without_extras_installer(b'<array>' + keep + b'</array>'), b'<array>' + keep + b'</array>')

    def test_pi4_kernel_keeps_its_short_name(self):
        # The Pi 4 firmware opens AmiPi603.img by its 8.3 name; AmiPi603-pi5.img once took it and the card did not start.
        with tempfile.TemporaryDirectory() as tmp:
            source, image = Path(tmp, 'boot'), Path(tmp, 'boot.fat')
            (source / 'overlays').mkdir(parents=True)
            for name in ('AmiPi603-pi5.img', 'AmiPi603.img', 'config.txt', 'rom-bppc.bin', 'start4.elf',
                         'overlays/disable-bt.dtbo', 'overlays/emu68.dtbo'):
                (source / name).write_bytes(name.encode())
            m.fat_image(image, source)
            data = image.read_bytes()
        cluster_size = data[13] * 512
        first = (struct.unpack_from('<H', data, 14)[0] + data[16] * struct.unpack_from('<I', data, 36)[0]) * 512
        found = {}
        for at in range(first, first + cluster_size * 8, 32):       # the root directory comes first on a fresh volume
            if data[at] and data[at + 11] == 0 and data[at:at + 11].isascii():
                cluster = struct.unpack_from('<H', data, at + 20)[0] << 16 | struct.unpack_from('<H', data, at + 26)[0]
                start = first + (cluster - 2) * cluster_size
                found[data[at:at + 11]] = data[start:start + struct.unpack_from('<I', data, at + 28)[0]]
        self.assertEqual(found.get(b'AMIPI603IMG'), b'AmiPi603.img')
        self.assertEqual(found.get(b'CONFIG  TXT'), b'config.txt')

    def test_iso_names_and_bounds(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            fixture(tmp / 'test.iso', {'Mixed/File name': b'fixture'})
            m.ISO(tmp / 'test.iso').extract(tmp / 'out')
            self.assertEqual((tmp / 'out/Mixed/File name').read_bytes(), b'fixture')
            fixture(tmp / 'unsafe.iso', {'../escape': b'fixture'})
            with self.assertRaises(ValueError):
                m.ISO(tmp / 'unsafe.iso').extract(tmp / 'unsafe-out')
            self.assertFalse((tmp / 'escape').exists())
            (tmp / 'bad.iso').write_bytes(bytes(4096))
            with self.assertRaises(ValueError):
                m.ISO(tmp / 'bad.iso')


if __name__ == '__main__':
    unittest.main()
