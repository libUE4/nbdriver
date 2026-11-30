/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef NBDRIVER_FP_SCALE_H
#define NBDRIVER_FP_SCALE_H
#include "nbdriver_abi.h"
/* Integer-only IEEE754 multiplication with the reference's truncation.
 * Accepted inputs are positive normals and the factor is in [1,16]. */
static inline nbdriver_u32 nbd_fp_mul(nbdriver_u32 a, nbdriver_u32 b)
{
    nbdriver_u64 product = (nbdriver_u64)((a & 0x7fffffU) | 0x800000U) *
        ((b & 0x7fffffU) | 0x800000U);
    int exponent = (int)(a >> 23) + (int)(b >> 23) - 127;
    if (product & (1ULL << 47)) { product >>= 24; ++exponent; }
    else product >>= 23;
    if (exponent >= 255) return 0x7f800000U;
    if (exponent <= 0) return 0;
    return ((nbdriver_u32)exponent << 23) | ((nbdriver_u32)product & 0x7fffffU);
}
static inline int nbd_fp_rule_valid(const struct nbdriver_fp_scale_rule *r)
{
    unsigned int i, j, a = r->instruction & 31U, b = (r->instruction >> 10) & 31U;
    /* LDP St,St2,[Xn,#positive signed offset], no writeback/SP base. */
    if (r->version != 1 || r->size != sizeof(*r) ||
        (r->instruction & 0xffc00000U) != 0x2d400000U ||
        ((r->instruction >> 5) & 31U) == 31 || a == b ||
        ((r->instruction >> 15) & 127U) > 16 ||
        r->tag_offset > 64 || (r->tag_offset & 3) ||
        r->factor < 0x3f800000U || r->factor > 0x41800000U ||
        r->tags[0] == r->tags[1]) return 0;
    for (i = 0; i < 2; ++i) {
        if (r->counts[i] < 2 || r->counts[i] > 3) return 0;
        for (j = 0; j < r->counts[i]; ++j)
            if (r->minimum[i][j] < 0x00800000U ||
                r->minimum[i][j] > r->maximum[i][j] ||
                r->maximum[i][j] >= 0x7d000000U) return 0;
    }
    return 1;
}
/* Callers serialize cache access. Full scan also finds entries after holes;
 * never evict a still-owned original when the bounded cache fills. */
static inline struct nbdriver_fp_cache_entry *nbd_fp_prepare(
    struct nbdriver_fp_cache_entry *cache, const struct nbdriver_fp_scale_rule *rule,
    nbdriver_u64 address, nbdriver_u64 tag_address, nbdriver_u32 tag,
    const nbdriver_u32 values[3])
{
    unsigned int i, j, count, start = (address >> 4) & 255U;
    struct nbdriver_fp_cache_entry *found = 0, *empty = 0;
    int same = 1, original = 1;
    for (j = 0; j < 2; ++j) if (tag == rule->tags[j]) break;
    if (j == 2) return 0;
    count = rule->counts[j];
    for (i = 0; i < NBDRIVER_FP_CACHE_SIZE; ++i) {
        struct nbdriver_fp_cache_entry *e = &cache[(start + i) & 255U];
        if (e->address == address) { found = e; break; }
        if (!e->address && !empty) empty = e;
    }
    if (!found) found = empty;
    if (!found) return 0;
    if (found->address != address || found->tag != tag || found->count != count ||
        found->tag_address != tag_address) same = original = 0;
    for (i = 0; i < count; ++i) {
        if (values[i] != found->applied[i]) same = 0;
        if (values[i] != found->original[i]) original = 0;
    }
    if (!same && !original) {
        for (i = 0; i < count; ++i) if (values[i] < rule->minimum[j][i] || values[i] > rule->maximum[j][i]) {
            if (found->address == address) found->address = 0;
            return 0;
        }
        found->address = address; found->tag_address = tag_address;
        found->tag = tag; found->count = count;
        for (i = 0; i < count; ++i) found->original[i] = values[i];
    }
    for (i = 0; i < count; ++i) found->applied[i] = nbd_fp_mul(found->original[i], rule->factor);
    return found;
}
#endif
