/*************************************************************************************//*
/
/ JON-STR 03-13-2026
/  - x86_64 code emission -- codebuf_t + all emit helpers + coc_compile skeleton
/  - Salvaged from old lang_codegen.c (pure encoding, no AST dependency)
/  - coc_compile walks IC linked list → emits machine code → returns exec pointer
/
*//*************************************************************************************/

#include "lang/lang.h"
#include "dbg/debugger.h"
#include "mm/code_heap.h"
#include "drivers/keyboard.h"
#include "task/task.h"
#include "stdlib/stdlib.h"
#include "stdlib/string.h"
#include "dbg.h"

/* ==================================================================== */
/* Code buffer                                                          */
/* ==================================================================== */

#define CODE_BUF_INIT  4096

typedef struct {
    u8  *buf;
    i32  len;
    i32  cap;
    bool oom;
} codebuf_t;

static void cb_init(codebuf_t *cb)
{
    cb->buf = (u8 *)malloc(CODE_BUF_INIT);
    cb->len = 0;
    cb->cap = CODE_BUF_INIT;
    cb->oom = !cb->buf;
}

static void cb_grow(codebuf_t *cb)
{
    if (cb->oom)
    {
        return;
    }
    i32 newcap = cb->cap * 2;
    u8 *newbuf = (u8 *)realloc(cb->buf, (size_t)newcap);
    if (!newbuf)
    {
        cb->oom = true;
        return;
    }
    cb->buf = newbuf;
    cb->cap = newcap;
}

static void emit8(codebuf_t *cb, u8 b)
{
    if (cb->oom)
    {
        return;
    }
    if (cb->len >= cb->cap)
    {
        cb_grow(cb);
        if (cb->oom)
        {
            return;
        }
    }
    cb->buf[cb->len++] = b;
}

static void emit16(codebuf_t *cb, u16 v)
{
    emit8(cb, (u8)(v & 0xFF));
    emit8(cb, (u8)(v >> 8));
}

static void emit32(codebuf_t *cb, u32 v)
{
    emit8(cb, (u8)(v & 0xFF));
    emit8(cb, (u8)((v >> 8) & 0xFF));
    emit8(cb, (u8)((v >> 16) & 0xFF));
    emit8(cb, (u8)((v >> 24) & 0xFF));
}

static void emit64(codebuf_t *cb, u64 v)
{
    emit32(cb, (u32)(v & 0xFFFFFFFF));
    emit32(cb, (u32)(v >> 32));
}

static void patch32(codebuf_t *cb, i32 offset, i32 val)
{
    cb->buf[offset + 0] = (u8)(val & 0xFF);
    cb->buf[offset + 1] = (u8)((val >> 8) & 0xFF);
    cb->buf[offset + 2] = (u8)((val >> 16) & 0xFF);
    cb->buf[offset + 3] = (u8)((val >> 24) & 0xFF);
}

/* ==================================================================== */
/* x86_64 encoding helpers (salvaged from old codegen)                  */
/* ==================================================================== */

/* Register numbers: RAX=0 RCX=1 RDX=2 RBX=3 RSP=4 RBP=5 RSI=6 RDI=7
 *                   R8=8 R9=9 R10=10 R11=11 R12=12 R13=13 R14=14 R15=15 */

static inline u8 rex(bool w, bool r, bool x, bool b)
{
    return (u8)(0x40 | (w ? 8 : 0) | (r ? 4 : 0) | (x ? 2 : 0) | (b ? 1 : 0));
}

/* push reg64 */
static void emit_push(codebuf_t *cb, int reg)
{
    if (reg >= 8)
    {
        emit8(cb, rex(false, false, false, true));
    }
    emit8(cb, (u8)(0x50 + (reg & 7)));
}

/* pop reg64 */
static void emit_pop(codebuf_t *cb, int reg)
{
    if (reg >= 8)
    {
        emit8(cb, rex(false, false, false, true));
    }
    emit8(cb, (u8)(0x58 + (reg & 7)));
}

/* mov reg64, imm64 (movabs) */
static void emit_mov_imm64(codebuf_t *cb, int reg, u64 imm)
{
    emit8(cb, rex(true, false, false, reg >= 8));
    emit8(cb, (u8)(0xB8 + (reg & 7)));
    emit64(cb, imm);
}

/* mov reg64, imm32 (sign-extended) */
static void emit_mov_imm32(codebuf_t *cb, int reg, i32 imm)
{
    emit8(cb, rex(true, false, false, reg >= 8));
    emit8(cb, 0xC7);
    emit8(cb, (u8)(0xC0 | (reg & 7)));
    emit32(cb, (u32)imm);
}

/* load reg with value -- picks i32 or i64 encoding */
static void emit_load_imm(codebuf_t *cb, int reg, i64 val)
{
    if (val >= -2147483648LL && val <= 2147483647LL)
    {
        emit_mov_imm32(cb, reg, (i32)val);
    }
    else
    {
        emit_mov_imm64(cb, reg, (u64)val);
    }
}

/* mov dst, src (64-bit) */
static void emit_mov_rr(codebuf_t *cb, int dst, int src)
{
    emit8(cb, rex(true, src >= 8, false, dst >= 8));
    emit8(cb, 0x89);
    emit8(cb, (u8)(0xC0 | ((src & 7) << 3) | (dst & 7)));
}

/* mov [rbp + disp32], reg */
static void emit_store_rbp(codebuf_t *cb, int reg, i32 disp)
{
    emit8(cb, rex(true, reg >= 8, false, false));
    emit8(cb, 0x89);
    emit8(cb, (u8)(0x85 | ((reg & 7) << 3)));
    emit32(cb, (u32)disp);
}

/* mov reg, [rbp + disp32] */
static void emit_load_rbp(codebuf_t *cb, int reg, i32 disp)
{
    emit8(cb, rex(true, reg >= 8, false, false));
    emit8(cb, 0x8B);
    emit8(cb, (u8)(0x85 | ((reg & 7) << 3)));
    emit32(cb, (u32)disp);
}

static void emit_store_rbp_sz(codebuf_t *cb, int reg, i32 disp, i64 sz)
{
    if (sz == 1)
    {
        if (reg >= 8 || reg >= 4)
        {
            emit8(cb, rex(false, reg >= 8, false, false));
        }
        emit8(cb, 0x88);
        emit8(cb, (u8)(0x85 | ((reg & 7) << 3)));
        emit32(cb, (u32)disp);
    }
    else if (sz == 2)
    {
        emit8(cb, 0x66);
        if (reg >= 8)
        {
            emit8(cb, rex(false, reg >= 8, false, false));
        }
        emit8(cb, 0x89);
        emit8(cb, (u8)(0x85 | ((reg & 7) << 3)));
        emit32(cb, (u32)disp);
    }
    else if (sz == 4)
    {
        if (reg >= 8)
        {
            emit8(cb, rex(false, reg >= 8, false, false));
        }
        emit8(cb, 0x89);
        emit8(cb, (u8)(0x85 | ((reg & 7) << 3)));
        emit32(cb, (u32)disp);
    }
    else
    {
        emit_store_rbp(cb, reg, disp);
    }
}

static void emit_load_rbp_sz(codebuf_t *cb, int reg, i32 disp, i64 sz,
                             bool sign_extend)
{
    if (sz == 1)
    {
        emit8(cb, rex(true, reg >= 8, false, false));
        emit8(cb, 0x0F);
        emit8(cb, sign_extend ? 0xBE : 0xB6);
        emit8(cb, (u8)(0x85 | ((reg & 7) << 3)));
        emit32(cb, (u32)disp);
    }
    else if (sz == 2)
    {
        emit8(cb, rex(true, reg >= 8, false, false));
        emit8(cb, 0x0F);
        emit8(cb, sign_extend ? 0xBF : 0xB7);
        emit8(cb, (u8)(0x85 | ((reg & 7) << 3)));
        emit32(cb, (u32)disp);
    }
    else if (sz == 4)
    {
        if (sign_extend)
        {
            emit8(cb, rex(true, reg >= 8, false, false));
            emit8(cb, 0x63);
            emit8(cb, (u8)(0x85 | ((reg & 7) << 3)));
            emit32(cb, (u32)disp);
        }
        else
        {
            if (reg >= 8)
            {
                emit8(cb, rex(false, reg >= 8, false, false));
            }
            emit8(cb, 0x8B);
            emit8(cb, (u8)(0x85 | ((reg & 7) << 3)));
            emit32(cb, (u32)disp);
        }
    }
    else
    {
        emit_load_rbp(cb, reg, disp);
    }
}

static i64 local_access_size(hash_class_t *cls)
{
    if (!cls)
    {
        return 8;
    }

    if (cls->ptr_stars_cnt > 0)
    {
        return 8;
    }

    if (cls->member_lst)
    {
        return 8;
    }

    if (cls->size == 1 || cls->size == 2 || cls->size == 4)
    {
        return cls->size;
    }

    return 8;
}

static bool local_access_is_signed(hash_class_t *cls)
{
    if (!cls)
    {
        return false;
    }

    if (cls->ptr_stars_cnt > 0)
    {
        return false;
    }

    if (cls->member_lst)
    {
        return false;
    }

    return type_is_signed(cls);
}

/* lea reg, [rbp + disp32] */
static void emit_lea_rbp(codebuf_t *cb, int reg, i32 disp)
{
    emit8(cb, rex(true, reg >= 8, false, false));
    emit8(cb, 0x8D);
    emit8(cb, (u8)(0x85 | ((reg & 7) << 3)));
    emit32(cb, (u32)disp);
}

/* cld -- clear direction flag */
static void emit_cld(codebuf_t *cb)
{
    emit8(cb, 0xFC);
}

/* rep movsb -- copy RCX bytes from [RSI] to [RDI] */
static void emit_rep_movsb(codebuf_t *cb)
{
    emit8(cb, 0xF3);
    emit8(cb, 0xA4);
}

/* alu reg, reg (add/sub/cmp/and/or/xor) */
static void emit_alu_rr(codebuf_t *cb, u8 opcode, int dst, int src)
{
    emit8(cb, rex(true, src >= 8, false, dst >= 8));
    emit8(cb, opcode);
    emit8(cb, (u8)(0xC0 | ((src & 7) << 3) | (dst & 7)));
}

/* sub rsp, imm32 */
static void emit_sub_rsp_imm(codebuf_t *cb, i32 imm)
{
    emit8(cb, rex(true, false, false, false));
    emit8(cb, 0x81);
    emit8(cb, 0xEC);
    emit32(cb, (u32)imm);
}

/* add rsp, imm32 */
static void emit_add_rsp_imm(codebuf_t *cb, i32 imm)
{
    emit8(cb, rex(true, false, false, false));
    emit8(cb, 0x81);
    emit8(cb, 0xC4);
    emit32(cb, (u32)imm);
}

/* and rsp, -16  (SysV ABI 16-byte stack alignment) */
static void emit_and_rsp_neg16(codebuf_t *cb)
{
    emit8(cb, 0x48);  /* REX.W */
    emit8(cb, 0x83);  /* and r/m64, imm8 */
    emit8(cb, 0xE4);  /* ModRM: RSP */
    emit8(cb, 0xF0);  /* -16 sign-extended */
}

static void emit_mov_al_imm8(codebuf_t *cb, u8 imm)
{
    emit8(cb, 0xB0);
    emit8(cb, imm);
}

/* cmp a, b */
static void emit_cmp_rr(codebuf_t *cb, int a, int b)
{
    emit_alu_rr(cb, 0x39, a, b);
}

/* test reg, reg */
static void emit_test_rr(codebuf_t *cb, int reg)
{
    emit8(cb, rex(true, reg >= 8, false, reg >= 8));
    emit8(cb, 0x85);
    emit8(cb, (u8)(0xC0 | ((reg & 7) << 3) | (reg & 7)));
}

/* jcc rel32 -- returns patch offset */
static i32 emit_jcc(codebuf_t *cb, u8 cc)
{
    emit8(cb, 0x0F);
    emit8(cb, (u8)(0x80 | cc));
    i32 patch = cb->len;
    emit32(cb, 0);
    return patch;
}

/* jmp rel32 -- returns patch offset */
static i32 emit_jmp(codebuf_t *cb)
{
    emit8(cb, 0xE9);
    i32 patch = cb->len;
    emit32(cb, 0);
    return patch;
}

/* inline break-check -- poll g_jit_poll via scratch r11 (no stack push/pop) */
static void emit_break_check(codebuf_t *cb)
{
    emit_mov_imm64(cb, 11, (u64)(uintptr_t)&g_jit_poll); /* movabs r11, &flag */
    emit8(cb, 0x45); emit8(cb, 0x8B); emit8(cb, 0x1B);   /* mov r11d, [r11]   */
    emit8(cb, 0x45); emit8(cb, 0x85); emit8(cb, 0xDB);   /* test r11d, r11d   */
    emit8(cb, 0x74); emit8(cb, 0x01);                    /* jz +1             */
    emit8(cb, 0xCC);                                     /* int3              */
}

static bool _is_back_jump(ic_node_t *node)
{
    ic_node_t *lbl = (ic_node_t *)(void *)node->ic_class;
    return lbl && (lbl->ic_flags & ICF_LBL_PLACED);
}

/* patch rel32 to current position */
static void patch_jmp(codebuf_t *cb, i32 patch_offset)
{
    i32 rel = (i32)(cb->len - (patch_offset + 4));
    patch32(cb, patch_offset, rel);
}

/* call reg */
static void emit_call_reg(codebuf_t *cb, int reg)
{
    if (reg >= 8)
    {
        emit8(cb, rex(false, false, false, true));
    }
    emit8(cb, 0xFF);
    emit8(cb, (u8)(0xD0 | (reg & 7)));
}

static void emit_load_reg_disp(codebuf_t *cb, int dst, int base, i32 disp)
{
    emit8(cb, rex(true, dst >= 8, false, base >= 8));
    emit8(cb, 0x8B);
    emit8(cb, (u8)(0x80 | ((dst & 7) << 3) | (base & 7)));
    emit32(cb, (u32)disp);
}

static void emit_store_reg_disp(codebuf_t *cb, int base, int src, i32 disp)
{
    emit8(cb, rex(true, src >= 8, false, base >= 8));
    emit8(cb, 0x89);
    emit8(cb, (u8)(0x80 | ((src & 7) << 3) | (base & 7)));
    emit32(cb, (u32)disp);
}

/* ret */
static void emit_ret(codebuf_t *cb)
{
    emit8(cb, 0xC3);
}

/* neg reg */
static void emit_neg(codebuf_t *cb, int reg)
{
    emit8(cb, rex(true, false, false, reg >= 8));
    emit8(cb, 0xF7);
    emit8(cb, (u8)(0xD8 | (reg & 7)));
}

/* not reg */
static void emit_not(codebuf_t *cb, int reg)
{
    emit8(cb, rex(true, false, false, reg >= 8));
    emit8(cb, 0xF7);
    emit8(cb, (u8)(0xD0 | (reg & 7)));
}

/* imul dst, src */
static void emit_imul_rr(codebuf_t *cb, int dst, int src)
{
    emit8(cb, rex(true, dst >= 8, false, src >= 8));
    emit8(cb, 0x0F);
    emit8(cb, 0xAF);
    emit8(cb, (u8)(0xC0 | ((dst & 7) << 3) | (src & 7)));
}

/* cqo (sign-extend RAX → RDX:RAX) */
static void emit_cqo(codebuf_t *cb)
{
    emit8(cb, rex(true, false, false, false));
    emit8(cb, 0x99);
}

/* idiv reg */
static void emit_idiv(codebuf_t *cb, int reg)
{
    emit8(cb, rex(true, false, false, reg >= 8));
    emit8(cb, 0xF7);
    emit8(cb, (u8)(0xF8 | (reg & 7)));
}

/* div reg (unsigned) */
static void emit_div(codebuf_t *cb, int reg)
{
    emit8(cb, rex(true, false, false, reg >= 8));
    emit8(cb, 0xF7);
    emit8(cb, (u8)(0xF0 | (reg & 7)));
}

/* setcc al */
static void emit_setcc(codebuf_t *cb, u8 cc)
{
    emit8(cb, 0x0F);
    emit8(cb, (u8)(0x90 | cc));
    emit8(cb, 0xC0);
}

/* movzx rax, al */
static void emit_movzx_al(codebuf_t *cb)
{
    emit8(cb, rex(true, false, false, false));
    emit8(cb, 0x0F);
    emit8(cb, 0xB6);
    emit8(cb, 0xC0);
}

/* ==== SSE2 helpers for f64 ==== */

/* movq xmm0, rax */
static void emit_movq_xmm0_rax(codebuf_t *cb)
{
    emit8(cb, 0x66); emit8(cb, 0x48); emit8(cb, 0x0F);
    emit8(cb, 0x6E); emit8(cb, 0xC0);
}

/* movq xmm1, rcx */
static void emit_movq_xmm1_rcx(codebuf_t *cb)
{
    emit8(cb, 0x66); emit8(cb, 0x48); emit8(cb, 0x0F);
    emit8(cb, 0x6E); emit8(cb, 0xC9);
}

/* movq rax, xmm0 */
static void emit_movq_rax_xmm0(codebuf_t *cb)
{
    emit8(cb, 0x66); emit8(cb, 0x48); emit8(cb, 0x0F);
    emit8(cb, 0x7E); emit8(cb, 0xC0);
}

/* f64 binary: xmm0 op= xmm1 */
static void emit_sse_binop(codebuf_t *cb, u8 op)
{
    emit8(cb, 0xF2); emit8(cb, 0x0F); emit8(cb, op); emit8(cb, 0xC1);
}

/* ucomisd xmm0, xmm1 */
static void emit_ucomisd(codebuf_t *cb)
{
    emit8(cb, 0x66); emit8(cb, 0x0F); emit8(cb, 0x2E); emit8(cb, 0xC1);
}

/* cvtsi2sd xmm0, rax */
static void emit_cvtsi2sd_xmm0_rax(codebuf_t *cb)
{
    emit8(cb, 0xF2); emit8(cb, 0x48); emit8(cb, 0x0F);
    emit8(cb, 0x2A); emit8(cb, 0xC0);
}

/* cvttsd2si rax, xmm0 */
static void emit_cvttsd2si_rax_xmm0(codebuf_t *cb)
{
    emit8(cb, 0xF2); emit8(cb, 0x48); emit8(cb, 0x0F);
    emit8(cb, 0x2C); emit8(cb, 0xC0);
}

/* movq xmmN, rax */
static void emit_movq_xmm_rax(codebuf_t *cb, int xmm)
{
    emit8(cb, 0x66);
    emit8(cb, rex(true, xmm >= 8, false, false));
    emit8(cb, 0x0F); emit8(cb, 0x6E);
    emit8(cb, (u8)(0xC0 | ((xmm & 7) << 3)));
}

/* movq rax, xmmN */
static void emit_movq_rax_xmm(codebuf_t *cb, int xmm)
{
    emit8(cb, 0x66);
    emit8(cb, rex(true, xmm >= 8, false, false));
    emit8(cb, 0x0F); emit8(cb, 0x7E);
    emit8(cb, (u8)(0xC0 | ((xmm & 7) << 3)));
}

static void emit_canonicalize_rax(codebuf_t *cb, hash_class_t *cls)
{
    u8 rt;

    if (!cls)
    {
        return;
    }

    if (cls->ptr_stars_cnt > 0)
    {
        return;
    }

    rt = cls->raw_type;

    if (rt == RT_BOOL || rt == RT_U8)
    {
        emit8(cb, rex(true, false, false, false));
        emit8(cb, 0x0F); emit8(cb, 0xB6); emit8(cb, 0xC0);
    }
    else if (rt == RT_I8)
    {
        emit8(cb, rex(true, false, false, false));
        emit8(cb, 0x0F); emit8(cb, 0xBE); emit8(cb, 0xC0);
    }
    else if (rt == RT_U16)
    {
        emit8(cb, rex(true, false, false, false));
        emit8(cb, 0x0F); emit8(cb, 0xB7); emit8(cb, 0xC0);
    }
    else if (rt == RT_I16)
    {
        emit8(cb, rex(true, false, false, false));
        emit8(cb, 0x0F); emit8(cb, 0xBF); emit8(cb, 0xC0);
    }
    else if (rt == RT_U32)
    {
        emit8(cb, 0x89); emit8(cb, 0xC0);
    }
    else if (rt == RT_I32)
    {
        emit8(cb, rex(true, false, false, false));
        emit8(cb, 0x63); emit8(cb, 0xC0);
    }
    else if (rt == RT_STRUCT)
    {
        /* Dead path: all struct returns currently use IC_SRET_COPY (hidden
           pointer), even <=16 byte structs that SysV ABI would return in
           RAX (+RDX for 9-16 bytes). IC_RETURN_VAL2 falls through here
           but never fires for structs in practice. */
    }
}

/* movsd [rbp + disp32], xmmN */
static void emit_movsd_store_rbp(codebuf_t *cb, int xmm, i32 disp)
{
    emit8(cb, 0xF2);
    if (xmm >= 8)
    {
        emit8(cb, rex(false, true, false, false));
    }
    emit8(cb, 0x0F); emit8(cb, 0x11);
    emit8(cb, (u8)(0x85 | ((xmm & 7) << 3)));
    emit32(cb, (u32)disp);
}

/* movsd xmmN, [rbp + disp32] */
static void emit_movsd_load_rbp(codebuf_t *cb, int xmm, i32 disp)
{
    emit8(cb, 0xF2);
    if (xmm >= 8)
    {
        emit8(cb, rex(false, true, false, false));
    }
    emit8(cb, 0x0F); emit8(cb, 0x10);
    emit8(cb, (u8)(0x85 | ((xmm & 7) << 3)));
    emit32(cb, (u32)disp);
}

/* mov reg, [reg] -- load 64-bit from address in reg */
static void emit_load_mem(codebuf_t *cb, int dst, int src)
{
    emit8(cb, rex(true, dst >= 8, false, src >= 8));
    emit8(cb, 0x8B);
    emit8(cb, (u8)(((dst & 7) << 3) | (src & 7)));
}

/* mov [reg], src -- store src to address in reg */
static void emit_store_mem(codebuf_t *cb, int addr_reg, int src_reg)
{
    emit8(cb, rex(true, src_reg >= 8, false, addr_reg >= 8));
    emit8(cb, 0x89);
    emit8(cb, (u8)(((src_reg & 7) << 3) | (addr_reg & 7)));
}

/* Size-aware load: movzx/movsx for 1/2, mov/movsxd for 4, mov for 8 */
static void emit_load_mem_sz(codebuf_t *cb, int dst, int src, i64 sz,
                             bool sign_extend)
{
    if (sz == 1)
    {
        /* movzx/movsx dst, byte [src] -- REX.W 0F B6/BE /r */
        emit8(cb, rex(true, dst >= 8, false, src >= 8));
        emit8(cb, 0x0F);
        emit8(cb, sign_extend ? 0xBE : 0xB6);
        emit8(cb, (u8)(((dst & 7) << 3) | (src & 7)));
    }
    else if (sz == 2)
    {
        /* movzx/movsx dst, word [src] -- REX.W 0F B7/BF /r */
        emit8(cb, rex(true, dst >= 8, false, src >= 8));
        emit8(cb, 0x0F);
        emit8(cb, sign_extend ? 0xBF : 0xB7);
        emit8(cb, (u8)(((dst & 7) << 3) | (src & 7)));
    }
    else if (sz == 4)
    {
        if (sign_extend)
        {
            /* movsxd dst, dword [src] -- REX.W 63 /r */
            emit8(cb, rex(true, dst >= 8, false, src >= 8));
            emit8(cb, 0x63);
            emit8(cb, (u8)(((dst & 7) << 3) | (src & 7)));
        }
        else
        {
            /* mov dst_32, [src] -- no REX.W, zero-extends to 64 */
            if (dst >= 8 || src >= 8)
            {
                emit8(cb, rex(false, dst >= 8, false, src >= 8));
            }
            emit8(cb, 0x8B);
            emit8(cb, (u8)(((dst & 7) << 3) | (src & 7)));
        }
    }
    else
    {
        emit_load_mem(cb, dst, src);
    }
}

/* Size-aware store: byte/word/dword/qword */
static void emit_store_mem_sz(codebuf_t *cb, int addr_reg, int src_reg, i64 sz)
{
    if (sz == 1)
    {
        /* mov byte [addr], src_lo8 -- REX 88 /r */
        if (addr_reg >= 8 || src_reg >= 8 || src_reg >= 4)
        {
            emit8(cb, rex(false, src_reg >= 8, false, addr_reg >= 8));
        }
        emit8(cb, 0x88);
        emit8(cb, (u8)(((src_reg & 7) << 3) | (addr_reg & 7)));
    }
    else if (sz == 2)
    {
        /* mov word [addr], src_lo16 -- 66 REX? 89 /r */
        emit8(cb, 0x66);
        if (addr_reg >= 8 || src_reg >= 8)
        {
            emit8(cb, rex(false, src_reg >= 8, false, addr_reg >= 8));
        }
        emit8(cb, 0x89);
        emit8(cb, (u8)(((src_reg & 7) << 3) | (addr_reg & 7)));
    }
    else if (sz == 4)
    {
        /* mov dword [addr], src_lo32 -- no REX.W */
        if (addr_reg >= 8 || src_reg >= 8)
        {
            emit8(cb, rex(false, src_reg >= 8, false, addr_reg >= 8));
        }
        emit8(cb, 0x89);
        emit8(cb, (u8)(((src_reg & 7) << 3) | (addr_reg & 7)));
    }
    else
    {
        emit_store_mem(cb, addr_reg, src_reg);
    }
}

/* ==== Condition codes ==== */

#define CC_E   0x04
#define CC_NE  0x05
#define CC_L   0x0C
#define CC_GE  0x0D
#define CC_LE  0x0E
#define CC_G   0x0F
#define CC_Z   0x04
#define CC_NZ  0x05
#define CC_B   0x02
#define CC_AE  0x03
#define CC_BE  0x06
#define CC_A   0x07

/* ==== SysV ABI argument registers ==== */

static const int arg_regs[6] = { 7, 6, 2, 1, 8, 9 };  /* rdi,rsi,rdx,rcx,r8,r9 */

static bool call_arg_is_f64(hash_class_t *cls)
{
    return cls && cls->ptr_stars_cnt == 0 && !cls->member_lst &&
           cls->raw_type == RT_F64;
}

/* ==================================================================== */
/* Debug probe emission helpers                                          */
/* ==================================================================== */

static bool _is_probe_safe(u16 ic)
{
    switch (ic)
    {
        case IC_IMM_I64:
        case IC_IMM_F64:
        case IC_STR_CONST:
        case IC_LOAD_LOCAL:
        case IC_LOAD_GLOBAL:
        case IC_LEA_LOCAL:
        case IC_LEA_GLOBAL:
        case IC_STORE_LOCAL:
        case IC_STORE_GLOBAL:
        case IC_CALL:
        case IC_CALL_INDIRECT:
        case IC_CALL_INDIRECT2:
        case IC_CALL_EXTERN:
        case IC_JZ:
        case IC_JNZ:
        case IC_JMP:
        case IC_LABEL:
        case IC_ENTER:
        case IC_LEAVE:
        case IC_RET:
        case IC_RETURN_VAL:
        case IC_RETURN_VAL2:
        case IC_POP:
        case IC_END_EXP:
        case IC_ASSIGN:
        case IC_NOP1:
        case IC_SWITCH_TABLE:
            return true;
        default:
            return false;
    }
}

static void _emit_dbg_call(codebuf_t *cb, void *fn)
{
    emit_mov_imm64(cb, 0, (u64)(uintptr_t)fn);
    emit_call_reg(cb, 0);
}

/* ==================================================================== */
/* _record_stmt -- append stmt_map entry (metadata only, zero code)      */
/* ==================================================================== */

static void _record_stmt(stmt_map_t *sm, u64 code_offset, u32 source_line, u32 func_seq)
{
    if (sm->count >= sm->capacity)
    {
        u32 new_cap = sm->capacity ? sm->capacity * 2 : 128;
        stmt_entry_t *ne = (stmt_entry_t *)malloc(sizeof(stmt_entry_t) * new_cap);
        if (!ne)
        {
            return;
        }
        if (sm->entries)
        {
            memcpy(ne, sm->entries, sizeof(stmt_entry_t) * sm->count);
            free(sm->entries);
        }
        sm->entries = ne;
        sm->capacity = new_cap;
    }
    sm->entries[sm->count].code_addr = code_offset;
    sm->entries[sm->count].source_line = source_line;
    sm->entries[sm->count].func_seq = func_seq;
    sm->entries[sm->count].retired = 0;
    sm->count++;
}

/* Emit: op rax, sign-extended imm8/imm32 (modrm_ext: 0=ADD,1=OR,4=AND,5=SUB,6=XOR,7=CMP) */
static void emit_alu_rax_imm(codebuf_t *cb, u8 modrm_ext, i64 imm)
{
    emit8(cb, 0x48);
    if (imm >= -128 && imm <= 127)
    {
        emit8(cb, 0x83);
        emit8(cb, (u8)(0xC0 | (modrm_ext << 3)));
        emit8(cb, (u8)(i8)imm);
    }
    else
    {
        emit8(cb, 0x81);
        emit8(cb, (u8)(0xC0 | (modrm_ext << 3)));
        emit32(cb, (u32)(i32)imm);
    }
}

static int _dup_imm_modrm(u16 ic_code)
{
    switch (ic_code)
    {
        case IC_ADD: return 0;
        case IC_OR:  return 1;
        case IC_AND: return 4;
        case IC_SUB: return 5;
        case IC_XOR: return 6;
        case IC_EQ:
        case IC_NE:
        case IC_LT:
        case IC_GT:
        case IC_LE:
        case IC_GE:  return 7;
        default:     return -1;
    }
}

static u8 _dup_cmp_cc(ic_node_t *op)
{
    bool uns = op->ic_class && type_is_unsigned(op->ic_class);
    switch (op->ic_code)
    {
        case IC_EQ: return CC_E;
        case IC_NE: return CC_NE;
        case IC_LT: return uns ? CC_B  : CC_L;
        case IC_GT: return uns ? CC_A  : CC_G;
        case IC_LE: return uns ? CC_BE : CC_LE;
        case IC_GE: return uns ? CC_AE : CC_GE;
        default:    return 0;
    }
}

/* Try to fuse IC_DUP + (IC_IMM_I64 | IC_LOAD_LOCAL) + integer binop/cmp
   directly into RAX without pushing/popping the stack.
   Returns the consumed op node on success, or NULL to fall back. */
static ic_node_t *try_emit_dup_fusion(codebuf_t *cb, ic_node_t *dup_node,
                                      ic_node_t *ic_head, bool debug_mode)
{
    ic_node_t *rhs = dup_node->next;
    if (!rhs || rhs == ic_head)
    {
        return (0);
    }
    ic_node_t *op = rhs->next;
    if (!op || op == ic_head)
    {
        return (0);
    }

    if (debug_mode && (rhs->ic_line != dup_node->ic_line || op->ic_line != dup_node->ic_line))
    {
        return (0);
    }
    if (op->ic_class && op->ic_class->raw_type == RT_F64)
    {
        return (0);
    }

    if (rhs->ic_code == IC_IMM_I64)
    {
        i64 imm = rhs->ic_data;
        if (op->ic_code == IC_SHL || op->ic_code == IC_SHR)
        {
            if (imm < 0 || imm >= 64)
            {
                return (0);
            }
            emit8(cb, 0x48);
            emit8(cb, 0xC1);
            if (op->ic_code == IC_SHL)
            {
                emit8(cb, 0xE0);
            }
            else if (op->ic_class && type_is_unsigned(op->ic_class))
            {
                emit8(cb, 0xE8);
            }
            else
            {
                emit8(cb, 0xF8);
            }
            emit8(cb, (u8)imm);
            return op;
        }

        if (imm < -0x80000000LL || imm > 0x7FFFFFFFLL)
        {
            return (0);
        }

        int ext = _dup_imm_modrm(op->ic_code);
        if (ext < 0)
        {
            return (0);
        }

        emit_alu_rax_imm(cb, (u8)ext, imm);
        if (ext == 7)
        {
            emit_setcc(cb, _dup_cmp_cc(op));
            emit_movzx_al(cb);
        }
        return op;
    }

    if (rhs->ic_code == IC_LOAD_LOCAL)
    {
        if (rhs->ic_class && (rhs->ic_class->raw_type == RT_F64 ||
            (rhs->ic_class->member_lst && rhs->ic_class->ptr_stars_cnt == 0)))
        {
            return (0);
        }

        switch (op->ic_code)
        {
            case IC_ADD:
            case IC_SUB:
            case IC_MUL:
            case IC_AND:
            case IC_OR:
            case IC_XOR:
            case IC_EQ:
            case IC_NE:
            case IC_LT:
            case IC_GT:
            case IC_LE:
            case IC_GE:
                break;
            default:
                return (0);
        }

        emit_load_rbp_sz(cb, 1, (i32)rhs->ic_data,
                         local_access_size(rhs->ic_class),
                         local_access_is_signed(rhs->ic_class));

        switch (op->ic_code)
        {
            case IC_ADD: emit_alu_rr(cb, 0x01, 0, 1); break;
            case IC_SUB: emit_alu_rr(cb, 0x29, 0, 1); break;
            case IC_MUL: emit_imul_rr(cb, 0, 1);      break;
            case IC_AND: emit_alu_rr(cb, 0x21, 0, 1); break;
            case IC_OR:  emit_alu_rr(cb, 0x09, 0, 1); break;
            case IC_XOR: emit_alu_rr(cb, 0x31, 0, 1); break;
            default:
                emit_cmp_rr(cb, 0, 1);
                emit_setcc(cb, _dup_cmp_cc(op));
                emit_movzx_al(cb);
                break;
        }
        return op;
    }

    return (0);
}

/* ==================================================================== */
/* coc_compile -- walk IC list, emit x86_64, return executable pointer   */
/* ==================================================================== */

void *coc_compile(compiler_ctx_t *cc, i64 *out_size, void *misc, i64 *out_type)
{
    codebuf_t cb;
    cb_init(&cb);

    if (cb.oom)
    {
        if (out_size)
        {
            *out_size = 0;
        }
        return (0);
    }

    /* Suppress unused warnings -- these helpers are all used by later prompts */
    (void)emit16; (void)emit_push; (void)emit_pop; (void)emit_mov_rr;
    (void)emit_store_rbp; (void)emit_load_rbp; (void)emit_lea_rbp;
    (void)emit_cmp_rr; (void)emit_test_rr; (void)emit_jcc; (void)emit_jmp;
    (void)patch_jmp; (void)emit_call_reg; (void)emit_neg; (void)emit_not;
    (void)emit_imul_rr; (void)emit_cqo; (void)emit_idiv; (void)emit_div;
    (void)emit_setcc; (void)emit_movzx_al;
    (void)emit_movq_xmm0_rax; (void)emit_movq_xmm1_rcx;
    (void)emit_movq_rax_xmm0; (void)emit_sse_binop; (void)emit_ucomisd;
    (void)emit_cvtsi2sd_xmm0_rax; (void)emit_cvttsd2si_rax_xmm0;
    (void)emit_movq_xmm_rax; (void)emit_movq_rax_xmm;
    (void)emit_movsd_store_rbp; (void)emit_movsd_load_rbp;
    (void)emit_sub_rsp_imm; (void)emit_add_rsp_imm;
    (void)emit_load_mem; (void)emit_store_mem;
    (void)emit_load_mem_sz; (void)emit_store_mem_sz;
    (void)arg_regs; (void)misc;

    /* Peephole optimize IC before codegen */
    ic_peephole(cc);

    /* Walk IC linked list */
    ic_node_t *node = cc->ic_head.next;
    bool debug_mode = (cc->flags & CCF_DEBUG) != 0;
    u32 last_probe_line = 0;
    u32 cur_func_seq = cc->cur_fun ? cc->cur_fun->seq : 0;
    bool dbg_enter_pending = false;  /* deferred _dbg_enter until after arg spills */

    /* ensure probe map exists for debug compilations */
    if (debug_mode && !cc->probe_map)
    {
        cc->probe_map = (probe_map_t *)malloc(sizeof(probe_map_t));
        if (cc->probe_map)
        {
            memset(cc->probe_map, 0, sizeof(probe_map_t));
        }
    }

    /* ensure stmt_map exists for debug compilations (R1 INT3 path) */
    if (debug_mode && !cc->stmt_map)
    {
        cc->stmt_map = (stmt_map_t *)malloc(sizeof(stmt_map_t));
        if (cc->stmt_map)
        {
            memset(cc->stmt_map, 0, sizeof(stmt_map_t));
        }
    }
    u32 stmt_map_start = cc->stmt_map ? cc->stmt_map->count : 0;

    while (node != &cc->ic_head)
    {
        /* emit deferred _dbg_enter after arg spills are done */
        if (dbg_enter_pending && node->ic_code != IC_LOAD_ARG
            && node->ic_code != IC_VA_START)
        {
            _emit_dbg_call(&cb, (void *)_dbg_enter);
            dbg_enter_pending = false;
        }

        /* debug: record statement boundary in stmt_map (R1: zero code emission) */
        if (debug_mode && cc->stmt_map
            && cc->include_stk == (0)
            && !cc->no_stmt_record
            && node->ic_line != 0
            && node->ic_line != last_probe_line
            && _is_probe_safe(node->ic_code)
            && node->ic_code != IC_RET
            && node->ic_code != IC_LABEL
            && node->ic_code != IC_ENTER)
        {
            _record_stmt(cc->stmt_map, (u64)cb.len, node->ic_line, cur_func_seq);
            last_probe_line = node->ic_line;
        }

        switch (node->ic_code)
        {
        case IC_ENTER:
        {
            emit_push(&cb, 5);                      /* push rbp */
            emit_mov_rr(&cb, 5, 4);                 /* mov rbp, rsp */
            i32 frame = (i32)node->ic_data;
            if (frame > 0)
            {
                frame = (frame + 15) & ~15;          /* 16-byte align */
                emit_sub_rsp_imm(&cb, frame);
            }
            if (debug_mode)
            {
                dbg_enter_pending = true;
                cur_func_seq = cc->cur_fun ? cc->cur_fun->seq : 0;
            }
            break;
        }
        case IC_LEAVE:
            if (debug_mode)
            {
                emit_push(&cb, 0);                   /* save return value (RAX) */
                emit_push(&cb, 2);                   /* save return value (RDX) */
                _emit_dbg_call(&cb, (void *)_dbg_leave);
                emit_pop(&cb, 2);                    /* restore RDX */
                emit_pop(&cb, 0);                    /* restore RAX */
            }
            emit_mov_rr(&cb, 4, 5);                 /* mov rsp, rbp */
            emit_pop(&cb, 5);                        /* pop rbp */
            emit_ret(&cb);
            break;

        case IC_RET:
            emit_ret(&cb);
            break;

        case IC_IMM_I64:
            emit_load_imm(&cb, 0, node->ic_data);   /* mov rax, imm */
            break;

        case IC_IMM_F64:
            emit_mov_imm64(&cb, 0, (u64)node->ic_data);
            emit_movq_xmm0_rax(&cb);
            break;

        case IC_STR_CONST:
            emit_mov_imm64(&cb, 0, (u64)node->ic_data);
            break;

        case IC_LOAD_LOCAL:
            emit_load_rbp_sz(&cb, 0, (i32)node->ic_data,
                             local_access_size(node->ic_class),
                             local_access_is_signed(node->ic_class));
            break;

        case IC_STORE_LOCAL:
            if (node->ic_class && node->ic_class->member_lst
                && node->ic_class->ptr_stars_cnt == 0)
            {
                /* Struct store: RAX = pointer to source data */
                emit_mov_rr(&cb, 6, 0);                     /* mov rsi, rax (src) */
                emit_lea_rbp(&cb, 7, (i32)node->ic_data);   /* lea rdi, [rbp+off] */
                emit_load_imm(&cb, 1, node->ic_class->size); /* mov rcx, size */
                emit_cld(&cb);
                emit_rep_movsb(&cb);
            }
            else
            {
                i64 sz = local_access_size(node->ic_class);
                emit_store_rbp_sz(&cb, 0, (i32)node->ic_data, sz);
                ic_node_t *nx = node->next;
                if (sz == 8 && nx && nx != &cc->ic_head &&
                    nx->ic_code == IC_LOAD_LOCAL &&
                    nx->ic_data == node->ic_data &&
                    local_access_size(nx->ic_class) == 8 &&
                    (!debug_mode || nx->ic_line == node->ic_line))
                {
                    node = nx;
                }
            }
            break;

        case IC_LEA_LOCAL:
            emit_lea_rbp(&cb, 0, (i32)node->ic_data);
            break;

        case IC_ADD:
            if (node->ic_class && node->ic_class->raw_type == RT_F64)
            {
                emit_pop(&cb, 1);                        /* rcx = left (bitcast) */
                emit_movq_xmm1_rcx(&cb);
                emit_movq_xmm0_rax(&cb);
                emit_sse_binop(&cb, 0x58);               /* addsd xmm0, xmm1 */
                emit_movq_rax_xmm0(&cb);
            }
            else
            {
                emit_pop(&cb, 1);                        /* pop rcx (left) */
                emit_alu_rr(&cb, 0x01, 0, 1);            /* add rax, rcx */
            }
            break;

        case IC_SUB:
            if (node->ic_class && node->ic_class->raw_type == RT_F64)
            {
                emit_mov_rr(&cb, 1, 0);                  /* rcx = right (bitcast) */
                emit_movq_xmm1_rcx(&cb);
                emit_pop(&cb, 0);                         /* rax = left (bitcast) */
                emit_movq_xmm0_rax(&cb);
                emit_sse_binop(&cb, 0x5C);               /* subsd xmm0, xmm1 */
                emit_movq_rax_xmm0(&cb);
            }
            else
            {
                emit_mov_rr(&cb, 1, 0);                  /* mov rcx, rax (right) */
                emit_pop(&cb, 0);                         /* pop rax (left) */
                emit_alu_rr(&cb, 0x29, 0, 1);            /* sub rax, rcx */
            }
            break;

        case IC_MUL:
            if (node->ic_class && node->ic_class->raw_type == RT_F64)
            {
                emit_pop(&cb, 1);
                emit_movq_xmm1_rcx(&cb);
                emit_movq_xmm0_rax(&cb);
                emit_sse_binop(&cb, 0x59);               /* mulsd xmm0, xmm1 */
                emit_movq_rax_xmm0(&cb);
            }
            else
            {
                emit_pop(&cb, 1);
                emit_imul_rr(&cb, 0, 1);                 /* imul rax, rcx */
            }
            break;

        case IC_DIV:
            if (node->ic_class && node->ic_class->raw_type == RT_F64)
            {
                emit_mov_rr(&cb, 1, 0);                  /* rcx = right (bitcast) */
                emit_movq_xmm1_rcx(&cb);
                emit_pop(&cb, 0);                         /* rax = left (bitcast) */
                emit_movq_xmm0_rax(&cb);
                emit_sse_binop(&cb, 0x5E);               /* divsd xmm0, xmm1 */
                emit_movq_rax_xmm0(&cb);
            }
            else if (node->ic_class && type_is_unsigned(node->ic_class))
            {
                emit_mov_rr(&cb, 1, 0);                  /* rcx = right */
                emit_pop(&cb, 0);                         /* rax = left */
                emit_alu_rr(&cb, 0x31, 2, 2);             /* xor rdx, rdx */
                emit_div(&cb, 1);                         /* rax = rax / rcx (unsigned) */
            }
            else
            {
                emit_mov_rr(&cb, 1, 0);                  /* rcx = right */
                emit_pop(&cb, 0);                         /* rax = left */
                emit_cqo(&cb);                            /* sign-extend rax -> rdx:rax */
                emit_idiv(&cb, 1);                        /* rax = rax / rcx */
            }
            break;

        case IC_MOD:
            emit_mov_rr(&cb, 1, 0);
            emit_pop(&cb, 0);
            if (node->ic_class && type_is_unsigned(node->ic_class))
            {
                emit_alu_rr(&cb, 0x31, 2, 2);             /* xor rdx, rdx */
                emit_div(&cb, 1);                          /* unsigned: rdx = rax % rcx */
            }
            else
            {
                emit_cqo(&cb);
                emit_idiv(&cb, 1);
            }
            emit_mov_rr(&cb, 0, 2);                  /* result in rdx */
            break;

        case IC_NEG:
            if (node->ic_class && node->ic_class->raw_type == RT_F64)
            {
                /* IEEE 754 sign-bit flip: btc rax, 63 */
                emit8(&cb, 0x48);  /* REX.W */
                emit8(&cb, 0x0F);
                emit8(&cb, 0xBA);
                emit8(&cb, 0xF8);  /* modrm /7 rax */
                emit8(&cb, 63);
            }
            else
            {
                emit_neg(&cb, 0);
            }
            break;

        case IC_NOT:
            emit_not(&cb, 0);
            break;

        case IC_AND:
            emit_pop(&cb, 1);
            emit_alu_rr(&cb, 0x21, 0, 1);            /* and rax, rcx */
            break;

        case IC_OR:
            emit_pop(&cb, 1);
            emit_alu_rr(&cb, 0x09, 0, 1);            /* or rax, rcx */
            break;

        case IC_XOR:
            emit_pop(&cb, 1);
            emit_alu_rr(&cb, 0x31, 0, 1);            /* xor rax, rcx */
            break;

        case IC_SHL:
            emit_mov_rr(&cb, 1, 0);                  /* rcx = shift count */
            emit_pop(&cb, 0);
            emit8(&cb, rex(true, false, false, false));
            emit8(&cb, 0xD3); emit8(&cb, 0xE0);      /* shl rax, cl */
            break;

        case IC_SHR:
            emit_mov_rr(&cb, 1, 0);
            emit_pop(&cb, 0);
            emit8(&cb, rex(true, false, false, false));
            emit8(&cb, 0xD3);
            if (node->ic_class && type_is_unsigned(node->ic_class))
            {
                emit8(&cb, 0xE8);  /* shr rax, cl (logical) */
            }
            else
            {
                emit8(&cb, 0xF8);  /* sar rax, cl (arithmetic) */
            }
            break;

        case IC_EQ:
            if (node->ic_class && node->ic_class->raw_type == RT_F64)
            {
                emit_pop(&cb, 1);
                emit_movq_xmm0_rax(&cb);
                emit_movq_xmm1_rcx(&cb);
                emit_ucomisd(&cb);
                emit_setcc(&cb, CC_E);
                /* also check parity (NaN → unordered → PF=1, set to 0) */
                emit8(&cb, 0x0F); emit8(&cb, 0x9B); emit8(&cb, 0xC1); /* setnp cl */
                emit_movzx_al(&cb);
                emit8(&cb, rex(true, false, false, false));
                emit8(&cb, 0x21); emit8(&cb, 0xC8);    /* and rax, rcx */
            }
            else
            {
                emit_pop(&cb, 1);
                emit_cmp_rr(&cb, 1, 0);
                emit_setcc(&cb, CC_E);
                emit_movzx_al(&cb);
            }
            break;

        case IC_NE:
            if (node->ic_class && node->ic_class->raw_type == RT_F64)
            {
                emit_pop(&cb, 1);
                emit_movq_xmm0_rax(&cb);
                emit_movq_xmm1_rcx(&cb);
                emit_ucomisd(&cb);
                emit_setcc(&cb, CC_NE);
                /* also check parity (NaN -> unordered -> PF=1, so != is true) */
                emit8(&cb, 0x0F); emit8(&cb, 0x9A); emit8(&cb, 0xC1); /* setp cl */
                emit8(&cb, 0x08); emit8(&cb, 0xC8);                   /* or al, cl */
                emit_movzx_al(&cb);
            }
            else
            {
                emit_pop(&cb, 1);
                emit_cmp_rr(&cb, 1, 0);
                emit_setcc(&cb, CC_NE);
                emit_movzx_al(&cb);
            }
            break;

        case IC_LT:
            if (node->ic_class && node->ic_class->raw_type == RT_F64)
            {
                emit_pop(&cb, 1);         /* rcx = left */
                emit_movq_xmm0_rax(&cb);  /* xmm0 = right */
                emit_movq_xmm1_rcx(&cb);  /* xmm1 = left */
                /* ucomisd xmm0, xmm1: right > left iff left < right; CC_A is false on NaN */
                emit_ucomisd(&cb);
                emit_setcc(&cb, CC_A);
                emit_movzx_al(&cb);
            }
            else
            {
                emit_pop(&cb, 1);
                emit_cmp_rr(&cb, 1, 0);
                emit_setcc(&cb, (node->ic_class && type_is_unsigned(node->ic_class)) ? CC_B : CC_L);
                emit_movzx_al(&cb);
            }
            break;

        case IC_GT:
            if (node->ic_class && node->ic_class->raw_type == RT_F64)
            {
                emit_pop(&cb, 1);
                emit_movq_xmm0_rax(&cb);
                emit_movq_xmm1_rcx(&cb);
                /* ucomisd xmm1, xmm0: CF set if left < right → use CC_A for left > right */
                emit8(&cb, 0x66); emit8(&cb, 0x0F); emit8(&cb, 0x2E); emit8(&cb, 0xC8);
                emit_setcc(&cb, CC_A);
                emit_movzx_al(&cb);
            }
            else
            {
                emit_pop(&cb, 1);
                emit_cmp_rr(&cb, 1, 0);
                emit_setcc(&cb, (node->ic_class && type_is_unsigned(node->ic_class)) ? CC_A : CC_G);
                emit_movzx_al(&cb);
            }
            break;

        case IC_LE:
            if (node->ic_class && node->ic_class->raw_type == RT_F64)
            {
                emit_pop(&cb, 1);
                emit_movq_xmm0_rax(&cb);
                emit_movq_xmm1_rcx(&cb);
                /* ucomisd xmm0, xmm1: right >= left iff left <= right; CC_AE is false on NaN */
                emit_ucomisd(&cb);
                emit_setcc(&cb, CC_AE);
                emit_movzx_al(&cb);
            }
            else
            {
                emit_pop(&cb, 1);
                emit_cmp_rr(&cb, 1, 0);
                emit_setcc(&cb, (node->ic_class && type_is_unsigned(node->ic_class)) ? CC_BE : CC_LE);
                emit_movzx_al(&cb);
            }
            break;

        case IC_GE:
            if (node->ic_class && node->ic_class->raw_type == RT_F64)
            {
                emit_pop(&cb, 1);
                emit_movq_xmm0_rax(&cb);
                emit_movq_xmm1_rcx(&cb);
                emit8(&cb, 0x66); emit8(&cb, 0x0F); emit8(&cb, 0x2E); emit8(&cb, 0xC8);
                emit_setcc(&cb, CC_AE);
                emit_movzx_al(&cb);
            }
            else
            {
                emit_pop(&cb, 1);
                emit_cmp_rr(&cb, 1, 0);
                emit_setcc(&cb, (node->ic_class && type_is_unsigned(node->ic_class)) ? CC_AE : CC_GE);
                emit_movzx_al(&cb);
            }
            break;

        case IC_LNOT:
            emit_test_rr(&cb, 0);
            emit_setcc(&cb, CC_E);
            emit_movzx_al(&cb);
            break;

        case IC_DUP:
        {
            ic_node_t *fused_last = try_emit_dup_fusion(&cb, node, &cc->ic_head, debug_mode);
            if (fused_last)
            {
                node = fused_last;
            }
            else
            {
                emit_push(&cb, 0);
            }
            break;
        }

        case IC_POP:
            emit_pop(&cb, 0);
            break;

        case IC_PUSH_ARG:
            /* Push arg onto x86 stack -- IC_CALL will pop into registers */
            emit_push(&cb, 0);
            break;

        case IC_CALL:
        {
            /* Pop args from stack into SysV registers, then call.
               ic_flags = arg_count */
            u32 argc = node->ic_flags;
            if (argc <= 6)
            {
                for (i32 i = (i32)argc - 1; i >= 0; i--)
                {
                    emit_pop(&cb, arg_regs[i]);
                }
            }
            else
            {
                /* 7+ args: use R11 to index pushed args, build stack arg area.
                   Pushed order was arg0 first (deepest), argN-1 last (top).
                   SysV: args 0-5 in registers, args 6+ on stack with
                   arg6 at lowest address. */
                u32 stack_argc = argc - 6;
                emit_mov_rr(&cb, 11, 4);
                emit_sub_rsp_imm(&cb, (i32)(stack_argc * 8));
                emit_mov_rr(&cb, 10, 4);
                for (u32 i = 0; i < argc; i++)
                {
                    i32 disp = (i32)((argc - 1 - i) * 8);
                    emit_load_reg_disp(&cb, 0, 11, disp);
                    if (i < 6)
                    {
                        emit_mov_rr(&cb, arg_regs[i], 0);
                    }
                    else
                    {
                        emit_store_reg_disp(&cb, 10, 0, (i32)((i - 6) * 8));
                    }
                }
            }
            u64 addr = (u64)node->ic_data;
            emit_load_imm(&cb, 0, (i64)addr);
            emit_call_reg(&cb, 0);
            if (argc > 6)
            {
                emit_add_rsp_imm(&cb, (i32)((argc + argc - 6) * 8));
            }
            break;
        }

        case IC_CALL_C:
        {
            u32 argc = node->ic_flags;
            ic_node_t **arg_nodes = (ic_node_t **)malloc(sizeof(ic_node_t *) * argc);
            i32 *arg_locs = (i32 *)malloc(sizeof(i32) * argc);
            i32 found = 0;
            u32 gp_used = 0;
            u32 xmm_used = 0;
            u32 stack_used = 0;
            u32 stack_bytes = 0;

            if (argc && (!arg_nodes || !arg_locs))
            {
                free(arg_nodes);
                free(arg_locs);
                if (argc <= 6)
                {
                    for (i32 i = (i32)argc - 1; i >= 0; i--)
                    {
                        emit_pop(&cb, arg_regs[i]);
                    }
                    emit_load_imm(&cb, 10, (i64)(u64)node->ic_data);
                    emit_push(&cb, 3);
                    emit_mov_rr(&cb, 3, 4);
                    emit_and_rsp_neg16(&cb);
                    emit_call_reg(&cb, 10);
                    emit_mov_rr(&cb, 4, 3);
                    emit_pop(&cb, 3);
                }
                else
                {
                    u32 s_argc = argc - 6;
                    emit_mov_rr(&cb, 11, 4);
                    /* Align FIRST, then stack arg area */
                    emit_push(&cb, 3);
                    emit_mov_rr(&cb, 3, 4);
                    emit_and_rsp_neg16(&cb);
                    u32 aligned_s = (s_argc * 8 + 15) & ~15u;
                    emit_sub_rsp_imm(&cb, (i32)aligned_s);
                    emit_mov_rr(&cb, 10, 4);
                    for (u32 i = 0; i < argc; i++)
                    {
                        i32 disp = (i32)((argc - 1 - i) * 8);
                        emit_load_reg_disp(&cb, 0, 11, disp);
                        if (i < 6)
                        {
                            emit_mov_rr(&cb, arg_regs[i], 0);
                        }
                        else
                        {
                            emit_store_reg_disp(&cb, 10, 0, (i32)((i - 6) * 8));
                        }
                    }
                    emit_load_imm(&cb, 10, (i64)(u64)node->ic_data);
                    emit_call_reg(&cb, 10);
                    emit_mov_rr(&cb, 4, 3);
                    emit_pop(&cb, 3);
                    emit_add_rsp_imm(&cb, (i32)(argc * 8));
                }
                break;
            }

            u32 skip = 0;
            for (ic_node_t *scan = node->prev;
                 scan != &cc->ic_head && found < (i32)argc;
                 scan = scan->prev)
            {
                if (scan->ic_code == IC_CALL || scan->ic_code == IC_CALL_C ||
                    scan->ic_code == IC_CALL_INDIRECT || scan->ic_code == IC_CALL_INDIRECT2)
                {
                    skip += scan->ic_flags + (scan->ic_code == IC_CALL_INDIRECT ? 1u : 0u);
                }
                else if (scan->ic_code == IC_PUSH_ARG)
                {
                    if (skip > 0)
                    {
                        skip--;
                    }
                    else
                    {
                        arg_nodes[argc - 1 - found] = scan;
                        found++;
                    }
                }
            }

            if (found != (i32)argc)
            {
                free(arg_nodes);
                free(arg_locs);
                emit_load_imm(&cb, 0, (i64)(u64)node->ic_data);
                emit_call_reg(&cb, 0);
                break;
            }

            for (u32 arg_index = 0; arg_index < argc; arg_index++)
            {
                if (call_arg_is_f64(arg_nodes[arg_index]->ic_class) && xmm_used < 8)
                {
                    arg_locs[arg_index] = -((i32)xmm_used + 1);
                    xmm_used++;
                }
                else if (!call_arg_is_f64(arg_nodes[arg_index]->ic_class) && gp_used < 6)
                {
                    arg_locs[arg_index] = (i32)gp_used;
                    gp_used++;
                }
                else
                {
                    arg_locs[arg_index] = 1000 + (i32)stack_used;
                    stack_used++;
                }
            }

            stack_bytes = stack_used * 8;
            emit_mov_rr(&cb, 11, 4);  /* r11 = original rsp (top-most pushed arg) */

            /* SysV ABI: RSP must be 16-aligned before CALL.
               Align FIRST, then build stack-arg area on aligned RSP.
               This keeps stack args at [RSP+0..] visible to callee. */
            emit_push(&cb, 3);                /* push rbx (preserve) */
            emit_mov_rr(&cb, 3, 4);           /* mov rbx, rsp (save) */
            emit_and_rsp_neg16(&cb);           /* and rsp, -16        */

            if (stack_bytes > 0)
            {
                u32 aligned_stack = (stack_bytes + 15) & ~15u;
                emit_sub_rsp_imm(&cb, (i32)aligned_stack);
                emit_mov_rr(&cb, 10, 4);  /* r10 = stack arg area */
            }

            for (i32 arg_index = (i32)argc - 1; arg_index >= 0; arg_index--)
            {
                i32 disp = (i32)((argc - 1 - (u32)arg_index) * 8);
                emit_load_reg_disp(&cb, 0, 11, disp);

                if (arg_locs[arg_index] >= 1000)
                {
                    emit_store_reg_disp(&cb, 10, 0,
                                        (arg_locs[arg_index] - 1000) * 8);
                }
                else if (arg_locs[arg_index] < 0)
                {
                    emit_movq_xmm_rax(&cb, -arg_locs[arg_index] - 1);
                }
                else
                {
                    emit_mov_rr(&cb, arg_regs[arg_locs[arg_index]], 0);
                }
            }

            emit_mov_al_imm8(&cb, (u8)xmm_used);
            emit_load_imm(&cb, 10, (i64)(u64)node->ic_data);

            emit_call_reg(&cb, 10);
            emit_mov_rr(&cb, 4, 3);           /* mov rsp, rbx        */
            emit_pop(&cb, 3);                 /* pop rbx (restore)   */

            if (argc > 0)
            {
                emit_add_rsp_imm(&cb, (i32)(argc * 8));
            }

            if (node->ic_class && node->ic_class->raw_type == RT_F64)
            {
                emit_movq_rax_xmm(&cb, 0);
            }
            else if (node->ic_class)
            {
                emit_canonicalize_rax(&cb, node->ic_class);
            }

            free(arg_nodes);
            free(arg_locs);
            break;
        }

        case IC_CALL_INDIRECT:
        {
            /* Indirect call: stack has [fn_addr, arg0, arg1, ...argN-1] (top)
               ic_flags = arg_count (not counting fn_addr) */
            u32 argc = node->ic_flags;
            if (argc <= 6)
            {
                for (i32 i = (i32)argc - 1; i >= 0; i--)
                {
                    emit_pop(&cb, arg_regs[i]);
                }
                emit_pop(&cb, 0);
            }
            else
            {
                u32 stack_argc = argc - 6;
                emit_mov_rr(&cb, 11, 4);
                emit_sub_rsp_imm(&cb, (i32)(stack_argc * 8));
                emit_mov_rr(&cb, 10, 4);
                for (u32 i = 0; i < argc; i++)
                {
                    i32 disp = (i32)((argc - 1 - i) * 8);
                    emit_load_reg_disp(&cb, 0, 11, disp);
                    if (i < 6)
                    {
                        emit_mov_rr(&cb, arg_regs[i], 0);
                    }
                    else
                    {
                        emit_store_reg_disp(&cb, 10, 0, (i32)((i - 6) * 8));
                    }
                }
                /* fn_addr is below all args at [r11 + argc*8] */
                emit_load_reg_disp(&cb, 0, 11, (i32)(argc * 8));
            }
            emit_call_reg(&cb, 0);
            if (argc > 6)
            {
                /* cleanup: stack arg area + original pushed args + fn_addr */
                emit_add_rsp_imm(&cb, (i32)((argc - 6 + argc + 1) * 8));
            }
            break;
        }

        case IC_CALL_EXTERN:
        {
            u64 addr = (u64)node->ic_data;
            emit_load_imm(&cb, 0, (i64)addr);
            emit_call_reg(&cb, 0);
            break;
        }

        case IC_RETURN_VAL:
        case IC_RETURN_VAL2:
            emit_canonicalize_rax(&cb, node->ic_class);
            break;

        case IC_SRET_COPY:
        {
            /* RAX = pointer to source struct data (from prs_expression).
               ic_data = sret_buf_offset (rbp offset of hidden pointer save slot).
               ic_class = return type (has size). */
            i32 sret_off = (i32)node->ic_data;
            i64 sz = node->ic_class ? node->ic_class->size : 0;
            emit_mov_rr(&cb, 6, 0);                 /* mov rsi, rax (source) */
            emit_load_rbp(&cb, 7, sret_off);         /* mov rdi, [rbp+off] (dest) */
            emit_load_imm(&cb, 1, sz);               /* mov rcx, size */
            emit_cld(&cb);                           /* cld */
            emit_rep_movsb(&cb);                     /* rep movsb */
            emit_load_rbp(&cb, 0, sret_off);         /* mov rax, [rbp+off] (return ptr) */
            break;
        }

        case IC_JMP:
        {
            if (_is_back_jump(node))
            {
                emit_break_check(&cb);
            }
            i32 p = emit_jmp(&cb);
            node->ic_data = (i64)p;
            break;
        }

        case IC_JZ:
            if (_is_back_jump(node))
            {
                emit_break_check(&cb);
            }
            emit_test_rr(&cb, 0);
            node->ic_data = (i64)emit_jcc(&cb, CC_Z);
            break;

        case IC_JNZ:
            if (_is_back_jump(node))
            {
                emit_break_check(&cb);
            }
            emit_test_rr(&cb, 0);
            node->ic_data = (i64)emit_jcc(&cb, CC_NZ);
            break;

        case IC_SWITCH_TABLE:
        {
            /*
             * Computed jump table dispatch. RAX = switch value (already popped).
             *
             *   sub rax, min_val                  ; normalize to 0-based index
             *   cmp rax, range                    ; unsigned range check
             *   ja  default_label                 ; out of range -> default
             *   lea r10, [rip + disp32_to_table]  ; table base
             *   movsxd rcx, [r10 + rax*4]         ; load relative offset
             *   add rcx, r10                       ; absolute address
             *   jmp rcx                            ; dispatch
             *   table: dd off0, off1, ...          ; relative offsets from table base
             */
            switch_table_t *tbl = (switch_table_t *)(uintptr_t)node->ic_data;

            /* sub rax, min_val (48 2D imm32) */
            if (tbl->min_val != 0)
            {
                emit8(&cb, 0x48);
                emit8(&cb, 0x2D);
                emit32(&cb, (u32)(i32)tbl->min_val);
            }

            /* cmp rax, range (48 3D imm32) -- unsigned */
            emit8(&cb, 0x48);
            emit8(&cb, 0x3D);
            emit32(&cb, (u32)(tbl->table_size - 1));

            /* ja default (0F 87 rel32) -- patch later */
            emit8(&cb, 0x0F);
            emit8(&cb, 0x87);
            tbl->default_patch = cb.len;
            emit32(&cb, 0);

            /* lea r10, [rip + disp32] (4C 8D 15 disp32) */
            emit8(&cb, 0x4C);
            emit8(&cb, 0x8D);
            emit8(&cb, 0x15);
            i32 lea_patch = cb.len;
            emit32(&cb, 0);

            /* movsxd rcx, [r10 + rax*4] (49 63 0C 82) */
            emit8(&cb, 0x49);
            emit8(&cb, 0x63);
            emit8(&cb, 0x0C);
            emit8(&cb, 0x82);

            /* add rcx, r10 (4C 01 D1) */
            emit8(&cb, 0x4C);
            emit8(&cb, 0x01);
            emit8(&cb, 0xD1);

            /* jmp rcx (FF E1) */
            emit8(&cb, 0xFF);
            emit8(&cb, 0xE1);

            /* Patch lea disp32 to point to table start (right here) */
            tbl->table_code_off = cb.len;
            patch32(&cb, lea_patch, cb.len - (lea_patch + 4));

            /* Emit table entries (placeholders -- patched in fixup) */
            for (u32 ti = 0; ti < tbl->table_size; ti++)
            {
                emit32(&cb, 0);
            }

            break;
        }

        case IC_LABEL:
            node->ic_data = (i64)cb.len;
            node->ic_flags |= ICF_LBL_PLACED;
            last_probe_line = 0;
            break;

        /* ---- P06: New IC handlers for expression parser ---- */

        case IC_LOAD_GLOBAL:
        {
            /* ic_data = &gv->data_addr -- double indirection, typed width */
            i64 gsz = 8;
            bool is_uns = false;
            if (node->ic_class && node->ic_class->ptr_stars_cnt == 0 &&
                node->ic_class->size > 0 && node->ic_class->size <= 8)
            {
                gsz = node->ic_class->size;
                is_uns = type_is_unsigned(node->ic_class);
            }
            emit_mov_imm64(&cb, 0, (u64)node->ic_data);
            emit_load_mem(&cb, 0, 0);                    /* rax = *(void**)rax = data_addr */
            emit_load_mem_sz(&cb, 0, 0, gsz, !is_uns);   /* rax = *(T*)data_addr */
            break;
        }

        case IC_STORE_GLOBAL:
        {
            /* rax = value, ic_data = &gv->data_addr */
            i64 gsz = 8;
            if (node->ic_class && node->ic_class->ptr_stars_cnt == 0 &&
                node->ic_class->size > 0 && node->ic_class->size <= 8)
            {
                gsz = node->ic_class->size;
            }
            emit_mov_rr(&cb, 1, 0);                      /* rcx = value */
            emit_mov_imm64(&cb, 0, (u64)node->ic_data);
            emit_load_mem(&cb, 0, 0);                    /* rax = data_addr */
            emit_store_mem_sz(&cb, 0, 1, gsz);           /* *(T*)data_addr = rcx */
            emit_mov_rr(&cb, 0, 1);                      /* rax = value (for chained assign) */
            break;
        }

        case IC_LEA_GLOBAL:
        {
            /* ic_data = &gv->data_addr -- load the data_addr pointer itself */
            emit_mov_imm64(&cb, 0, (u64)node->ic_data);
            emit_load_mem(&cb, 0, 0);    /* rax = data_addr (the address of the global) */
            break;
        }

        case IC_ASSIGN:
        {
            /* Stack: [addr] rax=value. Pop addr, store rax there.
               ic_data carries element size (0 = default 8). */
            if (node->ic_class && node->ic_class->member_lst
                && node->ic_class->ptr_stars_cnt == 0)
            {
                /* Struct assign: RAX = source ptr, stack = dest addr.
                   Copy ic_class->size bytes via REP MOVSB. */
                emit_mov_rr(&cb, 2, 0);                      /* rdx = src (save) */
                emit_mov_rr(&cb, 6, 0);                      /* rsi = src */
                emit_pop(&cb, 7);                             /* rdi = dest addr */
                emit_load_imm(&cb, 1, node->ic_class->size); /* rcx = size */
                emit_cld(&cb);
                emit_rep_movsb(&cb);
                emit_mov_rr(&cb, 0, 2);                      /* rax = src (restore) */
            }
            else
            {
                i64 ssz = node->ic_data;
                if (ssz <= 0 || ssz > 8)
                {
                    ssz = 8;
                }
                emit_mov_rr(&cb, 2, 0);      /* rdx = value */
                emit_pop(&cb, 1);             /* rcx = addr */
                emit_store_mem_sz(&cb, 1, 2, ssz);   /* *addr = value */
                emit_mov_rr(&cb, 0, 2);      /* rax = value */
            }
            break;
        }

        case IC_ADD_EQU:
        case IC_SUB_EQU:
        case IC_MUL_EQU:
        case IC_DIV_EQU:
        case IC_MOD_EQU:
        case IC_AND_EQU:
        case IC_OR_EQU:
        case IC_XOR_EQU:
        case IC_SHL_EQU:
        case IC_SHR_EQU:
        {
            /* Stack: [addr] rax=rhs. Pop addr, load old, op, store.
               ic_data carries element size (0 = default 8). */
            i64 csz = node->ic_data;
            if (csz <= 0 || csz > 8)
            {
                csz = 8;
            }
            bool is_uns = node->ic_class && type_is_unsigned(node->ic_class);
            emit_mov_rr(&cb, 2, 0);                /* rdx = rhs */
            emit_pop(&cb, 1);                       /* rcx = addr */
            emit_load_mem_sz(&cb, 0, 1, csz, !is_uns); /* rax = *addr (old value) */
            if (node->ic_class && node->ic_class->raw_type == RT_F64 &&
                (node->ic_code == IC_ADD_EQU || node->ic_code == IC_SUB_EQU ||
                 node->ic_code == IC_MUL_EQU || node->ic_code == IC_DIV_EQU))
            {
                /* rax = old value, rdx = rhs, rcx = addr (preserved) */
                emit_movq_xmm0_rax(&cb);
                /* movq xmm1, rdx */
                emit8(&cb, 0x66); emit8(&cb, 0x48); emit8(&cb, 0x0F);
                emit8(&cb, 0x6E); emit8(&cb, 0xCA);
                u8 sse_op;
                switch (node->ic_code)
                {
                case IC_ADD_EQU: sse_op = 0x58; break;
                case IC_SUB_EQU: sse_op = 0x5C; break;
                case IC_MUL_EQU: sse_op = 0x59; break;
                default:         sse_op = 0x5E; break;
                }
                emit_sse_binop(&cb, sse_op);
                emit_movq_rax_xmm0(&cb);
            }
            else
            {
                switch (node->ic_code)
                {
                case IC_ADD_EQU: emit_alu_rr(&cb, 0x01, 0, 2); break;
                case IC_SUB_EQU: emit_alu_rr(&cb, 0x29, 0, 2); break;
                case IC_MUL_EQU: emit_imul_rr(&cb, 0, 2); break;
                case IC_AND_EQU: emit_alu_rr(&cb, 0x21, 0, 2); break;
                case IC_OR_EQU:  emit_alu_rr(&cb, 0x09, 0, 2); break;
                case IC_XOR_EQU: emit_alu_rr(&cb, 0x31, 0, 2); break;
                case IC_DIV_EQU:
                    emit_push(&cb, 1);
                    emit_mov_rr(&cb, 1, 2);  /* rcx = rhs (divisor) */
                    if (node->ic_class && type_is_unsigned(node->ic_class))
                    {
                        emit_alu_rr(&cb, 0x31, 2, 2);  /* xor rdx, rdx */
                        emit_div(&cb, 1);
                    }
                    else
                    {
                        emit_cqo(&cb);
                        emit_idiv(&cb, 1);
                    }
                    emit_pop(&cb, 1);
                    break;
                case IC_MOD_EQU:
                    emit_push(&cb, 1);
                    emit_mov_rr(&cb, 1, 2);  /* rcx = rhs (divisor) */
                    if (node->ic_class && type_is_unsigned(node->ic_class))
                    {
                        emit_alu_rr(&cb, 0x31, 2, 2);  /* xor rdx, rdx */
                        emit_div(&cb, 1);
                    }
                    else
                    {
                        emit_cqo(&cb);
                        emit_idiv(&cb, 1);
                    }
                    emit_mov_rr(&cb, 0, 2);  /* rax = remainder */
                    emit_pop(&cb, 1);
                    break;
                case IC_SHL_EQU:
                    emit_push(&cb, 1);
                    emit_mov_rr(&cb, 1, 2);
                    emit8(&cb, rex(true, false, false, false));
                    emit8(&cb, 0xD3); emit8(&cb, 0xE0);
                    emit_pop(&cb, 1);
                    break;
                case IC_SHR_EQU:
                    emit_push(&cb, 1);
                    emit_mov_rr(&cb, 1, 2);
                    emit8(&cb, rex(true, false, false, false));
                    emit8(&cb, 0xD3);
                    if (node->ic_class && type_is_unsigned(node->ic_class))
                    {
                        emit8(&cb, 0xE8);  /* shr rax, cl (logical) */
                    }
                    else
                    {
                        emit8(&cb, 0xF8);  /* sar rax, cl (arithmetic) */
                    }
                    emit_pop(&cb, 1);
                    break;
                default:
                    break;
                }
            }
            if (csz == 1)
            {
                if (is_uns)
                {
                    emit8(&cb, rex(true, false, false, false));
                    emit8(&cb, 0x81); emit8(&cb, 0xE0);
                    emit32(&cb, 0xFF);
                }
                else
                {
                    emit8(&cb, rex(true, false, false, false));
                    emit8(&cb, 0x0F); emit8(&cb, 0xBE); emit8(&cb, 0xC0);
                }
            }
            else if (csz == 2)
            {
                if (is_uns)
                {
                    emit8(&cb, rex(true, false, false, false));
                    emit8(&cb, 0x81); emit8(&cb, 0xE0);
                    emit32(&cb, 0xFFFF);
                }
                else
                {
                    emit8(&cb, rex(true, false, false, false));
                    emit8(&cb, 0x0F); emit8(&cb, 0xBF); emit8(&cb, 0xC0);
                }
            }
            else if (csz == 4)
            {
                if (is_uns)
                {
                    /* Zero-extend 32-bit result: mov eax, eax */
                    emit8(&cb, 0x89); emit8(&cb, 0xC0);
                }
                else
                {
                    /* Sign-extend 32-bit result: movsxd rax, eax */
                    emit8(&cb, rex(true, false, false, false));
                    emit8(&cb, 0x63); emit8(&cb, 0xC0);
                }
            }
            emit_store_mem_sz(&cb, 1, 0, csz);   /* *addr = new rax */
            break;
        }

        case IC_ADDR:
            /* rax already has address from LEA_LOCAL or LEA_GLOBAL -- nop */
            break;

        case IC_DEREF:
        {
            /* rax has pointer, load value (size-aware, sign-aware) */
            i64 dsz = node->ic_data;
            if (dsz <= 0 || dsz > 8)
            {
                dsz = 8;
            }
            bool sext = (node->ic_class &&
                         node->ic_class->ptr_stars_cnt == 0 &&
                         !node->ic_class->member_lst &&
                         type_is_signed(node->ic_class));
            emit_load_mem_sz(&cb, 0, 0, dsz, sext);
            break;
        }

        case IC_PP_:
        {
            /* pre-increment: rax = addr. inc/add [mem], load new.
               ic_data > 0: value size (1/2/4 byte inc, 0 → qword).
               ic_data < 0: pointer stride (add abs(ic_data) to qword). */
            i64 pp_sz = node->ic_data;
            emit_mov_rr(&cb, 1, 0);      /* rcx = addr */
            if (pp_sz < 0)
            {
                /* add qword [rcx], stride: 48 81 01 imm32 */
                i64 stride = -pp_sz;
                emit8(&cb, rex(true, false, false, false));
                emit8(&cb, 0x81); emit8(&cb, 0x01);
                emit32(&cb, (u32)stride);
                emit_load_mem(&cb, 0, 1);
            }
            else if (pp_sz == 1)
            {
                emit8(&cb, 0xFE); emit8(&cb, 0x01);
                emit_load_mem_sz(&cb, 0, 1, 1, false);
            }
            else if (pp_sz == 2)
            {
                emit8(&cb, 0x66);
                emit8(&cb, 0xFF); emit8(&cb, 0x01);
                emit_load_mem_sz(&cb, 0, 1, 2, false);
            }
            else if (pp_sz == 4)
            {
                emit8(&cb, 0xFF); emit8(&cb, 0x01);
                emit_load_mem_sz(&cb, 0, 1, 4, false);
            }
            else
            {
                emit8(&cb, rex(true, false, false, false));
                emit8(&cb, 0xFF); emit8(&cb, 0x01);
                emit_load_mem(&cb, 0, 1);
            }
            break;
        }

        case IC_MM_:
        {
            /* pre-decrement: ic_data > 0 = value size, < 0 = ptr stride. */
            i64 mm_sz = node->ic_data;
            emit_mov_rr(&cb, 1, 0);      /* rcx = addr */
            if (mm_sz < 0)
            {
                /* sub qword [rcx], stride: 48 81 29 imm32 */
                i64 stride = -mm_sz;
                emit8(&cb, rex(true, false, false, false));
                emit8(&cb, 0x81); emit8(&cb, 0x29);
                emit32(&cb, (u32)stride);
                emit_load_mem(&cb, 0, 1);
            }
            else if (mm_sz == 1)
            {
                emit8(&cb, 0xFE); emit8(&cb, 0x09);
                emit_load_mem_sz(&cb, 0, 1, 1, false);
            }
            else if (mm_sz == 2)
            {
                emit8(&cb, 0x66);
                emit8(&cb, 0xFF); emit8(&cb, 0x09);
                emit_load_mem_sz(&cb, 0, 1, 2, false);
            }
            else if (mm_sz == 4)
            {
                emit8(&cb, 0xFF); emit8(&cb, 0x09);
                emit_load_mem_sz(&cb, 0, 1, 4, false);
            }
            else
            {
                emit8(&cb, rex(true, false, false, false));
                emit8(&cb, 0xFF); emit8(&cb, 0x09);
                emit_load_mem(&cb, 0, 1);
            }
            break;
        }

        case IC__PP:
        {
            /* post-increment: rax = addr from LEA.
               Save old, inc/add [mem], result = old.
               ic_data > 0: value size. < 0: pointer stride. */
            i64 pp_sz = node->ic_data;
            emit_mov_rr(&cb, 1, 0);      /* rcx = addr */
            if (pp_sz < 0)
            {
                /* load old, then add stride */
                i64 stride = -pp_sz;
                emit_load_mem(&cb, 0, 1);
                emit8(&cb, rex(true, false, false, false));
                emit8(&cb, 0x81); emit8(&cb, 0x01);
                emit32(&cb, (u32)stride);
            }
            else if (pp_sz == 1)
            {
                emit_load_mem_sz(&cb, 0, 1, 1, false);
                emit8(&cb, 0xFE); emit8(&cb, 0x01);
            }
            else if (pp_sz == 2)
            {
                emit_load_mem_sz(&cb, 0, 1, 2, false);
                emit8(&cb, 0x66);
                emit8(&cb, 0xFF); emit8(&cb, 0x01);
            }
            else if (pp_sz == 4)
            {
                emit_load_mem_sz(&cb, 0, 1, 4, false);
                emit8(&cb, 0xFF); emit8(&cb, 0x01);
            }
            else
            {
                emit_load_mem(&cb, 0, 1);
                emit8(&cb, rex(true, false, false, false));
                emit8(&cb, 0xFF); emit8(&cb, 0x01);
            }
            break;
        }

        case IC__MM:
        {
            /* post-decrement: ic_data > 0 = value size, < 0 = ptr stride. */
            i64 mm_sz = node->ic_data;
            emit_mov_rr(&cb, 1, 0);      /* rcx = addr */
            if (mm_sz < 0)
            {
                i64 stride = -mm_sz;
                emit_load_mem(&cb, 0, 1);
                emit8(&cb, rex(true, false, false, false));
                emit8(&cb, 0x81); emit8(&cb, 0x29);
                emit32(&cb, (u32)stride);
            }
            else if (mm_sz == 1)
            {
                emit_load_mem_sz(&cb, 0, 1, 1, false);
                emit8(&cb, 0xFE); emit8(&cb, 0x09);
            }
            else if (mm_sz == 2)
            {
                emit_load_mem_sz(&cb, 0, 1, 2, false);
                emit8(&cb, 0x66);
                emit8(&cb, 0xFF); emit8(&cb, 0x09);
            }
            else if (mm_sz == 4)
            {
                emit_load_mem_sz(&cb, 0, 1, 4, false);
                emit8(&cb, 0xFF); emit8(&cb, 0x09);
            }
            else
            {
                emit_load_mem(&cb, 0, 1);
                emit8(&cb, rex(true, false, false, false));
                emit8(&cb, 0xFF); emit8(&cb, 0x09);
            }
            break;
        }

        case IC_MEMBER:
        {
            /* rax has struct address, add field offset (no load) */
            i32 offset = (i32)node->ic_data;
            if (offset != 0)
            {
                emit_load_imm(&cb, 1, (i64)offset);
                emit_alu_rr(&cb, 0x01, 0, 1);    /* add rax, offset */
            }
            break;
        }

        case IC_TYPECAST:
        {
            hash_class_t *tgt = node->ic_class;
            u8 src_rt = (u8)node->ic_data;
            if (tgt)
            {
                u8 rt = tgt->raw_type;
                /* pointer casts are pure reinterpretation -- no narrowing */
                if (tgt->ptr_stars_cnt > 0)
                {
                    /* nop */
                }
                else if (rt == RT_F64 && src_rt != RT_F64)
                {
                    /* int → f64: cvtsi2sd xmm0, rax; movq rax, xmm0 */
                    emit_cvtsi2sd_xmm0_rax(&cb);
                    emit_movq_rax_xmm0(&cb);
                }
                else if (rt != RT_F64 && src_rt == RT_F64)
                {
                    /* f64 → int: movq xmm0, rax; cvttsd2si rax, xmm0 */
                    emit_movq_xmm0_rax(&cb);
                    emit_cvttsd2si_rax_xmm0(&cb);
                }
                else if (rt == RT_U8)
                {
                    /* narrowing to u8: and rax, 0xFF */
                    emit8(&cb, rex(true, false, false, false));
                    emit8(&cb, 0x81); emit8(&cb, 0xE0);
                    emit32(&cb, 0xFF);
                }
                else if (rt == RT_I8)
                {
                    /* narrowing to i8: movsx rax, al */
                    emit8(&cb, rex(true, false, false, false));
                    emit8(&cb, 0x0F); emit8(&cb, 0xBE); emit8(&cb, 0xC0);
                }
                else if (rt == RT_U16)
                {
                    emit8(&cb, rex(true, false, false, false));
                    emit8(&cb, 0x81); emit8(&cb, 0xE0);
                    emit32(&cb, 0xFFFF);
                }
                else if (rt == RT_I16)
                {
                    emit8(&cb, rex(true, false, false, false));
                    emit8(&cb, 0x0F); emit8(&cb, 0xBF); emit8(&cb, 0xC0);
                }
                else if (rt == RT_U32)
                {
                    /* Zero-extend 32→64: mov eax, eax */
                    emit8(&cb, 0x89); emit8(&cb, 0xC0);
                }
                else if (rt == RT_I32)
                {
                    /* movsxd rax, eax */
                    emit8(&cb, rex(true, false, false, false));
                    emit8(&cb, 0x63); emit8(&cb, 0xC0);
                }
                /* else: same-size reinterpret = nop */
            }
            break;
        }

        case IC_SIZEOF:
            emit_load_imm(&cb, 0, node->ic_data);
            break;

        case IC_CALL_INDIRECT2:
        {
            /* Forward ref: ic_data = &symbol->exe_addr (double indirection)
               ic_flags = arg_count */
            u32 argc = node->ic_flags;
            if (argc <= 6)
            {
                for (i32 i = (i32)argc - 1; i >= 0; i--)
                {
                    emit_pop(&cb, arg_regs[i]);
                }
            }
            else
            {
                u32 stack_argc = argc - 6;
                emit_mov_rr(&cb, 11, 4);
                emit_sub_rsp_imm(&cb, (i32)(stack_argc * 8));
                emit_mov_rr(&cb, 10, 4);
                for (u32 i = 0; i < argc; i++)
                {
                    i32 disp = (i32)((argc - 1 - i) * 8);
                    emit_load_reg_disp(&cb, 0, 11, disp);
                    if (i < 6)
                    {
                        emit_mov_rr(&cb, arg_regs[i], 0);
                    }
                    else
                    {
                        emit_store_reg_disp(&cb, 10, 0, (i32)((i - 6) * 8));
                    }
                }
            }
            emit_mov_imm64(&cb, 0, (u64)node->ic_data);
            emit_load_mem(&cb, 0, 0);    /* rax = *(&exe_addr) = actual addr */
            emit_test_rr(&cb, 0);
            i32 skip_call = emit_jcc(&cb, 0x04);   /* jz skip */
            emit_call_reg(&cb, 0);
            patch_jmp(&cb, skip_call);
            if (argc > 6)
            {
                emit_add_rsp_imm(&cb, (i32)((argc + argc - 6) * 8));
            }
            break;
        }

        case IC_LOAD_ARG:
        {
            /* Spill function argument from register/stack to local slot.
               ic_data = arg_idx (low 32) | offset (high 32, sign-extended) */
            i32 idx = (i32)(node->ic_data & 0xFFFFFFFF);
            i32 offset = (i32)(node->ic_data >> 32);
            if (idx < 6)
            {
                emit_store_rbp(&cb, arg_regs[idx], offset);
            }
            else
            {
                /* Stack args at [rbp + 16 + (idx-6)*8] */
                emit_load_rbp(&cb, 0, 16 + (idx - 6) * 8);
                emit_store_rbp(&cb, 0, offset);
            }
            break;
        }

        case IC_AND_AND:
        case IC_OR_OR:
            /* Short-circuit is handled via JZ/JNZ+LABEL in parser.
               These opcodes exist for reference but shouldn't appear in IC. */
            break;

        case IC_ASM:
        {
            u8 *bytes = (u8 *)(uintptr_t)node->ic_data;
            u32 len = node->ic_flags;
            for (u32 i = 0; i < len; i++)
            {
                emit8(&cb, bytes[i]);
            }
            break;
        }

        case IC_VA_START:
        {
            /* Save all 6 SysV arg registers to save area, init __va_pos.
               ic_data: low 32 = va_save_off, high 32 = va_pos_off
               ic_flags = declared arg count (initial va_pos value) */
            i32 save_off = (i32)(node->ic_data & 0xFFFFFFFF);
            i32 pos_off  = (i32)(node->ic_data >> 32);
            u32 init_pos = node->ic_flags;
            /* Save arg registers: rdi, rsi, rdx, rcx, r8, r9 */
            for (i32 i = 0; i < 6; i++)
            {
                emit_store_rbp(&cb, arg_regs[i], save_off + i * 8);
            }
            /* Init __va_pos = declared arg count */
            emit_load_imm(&cb, 0, (i64)init_pos);
            emit_store_rbp(&cb, 0, pos_off);
            break;
        }

        case IC_VA_ARG:
        {
            /* Read next variadic arg from save area, advance __va_pos.
               ic_data: low 32 = va_pos_off, high 32 = va_save_off */
            i32 pos_off  = (i32)(node->ic_data & 0xFFFFFFFF);
            i32 save_off = (i32)(node->ic_data >> 32);
            /* rcx = __va_pos */
            emit_load_rbp(&cb, 1, pos_off);
            /* rax = &save_area[0] */
            emit_lea_rbp(&cb, 0, save_off);
            /* rax = save_area[__va_pos * 8] = *(rax + rcx*8) */
            /* REX.W 8B 04 C8 = mov rax, [rax + rcx*8] */
            emit8(&cb, 0x48); emit8(&cb, 0x8B); emit8(&cb, 0x04); emit8(&cb, 0xC8);
            /* __va_pos++ */
            emit_load_rbp(&cb, 1, pos_off);
            /* inc rcx: REX.W FF C1 */
            emit8(&cb, 0x48); emit8(&cb, 0xFF); emit8(&cb, 0xC1);
            emit_store_rbp(&cb, 1, pos_off);
            break;
        }

        case IC_VA_LIST_PTR:
        {
            /* Produce pointer to first variadic arg in save area.
               ic_data: low 32 = va_save_off, high 32 = arg_cnt
               Result: rax = rbp + va_save_off + arg_cnt * 8 */
            i32 save_off = (i32)(node->ic_data & 0xFFFFFFFF);
            u32 arg_cnt  = (u32)(node->ic_data >> 32);
            i32 first_va_off = save_off + (i32)(arg_cnt * 8);
            emit_lea_rbp(&cb, 0, first_va_off);
            break;
        }

        case IC_NOP1:
            emit8(&cb, 0x90);   /* NOP -- steppable debug anchor */
            break;
        case IC_END_EXP:
        case IC_END:
        default:
            break;
        }

        node = node->next;
    }

    /* Fixup: resolve jump→label linkage (ic_class points to target IC_LABEL node) */
    node = cc->ic_head.next;
    while (node != &cc->ic_head)
    {
        if ((node->ic_code == IC_JZ || node->ic_code == IC_JNZ || node->ic_code == IC_JMP)
            && node->ic_class != (0))
        {
            ic_node_t *lbl = (ic_node_t *)(void *)node->ic_class;
            i32 jmp_off = (i32)node->ic_data;
            i32 lbl_pos = (i32)lbl->ic_data;
            patch32(&cb, jmp_off, lbl_pos - (jmp_off + 4));
        }
        else if (node->ic_code == IC_SWITCH_TABLE)
        {
            switch_table_t *tbl = (switch_table_t *)(uintptr_t)node->ic_data;

            /* Patch ja-default rel32 */
            ic_node_t *def_lbl = tbl->default_label;
            i32 def_pos = (i32)def_lbl->ic_data;
            patch32(&cb, tbl->default_patch, def_pos - (tbl->default_patch + 4));

            /* Patch each table entry: relative offset from table base */
            i32 tbl_base = tbl->table_code_off;
            for (u32 ti = 0; ti < tbl->table_size; ti++)
            {
                ic_node_t *lbl = tbl->labels[ti];
                i32 lbl_pos = (i32)lbl->ic_data;
                i32 entry_off = tbl_base + (i32)(ti * 4);
                patch32(&cb, entry_off, lbl_pos - tbl_base);
            }

            /* Free table descriptor */
            free(tbl->labels);
            free(tbl);
            node->ic_data = 0;
        }
        node = node->next;
    }

    /* Copy to executable memory */
    if (cb.len == 0 || cb.oom)
    {
        free(cb.buf);
        if (out_size)
        {
            *out_size = 0;
        }
        return (0);
    }

    code_heap_t *heap = (code_heap_t *)cc->code_heap;
    void *exe = (0);
    if (heap)
    {
        exe = code_alloc(heap, (u32)cb.len);
        memcpy(exe, cb.buf, (size_t)cb.len);
    }
    else
    {
        /* fallback: use regular malloc (identity-mapped, ring 0 = executable) */
        exe = malloc((size_t)cb.len);
        if (exe)
        {
            memcpy(exe, cb.buf, (size_t)cb.len);
        }
    }

    if (out_size)
    {
        *out_size = (i64)cb.len;
    }

    /* fixup stmt_map entries: rebase offsets to final executable addresses */
    if (exe && cc->stmt_map)
    {
        for (u32 si = stmt_map_start; si < cc->stmt_map->count; si++)
        {
            cc->stmt_map->entries[si].code_addr += (u64)exe;
        }
    }

    free(cb.buf);
    return exe;
}
