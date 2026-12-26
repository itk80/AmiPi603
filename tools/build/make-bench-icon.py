#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Serialize an original two-plane Workbench tool icon in classic DiskObject format."""
from pathlib import Path
import struct
import sys


def tool_icon():
    width, height, depth = 48, 30, 2
    canvas = [[0] * width for _ in range(height)]

    def rect(x, y, w, h, pen):
        for row in canvas[y:y+h]:
            row[x:x+w] = [pen] * w

    # A small chip with a stepped timing plot in its display.
    for x in range(7, 42, 6):
        rect(x, 0, 3, 30, 2)
    rect(2, 3, 44, 24, 1)
    rect(4, 4, 40, 21, 2)
    rect(6, 6, 36, 17, 1)
    rect(8, 8, 1, 13, 3)
    rect(8, 20, 32, 1, 3)
    for x, h in ((12, 3), (18, 4), (24, 5), (30, 12), (36, 13)):
        rect(x, 20-h, 3, h, 2)

    header = bytearray(78)
    struct.pack_into(">HH", header, 0, 0xe310, 1)
    struct.pack_into(">HHHHHI", header, 12, width, height, 4, 3, 1, 1)
    header[48] = 3  # WBTOOL
    struct.pack_into(">II", header, 58, 0x80000000, 0x80000000)
    struct.pack_into(">I", header, 74, 65536)
    image = struct.pack(">hhHHHIBBI", 0, 0, width, height, depth, 1, 3, 0, 0)
    bits = bytearray()
    for plane in range(depth):
        for row in canvas:
            for i in range(0, width, 8):
                bits.append(sum(((row[i+j] >> plane) & 1) << (7-j) for j in range(8)))
    return header + image + bits


if __name__ == "__main__":
    Path(sys.argv[1]).write_bytes(tool_icon())
