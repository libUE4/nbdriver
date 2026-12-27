/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef NBDRIVER_LDR_FILTER_H
#define NBDRIVER_LDR_FILTER_H
#include "nbdriver_abi.h"
/* Shared pure decoder/validator, not tied to any process or application. */
static inline int nbd_ldr_filter_valid(const struct nbdriver_ldr_filter_rule *r)
{
    unsigned int i, j;
    if (!r || r->version != 1 || r->size != sizeof(*r) ||
        (r->instruction & 0xffc00000U) != 0xbd400000U ||
        ((r->instruction >> 5) & 31U) == 31U || r->predicate_reg >= 31 ||
        r->predicate_offset > 64 || (r->predicate_offset & 3) ||
        !r->value_count || r->value_count > NBDRIVER_LDR_FILTER_VALUES ||
        r->reserved[0] || r->reserved[1]) return 0;
    for (i = 0; i < r->value_count; ++i)
        for (j = 0; j < i; ++j) if (r->values[i] == r->values[j]) return 0;
    for (i = r->value_count; i < NBDRIVER_LDR_FILTER_VALUES; ++i)
        if (r->values[i]) return 0;
    return 1;
}
static inline unsigned int nbd_ldr_filter_rn(const struct nbdriver_ldr_filter_rule *r)
{ return (r->instruction >> 5) & 31U; }
static inline unsigned int nbd_ldr_filter_vt(const struct nbdriver_ldr_filter_rule *r)
{ return r->instruction & 31U; }
static inline unsigned int nbd_ldr_filter_offset(const struct nbdriver_ldr_filter_rule *r)
{ return ((r->instruction >> 10) & 4095U) * 4U; }
static inline int nbd_ldr_filter_matches(const struct nbdriver_ldr_filter_rule *r, nbdriver_u32 key)
{
    unsigned int i;
    for (i = 0; i < r->value_count; ++i) if (r->values[i] == key) return 1;
    return 0;
}
static inline int nbd_ldr_filter_address(nbdriver_u64 tagged_base, unsigned int offset,
    nbdriver_u64 *at)
{
    /* Tagged addresses fall back: do not bypass a possible user MTE tag fault. */
    const nbdriver_u64 base = tagged_base;
    if (base >> 56) return 0;
    if (!base || base > (~(nbdriver_u64)0) - offset - 4U) return 0;
    *at = base + offset;return 1;
}
#endif
