/*
    Copyright © 2019 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#ifndef _CONFIG_H
#define _CONFIG_H

#define CACHE_SET_COUNT         128
#define CACHE_WAY_COUNT         8

#define ARM_FEATURE_HAS_DIV     1
#define ARM_FEATURE_HAS_BITFLD  1
#define ARM_FEATURE_HAS_BITCNT  1
#define ARM_FEATURE_HAS_SWP     1
#define ARM_FEATURE_HAS_VDIV    1
#define ARM_FEATURE_HAS_SQRT    1

#ifndef SET_FEATURES_AT_RUNTIME
#define SET_FEATURES_AT_RUNTIME 1
#endif

#ifndef SET_OPTIONS_AT_RUNTIME
#define SET_OPTIONS_AT_RUNTIME  0
#endif

/* Set 1 to propagate SO bit from XER to CRn */
#ifndef PPC_SO_PROPAGATION
#define PPC_SO_PROPAGATION      0
#endif

// Conservative local flag liveness and shorter integer flag sequences.
#ifndef PPC_FLAG_OPT
#define PPC_FLAG_OPT            0
#endif

/* Experiment: increase the default PPC unroll limit for short counted word streams. */
#ifndef PPC_STREAM_UNROLL
#define PPC_STREAM_UNROLL       0
#endif

/* Share only the fast dispatch tail of counted loop exits. */
#ifndef PPC_SHARE_CTR_EXIT
#define PPC_SHARE_CTR_EXIT      0
#endif

/* Set 1 to return the NaN PowerPC returns (first NaN operand, quiet), costs few instructions per FPU operation */
#ifndef PPC_NAN_PROPAGATION
#define PPC_NAN_PROPAGATION     0
#endif

// Stage 1 68k hypercalls use the system-mode guest MMU. Disabled builds keep the original JIT path.
#ifndef PPC_M68K_HCALL
#define PPC_M68K_HCALL          0
#endif

/*
    Set 1 for 603e system mode: reset from a raw ROM image at 0xfff00000, full MSR, exception vectors selected by
    MSR[IP], illegal instructions raise a program exception. The WarpOS-like built-in ROM is not used then.
*/
#ifndef PPC_SYSTEM_MODE
#define PPC_SYSTEM_MODE         0
#endif

/* Opt-in until OS4 timer behavior has been checked on each board. */
#ifndef PPC_VIRTUAL_DEC
#define PPC_VIRTUAL_DEC 0
#endif
#if PPC_VIRTUAL_DEC && !PPC_SYSTEM_MODE
#error "PPC_VIRTUAL_DEC requires PPC_SYSTEM_MODE"
#endif

#if PPC_M68K_HCALL && !PPC_SYSTEM_MODE
#error "PPC_M68K_HCALL requires PPC_SYSTEM_MODE"
#endif

/*
    Set 1 (with PPC_SYSTEM_MODE) for the test bench of ppc_bridge.h: the PPC core is driven by an Amiga emulator
    through shared memory instead of being started from a ROM image. Not for real hardware.
*/
/* Model of the Blizzard PPC board (src/boards/blizzardppc.c); needs PPC_SYSTEM_MODE, PPC_BRIDGE and a PiStorm variant */
#ifndef PPC_BOARD
#define PPC_BOARD 0
#endif

// Experimental USB block backend; remains OFF until hardware acceptance.
#ifndef PPC_USB
#define PPC_USB 0
#endif

// Stage B diagnostic HDMI0 audio. No code/state/hooks in disabled builds.
#ifndef PPC_HDMI_AUDIO
#define PPC_HDMI_AUDIO 0
#endif

// DMA preferred; set DMA=0 to force the diagnostic polled path.
#ifndef PPC_HDMI_AUDIO_DMA
#define PPC_HDMI_AUDIO_DMA 1
#endif
#ifndef PPC_HDMI_AUDIO_POLL_FALLBACK
#define PPC_HDMI_AUDIO_POLL_FALLBACK 1
#endif

// Listen-only Paula copy. No observer, storage or service when disabled.
#ifndef PPC_PAULA_HDMI
#define PPC_PAULA_HDMI 0
#endif
// Experimental: the Paula copy on PiStorm16 too (bounded reads and write observation).
#ifndef PPC_PAULA_PS16
#define PPC_PAULA_PS16 0
#endif
#ifndef PPC_PAULA_HDMI_AUTOSTART
#define PPC_PAULA_HDMI_AUTOSTART 0
#endif
#ifndef PPC_PAULA_CLOCK_HZ
#define PPC_PAULA_CLOCK_HZ 3546895u
#endif

// Housekeeper-only, polled BCM2711 V3D 4.2 experiment. No effect on the RTG3D backend yet.
#ifndef PPC_V3D
#define PPC_V3D 0
#endif

/* Test bench: the Amiga bus of the PiStorm variant is the mailbox of include/ppc_bridge.h instead of the FPGA */
#ifndef PISTORM_BRIDGE
#define PISTORM_BRIDGE 0
#endif

#ifndef PPC_BRIDGE
#define PPC_BRIDGE              0
#endif

/* Wake experiments, off: on the A1200 they cost about 14 % of PPC speed and did not cure the late wake-ups
   (those were lock starvation, see sd_reset_service in boards/blizzardppc.c). */
#ifndef PPC_IRQ_TIMING
#define PPC_IRQ_TIMING          0
#endif
#if PPC_IRQ_TIMING && (!PPC_BOARD || !PPC_BRIDGE || !PPC_VIRTUAL_DEC)
#error "PPC_IRQ_TIMING requires the board, bridge and virtual decrementer"
#endif
/* Let translated inner loops observe board events without leaving each iteration. */
#ifndef PPC_BRIDGE_LOOP_POLL
#define PPC_BRIDGE_LOOP_POLL    0
#endif
#ifndef PPC_V3D_PREPARE
#define PPC_V3D_PREPARE         0
#endif
#if PPC_V3D_PREPARE && !defined(V3D_HOST_TEST) && (!PPC_BOARD || !PPC_BRIDGE || !PPC_V3D)
#error "PPC_V3D_PREPARE requires a V3D board and bridge"
#endif
#ifndef PPC_IRQ_SPANS
#define PPC_IRQ_SPANS           0
#endif
#if PPC_IRQ_SPANS && !PPC_IRQ_TIMING
#error "PPC_IRQ_SPANS requires IRQ timing"
#endif
#ifndef PPC_BRIDGE_INLINE
#define PPC_BRIDGE_INLINE       0
#endif
#if PPC_BRIDGE_INLINE && (!PPC_BRIDGE || !PPC_BRIDGE_LOOP_POLL)
#error "PPC_BRIDGE_INLINE requires bridge loop polling"
#endif
#ifndef PPC_BRIDGE_IDLE_EXIT
#define PPC_BRIDGE_IDLE_EXIT    0       /* Dispatch loops without guest memory accesses */
#endif
#ifndef PPC_BRIDGE_WAIT_YIELD
#define PPC_BRIDGE_WAIT_YIELD   0       /* Dispatch wait instead of sleeping on INT64 */
#endif
#ifndef PPC_BRIDGE_WATCH
#define PPC_BRIDGE_WATCH        1       /* #22: test bench BR_WATCH checked on every memo hit and C turn; 0 drops it */
#endif
#ifndef PPC_BRIDGE_ORDERED
#define PPC_BRIDGE_ORDERED      0       /* Acquire/release control-page access */
#endif

/*
    Ways per set of the software loaded TLB in system mode. The 603e has 2. More ways mean fewer TLB miss exceptions,
    software cannot tell the difference except by timing.
*/
/*
    Diagnostic watchdog of the housekeeper core. The housekeeper arms the hardware watchdog of the Pi and
    feeds it; when it stops for 15 seconds the Pi restarts by itself, without loss of power, and the next
    start prints the end of the console log of the run before (the old copy of the kernel is still in
    memory then). Off by default: a build for tracing hangs, not for a release.
*/
/* 2: feed the hardware watchdog only, without the stage record and the cache flushes.
   3: 2 plus the periodic push to memory from the PPC core. 4: 2 plus the housekeeper stage record.
   5: 2 plus the housekeeper stage record pushed to memory by the housekeeper itself.
   6: 2 plus the log pushed to memory by the housekeeper twice a second, so that the run after a watchdog restart
      can hand the end of it to the guest (monitor port). The level meant for a release.
   7: 2 plus a check of core 1 (PPC_NET_CORE1): silent for 2 s, its stage and the SD counters go to the log every
      2 s; silent for 20 s, the log is pushed to memory once and the watchdog is no longer fed.
   6 and 7 do the core 1 check; only 6 pushes the log to memory while all is well.
   On hardware levels 1 and 3 hid a hang for two hours; level 2 did not. */
#ifndef PPC_WATCHDOG
#define PPC_WATCHDOG            0
#endif

/* 1: once the worker of core 1 (SD, USB) runs its loop, it serves the cable and the remote control instead of the
   housekeeper (core 2). Commands tied to core 2 (J, O, G, T, Y, z) are handed back to it. Needs PPC_USB. */
/* Diagnostic: time from the board raising the external interrupt of the PPC to the selection of vector 0x500,
   as a histogram on the console every 10 s. Timer of the Pi 4 (54 MHz) assumed. */
#ifndef PPC_IRQ_LAT
#define PPC_IRQ_LAT             0
#endif

#ifndef PPC_RC_LATE
#define PPC_RC_LATE 0       /* diagnostic: 1 maps and starts the Ethernet controller only when the guest asks (as without "rc")
                               and turns the remote control on at that moment, to see a boot without "rc";
                               2 keeps the mapping at boot and only turns the remote control on then */
#endif
#ifndef PPC_NET_CORE1
#define PPC_NET_CORE1           0
#endif
#ifndef AMIPI603_RELEASE
#define AMIPI603_RELEASE        0       /* AmiPi603 release of this build as 0x00MMmmpp (0x000206 = 0.2.6), 0 for others;
                                           on the monitor port at 0x484 for AmiPi603Update */
#endif

#ifndef PPC_SD_BOOT
#define PPC_SD_BOOT             0       /* 1: the guest reaches the card's FAT boot partition too: sectors with bit 31 set
                                           (port 0x48 gives its size), for an updater of the firmware files */
#endif

#ifndef PPC_SD_SLICES
#define PPC_SD_SLICES           1       /* 1: every further type 0x76 partition of the card (up to 7 after the first) is a drive of
                                           its own for the guest: disk number 1..7 in bits 16-31 of the command, its own 32-bit sector
                                           numbers, sizes at ports 0x4c (count) and 0x50.. (sectors of each); the first one stays
                                           the plain drive */
#endif

#ifndef PPC_NET_ALWAYS
#define PPC_NET_ALWAYS          0       /* 1: bring the Ethernet controller up at power-on and take its frames even when neither
                                           "rc" nor the guest asked for it, so a boot runs the same way with and without "rc" */
#endif

/*
    Test bench: counters and timers of the slow paths (lookups of blocks, MMU operations, data aborts, accesses to the
    board and the bus), printed with every twelfth state dump of the remote control, and the statistics of the network
    port. Off by default: build with -DPPC_PERF=1 to measure.
*/
#ifndef PPC_PERF
#define PPC_PERF                0
#endif

#ifndef PPC_TLB_WAYS
#define PPC_TLB_WAYS            2
#endif

/* Memory of the Blizzard PPC board, from 0x40000000: 256MB as the real board takes (two 128MB modules), or 512MB
   (0x20000000), which needs a flash that sizes that much, see boards/blizzardppc.c.
   Experiment, Pi 5 only (-DBPPC_RAM_EXPERIMENT=1): any multiple of 64MB up to 960MB (0x3c000000); what fits beside
   the emulator's own memory is checked at start (aarch64/start.c). */
#ifndef BPPC_RAM_SIZE
#define BPPC_RAM_SIZE           0x10000000u
#endif
#ifndef BPPC_RAM_EXPERIMENT
#define BPPC_RAM_EXPERIMENT     0
#endif
#if BPPC_RAM_SIZE != 0x10000000u && BPPC_RAM_SIZE != 0x20000000u
#if !(defined(BCM2712) && BPPC_RAM_EXPERIMENT) || BPPC_RAM_SIZE < 0x10000000u || BPPC_RAM_SIZE > 0x3c000000u || (BPPC_RAM_SIZE & 0x03ffffffu)
#error BPPC_RAM_SIZE_must_be_256MB_or_512MB
#endif
#endif
/* Experiment: the top BPPC_Z3_RAM bytes of that memory are not the board's but a Zorro III memory board of their own,
   right behind it (a power of two from 64MB, at an address aligned to its size). */
#ifndef BPPC_Z3_RAM
#define BPPC_Z3_RAM             0
#endif
#if BPPC_Z3_RAM != 0
#if !BPPC_RAM_EXPERIMENT || (BPPC_Z3_RAM & (BPPC_Z3_RAM - 1)) || BPPC_Z3_RAM < 0x04000000u || BPPC_Z3_RAM >= BPPC_RAM_SIZE || ((BPPC_RAM_SIZE - BPPC_Z3_RAM) & (BPPC_Z3_RAM - 1))
#error BPPC_Z3_RAM_must_be_an_aligned_power_of_two_inside_the_experiment_memory
#endif
#endif

/* Extra software-TLB sets; 5 preserves the original 32 congruence classes. */
#ifndef PPC_TLB_SETS_LOG2
#define PPC_TLB_SETS_LOG2       5
#endif
#if PPC_TLB_SETS_LOG2 < 5 || PPC_TLB_SETS_LOG2 > 13
#error PPC_TLB_SETS_LOG2_must_be_between_5_and_13
#endif

/* The data TLB uses PPC_TLB_SETS_LOG2. Instruction coverage can be tuned independently. */
#ifndef PPC_ITLB_SETS_LOG2
#define PPC_ITLB_SETS_LOG2      PPC_TLB_SETS_LOG2
#endif
#if PPC_ITLB_SETS_LOG2 < 5 || PPC_ITLB_SETS_LOG2 > 12
#error PPC_ITLB_SETS_LOG2_must_be_between_5_and_12
#endif

/* tlbie: 0 scans the class, 1 tracks individual ways, 2 tracks populated sets. */
#ifndef PPC_TLB_SPARSE_INVALIDATE
#define PPC_TLB_SPARSE_INVALIDATE 0
#endif
#if PPC_TLB_SPARSE_INVALIDATE < 0 || PPC_TLB_SPARSE_INVALIDATE > 2
#error PPC_TLB_SPARSE_INVALIDATE_must_be_0_1_or_2
#endif

/* Experimental lookup in the sorted exception ranges emitted by the PPC JIT. */
#ifndef PPC_JIT_FAULT_SEARCH
#define PPC_JIT_FAULT_SEARCH    0
#endif

/* Processor version reported in system mode: 603e as modelled by QEMU "603e" */
#ifndef PPC_SYSTEM_PVR
#define PPC_SYSTEM_PVR          0x00060401
#endif

#define EMU68_USE_LRU           1
#define EMU68_LRU_WAY_COUNT     4
#define EMU68_LRU_SET_COUNT     512

// Experimental unit chaining; keep disabled until measured on hardware.
#ifndef PPC_FAST_INDIRECT
#define PPC_FAST_INDIRECT       0
#endif
// Diagnostic counters are independent of PPC_PERF and add overhead; disable for timing comparisons.
#ifndef PPC_FAST_INDIRECT_STATS
#define PPC_FAST_INDIRECT_STATS 0
#endif
// Preserve per-C-turn performance sampling and the non-system-mode exit contract.
#define PPC_FAST_INDIRECT_ACTIVE (PPC_FAST_INDIRECT && PPC_SYSTEM_MODE && EMU68_USE_LRU && !PPC_PERF)

#define EMU68_ARM_CACHE_SIZE    (4*1024*1024)
#define EMU68_M68K_INSN_DEPTH   256
#define EMU68_HOST_BIG_ENDIAN   1
#define EMU68_HAS_SETEND        1
#define EMU68_DEF_BRANCH_TAKEN  0
#define EMU68_DEF_BRANCH_AUTO   1
#define EMU68_DEF_BRANCH_AUTO_RANGE 256
#define EMU68_INSN_COUNTER      1
#define EMU68_MAX_LOOP_COUNT    8
#define EMU68_BRANCH_INLINE_DISTANCE 8191
#define EMU68_USE_RETURN_STACK  1
#define EMU68_WEAK_CFLUSH       1
#define EMU68_WEAK_CFLUSH_LIMIT 500

#define EMU68_WEAK_CFLUSH_SLOW  0
#define EMU68_PC_REG_HISTORY    0
#define EMU68_CCR_SCAN_DEPTH    20
#define EMU68_CCR_BREAK_AT_UNIT_END 1

#define EMU68_HASHSIZE          65536
#define EMU68_HASHMASK          (EMU68_HASHSIZE - 1)
#define EMU68_HASHSHIFT         2

#ifdef PISTORM_ANY_MODEL

/* Speed for bitbang RS232... */
#define PISTORM_BITBANG_SPEED   921600

#endif

#ifndef VERSION_STRING_DATE
#define VERSION_STRING_DATE ""
#endif

/* 2 MB pages of the emulator itself: image plus heap. The V3D backend keeps a 32 MB arena and a 4 MB page table on the heap. */
#if PPC_BOARD /* both 3D backends: the software one needs depth, stencil and texture pools as well */
#define KERNEL_SYS_PAGES        40
#else
#define KERNEL_SYS_PAGES        16
#endif
#define KERNEL_JIT_PAGES        32
#define KERNEL_RSRVD_PAGES      (KERNEL_SYS_PAGES)

#define EMU68_LOG_FETCHES       0
#define EMU68_LOG_USES          0

#endif /* _CONFIG_H */
