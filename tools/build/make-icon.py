#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Draws the Workbench icon of Install-Amelinium (a globe with a download arrow) and writes it as an AmigaOS 4
project icon that starts its file with Execute: make-icon.py OUT.info"""
import math, struct, sys, zlib

N, SS = 64, 4          # pixels, samples per pixel edge


def pixel(x, y, lit):
    """Colour (r, g, b, a) of the point x, y in 0..64"""
    # the arrow, in front: a shaft and a head pointing down, white rim
    ax, ay = x - 45, y - 40
    arrow = (abs(ax) <= 5 and -14 <= ay <= 2) or (2 < ay <= 16 and abs(ax) <= 16 - ay)
    rim = (abs(ax) <= 8 and -17 <= ay <= 2) or (-1 < ay <= 20 and abs(ax) <= 21 - ay)
    if arrow:
        return (60, 200, 70, 255) if not lit else (120, 240, 130, 255)
    if rim:
        return (255, 255, 255, 255)
    # the globe: shaded blue, with meridians and parallels
    gx, gy = (x - 28) / 25.0, (y - 28) / 25.0
    r2 = gx * gx + gy * gy
    if r2 > 1:
        return (0, 0, 0, 0)
    if r2 > 0.86:
        return (20, 50, 120, 255)
    z = math.sqrt(1 - r2)
    lon = math.degrees(math.atan2(gx, z))
    lat = math.degrees(math.asin(max(-1.0, min(1.0, gy))))
    line = min(abs((lon + 15) % 30 - 15), abs((lat + 15) % 30 - 15)) < 2.2
    shade = 0.55 + 0.45 * max(0.0, (-gx - gy) * 0.5 + z * 0.7)
    base = (235, 245, 255) if line else (50, 120, 230)
    if lit:
        shade = min(1.0, shade + 0.2)
    return tuple(int(c * shade) for c in base) + (255,)


def image(lit):
    out = bytearray()
    for py in range(N):
        for px in range(N):
            acc = [0, 0, 0, 0]
            for sy in range(SS):
                for sx in range(SS):
                    r, g, b, a = pixel(px + (sx + .5) / SS, py + (sy + .5) / SS, lit)
                    acc[0] += r * a; acc[1] += g * a; acc[2] += b * a; acc[3] += a
            a = acc[3] // (SS * SS)
            out += bytes([a] + [acc[i] // acc[3] if acc[3] else 0 for i in range(3)])     # A R G B
    return bytes(out)


def chunk(tag, body):
    return tag + struct.pack('>I', len(body)) + body + b'\0' * (len(body) & 1)


def icon():
    planes = bytes(N // 8 * N * 2)                          # the old two-plane picture: empty, the ARGB one is shown
    old = struct.pack('>hhhhhIBBI', 0, 0, N, N, 2, 1, 3, 0, 0) + planes
    text = lambda s: struct.pack('>I', len(s) + 1) + s + b'\0'
    head = struct.pack('>HH', 0xe310, 1)
    head += struct.pack('>IhhhhHHHIIIIIHI', 0, 0, 0, N, N, 6, 1, 1, 1, 1, 0, 0, 0, 0, 1)   # the gadget; 1: pointer present
    head += struct.pack('>BBIIiiIII', 4, 0, 1, 1, -0x80000000, -0x80000000, 0, 0, 0x8000)  # project, tool, tool types, no place
    types = (b'CLI', b'DONOTPROMPT')
    body = head + old + old + text(b'Execute') + struct.pack('>I', 4 * (len(types) + 1)) + b''.join(map(text, types))
    form = b'ICON' + chunk(b'FACE', bytes([N - 1, N - 1, 2, 0, 0, 1]))
    for lit in (0, 1):
        packed = zlib.compress(image(lit), 9)
        form += chunk(b'ARGB', struct.pack('>HHHHH', 0, 1, 0, len(packed) - 1, 0) + packed)
    return body + chunk(b'FORM', form)


if __name__ == '__main__':
    open(sys.argv[1], 'wb').write(icon())
