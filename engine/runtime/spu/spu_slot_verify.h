/* Resident code slot check on the dispatch path (see spu_resident_slot_stale
 * in spu_channels.c): the word at pc is compared with the slot module's own
 * byte image inline, and only a mismatch takes the out-of-line call that
 * decides (PS3_SPU_SLOT_VERIFY) and reports. */
#ifndef SPU_SLOT_VERIFY_H
#define SPU_SLOT_VERIFY_H
#include <stdint.h>
#include <string.h>
#include "spu_context.h"

extern uint8_t* vm_base;
extern int g_spu_slot_verify;   /* PS3_SPU_SLOT_VERIFY, default 1 */
int spu_resident_slot_stale(spu_context* ctx, unsigned slot, uint32_t pc);

/* Caller has checked pc - lsa < size for this slot. */
static inline int spu_slot_word_stale(spu_context* ctx, unsigned slot, uint32_t pc)
{
    if (!g_spu_slot_verify) return 0;
    const uint32_t at = pc & 0x3FFFCu;
    const uint32_t off = at - ctx->resident_code[slot].lsa;
    uint32_t have, want;
    memcpy(&have, ctx->ls + at, 4);
    memcpy(&want, vm_base + ctx->resident_code[slot].source_ea + off, 4);
    /* (Dead Souls) a relocatable job module: every job starts with the same CRT code (from
     * +0x100), so another job loaded at the same address passes the word test there and its
     * job-specific calls then land in the wrong module. Its first 16 bytes (its own entry
     * instructions) say which module is really at lsa. */
    if (ctx->resident_code[slot].reloc && have == want) {
        extern int spu_reloc_head_stale(spu_context* ctx, unsigned slot, uint32_t pc);
        const uint32_t l = ctx->resident_code[slot].lsa;
        /* the 16-byte line at pc too: a single word matches another copy's nops */
        const uint32_t a16 = at & ~15u;
        /* a job may reuse its first bytes as data once it runs (zeros there): then the line
         * at pc alone decides */
        static const uint8_t z16[16] = { 0 };
        if ((memcmp(ctx->ls + l, z16, 16) != 0 &&
             memcmp(ctx->ls + l, vm_base + ctx->resident_code[slot].source_ea, 16) != 0) ||
            (a16 >= l && a16 + 16 <= l + ctx->resident_code[slot].size &&
             memcmp(ctx->ls + a16, vm_base + ctx->resident_code[slot].source_ea + (a16 - l), 16) != 0))
            return spu_reloc_head_stale(ctx, slot, pc);
        return 0;
    }
    return have != want && spu_resident_slot_stale(ctx, slot, pc);
}
#endif
