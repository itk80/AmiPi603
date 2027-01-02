# SPDX-License-Identifier: MPL-2.0
"""Fetch the pinned Raspberry Pi boot and Cypress Wi-Fi files, one file at a time, and check SHA-256.

Each file comes from its official repository at a fixed revision (firmware-pins.json); the pinned
set is the one AmiPi603 was tested with. Files are cached by name; a cached or offline file is used
only if its SHA-256 matches the pin. These binaries are never part of the AmiPi603 release archive.

The PFS3 handler (pfs3aio) is the exception to the pins: each online run takes the latest upload from Aminet,
so that fixes of the file system arrive by themselves. It is checked for what it has to be (an LhA archive with
correct checksums, an AmigaDOS executable with the PFS3 version string), not for who built it beyond https.
"""
import argparse
import hashlib
import json
from pathlib import Path
import re
import tempfile
import urllib.parse
import urllib.request

import lha

PINS = json.loads(Path(__file__).with_name('firmware-pins.json').read_text())
WIFI_EXPECTED = {k: v['sha256'] for k, v in PINS['wifi'].items() if k != 'CYPRESS-COPYRIGHT.txt'}
MAX_FILE = 16 * 1024 * 1024
HANDLER_URL = 'https://aminet.net/disk/misc/pfs3aio.lha'
HANDLER_ARCHIVE = 'pfs3aio.lha'     # its name in the cache
HANDLER_NAME = 'pfs3aio'            # the standard build in the archive: 68000 code, loaded from the RDB


def url_for(pin):
    return 'https://raw.githubusercontent.com/' + pin['repository'] + '/' + pin['revision'] + '/' + pin['path']


def download(pin, target):
    with urllib.request.urlopen(url_for(pin), timeout=60) as response:
        final = urllib.parse.urlparse(response.geturl())
        if final.scheme != 'https' or final.hostname != 'raw.githubusercontent.com':
            raise ValueError('unexpected firmware download origin')
        data = response.read(MAX_FILE + 1)
    if len(data) > MAX_FILE:
        raise ValueError('firmware file exceeds download limit: ' + target.name)
    if hashlib.sha256(data).hexdigest() != pin['sha256']:
        raise ValueError('firmware file SHA-256 mismatch: ' + target.name)
    with tempfile.NamedTemporaryFile(dir=target.parent, delete=False) as f:
        temporary = Path(f.name)
        f.write(data)
    try:
        temporary.replace(target)
    finally:
        temporary.unlink(missing_ok=True)
    return data


def read_verified(path, pin):
    if path.stat().st_size > MAX_FILE:
        raise ValueError('firmware file too large: ' + path.name)
    data = path.read_bytes()
    if hashlib.sha256(data).hexdigest() != pin['sha256']:
        raise ValueError('firmware file SHA-256 mismatch: ' + path.name)
    return data


def handler_from(archive):
    """The PFS3 handler in the archive and its version, as 'major.minor'."""
    for name, data in lha.entries(archive):
        if name == HANDLER_NAME and data is not None:
            found = re.search(rb'\$VER: Professional-File-System-III (\d+\.\d+) PFS3AIO', data)
            if data[:4] != b'\x00\x00\x03\xf3' or not found:
                break
            return data, found.group(1).decode()
    raise ValueError('no PFS3 handler in ' + HANDLER_ARCHIVE)


def handler(cache, offline=False):
    """(handler, version): the latest from Aminet; offline, the one an earlier run or the app build left in cache."""
    cache = Path(cache)
    cache.mkdir(parents=True, exist_ok=True)
    path = cache / HANDLER_ARCHIVE
    if not offline:
        print('Downloading the latest', HANDLER_ARCHIVE, 'from Aminet')
        with urllib.request.urlopen(HANDLER_URL, timeout=60) as response:
            final = urllib.parse.urlparse(response.geturl())
            host = final.hostname or ''
            if final.scheme != 'https' or not (host == 'aminet.net' or host.endswith('.aminet.net')):
                raise ValueError('unexpected PFS3 handler download origin')
            data = response.read(MAX_FILE + 1)
        if len(data) > MAX_FILE:
            raise ValueError('file exceeds download limit: ' + HANDLER_ARCHIVE)
        with tempfile.TemporaryDirectory(dir=cache) as tmp:     # the cache keeps only an archive that passed
            fresh = Path(tmp, HANDLER_ARCHIVE)
            fresh.write_bytes(data)
            handler_from(fresh)
            fresh.replace(path)
    elif not path.is_file():
        raise ValueError('offline PFS3 handler missing: ' + HANDLER_ARCHIVE)
    if path.stat().st_size > MAX_FILE:
        raise ValueError('file too large: ' + HANDLER_ARCHIVE)
    data, version = handler_from(path)
    print('PFS3 handler', version, 'SHA-256 of the archive', hashlib.sha256(path.read_bytes()).hexdigest())
    return data, version


def collect(cache, offline=False, wifi=True):
    cache = Path(cache)
    cache.mkdir(parents=True, exist_ok=True)
    files = {}
    for group in ('boot', 'wifi') if wifi else ('boot',):
        for name, pin in PINS[group].items():
            path = cache / name
            if path.is_file():
                files[name] = read_verified(path, pin)
            elif offline:
                raise ValueError('offline firmware file missing: ' + name)
            else:
                print('Downloading', name, 'from', pin['repository'], pin['revision'][:12])
                files[name] = download(pin, path)
    return files


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--cache-dir', type=Path, required=True, help='directory for the verified files (reusable offline)')
    p.add_argument('--offline', action='store_true')
    a = p.parse_args()
    try:
        files = collect(a.cache_dir, a.offline)
        print('Verified official firmware files:', len(files))
        handler(a.cache_dir, a.offline)
    except (OSError, ValueError) as error:
        p.exit(1, 'Firmware download failed: ' + str(error) + '\n')


if __name__ == '__main__':
    main()
