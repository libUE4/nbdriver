/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef NBDRIVER_CONTEXT_TRANSITION_H
#define NBDRIVER_CONTEXT_TRANSITION_H
#include "nbdriver_abi.h"
#include "nbdriver_ldr_filter.h"

/* Pure validation shared by the kernel transaction and source-bound tests.
 * The extension is metadata, never an implicit target-memory write range. */
static inline int nbd_context_transition_valid(
    const struct nbdriver_context_transition *t,
    const struct nbdriver_context_request *r, nbdriver_u64 captured_pc)
{
    unsigned int i;
    const unsigned char *unused;
    nbdriver_u64 resumed_pc;
    if (!t || !r || t->version != 1 || t->size != sizeof(*t) ||
        (t->flags & ~NBDRIVER_HWBP_LDR_FILTER) || !t->instruction ||
        !t->address || (t->address & 3) || t->address >> 56 ||
        t->old_address != captured_pc ||
        r->operation != NBDRIVER_CONTEXT_REPLY ||
        !(r->flags & NBDRIVER_CONTEXT_APPLY) ||
        (r->flags & ~(NBDRIVER_CONTEXT_APPLY | NBDRIVER_CONTEXT_REARM)) ||
        r->memory_count || (r->gp_mask & ~((1ULL << 33) - 1))) return 0;
    resumed_pc = r->gp_mask & NBDRIVER_CONTEXT_PC ? r->regs.pc : captured_pc;
    /* Same-site rearm with no PC progress would immediately retrap forever. */
    if ((r->flags & NBDRIVER_CONTEXT_REARM) &&
        t->address == captured_pc && resumed_pc == captured_pc) return 0;
    if (t->flags & NBDRIVER_HWBP_LDR_FILTER)
        return nbd_ldr_filter_valid(&t->filter) &&
            t->filter.instruction == t->instruction;
    unused = (const unsigned char *)&t->filter;
    for (i = 0; i < sizeof(t->filter); ++i) if (unused[i]) return 0;
    return 1;
}
#endif
