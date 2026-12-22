/*
    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/
#ifndef CHIP_KEEP_H
#define CHIP_KEEP_H
#include <stdint.h>

/*
    The bounds of the chip memory header. AmigaOS 4.1 (kernel 54.57) keeps the header of its chip memory at 0x3000
    and reads the two long words at 0x3014 and 0x3018 (0x00003020 and 0x00200000: lower and upper bound) in its
    memory calls: measured on the Pi 5, 14 thousand reads a second idle and 38 thousand listing a disk, each a
    cycle on the bus of the Amiga (3.2 us), 11 % of the time. They are written during the start only.
    The value read last is given again for 20 ms at most, until the PPC writes into one of the two words. A write
    by anything else (the 68k, the blitter, the disk DMA) is seen up to 20 ms late. With another kernel the
    addresses hold something else and the rule is the same.
*/
struct chip_keep { uint64_t at; uint32_t value; uint8_t valid; };

/* 1: the access is a read answered with *out (from the bus through read() if the kept value is old); 0: not ours */
static inline int chip_keep_access(struct chip_keep kept[2], uint32_t addr, int size, int write, uint64_t now,
                                   uint64_t keep_ticks, uint32_t (*read)(uint32_t addr), uint32_t *out)
{
    struct chip_keep *k;

    if (write) {
        if (addr < 0x301c && addr + size > 0x3014) { kept[0].valid = kept[1].valid = 0; }
        return 0;
    }
    if (size != 4 || (addr != 0x3014 && addr != 0x3018)) { return 0; }
    k = &kept[addr == 0x3018];
    if (!k->valid || now - k->at > keep_ticks) {
        k->value = read(addr);
        k->at = now;
        k->valid = 1;
    }
    *out = k->value;
    return 1;
}
#endif
