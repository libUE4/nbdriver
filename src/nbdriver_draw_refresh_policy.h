/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef NBDRIVER_DRAW_REFRESH_POLICY_H
#define NBDRIVER_DRAW_REFRESH_POLICY_H
#ifdef __KERNEL__
#include <linux/errno.h>
#include <linux/types.h>
#else
#include <errno.h>
#include <stdint.h>
typedef uint64_t u64;
#endif

static inline int nbdriver_draw_refresh_retryable(int result)
{
    return result == -EAGAIN || result == -EDEADLK || result == -EBUSY || result == -EHOSTDOWN ||
           result == -ENOSPC;
}

static inline u64 nbdriver_draw_refresh_delay(int result, unsigned int hz)
{
    if (result == -EHOSTDOWN || result == -ENOSPC)
    {
        return 250000000ULL;
    }
    return 1000000000ULL / hz;
}

static inline int nbdriver_draw_refresh_noop(int result)
{
    return result == -EALREADY || result == -ENODATA;
}
#endif
