/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef NBDRIVER_DRAW_INLINE_PLAN_H
#define NBDRIVER_DRAW_INLINE_PLAN_H
#ifdef __KERNEL__
#include <linux/types.h>
#include <linux/errno.h>
#else
#include <stdint.h>
#include <errno.h>
typedef uint32_t u32;
typedef uint64_t u64;
typedef int64_t s64;
#endif
static int nbdriver_draw_is_bti(u32 instruction)
{
    return instruction == 0xd503245f || instruction == 0xd503249f || instruction == 0xd50324df;
}
static int nbdriver_draw_relocatable_entry(u32 instruction)
{
    /* Match the inspected kernel's PAC prologue. No generic instruction guessing. */
    return instruction == 0xd503233f || instruction == 0xd503237f;
}
static int nbdriver_draw_branch(u64 from, u64 to, u32 *instruction)
{
    s64 delta = (s64)(to - from);
    if ((from | to) & 3)
    {
        return -EINVAL;
    }
    if (delta < -(1LL << 27) || delta >= (1LL << 27))
    {
        return -ERANGE;
    }
    *instruction = 0x14000000U | ((u32)(delta >> 2) & 0x03ffffffU);
    return 0;
}
#endif
