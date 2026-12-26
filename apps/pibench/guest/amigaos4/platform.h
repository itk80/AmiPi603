// SPDX-License-Identifier: MPL-2.0
#include <stddef.h>
#include <dos/dos.h>
#include <exec/execbase.h>
#include <exec/exectags.h>
#include <exec/memory.h>
#include <interfaces/exec.h>
#include <interfaces/dos.h>
#include <utility/tagitem.h>

static struct ExecIFace *exec;
static struct DOSIFace *dos;
static BPTR output;

static void *allocate(uint32_t bytes)
{
    const struct TagItem tags[] = {
        {AVT_Type, MEMF_PRIVATE}, {AVT_Alignment, 4096}, {TAG_DONE, 0}
    };
    return exec->AllocVecTagList(exec, bytes, tags);
}

static void release(void *p)
{
    if (p) exec->FreeVec(exec, p);
}

static uint64_t ticks(void)
{
    uint32_t hi, lo, again;
    __asm__ volatile ("sync; isync" ::: "memory");
    do {
        __asm__ volatile ("mftbu %0; mftb %1; mftbu %2"
                          : "=&r"(hi), "=&r"(lo), "=&r"(again) :: "memory");
    } while (hi != again);
    __asm__ volatile ("isync" ::: "memory");
    return ((uint64_t)hi << 32) | lo;
}

static int write_line(const char *line, unsigned length)
{
    return dos->Write(dos, output, line, length) == (LONG)length;
}

/* The freestanding compiler may lower struct moves to libc calls. */
void *memcpy(void *dest, const void *src, size_t n)
{
    unsigned char *d = dest;
    const unsigned char *s = src;
    while (n--) *d++ = *s++;
    return dest;
}

void *memset(void *dest, int value, size_t n)
{
    unsigned char *d = dest;
    while (n--) *d++ = (unsigned char)value;
    return dest;
}
