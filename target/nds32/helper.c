/*
 * NDS32 exceptions, system registers and MMU
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "accel/tcg/cpu-loop.h"
#include "cpu.h"
#include "exec/helper-proto.h"
#include "exec/log.h"
#include "fpu/softfloat.h"
#include "hw/core/cpu.h"
#ifndef CONFIG_USER_ONLY
#include "system/address-spaces.h"
#include "system/memory.h"
#include "qemu/main-loop.h"
#endif

/* Exceptions */

void nds32_raise(CPUNDS32State *env, int vec, uint32_t itype,
                 uint32_t eva, bool eva_valid, uintptr_t retaddr)
{
    CPUState *cs = env_cpu(env);

    env->pending_itype = itype;
    env->pending_eva = eva;
    env->pending_eva_valid = eva_valid;
    cs->exception_index = EXCP_NDS32(vec);
    cpu_loop_exit_restore(cs, retaddr);
}

/* The PC of the faulting instruction is stored before the call. */
void HELPER(raise)(CPUNDS32State *env, uint32_t vec, uint32_t itype,
                  uint32_t eva)
{
    CPUState *cs = env_cpu(env);

    env->pending_itype = itype;
    env->pending_eva = eva;
    env->pending_eva_valid = false;
    cs->exception_index = EXCP_NDS32(vec);
    cpu_loop_exit(cs);
}

#ifndef CONFIG_USER_ONLY
void nds32_cpu_do_interrupt(CPUState *cs)
{
    CPUNDS32State *env = cpu_env(cs);
    uint32_t psw = env->sr[SR_PSW];
    unsigned intl = FIELD_EX32(psw, PSW, INTL);
    unsigned vec = cs->exception_index;
    uint32_t itype;
    unsigned esz;

    if (cs->exception_index == EXCP_IRQ) {
        uint32_t pend = env->irq_lines & env->sr[SR_INT_MASK2];

        vec = VEC_INTERRUPT + ctz32(pend);
        itype = 0;
    } else {
        itype = env->pending_itype;
    }
    itype = FIELD_DP32(itype, ITYPE, VECTOR, vec);

    qemu_log_mask(CPU_LOG_INT, "nds32: vector %u itype %08x pc %08x "
                  "eva %08x intl %u\n", vec, itype, env->pc,
                  env->pending_eva, intl);

    if (intl >= 1) {
        env->sr[SR_P_IPSW] = env->sr[SR_IPSW];
        env->sr[SR_P_IPC] = env->sr[SR_IPC];
        env->sr[SR_P_ITYPE] = env->sr[SR_ITYPE];
        env->sr[SR_P_EVA] = env->sr[SR_EVA];
        env->sr[SR_P_P0] = env->gpr[R_P0];
        env->sr[SR_P_P1] = env->gpr[R_P1];
    }
    env->sr[SR_IPSW] = psw;
    env->sr[SR_IPC] = env->pc;
    env->sr[SR_ITYPE] = itype;
    if (cs->exception_index != EXCP_IRQ && env->pending_eva_valid) {
        env->sr[SR_EVA] = env->pending_eva;
    }

    if (FIELD_EX32(psw, PSW, POM) == 0 &&
        (env->sr[SR_MISC_CTL] & MISC_CTL_SP_SHADOW_EN)) {
        env->sr[SR_SP_USR] = env->gpr[R_SP];
        env->gpr[R_SP] = env->sr[SR_SP_PRIV];
    }

    psw = FIELD_DP32(psw, PSW, GIE, 0);
    psw = FIELD_DP32(psw, PSW, INTL, MIN(intl + 1, 3));
    psw = FIELD_DP32(psw, PSW, POM, 1);
    psw = FIELD_DP32(psw, PSW, IT, 0);
    psw = FIELD_DP32(psw, PSW, DT, 0);
    env->sr[SR_PSW] = psw;

    env->lock_addr = -1;

    esz = 4 << (2 * ((env->sr[SR_IVB] >> 14) & 3));
    env->pc = (env->sr[SR_IVB] & 0xffff0000) + vec * esz;
    cs->exception_index = -1;
}

void HELPER(iret)(CPUNDS32State *env)
{
    uint32_t psw = env->sr[SR_PSW];
    uint32_t npsw = env->sr[SR_IPSW];

    env->pc = env->sr[SR_IPC];
    if (FIELD_EX32(psw, PSW, INTL) >= 2) {
        env->sr[SR_IPSW] = env->sr[SR_P_IPSW];
        env->sr[SR_IPC] = env->sr[SR_P_IPC];
        env->sr[SR_ITYPE] = env->sr[SR_P_ITYPE];
        env->sr[SR_EVA] = env->sr[SR_P_EVA];
        env->gpr[R_P0] = env->sr[SR_P_P0];
        env->gpr[R_P1] = env->sr[SR_P_P1];
    }
    if (FIELD_EX32(psw, PSW, POM) != 0 && FIELD_EX32(npsw, PSW, POM) == 0 &&
        (env->sr[SR_MISC_CTL] & MISC_CTL_SP_SHADOW_EN)) {
        env->sr[SR_SP_PRIV] = env->gpr[R_SP];
        env->gpr[R_SP] = env->sr[SR_SP_USR];
    }
    env->sr[SR_PSW] = npsw;
    env->lock_addr = -1;
    nds32_update_irq(env);
}

void nds32_update_irq(CPUNDS32State *env)
{
    CPUState *cs = env_cpu(env);

    BQL_LOCK_GUARD();
    if (env->irq_lines & env->sr[SR_INT_MASK2]) {
        cpu_interrupt(cs, CPU_INTERRUPT_HARD);
    } else {
        cpu_reset_interrupt(cs, CPU_INTERRUPT_HARD);
    }
}

void HELPER(standby)(CPUNDS32State *env)
{
    CPUState *cs = env_cpu(env);

    cs->halted = 1;
    cs->exception_index = EXCP_HLT;
    cpu_loop_exit(cs);
}

#else /* CONFIG_USER_ONLY */

/* Privileged; translate.c raises before these are reached. */
void HELPER(iret)(CPUNDS32State *env)
{
    g_assert_not_reached();
}

void HELPER(standby)(CPUNDS32State *env)
{
    g_assert_not_reached();
}

void HELPER(tlbop)(CPUNDS32State *env, uint32_t ra, uint32_t op)
{
    g_assert_not_reached();
}

uint32_t HELPER(tlbop_probe)(CPUNDS32State *env, uint32_t ra)
{
    g_assert_not_reached();
}

void nds32_update_irq(CPUNDS32State *env)
{
}
#endif /* CONFIG_USER_ONLY */

/* Division: the result is quotient | remainder << 32. */

static void div_by_zero(CPUNDS32State *env, uintptr_t ra)
{
    if (env->sr[SR_INT_MASK] & INT_MASK_IDIVZE) {
        nds32_raise(env, VEC_GENERAL, ETYPE_ARITH, 0, false, ra);
    }
}

uint64_t HELPER(divsr)(CPUNDS32State *env, int32_t a, int32_t b)
{
    if (b == 0) {
        div_by_zero(env, GETPC());
        return 0;
    }
    if (a == INT32_MIN && b == -1) {
        return (uint32_t)INT32_MIN;
    }
    return (uint32_t)(a / b) | ((uint64_t)(uint32_t)(a % b) << 32);
}

uint64_t HELPER(divr)(CPUNDS32State *env, uint32_t a, uint32_t b)
{
    if (b == 0) {
        div_by_zero(env, GETPC());
        return 0;
    }
    return (a / b) | ((uint64_t)(a % b) << 32);
}

/* System registers */

/* BSE/BSP return the packed (new_rb << 32) | result pair. */
uint64_t HELPER(bitstream)(CPUNDS32State *env, uint32_t ra, uint32_t rb,
                           uint32_t rt, uint32_t pack)
{
    unsigned int n = rb & 0x1f, m = (rb >> 8) & 0x1f;
    unsigned int sum = n + m;
    bool underflow = (rb >> 30) & 1;
    uint32_t result = rt, next_rb = rb, mask, field;

    if (sum < 32) {
        unsigned int count = m + 1;
        unsigned int shift = 31 - n - count;
        unsigned int consumed = n + count;

        mask = count == 32 ? 0xffffffffu : (1u << count) - 1;
        if (pack) {
            field = (ra & mask) << shift;
            result = (rt & ~(mask << shift)) | field;
        } else {
            field = (ra >> shift) & mask;
            result = underflow ? (rt & ~mask) | field : field;
        }
        if (consumed >= 32) {
            next_rb = (rb & ~0x3fu) | 0x20u | (1u << 31);
        } else {
            next_rb = (rb & ~0x1fu) | consumed;
        }
    } else {
        unsigned int avail = 32 - n;

        mask = avail == 32 ? 0xffffffffu : (1u << avail) - 1;
        if (pack) {
            field = (ra & mask) << n;
            result = (rt & ~(mask << n)) | field;
        } else {
            field = (ra & mask) << m;
            result = underflow ? (rt & ~(mask << m)) | field : field;
        }
        next_rb = (rb | (1u << 31) | (1u << 30)) & ~0x3fu;
        next_rb |= 0x20u;
        next_rb = (next_rb & ~(0x1fu << 8)) | ((sum - 32) << 8);
        next_rb = (next_rb & ~(0x1fu << 16)) | (m << 16);
    }
    return ((uint64_t)next_rb << 32) | result;
}

uint32_t HELPER(mfsr)(CPUNDS32State *env, uint32_t idx)
{
    switch (idx) {
    case SR_INT_PEND2:
        return env->irq_lines;
    default:
        return env->sr[idx & (NUM_SR - 1)];
    }
}

void HELPER(mtsr)(CPUNDS32State *env, uint32_t idx, uint32_t val)
{
    CPUState *cs = env_cpu(env);

    idx &= NUM_SR - 1;
    switch (idx) {
    case SR_CPU_VER:
    case SR_CORE_ID:
    case SR_ICM_CFG:
    case SR_DCM_CFG:
    case SR_MMU_CFG:
    case SR_MSC_CFG:
    case SR_MSC_CFG2:
    case SR_FUCOP_EXIST:
    case SR_INT_PEND2:
        return;
    case SR_IVB:
        /*
         * Bits 31..1 are writable: Linux sets IVBASE (31..16) and ESZ
         * (15..14), which selects the exception vector spacing.  Keeping
         * ESZ from the old value would leave every kernel vector at the
         * 4-byte default instead of the 16-byte spacing Linux programs.
         */
        env->sr[idx] = (val & 0xfffffffeu) | (env->sr[idx] & 1u);
        return;
    case SR_PSW:
        env->sr[idx] = val;
        nds32_update_irq(env);
        return;
    case SR_INT_MASK2:
        env->sr[idx] = val;
        nds32_update_irq(env);
        return;
    case SR_TLB_MISC:
        if (FIELD_EX32(val ^ env->sr[idx], TLB_MISC, CID)) {
            tlb_flush(cs);
        }
        env->sr[idx] = val;
        return;
    case SR_L1_PPTB:
    case SR_MMU_CTL:
        if (val != env->sr[idx]) {
            tlb_flush(cs);
        }
        env->sr[idx] = val;
        return;
    default:
        env->sr[idx] = val;
        return;
    }
}

#ifndef CONFIG_USER_ONLY
/* TLB */

static inline unsigned tlb_set_of(uint32_t vpn)
{
    return vpn & (TLB_SETS - 1);
}

static inline uint16_t cur_cid(CPUNDS32State *env)
{
    return FIELD_EX32(env->sr[SR_TLB_MISC], TLB_MISC, CID);
}

static bool tlb_match(NDS32TLBEntry *e, uint32_t vpn, uint16_t cid)
{
    unsigned sh = e->shift - TARGET_PAGE_BITS;

    return e->valid && (e->vpn >> sh) == (vpn >> sh) &&
           ((e->data & PTE_G) || e->cid == cid);
}

static NDS32TLBEntry *tlb_lookup(CPUNDS32State *env, uint32_t vpn)
{
    NDS32TLBEntry *set = env->tlb[tlb_set_of(vpn)];
    uint16_t cid = cur_cid(env);

    for (int w = 0; w < TLB_WAYS; w++) {
        if (tlb_match(&set[w], vpn, cid)) {
            return &set[w];
        }
    }
    for (int i = 0; i < TLB_BIG; i++) {
        if (tlb_match(&env->tlb_big[i], vpn, cid)) {
            return &env->tlb_big[i];
        }
    }
    return NULL;
}

/* TLB_MISC.ACC_PSZ: 4K, 8K, 16K, 64K, 256K, 1M, 4M, 16M, 64M, 256M */
static unsigned acc_psz_shift(CPUNDS32State *env)
{
    static const uint8_t shift[16] = {
        12, 13, 14, 16, 18, 20, 22, 24, 26, 28, 12, 12, 12, 12, 12, 12
    };

    return shift[FIELD_EX32(env->sr[SR_TLB_MISC], TLB_MISC, ACC_PSZ)];
}

/* Physical address of the 4 KB page holding va, for a matching entry. */
static uint32_t tlb_entry_pa(NDS32TLBEntry *e, uint32_t va)
{
    uint32_t off = (1u << e->shift) - 1;

    return ((e->data & ~off) | (va & off)) & TARGET_PAGE_MASK;
}

static void tlb_write(CPUNDS32State *env, NDS32TLBEntry *e, uint32_t data,
                      bool lock)
{
    CPUState *cs = env_cpu(env);

    if (e->valid) {
        tlb_flush_page(cs, e->vpn << TARGET_PAGE_BITS);
    }
    e->vpn = env->sr[SR_TLB_VPN] >> TARGET_PAGE_BITS;
    e->data = data;
    e->cid = cur_cid(env);
    e->shift = TARGET_PAGE_BITS;
    e->valid = true;
    e->locked = lock;
    tlb_flush_page(cs, e->vpn << TARGET_PAGE_BITS);
}

static void tlb_big_write(CPUNDS32State *env, uint32_t data, bool lock,
                          unsigned shift)
{
    uint32_t vpn = env->sr[SR_TLB_VPN] >> TARGET_PAGE_BITS;
    NDS32TLBEntry *e = NULL;

    for (int i = 0; i < TLB_BIG && !e; i++) {
        NDS32TLBEntry *c = &env->tlb_big[i];
        if (c->valid && c->shift == shift &&
            (c->vpn >> (shift - TARGET_PAGE_BITS)) ==
            (vpn >> (shift - TARGET_PAGE_BITS))) {
            e = c;
        }
    }
    for (int i = 0; i < TLB_BIG && !e; i++) {
        if (!env->tlb_big[i].valid) {
            e = &env->tlb_big[i];
        }
    }
    for (int i = 0; i < TLB_BIG && !e; i++) {
        NDS32TLBEntry *c = &env->tlb_big[(env->tlb_big_rr + i) % TLB_BIG];
        if (!c->locked) {
            e = c;
        }
    }
    env->tlb_big_rr++;
    if (!e) {
        return;
    }
    e->vpn = vpn;
    e->data = data;
    e->cid = cur_cid(env);
    e->shift = shift;
    e->valid = true;
    e->locked = lock;
    /* qemu's TLB holds 4 KB pieces of it; drop them all. */
    tlb_flush(env_cpu(env));
}

static void tlb_random_write(CPUNDS32State *env, uint32_t data, bool lock)
{
    uint32_t vpn = env->sr[SR_TLB_VPN] >> TARGET_PAGE_BITS;
    unsigned shift = acc_psz_shift(env);
    NDS32TLBEntry *set = env->tlb[tlb_set_of(vpn)];
    NDS32TLBEntry *e;

    if (shift > TARGET_PAGE_BITS) {
        tlb_big_write(env, data, lock, shift);
        return;
    }
    e = tlb_lookup(env, vpn);
    if (e && (e < set || e >= set + TLB_WAYS)) {
        e = NULL;
    }
    if (!e) {
        for (int w = 0; w < TLB_WAYS; w++) {
            if (!set[w].valid) {
                e = &set[w];
                break;
            }
        }
    }
    if (!e) {
        for (int i = 0; i < TLB_WAYS; i++) {
            NDS32TLBEntry *c = &set[(env->tlb_rr + i) % TLB_WAYS];
            if (!c->locked) {
                e = c;
                break;
            }
        }
        env->tlb_rr++;
    }
    if (!e) {
        /* All ways locked: nothing to replace. */
        return;
    }
    tlb_write(env, e, data, lock);
}

void nds32_tlb_flush_all(CPUNDS32State *env)
{
    for (int s = 0; s < TLB_SETS; s++) {
        for (int w = 0; w < TLB_WAYS; w++) {
            if (!env->tlb[s][w].locked) {
                env->tlb[s][w].valid = false;
            }
        }
    }
    for (int i = 0; i < TLB_BIG; i++) {
        if (!env->tlb_big[i].locked) {
            env->tlb_big[i].valid = false;
        }
    }
    tlb_flush(env_cpu(env));
}

void HELPER(tlbop)(CPUNDS32State *env, uint32_t ra, uint32_t op)
{
    CPUState *cs = env_cpu(env);
    uint32_t vpn = ra >> TARGET_PAGE_BITS;
    NDS32TLBEntry *e;

    switch (op) {
    case 0: /* TargetRead: Ra = way << 9 | set */
        e = &env->tlb[ra & (TLB_SETS - 1)][(ra >> 9) & (TLB_WAYS - 1)];
        env->sr[SR_TLB_VPN] = e->vpn << TARGET_PAGE_BITS;
        env->sr[SR_TLB_DATA] = e->valid ? e->data : 0;
        env->sr[SR_TLB_MISC] = FIELD_DP32(env->sr[SR_TLB_MISC], TLB_MISC,
                                          CID, e->cid);
        break;
    case 1: /* TargetWrite */
        e = &env->tlb[ra & (TLB_SETS - 1)][(ra >> 9) & (TLB_WAYS - 1)];
        tlb_write(env, e, env->sr[SR_TLB_DATA], false);
        break;
    case 2: /* RWrite: Ra holds the PTE, TLB_VPN the address */
        tlb_random_write(env, ra, false);
        break;
    case 3: /* RWriteLock */
        tlb_random_write(env, ra, true);
        break;
    case 4: /* Unlock */
        for (int w = 0; w < TLB_WAYS; w++) {
            e = &env->tlb[tlb_set_of(vpn)][w];
            if (e->valid && e->vpn == vpn) {
                e->locked = false;
            }
        }
        for (int i = 0; i < TLB_BIG; i++) {
            e = &env->tlb_big[i];
            if (e->valid && (e->vpn >> (e->shift - TARGET_PAGE_BITS)) ==
                (vpn >> (e->shift - TARGET_PAGE_BITS))) {
                e->locked = false;
            }
        }
        break;
    case 6: /* Invalidate */
        for (int w = 0; w < TLB_WAYS; w++) {
            e = &env->tlb[tlb_set_of(vpn)][w];
            if (e->valid && e->vpn == vpn) {
                e->valid = false;
                e->locked = false;
            }
        }
        for (int i = 0; i < TLB_BIG; i++) {
            e = &env->tlb_big[i];
            if (e->valid && (e->vpn >> (e->shift - TARGET_PAGE_BITS)) ==
                (vpn >> (e->shift - TARGET_PAGE_BITS))) {
                e->valid = false;
                e->locked = false;
                tlb_flush(cs);
            }
        }
        tlb_flush_page(cs, vpn << TARGET_PAGE_BITS);
        break;
    case 7: /* FlushAll */
        nds32_tlb_flush_all(env);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "nds32: tlbop %u\n", op);
        break;
    }
}

uint32_t HELPER(tlbop_probe)(CPUNDS32State *env, uint32_t ra)
{
    uint32_t vpn = ra >> TARGET_PAGE_BITS;
    NDS32TLBEntry *set = env->tlb[tlb_set_of(vpn)];
    NDS32TLBEntry *e = tlb_lookup(env, vpn);

    if (!e) {
        return 0;
    }
    if (e < set || e >= set + TLB_WAYS) {
        /* Hit in a large-page entry: no set/way to report. */
        return 1u << 31;
    }
    return (1u << 31) | ((e - set) << 9) | tlb_set_of(vpn);
}

/* Address translation */

static hwaddr ntm_map(CPUNDS32State *env, uint32_t va)
{
    unsigned part = va >> 30;
    unsigned to = (env->sr[SR_MMU_CTL] >> (11 + 2 * part)) & 3;

    return ((hwaddr)to << 30) | (va & 0x3fffffff);
}

enum {
    XL_OK,
    XL_NONLEAF_NP,      /* PTE not present, ETYPE 0 */
    XL_LEAF_NP,         /* PTE not present, ETYPE 1 */
};

static int get_pte(CPUNDS32State *env, uint32_t va, uint32_t *pte,
                   uint32_t *pa)
{
    CPUState *cs = env_cpu(env);
    NDS32TLBEntry *e = tlb_lookup(env, va >> TARGET_PAGE_BITS);
    uint32_t l1, l1a, l2a;

    if (e) {
        *pte = e->data;
        *pa = tlb_entry_pa(e, va);
        return (e->data & PTE_V) ? XL_OK : XL_LEAF_NP;
    }

    l1a = (env->sr[SR_L1_PPTB] & 0xfffff000) | ((va >> 22) << 2);
    l1 = address_space_ldl_le(cs->as, l1a, MEMTXATTRS_UNSPECIFIED, NULL);
    if (l1 & 1) {
        return XL_NONLEAF_NP;
    }
    l2a = (l1 & 0xfffff000) | (((va >> 12) & 0x3ff) << 2);
    *pte = address_space_ldl_le(cs->as, l2a, MEMTXATTRS_UNSPECIFIED, NULL);
    *pa = *pte & TARGET_PAGE_MASK;
    return (*pte & PTE_V) ? XL_OK : XL_LEAF_NP;
}

static int pte_prot(uint32_t pte, bool user)
{
    unsigned m = (pte & PTE_M_MASK) >> PTE_M_SHIFT;
    bool r, w, x;

    if (user) {
        r = m >= 1 && m <= 3;
        w = m == 3;
        x = (pte & PTE_X) && m <= 3;
    } else {
        r = m != 4 && m != 6;
        w = m == 0 || m == 2 || m == 3 || m == 7;
        x = pte & PTE_X;
    }
    return (r ? PAGE_READ : 0) | (w ? PAGE_WRITE : 0) | (x ? PAGE_EXEC : 0);
}

hwaddr nds32_cpu_get_phys_page_debug(CPUState *cs, vaddr addr)
{
    CPUNDS32State *env = cpu_env(cs);
    uint32_t pte, pa;

    if (!FIELD_EX32(env->sr[SR_PSW], PSW, DT)) {
        return ntm_map(env, addr);
    }
    if (get_pte(env, addr, &pte, &pa) != XL_OK) {
        return -1;
    }
    return pa | (addr & ~TARGET_PAGE_MASK);
}

bool nds32_cpu_tlb_fill(CPUState *cs, vaddr address, int size,
                        MMUAccessType access_type, int mmu_idx,
                        bool probe, uintptr_t retaddr)
{
    CPUNDS32State *env = cpu_env(cs);
    uint32_t va = address;
    uint32_t itype = access_type == MMU_INST_FETCH ? R_ITYPE_INST_MASK : 0;
    uint32_t pte, pa;
    int prot, r;

    if (!(mmu_idx & MMU_IDX_XLATE)) {
        tlb_set_page(cs, va & TARGET_PAGE_MASK,
                     ntm_map(env, va) & TARGET_PAGE_MASK,
                     PAGE_RWX, mmu_idx, TARGET_PAGE_SIZE);
        return true;
    }

    r = get_pte(env, va, &pte, &pa);
    if (r != XL_OK) {
        if (probe) {
            return false;
        }
        nds32_raise(env, VEC_PTE_NOT_PRESENT,
                    itype | (r == XL_LEAF_NP ? 1 : 0), va, true, retaddr);
    }

    prot = pte_prot(pte, mmu_idx & MMU_IDX_USER);
    switch (access_type) {
    case MMU_DATA_LOAD:
        if (!(prot & PAGE_READ)) {
            itype |= TLBMISC_RD_PROT;
            goto fault;
        }
        break;
    case MMU_DATA_STORE:
        if (!(prot & PAGE_WRITE)) {
            itype |= TLBMISC_WRT_PROT;
            goto fault;
        }
        if (!(pte & PTE_D)) {
            itype |= TLBMISC_PAGE_MODIFY;
            goto fault;
        }
        break;
    case MMU_INST_FETCH:
        if (!(prot & PAGE_EXEC)) {
            itype |= TLBMISC_NOEXEC;
            goto fault;
        }
        break;
    }
    if (!(pte & PTE_D)) {
        prot &= ~PAGE_WRITE;
    }
    tlb_set_page(cs, va & TARGET_PAGE_MASK, pa, prot, mmu_idx,
                 TARGET_PAGE_SIZE);
    return true;

fault:
    if (probe) {
        return false;
    }
    nds32_raise(env, VEC_TLB_MISC, itype, va, true, retaddr);
}

void nds32_cpu_do_unaligned_access(CPUState *cs, vaddr addr,
                                   MMUAccessType access_type,
                                   int mmu_idx, uintptr_t retaddr)
{
    CPUNDS32State *env = cpu_env(cs);
    uint32_t itype = ETYPE_ALIGN;

    if (access_type == MMU_INST_FETCH) {
        itype |= R_ITYPE_INST_MASK;
    }
    nds32_raise(env, VEC_GENERAL, itype, addr, true, retaddr);
}
#endif /* !CONFIG_USER_ONLY */

/* FPU helpers.  Single registers are fpr[n]; fdN is fpr[2N + 1]:fpr[2N]. */

static uint64_t read_fd(CPUNDS32State *env, unsigned int n)
{
    return ((uint64_t)env->fpr[2 * n] << 32) | env->fpr[2 * n + 1];
}

static void write_fd(CPUNDS32State *env, unsigned int n, uint64_t v)
{
    env->fpr[2 * n] = v >> 32;
    env->fpr[2 * n + 1] = v;
}

/*
 * The fused forms take the addend whenever it is a NaN, even against a
 * signaling multiplicand, and otherwise the signaling multiplicand before the
 * quiet one. No softfloat 3-operand rule orders them that way, so pick the
 * result here and leave the arithmetic to float*_muladd. Measured on the
 * Andes simulator for both widths; a propagated NaN is not negated by the
 * nmadd and nmsub forms.
 */
static bool muladd_nan_s(float32 a, float32 b, float32 c, float32 *res,
                         float_status *status)
{
    float32 sel;

    if (!float32_is_any_nan(a) && !float32_is_any_nan(b) &&
        !float32_is_any_nan(c)) {
        return false;
    }
    if (float32_is_signaling_nan(a, status) ||
        float32_is_signaling_nan(b, status) ||
        float32_is_signaling_nan(c, status) ||
        (float32_is_infinity(a) && float32_is_zero(b)) ||
        (float32_is_zero(a) && float32_is_infinity(b))) {
        float_raise(float_flag_invalid, status);
    }
    if (float32_is_any_nan(c)) {
        sel = c;
    } else if (float32_is_signaling_nan(a, status)) {
        sel = a;
    } else if (float32_is_signaling_nan(b, status)) {
        sel = b;
    } else if (float32_is_any_nan(a)) {
        sel = a;
    } else {
        sel = b;
    }
    *res = float32_is_signaling_nan(sel, status)
           ? float32_silence_nan(sel, status) : sel;
    return true;
}

static float32 muladd_s(float32 a, float32 b, float32 c, unsigned int op,
                        float_status *status)
{
    float32 nan;

    if (muladd_nan_s(a, b, c, &nan, status)) {
        return nan;
    }
    switch (op) {
    case FPU_SP_MADD:
        return float32_muladd(a, b, c, 0, status);
    case FPU_SP_MSUB:
        return float32_muladd(a, b, c, float_muladd_negate_product, status);
    case FPU_SP_NMADD:
        return float32_muladd(a, b, c, float_muladd_negate_result, status);
    case FPU_SP_NMSUB:
        return float32_muladd(a, b, c,
                              float_muladd_negate_result |
                              float_muladd_negate_product, status);
    default:
        return 0;
    }
}

/* The double forms select a NaN the same way; see muladd_nan_s. */
static bool muladd_nan_d(float64 a, float64 b, float64 c, float64 *res,
                         float_status *status)
{
    float64 sel;

    if (!float64_is_any_nan(a) && !float64_is_any_nan(b) &&
        !float64_is_any_nan(c)) {
        return false;
    }
    if (float64_is_signaling_nan(a, status) ||
        float64_is_signaling_nan(b, status) ||
        float64_is_signaling_nan(c, status) ||
        (float64_is_infinity(a) && float64_is_zero(b)) ||
        (float64_is_zero(a) && float64_is_infinity(b))) {
        float_raise(float_flag_invalid, status);
    }
    if (float64_is_any_nan(c)) {
        sel = c;
    } else if (float64_is_signaling_nan(a, status)) {
        sel = a;
    } else if (float64_is_signaling_nan(b, status)) {
        sel = b;
    } else if (float64_is_any_nan(a)) {
        sel = a;
    } else {
        sel = b;
    }
    *res = float64_is_signaling_nan(sel, status)
           ? float64_silence_nan(sel, status) : sel;
    return true;
}

static float64 muladd_d(float64 a, float64 b, float64 c, unsigned int op,
                        float_status *status)
{
    float64 nan;

    if (muladd_nan_d(a, b, c, &nan, status)) {
        return nan;
    }
    switch (op) {
    case FPU_SP_MADD:
        return float64_muladd(a, b, c, 0, status);
    case FPU_SP_MSUB:
        return float64_muladd(a, b, c, float_muladd_negate_product, status);
    case FPU_SP_NMADD:
        return float64_muladd(a, b, c, float_muladd_negate_result, status);
    case FPU_SP_NMSUB:
        return float64_muladd(a, b, c,
                              float_muladd_negate_result |
                              float_muladd_negate_product, status);
    default:
        return 0;
    }
}

void HELPER(fpu_sp3)(CPUNDS32State *env, uint32_t op, uint32_t rt,
                     uint32_t ra, uint32_t rb)
{
    float32 a = env->fpr[ra], b = env->fpr[rb], d = env->fpr[rt], r = 0;

    switch (op) {
    case FPU_SP_ADD:
        r = float32_add(a, b, &env->fp_status);
        break;
    case FPU_SP_SUB:
        r = float32_sub(a, b, &env->fp_status);
        break;
    case FPU_SP_MUL:
        r = float32_mul(a, b, &env->fp_status);
        break;
    case FPU_SP_DIV:
        r = float32_div(a, b, &env->fp_status);
        break;
    case FPU_SP_MADD:
    case FPU_SP_MSUB:
    case FPU_SP_NMADD:
    case FPU_SP_NMSUB:
        r = muladd_s(a, b, d, op, &env->fp_status);
        break;
    case FPU_SP_CPYNS:
        r = (a & 0x7fffffff) | (float32_is_neg(b) ? 0 : 0x80000000u);
        break;
    case FPU_SP_CPYS:
        r = (a & 0x7fffffff) | (float32_is_neg(b) ? 0x80000000u : 0);
        break;
    case FPU_SP_CMOVNS:
    case FPU_SP_CMOVZS:
        /*
         * The condition is the raw word of a single-precision register, so
         * -0.0 counts as non-zero, and a move that does not happen leaves the
         * destination alone rather than clearing it.
         */
        if ((b != 0) == (op == FPU_SP_CMOVNS)) {
            env->fpr[rt] = a;
        }
        return;
    default:
        return;
    }
    env->fpr[rt] = r;
}

void HELPER(fpu_dp3)(CPUNDS32State *env, uint32_t op, uint32_t rt,
                     uint32_t ra, uint32_t rb)
{
    float64 a = read_fd(env, ra), d = read_fd(env, rt), r = 0;
    /* FCMOVND/FCMOVZD test a single-precision condition register. */
    float64 b = (op == FPU_SP_CMOVNS || op == FPU_SP_CMOVZS) ?
                env->fpr[rb] : read_fd(env, rb);

    switch (op) {
    case FPU_SP_ADD:
        r = float64_add(a, b, &env->fp_status);
        break;
    case FPU_SP_SUB:
        r = float64_sub(a, b, &env->fp_status);
        break;
    case FPU_SP_MUL:
        r = float64_mul(a, b, &env->fp_status);
        break;
    case FPU_SP_DIV:
        r = float64_div(a, b, &env->fp_status);
        break;
    case FPU_SP_MADD:
    case FPU_SP_MSUB:
    case FPU_SP_NMADD:
    case FPU_SP_NMSUB:
        r = muladd_d(a, b, d, op, &env->fp_status);
        break;
    case FPU_SP_CPYNS:
        r = (a & 0x7fffffffffffffffULL) |
            (float64_is_neg(b) ? 0 : 0x8000000000000000ULL);
        break;
    case FPU_SP_CPYS:
        r = (a & 0x7fffffffffffffffULL) |
            (float64_is_neg(b) ? 0x8000000000000000ULL : 0);
        break;
    case FPU_SP_CMOVNS:
    case FPU_SP_CMOVZS:
        if ((b != 0) == (op == FPU_SP_CMOVNS)) {
            write_fd(env, rt, a);
        }
        return;
    default:
        return;
    }
    write_fd(env, rt, r);
}

/*
 * A NaN converts to the most negative integer, and to zero for the unsigned
 * forms, where softfloat saturates towards the maximum instead.  A NaN into a
 * square root gives the default NaN rather than the operand.  Both measured on
 * the Andes simulator with quiet and signaling NaNs of either sign.
 */
static uint32_t nan_to_int32(bool is_nan, bool is_signed, uint32_t saturated)
{
    if (!is_nan) {
        return saturated;
    }
    return is_signed ? 0x80000000u : 0;
}

void HELPER(fpu_sp2)(CPUNDS32State *env, uint32_t op, uint32_t rt,
                     uint32_t ra, uint32_t sel)
{
    float32 a = env->fpr[ra];
    bool nan = float32_is_any_nan(a);
    uint32_t r = 0;

    if (op != FPU_SP_F2OP) {
        return;
    }
    switch (sel) {
    case FPU_F2OP_FS2D:
        write_fd(env, rt, float32_to_float64(a, &env->fp_status));
        return;
    case FPU_F2OP_SQRT:
        r = float32_sqrt(a, &env->fp_status);
        if (nan) {
            r = float32_default_nan(&env->fp_status);
        }
        break;
    case FPU_F2OP_ABS:
        r = float32_abs(a);
        break;
    /* fui2s and fsi2s convert the integer held in the source register. */
    case FPU_F2OP_UI2F:
        r = uint32_to_float32(a, &env->fp_status);
        break;
    case FPU_F2OP_I2F:
        r = int32_to_float32((int32_t)a, &env->fp_status);
        break;
    case FPU_F2OP_FS2UI:
        r = nan_to_int32(nan, false, float32_to_uint32(a, &env->fp_status));
        break;
    case FPU_F2OP_FS2UI_Z:
        r = nan_to_int32(nan, false,
                         float32_to_uint32_round_to_zero(a, &env->fp_status));
        break;
    case FPU_F2OP_FS2SI:
        r = nan_to_int32(nan, true, float32_to_int32(a, &env->fp_status));
        break;
    case FPU_F2OP_FS2SI_Z:
        r = nan_to_int32(nan, true,
                         float32_to_int32_round_to_zero(a, &env->fp_status));
        break;
    default:
        return;
    }
    env->fpr[rt] = r;
}

void HELPER(fpu_dp2)(CPUNDS32State *env, uint32_t op, uint32_t rt,
                     uint32_t ra, uint32_t sel)
{
    float64 a = read_fd(env, ra);
    bool nan = float64_is_any_nan(a);
    uint32_t r = 0;

    if (op != FPU_SP_F2OP) {
        return;
    }
    switch (sel) {
    case FPU_F2OP_FS2D:
        env->fpr[rt] = float64_to_float32(a, &env->fp_status);
        return;
    case FPU_F2OP_SQRT:
        {
            float64 root = float64_sqrt(a, &env->fp_status);

            write_fd(env, rt, nan ? float64_default_nan(&env->fp_status)
                                  : root);
        }
        return;
    case FPU_F2OP_ABS:
        write_fd(env, rt, float64_abs(a));
        return;
    /* fui2d and fsi2d convert the integer in a single-precision register. */
    case FPU_F2OP_UI2F:
        write_fd(env, rt, uint32_to_float64(env->fpr[ra], &env->fp_status));
        return;
    case FPU_F2OP_I2F:
        write_fd(env, rt, int32_to_float64((int32_t)env->fpr[ra],
                                           &env->fp_status));
        return;
    case FPU_F2OP_FS2UI:
        r = nan_to_int32(nan, false, float64_to_uint32(a, &env->fp_status));
        break;
    case FPU_F2OP_FS2UI_Z:
        r = nan_to_int32(nan, false,
                         float64_to_uint32_round_to_zero(a, &env->fp_status));
        break;
    case FPU_F2OP_FS2SI:
        r = nan_to_int32(nan, true, float64_to_int32(a, &env->fp_status));
        break;
    case FPU_F2OP_FS2SI_Z:
        r = nan_to_int32(nan, true,
                         float64_to_int32_round_to_zero(a, &env->fp_status));
        break;
    default:
        return;
    }
    env->fpr[rt] = r;
}

void HELPER(fpu_cmp_s)(CPUNDS32State *env, uint32_t op, uint32_t rt,
                       uint32_t ra, uint32_t rb)
{
    float32 a = env->fpr[ra], b = env->fpr[rb];
    bool result;

    switch (op & ~1u) {
    case FPU_CMP_EQ:
        result = float32_eq_quiet(a, b, &env->fp_status);
        break;
    case FPU_CMP_LT:
        result = float32_lt_quiet(a, b, &env->fp_status);
        break;
    case FPU_CMP_LE:
        result = float32_le_quiet(a, b, &env->fp_status);
        break;
    case FPU_CMP_UN:
        result = float32_unordered_quiet(a, b, &env->fp_status);
        break;
    default:
        return;
    }
    env->fpr[rt] = result;
}

void HELPER(fpu_cmp_d)(CPUNDS32State *env, uint32_t op, uint32_t rt,
                       uint32_t ra, uint32_t rb)
{
    float64 a = read_fd(env, ra), b = read_fd(env, rb);
    bool result;

    switch (op & ~1u) {
    case FPU_CMP_EQ:
        result = float64_eq_quiet(a, b, &env->fp_status);
        break;
    case FPU_CMP_LT:
        result = float64_lt_quiet(a, b, &env->fp_status);
        break;
    case FPU_CMP_LE:
        result = float64_le_quiet(a, b, &env->fp_status);
        break;
    case FPU_CMP_UN:
        result = float64_unordered_quiet(a, b, &env->fp_status);
        break;
    default:
        return;
    }
    env->fpr[rt] = result;
}

uint32_t HELPER(fpu_mf)(CPUNDS32State *env, uint32_t op, uint32_t reg)
{
    switch (op) {
    case FPU_MOVE_SR:
        return env->fpr[reg];
    case FPU_MOVE_XR:
        return reg ? env->fcsr : 0x1f;
    default:
        return 0;
    }
}

/*
 * fmfdr and fmtdr move a whole double one word at a time, so that the caller
 * can pair the words with the general registers in the order the current byte
 * order asks for.  Word 0 of a double register is its high word.
 */
uint32_t HELPER(fpu_mf_word)(CPUNDS32State *env, uint32_t reg, uint32_t high)
{
    return env->fpr[2 * reg + (high ? 0 : 1)];
}

void HELPER(fpu_mt_word)(CPUNDS32State *env, uint32_t val, uint32_t reg,
                         uint32_t high)
{
    env->fpr[2 * reg + (high ? 0 : 1)] = val;
}

void HELPER(fpu_mt)(CPUNDS32State *env, uint32_t op, uint32_t val,
                    uint32_t reg)
{
    switch (op) {
    case FPU_MOVE_SR:
        env->fpr[reg] = val;
        break;
    case FPU_MOVE_XR:
        if (reg) {
            env->fcsr = val;
        }
        break;
    default:
        break;
    }
}
