/*
 * NDS32 (AndeStar V3) instruction translation
 *
 * Encodings follow binutils opcodes/nds32-asm.c; instructions are
 * stored big-endian in both data endiannesses.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "qemu/osdep.h"
#include "cpu.h"
#include "tcg/tcg-op.h"
#include "exec/helper-proto.h"
#include "exec/helper-gen.h"
#include "exec/log.h"
#include "exec/translator.h"
#include "exec/translation-block.h"
#include "qemu/qemu-print.h"

#define HELPER_H "helper.h"
#include "exec/helper-info.c.inc"
#undef  HELPER_H

/* Leave the TB and return to the main loop: state the TB depends on. */
#define DISAS_EXIT      DISAS_TARGET_0
/* cpu_pc already holds the target. */
#define DISAS_JUMP      DISAS_TARGET_1
/* Both: cpu_pc holds the target and the main loop must look again. */
#define DISAS_EXIT_JUMP DISAS_TARGET_2

typedef struct DisasContext {
    DisasContextBase base;
    uint32_t pc;        /* address of the current insn */
    uint32_t tbflags;
    int mem_idx;
    bool user;
    MemOp be;
    MemOp align;
} DisasContext;

static TCGv cpu_R[32];
static TCGv cpu_F[32];
static TCGv cpu_pc;
static TCGv cpu_D[4];
static TCGv cpu_lock_addr;
static TCGv cpu_lock_val;
static TCGv cpu_loop_begin, cpu_loop_end, cpu_loop_count;

static const char * const regnames[32] = {
    "r0", "r1", "r2", "r3", "r4", "r5", "r6", "r7",
    "r8", "r9", "r10", "r11", "r12", "r13", "r14", "ta",
    "r16", "r17", "r18", "r19", "r20", "r21", "r22", "r23",
    "r24", "r25", "p0", "p1", "fp", "gp", "lp", "sp",
};

static const int r45map[16] = {
    0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 16, 17, 18, 19
};

static inline int32_t sext(uint32_t v, int bits)
{
    return sextract32(v, 0, bits);
}

/* Exceptions */

static void gen_raise(DisasContext *dc, int vec, uint32_t itype)
{
    tcg_gen_movi_i32(cpu_pc, dc->pc);
    gen_helper_raise(tcg_env, tcg_constant_i32(vec), tcg_constant_i32(itype),
                     tcg_constant_i32(0));
    dc->base.is_jmp = DISAS_NORETURN;
}

static void gen_reserved(DisasContext *dc)
{
    gen_raise(dc, VEC_GENERAL, ETYPE_RESERVED_INSN);
}

static bool check_priv(DisasContext *dc)
{
    if (dc->user) {
        gen_reserved(dc);
        return false;
    }
    return true;
}

/* Control flow */

static void gen_goto_tb(DisasContext *dc, int n, uint32_t dest)
{
    if (translator_use_goto_tb(&dc->base, dest)) {
        tcg_gen_goto_tb(n);
        tcg_gen_movi_i32(cpu_pc, dest);
        tcg_gen_exit_tb(dc->base.tb, n);
    } else {
        tcg_gen_movi_i32(cpu_pc, dest);
        tcg_gen_lookup_and_goto_ptr();
    }
    dc->base.is_jmp = DISAS_NORETURN;
}

static void gen_jump_imm(DisasContext *dc, uint32_t dest)
{
    gen_goto_tb(dc, 0, dest);
}

static void gen_brcond(DisasContext *dc, TCGCond cond, TCGv a, TCGv b,
                       uint32_t dest, int len)
{
    TCGLabel *l = gen_new_label();

    tcg_gen_brcond_i32(cond, a, b, l);
    gen_goto_tb(dc, 0, dc->pc + len);
    gen_set_label(l);
    gen_goto_tb(dc, 1, dest);
}

static void gen_brcondi(DisasContext *dc, TCGCond cond, TCGv a, int32_t b,
                        uint32_t dest, int len)
{
    gen_brcond(dc, cond, a, tcg_constant_i32(b), dest, len);
}

/* Memory */

static void gen_ld(DisasContext *dc, TCGv dst, TCGv addr, MemOp mop, int idx)
{
    if ((mop & MO_SIZE) != MO_8) {
        mop |= dc->be | dc->align;
    }
    tcg_gen_qemu_ld_i32(dst, addr, idx, mop);
}

static void gen_st(DisasContext *dc, TCGv val, TCGv addr, MemOp mop, int idx)
{
    if ((mop & MO_SIZE) != MO_8) {
        mop |= dc->be | dc->align;
    }
    tcg_gen_qemu_st_i32(val, addr, idx, mop);
}

/* Load/store with base + offset; post-modify ("bi") updates the base. */
static void gen_ldst(DisasContext *dc, bool store, MemOp mop, int rt,
                     TCGv base_reg, TCGv off, bool bi, int idx)
{
    TCGv addr = tcg_temp_new();

    if (bi) {
        tcg_gen_mov_i32(addr, base_reg);
    } else {
        tcg_gen_add_i32(addr, base_reg, off);
    }
    if (store) {
        gen_st(dc, cpu_R[rt], addr, mop, idx);
        if (bi) {
            tcg_gen_add_i32(base_reg, base_reg, off);
        }
    } else {
        TCGv val = tcg_temp_new();
        gen_ld(dc, val, addr, mop, idx);
        if (bi) {
            tcg_gen_add_i32(base_reg, base_reg, off);
        }
        tcg_gen_mov_i32(cpu_R[rt], val);
    }
}

static void gen_ldst_imm(DisasContext *dc, bool store, MemOp mop, int rt,
                         int ra, int32_t off, bool bi)
{
    gen_ldst(dc, store, mop, rt, cpu_R[ra], tcg_constant_i32(off), bi,
             dc->mem_idx);
}

/*
 * Nonzero when any byte of val is zero: (v - 0x01010101) & ~v & 0x80808080.
 * The test does not depend on byte order, so lmwzb needs no endian case.
 */
static void gen_zero_byte(TCGv dst, TCGv val)
{
    TCGv t = tcg_temp_new();
    TCGv n = tcg_temp_new();

    tcg_gen_subi_i32(t, val, 0x01010101);
    tcg_gen_not_i32(n, val);
    tcg_gen_and_i32(t, t, n);
    tcg_gen_andi_i32(dst, t, 0x80808080);
}

/*
 * Store the bytes of val at addr up to and including its first zero byte.
 * Byte order decides which byte of the register each address holds, so this
 * one does take the endian case.
 */
static void gen_store_to_zero(DisasContext *dc, TCGv val, TCGv addr)
{
    TCGLabel *done = gen_new_label();

    for (int i = 0; i < 4; i++) {
        int shift = (dc->be ? 3 - i : i) * 8;
        TCGv byte = tcg_temp_new();
        TCGv at = tcg_temp_new();

        tcg_gen_extract_i32(byte, val, shift, 8);
        tcg_gen_addi_i32(at, addr, i);
        tcg_gen_qemu_st_i32(byte, at, dc->mem_idx, MO_UB);
        tcg_gen_brcondi_i32(TCG_COND_EQ, byte, 0, done);
    }
    gen_set_label(done);
}

/*
 * lmwzb/smwzb: the string-extension forms of lmw/smw. They transfer words
 * from the lowest address up and stop after the one holding a zero byte,
 * leaving the rest of the register list as it was; a store writes only as far
 * as that byte, which is what keeps glibc's strcpy from writing past the
 * terminator it just copied. The base update is the plain lmw/smw one, 4 * n
 * wherever the transfer stopped, so the only modes are .b/.bm/.a/.am.
 */
static void gen_lsmwzb(DisasContext *dc, const int *regs, int n, int ra,
                       bool store, bool modify, int32_t start, MemOp mop)
{
    TCGLabel *done = gen_new_label();
    TCGv base = tcg_temp_new();

    tcg_gen_addi_i32(base, cpu_R[ra], start);
    for (int i = 0; i < n; i++) {
        TCGv at = tcg_temp_new();

        tcg_gen_addi_i32(at, base, 4 * i);
        if (store) {
            gen_store_to_zero(dc, cpu_R[regs[i]], at);
        } else {
            TCGv val = tcg_temp_new();

            tcg_gen_qemu_ld_i32(val, at, dc->mem_idx, mop);
            tcg_gen_mov_i32(cpu_R[regs[i]], val);
        }
        if (i + 1 < n) {
            TCGv zero = tcg_temp_new();

            gen_zero_byte(zero, cpu_R[regs[i]]);
            tcg_gen_brcondi_i32(TCG_COND_NE, zero, 0, done);
        }
    }
    gen_set_label(done);
    if (modify) {
        tcg_gen_addi_i32(cpu_R[ra], cpu_R[ra], 4 * n);
    }
}

/*
 * lmw/smw: registers rb..re (when below $fp) and then fp, gp, lp, sp as
 * selected by enable4, in ascending order from the lowest address.
 */
static void gen_lsmw(DisasContext *dc, uint32_t insn)
{
    int rb = extract32(insn, 20, 5);
    int ra = extract32(insn, 15, 5);
    int re = extract32(insn, 10, 5);
    int en4 = extract32(insn, 6, 4);
    bool store = extract32(insn, 5, 1);
    int mode = extract32(insn, 2, 3);
    bool modify = mode & 1, dec = mode & 2, after = mode & 4;
    int kind = extract32(insn, 0, 2);
    int regs[32], n = 0;
    TCGv addr, vals[32];
    int32_t start;

    /* lmw/smw accept any alignment, lmwa/smwa trap on misaligned words. */
    MemOp mop = MO_UL | dc->be | (kind == 1 ? MO_ALIGN : MO_UNALN);

    if (kind == 3) {
        gen_reserved(dc);       /* LSMW has no fourth form */
        return;
    }
    if (rb < R_FP && re < R_FP) {
        for (int r = rb; r <= re; r++) {
            regs[n++] = r;
        }
    }
    for (int i = 3; i >= 0; i--) {
        if (en4 & (1 << i)) {
            regs[n++] = R_SP - i;
        }
    }
    if (kind == 2) {
        if (dec) {
            gen_reserved(dc);   /* lmwzb/smwzb have no decrementing form */
        } else if (n > 0) {
            gen_lsmwzb(dc, regs, n, ra, store, modify, after ? 4 : 0, mop);
        }
        return;
    }
    if (n == 0) {
        return;
    }

    if (!dec) {
        start = after ? 4 : 0;
    } else {
        start = after ? -4 * n : -4 * (n - 1);
    }

    addr = tcg_temp_new();
    tcg_gen_addi_i32(addr, cpu_R[ra], start);
    for (int i = 0; i < n; i++) {
        if (store) {
            tcg_gen_qemu_st_i32(cpu_R[regs[i]], addr, dc->mem_idx, mop);
        } else {
            vals[i] = tcg_temp_new();
            tcg_gen_qemu_ld_i32(vals[i], addr, dc->mem_idx, mop);
        }
        if (i + 1 < n) {
            tcg_gen_addi_i32(addr, addr, 4);
        }
    }
    if (!store) {
        for (int i = 0; i < n; i++) {
            tcg_gen_mov_i32(cpu_R[regs[i]], vals[i]);
        }
    }
    if (modify) {
        tcg_gen_addi_i32(cpu_R[ra], cpu_R[ra], dec ? -4 * n : 4 * n);
    }
}

/* 32-bit groups */

static void gen_alu1(DisasContext *dc, uint32_t insn)
{
    int rt = extract32(insn, 20, 5);
    int ra = extract32(insn, 15, 5);
    int rb = extract32(insn, 10, 5);
    int sh = extract32(insn, 5, 5);
    TCGv t = tcg_temp_new();
    TCGv d = cpu_R[rt];
    TCGv a = cpu_R[ra];
    TCGv b = cpu_R[rb];

    switch (extract32(insn, 0, 5)) {
    case 0x00: /* add / add_slli */
        tcg_gen_shli_i32(t, b, sh);
        tcg_gen_add_i32(d, a, t);
        break;
    case 0x01:
        tcg_gen_shli_i32(t, b, sh);
        tcg_gen_sub_i32(d, a, t);
        break;
    case 0x02:
        tcg_gen_shli_i32(t, b, sh);
        tcg_gen_and_i32(d, a, t);
        break;
    case 0x03:
        tcg_gen_shli_i32(t, b, sh);
        tcg_gen_xor_i32(d, a, t);
        break;
    case 0x04:
        tcg_gen_shli_i32(t, b, sh);
        tcg_gen_or_i32(d, a, t);
        break;
    case 0x05:
        tcg_gen_nor_i32(d, a, b);
        break;
    case 0x06:
        tcg_gen_setcond_i32(TCG_COND_LTU, d, a, b);
        break;
    case 0x07:
        tcg_gen_setcond_i32(TCG_COND_LT, d, a, b);
        break;
    case 0x08:
        tcg_gen_shli_i32(d, a, rb);
        break;
    case 0x09:
        tcg_gen_shri_i32(d, a, rb);
        break;
    case 0x0a:
        tcg_gen_sari_i32(d, a, rb);
        break;
    case 0x0b:
        tcg_gen_rotri_i32(d, a, rb);
        break;
    case 0x0c:
        tcg_gen_andi_i32(t, b, 31);
        tcg_gen_shl_i32(d, a, t);
        break;
    case 0x0d:
        tcg_gen_andi_i32(t, b, 31);
        tcg_gen_shr_i32(d, a, t);
        break;
    case 0x0e:
        tcg_gen_andi_i32(t, b, 31);
        tcg_gen_sar_i32(d, a, t);
        break;
    case 0x0f:
        tcg_gen_andi_i32(t, b, 31);
        tcg_gen_rotr_i32(d, a, t);
        break;
    case 0x10:
        tcg_gen_ext8s_i32(d, a);
        break;
    case 0x11:
        tcg_gen_ext16s_i32(d, a);
        break;
    case 0x12:
        tcg_gen_andc_i32(d, a, b);
        break;
    case 0x13:
        tcg_gen_ext16u_i32(d, a);
        break;
    case 0x14: /* wsbh: swap the bytes of each halfword */
        {
            TCGv u = tcg_temp_new();
            tcg_gen_shri_i32(t, a, 8);
            tcg_gen_andi_i32(t, t, 0x00ff00ff);
            tcg_gen_shli_i32(u, a, 8);
            tcg_gen_andi_i32(u, u, 0xff00ff00);
            tcg_gen_or_i32(d, t, u);
        }
        break;
    case 0x15:
        tcg_gen_shri_i32(t, b, sh);
        tcg_gen_or_i32(d, a, t);
        break;
    case 0x16: /* divsr rt, rd, ra, rb */
    case 0x17: /* divr */
        {
            TCGv_i64 r = tcg_temp_new_i64();
            tcg_gen_movi_i32(cpu_pc, dc->pc);
            if ((insn & 0x1f) == 0x16) {
                gen_helper_divsr(r, tcg_env, a, b);
            } else {
                gen_helper_divr(r, tcg_env, a, b);
            }
            if (sh != rt) {
                tcg_gen_extrh_i64_i32(cpu_R[sh], r);
            }
            tcg_gen_extrl_i64_i32(cpu_R[rt], r);
        }
        break;
    case 0x18: /* sva: signed overflow of a + b */
        {
            TCGv s = tcg_temp_new();
            tcg_gen_add_i32(s, a, b);
            tcg_gen_xor_i32(t, s, a);
            tcg_gen_xor_i32(s, s, b);
            tcg_gen_and_i32(t, t, s);
            tcg_gen_shri_i32(d, t, 31);
        }
        break;
    case 0x19: /* svs: signed overflow of a - b */
        {
            TCGv s = tcg_temp_new();
            tcg_gen_sub_i32(s, a, b);
            tcg_gen_xor_i32(t, a, b);
            tcg_gen_xor_i32(s, s, a);
            tcg_gen_and_i32(t, t, s);
            tcg_gen_shri_i32(d, t, 31);
        }
        break;
    case 0x1a:
        tcg_gen_movcond_i32(TCG_COND_EQ, d, b, tcg_constant_i32(0), a, d);
        break;
    case 0x1b:
        tcg_gen_movcond_i32(TCG_COND_NE, d, b, tcg_constant_i32(0), a, d);
        break;
    case 0x1c:
        tcg_gen_shri_i32(t, b, sh);
        tcg_gen_add_i32(d, a, t);
        break;
    case 0x1d:
        tcg_gen_shri_i32(t, b, sh);
        tcg_gen_sub_i32(d, a, t);
        break;
    case 0x1e:
        tcg_gen_shri_i32(t, b, sh);
        tcg_gen_and_i32(d, a, t);
        break;
    case 0x1f:
        tcg_gen_shri_i32(t, b, sh);
        tcg_gen_xor_i32(d, a, t);
        break;
    }
}

static void gen_mul64(TCGv_i64 r, TCGv a, TCGv b, bool sign)
{
    TCGv lo = tcg_temp_new(), hi = tcg_temp_new();

    if (sign) {
        tcg_gen_muls2_i32(lo, hi, a, b);
    } else {
        tcg_gen_mulu2_i32(lo, hi, a, b);
    }
    tcg_gen_concat_i32_i64(r, lo, hi);
}

/* Saturate a wide signed value into the signed range of "bits" bits. */
static void gen_sat_from_i64(TCGv dst, TCGv_i64 val, int bits)
{
    TCGv_i64 r = tcg_temp_new_i64();
    int64_t lo = -((int64_t)1 << (bits - 1));
    int64_t hi = ((int64_t)1 << (bits - 1)) - 1;

    tcg_gen_mov_i64(r, val);
    tcg_gen_movcond_i64(TCG_COND_LT, r, val, tcg_constant_i64(lo),
                        tcg_constant_i64(lo), r);
    tcg_gen_movcond_i64(TCG_COND_GT, r, val, tcg_constant_i64(hi),
                        tcg_constant_i64(hi), r);
    tcg_gen_extrl_i64_i32(dst, r);
}

static void gen_sat_addsub(TCGv dst, TCGv a, TCGv b, int bits, bool sub)
{
    TCGv_i64 x = tcg_temp_new_i64(), y = tcg_temp_new_i64();
    TCGv_i64 r = tcg_temp_new_i64();

    tcg_gen_ext_i32_i64(x, a);
    tcg_gen_ext_i32_i64(y, b);
    if (sub) {
        tcg_gen_sub_i64(r, x, y);
    } else {
        tcg_gen_add_i64(r, x, y);
    }
    gen_sat_from_i64(dst, r, bits);
}

/* kaddh/ksubh add in 32 bits first, then saturate the wrapped result. */
static void gen_sat_half_result(TCGv dst, TCGv a, TCGv b, bool sub)
{
    TCGv w = tcg_temp_new();
    TCGv_i64 x = tcg_temp_new_i64();

    if (sub) {
        tcg_gen_sub_i32(w, a, b);
    } else {
        tcg_gen_add_i32(w, a, b);
    }
    tcg_gen_ext_i32_i64(x, w);
    gen_sat_from_i64(dst, x, 16);
}

/* Saturating add/sub applied independently to each byte or halfword. */
static void gen_sat_simd(TCGv dst, TCGv a, TCGv b, int width, bool sub)
{
    TCGv va = tcg_temp_new(), vb = tcg_temp_new(), vd = tcg_temp_new();

    tcg_gen_mov_i32(va, a);
    tcg_gen_mov_i32(vb, b);
    tcg_gen_mov_i32(vd, dst);
    for (int i = 0; i < 32 / width; i++) {
        TCGv x = tcg_temp_new(), y = tcg_temp_new(), r = tcg_temp_new();

        tcg_gen_sextract_i32(x, va, i * width, width);
        tcg_gen_sextract_i32(y, vb, i * width, width);
        gen_sat_addsub(r, x, y, width, sub);
        tcg_gen_deposit_i32(vd, vd, r, i * width, width);
    }
    tcg_gen_mov_i32(dst, vd);
}

/* Sum of absolute byte differences, optionally accumulated into rt. */
static void gen_pbsad(TCGv dst, TCGv a, TCGv b, bool accum)
{
    TCGv va = tcg_temp_new(), vb = tcg_temp_new(), sum = tcg_temp_new();

    tcg_gen_mov_i32(va, a);
    tcg_gen_mov_i32(vb, b);
    tcg_gen_movi_i32(sum, 0);
    for (int i = 0; i < 4; i++) {
        TCGv x = tcg_temp_new(), y = tcg_temp_new();

        tcg_gen_extract_i32(x, va, i * 8, 8);
        tcg_gen_extract_i32(y, vb, i * 8, 8);
        tcg_gen_sub_i32(x, x, y);
        tcg_gen_abs_i32(x, x);
        tcg_gen_add_i32(sum, sum, x);
    }
    if (accum) {
        tcg_gen_add_i32(dst, dst, sum);
    } else {
        tcg_gen_mov_i32(dst, sum);
    }
}

/* Saturate a wide signed value into [0, 2^bits - 1]. */
static void gen_sat_u_from_i64(TCGv dst, TCGv_i64 val, int bits)
{
    TCGv_i64 r = tcg_temp_new_i64();
    int64_t hi = ((int64_t)1 << bits) - 1;

    tcg_gen_mov_i64(r, val);
    tcg_gen_movcond_i64(TCG_COND_LT, r, val, tcg_constant_i64(0),
                        tcg_constant_i64(0), r);
    tcg_gen_movcond_i64(TCG_COND_GT, r, val, tcg_constant_i64(hi),
                        tcg_constant_i64(hi), r);
    tcg_gen_extrl_i64_i32(dst, r);
}

static void gen_ext_s16_to_i64(TCGv_i64 dst, TCGv src, int pos)
{
    TCGv t = tcg_temp_new();

    tcg_gen_sextract_i32(t, src, pos, 16);
    tcg_gen_ext_i32_i64(dst, t);
}

/* kdm*: twice the product of two selected signed halfwords, clamped to s32. */
static void gen_kdm(TCGv dst, TCGv a, TCGv b, int apos, int bpos)
{
    TCGv_i64 x = tcg_temp_new_i64(), y = tcg_temp_new_i64();
    TCGv_i64 p = tcg_temp_new_i64();

    gen_ext_s16_to_i64(x, a, apos);
    gen_ext_s16_to_i64(y, b, bpos);
    tcg_gen_mul_i64(p, x, y);
    tcg_gen_shli_i64(p, p, 1);
    gen_sat_from_i64(dst, p, 32);
}

/* khm*: selected signed halfword product >> 15, clamped to s16. */
static void gen_khm(TCGv dst, TCGv a, TCGv b, int apos, int bpos)
{
    TCGv_i64 x = tcg_temp_new_i64(), y = tcg_temp_new_i64();
    TCGv_i64 p = tcg_temp_new_i64();

    gen_ext_s16_to_i64(x, a, apos);
    gen_ext_s16_to_i64(y, b, bpos);
    tcg_gen_mul_i64(p, x, y);
    tcg_gen_sari_i64(p, p, 15);
    gen_sat_from_i64(dst, p, 16);
}

static void gen_khm16(TCGv dst, TCGv a, TCGv b, bool cross)
{
    TCGv va = tcg_temp_new(), vb = tcg_temp_new(), vd = tcg_temp_new();

    tcg_gen_mov_i32(va, a);
    tcg_gen_mov_i32(vb, b);
    tcg_gen_mov_i32(vd, dst);
    for (int i = 0; i < 2; i++) {
        TCGv r = tcg_temp_new();
        int bpos = cross ? (1 - i) * 16 : i * 16;
        int dpos = cross ? (1 - i) * 16 : i * 16;

        gen_khm(r, va, vb, i * 16, bpos);
        tcg_gen_deposit_i32(vd, vd, r, dpos, 16);
    }
    tcg_gen_mov_i32(dst, vd);
}

static void gen_sat_addsub_u(TCGv dst, TCGv a, TCGv b, int bits, bool sub)
{
    TCGv_i64 x = tcg_temp_new_i64(), y = tcg_temp_new_i64();
    TCGv_i64 r = tcg_temp_new_i64();

    tcg_gen_extu_i32_i64(x, a);
    tcg_gen_extu_i32_i64(y, b);
    if (sub) {
        tcg_gen_sub_i64(r, x, y);
    } else {
        tcg_gen_add_i64(r, x, y);
    }
    gen_sat_u_from_i64(dst, r, bits);
}

/* Per-halfword/per-byte saturating add or subtract with unsigned lanes. */
static void gen_sat_simd_u(TCGv dst, TCGv a, TCGv b, int width, bool sub)
{
    TCGv va = tcg_temp_new(), vb = tcg_temp_new(), vd = tcg_temp_new();

    tcg_gen_mov_i32(va, a);
    tcg_gen_mov_i32(vb, b);
    tcg_gen_mov_i32(vd, dst);
    for (int i = 0; i < 32 / width; i++) {
        TCGv x = tcg_temp_new(), y = tcg_temp_new(), r = tcg_temp_new();

        tcg_gen_extract_i32(x, va, i * width, width);
        tcg_gen_extract_i32(y, vb, i * width, width);
        gen_sat_addsub_u(r, x, y, width, sub);
        tcg_gen_deposit_i32(vd, vd, r, i * width, width);
    }
    tcg_gen_mov_i32(dst, vd);
}

/* kcras16/kcrsa16 and their unsigned forms: lane 0 and lane 1 use
 * opposite operations, crossing the two operands' halfwords. */
static void gen_simd_cross(TCGv dst, TCGv a, TCGv b, bool swapped,
                           bool uns, int width)
{
    TCGv va = tcg_temp_new(), vb = tcg_temp_new(), vd = tcg_temp_new();

    tcg_gen_mov_i32(va, a);
    tcg_gen_mov_i32(vb, b);
    tcg_gen_mov_i32(vd, dst);
    for (int i = 0; i < 32 / width; i++) {
        TCGv x = tcg_temp_new(), y = tcg_temp_new(), r = tcg_temp_new();
        bool sub = (i == 0) ^ swapped;
        int ypos = (1 - i) * width;

        if (uns) {
            tcg_gen_extract_i32(x, va, i * width, width);
            tcg_gen_extract_i32(y, vb, ypos, width);
            gen_sat_addsub_u(r, x, y, width, sub);
        } else {
            tcg_gen_sextract_i32(x, va, i * width, width);
            tcg_gen_sextract_i32(y, vb, ypos, width);
            gen_sat_addsub(r, x, y, width, sub);
        }
        tcg_gen_deposit_i32(vd, vd, r, i * width, width);
    }
    tcg_gen_mov_i32(dst, vd);
}

/* sunpkd/zunpkd: widen two bytes into the two result halfwords. */
static void gen_simd_unpack(TCGv dst, TCGv a, int byte_hi, int byte_lo,
                            bool sign)
{
    TCGv x = tcg_temp_new(), y = tcg_temp_new();

    if (sign) {
        tcg_gen_sextract_i32(x, a, byte_hi * 8, 8);
        tcg_gen_sextract_i32(y, a, byte_lo * 8, 8);
    } else {
        tcg_gen_extract_i32(x, a, byte_hi * 8, 8);
        tcg_gen_extract_i32(y, a, byte_lo * 8, 8);
    }
    tcg_gen_ext16u_i32(x, x);
    tcg_gen_shli_i32(x, x, 16);
    tcg_gen_ext16u_i32(y, y);
    tcg_gen_or_i32(dst, x, y);
}

static void gen_sat_abs_simd(TCGv dst, TCGv a, int width)
{
    TCGv va = tcg_temp_new(), vd = tcg_temp_new();
    int32_t max = (1 << (width - 1)) - 1;

    tcg_gen_mov_i32(va, a);
    tcg_gen_mov_i32(vd, dst);
    for (int i = 0; i < 32 / width; i++) {
        TCGv x = tcg_temp_new(), r = tcg_temp_new();

        tcg_gen_sextract_i32(x, va, i * width, width);
        tcg_gen_abs_i32(r, x);
        tcg_gen_movcond_i32(TCG_COND_GT, r, r, tcg_constant_i32(max),
                            tcg_constant_i32(max), r);
        tcg_gen_deposit_i32(vd, vd, r, i * width, width);
    }
    tcg_gen_mov_i32(dst, vd);
}

/* String extension byte searches return the matching byte index minus four,
 * or zero when no byte matches. */
static void gen_find_byte(TCGv dst, TCGv a, TCGv b, int mode)
{
    TCGv va = tcg_temp_new(), vb = tcg_temp_new();
    TCGLabel *done = gen_new_label();

    tcg_gen_mov_i32(va, a);
    tcg_gen_mov_i32(vb, b);
    tcg_gen_movi_i32(dst, 0);
    for (int n = 0; n < 4; n++) {
        int i = mode == 1 ? 3 - n : n;
        TCGLabel *skip = gen_new_label();
        TCGv x = tcg_temp_new(), y = tcg_temp_new(), hit = tcg_temp_new();

        tcg_gen_extract_i32(x, va, i * 8, 8);
        tcg_gen_extract_i32(y, vb, i * 8, 8);
        switch (mode) {
        case 0: /* ffb: first byte equal to b's low byte */
            tcg_gen_andi_i32(y, vb, 0xff);
            tcg_gen_setcond_i32(TCG_COND_EQ, hit, x, y);
            break;
        case 2: /* ffmism: first differing byte */
            tcg_gen_setcond_i32(TCG_COND_NE, hit, x, y);
            break;
        case 1: /* flmism: last differing byte */
            tcg_gen_setcond_i32(TCG_COND_NE, hit, x, y);
            break;
        default: /* ffzmism: first zero or differing byte */
            {
                TCGv zero = tcg_temp_new(), diff = tcg_temp_new();
                tcg_gen_setcondi_i32(TCG_COND_EQ, zero, x, 0);
                tcg_gen_setcond_i32(TCG_COND_NE, diff, x, y);
                tcg_gen_or_i32(hit, zero, diff);
            }
            break;
        }
        tcg_gen_brcondi_i32(TCG_COND_EQ, hit, 0, skip);
        tcg_gen_movi_i32(dst, i - 4);
        tcg_gen_br(done);
        gen_set_label(skip);
    }
    gen_set_label(done);
}

/* sclip16/uclip16: clamp each halfword to a signed/unsigned N-bit range. */
static void gen_sat_clip16(TCGv dst, TCGv a, int imm, bool uns)
{
    TCGv va = tcg_temp_new(), vd = tcg_temp_new();

    tcg_gen_mov_i32(va, a);
    tcg_gen_mov_i32(vd, dst);
    for (int i = 0; i < 2; i++) {
        TCGv x = tcg_temp_new(), r = tcg_temp_new();
        TCGv_i64 v = tcg_temp_new_i64();

        if (uns) {
            /* uclip16 clips a signed halfword into [0, 2^imm - 1]. */
            tcg_gen_sextract_i32(x, va, i * 16, 16);
            tcg_gen_ext_i32_i64(v, x);
            gen_sat_u_from_i64(r, v, imm);
        } else {
            tcg_gen_sextract_i32(x, va, i * 16, 16);
            tcg_gen_ext_i32_i64(v, x);
            gen_sat_from_i64(r, v, imm + 1);
        }
        tcg_gen_deposit_i32(vd, vd, r, i * 16, 16);
    }
    tcg_gen_mov_i32(dst, vd);
}

/* Signed 16x16 product of two selected halfwords, into a 32-bit result. */
static void gen_half_mul(TCGv dst, TCGv a, TCGv b, int apos, int bpos)
{
    TCGv x = tcg_temp_new(), y = tcg_temp_new();

    tcg_gen_sextract_i32(x, a, apos, 16);
    tcg_gen_sextract_i32(y, b, bpos, 16);
    tcg_gen_mul_i32(dst, x, y);
}

/* smalda: sum of the two same-position halfword products. */
static void gen_dual_add(TCGv dst, TCGv a, TCGv b)
{
    TCGv lo = tcg_temp_new(), hi = tcg_temp_new();

    gen_half_mul(lo, a, b, 0, 0);
    gen_half_mul(hi, a, b, 16, 16);
    tcg_gen_add_i32(dst, lo, hi);
}

/* Saturating shift left by an immediate, per word or per halfword. */
static void gen_sat_shl_imm(TCGv dst, TCGv a, int shift, int width)
{
    TCGv va = tcg_temp_new(), vd = tcg_temp_new();

    tcg_gen_mov_i32(va, a);
    tcg_gen_mov_i32(vd, dst);
    for (int i = 0; i < 32 / width; i++) {
        TCGv x = tcg_temp_new(), r = tcg_temp_new();
        TCGv_i64 v = tcg_temp_new_i64();

        if (width == 16) {
            tcg_gen_sextract_i32(x, va, i * 16, 16);
        } else {
            tcg_gen_mov_i32(x, va);
        }
        tcg_gen_ext_i32_i64(v, x);
        tcg_gen_shli_i64(v, v, shift);
        gen_sat_from_i64(r, v, width);
        tcg_gen_deposit_i32(vd, vd, r, i * width, width);
    }
    tcg_gen_mov_i32(dst, vd);
}

/* 64-bit register-pair add or subtract: rt and rt+1 are the result pair. */
static void gen_alu64(TCGv dst_lo, TCGv dst_hi, TCGv a, TCGv a_hi,
                      TCGv b, TCGv b_hi, bool sub)
{
    TCGv_i64 x = tcg_temp_new_i64(), y = tcg_temp_new_i64();
    TCGv_i64 r = tcg_temp_new_i64();

    tcg_gen_concat_i32_i64(x, a, a_hi);
    tcg_gen_concat_i32_i64(y, b, b_hi);
    if (sub) {
        tcg_gen_sub_i64(r, x, y);
    } else {
        tcg_gen_add_i64(r, x, y);
    }
    tcg_gen_extr_i64_i32(dst_lo, dst_hi, r);
}

/* DSP helpers shared by the ALU2, SIMD and miscellaneous families. */

/* cross: 0 = same lane, 1 = crossed add/sub (low sub, high add),
 * 2 = crossed sub/add (low add, high sub). */
static void gen_halving_lanes(TCGv dst, TCGv a, TCGv b, int width,
                            bool sub, bool uns, int cross)
{
    TCGv vd = tcg_temp_new();
    bool cross_lanes = cross != 0;

    tcg_gen_mov_i32(vd, dst);
    for (int i = 0; i < 32 / width; i++) {
        int j = cross_lanes ? (32 / width - 1 - i) : i;
        bool lane_sub = cross == 1 ? i == 0 :
                        cross == 2 ? i != 0 : sub;
        TCGv x = tcg_temp_new(), y = tcg_temp_new(), r = tcg_temp_new();

        if (uns) {
            tcg_gen_extract_i32(x, a, i * width, width);
            tcg_gen_extract_i32(y, b, j * width, width);
        } else {
            tcg_gen_sextract_i32(x, a, i * width, width);
            tcg_gen_sextract_i32(y, b, j * width, width);
        }
        if (width == 32) {
            TCGv_i64 wide = tcg_temp_new_i64();
            TCGv_i64 xx = tcg_temp_new_i64(), yy = tcg_temp_new_i64();

            /*
             * A halving add or subtract keeps the bit a 32-bit result would
             * drop, so the lane is widened with its own sign and shifted the
             * same way.  A 64-bit sum of two widened words cannot overflow,
             * which is what the narrower lanes rely on below.
             */
            if (uns) {
                tcg_gen_extu_i32_i64(xx, x);
                tcg_gen_extu_i32_i64(yy, y);
            } else {
                tcg_gen_ext_i32_i64(xx, x);
                tcg_gen_ext_i32_i64(yy, y);
            }
            if (lane_sub) {
                tcg_gen_sub_i64(wide, xx, yy);
            } else {
                tcg_gen_add_i64(wide, xx, yy);
            }
            if (uns) {
                tcg_gen_shri_i64(wide, wide, 1);
            } else {
                tcg_gen_sari_i64(wide, wide, 1);
            }
            tcg_gen_extrl_i64_i32(r, wide);
        } else {
            if (lane_sub) {
                tcg_gen_sub_i32(r, x, y);
            } else {
                tcg_gen_add_i32(r, x, y);
            }
            if (uns) {
                tcg_gen_shri_i32(r, r, 1);
            } else {
                tcg_gen_sari_i32(r, r, 1);
            }
        }
        tcg_gen_deposit_i32(vd, vd, r, i * width, width);
    }
    tcg_gen_mov_i32(dst, vd);
}

/* Wrap-around per-lane add/sub, optionally crossed. */
static void gen_wrap_lanes(TCGv dst, TCGv a, TCGv b, int width,
                           bool sub, int cross)
{
    TCGv vd = tcg_temp_new();

    tcg_gen_mov_i32(vd, dst);
    for (int i = 0; i < 32 / width; i++) {
        int j = cross ? (32 / width - 1 - i) : i;
        bool lane_sub = cross == 1 ? i == 0 :
                        cross == 2 ? i != 0 : sub;
        TCGv x = tcg_temp_new(), y = tcg_temp_new(), r = tcg_temp_new();

        tcg_gen_sextract_i32(x, a, i * width, width);
        tcg_gen_sextract_i32(y, b, j * width, width);
        if (lane_sub) {
            tcg_gen_sub_i32(r, x, y);
        } else {
            tcg_gen_add_i32(r, x, y);
        }
        tcg_gen_deposit_i32(vd, vd, r, i * width, width);
    }
    tcg_gen_mov_i32(dst, vd);
}

/* Most significant word of a 32x32 product, with optional rounding. */
static void gen_msw(TCGv dst, TCGv a, TCGv b, bool sign, bool round)
{
    TCGv_i64 p = tcg_temp_new_i64();

    gen_mul64(p, a, b, sign);
    if (round) {
        tcg_gen_addi_i64(p, p, 0x80000000ULL);
    }
    tcg_gen_extrh_i64_i32(dst, p);
}

/* MSW of a 32x16 multiply: bits [47:16] of the signed 64-bit product. */
static void gen_msw16(TCGv_i64 dst, TCGv a, TCGv b, int pos, bool round)
{
    TCGv half = tcg_temp_new();
    TCGv_i64 wide = tcg_temp_new_i64(), other = tcg_temp_new_i64();

    tcg_gen_sextract_i32(half, b, pos, 16);
    tcg_gen_ext_i32_i64(wide, a);
    tcg_gen_ext_i32_i64(other, half);
    tcg_gen_mul_i64(dst, wide, other);
    if (round) {
        tcg_gen_addi_i64(dst, dst, 0x8000);
    }
    tcg_gen_sari_i64(dst, dst, 16);
}

/* Sum or difference of two selected signed halfword products, in i64. */
static void gen_dual_product(TCGv_i64 dst, TCGv a, TCGv b,
                             int apos, int bpos, int apos2, int bpos2,
                             bool sub)
{
    TCGv x = tcg_temp_new(), x2 = tcg_temp_new();
    TCGv_i64 p = tcg_temp_new_i64(), q = tcg_temp_new_i64();

    gen_half_mul(x, a, b, apos, bpos);
    gen_half_mul(x2, a, b, apos2, bpos2);
    tcg_gen_ext_i32_i64(p, x);
    tcg_gen_ext_i32_i64(q, x2);
    if (sub) {
        tcg_gen_sub_i64(dst, p, q);
    } else {
        tcg_gen_add_i64(dst, p, q);
    }
}

/* Saturating multiply-add of two halfword products into a 32-bit result. */
static void gen_dual_mac(TCGv dst, TCGv a, TCGv b, TCGv acc,
                         int apos, int bpos, int apos2, int bpos2,
                         bool sub, bool use_acc)
{
    TCGv_i64 p = tcg_temp_new_i64();
    TCGv_i64 q = tcg_temp_new_i64();

    gen_dual_product(p, a, b, apos, bpos, apos2, bpos2, sub);
    if (use_acc) {
        tcg_gen_ext_i32_i64(q, acc);
        tcg_gen_add_i64(p, p, q);
    }
    gen_sat_from_i64(dst, p, 32);
}

/* 64-bit register-pair arithmetic.  op: 0 add, 1 radd, 2 uradd,
 * 3 kadd, 4 sub, 5 rsub, 6 ursub, 7 ksub, 8 ukadd, 9 uksub. */
static void gen_alu64_op(TCGv rt, TCGv rt_hi, TCGv a, TCGv a_hi,
                         TCGv b, TCGv b_hi, int op)
{
    TCGv_i64 x = tcg_temp_new_i64(), y = tcg_temp_new_i64();
    TCGv_i64 r = tcg_temp_new_i64(), carry = tcg_temp_new_i64();
    bool sub = op == 4 || op == 5 || op == 6 || op == 7 || op == 9;

    tcg_gen_concat_i32_i64(x, a, a_hi);
    tcg_gen_concat_i32_i64(y, b, b_hi);
    switch (op) {
    case 0: case 1: case 3: case 4: case 5: case 7:
        {
            TCGv_i64 ov = tcg_temp_new_i64(), signs = tcg_temp_new_i64();
            TCGv_i64 sx = tcg_temp_new_i64();

            if (sub) {
                tcg_gen_sub_i64(r, x, y);
            } else {
                tcg_gen_add_i64(r, x, y);
            }
            {
                TCGv_i64 sy = tcg_temp_new_i64();
                TCGv_i64 sr = tcg_temp_new_i64();
                tcg_gen_setcondi_i64(TCG_COND_LT, sx, x, 0);
                tcg_gen_setcondi_i64(TCG_COND_LT, sy, y, 0);
                tcg_gen_setcondi_i64(TCG_COND_LT, sr, r, 0);
                tcg_gen_xor_i64(signs, sx, sy);
                if (!sub) {
                    tcg_gen_xori_i64(signs, signs, 1);
                }
                tcg_gen_xor_i64(sr, sr, sx);
                tcg_gen_and_i64(ov, signs, sr);
            }
            if (op == 1 || op == 5) {
                /*
                 * The exact result needs 65 bits.  Its top bit is the sign of
                 * the wrapped sum, except on overflow, where it is the sign of
                 * the first operand.  Shifting the wrapped sum logically and
                 * putting that bit back is the arithmetic shift of the exact
                 * value, which is what a halving add or subtract returns.
                 */
                TCGv_i64 sign = tcg_temp_new_i64();

                tcg_gen_setcondi_i64(TCG_COND_LT, sign, r, 0);
                tcg_gen_movcond_i64(TCG_COND_NE, sign, ov,
                                    tcg_constant_i64(0), sx, sign);
                tcg_gen_shri_i64(r, r, 1);
                tcg_gen_shli_i64(sign, sign, 63);
                tcg_gen_or_i64(r, r, sign);
            } else if (op == 3 || op == 7) {
                TCGv_i64 limit = tcg_temp_new_i64();
                tcg_gen_movi_i64(limit, INT64_MAX);
                tcg_gen_movcond_i64(TCG_COND_LT, limit, x,
                                    tcg_constant_i64(0),
                                    tcg_constant_i64(INT64_MIN), limit);
                tcg_gen_movcond_i64(TCG_COND_NE, r, ov,
                                    tcg_constant_i64(0), limit, r);
            }
        }
        break;
    case 2: case 6: /* unsigned halving keeps the 65th carry/borrow bit */
        if (sub) {
            tcg_gen_setcond_i64(TCG_COND_LTU, carry, x, y);
            tcg_gen_sub_i64(r, x, y);
        } else {
            tcg_gen_add_i64(r, x, y);
            tcg_gen_setcond_i64(TCG_COND_LTU, carry, r, x);
        }
        tcg_gen_shri_i64(r, r, 1);
        tcg_gen_shli_i64(carry, carry, 63);
        tcg_gen_or_i64(r, r, carry);
        break;
    case 8: /* UKADD64 */
        tcg_gen_add_i64(r, x, y);
        tcg_gen_setcond_i64(TCG_COND_LTU, carry, r, x);
        tcg_gen_movi_i64(y, -1);
        tcg_gen_movcond_i64(TCG_COND_NE, r, carry,
                            tcg_constant_i64(0), y, r);
        break;
    case 9: /* UKSUB64 */
        tcg_gen_setcond_i64(TCG_COND_GEU, carry, x, y);
        tcg_gen_sub_i64(r, x, y);
        tcg_gen_movcond_i64(TCG_COND_EQ, r, carry,
                            tcg_constant_i64(0), carry, r);
        break;
    default:
        g_assert_not_reached();
    }
    tcg_gen_extr_i64_i32(rt, rt_hi, r);
}

/* Reverse the 32 bits of a, then shift right by "sh" (0..31). */
static void gen_bitrev(TCGv dst, TCGv a, TCGv sh)
{
    TCGv r = tcg_temp_new();

    tcg_gen_movi_i32(r, 0);
    for (int i = 0; i < 32; i++) {
        TCGv bit = tcg_temp_new();
        tcg_gen_extract_i32(bit, a, i, 1);
        tcg_gen_deposit_i32(r, r, bit, 31 - i, 1);
    }
    if (sh) {
        tcg_gen_shr_i32(r, r, sh);
    }
    tcg_gen_mov_i32(dst, r);
}

/* Extract a 32-bit window from the pair r[ra+1]:r[ra]. */
static void gen_wext(TCGv dst, int ra, TCGv sh)
{
    TCGv_i64 pair = tcg_temp_new_i64(), wide = tcg_temp_new_i64();
    TCGv_i64 shift64 = tcg_temp_new_i64();

    tcg_gen_concat_i32_i64(pair, cpu_R[ra], cpu_R[(ra + 1) & 31]);
    tcg_gen_extu_i32_i64(shift64, sh);
    tcg_gen_shr_i64(wide, pair, shift64);
    tcg_gen_extrl_i64_i32(dst, wide);
}

/* Rounding right shift of one lane; arith selects s>> vs u>>. */
static void gen_round_shift_lane(TCGv dst, TCGv val, TCGv sh,
                                 bool arith, bool round)
{
    TCGv_i64 wide = tcg_temp_new_i64(), wsh = tcg_temp_new_i64();

    /*
     * Rounding adds the most significant discarded bit, so it adds nothing
     * when the count is zero and nothing is discarded, and the sum carries
     * past bit 31 for a large value, which a 32-bit add would drop into the
     * sign.  Shifting 1 left by the count and back by one gives both.
     */
    if (arith) {
        tcg_gen_ext_i32_i64(wide, val);
    } else {
        tcg_gen_extu_i32_i64(wide, val);
    }
    tcg_gen_extu_i32_i64(wsh, sh);
    if (round) {
        TCGv_i64 bias = tcg_temp_new_i64();

        tcg_gen_shl_i64(bias, tcg_constant_i64(1), wsh);
        tcg_gen_shri_i64(bias, bias, 1);
        tcg_gen_add_i64(wide, wide, bias);
    }
    if (arith) {
        tcg_gen_sar_i64(wide, wide, wsh);
    } else {
        tcg_gen_shr_i64(wide, wide, wsh);
    }
    tcg_gen_extrl_i64_i32(dst, wide);
}

/* Per-lane register shift with optional rounding. */
static void gen_shift_lanes(TCGv dst, TCGv a, TCGv sh, int width,
                            bool arith, bool round)
{
    TCGv vd = tcg_temp_new();
    TCGv shift = tcg_temp_new();

    tcg_gen_andi_i32(shift, sh, 0x1f);
    tcg_gen_mov_i32(vd, dst);
    for (int i = 0; i < 32 / width; i++) {
        TCGv x = tcg_temp_new(), r = tcg_temp_new();
        if (arith && width == 16) {
            tcg_gen_sextract_i32(x, a, i * width, width);
        } else if (width == 16) {
            tcg_gen_extract_i32(x, a, i * width, width);
        } else {
            tcg_gen_mov_i32(x, a);
        }
        gen_round_shift_lane(r, x, shift, arith, round);
        tcg_gen_deposit_i32(vd, vd, r, i * width, width);
    }
    tcg_gen_mov_i32(dst, vd);
}

/* Per-lane left shift with optional saturation (ksll16/kslra16). */
static void gen_sat_shift_lanes(TCGv dst, TCGv a, TCGv shift,
                                int width, bool round)
{
    TCGv vd = tcg_temp_new();

    tcg_gen_mov_i32(vd, dst);
    for (int i = 0; i < 32 / width; i++) {
        TCGv x = tcg_temp_new(), r = tcg_temp_new();
        TCGv_i64 wide = tcg_temp_new_i64();

        if (width == 16) {
            tcg_gen_sextract_i32(x, a, i * width, width);
        } else {
            tcg_gen_mov_i32(x, a);
        }
        /* Negative shifts use an arithmetic right shift of the operand. */
        {
            TCGLabel *pos = gen_new_label(), *done = gen_new_label();
            TCGv neg = tcg_temp_new(), lsh = tcg_temp_new();
            tcg_gen_setcondi_i32(TCG_COND_LT, neg, shift, 0);
            tcg_gen_brcondi_i32(TCG_COND_EQ, neg, 0, pos);
            tcg_gen_neg_i32(lsh, shift);
            if (round) {
                TCGv one = tcg_temp_new(), bias = tcg_temp_new(), sm1 = tcg_temp_new();
                tcg_gen_movi_i32(one, 1);
                tcg_gen_sub_i32(sm1, lsh, one);
                tcg_gen_shl_i32(bias, one, sm1);
                tcg_gen_add_i32(x, x, bias);
            }
            tcg_gen_sar_i32(r, x, lsh);
            tcg_gen_ext_i32_i64(wide, r);
            if (width == 16) {
                gen_sat_from_i64(r, wide, 16);
            }
            tcg_gen_br(done);
            gen_set_label(pos);
            tcg_gen_shl_i32(r, x, shift);
            tcg_gen_ext_i32_i64(wide, r);
            if (width == 16) {
                gen_sat_from_i64(r, wide, 16);
            } else {
                gen_sat_from_i64(r, wide, 32);
            }
            gen_set_label(done);
        }
        tcg_gen_deposit_i32(vd, vd, r, i * width, width);
    }
    tcg_gen_mov_i32(dst, vd);
}

/* Saturate a 64-bit result into the signed or unsigned 64-bit range. */
static void gen_sat64_i64(TCGv_i64 dst, TCGv_i64 val)
{
    TCGv_i64 t = tcg_temp_new_i64();

    tcg_gen_mov_i64(t, val);
    tcg_gen_movcond_i64(TCG_COND_GT, t, val,
                        tcg_constant_i64(INT64_MAX),
                        tcg_constant_i64(INT64_MAX), t);
    tcg_gen_movcond_i64(TCG_COND_LT, t, val,
                        tcg_constant_i64(INT64_MIN),
                        tcg_constant_i64(INT64_MIN), t);
    tcg_gen_mov_i64(dst, t);
}

/*
 * An unsigned 64-bit accumulator leaves its range only by the carry or borrow
 * the register cannot hold, so saturation is decided at the add or subtract.
 * Bit 63 is a value bit there, not a sign.
 */
static void gen_sat64_unsigned(TCGv_i64 r, TCGv_i64 acc, TCGv_i64 prod,
                               bool sub)
{
    TCGv_i64 over = tcg_temp_new_i64();

    if (sub) {
        tcg_gen_setcond_i64(TCG_COND_LTU, over, acc, prod);
        tcg_gen_movcond_i64(TCG_COND_NE, r, over, tcg_constant_i64(0),
                            tcg_constant_i64(0), r);
    } else {
        tcg_gen_setcond_i64(TCG_COND_LTU, over, r, acc);
        tcg_gen_movcond_i64(TCG_COND_NE, r, over, tcg_constant_i64(0),
                            tcg_constant_i64(-1), r);
    }
}

/* One signed 16x16 product, placed in a 64-bit accumulator. */
static void gen_single_product(TCGv_i64 dst, TCGv a, TCGv b,
                               int apos, int bpos)
{
    TCGv x = tcg_temp_new();

    gen_half_mul(x, a, b, apos, bpos);
    tcg_gen_ext_i32_i64(dst, x);
}

/* MSW multiply-accumulate with optional doubling and rounding. */
static void gen_msw_mac(TCGv dst, TCGv a, TCGv b, TCGv acc,
                        bool round, bool sub, bool dbl)
{
    TCGv_i64 p = tcg_temp_new_i64(), wide = tcg_temp_new_i64();
    TCGv hi = tcg_temp_new();

    gen_mul64(p, a, b, true);
    if (dbl) {
        tcg_gen_shli_i64(p, p, 1);
    }
    if (round) {
        tcg_gen_addi_i64(p, p, 0x80000000ULL);
    }
    tcg_gen_extrh_i64_i32(hi, p);
    if (acc == NULL) {
        tcg_gen_mov_i32(dst, hi);
    } else {
        tcg_gen_ext_i32_i64(wide, hi);
        if (sub) {
            tcg_gen_neg_i64(wide, wide);
        }
        tcg_gen_ext_i32_i64(p, acc);
        tcg_gen_add_i64(p, p, wide);
        gen_sat_from_i64(dst, p, 32);
    }
}

/* Per-lane minimum/maximum. */
static void gen_minmax_lanes(TCGv dst, TCGv a, TCGv b, int width,
                             bool uns, bool maximum)
{
    TCGv vd = tcg_temp_new();

    tcg_gen_mov_i32(vd, dst);
    for (int i = 0; i < 32 / width; i++) {
        TCGv x = tcg_temp_new(), y = tcg_temp_new(), r = tcg_temp_new();
        TCGLabel *take_x = gen_new_label(), *done = gen_new_label();

        if (uns) {
            tcg_gen_extract_i32(x, a, i * width, width);
            tcg_gen_extract_i32(y, b, i * width, width);
        } else {
            tcg_gen_sextract_i32(x, a, i * width, width);
            tcg_gen_sextract_i32(y, b, i * width, width);
        }
        tcg_gen_mov_i32(r, y);
        tcg_gen_brcond_i32(maximum ? TCG_COND_GT : TCG_COND_LT,
                           x, y, take_x);
        tcg_gen_br(done);
        gen_set_label(take_x);
        tcg_gen_mov_i32(r, x);
        gen_set_label(done);
        tcg_gen_deposit_i32(vd, vd, r, i * width, width);
    }
    tcg_gen_mov_i32(dst, vd);
}

/* Per-lane compare; each lane becomes all-ones or zero. */
static void gen_compare_lanes(TCGv dst, TCGv a, TCGv b, int width,
                              bool uns, int cond)
{
    TCGv vd = tcg_temp_new();

    tcg_gen_mov_i32(vd, dst);
    for (int i = 0; i < 32 / width; i++) {
        TCGv x = tcg_temp_new(), y = tcg_temp_new(), r = tcg_temp_new();
        TCGLabel *set = gen_new_label(), *done = gen_new_label();
        TCGCond c = cond == 0 ? TCG_COND_EQ :
                    cond == 1 ? (uns ? TCG_COND_LTU : TCG_COND_LT) :
                                (uns ? TCG_COND_LEU : TCG_COND_LE);

        if (uns) {
            tcg_gen_extract_i32(x, a, i * width, width);
            tcg_gen_extract_i32(y, b, i * width, width);
        } else {
            tcg_gen_sextract_i32(x, a, i * width, width);
            tcg_gen_sextract_i32(y, b, i * width, width);
        }
        tcg_gen_movi_i32(r, 0);
        tcg_gen_brcond_i32(c, x, y, set);
        tcg_gen_br(done);
        gen_set_label(set);
        tcg_gen_movi_i32(r, (1u << width) - 1);
        gen_set_label(done);
        tcg_gen_deposit_i32(vd, vd, r, i * width, width);
    }
    tcg_gen_mov_i32(dst, vd);
}

/* Per-lane logical left shift. */
static void gen_shift_left_lanes(TCGv dst, TCGv a, TCGv sh, int width)
{
    TCGv vd = tcg_temp_new();
    TCGv shift = tcg_temp_new();

    tcg_gen_andi_i32(shift, sh, 0x1f);
    tcg_gen_mov_i32(vd, dst);
    for (int i = 0; i < 32 / width; i++) {
        TCGv x = tcg_temp_new(), r = tcg_temp_new();
        if (width == 16) {
            tcg_gen_extract_i32(x, a, i * width, width);
        } else {
            tcg_gen_mov_i32(x, a);
        }
        tcg_gen_shl_i32(r, x, shift);
        tcg_gen_deposit_i32(vd, vd, r, i * width, width);
    }
    tcg_gen_mov_i32(dst, vd);
}


static void gen_alu2(DisasContext *dc, uint32_t insn)
{
    int rt = extract32(insn, 20, 5);
    int ra = extract32(insn, 15, 5);
    int rb = extract32(insn, 10, 5);
    int dt = extract32(insn, 21, 1);
    int grp = extract32(insn, 6, 4);
    int sub = extract32(insn, 0, 6);
    TCGv d = cpu_R[rt];
    TCGv a = cpu_R[ra];
    TCGv b = cpu_R[rb];
    TCGv t = tcg_temp_new();
    TCGv_i64 outer_p = tcg_temp_new_i64(), outer_acc = tcg_temp_new_i64();

    if (sub == 0x0e && (insn & 0x40)) {
        /* ffbi: bit 6 is the opcode flag, bits 7..11 hold the byte. */
        gen_find_byte(d, a, tcg_constant_i32(extract32(insn, 7, 5)), 0);
        return;
    }
    if (sub == 0x14 && (grp < 8 || grp >= 12)) {
        int apos = (grp & 2) ? 16 : 0;
        int bpos = (grp & 1) ? 16 : 0;

        if (grp & 8) {
            if (grp == 12 || grp == 13) {
                gen_khm16(d, a, b, grp == 13);
            } else {
                gen_reserved(dc);
            }
        } else if (grp & 4) {
            gen_khm(d, a, b, apos, bpos);
        } else {
            gen_kdm(d, a, b, apos, bpos);
        }
        return;
    }
    if (grp == 1) {
        switch (sub) {
        case 0x00: case 0x01: case 0x02: case 0x03:
        case 0x04: case 0x05: case 0x06: case 0x07:
            {
                TCGv_i64 prod = tcg_temp_new_i64(), acc = tcg_temp_new_i64();
                TCGv_i64 r = tcg_temp_new_i64();
                bool uns = sub & 1, subop = sub & 2, sat = sub & 4;

                gen_mul64(prod, a, b, !uns);
                tcg_gen_concat_i32_i64(acc, d, cpu_R[(rt + 1) & 31]);
                if (subop) {
                    tcg_gen_sub_i64(r, acc, prod);
                } else {
                    tcg_gen_add_i64(r, acc, prod);
                }
                if (sat && uns) {
                    gen_sat64_unsigned(r, acc, prod, subop);
                } else if (sat) {
                    gen_sat64_i64(r, r);
                }
                tcg_gen_extr_i64_i32(d, cpu_R[(rt + 1) & 31], r);
                return;
            }
        case 0x09: case 0x0a: case 0x0b: case 0x10: case 0x11:
        case 0x12: case 0x13: case 0x1a: case 0x1b:
            {
                TCGv_i64 prod = tcg_temp_new_i64(), acc = tcg_temp_new_i64();
                TCGv_i64 r = tcg_temp_new_i64();
                bool neg = sub == 0x09 || sub == 0x11;

                switch (sub) {
                case 0x09: /* smslda */
                case 0x0a: /* smalds */
                    gen_dual_product(prod, a, b, 16, 16, 0, 0,
                                     sub == 0x0a);
                    break;
                case 0x0b: /* smalbb */
                    gen_single_product(prod, a, b, 0, 0);
                    break;
                case 0x13: /* smalbt */
                    gen_single_product(prod, a, b, 0, 16);
                    break;
                case 0x1b: /* smaltt */
                    gen_single_product(prod, a, b, 16, 16);
                    break;
                case 0x10: /* smalxda */
                case 0x11: /* smslxda */
                case 0x12: /* smalxds */
                    gen_dual_product(prod, a, b, 16, 0, 0, 16,
                                     sub == 0x12);
                    break;
                case 0x1a: /* smaldrs */
                    gen_dual_product(prod, a, b, 0, 0, 16, 16, true);
                    break;
                default:
                    g_assert_not_reached();
                }
                if (neg) {
                    tcg_gen_neg_i64(prod, prod);
                }
                tcg_gen_concat_i32_i64(acc, d, cpu_R[(rt + 1) & 31]);
                tcg_gen_add_i64(r, acc, prod);
                tcg_gen_extr_i64_i32(d, cpu_R[(rt + 1) & 31], r);
                return;
            }
        case 0x30: case 0x31: case 0x32: /* smds / smxds / smdrs */
            {
                if (sub == 0x30) { /* smds */
                    gen_dual_product(outer_p, a, b, 16, 16, 0, 0, true);
                } else if (sub == 0x31) { /* smxds */
                    gen_dual_product(outer_p, a, b, 16, 0, 0, 16, true);
                } else { /* smdrs */
                    gen_dual_product(outer_p, a, b, 0, 0, 16, 16, true);
                }
                tcg_gen_extrl_i64_i32(d, outer_p);
                return;
            }
        case 0x34: case 0x36: case 0x37: /* kmadrs / kmads / kmaxds */
            {
                if (sub == 0x34) {
                    gen_dual_mac(d, a, b, d, 0, 0, 16, 16, true, true);
                } else if (sub == 0x36) {
                    gen_dual_mac(d, a, b, d, 16, 16, 0, 0, true, true);
                } else {
                    gen_dual_mac(d, a, b, d, 16, 0, 0, 16, true, true);
                }
                return;
            }
        case 0x0f: /* flmism */
            gen_find_byte(d, a, b, 1);
            return;
        case 0x08: /* smalda */
            gen_dual_add(d, a, b);
            return;
        case 0x18: /* kaddh */
            gen_sat_half_result(d, a, b, false);
            return;
        case 0x19: /* ksubh */
            gen_sat_half_result(d, a, b, true);
            return;
        case 0x28: /* mulsr64 */
        case 0x29: /* mulr64 */
            {
                TCGv lo = tcg_temp_new(), hi = tcg_temp_new();
                if (sub == 0x28) {
                    tcg_gen_muls2_i32(lo, hi, a, b);
                } else {
                    tcg_gen_mulu2_i32(lo, hi, a, b);
                }
                rt &= ~1;
                if (dc->be) {
                    tcg_gen_mov_i32(cpu_R[rt], hi);
                    tcg_gen_mov_i32(cpu_R[rt + 1], lo);
                } else {
                    tcg_gen_mov_i32(cpu_R[rt], lo);
                    tcg_gen_mov_i32(cpu_R[rt + 1], hi);
                }
            }
            return;
        case 0x33: /* maddr32 */
            tcg_gen_mul_i32(t, a, b);
            tcg_gen_add_i32(d, d, t);
            return;
        case 0x35: /* msubr32 */
            tcg_gen_mul_i32(t, a, b);
            tcg_gen_sub_i32(d, d, t);
            return;
        }
        gen_reserved(dc);
        return;
    }
    if (grp == 2) {
        switch (sub) {
        case 0x06: /* wext */
        case 0x07: /* wexti */
            {
                TCGv sh = tcg_temp_new();
                if (sub == 0x07) {
                    tcg_gen_movi_i32(sh, rb);
                } else {
                    tcg_gen_andi_i32(sh, b, 0x1f);
                }
                gen_wext(d, ra, sh);
                return;
            }
        case 0x18: case 0x19: case 0x1a: case 0x1b:
        case 0x1c: case 0x1d:
            {
                TCGv_i64 p = tcg_temp_new_i64();

                switch (sub) {
                case 0x18: /* kmda */
                    gen_dual_product(p, a, b, 16, 16, 0, 0, false);
                    break;
                case 0x19: /* kmxda */
                    gen_dual_product(p, a, b, 16, 0, 0, 16, false);
                    break;
                case 0x1a: /* kmada */
                    gen_dual_mac(d, a, b, d, 16, 16, 0, 0, false, true);
                    return;
                case 0x1b: /* kmaxda */
                    gen_dual_mac(d, a, b, d, 16, 0, 0, 16, false, true);
                    return;
                case 0x1c: /* kmsda */
                    gen_dual_product(p, a, b, 16, 16, 0, 0, false);
                    tcg_gen_neg_i64(p, p);
                    break;
                default: /* kmsxda */
                    gen_dual_product(p, a, b, 16, 0, 0, 16, false);
                    tcg_gen_neg_i64(p, p);
                    break;
                }
                if (sub == 0x1c || sub == 0x1d) {
                    TCGv_i64 acc = tcg_temp_new_i64();
                    tcg_gen_ext_i32_i64(acc, d);
                    tcg_gen_add_i64(p, p, acc);
                }
                gen_sat_from_i64(d, p, 32);
                return;
            }
        case 0x20: /* radd16 */
            gen_halving_lanes(d, a, b, 16, false, false, 0);
            return;
        case 0x21: /* rsub16 */
            gen_halving_lanes(d, a, b, 16, true, false, 0);
            return;
        case 0x22: /* rcras16 */
            gen_halving_lanes(d, a, b, 16, false, false, 1);
            return;
        case 0x23: /* rcrsa16 */
            gen_halving_lanes(d, a, b, 16, false, false, 2);
            return;
        case 0x24: /* radd8 */
            gen_halving_lanes(d, a, b, 8, false, false, 0);
            return;
        case 0x25: /* rsub8 */
            gen_halving_lanes(d, a, b, 8, true, false, 0);
            return;
        case 0x26: /* raddw */
            gen_halving_lanes(d, a, b, 32, false, false, 0);
            return;
        case 0x27: /* rsubw */
            gen_halving_lanes(d, a, b, 32, true, false, 0);
            return;
        case 0x28: /* uradd16 */
            gen_halving_lanes(d, a, b, 16, false, true, 0);
            return;
        case 0x29: /* ursub16 */
            gen_halving_lanes(d, a, b, 16, true, true, 0);
            return;
        case 0x2a: /* urcras16 */
            gen_halving_lanes(d, a, b, 16, false, true, 1);
            return;
        case 0x2b: /* urcrsa16 */
            gen_halving_lanes(d, a, b, 16, false, true, 2);
            return;
        case 0x2c: /* uradd8 */
            gen_halving_lanes(d, a, b, 8, false, true, 0);
            return;
        case 0x2d: /* ursub8 */
            gen_halving_lanes(d, a, b, 8, true, true, 0);
            return;
        case 0x2e: /* uraddw */
            gen_halving_lanes(d, a, b, 32, false, true, 0);
            return;
        case 0x2f: /* ursubw */
            gen_halving_lanes(d, a, b, 32, true, true, 0);
            return;
        case 0x30: /* add16 */
            gen_wrap_lanes(d, a, b, 16, false, 0);
            return;
        case 0x31: /* sub16 */
            gen_wrap_lanes(d, a, b, 16, true, 0);
            return;
        case 0x32: /* cras16 */
            gen_wrap_lanes(d, a, b, 16, false, 1);
            return;
        case 0x33: /* crsa16 */
            gen_wrap_lanes(d, a, b, 16, false, 2);
            return;
        case 0x34: /* add8 */
            gen_wrap_lanes(d, a, b, 8, false, 0);
            return;
        case 0x35: /* sub8 */
            gen_wrap_lanes(d, a, b, 8, true, 0);
            return;
        case 0x36: /* bitrev */
        case 0x37: /* bitrevi */
            {
                TCGv sh = tcg_temp_new();
                if (sub == 0x37) {
                    tcg_gen_movi_i32(sh, 31 - rb);
                } else {
                    TCGv thirtyone = tcg_temp_new();
                    tcg_gen_andi_i32(sh, b, 0x1f);
                    tcg_gen_movi_i32(thirtyone, 31);
                    tcg_gen_sub_i32(sh, thirtyone, sh);
                }
                gen_bitrev(d, a, sh);
                return;
            }
        case 0x38: case 0x39: /* smmul, smmul.u */
            gen_msw(d, a, b, true, sub == 0x39);
            return;
        case 0x3a: case 0x3b: /* kmmac, kmmac.u */
            gen_msw_mac(d, a, b, d, sub == 0x3b, false, false);
            return;
        case 0x3c: case 0x3d: /* kmmsb, kmmsb.u */
            gen_msw_mac(d, a, b, d, sub == 0x3d, true, false);
            return;
        case 0x3e: case 0x3f: /* kwmmul, kwmmul.u */
            gen_msw_mac(d, a, b, NULL, sub == 0x3f, false, true);
            return;
        case 0x00: /* kadd16 */
            gen_sat_simd(d, a, b, 16, false);
            return;
        case 0x01: /* ksub16 */
            gen_sat_simd(d, a, b, 16, true);
            return;
        case 0x02: /* kcras16 */
            gen_simd_cross(d, a, b, false, false, 16);
            return;
        case 0x10: /* smbb */
            gen_half_mul(d, a, b, 0, 0);
            return;
        case 0x11: /* smbt */
            gen_half_mul(d, a, b, 0, 16);
            return;
        case 0x12: /* smtt */
            gen_half_mul(d, a, b, 16, 16);
            return;
        case 0x15: /* kmabb */
            gen_half_mul(d, a, b, 0, 0);
            return;
        case 0x16: /* kmabt */
            gen_half_mul(d, a, b, 0, 16);
            return;
        case 0x17: /* kmatt */
            gen_half_mul(d, a, b, 16, 16);
            return;
        case 0x03: /* kcrsa16 */
            gen_simd_cross(d, a, b, true, false, 16);
            return;
        case 0x04: /* kadd8 */
            gen_sat_simd(d, a, b, 8, false);
            return;
        case 0x05: /* ksub8 */
            gen_sat_simd(d, a, b, 8, true);
            return;
        case 0x08: /* ukadd16 */
            gen_sat_simd_u(d, a, b, 16, false);
            return;
        case 0x09: /* uksub16 */
            gen_sat_simd_u(d, a, b, 16, true);
            return;
        case 0x0a: /* ukcras16 */
            gen_simd_cross(d, a, b, false, true, 16);
            return;
        case 0x0b: /* ukcrsa16 */
            gen_simd_cross(d, a, b, true, true, 16);
            return;
        case 0x0c: /* ukadd8 */
            gen_sat_simd_u(d, a, b, 8, false);
            return;
        case 0x0d: /* uksub8 */
            gen_sat_simd_u(d, a, b, 8, true);
            return;
        case 0x0f: /* one-operand DSP forms */
            if (extract32(insn, 10, 5) >= 16) {
                /* insb: the low two bits of the selector are the lane. */
                tcg_gen_ext8u_i32(t, a);
                tcg_gen_shli_i32(t, t, extract32(insn, 10, 2) * 8);
                tcg_gen_mov_i32(d, t);
                return;
            }
            switch (extract32(insn, 10, 5)) {
            case 0: /* sunpkd810 */
                gen_simd_unpack(d, a, 1, 0, true);
                return;
            case 1: /* sunpkd820 */
                gen_simd_unpack(d, a, 2, 0, true);
                return;
            case 2: /* sunpkd830 */
                gen_simd_unpack(d, a, 3, 0, true);
                return;
            case 3: /* sunpkd831 */
                gen_simd_unpack(d, a, 3, 1, true);
                return;
            case 4: /* zunpkd810 */
                gen_simd_unpack(d, a, 1, 0, false);
                return;
            case 5: /* zunpkd820 */
                gen_simd_unpack(d, a, 2, 0, false);
                return;
            case 6: /* zunpkd830 */
                gen_simd_unpack(d, a, 3, 0, false);
                return;
            case 7: /* zunpkd831 */
                gen_simd_unpack(d, a, 3, 1, false);
                return;
            case 8: /* kabs16 */
                gen_sat_abs_simd(d, a, 16);
                return;
            case 12: /* kabs8 */
                gen_sat_abs_simd(d, a, 8);
                return;
            default:
                gen_reserved(dc);
                return;
            }
        default:
            gen_reserved(dc);
            return;
        }
    }
    if (grp == 3) {
        int imm = rb;

        switch (sub) {
        case 0x00: case 0x01: case 0x02: case 0x03:
        case 0x04: case 0x05: case 0x06: case 0x07:
            {
                TCGv_i64 p = tcg_temp_new_i64(), acc = tcg_temp_new_i64();
                int pos = (sub & 2) ? 16 : 0;
                bool rounded = sub & 1, mac = sub >= 4;

                gen_msw16(p, a, b, pos, rounded);
                if (mac) {
                    tcg_gen_ext_i32_i64(acc, d);
                    tcg_gen_add_i64(p, p, acc);
                    gen_sat_from_i64(d, p, 32);
                } else {
                    tcg_gen_extrl_i64_i32(d, p);
                }
                return;
            }
        case 0x08: case 0x09: case 0x0a: case 0x0b: /* pkxx16 */
            {
                TCGv_i64 v = tcg_temp_new_i64(), w = tcg_temp_new_i64();
                tcg_gen_extu_i32_i64(v, a);
                if (!(sub & 2)) {
                    tcg_gen_shri_i64(v, v, 16);
                }
                tcg_gen_andi_i64(v, v, 0xffff);
                tcg_gen_shli_i64(v, v, 16);
                tcg_gen_extu_i32_i64(w, b);
                if (!(sub & 1)) {
                    tcg_gen_shri_i64(w, w, 16);
                }
                tcg_gen_andi_i64(w, w, 0xffff);
                tcg_gen_or_i64(v, v, w);
                tcg_gen_extrl_i64_i32(d, v);
                return;
            }
        case 0x13: /* smax16 */
            gen_minmax_lanes(d, a, b, 16, false, true);
            return;
        case 0x17: /* smax8 */
            gen_minmax_lanes(d, a, b, 8, false, true);
            return;
        case 0x1b: /* umax16 */
            gen_minmax_lanes(d, a, b, 16, true, true);
            return;
        case 0x1f: /* umax8 */
            gen_minmax_lanes(d, a, b, 8, true, true);
            return;
        case 0x20: /* sra16 */
            gen_shift_lanes(d, a, b, 16, true, false);
            return;
        case 0x21: /* sra16.u */
            gen_shift_lanes(d, a, b, 16, true, true);
            return;
        case 0x22: /* srl16 */
            gen_shift_lanes(d, a, b, 16, false, false);
            return;
        case 0x23: /* srl16.u */
            gen_shift_lanes(d, a, b, 16, false, true);
            return;
        case 0x24: /* sll16 */
            gen_shift_left_lanes(d, a, b, 16);
            return;
        case 0x25: /* kslra16 / ksll16 */
            {
                TCGv sh = tcg_temp_new();
                tcg_gen_sextract_i32(sh, b, 0, 8);
                gen_sat_shift_lanes(d, a, sh, 16, false);
                return;
            }
        case 0x26: /* kslra16.u */
            {
                TCGv sh = tcg_temp_new();
                tcg_gen_sextract_i32(sh, b, 0, 8);
                gen_sat_shift_lanes(d, a, sh, 16, true);
                return;
            }
        case 0x27: /* sra.u */
            {
                TCGv sh = tcg_temp_new();
                tcg_gen_andi_i32(sh, b, 0x1f);
                gen_round_shift_lane(d, a, sh, true, true);
                return;
            }
        case 0x28: /* srai16 */
            gen_shift_lanes(d, a, tcg_constant_i32(imm), 16, true, false);
            return;
        case 0x29: /* srai16.u */
            gen_shift_lanes(d, a, tcg_constant_i32(imm), 16, true, true);
            return;
        case 0x2a: /* srli16 */
            gen_shift_lanes(d, a, tcg_constant_i32(imm), 16, false, false);
            return;
        case 0x2b: /* srli16.u */
            gen_shift_lanes(d, a, tcg_constant_i32(imm), 16, false, true);
            return;
        case 0x2c: /* slli16 */
            gen_shift_left_lanes(d, a, tcg_constant_i32(imm), 16);
            return;
        case 0x2f: /* srai.u */
            gen_round_shift_lane(d, a, tcg_constant_i32(imm), true, true);
            return;
        case 0x30: /* cmpeq16 */
            gen_compare_lanes(d, a, b, 16, false, 0);
            return;
        case 0x31: /* scmplt16 */
            gen_compare_lanes(d, a, b, 16, false, 1);
            return;
        case 0x32: /* scmple16 */
            gen_compare_lanes(d, a, b, 16, false, 2);
            return;
        case 0x33: /* smin16 */
            gen_minmax_lanes(d, a, b, 16, false, false);
            return;
        case 0x34: /* cmpeq8 */
            gen_compare_lanes(d, a, b, 8, false, 0);
            return;
        case 0x35: /* scmplt8 */
            gen_compare_lanes(d, a, b, 8, false, 1);
            return;
        case 0x36: /* scmple8 */
            gen_compare_lanes(d, a, b, 8, false, 2);
            return;
        case 0x37: /* smin8 */
            gen_minmax_lanes(d, a, b, 8, false, false);
            return;
        case 0x39: /* ucmplt16 */
            gen_compare_lanes(d, a, b, 16, true, 1);
            return;
        case 0x3a: /* ucmple16 */
            gen_compare_lanes(d, a, b, 16, true, 2);
            return;
        case 0x3b: /* umin16 */
            gen_minmax_lanes(d, a, b, 16, true, false);
            return;
        case 0x3d: /* ucmplt8 */
            gen_compare_lanes(d, a, b, 8, true, 1);
            return;
        case 0x3e: /* ucmple8 */
            gen_compare_lanes(d, a, b, 8, true, 2);
            return;
        case 0x3f: /* umin8 */
            gen_minmax_lanes(d, a, b, 8, true, false);
            return;
        case 0x11: /* sclip16 */
            gen_sat_clip16(d, a, imm, false);
            return;
        case 0x19: /* uclip16 */
            gen_sat_clip16(d, a, imm, true);
            return;
        case 0x2d: /* kslli16 */
            gen_sat_shl_imm(d, a, imm, 16);
            return;
        case 0x2e: /* kslli */
            gen_sat_shl_imm(d, a, imm, 32);
            return;
        default:
            gen_reserved(dc);
            return;
        }
    }
    if (grp >= 8 && grp <= 0xb && sub == 0x14) {
        TCGv hi = tcg_temp_new(), x = tcg_temp_new(), y = tcg_temp_new();
        bool cross = grp & 1, uns = grp & 2;
        int hi_bpos = cross ? 0 : 16, lo_bpos = cross ? 16 : 0;

        if (uns) {
            tcg_gen_extract_i32(x, a, 16, 16);
            tcg_gen_extract_i32(y, b, hi_bpos, 16);
            tcg_gen_mul_i32(hi, x, y);
            tcg_gen_extract_i32(x, a, 0, 16);
            tcg_gen_extract_i32(y, b, lo_bpos, 16);
            tcg_gen_mul_i32(d, x, y);
        } else {
            gen_half_mul(hi, a, b, 16, hi_bpos);
            gen_half_mul(d, a, b, 0, lo_bpos);
        }
        tcg_gen_mov_i32(cpu_R[(rt + 1) & 31], hi);
        return;
    }
    if (grp != 0) {
        gen_reserved(dc);
        return;
    }

    switch (sub) {
    case 0x0c: /* bse */
    case 0x0d: /* bsp */
        {
            TCGv_i64 pair = tcg_temp_new_i64();

            gen_helper_bitstream(pair, tcg_env, a, b, d,
                                 tcg_constant_i32(sub == 0x0d));
            tcg_gen_extr_i64_i32(d, b, pair);
            return;
        }
    case 0x1a: /* kslraw / ksll */
    case 0x1b: /* kslraw.u */
        {
            TCGv sh = tcg_temp_new();

            tcg_gen_sextract_i32(sh, b, 0, 8);
            gen_sat_shift_lanes(d, a, sh, 32, sub == 0x1b);
            return;
        }
    case 0x32: /* smal: pair[ra] + rb.H * rb.L */
        {
            TCGv h = tcg_temp_new(), l = tcg_temp_new();
            TCGv_i64 prod = tcg_temp_new_i64(), acc = tcg_temp_new_i64();

            tcg_gen_sextract_i32(h, b, 16, 16);
            tcg_gen_sextract_i32(l, b, 0, 16);
            tcg_gen_mul_i32(t, h, l);
            tcg_gen_ext_i32_i64(prod, t);
            tcg_gen_concat_i32_i64(acc, cpu_R[ra], cpu_R[(ra + 1) & 31]);
            tcg_gen_add_i64(prod, acc, prod);
            tcg_gen_extr_i64_i32(cpu_R[rt], cpu_R[(rt + 1) & 31], prod);
            return;
        }
    case 0x38: case 0x39: case 0x3a: case 0x3b:
    case 0x3c: case 0x3d: case 0x3e: case 0x3f:
        {
            static const int ops[8] = { 1, 2, 3, 8, 5, 6, 7, 9 };

            gen_alu64_op(d, cpu_R[(rt + 1) & 31], a,
                         cpu_R[(ra + 1) & 31], b,
                         cpu_R[(rb + 1) & 31], ops[sub - 0x38]);
            return;
        }
    case 0x0e: /* ffb */
        gen_find_byte(d, a, b, 0);
        return;
    case 0x0f: /* ffmism */
        gen_find_byte(d, a, b, 2);
        return;
    case 0x17: /* ffzmism */
        gen_find_byte(d, a, b, 3);
        return;
    case 0x30: /* add64 */
    case 0x34: /* sub64 */
        gen_alu64(cpu_R[rt], cpu_R[(rt + 1) & 31], a,
                  cpu_R[(ra + 1) & 31], b, cpu_R[(rb + 1) & 31],
                  sub == 0x34);
        return;
    case 0x00:
        tcg_gen_smax_i32(d, a, b);
        break;
    case 0x18: /* kaddw: signed saturating word add */
        gen_sat_addsub(d, a, b, 32, false);
        return;
    case 0x19: /* ksubw: signed saturating word subtract */
        gen_sat_addsub(d, a, b, 32, true);
        return;
    case 0x01:
        tcg_gen_smin_i32(d, a, b);
        break;
    case 0x02: /* ave: (a + b + 1) >> 1 in 33 bits */
        {
            TCGv_i64 x = tcg_temp_new_i64(), y = tcg_temp_new_i64();
            tcg_gen_ext_i32_i64(x, a);
            tcg_gen_ext_i32_i64(y, b);
            tcg_gen_add_i64(x, x, y);
            tcg_gen_addi_i64(x, x, 1);
            tcg_gen_sari_i64(x, x, 1);
            tcg_gen_extrl_i64_i32(d, x);
        }
        break;
    case 0x03:
        tcg_gen_abs_i32(d, a);
        break;
    case 0x04: /* clips: clamp to [-2^imm, 2^imm - 1] */
        tcg_gen_smin_i32(t, a, tcg_constant_i32((1u << rb) - 1));
        tcg_gen_smax_i32(d, t, tcg_constant_i32(-(1 << rb)));
        break;
    case 0x05: /* clip: clamp to [0, 2^imm - 1] */
        tcg_gen_smin_i32(t, a, tcg_constant_i32((1u << rb) - 1));
        tcg_gen_smax_i32(d, t, tcg_constant_i32(0));
        break;
    case 0x06:
        tcg_gen_not_i32(t, a);
        tcg_gen_clzi_i32(d, t, 32);
        break;
    case 0x07:
        tcg_gen_clzi_i32(d, a, 32);
        break;
    case 0x08:
        tcg_gen_ori_i32(d, a, 1u << rb);
        break;
    case 0x09:
        tcg_gen_andi_i32(d, a, ~(1u << rb));
        break;
    case 0x0a:
        tcg_gen_xori_i32(d, a, 1u << rb);
        break;
    case 0x0b:
        tcg_gen_extract_i32(d, a, rb, 1);
        break;
    case 0x20: /* mfusr */
    case 0x21: /* mtusr */
        {
            int group = extract32(insn, 10, 5);
            int usr = extract32(insn, 15, 5);
            bool to = sub == 0x21;

            if (group == 0 && usr < 4) {
                if (to) {
                    tcg_gen_mov_i32(cpu_D[usr], d);
                } else {
                    tcg_gen_mov_i32(d, cpu_D[usr]);
                }
            } else if (group == 0 && usr == 31) {
                if (to) {
                    tcg_gen_mov_i32(cpu_pc, d);
                    dc->base.is_jmp = DISAS_JUMP;
                } else {
                    tcg_gen_movi_i32(d, dc->pc);
                }
            } else if (!to) {
                tcg_gen_movi_i32(d, 0);
            }
        }
        break;
    case 0x24:
        tcg_gen_mul_i32(d, a, b);
        break;
    case 0x28: /* mults64 */
    case 0x29: /* mult64 */
        gen_mul64(outer_p, a, b, sub == 0x28);
        tcg_gen_extr_i64_i32(cpu_D[2 * dt], cpu_D[2 * dt + 1], outer_p);
        break;
    case 0x2a: /* madds64 */
    case 0x2b: /* madd64 */
    case 0x2c: /* msubs64 */
    case 0x2d: /* msub64 */
        gen_mul64(outer_p, a, b, !(sub & 1));
        tcg_gen_concat_i32_i64(outer_acc, cpu_D[2 * dt], cpu_D[2 * dt + 1]);
        if (sub < 0x2c) {
            tcg_gen_add_i64(outer_acc, outer_acc, outer_p);
        } else {
            tcg_gen_sub_i64(outer_acc, outer_acc, outer_p);
        }
        tcg_gen_extr_i64_i32(cpu_D[2 * dt], cpu_D[2 * dt + 1], outer_acc);
        break;
    case 0x2e: /* divs */
    case 0x2f: /* div */
        tcg_gen_movi_i32(cpu_pc, dc->pc);
        if (sub == 0x2e) {
            gen_helper_divsr(outer_p, tcg_env, a, b);
        } else {
            gen_helper_divr(outer_p, tcg_env, a, b);
        }
        tcg_gen_extr_i64_i32(cpu_D[2 * dt], cpu_D[2 * dt + 1], outer_p);
        break;
    case 0x31: /* mult32 */
        tcg_gen_mul_i32(cpu_D[2 * dt], a, b);
        break;
    case 0x33: /* madd32 */
        tcg_gen_mul_i32(t, a, b);
        tcg_gen_add_i32(cpu_D[2 * dt], cpu_D[2 * dt], t);
        break;
    case 0x35: /* msub32 */
        tcg_gen_mul_i32(t, a, b);
        tcg_gen_sub_i32(cpu_D[2 * dt], cpu_D[2 * dt], t);
        break;
    default:
        gen_reserved(dc);
        break;
    }
}

static void gen_mem(DisasContext *dc, uint32_t insn)
{
    int rt = extract32(insn, 20, 5);
    int ra = extract32(insn, 15, 5);
    int rb = extract32(insn, 10, 5);
    int sv = extract32(insn, 8, 2);
    int sub = extract32(insn, 0, 6);
    TCGv off = tcg_temp_new();
    int uidx = MMU_IDX_USER |
               (FIELD_EX32(dc->tbflags, TBFLAGS, DT) ? MMU_IDX_XLATE : 0);

    tcg_gen_shli_i32(off, cpu_R[rb], sv);

    switch (sub) {
    case 0x03: case 0x07: case 0x0b: case 0x0f: /* ld, ld.bi, sd, sd.bi */
        {
            TCGv addr = tcg_temp_new(), next = tcg_temp_new();
            TCGv hi = tcg_temp_new();
            bool store = sub & 8, bi = sub & 4;
            int lo_reg = dc->be ? (rt + 1) & 31 : rt;
            int hi_reg = dc->be ? rt : (rt + 1) & 31;

            if (bi) {
                tcg_gen_mov_i32(addr, cpu_R[ra]);
            } else {
                tcg_gen_add_i32(addr, cpu_R[ra], off);
            }
            tcg_gen_addi_i32(next, addr, 4);
            if (store) {
                gen_st(dc, cpu_R[lo_reg], addr, MO_UL, dc->mem_idx);
                gen_st(dc, cpu_R[hi_reg], next, MO_UL, dc->mem_idx);
            } else {
                gen_ld(dc, cpu_R[lo_reg], addr, MO_UL, dc->mem_idx);
                gen_ld(dc, hi, next, MO_UL, dc->mem_idx);
                tcg_gen_mov_i32(cpu_R[hi_reg], hi);
            }
            if (bi) {
                tcg_gen_add_i32(cpu_R[ra], cpu_R[ra], off);
            }
        }
        break;
    case 0x00: gen_ldst(dc, false, MO_UB, rt, cpu_R[ra], off, false, dc->mem_idx); break;
    case 0x01: gen_ldst(dc, false, MO_UW, rt, cpu_R[ra], off, false, dc->mem_idx); break;
    case 0x02: gen_ldst(dc, false, MO_UL, rt, cpu_R[ra], off, false, dc->mem_idx); break;
    case 0x04: gen_ldst(dc, false, MO_UB, rt, cpu_R[ra], off, true, dc->mem_idx); break;
    case 0x05: gen_ldst(dc, false, MO_UW, rt, cpu_R[ra], off, true, dc->mem_idx); break;
    case 0x06: gen_ldst(dc, false, MO_UL, rt, cpu_R[ra], off, true, dc->mem_idx); break;
    case 0x08: gen_ldst(dc, true, MO_UB, rt, cpu_R[ra], off, false, dc->mem_idx); break;
    case 0x09: gen_ldst(dc, true, MO_UW, rt, cpu_R[ra], off, false, dc->mem_idx); break;
    case 0x0a: gen_ldst(dc, true, MO_UL, rt, cpu_R[ra], off, false, dc->mem_idx); break;
    case 0x0c: gen_ldst(dc, true, MO_UB, rt, cpu_R[ra], off, true, dc->mem_idx); break;
    case 0x0d: gen_ldst(dc, true, MO_UW, rt, cpu_R[ra], off, true, dc->mem_idx); break;
    case 0x0e: gen_ldst(dc, true, MO_UL, rt, cpu_R[ra], off, true, dc->mem_idx); break;
    case 0x10: gen_ldst(dc, false, MO_SB, rt, cpu_R[ra], off, false, dc->mem_idx); break;
    case 0x11: gen_ldst(dc, false, MO_SW, rt, cpu_R[ra], off, false, dc->mem_idx); break;
    case 0x13: break; /* dpref */
    case 0x14: gen_ldst(dc, false, MO_SB, rt, cpu_R[ra], off, true, dc->mem_idx); break;
    case 0x15: gen_ldst(dc, false, MO_SW, rt, cpu_R[ra], off, true, dc->mem_idx); break;
    case 0x18: /* llw */
        {
            TCGv addr = tcg_temp_new(), val = tcg_temp_new();
            tcg_gen_add_i32(addr, cpu_R[ra], off);
            gen_ld(dc, val, addr, MO_UL | MO_ALIGN, dc->mem_idx);
            tcg_gen_mov_i32(cpu_lock_addr, addr);
            tcg_gen_mov_i32(cpu_lock_val, val);
            tcg_gen_mov_i32(cpu_R[rt], val);
        }
        break;
    case 0x19: /* scw: rt = 1 on success, 0 on failure */
        {
            TCGv addr = tcg_temp_new(), old = tcg_temp_new();
            TCGLabel *fail = gen_new_label(), *done = gen_new_label();

            tcg_gen_add_i32(addr, cpu_R[ra], off);
            tcg_gen_brcond_i32(TCG_COND_NE, addr, cpu_lock_addr, fail);
            tcg_gen_atomic_cmpxchg_i32(old, addr, cpu_lock_val, cpu_R[rt],
                                       dc->mem_idx,
                                       MO_UL | MO_ALIGN | dc->be);
            tcg_gen_setcond_i32(TCG_COND_EQ, cpu_R[rt], old, cpu_lock_val);
            tcg_gen_br(done);
            gen_set_label(fail);
            tcg_gen_movi_i32(cpu_R[rt], 0);
            gen_set_label(done);
            tcg_gen_movi_i32(cpu_lock_addr, -1);
        }
        break;
    case 0x20: gen_ldst(dc, false, MO_UB, rt, cpu_R[ra], off, false, uidx); break;
    case 0x22: gen_ldst(dc, false, MO_UL, rt, cpu_R[ra], off, false, uidx); break;
    case 0x28: gen_ldst(dc, true, MO_UB, rt, cpu_R[ra], off, false, uidx); break;
    case 0x2a: gen_ldst(dc, true, MO_UL, rt, cpu_R[ra], off, false, uidx); break;
    default:
        gen_reserved(dc);
        break;
    }
}

/*
 * CCTL subtypes are maintenance operations or cache tag/data accesses.
 * This CPU model has no caches, so maintenance is a no-op and tag/data
 * reads return zero.  Every form is gated as privileged, as the read forms
 * already were and as Linux's kernel-only use implies; that includes the
 * page-table writeback form (l1d_va_wb, subtype 0x09).  The level operand
 * (bit 10) selects one level or all levels; it makes no difference without
 * cache state.
 */
static void gen_cctl(DisasContext *dc, uint32_t insn)
{
    int rt = extract32(insn, 20, 5);
    int sub = extract32(insn, 5, 5);

    if (!check_priv(dc)) {
        return;
    }

    switch (sub) {
    case 0x03: case 0x04: case 0x13: case 0x14: /* *_ix_rtag / *_ix_rwd */
        tcg_gen_movi_i32(cpu_R[rt], 0);
        break;
    default:
        /* Invalidate, writeback, fill/lock, and tag/data writes. */
        break;
    }
}

static void gen_misc(DisasContext *dc, uint32_t insn)
{
    int rt = extract32(insn, 20, 5);
    int ra = extract32(insn, 15, 5);
    int sr = extract32(insn, 10, 10);
    uint32_t swid = extract32(insn, 5, 15);
    TCGv a = cpu_R[ra], b = cpu_R[extract32(insn, 10, 5)];

    switch (extract32(insn, 0, 5)) {
    case 0x10: /* bpick: rc selects bits of ra or rb */
        {
            TCGv rc = tcg_temp_new(), t = tcg_temp_new(), u = tcg_temp_new();
            tcg_gen_mov_i32(rc, cpu_R[extract32(insn, 5, 5)]);
            tcg_gen_and_i32(t, rc, a);
            tcg_gen_not_i32(u, rc);
            tcg_gen_and_i32(u, u, b);
            tcg_gen_or_i32(cpu_R[rt], t, u);
        }
        break;
    case 0x00: /* standby */
        if (!dc->user) {
            tcg_gen_movi_i32(cpu_pc, dc->pc + 4);
            gen_helper_standby(tcg_env);
            dc->base.is_jmp = DISAS_NORETURN;
        }
        break;
    case 0x01: /* cctl */
        gen_cctl(dc, insn);
        break;
    case 0x02: /* mfsr */
        if (check_priv(dc)) {
            gen_helper_mfsr(cpu_R[rt], tcg_env, tcg_constant_i32(sr));
        }
        break;
    case 0x03: /* mtsr, setend, setgie */
        if (extract32(insn, 5, 2) == 0) {
            if (check_priv(dc)) {
                gen_helper_mtsr(tcg_env, tcg_constant_i32(sr), cpu_R[rt]);
                dc->base.is_jmp = DISAS_EXIT;
            }
        } else {
            int bit = extract32(insn, 5, 1) ? R_PSW_BE_SHIFT : R_PSW_GIE_SHIFT;
            TCGv psw = tcg_temp_new();

            if (bit == R_PSW_GIE_SHIFT && !check_priv(dc)) {
                break;
            }
            gen_helper_mfsr(psw, tcg_env, tcg_constant_i32(SR_PSW));
            tcg_gen_deposit_i32(psw, psw, tcg_constant_i32(rt & 1), bit, 1);
            gen_helper_mtsr(tcg_env, tcg_constant_i32(SR_PSW), psw);
            dc->base.is_jmp = DISAS_EXIT;
        }
        break;
    case 0x04: /* iret */
        if (check_priv(dc)) {
            gen_helper_iret(tcg_env);
            dc->base.is_jmp = DISAS_EXIT_JUMP;
        }
        break;
    case 0x05: /* trap */
        gen_raise(dc, VEC_GENERAL, ETYPE_TRAP | (swid << R_ITYPE_SWID_SHIFT));
        break;
    case 0x06: /* teqz */
    case 0x07: /* tnez */
        {
            TCGLabel *skip = gen_new_label();
            tcg_gen_brcondi_i32((insn & 1) ? TCG_COND_EQ : TCG_COND_NE,
                                cpu_R[rt], 0, skip);
            tcg_gen_movi_i32(cpu_pc, dc->pc);
            gen_helper_raise(tcg_env, tcg_constant_i32(VEC_GENERAL),
                             tcg_constant_i32(ETYPE_TRAP |
                                              (swid << R_ITYPE_SWID_SHIFT)),
                             tcg_constant_i32(0));
            gen_set_label(skip);
        }
        break;
    case 0x08: /* dsb */
    case 0x09: /* isb */
    case 0x0c: /* msync */
    case 0x0d: /* isync */
        break;
    case 0x0a: /* break */
        gen_raise(dc, VEC_DEBUG, swid << R_ITYPE_SWID_SHIFT);
        break;
    case 0x0b: /* syscall */
        gen_raise(dc, VEC_SYSCALL, swid << R_ITYPE_SWID_SHIFT);
        break;
    case 0x0e: /* tlbop */
        if (!check_priv(dc)) {
            break;
        }
        if (extract32(insn, 5, 5) == 5) {
            gen_helper_tlbop_probe(cpu_R[rt], tcg_env, cpu_R[ra]);
        } else {
            gen_helper_tlbop(tcg_env, cpu_R[ra],
                             tcg_constant_i32(extract32(insn, 5, 5)));
            dc->base.is_jmp = DISAS_EXIT;
        }
        break;
    default:
        gen_reserved(dc);
        break;
    }
}

/* Set or clear PSW.IT/DT for the dtiton/dtitoff forms of jr/jral. */
static void gen_dtit(int dtit, bool on)
{
    uint32_t mask = 0;
    TCGv psw = tcg_temp_new();

    if (dtit & 1) {
        mask |= R_PSW_IT_MASK;
    }
    if (dtit & 2) {
        mask |= R_PSW_DT_MASK;
    }
    gen_helper_mfsr(psw, tcg_env, tcg_constant_i32(SR_PSW));
    if (on) {
        tcg_gen_ori_i32(psw, psw, mask);
    } else {
        tcg_gen_andi_i32(psw, psw, ~mask);
    }
    gen_helper_mtsr(tcg_env, tcg_constant_i32(SR_PSW), psw);
}

static void gen_jreg(DisasContext *dc, uint32_t insn)
{
    int rt = extract32(insn, 20, 5);
    int rb = extract32(insn, 10, 5);
    int dtit = extract32(insn, 8, 2);
    int sub = extract32(insn, 0, 5);
    TCGv dest = tcg_temp_new();

    if (sub > 3) {
        gen_reserved(dc);
        return;
    }
    if (dtit && !check_priv(dc)) {
        return;
    }
    tcg_gen_mov_i32(dest, cpu_R[rb]);
    if (sub & 1) {
        tcg_gen_movi_i32(cpu_R[rt], dc->pc + 4);
    }
    if (sub & 2) {
        TCGLabel *l = gen_new_label();
        tcg_gen_brcondi_i32(TCG_COND_EQ, dest, 0, l);
        tcg_gen_mov_i32(cpu_pc, dest);
        tcg_gen_lookup_and_goto_ptr();
        gen_set_label(l);
        gen_goto_tb(dc, 0, dc->pc + 4);
        return;
    }
    if (dtit) {
        gen_dtit(dtit, sub & 1);
        tcg_gen_mov_i32(cpu_pc, dest);
        dc->base.is_jmp = DISAS_EXIT_JUMP;
        return;
    }
    tcg_gen_mov_i32(cpu_pc, dest);
    dc->base.is_jmp = DISAS_JUMP;
}

/* FPU loads and stores: CP0 FLS/FSS/FLD/FSD, both indexed and immediate. */
static void gen_fpu_memop(DisasContext *dc, TCGv addr, TCGv base, TCGv off,
                          int rt, bool store, bool dbl, bool post)
{
    TCGv addr_hi = tcg_temp_new();

    tcg_gen_addi_i32(addr_hi, addr, 4);
    if (dbl) {
        /* Andes FPU double memory order: low word first, as the simulator. */
        if (store) {
            gen_st(dc, cpu_F[2 * rt + 1], addr, MO_UL, dc->mem_idx);
            gen_st(dc, cpu_F[2 * rt], addr_hi, MO_UL, dc->mem_idx);
        } else {
            gen_ld(dc, cpu_F[2 * rt + 1], addr, MO_UL, dc->mem_idx);
            gen_ld(dc, cpu_F[2 * rt], addr_hi, MO_UL, dc->mem_idx);
        }
    } else if (store) {
        gen_st(dc, cpu_F[rt], addr, MO_UL, dc->mem_idx);
    } else {
        gen_ld(dc, cpu_F[rt], addr, MO_UL, dc->mem_idx);
    }
    if (post) {
        tcg_gen_add_i32(base, base, off);
    }
}

static void gen_fpu_imm_mem(DisasContext *dc, uint32_t insn, bool store,
                            bool dbl)
{
    int rt = extract32(insn, 20, 5);
    int ra = extract32(insn, 15, 5);
    bool bi = extract32(insn, 12, 1);
    int32_t imm = sextract32(insn, 0, bi ? 12 : 15) << 2;
    TCGv addr = tcg_temp_new();
    TCGv off = tcg_constant_i32(imm);

    if (bi) {
        tcg_gen_mov_i32(addr, cpu_R[ra]);
    } else {
        tcg_gen_add_i32(addr, cpu_R[ra], off);
    }
    gen_fpu_memop(dc, addr, cpu_R[ra], off, rt, store, dbl, bi);
}

static void gen_fpu_index_mem(DisasContext *dc, uint32_t insn, bool store,
                              bool dbl)
{
    int rt = extract32(insn, 20, 5);
    int ra = extract32(insn, 15, 5);
    int rb = extract32(insn, 10, 5);
    int shift = extract32(insn, 8, 2);
    bool bi = extract32(insn, 7, 1);
    TCGv addr = tcg_temp_new();
    TCGv off = tcg_temp_new();

    tcg_gen_shli_i32(off, cpu_R[rb], shift);
    if (bi) {
        tcg_gen_mov_i32(addr, cpu_R[ra]);
    } else {
        tcg_gen_add_i32(addr, cpu_R[ra], off);
    }
    gen_fpu_memop(dc, addr, cpu_R[ra], off, rt, store, dbl, bi);
}

/* CP0 FPU arithmetic, moves and comparisons (OP6 0x35). */
/*
 * fmfdr and fmtdr move a double to or from an even general-register pair.
 * Byte order decides which half lands in the lower-numbered register.
 */
static void gen_fpu_move_dr(DisasContext *dc, int rt, int fd, bool to_fpu)
{
    int lo = rt & ~1;

    for (int i = 0; i < 2; i++) {
        TCGv_i32 high = tcg_constant_i32((i == 0) == (dc->be == MO_BE));
        TCGv_i32 reg = tcg_constant_i32(fd);

        if (to_fpu) {
            gen_helper_fpu_mt_word(tcg_env, cpu_R[lo + i], reg, high);
        } else {
            gen_helper_fpu_mf_word(cpu_R[lo + i], tcg_env, reg, high);
        }
    }
}

static void gen_fpu_cop(DisasContext *dc, uint32_t insn)
{
    int sub = insn & 0xf;
    int rt = extract32(insn, 20, 5);
    int ra = extract32(insn, 15, 5);
    int rb = extract32(insn, 10, 5);
    int sel = extract32(insn, 6, 4);
    int xrsel = extract32(insn, 10, 5);

    switch (sub) {
    case 0: /* FS1 */
        if (sel == 0xf) {
            gen_helper_fpu_sp2(tcg_env, tcg_constant_i32(FPU_SP_F2OP),
                               tcg_constant_i32(rt), tcg_constant_i32(ra),
                               tcg_constant_i32(xrsel));
        } else {
            gen_helper_fpu_sp3(tcg_env, tcg_constant_i32(sel),
                               tcg_constant_i32(rt), tcg_constant_i32(ra),
                               tcg_constant_i32(rb));
        }
        break;
    case 1: /* MFCP */
        if (sel == FPU_MOVE_DR) {
            gen_fpu_move_dr(dc, rt, ra, false);
        } else {
            TCGv val = tcg_temp_new();
            int op = sel == 0xc ? FPU_MOVE_XR : sel;

            gen_helper_fpu_mf(val, tcg_env, tcg_constant_i32(op),
                              tcg_constant_i32(sel == 0xc ? xrsel : ra));
            tcg_gen_mov_i32(cpu_R[rt], val);
        }
        break;
    case 2:
        gen_fpu_index_mem(dc, insn, false, false);
        break;
    case 3:
        gen_fpu_index_mem(dc, insn, false, true);
        break;
    case 4: /* FS2 */
        gen_helper_fpu_cmp_s(tcg_env, tcg_constant_i32(sel),
                             tcg_constant_i32(rt), tcg_constant_i32(ra),
                             tcg_constant_i32(rb));
        break;
    case 8: /* FD1 */
        if (sel == 0xf) {
            gen_helper_fpu_dp2(tcg_env, tcg_constant_i32(FPU_SP_F2OP),
                               tcg_constant_i32(rt), tcg_constant_i32(ra),
                               tcg_constant_i32(xrsel));
        } else {
            gen_helper_fpu_dp3(tcg_env, tcg_constant_i32(sel),
                               tcg_constant_i32(rt), tcg_constant_i32(ra),
                               tcg_constant_i32(rb));
        }
        break;
    case 9: /* MTCP */
        if (sel == FPU_MOVE_DR) {
            gen_fpu_move_dr(dc, rt, ra, true);
        } else {
            gen_helper_fpu_mt(tcg_env, tcg_constant_i32(sel == 0xc ?
                              FPU_MOVE_XR : sel), cpu_R[rt],
                              tcg_constant_i32(sel == 0xc ? xrsel : ra));
        }
        break;
    case 0xa:
        gen_fpu_index_mem(dc, insn, true, false);
        break;
    case 0xb:
        gen_fpu_index_mem(dc, insn, true, true);
        break;
    case 0xc: /* FD2 */
        gen_helper_fpu_cmp_d(tcg_env, tcg_constant_i32(sel),
                             tcg_constant_i32(rt), tcg_constant_i32(ra),
                             tcg_constant_i32(rb));
        break;
    default:
        gen_reserved(dc);
        break;
    }
}

static void decode32(DisasContext *dc, uint32_t insn)
{
    int rt = extract32(insn, 20, 5);
    int ra = extract32(insn, 15, 5);
    int32_t imm15s = sext(insn, 15);
    uint32_t imm15u = insn & 0x7fff;
    uint32_t pc = dc->pc;

    switch (extract32(insn, 25, 6)) {
    case 0x00: gen_ldst_imm(dc, false, MO_UB, rt, ra, imm15s, false); break;
    case 0x01: gen_ldst_imm(dc, false, MO_UW, rt, ra, imm15s << 1, false); break;
    case 0x02: gen_ldst_imm(dc, false, MO_UL, rt, ra, imm15s << 2, false); break;
    case 0x04: gen_ldst_imm(dc, false, MO_UB, rt, ra, imm15s, true); break;
    case 0x05: gen_ldst_imm(dc, false, MO_UW, rt, ra, imm15s << 1, true); break;
    case 0x06: gen_ldst_imm(dc, false, MO_UL, rt, ra, imm15s << 2, true); break;
    case 0x08: gen_ldst_imm(dc, true, MO_UB, rt, ra, imm15s, false); break;
    case 0x09: gen_ldst_imm(dc, true, MO_UW, rt, ra, imm15s << 1, false); break;
    case 0x0a: gen_ldst_imm(dc, true, MO_UL, rt, ra, imm15s << 2, false); break;
    case 0x0c: gen_ldst_imm(dc, true, MO_UB, rt, ra, imm15s, true); break;
    case 0x0d: gen_ldst_imm(dc, true, MO_UW, rt, ra, imm15s << 1, true); break;
    case 0x0e: gen_ldst_imm(dc, true, MO_UL, rt, ra, imm15s << 2, true); break;
    case 0x10: gen_ldst_imm(dc, false, MO_SB, rt, ra, imm15s, false); break;
    case 0x11: gen_ldst_imm(dc, false, MO_SW, rt, ra, imm15s << 1, false); break;
    case 0x13: break; /* dprefi */
    case 0x14: gen_ldst_imm(dc, false, MO_SB, rt, ra, imm15s, true); break;
    case 0x15: gen_ldst_imm(dc, false, MO_SW, rt, ra, imm15s << 1, true); break;
    case 0x17: /* lbi.gp / lbsi.gp */
        gen_ldst_imm(dc, false, extract32(insn, 19, 1) ? MO_SB : MO_UB,
                     rt, R_GP, sext(insn, 19), false);
        break;
    case 0x18: /* LWC: flsi / flsi.bi */
    case 0x19: /* SWC: fssi / fssi.bi */
    case 0x1a: /* LDC: fldi / fldi.bi */
    case 0x1b: /* SDC: fsdi / fsdi.bi */
        /* binutils nds32-dis.c: CP0 is selected by bits[14:13] == 0. */
        if (extract32(insn, 13, 2)) {
            gen_raise(dc, VEC_GENERAL, ETYPE_COPROC);
        } else {
            gen_fpu_imm_mem(dc, insn, extract32(insn, 25, 1),
                            extract32(insn, 26, 1));
        }
        break;
    case 0x1c:
        gen_mem(dc, insn);
        break;
    case 0x1d:
        gen_lsmw(dc, insn);
        break;
    case 0x1e: /* lhi.gp, lhsi.gp, shi.gp, lwi.gp, swi.gp */
        switch (extract32(insn, 18, 2)) {
        case 0:
            gen_ldst_imm(dc, false, MO_UW, rt, R_GP, sext(insn, 18) << 1, false);
            break;
        case 1:
            gen_ldst_imm(dc, false, MO_SW, rt, R_GP, sext(insn, 18) << 1, false);
            break;
        case 2:
            gen_ldst_imm(dc, true, MO_UW, rt, R_GP, sext(insn, 18) << 1, false);
            break;
        case 3:
            gen_ldst_imm(dc, extract32(insn, 17, 1), MO_UL, rt, R_GP,
                         sext(insn, 17) << 2, false);
            break;
        }
        break;
    case 0x1f: /* sbi.gp / addi.gp */
        if (extract32(insn, 19, 1)) {
            tcg_gen_addi_i32(cpu_R[rt], cpu_R[R_GP], sext(insn, 19));
        } else {
            gen_ldst_imm(dc, true, MO_UB, rt, R_GP, sext(insn, 19), false);
        }
        break;
    case 0x20:
        gen_alu1(dc, insn);
        break;
    case 0x21:
        gen_alu2(dc, insn);
        break;
    case 0x22: /* movi */
        tcg_gen_movi_i32(cpu_R[rt], sext(insn, 20));
        break;
    case 0x23: /* sethi */
        tcg_gen_movi_i32(cpu_R[rt], (insn & 0xfffff) << 12);
        break;
    case 0x24: /* j / jal */
        if (extract32(insn, 24, 1)) {
            tcg_gen_movi_i32(cpu_R[R_LP], pc + 4);
        }
        gen_jump_imm(dc, pc + (sext(insn, 24) << 1));
        break;
    case 0x25:
        gen_jreg(dc, insn);
        break;
    case 0x26: /* beq / bne */
        gen_brcond(dc, extract32(insn, 14, 1) ? TCG_COND_NE : TCG_COND_EQ,
                   cpu_R[rt], cpu_R[ra], pc + (sext(insn, 14) << 1), 4);
        break;
    case 0x27:
        {
            uint32_t dest = pc + (sext(insn, 16) << 1);
            if (extract32(insn, 16, 4) == 0 &&
                extract32(insn, 20, 2) != 0) {
                TCGv target = tcg_temp_new();
                tcg_gen_movi_i32(target, dest);
                if (extract32(insn, 21, 1)) {
                    tcg_gen_mov_i32(cpu_loop_end, target);
                } else {
                    tcg_gen_mov_i32(cpu_loop_begin, target);
                }
                break;
            }
            static const TCGCond conds[8] = {
                [2] = TCG_COND_EQ, [3] = TCG_COND_NE, [4] = TCG_COND_GE,
                [5] = TCG_COND_LT, [6] = TCG_COND_GT, [7] = TCG_COND_LE,
            };
            int sub = extract32(insn, 16, 4);

            switch (sub) {
            case 2: case 3: case 4: case 5: case 6: case 7:
                gen_brcondi(dc, conds[sub], cpu_R[rt], 0, dest, 4);
                break;
            case 0xc: /* bgezal */
            case 0xd: /* bltzal */
                {
                    TCGv v = tcg_temp_new();
                    tcg_gen_mov_i32(v, cpu_R[rt]);
                    tcg_gen_movi_i32(cpu_R[R_LP], pc + 4);
                    gen_brcondi(dc, sub == 0xc ? TCG_COND_GE : TCG_COND_LT,
                                v, 0, dest, 4);
                }
                break;
            default:
                gen_reserved(dc);
                break;
            }
        }
        break;
    case 0x28:
        tcg_gen_addi_i32(cpu_R[rt], cpu_R[ra], imm15s);
        break;
    case 0x29:
        tcg_gen_subfi_i32(cpu_R[rt], imm15s, cpu_R[ra]);
        break;
    case 0x2a:
        tcg_gen_andi_i32(cpu_R[rt], cpu_R[ra], imm15u);
        break;
    case 0x2b:
        tcg_gen_xori_i32(cpu_R[rt], cpu_R[ra], imm15u);
        break;
    case 0x2c:
        tcg_gen_ori_i32(cpu_R[rt], cpu_R[ra], imm15u);
        break;
    case 0x2d: /* beqc / bnec */
        gen_brcondi(dc, extract32(insn, 19, 1) ? TCG_COND_NE : TCG_COND_EQ,
                    cpu_R[rt], sextract32(insn, 8, 11),
                    pc + (sext(insn, 8) << 1), 4);
        break;
    case 0x2e:
        tcg_gen_setcondi_i32(TCG_COND_LTU, cpu_R[rt], cpu_R[ra], imm15s);
        break;
    case 0x2f:
        tcg_gen_setcondi_i32(TCG_COND_LT, cpu_R[rt], cpu_R[ra], imm15s);
        break;
    case 0x32:
        gen_misc(dc, insn);
        break;
    case 0x35: /* FPU coprocessor 0 */
        gen_fpu_cop(dc, insn);
        break;
    case 0x33:
        tcg_gen_andi_i32(cpu_R[rt], cpu_R[ra], ~imm15u);
        break;
    case 0x38: /* SIMD: pbsad / pbsada */
        {
            int rb = extract32(insn, 10, 5);

            switch (insn & 0x3f) {
            case 0:
                gen_pbsad(cpu_R[rt], cpu_R[ra], cpu_R[rb], false);
                break;
            case 1:
                gen_pbsad(cpu_R[rt], cpu_R[ra], cpu_R[rb], true);
                break;
            default:
                gen_reserved(dc);
                break;
            }
        }
        break;
    default:
        gen_reserved(dc);
        break;
    }
}

/* 16-bit instructions */

static void decode16(DisasContext *dc, uint32_t h)
{
    uint32_t pc = dc->pc;
    int rt5 = extract32(h, 5, 5), ra5 = extract32(h, 0, 5);
    int rt4 = r45map[extract32(h, 5, 4)];
    int rt3 = extract32(h, 6, 3), ra3 = extract32(h, 3, 3), rb3 = h & 7;
    int rt38 = extract32(h, 8, 3);
    uint32_t imm5u = h & 0x1f, imm3u = h & 7;
    int32_t imm8s = sext(h, 8);

    switch (h >> 11) {
    case 0x18: /* beqz38 */
        gen_brcondi(dc, TCG_COND_EQ, cpu_R[rt38], 0, pc + (imm8s << 1), 2);
        return;
    case 0x19: /* bnez38 */
        gen_brcondi(dc, TCG_COND_NE, cpu_R[rt38], 0, pc + (imm8s << 1), 2);
        return;
    case 0x1a: /* beqs38, j8 */
        if (rt38 == 5) {
            gen_jump_imm(dc, pc + (imm8s << 1));
        } else {
            gen_brcond(dc, TCG_COND_EQ, cpu_R[rt38], cpu_R[5],
                       pc + (imm8s << 1), 2);
        }
        return;
    case 0x1b: /* bnes38, and the jr5 group */
        if (rt38 != 5) {
            gen_brcond(dc, TCG_COND_NE, cpu_R[rt38], cpu_R[5],
                       pc + (imm8s << 1), 2);
            return;
        }
        switch (extract32(h, 5, 3)) {
        case 0: /* jr5 */
        case 4: /* ret5 */
            tcg_gen_mov_i32(cpu_pc, cpu_R[ra5]);
            dc->base.is_jmp = DISAS_JUMP;
            return;
        case 1: /* jral5 */
            tcg_gen_mov_i32(cpu_pc, cpu_R[ra5]);
            tcg_gen_movi_i32(cpu_R[R_LP], pc + 2);
            dc->base.is_jmp = DISAS_JUMP;
            return;
        case 5: /* add5.pc */
            tcg_gen_addi_i32(cpu_R[ra5], cpu_R[ra5], pc);
            return;
        }
        gen_reserved(dc);
        return;
    }

    switch (h >> 9) {
    case 0x40: case 0x41: /* mov55 */
        tcg_gen_mov_i32(cpu_R[rt5], cpu_R[ra5]);
        return;
    case 0x42: case 0x43: /* movi55 */
        tcg_gen_movi_i32(cpu_R[rt5], sext(h, 5));
        return;
    case 0x44:
        tcg_gen_add_i32(cpu_R[rt4], cpu_R[rt4], cpu_R[ra5]);
        return;
    case 0x45:
        tcg_gen_sub_i32(cpu_R[rt4], cpu_R[rt4], cpu_R[ra5]);
        return;
    case 0x46:
        tcg_gen_addi_i32(cpu_R[rt4], cpu_R[rt4], imm5u);
        return;
    case 0x47:
        tcg_gen_subi_i32(cpu_R[rt4], cpu_R[rt4], imm5u);
        return;
    case 0x48:
        tcg_gen_sari_i32(cpu_R[rt4], cpu_R[rt4], imm5u);
        return;
    case 0x49:
        tcg_gen_shri_i32(cpu_R[rt4], cpu_R[rt4], imm5u);
        return;
    case 0x4a:
        tcg_gen_shli_i32(cpu_R[rt3], cpu_R[ra3], imm3u);
        return;
    case 0x4b: /* zeb33 ... fexti33 */
        switch (h & 7) {
        case 0: tcg_gen_ext8u_i32(cpu_R[rt3], cpu_R[ra3]); return;
        case 1: tcg_gen_ext16u_i32(cpu_R[rt3], cpu_R[ra3]); return;
        case 2: tcg_gen_ext8s_i32(cpu_R[rt3], cpu_R[ra3]); return;
        case 3: tcg_gen_ext16s_i32(cpu_R[rt3], cpu_R[ra3]); return;
        case 4: tcg_gen_andi_i32(cpu_R[rt3], cpu_R[ra3], 1); return;
        case 5: tcg_gen_andi_i32(cpu_R[rt3], cpu_R[ra3], 0x7ff); return;
        case 6: tcg_gen_andi_i32(cpu_R[rt3], cpu_R[rt3], 1u << ra3); return;
        case 7:
            tcg_gen_andi_i32(cpu_R[rt3], cpu_R[rt3], (2u << ra3) - 1);
            return;
        }
        break;
    case 0x4c:
        tcg_gen_add_i32(cpu_R[rt3], cpu_R[ra3], cpu_R[rb3]);
        return;
    case 0x4d:
        tcg_gen_sub_i32(cpu_R[rt3], cpu_R[ra3], cpu_R[rb3]);
        return;
    case 0x4e:
        tcg_gen_addi_i32(cpu_R[rt3], cpu_R[ra3], imm3u);
        return;
    case 0x4f:
        tcg_gen_subi_i32(cpu_R[rt3], cpu_R[ra3], imm3u);
        return;
    case 0x50: gen_ldst_imm(dc, false, MO_UL, rt3, ra3, imm3u << 2, false); return;
    case 0x51: gen_ldst_imm(dc, false, MO_UL, rt3, ra3, imm3u << 2, true); return;
    case 0x52: gen_ldst_imm(dc, false, MO_UW, rt3, ra3, imm3u << 1, false); return;
    case 0x53: gen_ldst_imm(dc, false, MO_UB, rt3, ra3, imm3u, false); return;
    case 0x54: gen_ldst_imm(dc, true, MO_UL, rt3, ra3, imm3u << 2, false); return;
    case 0x55: gen_ldst_imm(dc, true, MO_UL, rt3, ra3, imm3u << 2, true); return;
    case 0x56: gen_ldst_imm(dc, true, MO_UW, rt3, ra3, imm3u << 1, false); return;
    case 0x57: gen_ldst_imm(dc, true, MO_UB, rt3, ra3, imm3u, false); return;
    case 0x58: /* addri36.sp */
        tcg_gen_addi_i32(cpu_R[rt3], cpu_R[R_SP], (h & 0x3f) << 2);
        return;
    case 0x59: /* lwi45.fe */
        gen_ldst_imm(dc, false, MO_UL, rt4, 8, (imm5u << 2) - 128, false);
        return;
    case 0x5a: /* lwi450 */
        gen_ldst_imm(dc, false, MO_UL, rt4, ra5, 0, false);
        return;
    case 0x5b: /* swi450 */
        gen_ldst_imm(dc, true, MO_UL, rt4, ra5, 0, false);
        return;
    case 0x5c: case 0x5d: case 0x5e: case 0x5f: /* lwi37 / swi37 */
        gen_ldst_imm(dc, extract32(h, 7, 1), MO_UL, rt38, R_FP,
                     (h & 0x7f) << 2, false);
        return;
    case 0x70: /* slts45 */
        tcg_gen_setcond_i32(TCG_COND_LT, cpu_R[R_TA], cpu_R[rt4], cpu_R[ra5]);
        return;
    case 0x71: /* slt45 */
        tcg_gen_setcond_i32(TCG_COND_LTU, cpu_R[R_TA], cpu_R[rt4], cpu_R[ra5]);
        return;
    case 0x72: /* sltsi45 */
        tcg_gen_setcondi_i32(TCG_COND_LT, cpu_R[R_TA], cpu_R[rt4], imm5u);
        return;
    case 0x73: /* slti45 */
        tcg_gen_setcondi_i32(TCG_COND_LTU, cpu_R[R_TA], cpu_R[rt4], imm5u);
        return;
    case 0x74: /* beqzs8 / bnezs8 */
        gen_brcondi(dc, extract32(h, 8, 1) ? TCG_COND_NE : TCG_COND_EQ,
                    cpu_R[R_TA], 0, pc + (imm8s << 1), 2);
        return;
    case 0x75: /* break16 */
        if (h & 0x1e0) {
            break;
        }
        gen_raise(dc, VEC_DEBUG, imm5u << R_ITYPE_SWID_SHIFT);
        return;
    case 0x76: case 0x77: /* addi10.sp */
        tcg_gen_addi_i32(cpu_R[R_SP], cpu_R[R_SP], sext(h, 10));
        return;
    case 0x78: case 0x79: case 0x7a: case 0x7b: /* lwi37.sp / swi37.sp */
        gen_ldst_imm(dc, extract32(h, 7, 1), MO_UL, rt38, R_SP,
                     (h & 0x7f) << 2, false);
        return;
    case 0x7d: /* movpi45 */
        tcg_gen_movi_i32(cpu_R[rt4], imm5u + 16);
        return;
    case 0x7e: /* push25 / pop25 / movd44 */
        if (!extract32(h, 8, 1)) {
            static const int re_map[4] = { 6, 8, 10, 14 };
            int re = re_map[extract32(h, 5, 2)];
            bool pop = extract32(h, 7, 1);
            /* smw.adm $r6, [$sp], re, #0xe / lmw.bim $r6, [$sp], re, #0xe */
            uint32_t lsmw = (0x1d << 25) | (6 << 20) | (R_SP << 15) |
                            (re << 10) | (0xe << 6);

            if (pop) {
                tcg_gen_addi_i32(cpu_R[R_SP], cpu_R[R_SP], imm5u << 3);
                gen_lsmw(dc, lsmw | (1 << 2));
                tcg_gen_mov_i32(cpu_pc, cpu_R[R_LP]);
                dc->base.is_jmp = DISAS_JUMP;
            } else {
                gen_lsmw(dc, lsmw | (1 << 5) | (7 << 2));
                tcg_gen_subi_i32(cpu_R[R_SP], cpu_R[R_SP], imm5u << 3);
            }
        } else {
            int rt = extract32(h, 4, 4) * 2, ra = extract32(h, 0, 4) * 2;
            TCGv lo = tcg_temp_new(), hi = tcg_temp_new();

            tcg_gen_mov_i32(lo, cpu_R[ra]);
            tcg_gen_mov_i32(hi, cpu_R[ra + 1]);
            tcg_gen_mov_i32(cpu_R[rt], lo);
            tcg_gen_mov_i32(cpu_R[rt + 1], hi);
        }
        return;
    case 0x7f: /* neg33 ... or33 */
        switch (h & 7) {
        case 2: tcg_gen_neg_i32(cpu_R[rt3], cpu_R[ra3]); return;
        case 3: tcg_gen_not_i32(cpu_R[rt3], cpu_R[ra3]); return;
        case 4: tcg_gen_mul_i32(cpu_R[rt3], cpu_R[rt3], cpu_R[ra3]); return;
        case 5: tcg_gen_xor_i32(cpu_R[rt3], cpu_R[rt3], cpu_R[ra3]); return;
        case 6: tcg_gen_and_i32(cpu_R[rt3], cpu_R[rt3], cpu_R[ra3]); return;
        case 7: tcg_gen_or_i32(cpu_R[rt3], cpu_R[rt3], cpu_R[ra3]); return;
        }
        break;
    }
    gen_reserved(dc);
}

/* Translator glue */

static void nds32_tr_init_disas_context(DisasContextBase *dcbase,
                                        CPUState *cs)
{
    DisasContext *dc = container_of(dcbase, DisasContext, base);
    uint32_t flags = dc->base.tb->flags;

    dc->tbflags = flags;
    dc->user = FIELD_EX32(flags, TBFLAGS, USER);
    dc->mem_idx = (dc->user ? MMU_IDX_USER : 0) |
                  (FIELD_EX32(flags, TBFLAGS, DT) ? MMU_IDX_XLATE : 0);
    dc->be = FIELD_EX32(flags, TBFLAGS, BE) ? MO_BE : MO_LE;
    dc->align = FIELD_EX32(flags, TBFLAGS, UNA) ? MO_UNALN : MO_ALIGN;
}

static void nds32_tr_tb_start(DisasContextBase *db, CPUState *cs)
{
}

static void nds32_tr_insn_start(DisasContextBase *dcbase, CPUState *cs)
{
    tcg_gen_insn_start(dcbase->pc_next, 0, 0);
}

static void nds32_tr_translate_insn(DisasContextBase *dcbase, CPUState *cs)
{
    DisasContext *dc = container_of(dcbase, DisasContext, base);
    CPUNDS32State *env = cpu_env(cs);
    uint32_t pc = dc->base.pc_next;
    uint32_t insn;

    dc->pc = pc;
    insn = translator_lduw_end(env, &dc->base, pc, MO_BE);
    if (insn & 0x8000) {
        dc->base.pc_next = pc + 2;
        decode16(dc, insn);
    } else {
        insn = (insn << 16) | translator_lduw_end(env, &dc->base, pc + 2,
                                                  MO_BE);
        dc->base.pc_next = pc + 4;
        decode32(dc, insn);
    }

    /* A 32-bit insn must not straddle the end of this TB's last page. */
    if (dc->base.is_jmp == DISAS_NEXT &&
        (dc->base.pc_next & ~TARGET_PAGE_MASK) > TARGET_PAGE_SIZE - 4) {
        dc->base.is_jmp = DISAS_TOO_MANY;
    }
}

static void nds32_tr_tb_stop(DisasContextBase *dcbase, CPUState *cs)
{
    DisasContext *dc = container_of(dcbase, DisasContext, base);

    switch (dc->base.is_jmp) {
    case DISAS_NEXT:
    case DISAS_TOO_MANY:
        gen_goto_tb(dc, 0, dc->base.pc_next);
        break;
    case DISAS_JUMP:
        tcg_gen_lookup_and_goto_ptr();
        break;
    case DISAS_EXIT:
        tcg_gen_movi_i32(cpu_pc, dc->base.pc_next);
        tcg_gen_exit_tb(NULL, 0);
        break;
    case DISAS_EXIT_JUMP:
        tcg_gen_exit_tb(NULL, 0);
        break;
    case DISAS_NORETURN:
        break;
    default:
        g_assert_not_reached();
    }
}

static const TranslatorOps nds32_tr_ops = {
    .init_disas_context = nds32_tr_init_disas_context,
    .tb_start           = nds32_tr_tb_start,
    .insn_start         = nds32_tr_insn_start,
    .translate_insn     = nds32_tr_translate_insn,
    .tb_stop            = nds32_tr_tb_stop,
};

void nds32_translate_code(CPUState *cs, TranslationBlock *tb,
                          int *max_insns, vaddr pc, void *host_pc)
{
    DisasContext dc;

    translator_loop(cs, tb, max_insns, pc, host_pc, &nds32_tr_ops, &dc.base,
                    TCG_TYPE_VA);
}

void nds32_cpu_dump_state(CPUState *cs, FILE *f, int flags)
{
    CPUNDS32State *env = cpu_env(cs);

    qemu_fprintf(f, "PC=%08x PSW=%08x IPC=%08x IPSW=%08x ITYPE=%08x "
                 "EVA=%08x\n", env->pc, env->sr[SR_PSW], env->sr[SR_IPC],
                 env->sr[SR_IPSW], env->sr[SR_ITYPE], env->sr[SR_EVA]);
    for (int i = 0; i < 32; i++) {
        qemu_fprintf(f, "%4s=%08x%c", regnames[i], env->gpr[i],
                     (i % 8) == 7 ? '\n' : ' ');
    }
}

void nds32_tcg_init(void)
{
    static const char * const dnames[4] = {
        "d0.lo", "d0.hi", "d1.lo", "d1.hi"
    };

    for (int i = 0; i < 32; i++) {
        cpu_R[i] = tcg_global_mem_new_i32(tcg_env,
                                          offsetof(CPUNDS32State, gpr[i]),
                                          regnames[i]);
    }
    for (int i = 0; i < 4; i++) {
        cpu_D[i] = tcg_global_mem_new_i32(tcg_env,
                                          offsetof(CPUNDS32State, d[i]),
                                          dnames[i]);
    }
    for (int i = 0; i < 32; i++) {
        char name[8];

        snprintf(name, sizeof(name), "fs%d", i);
        cpu_F[i] = tcg_global_mem_new_i32(tcg_env,
                                          offsetof(CPUNDS32State, fpr[i]),
                                          name);
    }
    cpu_pc = tcg_global_mem_new_i32(tcg_env, offsetof(CPUNDS32State, pc),
                                    "pc");
    cpu_lock_addr = tcg_global_mem_new_i32(tcg_env,
                                           offsetof(CPUNDS32State, lock_addr),
                                           "lock_addr");
    cpu_lock_val = tcg_global_mem_new_i32(tcg_env,
                                          offsetof(CPUNDS32State, lock_val),
                                          "lock_val");
    cpu_loop_begin = tcg_global_mem_new_i32(tcg_env,
                                            offsetof(CPUNDS32State, loop_begin),
                                            "loop_begin");
    cpu_loop_end = tcg_global_mem_new_i32(tcg_env,
                                          offsetof(CPUNDS32State, loop_end),
                                          "loop_end");
    cpu_loop_count = tcg_global_mem_new_i32(tcg_env,
                                            offsetof(CPUNDS32State, loop_count),
                                            "loop_count");
}
