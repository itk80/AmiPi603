# SPDX-License-Identifier: MPL-2.0
"""Per-file pinned download/cache tests using only synthetic data and a fake HTTP response."""
import hashlib
import io
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch
ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tools/mkcard'))
import firmware_fetch as f
from test_updates import archive

HANDLER = b'\x00\x00\x03\xf3' + b'$VER: Professional-File-System-III 19.2 PFS3AIO-VERSION (fixture)\0'

DATA = b'synthetic firmware'
PIN = {'repository': 'fixture/project', 'revision': 'a' * 40, 'path': 'boot/file.bin',
       'sha256': hashlib.sha256(DATA).hexdigest()}


class Response(io.BytesIO):
    def __init__(self, data, url='https://raw.githubusercontent.com/fixture/project/' + 'a' * 40 + '/boot/file.bin'):
        super().__init__(data); self.url = url
    def geturl(self): return self.url


class FetchTests(unittest.TestCase):
    def test_download_cache_and_offline(self):
        with tempfile.TemporaryDirectory() as tmp, patch.object(f, 'PINS', {'boot': {'file.bin': PIN}}):
            with patch.object(f.urllib.request, 'urlopen', return_value=Response(DATA)) as request:
                self.assertEqual(f.collect(tmp, wifi=False), {'file.bin': DATA})
                self.assertEqual(request.call_count, 1)
                self.assertIn(PIN['revision'] + '/boot/file.bin', request.call_args.args[0])
            with patch.object(f.urllib.request, 'urlopen', side_effect=AssertionError('unexpected network')):
                self.assertEqual(f.collect(tmp, offline=True, wifi=False), {'file.bin': DATA})
                (Path(tmp) / 'file.bin').write_bytes(b'changed')
                with self.assertRaises(ValueError): f.collect(tmp, offline=True, wifi=False)
        with tempfile.TemporaryDirectory() as tmp, patch.object(f, 'PINS', {'boot': {'file.bin': PIN}}):
            with self.assertRaises(ValueError): f.collect(tmp, offline=True, wifi=False)

    def test_reject_bad_download(self):
        with tempfile.TemporaryDirectory() as tmp:
            target = Path(tmp) / 'file.bin'
            with patch.object(f.urllib.request, 'urlopen', return_value=Response(DATA + b'changed')):
                with self.assertRaises(ValueError): f.download(PIN, target)
            with patch.object(f.urllib.request, 'urlopen', return_value=Response(DATA, 'https://example.com/x')):
                with self.assertRaises(ValueError): f.download(PIN, target)
            self.assertEqual(list(Path(tmp).iterdir()), [])

    def test_latest_handler_and_offline(self):
        with tempfile.TemporaryDirectory() as tmp:
            source, cache = Path(tmp, 'source.lha'), Path(tmp, 'cache')
            archive(source, {'pfs3aio': HANDLER, 'pfs3aio-custom': b'other build'})
            data = source.read_bytes()
            with self.assertRaises(ValueError): f.handler(cache, offline=True)
            for round_ in (1, 2):   # every online run downloads again, a cached archive does not stop it
                with patch.object(f.urllib.request, 'urlopen', return_value=Response(data, f.HANDLER_URL)) as request:
                    self.assertEqual(f.handler(cache), (HANDLER, '19.2'))
                    self.assertEqual(request.call_count, 1)
            with patch.object(f.urllib.request, 'urlopen', side_effect=AssertionError('unexpected network')):
                self.assertEqual(f.handler(cache, offline=True), (HANDLER, '19.2'))
            bad = Path(tmp, 'bad.lha')
            archive(bad, {'pfs3aio': b'not an Amiga executable'})
            for response in (Response(bad.read_bytes(), f.HANDLER_URL), Response(b'<html>', f.HANDLER_URL),
                             Response(data, 'https://example.com/pfs3aio.lha'),
                             Response(data, 'http://aminet.net/disk/misc/pfs3aio.lha')):
                with patch.object(f.urllib.request, 'urlopen', return_value=response):
                    with self.assertRaises(ValueError): f.handler(cache)
            self.assertEqual((cache / f.HANDLER_ARCHIVE).read_bytes(), data)   # the good one stays
            self.assertEqual([p.name for p in cache.iterdir()], [f.HANDLER_ARCHIVE])

    def test_real_pins_are_complete(self):
        for group in ('boot', 'wifi'):
            for name, pin in f.PINS[group].items():
                self.assertRegex(pin['revision'], '^[0-9a-f]{40}$', name)
                self.assertRegex(pin['sha256'], '^[0-9a-f]{64}$', name)
        self.assertEqual(set(f.WIFI_EXPECTED), {'cyfmac43455-sdio.bin', 'cyfmac43455-sdio.clm_blob', 'brcmfmac43455-sdio.txt'})


if __name__ == '__main__': unittest.main()
