/*
    Copyright © 2020 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#ifndef _MMU_H
#define _MMU_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

/* Low attributes passed to mmu_map(). */
#define MMU_NG          0x800
#define MMU_ACCESS      0x400
#define MMU_ISHARE      0x300
#define MMU_OSHARE      0x200
#define MMU_READ_ONLY   0x080
#define MMU_ALLOW_EL0   0x040
#define MMU_NS          0x020
#define MMU_DIR         0x003   /* AmiPi603: its Pi 5 code uses these two */
#define MMU_PAGE        0x001
#define MMU_ATTR(x)     (((x) & 7) << 2)

#define MMU_ATTR_CACHED         MMU_ATTR(1)
#define MMU_ATTR_DEVICE         MMU_ATTR(0)
#define MMU_ATTR_UNCACHED       MMU_ATTR(2)
#define MMU_ATTR_WRITETHROUGH   MMU_ATTR(3)
#define MMU_ATTR_DEVICE_GRE     MMU_ATTR(4)

void mmu_init();
void mmu_view_limit(uint64_t top);    /* the cached view of all memory ends where the memory does */
uintptr_t mmu_virt2phys(uintptr_t addr);
void mmu_map(uintptr_t phys, uintptr_t virt, uintptr_t length, uint32_t attr_low, uint32_t attr_high);
void mmu_print_stats(void);

/*
    Private trees for the lower half, used by the PPC core in system mode. A tree is named by its TTBR0 value.
    Descriptors are given without the type bits, size is 4K, 2M or 1G.
*/
uint64_t mmu_ttbr_new(int asid);
uint64_t mmu_user_desc(uintptr_t virt, uint64_t *size);
int mmu_root_map(uint64_t ttbr, uintptr_t virt, uint64_t desc, uint64_t size);
void mmu_root_unmap(uint64_t ttbr, uintptr_t virt, uint64_t length);

#ifdef __cplusplus
}
#endif

#endif /* _MMU_H */