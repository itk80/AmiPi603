/* SPDX-License-Identifier: MPL-2.0 */
/* The kept bounds of the chip memory header (src/boards/chip_keep.h): which accesses are answered without the bus */
#include <assert.h>
#include <stdio.h>
#include "chip_keep.h"

static uint32_t memory[2] = { 0x3020, 0x200000 }, reads;
static uint32_t bus_read(uint32_t addr) { reads++; return memory[addr == 0x3018]; }

int main(void)
{
    struct chip_keep k[2] = { { 0 } };
    uint32_t v = 0;
    /* the first read of each word goes to the bus, the following ones do not */
    assert(chip_keep_access(k, 0x3014, 4, 0, 100, 1000, bus_read, &v) && v == 0x3020 && reads == 1);
    assert(chip_keep_access(k, 0x3018, 4, 0, 100, 1000, bus_read, &v) && v == 0x200000 && reads == 2);
    for (int i = 0; i < 50; i++) assert(chip_keep_access(k, 0x3014, 4, 0, 100 + i, 1000, bus_read, &v) && v == 0x3020);
    assert(reads == 2);
    /* other addresses and sizes are not answered here */
    assert(!chip_keep_access(k, 0x3010, 4, 0, 200, 1000, bus_read, &v) && !chip_keep_access(k, 0x301c, 4, 0, 200, 1000, bus_read, &v));
    assert(!chip_keep_access(k, 0x3014, 2, 0, 200, 1000, bus_read, &v) && !chip_keep_access(k, 0x3015, 4, 0, 200, 1000, bus_read, &v) && reads == 2);
    /* a write beside the words keeps them, a write into them (any size, also one that only overlaps) drops both */
    assert(!chip_keep_access(k, 0x3010, 4, 1, 200, 1000, bus_read, &v) && !chip_keep_access(k, 0x301c, 4, 1, 200, 1000, bus_read, &v));
    assert(chip_keep_access(k, 0x3018, 4, 0, 200, 1000, bus_read, &v) && reads == 2);
    memory[1] = 0x100000;
    assert(!chip_keep_access(k, 0x301b, 1, 1, 200, 1000, bus_read, &v));
    assert(chip_keep_access(k, 0x3018, 4, 0, 200, 1000, bus_read, &v) && v == 0x100000 && reads == 3);
    assert(chip_keep_access(k, 0x3014, 4, 0, 200, 1000, bus_read, &v) && reads == 4);
    memory[0] = 0x4000;
    assert(!chip_keep_access(k, 0x3012, 4, 1, 200, 1000, bus_read, &v));
    assert(chip_keep_access(k, 0x3014, 4, 0, 200, 1000, bus_read, &v) && v == 0x4000 && reads == 5);
    /* a change by something else is seen once the kept value is older than the limit */
    memory[0] = 0x5000;
    assert(chip_keep_access(k, 0x3014, 4, 0, 1200, 1000, bus_read, &v) && v == 0x4000 && reads == 5);
    assert(chip_keep_access(k, 0x3014, 4, 0, 1201, 1000, bus_read, &v) && v == 0x5000 && reads == 6);
    puts("PASS chip memory header bounds: kept reads, writes drop them, 20 ms limit");
    return 0;
}
