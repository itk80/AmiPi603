/*
    Copyright © 2026 itk80

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#ifndef _BPPC_Z3_H
#define _BPPC_Z3_H

#include <stdint.h>

/*
    Zorro III placeholders over the memory of the Blizzard PPC board. Kickstart gives every Zorro III board a base
    aligned to its size, so the memory is covered by parts of 512, 256, 128 and 64MB, largest first: each lands right
    behind the one before it and the ROM board of Emu68 follows the last. Fills the size and the extended Zorro III
    size code (2 = 64MB ... 5 = 512MB) of every part and returns their count; 0 for a size that cannot be covered.
*/
static inline int bppc_z3_parts(uint32_t ram, uint32_t size[4], uint8_t code[4])
{
    int n = 0;

    if (ram == 0 || (ram & ~0x3c000000u)) return 0;
    for (int c = 5; c >= 2; c--)
        if (ram & (0x01000000u << c)) { size[n] = 0x01000000u << c; code[n++] = (uint8_t)c; }
    return n;
}

#endif /* _BPPC_Z3_H */
