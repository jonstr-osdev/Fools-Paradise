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
#include "arch/smp.h"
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

/* load reg with value -- picks smallest encoding (zero-ext 32-bit for u32) */
static void emit_load_imm(codebuf_t *cb, int reg, i64 val)
{
    if (val == 0)
    {
        if (reg >= 8)
        {
            emit8(cb, rex(false, true, false, true));
        }
        emit8(cb, 0x31);
        emit8(cb, (u8)(0xC0 | ((reg & 7) << 3) | (reg & 7)));
    }
    else if (val > 0 && (u64)val <= 0xFFFFFFFFULL)
    {
        if (reg >= 8)
        {
            emit8(cb, rex(false, false, false, true));
        }
        emit8(cb, (u8)(0xB8 + (reg & 7)));
        emit32(cb, (u32)val);
    }
    else if (val >= -2147483648LL && val < 0)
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

/* mov [rbp + disp], reg */
static void emit_store_rbp(codebuf_t *cb, int reg, i32 disp)
{
    emit8(cb, rex(true, reg >= 8, false, false));
    emit8(cb, 0x89);
    if (disp >= -128 && disp <= 127)
    {
        emit8(cb, (u8)(0x45 | ((reg & 7) << 3)));
        emit8(cb, (u8)(i8)disp);
    }
    else
    {
        emit8(cb, (u8)(0x85 | ((reg & 7) << 3)));
        emit32(cb, (u32)disp);
    }
}

/* mov reg, [rbp + disp] */
static void emit_load_rbp(codebuf_t *cb, int reg, i32 disp)
{
    emit8(cb, rex(true, reg >= 8, false, false));
    emit8(cb, 0x8B);
    if (disp >= -128 && disp <= 127)
    {
        emit8(cb, (u8)(0x45 | ((reg & 7) << 3)));
        emit8(cb, (u8)(i8)disp);
    }
    else
    {
        emit8(cb, (u8)(0x85 | ((reg & 7) << 3)));
        emit32(cb, (u32)disp);
    }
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

/* inline break-check -- per-CPU GS:[jit_poll] so APs running SMP jobs never trap */
static void emit_break_check(codebuf_t *cb)
{
    if (g_smp_ready)
    {
        u32 off = (u32)__builtin_offsetof(cpu_t, jit_poll);
        emit8(cb, 0x65);                                     /* gs: */
        emit8(cb, 0x83); emit8(cb, 0x3C); emit8(cb, 0x25);   /* cmp dword gs:[disp32], 0 */
        emit32(cb, off);
        emit8(cb, 0x00);
        emit8(cb, 0x74); emit8(cb, 0x01);                    /* jz +1 */
        emit8(cb, 0xCC);                                     /* int3  */
        return;
    }
    u64 addr = (u64)(uintptr_t)&g_jit_poll;
    if (addr <= 0x7FFFFFFFULL)
    {
        emit8(cb, 0x83); emit8(cb, 0x3C); emit8(cb, 0x25);  /* cmp dword [disp32], 0 */
        emit32(cb, (u32)addr);
        emit8(cb, 0x00);
        emit8(cb, 0x74); emit8(cb, 0x01);                    /* jz +1 */
        emit8(cb, 0xCC);                                     /* int3  */
    }
    else
    {
        emit_mov_imm64(cb, 11, addr);                        /* movabs r11, &flag */
        emit8(cb, 0x45); emit8(cb, 0x8B); emit8(cb, 0x1B);   /* mov r11d, [r11]   */
        emit8(cb, 0x45); emit8(cb, 0x85); emit8(cb, 0xDB);   /* test r11d, r11d   */
        emit8(cb, 0x74); emit8(cb, 0x01);                    /* jz +1             */
        emit8(cb, 0xCC);                                     /* int3              */
    }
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
    else if (rt == RT_U32 || rt == RT_F32)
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

/* Compact ModRM (+ SIB for RSP/R12) + disp0/disp8/disp32 for [base + disp] */
static void emit_modrm_disp(codebuf_t *cb, int reg, int base, i32 disp)
{
    u8 r = (u8)(reg & 7);
    u8 rm = (u8)(base & 7);
    if (disp == 0 && rm != 5)
    {
        emit8(cb, (u8)((r << 3) | rm));
        if (rm == 4)
        {
            emit8(cb, 0x24);
        }
    }
    else if (disp >= -128 && disp <= 127)
    {
        emit8(cb, (u8)(0x40 | (r << 3) | rm));
        if (rm == 4)
        {
            emit8(cb, 0x24);
        }
        emit8(cb, (u8)(i8)disp);
    }
    else
    {
        emit8(cb, (u8)(0x80 | (r << 3) | rm));
        if (rm == 4)
        {
            emit8(cb, 0x24);
        }
        emit32(cb, (u32)disp);
    }
}

/* Size-aware load from [base + disp]: movzx/movsx for 1/2, mov/movsxd for 4, mov for 8 */
static void emit_load_mem_disp_sz(codebuf_t *cb, int dst, int base, i32 disp,
                                  i64 sz, bool sign_extend)
{
    if (sz == 1)
    {
        emit8(cb, rex(true, dst >= 8, false, base >= 8));
        emit8(cb, 0x0F);
        emit8(cb, sign_extend ? 0xBE : 0xB6);
        emit_modrm_disp(cb, dst, base, disp);
    }
    else if (sz == 2)
    {
        emit8(cb, rex(true, dst >= 8, false, base >= 8));
        emit8(cb, 0x0F);
        emit8(cb, sign_extend ? 0xBF : 0xB7);
        emit_modrm_disp(cb, dst, base, disp);
    }
    else if (sz == 4)
    {
        if (sign_extend)
        {
            emit8(cb, rex(true, dst >= 8, false, base >= 8));
            emit8(cb, 0x63);
            emit_modrm_disp(cb, dst, base, disp);
        }
        else
        {
            if (dst >= 8 || base >= 8)
            {
                emit8(cb, rex(false, dst >= 8, false, base >= 8));
            }
            emit8(cb, 0x8B);
            emit_modrm_disp(cb, dst, base, disp);
        }
    }
    else
    {
        emit8(cb, rex(true, dst >= 8, false, base >= 8));
        emit8(cb, 0x8B);
        emit_modrm_disp(cb, dst, base, disp);
    }
}

/* Size-aware store to [base + disp] */
static void emit_store_mem_disp_sz(codebuf_t *cb, int base, i32 disp,
                                   int src, i64 sz)
{
    if (sz == 1)
    {
        if (base >= 8 || src >= 8 || src >= 4)
        {
            emit8(cb, rex(false, src >= 8, false, base >= 8));
        }
        emit8(cb, 0x88);
        emit_modrm_disp(cb, src, base, disp);
    }
    else if (sz == 2)
    {
        emit8(cb, 0x66);
        if (base >= 8 || src >= 8)
        {
            emit8(cb, rex(false, src >= 8, false, base >= 8));
        }
        emit8(cb, 0x89);
        emit_modrm_disp(cb, src, base, disp);
    }
    else if (sz == 4)
    {
        if (base >= 8 || src >= 8)
        {
            emit8(cb, rex(false, src >= 8, false, base >= 8));
        }
        emit8(cb, 0x89);
        emit_modrm_disp(cb, src, base, disp);
    }
    else
    {
        emit8(cb, rex(true, src >= 8, false, base >= 8));
        emit8(cb, 0x89);
        emit_modrm_disp(cb, src, base, disp);
    }
}

/* Size-aware load: movzx/movsx for 1/2, mov/movsxd for 4, mov for 8 */
static void emit_load_mem_sz(codebuf_t *cb, int dst, int src, i64 sz,
                             bool sign_extend)
{
    emit_load_mem_disp_sz(cb, dst, src, 0, sz, sign_extend);
}

/* Size-aware store: byte/word/dword/qword */
static void emit_store_mem_sz(codebuf_t *cb, int addr_reg, int src_reg, i64 sz)
{
    emit_store_mem_disp_sz(cb, addr_reg, 0, src_reg, sz);
}

/* Direct memory inc/dec/add/sub on [rbp + disp] */
static void emit_local_step_rbp(codebuf_t *cb, i32 disp, i64 sz, i64 stride, bool is_dec)
{
    if (stride > 1)
    {
        /* pointer stride: add/sub qword [rbp + disp], imm */
        u8 ext = is_dec ? 5 : 0;
        emit8(cb, rex(true, false, false, false));
        if (stride >= -128 && stride <= 127)
        {
            emit8(cb, 0x83);
            emit_modrm_disp(cb, ext, 5, disp);
            emit8(cb, (u8)(i8)stride);
        }
        else
        {
            emit8(cb, 0x81);
            emit_modrm_disp(cb, ext, 5, disp);
            emit32(cb, (u32)(i32)stride);
        }
        return;
    }

    u8 ext = is_dec ? 1 : 0;
    if (sz == 1)
    {
        emit8(cb, 0xFE);
        emit_modrm_disp(cb, ext, 5, disp);
    }
    else if (sz == 2)
    {
        emit8(cb, 0x66);
        emit8(cb, 0xFF);
        emit_modrm_disp(cb, ext, 5, disp);
    }
    else if (sz == 4)
    {
        emit8(cb, 0xFF);
        emit_modrm_disp(cb, ext, 5, disp);
    }
    else
    {
        emit8(cb, rex(true, false, false, false));
        emit8(cb, 0xFF);
        emit_modrm_disp(cb, ext, 5, disp);
    }
}

/* ==================================================================== */
/* Phase 2: Extended x86-64 / SIB / SSE2 encoding helpers               */
/* ==================================================================== */

static void emit_modrm_sib_disp(codebuf_t *cb, int reg, int base, int idx,
                                u8 scale, i32 disp)
{
    u8 r = (u8)(reg & 7);
    u8 b = (u8)(base & 7);
    u8 x = (u8)(idx & 7);
    u8 ss = (scale == 8) ? 3 : (scale == 4) ? 2 : (scale == 2) ? 1 : 0;
    u8 sib = (u8)((ss << 6) | (x << 3) | b);

    if (disp == 0 && b != 5)
    {
        emit8(cb, (u8)((r << 3) | 4));
        emit8(cb, sib);
    }
    else if (disp >= -128 && disp <= 127)
    {
        emit8(cb, (u8)(0x40 | (r << 3) | 4));
        emit8(cb, sib);
        emit8(cb, (u8)(i8)disp);
    }
    else
    {
        emit8(cb, (u8)(0x80 | (r << 3) | 4));
        emit8(cb, sib);
        emit32(cb, (u32)disp);
    }
}

static void emit_load_sib_sz(codebuf_t *cb, int dst, int base, int idx,
                             u8 scale, i32 disp, i64 sz, bool sign_extend)
{
    if (sz == 1)
    {
        emit8(cb, rex(true, dst >= 8, idx >= 8, base >= 8));
        emit8(cb, 0x0F);
        emit8(cb, sign_extend ? 0xBE : 0xB6);
        emit_modrm_sib_disp(cb, dst, base, idx, scale, disp);
    }
    else if (sz == 2)
    {
        emit8(cb, rex(true, dst >= 8, idx >= 8, base >= 8));
        emit8(cb, 0x0F);
        emit8(cb, sign_extend ? 0xBF : 0xB7);
        emit_modrm_sib_disp(cb, dst, base, idx, scale, disp);
    }
    else if (sz == 4)
    {
        if (sign_extend)
        {
            emit8(cb, rex(true, dst >= 8, idx >= 8, base >= 8));
            emit8(cb, 0x63);
            emit_modrm_sib_disp(cb, dst, base, idx, scale, disp);
        }
        else
        {
            if (dst >= 8 || idx >= 8 || base >= 8)
            {
                emit8(cb, rex(false, dst >= 8, idx >= 8, base >= 8));
            }
            emit8(cb, 0x8B);
            emit_modrm_sib_disp(cb, dst, base, idx, scale, disp);
        }
    }
    else
    {
        emit8(cb, rex(true, dst >= 8, idx >= 8, base >= 8));
        emit8(cb, 0x8B);
        emit_modrm_sib_disp(cb, dst, base, idx, scale, disp);
    }
}

static void emit_store_sib_sz(codebuf_t *cb, int base, int idx, u8 scale,
                              i32 disp, int src, i64 sz)
{
    if (sz == 1)
    {
        if (base >= 8 || idx >= 8 || src >= 8 || src >= 4)
        {
            emit8(cb, rex(false, src >= 8, idx >= 8, base >= 8));
        }
        emit8(cb, 0x88);
        emit_modrm_sib_disp(cb, src, base, idx, scale, disp);
    }
    else if (sz == 2)
    {
        emit8(cb, 0x66);
        if (base >= 8 || idx >= 8 || src >= 8)
        {
            emit8(cb, rex(false, src >= 8, idx >= 8, base >= 8));
        }
        emit8(cb, 0x89);
        emit_modrm_sib_disp(cb, src, base, idx, scale, disp);
    }
    else if (sz == 4)
    {
        if (base >= 8 || idx >= 8 || src >= 8)
        {
            emit8(cb, rex(false, src >= 8, idx >= 8, base >= 8));
        }
        emit8(cb, 0x89);
        emit_modrm_sib_disp(cb, src, base, idx, scale, disp);
    }
    else
    {
        emit8(cb, rex(true, src >= 8, idx >= 8, base >= 8));
        emit8(cb, 0x89);
        emit_modrm_sib_disp(cb, src, base, idx, scale, disp);
    }
}

static void emit_lea_disp(codebuf_t *cb, int dst, int base, i32 disp)
{
    emit8(cb, rex(true, dst >= 8, false, base >= 8));
    emit8(cb, 0x8D);
    emit_modrm_disp(cb, dst, base, disp);
}

static void emit_lea_sib_disp(codebuf_t *cb, int dst, int base, int idx,
                              u8 scale, i32 disp)
{
    emit8(cb, rex(true, dst >= 8, idx >= 8, base >= 8));
    emit8(cb, 0x8D);
    emit_modrm_sib_disp(cb, dst, base, idx, scale, disp);
}

static void emit_alu_reg_imm(codebuf_t *cb, int reg, u8 modrm_ext, i64 imm)
{
    emit8(cb, rex(true, false, false, reg >= 8));
    if (imm >= -128 && imm <= 127)
    {
        emit8(cb, 0x83);
        emit8(cb, (u8)(0xC0 | (modrm_ext << 3) | (reg & 7)));
        emit8(cb, (u8)(i8)imm);
    }
    else
    {
        emit8(cb, 0x81);
        emit8(cb, (u8)(0xC0 | (modrm_ext << 3) | (reg & 7)));
        emit32(cb, (u32)(i32)imm);
    }
}

static void emit_imul_reg_imm(codebuf_t *cb, int dst, int src, i32 imm)
{
    emit8(cb, rex(true, dst >= 8, false, src >= 8));
    if (imm >= -128 && imm <= 127)
    {
        emit8(cb, 0x6B);
        emit8(cb, (u8)(0xC0 | ((dst & 7) << 3) | (src & 7)));
        emit8(cb, (u8)(i8)imm);
    }
    else
    {
        emit8(cb, 0x69);
        emit8(cb, (u8)(0xC0 | ((dst & 7) << 3) | (src & 7)));
        emit32(cb, (u32)imm);
    }
}

/* modrm_ext: 4=SHL, 5=SHR, 7=SAR */
static void emit_shift_reg_imm(codebuf_t *cb, int reg, u8 modrm_ext, u8 imm)
{
    emit8(cb, rex(true, false, false, reg >= 8));
    emit8(cb, 0xC1);
    emit8(cb, (u8)(0xC0 | (modrm_ext << 3) | (reg & 7)));
    emit8(cb, imm);
}

static void emit_shift_reg_cl(codebuf_t *cb, int reg, u8 modrm_ext)
{
    emit8(cb, rex(true, false, false, reg >= 8));
    emit8(cb, 0xD3);
    emit8(cb, (u8)(0xC0 | (modrm_ext << 3) | (reg & 7)));
}

static void emit_setcc_reg(codebuf_t *cb, int reg, u8 cc)
{
    if (reg >= 4)
    {
        emit8(cb, rex(false, false, false, reg >= 8));
    }
    emit8(cb, 0x0F);
    emit8(cb, (u8)(0x90 | cc));
    emit8(cb, (u8)(0xC0 | (reg & 7)));
}

static void emit_movzx_reg8(codebuf_t *cb, int reg)
{
    emit8(cb, rex(true, reg >= 8, false, reg >= 8));
    emit8(cb, 0x0F);
    emit8(cb, 0xB6);
    emit8(cb, (u8)(0xC0 | ((reg & 7) << 3) | (reg & 7)));
}

static void emit_canonicalize_reg(codebuf_t *cb, int reg, i64 sz, bool sext)
{
    if (sz == 1)
    {
        emit8(cb, rex(true, reg >= 8, false, reg >= 8));
        emit8(cb, 0x0F);
        emit8(cb, sext ? 0xBE : 0xB6);
        emit8(cb, (u8)(0xC0 | ((reg & 7) << 3) | (reg & 7)));
    }
    else if (sz == 2)
    {
        emit8(cb, rex(true, reg >= 8, false, reg >= 8));
        emit8(cb, 0x0F);
        emit8(cb, sext ? 0xBF : 0xB7);
        emit8(cb, (u8)(0xC0 | ((reg & 7) << 3) | (reg & 7)));
    }
    else if (sz == 4)
    {
        if (sext)
        {
            emit8(cb, rex(true, reg >= 8, false, reg >= 8));
            emit8(cb, 0x63);
            emit8(cb, (u8)(0xC0 | ((reg & 7) << 3) | (reg & 7)));
        }
        else
        {
            if (reg >= 8)
            {
                emit8(cb, rex(false, true, false, true));
            }
            emit8(cb, 0x89);
            emit8(cb, (u8)(0xC0 | ((reg & 7) << 3) | (reg & 7)));
        }
    }
}

/* Extended SSE2 reg/mem helpers (support xmm0..xmm15, all GPRs, f32 & f64) */
static void emit_mov_xmm_gpr(codebuf_t *cb, int xmm, int gpr, bool is_f32)
{
    emit8(cb, 0x66);
    if (!is_f32 || xmm >= 8 || gpr >= 8)
    {
        emit8(cb, rex(!is_f32, xmm >= 8, false, gpr >= 8));
    }
    emit8(cb, 0x0F);
    emit8(cb, 0x6E);
    emit8(cb, (u8)(0xC0 | ((xmm & 7) << 3) | (gpr & 7)));
}

static void emit_mov_gpr_xmm(codebuf_t *cb, int gpr, int xmm, bool is_f32)
{
    emit8(cb, 0x66);
    if (!is_f32 || xmm >= 8 || gpr >= 8)
    {
        emit8(cb, rex(!is_f32, xmm >= 8, false, gpr >= 8));
    }
    emit8(cb, 0x0F);
    emit8(cb, 0x7E);
    emit8(cb, (u8)(0xC0 | ((xmm & 7) << 3) | (gpr & 7)));
}

static void emit_movf_rr(codebuf_t *cb, int dst_x, int src_x, bool is_f32)
{
    emit8(cb, is_f32 ? 0xF3 : 0xF2);
    if (dst_x >= 8 || src_x >= 8)
    {
        emit8(cb, rex(false, dst_x >= 8, false, src_x >= 8));
    }
    emit8(cb, 0x0F);
    emit8(cb, 0x10);
    emit8(cb, (u8)(0xC0 | ((dst_x & 7) << 3) | (src_x & 7)));
}

static void emit_sse_binop_rr(codebuf_t *cb, u8 op, int dst_x, int src_x, bool is_f32)
{
    emit8(cb, is_f32 ? 0xF3 : 0xF2);
    if (dst_x >= 8 || src_x >= 8)
    {
        emit8(cb, rex(false, dst_x >= 8, false, src_x >= 8));
    }
    emit8(cb, 0x0F);
    emit8(cb, op);
    emit8(cb, (u8)(0xC0 | ((dst_x & 7) << 3) | (src_x & 7)));
}

static void emit_ucomif_rr(codebuf_t *cb, int a_x, int b_x, bool is_f32)
{
    if (!is_f32)
    {
        emit8(cb, 0x66);
    }
    if (a_x >= 8 || b_x >= 8)
    {
        emit8(cb, rex(false, a_x >= 8, false, b_x >= 8));
    }
    emit8(cb, 0x0F);
    emit8(cb, 0x2E);
    emit8(cb, (u8)(0xC0 | ((a_x & 7) << 3) | (b_x & 7)));
}

static void emit_xorf_rr(codebuf_t *cb, int x, bool is_f32)
{
    if (!is_f32)
    {
        emit8(cb, 0x66);
    }
    if (x >= 8)
    {
        emit8(cb, rex(false, true, false, true));
    }
    emit8(cb, 0x0F);
    emit8(cb, 0x57);
    emit8(cb, (u8)(0xC0 | ((x & 7) << 3) | (x & 7)));
}

static void emit_cvtsi2f_rr(codebuf_t *cb, int xmm, int gpr, bool is_f32)
{
    emit8(cb, is_f32 ? 0xF3 : 0xF2);
    emit8(cb, rex(true, xmm >= 8, false, gpr >= 8));
    emit8(cb, 0x0F);
    emit8(cb, 0x2A);
    emit8(cb, (u8)(0xC0 | ((xmm & 7) << 3) | (gpr & 7)));
}

static void emit_cvttf2si_rr(codebuf_t *cb, int gpr, int xmm, bool is_f32)
{
    emit8(cb, is_f32 ? 0xF3 : 0xF2);
    emit8(cb, rex(true, gpr >= 8, false, xmm >= 8));
    emit8(cb, 0x0F);
    emit8(cb, 0x2C);
    emit8(cb, (u8)(0xC0 | ((gpr & 7) << 3) | (xmm & 7)));
}

static void emit_cvtf2f_rr(codebuf_t *cb, int dst_x, int src_x, bool src_is_f32)
{
    emit8(cb, src_is_f32 ? 0xF3 : 0xF2);
    if (dst_x >= 8 || src_x >= 8)
    {
        emit8(cb, rex(false, dst_x >= 8, false, src_x >= 8));
    }
    emit8(cb, 0x0F);
    emit8(cb, 0x5A);
    emit8(cb, (u8)(0xC0 | ((dst_x & 7) << 3) | (src_x & 7)));
}

static void emit_movf_load_disp(codebuf_t *cb, int xmm, int base, i32 disp, bool is_f32)
{
    emit8(cb, is_f32 ? 0xF3 : 0xF2);
    if (xmm >= 8 || base >= 8)
    {
        emit8(cb, rex(false, xmm >= 8, false, base >= 8));
    }
    emit8(cb, 0x0F);
    emit8(cb, 0x10);
    emit_modrm_disp(cb, xmm, base, disp);
}

static void emit_movf_store_disp(codebuf_t *cb, int base, i32 disp, int xmm, bool is_f32)
{
    emit8(cb, is_f32 ? 0xF3 : 0xF2);
    if (xmm >= 8 || base >= 8)
    {
        emit8(cb, rex(false, xmm >= 8, false, base >= 8));
    }
    emit8(cb, 0x0F);
    emit8(cb, 0x11);
    emit_modrm_disp(cb, xmm, base, disp);
}

static void emit_movf_load_sib(codebuf_t *cb, int xmm, int base, int idx,
                               u8 scale, i32 disp, bool is_f32)
{
    emit8(cb, is_f32 ? 0xF3 : 0xF2);
    if (xmm >= 8 || idx >= 8 || base >= 8)
    {
        emit8(cb, rex(false, xmm >= 8, idx >= 8, base >= 8));
    }
    emit8(cb, 0x0F);
    emit8(cb, 0x10);
    emit_modrm_sib_disp(cb, xmm, base, idx, scale, disp);
}

static void emit_movf_store_sib(codebuf_t *cb, int base, int idx, u8 scale,
                                i32 disp, int xmm, bool is_f32)
{
    emit8(cb, is_f32 ? 0xF3 : 0xF2);
    if (xmm >= 8 || idx >= 8 || base >= 8)
    {
        emit8(cb, rex(false, xmm >= 8, idx >= 8, base >= 8));
    }
    emit8(cb, 0x0F);
    emit8(cb, 0x11);
    emit_modrm_sib_disp(cb, xmm, base, idx, scale, disp);
}

static void emit_sse_binop_mem_disp(codebuf_t *cb, u8 op, int xmm, int base,
                                    i32 disp, bool is_f32)
{
    emit8(cb, is_f32 ? 0xF3 : 0xF2);
    if (xmm >= 8 || base >= 8)
    {
        emit8(cb, rex(false, xmm >= 8, false, base >= 8));
    }
    emit8(cb, 0x0F);
    emit8(cb, op);
    emit_modrm_disp(cb, xmm, base, disp);
}

static void emit_sse_binop_mem_sib(codebuf_t *cb, u8 op, int xmm, int base,
                                   int idx, u8 scale, i32 disp, bool is_f32)
{
    emit8(cb, is_f32 ? 0xF3 : 0xF2);
    if (xmm >= 8 || idx >= 8 || base >= 8)
    {
        emit8(cb, rex(false, xmm >= 8, idx >= 8, base >= 8));
    }
    emit8(cb, 0x0F);
    emit8(cb, op);
    emit_modrm_sib_disp(cb, xmm, base, idx, scale, disp);
}

static void emit_push_imm32(codebuf_t *cb, i32 imm)
{
    if (imm >= -128 && imm <= 127)
    {
        emit8(cb, 0x6A);
        emit8(cb, (u8)(i8)imm);
    }
    else
    {
        emit8(cb, 0x68);
        emit32(cb, (u32)imm);
    }
}

static bool _fits_i32(i64 v)
{
    return v >= -2147483648LL && v <= 2147483647LL;
}

static bool _cls_is_f64(hash_class_t *cls)
{
    return cls && cls->ptr_stars_cnt == 0 && !cls->member_lst &&
           cls->raw_type == RT_F64;
}

static bool _cls_is_f32(hash_class_t *cls)
{
    return cls && cls->ptr_stars_cnt == 0 && !cls->member_lst &&
           cls->raw_type == RT_F32;
}

static bool _cls_is_float(hash_class_t *cls)
{
    return _cls_is_f64(cls) || _cls_is_f32(cls);
}

static bool _cls_is_struct_val(hash_class_t *cls)
{
    return cls && cls->member_lst && cls->ptr_stars_cnt == 0;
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
           (cls->raw_type == RT_F64 || cls->raw_type == RT_F32);
}

static bool call_arg_is_f32(hash_class_t *cls)
{
    return cls && cls->ptr_stars_cnt == 0 && !cls->member_lst &&
           cls->raw_type == RT_F32;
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
        case IC_IMM_F32:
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
        case IC_LOCAL_PP_:
        case IC_LOCAL_MM_:
        case IC_LOCAL__PP:
        case IC_LOCAL__MM:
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

/* ==================================================================== */
/* Phase 2A: Local variable register pinning (R12-R15, RBX + leaf XMM)  */
/* ==================================================================== */

#define PIN_MAX_CANDS  64
#define PIN_MAX_GPRS   5
#define PIN_MAX_XMMS   4
#define PIN_MAX_LOOPS  32

static const i8 pin_gpr_pool[PIN_MAX_GPRS] = { 12, 13, 14, 15, 3 }; /* r12..r15, rbx */
static const i8 pin_xmm_pool[PIN_MAX_XMMS] = { 8, 9, 10, 11 };      /* xmm8..xmm11 (leaf only) */

typedef struct {
    i32  off;
    i32  score;
    u32  loads;
    i8   sz;
    i8   sext;
    bool is_float;
    bool is_f32;
    bool has_type;
    bool banned;
} pin_cand_t;

typedef struct {
    i32  off;
    i8   reg;
    i8   sz;
    bool sext;
    bool is_xmm;
    bool is_f32;
} pin_entry_t;

typedef struct {
    pin_entry_t entries[PIN_MAX_GPRS + PIN_MAX_XMMS];
    u32         count;
    i8          saved_gprs[PIN_MAX_GPRS];
    u32         saved_gpr_cnt;
    i32         save_base_off;
    bool        is_leaf;
} pin_table_t;

static pin_cand_t *_pin_get_cand(pin_cand_t *cands, u32 *cnt, i32 off)
{
    for (u32 i = 0; i < *cnt; i++)
    {
        if (cands[i].off == off)
        {
            return &cands[i];
        }
    }
    if (*cnt >= PIN_MAX_CANDS)
    {
        return (0);
    }
    pin_cand_t *c = &cands[(*cnt)++];
    memset(c, 0, sizeof(*c));
    c->off = off;
    c->sz = -1;
    c->sext = -1;
    return c;
}

static const pin_entry_t *pin_find(const pin_table_t *pt, i32 off)
{
    for (u32 i = 0; i < pt->count; i++)
    {
        if (pt->entries[i].off == off)
        {
            return &pt->entries[i];
        }
    }
    return (0);
}

static void analyze_pinned_locals(compiler_ctx_t *cc, bool debug_mode, pin_table_t *pt)
{
    memset(pt, 0, sizeof(*pt));
    if (debug_mode)
    {
        return;
    }

    /* Pass 1: check eligibility, leaf status, and record backward-jump loops */
    bool has_enter = false;
    bool is_leaf = true;
    typedef struct { ic_node_t *lbl; u32 idx; } lbl_idx_t;
    typedef struct { u32 start; u32 end; } loop_rng_t;
    lbl_idx_t lbls[128];
    u32 lbl_cnt = 0;
    loop_rng_t loops[PIN_MAX_LOOPS];
    u32 loop_cnt = 0;

    u32 seq = 0;
    for (ic_node_t *n = cc->ic_head.next; n != &cc->ic_head; n = n->next, seq++)
    {
        u16 c = n->ic_code;
        if (c == IC_ENTER)
        {
            has_enter = true;
        }
        else if (c == IC_ASM || c == IC_VA_START || c == IC_VA_ARG || c == IC_VA_LIST_PTR)
        {
            return;
        }
        else if (c == IC_CALL || c == IC_CALL_C || c == IC_CALL_INDIRECT
                 || c == IC_CALL_INDIRECT2 || c == IC_CALL_EXTERN)
        {
            is_leaf = false;
        }
        else if (c == IC_LABEL)
        {
            if (lbl_cnt < 128)
            {
                lbls[lbl_cnt].lbl = n;
                lbls[lbl_cnt].idx = seq;
                lbl_cnt++;
            }
        }
        else if (c == IC_JMP || c == IC_JZ || c == IC_JNZ)
        {
            ic_node_t *tgt = (ic_node_t *)(void *)n->ic_class;
            if (tgt && loop_cnt < PIN_MAX_LOOPS)
            {
                for (u32 k = 0; k < lbl_cnt; k++)
                {
                    if (lbls[k].lbl == tgt)
                    {
                        loops[loop_cnt].start = lbls[k].idx;
                        loops[loop_cnt].end = seq;
                        loop_cnt++;
                        break;
                    }
                }
            }
        }
    }

    if (!has_enter)
    {
        return;
    }
    pt->is_leaf = is_leaf;

    /* Pass 2: collect per-offset usage, weights, types, and address-taken bans */
    pin_cand_t cands[PIN_MAX_CANDS];
    u32 cand_cnt = 0;

    seq = 0;
    for (ic_node_t *n = cc->ic_head.next; n != &cc->ic_head; n = n->next, seq++)
    {
        u32 depth = 0;
        for (u32 k = 0; k < loop_cnt; k++)
        {
            if (seq >= loops[k].start && seq <= loops[k].end)
            {
                depth++;
            }
        }
        i32 weight = 1 << ((depth > 4) ? 12 : (depth * 3));
        u16 c = n->ic_code;

        if (c == IC_LEA_LOCAL || c == IC_SRET_COPY)
        {
            pin_cand_t *pc = _pin_get_cand(cands, &cand_cnt, (i32)n->ic_data);
            if (pc)
            {
                pc->banned = true;
            }
        }
        else if (c == IC_LOAD_ARG)
        {
            i32 off = (i32)(n->ic_data >> 32);
            pin_cand_t *pc = _pin_get_cand(cands, &cand_cnt, off);
            if (pc)
            {
                if (off >= 0 || _cls_is_struct_val(n->ic_class))
                {
                    pc->banned = true;
                }
                else
                {
                    pc->score += 1;
                }
            }
        }
        else if (c == IC_LOAD_LOCAL || c == IC_LOCAL_PP_ || c == IC_LOCAL_MM_
                 || c == IC_LOCAL__PP || c == IC_LOCAL__MM)
        {
            i32 off = (i32)n->ic_data;
            pin_cand_t *pc = _pin_get_cand(cands, &cand_cnt, off);
            if (!pc)
            {
                continue;
            }
            if (off >= 0 || _cls_is_struct_val(n->ic_class))
            {
                pc->banned = true;
                continue;
            }
            i8 sz = (i8)local_access_size(n->ic_class);
            i8 sext = local_access_is_signed(n->ic_class) ? 1 : 0;
            bool is_flt = _cls_is_float(n->ic_class);
            bool is_f32 = _cls_is_f32(n->ic_class);
            if (is_flt && c != IC_LOAD_LOCAL)
            {
                pc->banned = true;
                continue;
            }
            if (!pc->has_type)
            {
                pc->sz = sz;
                pc->sext = sext;
                pc->is_float = is_flt;
                pc->is_f32 = is_f32;
                pc->has_type = true;
            }
            else if (pc->sz != sz || pc->sext != sext
                     || pc->is_float != is_flt || pc->is_f32 != is_f32)
            {
                pc->banned = true;
            }
            pc->loads++;
            pc->score += (c == IC_LOAD_LOCAL) ? weight : (weight * 2);
        }
        else if (c == IC_STORE_LOCAL)
        {
            i32 off = (i32)n->ic_data;
            pin_cand_t *pc = _pin_get_cand(cands, &cand_cnt, off);
            if (!pc)
            {
                continue;
            }
            if (off >= 0 || _cls_is_struct_val(n->ic_class))
            {
                pc->banned = true;
                continue;
            }
            if (n->ic_class)
            {
                i8 sz = (i8)local_access_size(n->ic_class);
                i8 sext = local_access_is_signed(n->ic_class) ? 1 : 0;
                bool is_flt = _cls_is_float(n->ic_class);
                bool is_f32 = _cls_is_f32(n->ic_class);
                if (!pc->has_type)
                {
                    pc->sz = sz;
                    pc->sext = sext;
                    pc->is_float = is_flt;
                    pc->is_f32 = is_f32;
                    pc->has_type = true;
                }
                else if (pc->sz != sz || pc->sext != sext
                         || pc->is_float != is_flt || pc->is_f32 != is_f32)
                {
                    pc->banned = true;
                }
            }
            pc->score += weight;
        }
    }

    /* First assign hot f32/f64 locals to XMM8..XMM11 in leaf functions (zero save cost) */
    bool picked[PIN_MAX_CANDS];
    memset(picked, 0, sizeof(picked));
    if (is_leaf)
    {
        for (u32 slot = 0; slot < PIN_MAX_XMMS; slot++)
        {
            i32 best = -1;
            for (u32 i = 0; i < cand_cnt; i++)
            {
                if (picked[i] || cands[i].banned || !cands[i].has_type
                    || !cands[i].is_float || cands[i].loads == 0)
                {
                    continue;
                }
                if (best < 0 || cands[i].score > cands[best].score)
                {
                    best = (i32)i;
                }
            }
            if (best < 0)
            {
                break;
            }
            picked[best] = true;
            pin_entry_t *e = &pt->entries[pt->count++];
            e->off = cands[best].off;
            e->reg = pin_xmm_pool[slot];
            e->sz = cands[best].sz;
            e->sext = false;
            e->is_xmm = true;
            e->is_f32 = cands[best].is_f32;
        }
    }

    /* Assign top scalar integer/ptr (or non-leaf f64) locals to R12..R15, RBX */
    for (u32 slot = 0; slot < PIN_MAX_GPRS; slot++)
    {
        i32 best = -1;
        for (u32 i = 0; i < cand_cnt; i++)
        {
            if (picked[i] || cands[i].banned || !cands[i].has_type
                || cands[i].loads == 0 || cands[i].score < 3)
            {
                continue;
            }
            if (best < 0 || cands[i].score > cands[best].score)
            {
                best = (i32)i;
            }
        }
        if (best < 0)
        {
            break;
        }
        picked[best] = true;
        pin_entry_t *e = &pt->entries[pt->count++];
        e->off = cands[best].off;
        e->reg = pin_gpr_pool[slot];
        e->sz = cands[best].sz;
        e->sext = cands[best].sext != 0;
        e->is_xmm = false;
        pt->saved_gprs[pt->saved_gpr_cnt++] = pin_gpr_pool[slot];
    }
}

/* ==================================================================== */
/* Phase 2B + 2C: Virtual Operand Stack + SIB + XMM Stack               */
/* ==================================================================== */

#define VS_MAX_STK   64
#define VS_GPR_CNT   8
#define VS_XMM_CNT   8

static const i8 vs_gpr_pool[VS_GPR_CNT] = { 0, 1, 2, 8, 9, 10, 6, 7 }; /* rax,rcx,rdx,r8,r9,r10,rsi,rdi */
static const i8 vs_xmm_pool[VS_XMM_CNT] = { 0, 1, 2, 3, 4, 5, 6, 7 };

typedef enum {
    VK_NONE = 0,
    VK_GPR,         /* scratch GPR `reg` (refcounted) */
    VK_PIN_GPR,     /* pinned callee-saved GPR `reg` (read-only) */
    VK_IMM,         /* 64-bit integer immediate `imm` */
    VK_XMM,         /* scratch XMM `reg` (refcounted) */
    VK_PIN_XMM,     /* pinned leaf XMM `reg` (read-only) */
    VK_SCALED,      /* (idx << scale), scale in 1..3 */
    VK_ADDR_DISP,   /* address [reg + disp32] */
    VK_ADDR_SIB,    /* address [reg + idx*scale + disp32], scale in {1,2,4,8} */
} vkind_t;

typedef struct {
    vkind_t kind;
    i8      reg;
    i8      idx;
    u8      scale;
    bool    base_pin;
    bool    idx_pin;
    bool    is_f32;
    i64     imm;
} vval_t;

typedef struct {
    vval_t cur;
    vval_t stk[VS_MAX_STK];
    u32    sp;
    u8     gpr_ref[16];
    u8     xmm_ref[16];
} vstack_t;

static inline vval_t vval_none(void)
{
    vval_t v;
    memset(&v, 0, sizeof(v));
    return v;
}

static inline vval_t vval_gpr(i8 r)
{
    vval_t v = vval_none();
    v.kind = VK_GPR;
    v.reg = r;
    return v;
}

static inline vval_t vval_pin_gpr(i8 r)
{
    vval_t v = vval_none();
    v.kind = VK_PIN_GPR;
    v.reg = r;
    return v;
}

static inline vval_t vval_imm(i64 imm)
{
    vval_t v = vval_none();
    v.kind = VK_IMM;
    v.imm = imm;
    return v;
}

static inline vval_t vval_xmm_f(i8 x, bool is_f32)
{
    vval_t v = vval_none();
    v.kind = VK_XMM;
    v.reg = x;
    v.is_f32 = is_f32;
    return v;
}

static inline vval_t vval_xmm(i8 x)
{
    return vval_xmm_f(x, false);
}

static inline vval_t vval_pin_xmm_f(i8 x, bool is_f32)
{
    vval_t v = vval_none();
    v.kind = VK_PIN_XMM;
    v.reg = x;
    v.is_f32 = is_f32;
    return v;
}

static inline vval_t vval_pin_xmm(i8 x)
{
    return vval_pin_xmm_f(x, false);
}

static inline vval_t vval_addr_disp(i8 base, i32 disp, bool base_pin)
{
    vval_t v = vval_none();
    v.kind = VK_ADDR_DISP;
    v.reg = base;
    v.base_pin = base_pin;
    v.imm = disp;
    return v;
}

static inline vval_t vval_addr_sib(i8 base, bool base_pin, i8 idx, bool idx_pin,
                                   u8 scale, i32 disp)
{
    vval_t v = vval_none();
    v.kind = VK_ADDR_SIB;
    v.reg = base;
    v.base_pin = base_pin;
    v.idx = idx;
    v.idx_pin = idx_pin;
    v.scale = scale;
    v.imm = disp;
    return v;
}

static inline vval_t vval_scaled(i8 idx, bool idx_pin, u8 shift)
{
    vval_t v = vval_none();
    v.kind = VK_SCALED;
    v.idx = idx;
    v.idx_pin = idx_pin;
    v.scale = shift;
    return v;
}

static void vs_init(vstack_t *vs)
{
    memset(vs, 0, sizeof(*vs));
}

static void vs_addref(vstack_t *vs, vval_t v)
{
    switch (v.kind)
    {
        case VK_GPR:
            vs->gpr_ref[v.reg]++;
            break;
        case VK_XMM:
            vs->xmm_ref[v.reg]++;
            break;
        case VK_SCALED:
            if (!v.idx_pin)
            {
                vs->gpr_ref[v.idx]++;
            }
            break;
        case VK_ADDR_DISP:
            if (!v.base_pin)
            {
                vs->gpr_ref[v.reg]++;
            }
            break;
        case VK_ADDR_SIB:
            if (!v.base_pin)
            {
                vs->gpr_ref[v.reg]++;
            }
            if (!v.idx_pin)
            {
                vs->gpr_ref[v.idx]++;
            }
            break;
        default:
            break;
    }
}

static void vs_release(vstack_t *vs, vval_t v)
{
    switch (v.kind)
    {
        case VK_GPR:
            if (vs->gpr_ref[v.reg] > 0)
            {
                vs->gpr_ref[v.reg]--;
            }
            break;
        case VK_XMM:
            if (vs->xmm_ref[v.reg] > 0)
            {
                vs->xmm_ref[v.reg]--;
            }
            break;
        case VK_SCALED:
            if (!v.idx_pin && vs->gpr_ref[v.idx] > 0)
            {
                vs->gpr_ref[v.idx]--;
            }
            break;
        case VK_ADDR_DISP:
            if (!v.base_pin && vs->gpr_ref[v.reg] > 0)
            {
                vs->gpr_ref[v.reg]--;
            }
            break;
        case VK_ADDR_SIB:
            if (!v.base_pin && vs->gpr_ref[v.reg] > 0)
            {
                vs->gpr_ref[v.reg]--;
            }
            if (!v.idx_pin && vs->gpr_ref[v.idx] > 0)
            {
                vs->gpr_ref[v.idx]--;
            }
            break;
        default:
            break;
    }
}

static void vs_set_cur(vstack_t *vs, vval_t v)
{
    vs_release(vs, vs->cur);
    vs->cur = v;
}

/* Emit a push of `v` onto hardware RSP using ONLY R11 as scratch (never allocates regs). */
static void vs_push_hw(codebuf_t *cb, vval_t v)
{
    switch (v.kind)
    {
        case VK_GPR:
        case VK_PIN_GPR:
            emit_push(cb, v.reg);
            break;
        case VK_IMM:
            if (_fits_i32(v.imm))
            {
                emit_push_imm32(cb, (i32)v.imm);
            }
            else
            {
                emit_mov_imm64(cb, 11, (u64)v.imm);
                emit_push(cb, 11);
            }
            break;
        case VK_XMM:
        case VK_PIN_XMM:
            emit_mov_gpr_xmm(cb, 11, v.reg, v.is_f32);
            emit_push(cb, 11);
            break;
        case VK_SCALED:
            emit_mov_rr(cb, 11, v.idx);
            emit_shift_reg_imm(cb, 11, 4, v.scale);
            emit_push(cb, 11);
            break;
        case VK_ADDR_DISP:
            if (v.imm == 0)
            {
                emit_push(cb, v.reg);
            }
            else
            {
                emit_lea_disp(cb, 11, v.reg, (i32)v.imm);
                emit_push(cb, 11);
            }
            break;
        case VK_ADDR_SIB:
            emit_lea_sib_disp(cb, 11, v.reg, v.idx, v.scale, (i32)v.imm);
            emit_push(cb, 11);
            break;
        default:
            emit_push(cb, 0);
            break;
    }
}

/* Spill all virtual stack entries onto hardware RSP in bottom-to-top order and reset sp=0. */
static void vs_spill_stk(vstack_t *vs, codebuf_t *cb)
{
    for (u32 i = 0; i < vs->sp; i++)
    {
        vs_push_hw(cb, vs->stk[i]);
        vs_release(vs, vs->stk[i]);
    }
    vs->sp = 0;
}

static i8 vs_alloc_gpr_ex(vstack_t *vs, codebuf_t *cb, u32 exclude_mask)
{
    for (u32 i = 0; i < VS_GPR_CNT; i++)
    {
        i8 r = vs_gpr_pool[i];
        if (vs->gpr_ref[r] == 0 && !(exclude_mask & (1u << r)))
        {
            vs->gpr_ref[r] = 1;
            return r;
        }
    }
    if (vs->sp > 0)
    {
        vs_spill_stk(vs, cb);
        for (u32 i = 0; i < VS_GPR_CNT; i++)
        {
            i8 r = vs_gpr_pool[i];
            if (vs->gpr_ref[r] == 0 && !(exclude_mask & (1u << r)))
            {
                vs->gpr_ref[r] = 1;
                return r;
            }
        }
    }
    /* Emergency fallback: R11 (never happens with <= 8 live regs) */
    return 11;
}

static inline i8 vs_alloc_gpr(vstack_t *vs, codebuf_t *cb)
{
    return vs_alloc_gpr_ex(vs, cb, 0);
}

static i8 vs_alloc_xmm(vstack_t *vs, codebuf_t *cb)
{
    for (u32 i = 0; i < VS_XMM_CNT; i++)
    {
        i8 x = vs_xmm_pool[i];
        if (vs->xmm_ref[x] == 0)
        {
            vs->xmm_ref[x] = 1;
            return x;
        }
    }
    if (vs->sp > 0)
    {
        vs_spill_stk(vs, cb);
        for (u32 i = 0; i < VS_XMM_CNT; i++)
        {
            i8 x = vs_xmm_pool[i];
            if (vs->xmm_ref[x] == 0)
            {
                vs->xmm_ref[x] = 1;
                return x;
            }
        }
    }
    return 7;
}

static void vs_push_cur(vstack_t *vs, codebuf_t *cb)
{
    if (vs->sp >= VS_MAX_STK)
    {
        vs_spill_stk(vs, cb);
    }
    vs_addref(vs, vs->cur);
    vs->stk[vs->sp++] = vs->cur;
}

static vval_t vs_pop_val(vstack_t *vs, codebuf_t *cb)
{
    if (vs->sp > 0)
    {
        return vs->stk[--vs->sp];
    }
    i8 r = vs_alloc_gpr(vs, cb);
    emit_pop(cb, r);
    return vval_gpr(r);
}

/* Materialize `v` into a GPR (consuming `v`).
   If `writable` is true, returns VK_GPR with exclusive refcount 1.
   Otherwise returns VK_GPR or VK_PIN_GPR. */
static vval_t vs_materialize_gpr(vstack_t *vs, codebuf_t *cb, vval_t v, bool writable)
{
    switch (v.kind)
    {
        case VK_GPR:
            if (!writable || vs->gpr_ref[v.reg] == 1)
            {
                return v;
            }
            else
            {
                i8 dst = vs_alloc_gpr(vs, cb);
                emit_mov_rr(cb, dst, v.reg);
                vs_release(vs, v);
                return vval_gpr(dst);
            }
        case VK_PIN_GPR:
            if (!writable)
            {
                return v;
            }
            else
            {
                i8 dst = vs_alloc_gpr(vs, cb);
                emit_mov_rr(cb, dst, v.reg);
                return vval_gpr(dst);
            }
        case VK_IMM:
        {
            i8 dst = vs_alloc_gpr(vs, cb);
            emit_load_imm(cb, dst, v.imm);
            return vval_gpr(dst);
        }
        case VK_XMM:
        case VK_PIN_XMM:
        {
            i8 dst = vs_alloc_gpr(vs, cb);
            emit_mov_gpr_xmm(cb, dst, v.reg, v.is_f32);
            vs_release(vs, v);
            return vval_gpr(dst);
        }
        case VK_SCALED:
        {
            if (!v.idx_pin && vs->gpr_ref[v.idx] == 1)
            {
                emit_shift_reg_imm(cb, v.idx, 4, v.scale);
                return vval_gpr(v.idx);
            }
            i8 dst = vs_alloc_gpr(vs, cb);
            emit_mov_rr(cb, dst, v.idx);
            emit_shift_reg_imm(cb, dst, 4, v.scale);
            vs_release(vs, v);
            return vval_gpr(dst);
        }
        case VK_ADDR_DISP:
        {
            if (v.imm == 0)
            {
                if (!v.base_pin && (!writable || vs->gpr_ref[v.reg] == 1))
                {
                    return vval_gpr(v.reg);
                }
                if (v.base_pin && !writable)
                {
                    return vval_pin_gpr(v.reg);
                }
            }
            i8 dst;
            if (!v.base_pin && vs->gpr_ref[v.reg] == 1)
            {
                dst = v.reg;
                emit_lea_disp(cb, dst, v.reg, (i32)v.imm);
                return vval_gpr(dst);
            }
            dst = vs_alloc_gpr(vs, cb);
            emit_lea_disp(cb, dst, v.reg, (i32)v.imm);
            vs_release(vs, v);
            return vval_gpr(dst);
        }
        case VK_ADDR_SIB:
        {
            i8 dst;
            if (!v.base_pin && vs->gpr_ref[v.reg] == 1
                && (v.idx_pin || v.idx != v.reg))
            {
                dst = v.reg;
                emit_lea_sib_disp(cb, dst, v.reg, v.idx, v.scale, (i32)v.imm);
                if (!v.idx_pin && vs->gpr_ref[v.idx] > 0)
                {
                    vs->gpr_ref[v.idx]--;
                }
                return vval_gpr(dst);
            }
            dst = vs_alloc_gpr(vs, cb);
            emit_lea_sib_disp(cb, dst, v.reg, v.idx, v.scale, (i32)v.imm);
            vs_release(vs, v);
            return vval_gpr(dst);
        }
        default:
        {
            i8 dst = vs_alloc_gpr(vs, cb);
            return vval_gpr(dst);
        }
    }
}

/* Materialize `v` into an XMM register (consuming `v`). */
static vval_t vs_materialize_xmm(vstack_t *vs, codebuf_t *cb, vval_t v,
                                 bool writable, bool want_f32)
{
    if (v.kind == VK_XMM)
    {
        if (!writable || vs->xmm_ref[v.reg] == 1)
        {
            v.is_f32 = want_f32;
            return v;
        }
        i8 dst = vs_alloc_xmm(vs, cb);
        emit_movf_rr(cb, dst, v.reg, want_f32);
        vs_release(vs, v);
        return vval_xmm_f(dst, want_f32);
    }
    if (v.kind == VK_PIN_XMM)
    {
        if (!writable)
        {
            v.is_f32 = want_f32;
            return v;
        }
        i8 dst = vs_alloc_xmm(vs, cb);
        emit_movf_rr(cb, dst, v.reg, want_f32);
        return vval_xmm_f(dst, want_f32);
    }
    if (v.kind == VK_IMM)
    {
        i8 dst = vs_alloc_xmm(vs, cb);
        if (v.imm == 0)
        {
            emit_xorf_rr(cb, dst, want_f32);
        }
        else if (want_f32)
        {
            emit_load_imm(cb, 11, (i64)(u32)v.imm);
            emit_mov_xmm_gpr(cb, dst, 11, true);
        }
        else
        {
            emit_mov_imm64(cb, 11, (u64)v.imm);
            emit_mov_xmm_gpr(cb, dst, 11, false);
        }
        return vval_xmm_f(dst, want_f32);
    }
    vval_t g = vs_materialize_gpr(vs, cb, v, false);
    i8 dst = vs_alloc_xmm(vs, cb);
    emit_mov_xmm_gpr(cb, dst, g.reg, want_f32);
    vs_release(vs, g);
    return vval_xmm_f(dst, want_f32);
}

/* Ensure no entry in vs->stk references pinned register `preg` (before writing `preg`). */
static void vs_detach_pin(vstack_t *vs, codebuf_t *cb, i8 preg, bool is_xmm)
{
    for (u32 i = 0; i < vs->sp; i++)
    {
        vval_t e = vs->stk[i];
        bool uses = false;
        if (is_xmm)
        {
            uses = (e.kind == VK_PIN_XMM && e.reg == preg);
        }
        else
        {
            uses = (e.kind == VK_PIN_GPR && e.reg == preg)
                || (e.kind == VK_SCALED && e.idx_pin && e.idx == preg)
                || (e.kind == VK_ADDR_DISP && e.base_pin && e.reg == preg)
                || (e.kind == VK_ADDR_SIB && ((e.base_pin && e.reg == preg)
                                              || (e.idx_pin && e.idx == preg)));
        }
        if (uses)
        {
            /* Spill stk up to HW stack (fast, zero reg-alloc recursion) */
            vs_spill_stk(vs, cb);
            return;
        }
    }
}

/* Ensure no entry in vs->stk references scratch GPR `reg` (for fixed-reg ops like idiv/shift). */
static void vs_evict_stk_gpr(vstack_t *vs, codebuf_t *cb, i8 reg)
{
    for (u32 i = 0; i < vs->sp; i++)
    {
        vval_t e = vs->stk[i];
        bool uses = (e.kind == VK_GPR && e.reg == reg)
                 || (e.kind == VK_SCALED && !e.idx_pin && e.idx == reg)
                 || (e.kind == VK_ADDR_DISP && !e.base_pin && e.reg == reg)
                 || (e.kind == VK_ADDR_SIB && ((!e.base_pin && e.reg == reg)
                                               || (!e.idx_pin && e.idx == reg)));
        if (uses)
        {
            vs_spill_stk(vs, cb);
            return;
        }
    }
}

/* Materialize vs->cur specifically into RAX (reg 0), releasing all other cur refs. */
static void vs_to_rax(vstack_t *vs, codebuf_t *cb)
{
    vval_t v = vs->cur;
    if (v.kind == VK_NONE)
    {
        return;
    }
    if (v.kind == VK_GPR && v.reg == 0)
    {
        return;
    }
    vs->cur = vval_none();
    /* Ensure RAX is free of other stk refs before writing it */
    if (vs->gpr_ref[0] > 0)
    {
        bool only_self = ((v.kind == VK_GPR && v.reg == 0)
                          || (v.kind == VK_SCALED && !v.idx_pin && v.idx == 0)
                          || (v.kind == VK_ADDR_DISP && !v.base_pin && v.reg == 0)
                          || (v.kind == VK_ADDR_SIB && ((!v.base_pin && v.reg == 0)
                                                        || (!v.idx_pin && v.idx == 0))));
        if (!only_self || vs->gpr_ref[0] > 1)
        {
            vs_evict_stk_gpr(vs, cb, 0);
        }
    }
    switch (v.kind)
    {
        case VK_GPR:
        case VK_PIN_GPR:
            if (v.reg != 0)
            {
                emit_mov_rr(cb, 0, v.reg);
            }
            break;
        case VK_IMM:
            emit_load_imm(cb, 0, v.imm);
            break;
        case VK_XMM:
        case VK_PIN_XMM:
            emit_mov_gpr_xmm(cb, 0, v.reg, v.is_f32);
            break;
        case VK_SCALED:
            if (v.idx != 0)
            {
                emit_mov_rr(cb, 0, v.idx);
            }
            emit_shift_reg_imm(cb, 0, 4, v.scale);
            break;
        case VK_ADDR_DISP:
            if (v.imm == 0)
            {
                if (v.reg != 0)
                {
                    emit_mov_rr(cb, 0, v.reg);
                }
            }
            else
            {
                emit_lea_disp(cb, 0, v.reg, (i32)v.imm);
            }
            break;
        case VK_ADDR_SIB:
            emit_lea_sib_disp(cb, 0, v.reg, v.idx, v.scale, (i32)v.imm);
            break;
        default:
            break;
    }
    vs_release(vs, v);
    vs->gpr_ref[0]++;
    vs->cur = vval_gpr(0);
}

static void vs_clear_cur(vstack_t *vs)
{
    vs_release(vs, vs->cur);
    vs->cur = vval_none();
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

    /* Suppress unused warnings */
    (void)emit16; (void)emit_push; (void)emit_pop; (void)emit_mov_rr;
    (void)emit_store_rbp; (void)emit_load_rbp; (void)emit_lea_rbp;
    (void)emit_store_rbp_sz; (void)emit_load_rbp_sz;
    (void)emit_cmp_rr; (void)emit_test_rr; (void)emit_jcc; (void)emit_jmp;
    (void)patch_jmp; (void)emit_call_reg; (void)emit_neg; (void)emit_not;
    (void)emit_imul_rr; (void)emit_cqo; (void)emit_idiv; (void)emit_div;
    (void)emit_setcc; (void)emit_movzx_al; (void)emit_alu_rax_imm;
    (void)emit_movq_xmm0_rax; (void)emit_movq_xmm1_rcx;
    (void)emit_movq_rax_xmm0; (void)emit_sse_binop; (void)emit_ucomisd;
    (void)emit_cvtsi2sd_xmm0_rax; (void)emit_cvttsd2si_rax_xmm0;
    (void)emit_movq_xmm_rax; (void)emit_movq_rax_xmm;
    (void)emit_movsd_store_rbp; (void)emit_movsd_load_rbp;
    (void)emit_sub_rsp_imm; (void)emit_add_rsp_imm;
    (void)emit_load_mem; (void)emit_store_mem;
    (void)emit_load_mem_sz; (void)emit_store_mem_sz;
    (void)_dup_imm_modrm; (void)arg_regs; (void)misc; (void)out_type;

    /* Peephole optimize IC before codegen */
    ic_peephole(cc);

    bool debug_mode = (cc->flags & CCF_DEBUG) != 0;
    pin_table_t pins;
    analyze_pinned_locals(cc, debug_mode, &pins);

    vstack_t vs;
    vs_init(&vs);

    code_heap_t *heap = (code_heap_t *)cc->code_heap;
    u64 heap_base = (heap && heap->pages) ? (u64)(uintptr_t)heap->pages->base : 0;
#define MAX_REL_CALL_FIXUPS 64
    struct {
        i32 patch_off;
        u64 target;
    } call_fixups[MAX_REL_CALL_FIXUPS];
    u32 call_fixup_cnt = 0;

    /* Walk IC linked list */
    ic_node_t *node = cc->ic_head.next;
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
            vs_spill_stk(&vs, &cb);
            vs_clear_cur(&vs);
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
            vs_spill_stk(&vs, &cb);
            if (vs.cur.kind != VK_NONE)
            {
                vs_to_rax(&vs, &cb);
            }
            _record_stmt(cc->stmt_map, (u64)cb.len, node->ic_line, cur_func_seq);
            last_probe_line = node->ic_line;
        }

        switch (node->ic_code)
        {
        case IC_ENTER:
        {
            vs_init(&vs);
            emit_push(&cb, 5);                      /* push rbp */
            emit_mov_rr(&cb, 5, 4);                 /* mov rbp, rsp */
            i32 frame = (i32)node->ic_data;
            if (frame < 0)
            {
                frame = 0;
            }
            frame = (frame + 15) & ~15;             /* 16-byte align locals */
            i32 save_bytes = (pins.saved_gpr_cnt > 0)
                           ? (((i32)pins.saved_gpr_cnt * 8 + 15) & ~15)
                           : 0;
            pins.save_base_off = -frame;
            i32 total_frame = frame + save_bytes;
            if (total_frame > 0)
            {
                emit_sub_rsp_imm(&cb, total_frame);
            }
            for (u32 k = 0; k < pins.saved_gpr_cnt; k++)
            {
                emit_store_mem_disp_sz(&cb, 5, pins.save_base_off - (i32)((k + 1) * 8),
                                       pins.saved_gprs[k], 8);
            }
            if (debug_mode)
            {
                dbg_enter_pending = true;
                cur_func_seq = cc->cur_fun ? cc->cur_fun->seq : 0;
            }
            break;
        }

        case IC_LEAVE:
            vs_spill_stk(&vs, &cb);
            vs_to_rax(&vs, &cb);
            if (debug_mode)
            {
                emit_push(&cb, 0);                   /* save return value (RAX) */
                emit_push(&cb, 2);                   /* save return value (RDX) */
                _emit_dbg_call(&cb, (void *)_dbg_leave);
                emit_pop(&cb, 2);                    /* restore RDX */
                emit_pop(&cb, 0);                    /* restore RAX */
            }
            for (u32 k = 0; k < pins.saved_gpr_cnt; k++)
            {
                emit_load_mem_disp_sz(&cb, pins.saved_gprs[k], 5,
                                      pins.save_base_off - (i32)((k + 1) * 8), 8, false);
            }
            emit_mov_rr(&cb, 4, 5);                 /* mov rsp, rbp */
            emit_pop(&cb, 5);                        /* pop rbp */
            emit_ret(&cb);
            vs_init(&vs);
            break;

        case IC_RET:
            vs_spill_stk(&vs, &cb);
            vs_to_rax(&vs, &cb);
            emit_ret(&cb);
            vs_init(&vs);
            break;

        case IC_IMM_I64:
        case IC_STR_CONST:
        case IC_SIZEOF:
            vs_set_cur(&vs, vval_imm(node->ic_data));
            break;

        case IC_IMM_F64:
        {
            vs_clear_cur(&vs);
            i8 x = vs_alloc_xmm(&vs, &cb);
            if (node->ic_data == 0)
            {
                emit_xorf_rr(&cb, x, false);
            }
            else
            {
                emit_mov_imm64(&cb, 11, (u64)node->ic_data);
                emit_mov_xmm_gpr(&cb, x, 11, false);
            }
            vs.cur = vval_xmm_f(x, false);
            break;
        }

        case IC_IMM_F32:
        {
            vs_clear_cur(&vs);
            i8 x = vs_alloc_xmm(&vs, &cb);
            if (node->ic_data == 0)
            {
                emit_xorf_rr(&cb, x, true);
            }
            else
            {
                emit_load_imm(&cb, 11, (i64)(u32)node->ic_data);
                emit_mov_xmm_gpr(&cb, x, 11, true);
            }
            vs.cur = vval_xmm_f(x, true);
            break;
        }

        case IC_LOAD_LOCAL:
        {
            i32 off = (i32)node->ic_data;
            const pin_entry_t *pe = pin_find(&pins, off);
            if (pe)
            {
                vs_set_cur(&vs, pe->is_xmm ? vval_pin_xmm_f(pe->reg, pe->is_f32)
                                           : vval_pin_gpr(pe->reg));
            }
            else if (_cls_is_float(node->ic_class))
            {
                bool is_f32 = _cls_is_f32(node->ic_class);
                vs_clear_cur(&vs);
                i8 x = vs_alloc_xmm(&vs, &cb);
                emit_movf_load_disp(&cb, x, 5, off, is_f32);
                vs.cur = vval_xmm_f(x, is_f32);
            }
            else
            {
                vs_clear_cur(&vs);
                i8 r = vs_alloc_gpr(&vs, &cb);
                emit_load_mem_disp_sz(&cb, r, 5, off,
                                      local_access_size(node->ic_class),
                                      local_access_is_signed(node->ic_class));
                vs.cur = vval_gpr(r);
            }
            break;
        }

        case IC_STORE_LOCAL:
        {
            i32 off = (i32)node->ic_data;
            if (_cls_is_struct_val(node->ic_class))
            {
                /* Struct store: RAX = pointer to source data */
                vs_spill_stk(&vs, &cb);
                vs_to_rax(&vs, &cb);
                emit_mov_rr(&cb, 6, 0);
                emit_lea_disp(&cb, 7, 5, off);
                emit_load_imm(&cb, 1, node->ic_class->size);
                emit_cld(&cb);
                emit_rep_movsb(&cb);
                vs_init(&vs);
                vs.gpr_ref[0] = 1;
                vs.cur = vval_gpr(0);
                break;
            }
            const pin_entry_t *pe = pin_find(&pins, off);
            if (pe)
            {
                vs_detach_pin(&vs, &cb, pe->reg, pe->is_xmm);
                vval_t v = vs.cur;
                vs.cur = vval_none();
                if (pe->is_xmm)
                {
                    vval_t xv = vs_materialize_xmm(&vs, &cb, v, false, pe->is_f32);
                    if (xv.reg != pe->reg)
                    {
                        emit_movf_rr(&cb, pe->reg, xv.reg, pe->is_f32);
                    }
                    vs_release(&vs, xv);
                    vs.cur = vval_pin_xmm_f(pe->reg, pe->is_f32);
                }
                else
                {
                    if (v.kind == VK_IMM)
                    {
                        emit_load_imm(&cb, pe->reg, v.imm);
                    }
                    else if (v.kind == VK_ADDR_DISP)
                    {
                        if (v.imm == 0)
                        {
                            if (v.reg != pe->reg)
                            {
                                emit_mov_rr(&cb, pe->reg, v.reg);
                            }
                        }
                        else
                        {
                            emit_lea_disp(&cb, pe->reg, v.reg, (i32)v.imm);
                        }
                        vs_release(&vs, v);
                    }
                    else if (v.kind == VK_ADDR_SIB)
                    {
                        emit_lea_sib_disp(&cb, pe->reg, v.reg, v.idx, v.scale, (i32)v.imm);
                        vs_release(&vs, v);
                    }
                    else
                    {
                        vval_t gv = vs_materialize_gpr(&vs, &cb, v, false);
                        if (gv.reg != pe->reg)
                        {
                            emit_mov_rr(&cb, pe->reg, gv.reg);
                        }
                        vs_release(&vs, gv);
                    }
                    emit_canonicalize_reg(&cb, pe->reg, pe->sz, pe->sext);
                    vs.cur = vval_pin_gpr(pe->reg);
                }
            }
            else
            {
                i64 sz = local_access_size(node->ic_class);
                if ((vs.cur.kind == VK_XMM || vs.cur.kind == VK_PIN_XMM)
                    && (sz == 8 || (sz == 4 && vs.cur.is_f32)))
                {
                    emit_movf_store_disp(&cb, 5, off, vs.cur.reg, sz == 4);
                }
                else
                {
                    vval_t gv = vs_materialize_gpr(&vs, &cb, vs.cur, false);
                    vs.cur = gv;
                    emit_store_mem_disp_sz(&cb, 5, off, gv.reg, sz);
                }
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
        }

        case IC_LEA_LOCAL:
            vs_set_cur(&vs, vval_addr_disp(5, (i32)node->ic_data, true));
            break;

        case IC_ADD:
        case IC_SUB:
        case IC_MUL:
        case IC_AND:
        case IC_OR:
        case IC_XOR:
        {
            vval_t lhs = vs_pop_val(&vs, &cb);
            vval_t rhs = vs.cur;
            vs.cur = vval_none();

            if (_cls_is_float(node->ic_class)
                && (node->ic_code == IC_ADD || node->ic_code == IC_SUB || node->ic_code == IC_MUL))
            {
                bool is_f32 = _cls_is_f32(node->ic_class);
                u8 sse_op = (node->ic_code == IC_ADD) ? 0x58
                          : (node->ic_code == IC_SUB) ? 0x5C : 0x59;
                bool comm = (node->ic_code == IC_ADD || node->ic_code == IC_MUL);
                /* Fuse acc = acc op rhs directly into pinned XMM register */
                ic_node_t *nx = node->next;
                if (nx != &cc->ic_head && nx->ic_code == IC_STORE_LOCAL
                    && (!debug_mode || nx->ic_line == node->ic_line))
                {
                    const pin_entry_t *pe = pin_find(&pins, (i32)nx->ic_data);
                    if (pe && pe->is_xmm && pe->is_f32 == is_f32
                        && ((lhs.kind == VK_PIN_XMM && lhs.reg == pe->reg)
                            || (comm && rhs.kind == VK_PIN_XMM && rhs.reg == pe->reg)))
                    {
                        vval_t other = (lhs.kind == VK_PIN_XMM && lhs.reg == pe->reg) ? rhs : lhs;
                        vval_t rx = vs_materialize_xmm(&vs, &cb, other, false, is_f32);
                        vs_detach_pin(&vs, &cb, pe->reg, true);
                        emit_sse_binop_rr(&cb, sse_op, pe->reg, rx.reg, is_f32);
                        vs_release(&vs, rx);
                        vs.cur = vval_pin_xmm_f(pe->reg, is_f32);
                        node = nx;
                        break;
                    }
                }
                if (comm && rhs.kind == VK_XMM && vs.xmm_ref[rhs.reg] == 1
                    && lhs.kind != VK_XMM)
                {
                    vval_t tmp = lhs; lhs = rhs; rhs = tmp;
                }
                vval_t lx = vs_materialize_xmm(&vs, &cb, lhs, true, is_f32);
                vval_t rx = vs_materialize_xmm(&vs, &cb, rhs, false, is_f32);
                emit_sse_binop_rr(&cb, sse_op, lx.reg, rx.reg, is_f32);
                vs_release(&vs, rx);
                vs.cur = lx;
                break;
            }

            /* Constant folding on virtual immediates */
            if (lhs.kind == VK_IMM && rhs.kind == VK_IMM)
            {
                i64 res = 0;
                switch (node->ic_code)
                {
                    case IC_ADD: res = lhs.imm + rhs.imm; break;
                    case IC_SUB: res = lhs.imm - rhs.imm; break;
                    case IC_MUL: res = lhs.imm * rhs.imm; break;
                    case IC_AND: res = lhs.imm & rhs.imm; break;
                    case IC_OR:  res = lhs.imm | rhs.imm; break;
                    case IC_XOR: res = lhs.imm ^ rhs.imm; break;
                    default: break;
                }
                vs.cur = vval_imm(res);
                break;
            }

            /* Address / SIB folding for IC_ADD */
            if (node->ic_code == IC_ADD)
            {
                /* Normalize: put IMM or SCALED on rhs */
                if (lhs.kind == VK_IMM || lhs.kind == VK_SCALED)
                {
                    vval_t tmp = lhs; lhs = rhs; rhs = tmp;
                }
                if (rhs.kind == VK_IMM && _fits_i32(rhs.imm))
                {
                    if (lhs.kind == VK_GPR || lhs.kind == VK_PIN_GPR)
                    {
                        vs.cur = vval_addr_disp(lhs.reg, (i32)rhs.imm, lhs.kind == VK_PIN_GPR);
                        break;
                    }
                    if (lhs.kind == VK_ADDR_DISP && _fits_i32(lhs.imm + rhs.imm))
                    {
                        lhs.imm += rhs.imm;
                        vs.cur = lhs;
                        break;
                    }
                    if (lhs.kind == VK_ADDR_SIB && _fits_i32(lhs.imm + rhs.imm))
                    {
                        lhs.imm += rhs.imm;
                        vs.cur = lhs;
                        break;
                    }
                }
                if (rhs.kind == VK_SCALED)
                {
                    u8 scale = (u8)(1u << rhs.scale);
                    if (lhs.kind == VK_GPR || lhs.kind == VK_PIN_GPR)
                    {
                        vs.cur = vval_addr_sib(lhs.reg, lhs.kind == VK_PIN_GPR,
                                               rhs.idx, rhs.idx_pin, scale, 0);
                        break;
                    }
                    if (lhs.kind == VK_ADDR_DISP)
                    {
                        vs.cur = vval_addr_sib(lhs.reg, lhs.base_pin,
                                               rhs.idx, rhs.idx_pin, scale, (i32)lhs.imm);
                        break;
                    }
                }
                if ((lhs.kind == VK_GPR || lhs.kind == VK_PIN_GPR || lhs.kind == VK_ADDR_DISP)
                    && (rhs.kind == VK_GPR || rhs.kind == VK_PIN_GPR))
                {
                    ic_node_t *nx = node->next;
                    bool want_sib = (lhs.kind == VK_PIN_GPR || lhs.kind == VK_ADDR_DISP
                                     || (nx != &cc->ic_head
                                         && (nx->ic_code == IC_DEREF || nx->ic_code == IC_DUP
                                             || nx->ic_code == IC_MEMBER || nx->ic_code == IC_ASSIGN)));
                    if (want_sib)
                    {
                        i32 d = (lhs.kind == VK_ADDR_DISP) ? (i32)lhs.imm : 0;
                        bool bpin = (lhs.kind == VK_ADDR_DISP) ? lhs.base_pin : (lhs.kind == VK_PIN_GPR);
                        vs.cur = vval_addr_sib(lhs.reg, bpin, rhs.reg,
                                               rhs.kind == VK_PIN_GPR, 1, d);
                        break;
                    }
                }
            }

            /* Immediate folding for IC_SUB: pin - imm -> [pin - imm] */
            if (node->ic_code == IC_SUB && rhs.kind == VK_IMM && rhs.imm != -2147483648LL
                && _fits_i32(-rhs.imm) && lhs.kind == VK_PIN_GPR)
            {
                vs.cur = vval_addr_disp(lhs.reg, (i32)(-rhs.imm), true);
                break;
            }

            /* Immediate multiply: imul dst, src, imm32 */
            if (node->ic_code == IC_MUL)
            {
                if (lhs.kind == VK_IMM && _fits_i32(lhs.imm))
                {
                    vval_t tmp = lhs; lhs = rhs; rhs = tmp;
                }
                if (rhs.kind == VK_IMM && _fits_i32(rhs.imm))
                {
                    vval_t lg = vs_materialize_gpr(&vs, &cb, lhs, false);
                    i8 dst;
                    if (lg.kind == VK_GPR && vs.gpr_ref[lg.reg] == 1)
                    {
                        dst = lg.reg;
                        emit_imul_reg_imm(&cb, dst, dst, (i32)rhs.imm);
                    }
                    else
                    {
                        dst = vs_alloc_gpr(&vs, &cb);
                        emit_imul_reg_imm(&cb, dst, lg.reg, (i32)rhs.imm);
                        vs_release(&vs, lg);
                    }
                    vs.cur = vval_gpr(dst);
                    break;
                }
            }

            /* General integer binary op */
            bool comm = (node->ic_code != IC_SUB);
            /* Fuse acc = acc op rhs directly into pinned GPR */
            {
                ic_node_t *nx = node->next;
                if (nx != &cc->ic_head && nx->ic_code == IC_STORE_LOCAL
                    && (!debug_mode || nx->ic_line == node->ic_line))
                {
                    const pin_entry_t *pe = pin_find(&pins, (i32)nx->ic_data);
                    if (pe && !pe->is_xmm
                        && ((lhs.kind == VK_PIN_GPR && lhs.reg == pe->reg)
                            || (comm && rhs.kind == VK_PIN_GPR && rhs.reg == pe->reg)))
                    {
                        vval_t other = (lhs.kind == VK_PIN_GPR && lhs.reg == pe->reg) ? rhs : lhs;
                        if (other.kind == VK_IMM && _fits_i32(other.imm))
                        {
                            vs_detach_pin(&vs, &cb, pe->reg, false);
                            if (node->ic_code == IC_MUL)
                            {
                                emit_imul_reg_imm(&cb, pe->reg, pe->reg, (i32)other.imm);
                            }
                            else
                            {
                                u8 ext = (node->ic_code == IC_ADD) ? 0
                                       : (node->ic_code == IC_OR)  ? 1
                                       : (node->ic_code == IC_AND) ? 4
                                       : (node->ic_code == IC_SUB) ? 5 : 6;
                                emit_alu_reg_imm(&cb, pe->reg, ext, other.imm);
                            }
                        }
                        else
                        {
                            vval_t rg = vs_materialize_gpr(&vs, &cb, other, false);
                            vs_detach_pin(&vs, &cb, pe->reg, false);
                            switch (node->ic_code)
                            {
                                case IC_ADD: emit_alu_rr(&cb, 0x01, pe->reg, rg.reg); break;
                                case IC_SUB: emit_alu_rr(&cb, 0x29, pe->reg, rg.reg); break;
                                case IC_MUL: emit_imul_rr(&cb, pe->reg, rg.reg);      break;
                                case IC_AND: emit_alu_rr(&cb, 0x21, pe->reg, rg.reg); break;
                                case IC_OR:  emit_alu_rr(&cb, 0x09, pe->reg, rg.reg); break;
                                case IC_XOR: emit_alu_rr(&cb, 0x31, pe->reg, rg.reg); break;
                                default: break;
                            }
                            vs_release(&vs, rg);
                        }
                        emit_canonicalize_reg(&cb, pe->reg, pe->sz, pe->sext);
                        vs.cur = vval_pin_gpr(pe->reg);
                        node = nx;
                        break;
                    }
                }
            }
            if (comm && lhs.kind == VK_IMM && _fits_i32(lhs.imm))
            {
                vval_t tmp = lhs; lhs = rhs; rhs = tmp;
            }
            if (rhs.kind == VK_IMM && _fits_i32(rhs.imm) && node->ic_code != IC_MUL)
            {
                vval_t lg = vs_materialize_gpr(&vs, &cb, lhs, true);
                u8 ext = (node->ic_code == IC_ADD) ? 0
                       : (node->ic_code == IC_OR)  ? 1
                       : (node->ic_code == IC_AND) ? 4
                       : (node->ic_code == IC_SUB) ? 5 : 6;
                emit_alu_reg_imm(&cb, lg.reg, ext, rhs.imm);
                vs.cur = lg;
                break;
            }
            if (comm && rhs.kind == VK_GPR && vs.gpr_ref[rhs.reg] == 1
                && !(lhs.kind == VK_GPR && vs.gpr_ref[lhs.reg] == 1))
            {
                vval_t tmp = lhs; lhs = rhs; rhs = tmp;
            }
            vval_t lg = vs_materialize_gpr(&vs, &cb, lhs, true);
            vval_t rg = vs_materialize_gpr(&vs, &cb, rhs, false);
            switch (node->ic_code)
            {
                case IC_ADD: emit_alu_rr(&cb, 0x01, lg.reg, rg.reg); break;
                case IC_SUB: emit_alu_rr(&cb, 0x29, lg.reg, rg.reg); break;
                case IC_MUL: emit_imul_rr(&cb, lg.reg, rg.reg);      break;
                case IC_AND: emit_alu_rr(&cb, 0x21, lg.reg, rg.reg); break;
                case IC_OR:  emit_alu_rr(&cb, 0x09, lg.reg, rg.reg); break;
                case IC_XOR: emit_alu_rr(&cb, 0x31, lg.reg, rg.reg); break;
                default: break;
            }
            vs_release(&vs, rg);
            vs.cur = lg;
            break;
        }

        case IC_DIV:
        case IC_MOD:
        {
            vval_t lhs = vs_pop_val(&vs, &cb);
            vval_t rhs = vs.cur;
            vs.cur = vval_none();

            if (node->ic_code == IC_DIV && _cls_is_float(node->ic_class))
            {
                bool is_f32 = _cls_is_f32(node->ic_class);
                vval_t lx = vs_materialize_xmm(&vs, &cb, lhs, true, is_f32);
                vval_t rx = vs_materialize_xmm(&vs, &cb, rhs, false, is_f32);
                emit_sse_binop_rr(&cb, 0x5E, lx.reg, rx.reg, is_f32);
                vs_release(&vs, rx);
                vs.cur = lx;
                break;
            }

            /* Integer div/mod uses RAX and RDX; put divisor in R11 */
            vs_evict_stk_gpr(&vs, &cb, 0);
            vs_evict_stk_gpr(&vs, &cb, 2);

            vval_t rv = vs_materialize_gpr(&vs, &cb, rhs, false);
            emit_mov_rr(&cb, 11, rv.reg);
            vs_release(&vs, rv);

            vval_t lv = vs_materialize_gpr(&vs, &cb, lhs, false);
            if (lv.reg != 0)
            {
                emit_mov_rr(&cb, 0, lv.reg);
            }
            vs_release(&vs, lv);

            if (node->ic_class && type_is_unsigned(node->ic_class))
            {
                emit_alu_rr(&cb, 0x31, 2, 2);   /* xor rdx, rdx */
                emit_div(&cb, 11);
            }
            else
            {
                emit_cqo(&cb);
                emit_idiv(&cb, 11);
            }

            if (node->ic_code == IC_MOD)
            {
                vs.gpr_ref[2] = 1;
                vs.cur = vval_gpr(2);
            }
            else
            {
                vs.gpr_ref[0] = 1;
                vs.cur = vval_gpr(0);
            }
            break;
        }

        case IC_SHL:
        case IC_SHR:
        {
            vval_t lhs = vs_pop_val(&vs, &cb);
            vval_t rhs = vs.cur;
            vs.cur = vval_none();

            u8 ext = (node->ic_code == IC_SHL) ? 4
                   : (node->ic_class && type_is_unsigned(node->ic_class)) ? 5 : 7;

            if (rhs.kind == VK_IMM && rhs.imm >= 0 && rhs.imm < 64)
            {
                if (lhs.kind == VK_IMM)
                {
                    i64 res;
                    if (node->ic_code == IC_SHL)
                    {
                        res = lhs.imm << rhs.imm;
                    }
                    else if (ext == 5)
                    {
                        res = (i64)((u64)lhs.imm >> rhs.imm);
                    }
                    else
                    {
                        res = lhs.imm >> rhs.imm;
                    }
                    vs.cur = vval_imm(res);
                    break;
                }
                /* Defer scale 2/4/8 for SIB folding into trailing IC_ADD */
                if (node->ic_code == IC_SHL && rhs.imm >= 1 && rhs.imm <= 3
                    && node->next != &cc->ic_head && node->next->ic_code == IC_ADD)
                {
                    vval_t lg = vs_materialize_gpr(&vs, &cb, lhs, false);
                    vs.cur = vval_scaled(lg.reg, lg.kind == VK_PIN_GPR, (u8)rhs.imm);
                    break;
                }
                vval_t lg = vs_materialize_gpr(&vs, &cb, lhs, true);
                emit_shift_reg_imm(&cb, lg.reg, ext, (u8)rhs.imm);
                vs.cur = lg;
                break;
            }

            /* Variable shift: shift count in CL (RCX = 1) */
            vs_evict_stk_gpr(&vs, &cb, 1);
            vval_t lg = vs_materialize_gpr(&vs, &cb, lhs, true);
            if (lg.reg == 1)
            {
                i8 dst = vs_alloc_gpr_ex(&vs, &cb, (1u << 1));
                emit_mov_rr(&cb, dst, 1);
                vs_release(&vs, lg);
                lg = vval_gpr(dst);
            }
            vval_t rg = vs_materialize_gpr(&vs, &cb, rhs, false);
            if (rg.reg != 1)
            {
                emit_mov_rr(&cb, 1, rg.reg);
            }
            vs_release(&vs, rg);
            emit_shift_reg_cl(&cb, lg.reg, ext);
            vs.cur = lg;
            break;
        }

        case IC_NEG:
            if (_cls_is_f64(node->ic_class))
            {
                vval_t g = vs_materialize_gpr(&vs, &cb, vs.cur, true);
                emit8(&cb, rex(true, false, false, g.reg >= 8));
                emit8(&cb, 0x0F);
                emit8(&cb, 0xBA);
                emit8(&cb, (u8)(0xF8 | (g.reg & 7)));
                emit8(&cb, 63);
                vs.cur = g;
            }
            else if (_cls_is_f32(node->ic_class))
            {
                vval_t g = vs_materialize_gpr(&vs, &cb, vs.cur, true);
                if (g.reg >= 8)
                {
                    emit8(&cb, rex(false, false, false, true));
                }
                emit8(&cb, 0x0F);
                emit8(&cb, 0xBA);
                emit8(&cb, (u8)(0xF8 | (g.reg & 7)));
                emit8(&cb, 31);
                vs.cur = g;
            }
            else if (vs.cur.kind == VK_IMM)
            {
                vs.cur.imm = -vs.cur.imm;
            }
            else
            {
                vval_t g = vs_materialize_gpr(&vs, &cb, vs.cur, true);
                emit_neg(&cb, g.reg);
                vs.cur = g;
            }
            break;

        case IC_NOT:
            if (vs.cur.kind == VK_IMM)
            {
                vs.cur.imm = ~vs.cur.imm;
            }
            else
            {
                vval_t g = vs_materialize_gpr(&vs, &cb, vs.cur, true);
                emit_not(&cb, g.reg);
                vs.cur = g;
            }
            break;

        case IC_EQ:
        case IC_NE:
        case IC_LT:
        case IC_GT:
        case IC_LE:
        case IC_GE:
        {
            vval_t lhs = vs_pop_val(&vs, &cb);
            vval_t rhs = vs.cur;
            vs.cur = vval_none();

            ic_node_t *br = node->next;
            bool fuse_br = (br != &cc->ic_head
                            && (br->ic_code == IC_JZ || br->ic_code == IC_JNZ)
                            && (!debug_mode || br->ic_line == node->ic_line));

            if (_cls_is_float(node->ic_class))
            {
                bool is_f32 = _cls_is_f32(node->ic_class);
                if (fuse_br && node->ic_code != IC_EQ && node->ic_code != IC_NE)
                {
                    vs_spill_stk(&vs, &cb);
                    vval_t lx = vs_materialize_xmm(&vs, &cb, lhs, false, is_f32);
                    vval_t rx = vs_materialize_xmm(&vs, &cb, rhs, false, is_f32);
                    if (_is_back_jump(br))
                    {
                        emit_break_check(&cb);
                    }
                    u8 cc;
                    if (node->ic_code == IC_LT)
                    {
                        emit_ucomif_rr(&cb, rx.reg, lx.reg, is_f32);
                        cc = CC_A;
                    }
                    else if (node->ic_code == IC_LE)
                    {
                        emit_ucomif_rr(&cb, rx.reg, lx.reg, is_f32);
                        cc = CC_AE;
                    }
                    else if (node->ic_code == IC_GT)
                    {
                        emit_ucomif_rr(&cb, lx.reg, rx.reg, is_f32);
                        cc = CC_A;
                    }
                    else
                    {
                        emit_ucomif_rr(&cb, lx.reg, rx.reg, is_f32);
                        cc = CC_AE;
                    }
                    if (br->ic_code == IC_JZ)
                    {
                        cc ^= 1;
                    }
                    vs_release(&vs, lx);
                    vs_release(&vs, rx);
                    br->ic_data = (i64)emit_jcc(&cb, cc);
                    node = br;
                    break;
                }

                vval_t lx = vs_materialize_xmm(&vs, &cb, lhs, false, is_f32);
                vval_t rx = vs_materialize_xmm(&vs, &cb, rhs, false, is_f32);
                i8 dst = vs_alloc_gpr(&vs, &cb);
                if (node->ic_code == IC_EQ)
                {
                    emit_ucomif_rr(&cb, lx.reg, rx.reg, is_f32);
                    emit_setcc_reg(&cb, dst, CC_E);
                    emit8(&cb, 0x41); emit8(&cb, 0x0F); emit8(&cb, 0x9B); emit8(&cb, 0xC3); /* setnp r11b */
                    emit8(&cb, rex(false, true, false, dst >= 8));
                    emit8(&cb, 0x20); emit8(&cb, (u8)(0xC0 | (3 << 3) | (dst & 7))); /* and dst8, r11b */
                    emit_movzx_reg8(&cb, dst);
                }
                else if (node->ic_code == IC_NE)
                {
                    emit_ucomif_rr(&cb, lx.reg, rx.reg, is_f32);
                    emit_setcc_reg(&cb, dst, CC_NE);
                    emit8(&cb, 0x41); emit8(&cb, 0x0F); emit8(&cb, 0x9A); emit8(&cb, 0xC3); /* setp r11b */
                    emit8(&cb, rex(false, true, false, dst >= 8));
                    emit8(&cb, 0x08); emit8(&cb, (u8)(0xC0 | (3 << 3) | (dst & 7))); /* or dst8, r11b */
                    emit_movzx_reg8(&cb, dst);
                }
                else if (node->ic_code == IC_LT)
                {
                    emit_ucomif_rr(&cb, rx.reg, lx.reg, is_f32);
                    emit_setcc_reg(&cb, dst, CC_A);
                    emit_movzx_reg8(&cb, dst);
                }
                else if (node->ic_code == IC_LE)
                {
                    emit_ucomif_rr(&cb, rx.reg, lx.reg, is_f32);
                    emit_setcc_reg(&cb, dst, CC_AE);
                    emit_movzx_reg8(&cb, dst);
                }
                else if (node->ic_code == IC_GT)
                {
                    emit_ucomif_rr(&cb, lx.reg, rx.reg, is_f32);
                    emit_setcc_reg(&cb, dst, CC_A);
                    emit_movzx_reg8(&cb, dst);
                }
                else
                {
                    emit_ucomif_rr(&cb, lx.reg, rx.reg, is_f32);
                    emit_setcc_reg(&cb, dst, CC_AE);
                    emit_movzx_reg8(&cb, dst);
                }
                vs_release(&vs, lx);
                vs_release(&vs, rx);
                vs.cur = vval_gpr(dst);
                break;
            }

            /* Integer comparison */
            if (fuse_br)
            {
                vs_spill_stk(&vs, &cb);
            }
            vval_t lg = vs_materialize_gpr(&vs, &cb, lhs, false);
            bool imm_rhs = (rhs.kind == VK_IMM && _fits_i32(rhs.imm));
            vval_t rg = imm_rhs ? rhs : vs_materialize_gpr(&vs, &cb, rhs, false);

            if (fuse_br)
            {
                if (_is_back_jump(br))
                {
                    emit_break_check(&cb);
                }
                if (imm_rhs)
                {
                    emit_alu_reg_imm(&cb, lg.reg, 7, rg.imm);
                }
                else
                {
                    emit_cmp_rr(&cb, lg.reg, rg.reg);
                }
                u8 cc = _dup_cmp_cc(node);
                if (br->ic_code == IC_JZ)
                {
                    cc ^= 1;
                }
                vs_release(&vs, lg);
                if (!imm_rhs)
                {
                    vs_release(&vs, rg);
                }
                br->ic_data = (i64)emit_jcc(&cb, cc);
                node = br;
                break;
            }

            if (imm_rhs)
            {
                emit_alu_reg_imm(&cb, lg.reg, 7, rg.imm);
            }
            else
            {
                emit_cmp_rr(&cb, lg.reg, rg.reg);
            }
            vs_release(&vs, lg);
            if (!imm_rhs)
            {
                vs_release(&vs, rg);
            }
            i8 dst = vs_alloc_gpr(&vs, &cb);
            emit_setcc_reg(&cb, dst, _dup_cmp_cc(node));
            emit_movzx_reg8(&cb, dst);
            vs.cur = vval_gpr(dst);
            break;
        }

        case IC_LNOT:
        {
            ic_node_t *br = node->next;
            bool fuse_br = (br != &cc->ic_head
                            && (br->ic_code == IC_JZ || br->ic_code == IC_JNZ)
                            && (!debug_mode || br->ic_line == node->ic_line));
            if (fuse_br)
            {
                vs_spill_stk(&vs, &cb);
                vval_t g = vs_materialize_gpr(&vs, &cb, vs.cur, false);
                vs.cur = vval_none();
                if (_is_back_jump(br))
                {
                    emit_break_check(&cb);
                }
                emit_test_rr(&cb, g.reg);
                vs_release(&vs, g);
                br->ic_data = (i64)emit_jcc(&cb, (br->ic_code == IC_JZ) ? CC_NZ : CC_Z);
                node = br;
                break;
            }
            vval_t g = vs_materialize_gpr(&vs, &cb, vs.cur, false);
            vs.cur = vval_none();
            emit_test_rr(&cb, g.reg);
            vs_release(&vs, g);
            i8 dst = vs_alloc_gpr(&vs, &cb);
            emit_setcc_reg(&cb, dst, CC_E);
            emit_movzx_reg8(&cb, dst);
            vs.cur = vval_gpr(dst);
            break;
        }

        case IC_DUP:
            vs_push_cur(&vs, &cb);
            break;

        case IC_POP:
            vs_clear_cur(&vs);
            vs.cur = vs_pop_val(&vs, &cb);
            break;

        case IC_PUSH_ARG:
            vs_spill_stk(&vs, &cb);
            vs_push_hw(&cb, vs.cur);
            vs_clear_cur(&vs);
            break;

        case IC_CALL:
        {
            vs_spill_stk(&vs, &cb);
            vs_clear_cur(&vs);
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
            u64 addr = (u64)node->ic_data;
            i64 rel_diff = (i64)addr - (i64)heap_base;
            if (heap_base && rel_diff > -0x3FFFFFFFLL && rel_diff < 0x3FFFFFFFLL
                && call_fixup_cnt < MAX_REL_CALL_FIXUPS)
            {
                emit8(&cb, 0xE8);
                call_fixups[call_fixup_cnt].patch_off = cb.len;
                call_fixups[call_fixup_cnt].target = addr;
                call_fixup_cnt++;
                emit32(&cb, 0);
            }
            else
            {
                emit_load_imm(&cb, 0, (i64)addr);
                emit_call_reg(&cb, 0);
            }
            if (argc > 6)
            {
                emit_add_rsp_imm(&cb, (i32)((argc + argc - 6) * 8));
            }
            vs_init(&vs);
            vs.gpr_ref[0] = 1;
            vs.cur = vval_gpr(0);
            break;
        }

        case IC_CALL_C:
        {
            vs_spill_stk(&vs, &cb);
            vs_clear_cur(&vs);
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
                vs_init(&vs);
                vs.gpr_ref[0] = 1;
                vs.cur = vval_gpr(0);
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
                vs_init(&vs);
                vs.gpr_ref[0] = 1;
                vs.cur = vval_gpr(0);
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
            emit_mov_rr(&cb, 11, 4);

            emit_push(&cb, 3);
            emit_mov_rr(&cb, 3, 4);
            emit_and_rsp_neg16(&cb);

            if (stack_bytes > 0)
            {
                u32 aligned_stack = (stack_bytes + 15) & ~15u;
                emit_sub_rsp_imm(&cb, (i32)aligned_stack);
                emit_mov_rr(&cb, 10, 4);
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
                    emit_mov_xmm_gpr(&cb, -arg_locs[arg_index] - 1, 0,
                                     call_arg_is_f32(arg_nodes[arg_index]->ic_class));
                }
                else
                {
                    emit_mov_rr(&cb, arg_regs[arg_locs[arg_index]], 0);
                }
            }

            emit_mov_al_imm8(&cb, (u8)xmm_used);
            {
                u64 caddr = (u64)node->ic_data;
                i64 rel_diff = (i64)caddr - (i64)heap_base;
                if (heap_base && rel_diff > -0x3FFFFFFFLL && rel_diff < 0x3FFFFFFFLL
                    && call_fixup_cnt < MAX_REL_CALL_FIXUPS)
                {
                    emit8(&cb, 0xE8);
                    call_fixups[call_fixup_cnt].patch_off = cb.len;
                    call_fixups[call_fixup_cnt].target = caddr;
                    call_fixup_cnt++;
                    emit32(&cb, 0);
                }
                else
                {
                    emit_load_imm(&cb, 10, (i64)caddr);
                    emit_call_reg(&cb, 10);
                }
            }
            emit_mov_rr(&cb, 4, 3);
            emit_pop(&cb, 3);

            if (argc > 0)
            {
                emit_add_rsp_imm(&cb, (i32)(argc * 8));
            }

            vs_init(&vs);
            if (_cls_is_float(node->ic_class))
            {
                vs.xmm_ref[0] = 1;
                vs.cur = vval_xmm_f(0, _cls_is_f32(node->ic_class));
            }
            else
            {
                if (node->ic_class)
                {
                    emit_canonicalize_rax(&cb, node->ic_class);
                }
                vs.gpr_ref[0] = 1;
                vs.cur = vval_gpr(0);
            }

            free(arg_nodes);
            free(arg_locs);
            break;
        }

        case IC_CALL_INDIRECT:
        {
            vs_spill_stk(&vs, &cb);
            vs_clear_cur(&vs);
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
                emit_load_reg_disp(&cb, 0, 11, (i32)(argc * 8));
            }
            emit_call_reg(&cb, 0);
            if (argc > 6)
            {
                emit_add_rsp_imm(&cb, (i32)((argc - 6 + argc + 1) * 8));
            }
            vs_init(&vs);
            vs.gpr_ref[0] = 1;
            vs.cur = vval_gpr(0);
            break;
        }

        case IC_CALL_EXTERN:
        {
            vs_spill_stk(&vs, &cb);
            vs_clear_cur(&vs);
            u64 addr = (u64)node->ic_data;
            i64 rel_diff = (i64)addr - (i64)heap_base;
            if (heap_base && rel_diff > -0x3FFFFFFFLL && rel_diff < 0x3FFFFFFFLL
                && call_fixup_cnt < MAX_REL_CALL_FIXUPS)
            {
                emit8(&cb, 0xE8);
                call_fixups[call_fixup_cnt].patch_off = cb.len;
                call_fixups[call_fixup_cnt].target = addr;
                call_fixup_cnt++;
                emit32(&cb, 0);
            }
            else
            {
                emit_load_imm(&cb, 0, (i64)addr);
                emit_call_reg(&cb, 0);
            }
            vs_init(&vs);
            vs.gpr_ref[0] = 1;
            vs.cur = vval_gpr(0);
            break;
        }

        case IC_RETURN_VAL:
        case IC_RETURN_VAL2:
            vs_to_rax(&vs, &cb);
            emit_canonicalize_rax(&cb, node->ic_class);
            break;

        case IC_SRET_COPY:
        {
            vs_spill_stk(&vs, &cb);
            vs_to_rax(&vs, &cb);
            i32 sret_off = (i32)node->ic_data;
            i64 sz = node->ic_class ? node->ic_class->size : 0;
            emit_mov_rr(&cb, 6, 0);
            emit_load_rbp(&cb, 7, sret_off);
            emit_load_imm(&cb, 1, sz);
            emit_cld(&cb);
            emit_rep_movsb(&cb);
            emit_load_rbp(&cb, 0, sret_off);
            vs_init(&vs);
            vs.gpr_ref[0] = 1;
            vs.cur = vval_gpr(0);
            break;
        }

        case IC_JMP:
        {
            vs_spill_stk(&vs, &cb);
            vs_to_rax(&vs, &cb);
            if (_is_back_jump(node))
            {
                emit_break_check(&cb);
            }
            i32 p = emit_jmp(&cb);
            node->ic_data = (i64)p;
            vs_clear_cur(&vs);
            break;
        }

        case IC_JZ:
        case IC_JNZ:
        {
            vs_spill_stk(&vs, &cb);
            vval_t g = vs_materialize_gpr(&vs, &cb, vs.cur, false);
            vs.cur = vval_none();
            if (_is_back_jump(node))
            {
                emit_break_check(&cb);
            }
            emit_test_rr(&cb, g.reg);
            vs_release(&vs, g);
            node->ic_data = (i64)emit_jcc(&cb, (node->ic_code == IC_JZ) ? CC_Z : CC_NZ);
            break;
        }

        case IC_SWITCH_TABLE:
        {
            vs_spill_stk(&vs, &cb);
            vs_to_rax(&vs, &cb);
            switch_table_t *tbl = (switch_table_t *)(uintptr_t)node->ic_data;

            if (tbl->min_val != 0)
            {
                emit8(&cb, 0x48);
                emit8(&cb, 0x2D);
                emit32(&cb, (u32)(i32)tbl->min_val);
            }

            emit8(&cb, 0x48);
            emit8(&cb, 0x3D);
            emit32(&cb, (u32)(tbl->table_size - 1));

            emit8(&cb, 0x0F);
            emit8(&cb, 0x87);
            tbl->default_patch = cb.len;
            emit32(&cb, 0);

            emit8(&cb, 0x4C);
            emit8(&cb, 0x8D);
            emit8(&cb, 0x15);
            i32 lea_patch = cb.len;
            emit32(&cb, 0);

            emit8(&cb, 0x49);
            emit8(&cb, 0x63);
            emit8(&cb, 0x0C);
            emit8(&cb, 0x82);

            emit8(&cb, 0x4C);
            emit8(&cb, 0x01);
            emit8(&cb, 0xD1);

            emit8(&cb, 0xFF);
            emit8(&cb, 0xE1);

            tbl->table_code_off = cb.len;
            patch32(&cb, lea_patch, cb.len - (lea_patch + 4));

            for (u32 ti = 0; ti < tbl->table_size; ti++)
            {
                emit32(&cb, 0);
            }
            vs_init(&vs);
            break;
        }

        case IC_LABEL:
            vs_spill_stk(&vs, &cb);
            vs_to_rax(&vs, &cb);
            node->ic_data = (i64)cb.len;
            node->ic_flags |= ICF_LBL_PLACED;
            last_probe_line = 0;
            vs_init(&vs);
            vs.gpr_ref[0] = 1;
            vs.cur = vval_gpr(0);
            break;

        case IC_LOAD_GLOBAL:
        {
            vs_clear_cur(&vs);
            i64 gsz = 8;
            bool is_uns = false;
            if (node->ic_class && node->ic_class->ptr_stars_cnt == 0 &&
                node->ic_class->size > 0 && node->ic_class->size <= 8)
            {
                gsz = node->ic_class->size;
                is_uns = type_is_unsigned(node->ic_class);
            }
            void *direct = node->ic_data ? *(void **)(uintptr_t)node->ic_data : (0);
            if (direct)
            {
                emit_mov_imm64(&cb, 11, (u64)(uintptr_t)direct);
            }
            else
            {
                emit_mov_imm64(&cb, 11, (u64)node->ic_data);
                emit_load_mem(&cb, 11, 11);
            }
            if (_cls_is_float(node->ic_class))
            {
                bool is_f32 = _cls_is_f32(node->ic_class);
                i8 x = vs_alloc_xmm(&vs, &cb);
                emit_movf_load_disp(&cb, x, 11, 0, is_f32);
                vs.cur = vval_xmm_f(x, is_f32);
            }
            else
            {
                i8 r = vs_alloc_gpr(&vs, &cb);
                emit_load_mem_disp_sz(&cb, r, 11, 0, gsz, !is_uns);
                vs.cur = vval_gpr(r);
            }
            break;
        }

        case IC_STORE_GLOBAL:
        {
            i64 gsz = 8;
            if (node->ic_class && node->ic_class->ptr_stars_cnt == 0 &&
                node->ic_class->size > 0 && node->ic_class->size <= 8)
            {
                gsz = node->ic_class->size;
            }
            void *direct = node->ic_data ? *(void **)(uintptr_t)node->ic_data : (0);
            if ((vs.cur.kind == VK_XMM || vs.cur.kind == VK_PIN_XMM)
                && (gsz == 8 || (gsz == 4 && vs.cur.is_f32)))
            {
                if (direct)
                {
                    emit_mov_imm64(&cb, 11, (u64)(uintptr_t)direct);
                }
                else
                {
                    emit_mov_imm64(&cb, 11, (u64)node->ic_data);
                    emit_load_mem(&cb, 11, 11);
                }
                emit_movf_store_disp(&cb, 11, 0, vs.cur.reg, gsz == 4);
            }
            else
            {
                vval_t gv = vs_materialize_gpr(&vs, &cb, vs.cur, false);
                vs.cur = gv;
                if (direct)
                {
                    emit_mov_imm64(&cb, 11, (u64)(uintptr_t)direct);
                }
                else
                {
                    emit_mov_imm64(&cb, 11, (u64)node->ic_data);
                    emit_load_mem(&cb, 11, 11);
                }
                emit_store_mem_disp_sz(&cb, 11, 0, gv.reg, gsz);
            }
            break;
        }

        case IC_LEA_GLOBAL:
        {
            void *direct = node->ic_data ? *(void **)(uintptr_t)node->ic_data : (0);
            if (direct)
            {
                vs_set_cur(&vs, vval_imm((i64)(uintptr_t)direct));
            }
            else
            {
                vs_clear_cur(&vs);
                i8 r = vs_alloc_gpr(&vs, &cb);
                emit_mov_imm64(&cb, r, (u64)node->ic_data);
                emit_load_mem(&cb, r, r);
                vs.cur = vval_gpr(r);
            }
            break;
        }

        case IC_ASSIGN:
        {
            if (_cls_is_struct_val(node->ic_class))
            {
                vs_spill_stk(&vs, &cb);
                vs_to_rax(&vs, &cb);
                emit_mov_rr(&cb, 2, 0);
                emit_mov_rr(&cb, 6, 0);
                emit_pop(&cb, 7);
                emit_load_imm(&cb, 1, node->ic_class->size);
                emit_cld(&cb);
                emit_rep_movsb(&cb);
                emit_mov_rr(&cb, 0, 2);
                vs_init(&vs);
                vs.gpr_ref[0] = 1;
                vs.cur = vval_gpr(0);
                break;
            }

            i64 ssz = node->ic_data;
            if (ssz <= 0 || ssz > 8)
            {
                ssz = 8;
            }
            vval_t addr = vs_pop_val(&vs, &cb);

            if ((vs.cur.kind == VK_XMM || vs.cur.kind == VK_PIN_XMM)
                && (ssz == 8 || (ssz == 4 && vs.cur.is_f32)))
            {
                bool is_f32 = (ssz == 4);
                if (addr.kind == VK_ADDR_SIB)
                {
                    emit_movf_store_sib(&cb, addr.reg, addr.idx, addr.scale,
                                        (i32)addr.imm, vs.cur.reg, is_f32);
                }
                else if (addr.kind == VK_ADDR_DISP)
                {
                    emit_movf_store_disp(&cb, addr.reg, (i32)addr.imm, vs.cur.reg, is_f32);
                }
                else if (addr.kind == VK_GPR || addr.kind == VK_PIN_GPR)
                {
                    emit_movf_store_disp(&cb, addr.reg, 0, vs.cur.reg, is_f32);
                }
                else
                {
                    vval_t ag = vs_materialize_gpr(&vs, &cb, addr, false);
                    addr = ag;
                    emit_movf_store_disp(&cb, ag.reg, 0, vs.cur.reg, is_f32);
                }
                vs_release(&vs, addr);
                break;
            }

            vval_t gv = vs_materialize_gpr(&vs, &cb, vs.cur, false);
            vs.cur = gv;

            if (addr.kind == VK_ADDR_SIB)
            {
                emit_store_sib_sz(&cb, addr.reg, addr.idx, addr.scale,
                                  (i32)addr.imm, gv.reg, ssz);
            }
            else if (addr.kind == VK_ADDR_DISP)
            {
                emit_store_mem_disp_sz(&cb, addr.reg, (i32)addr.imm, gv.reg, ssz);
            }
            else if (addr.kind == VK_GPR || addr.kind == VK_PIN_GPR)
            {
                emit_store_mem_disp_sz(&cb, addr.reg, 0, gv.reg, ssz);
            }
            else
            {
                vval_t ag = vs_materialize_gpr(&vs, &cb, addr, false);
                addr = ag;
                emit_store_mem_disp_sz(&cb, ag.reg, 0, gv.reg, ssz);
            }
            vs_release(&vs, addr);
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
            vs_spill_stk(&vs, &cb);
            vs_to_rax(&vs, &cb);
            i64 csz = node->ic_data;
            if (csz <= 0 || csz > 8)
            {
                csz = 8;
            }
            bool is_uns = node->ic_class && type_is_unsigned(node->ic_class);
            emit_mov_rr(&cb, 2, 0);
            emit_pop(&cb, 1);
            emit_load_mem_sz(&cb, 0, 1, csz, !is_uns);
            if (node->ic_class && node->ic_class->ptr_stars_cnt == 0
                && (node->ic_class->raw_type == RT_F64 || node->ic_class->raw_type == RT_F32)
                && (node->ic_code == IC_ADD_EQU || node->ic_code == IC_SUB_EQU ||
                    node->ic_code == IC_MUL_EQU || node->ic_code == IC_DIV_EQU))
            {
                bool is_f32 = (node->ic_class->raw_type == RT_F32);
                emit_mov_xmm_gpr(&cb, 0, 0, is_f32);
                emit_mov_xmm_gpr(&cb, 1, 2, is_f32);
                u8 sse_op;
                switch (node->ic_code)
                {
                case IC_ADD_EQU: sse_op = 0x58; break;
                case IC_SUB_EQU: sse_op = 0x5C; break;
                case IC_MUL_EQU: sse_op = 0x59; break;
                default:         sse_op = 0x5E; break;
                }
                emit_sse_binop_rr(&cb, sse_op, 0, 1, is_f32);
                emit_mov_gpr_xmm(&cb, 0, 0, is_f32);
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
                    emit_mov_rr(&cb, 1, 2);
                    if (node->ic_class && type_is_unsigned(node->ic_class))
                    {
                        emit_alu_rr(&cb, 0x31, 2, 2);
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
                    emit_mov_rr(&cb, 1, 2);
                    if (node->ic_class && type_is_unsigned(node->ic_class))
                    {
                        emit_alu_rr(&cb, 0x31, 2, 2);
                        emit_div(&cb, 1);
                    }
                    else
                    {
                        emit_cqo(&cb);
                        emit_idiv(&cb, 1);
                    }
                    emit_mov_rr(&cb, 0, 2);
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
                        emit8(&cb, 0xE8);
                    }
                    else
                    {
                        emit8(&cb, 0xF8);
                    }
                    emit_pop(&cb, 1);
                    break;
                default:
                    break;
                }
            }
            if ((csz == 1 || csz == 2 || csz == 4)
                && !_cls_is_f32(node->ic_class))
            {
                emit_canonicalize_reg(&cb, 0, csz, !is_uns);
            }
            emit_store_mem_sz(&cb, 1, 0, csz);
            vs_init(&vs);
            vs.gpr_ref[0] = 1;
            vs.cur = vval_gpr(0);
            break;
        }

        case IC_ADDR:
            break;

        case IC_DEREF:
        {
            i64 dsz = node->ic_data;
            if (dsz <= 0 || dsz > 8)
            {
                dsz = 8;
            }
            bool is_flt = _cls_is_float(node->ic_class);
            bool is_f32 = _cls_is_f32(node->ic_class);
            bool sext = (node->ic_class &&
                         node->ic_class->ptr_stars_cnt == 0 &&
                         !node->ic_class->member_lst &&
                         type_is_signed(node->ic_class));
            vval_t addr = vs.cur;
            vs.cur = vval_none();

            if (is_flt)
            {
                /* Fold f32/f64 load directly into following add/sub/mul/div [mem] */
                ic_node_t *nx = node->next;
                if (nx != &cc->ic_head && _cls_is_float(nx->ic_class)
                    && _cls_is_f32(nx->ic_class) == is_f32
                    && (nx->ic_code == IC_ADD || nx->ic_code == IC_SUB
                        || nx->ic_code == IC_MUL || nx->ic_code == IC_DIV)
                    && (!debug_mode || nx->ic_line == node->ic_line)
                    && vs.sp > 0
                    && (vs.stk[vs.sp - 1].kind == VK_XMM
                        || vs.stk[vs.sp - 1].kind == VK_PIN_XMM)
                    && vs.stk[vs.sp - 1].is_f32 == is_f32)
                {
                    u8 sse_op = (nx->ic_code == IC_ADD) ? 0x58
                              : (nx->ic_code == IC_SUB) ? 0x5C
                              : (nx->ic_code == IC_MUL) ? 0x59 : 0x5E;
                    vval_t lhs = vs_pop_val(&vs, &cb);
                    vval_t lx = vs_materialize_xmm(&vs, &cb, lhs, true, is_f32);
                    if (addr.kind == VK_ADDR_SIB)
                    {
                        emit_sse_binop_mem_sib(&cb, sse_op, lx.reg, addr.reg,
                                               addr.idx, addr.scale, (i32)addr.imm, is_f32);
                    }
                    else if (addr.kind == VK_ADDR_DISP)
                    {
                        emit_sse_binop_mem_disp(&cb, sse_op, lx.reg, addr.reg,
                                                (i32)addr.imm, is_f32);
                    }
                    else if (addr.kind == VK_GPR || addr.kind == VK_PIN_GPR)
                    {
                        emit_sse_binop_mem_disp(&cb, sse_op, lx.reg, addr.reg, 0, is_f32);
                    }
                    else
                    {
                        vval_t ag = vs_materialize_gpr(&vs, &cb, addr, false);
                        addr = ag;
                        emit_sse_binop_mem_disp(&cb, sse_op, lx.reg, ag.reg, 0, is_f32);
                    }
                    vs_release(&vs, addr);
                    vs.cur = lx;
                    node = nx;
                    break;
                }
                i8 x = vs_alloc_xmm(&vs, &cb);
                if (addr.kind == VK_ADDR_SIB)
                {
                    emit_movf_load_sib(&cb, x, addr.reg, addr.idx, addr.scale,
                                       (i32)addr.imm, is_f32);
                }
                else if (addr.kind == VK_ADDR_DISP)
                {
                    emit_movf_load_disp(&cb, x, addr.reg, (i32)addr.imm, is_f32);
                }
                else if (addr.kind == VK_GPR || addr.kind == VK_PIN_GPR)
                {
                    emit_movf_load_disp(&cb, x, addr.reg, 0, is_f32);
                }
                else
                {
                    vval_t ag = vs_materialize_gpr(&vs, &cb, addr, false);
                    addr = ag;
                    emit_movf_load_disp(&cb, x, ag.reg, 0, is_f32);
                }
                vs_release(&vs, addr);
                vs.cur = vval_xmm_f(x, is_f32);
            }
            else
            {
                i8 dst;
                if (addr.kind == VK_GPR && vs.gpr_ref[addr.reg] == 1)
                {
                    dst = addr.reg;
                    emit_load_mem_disp_sz(&cb, dst, addr.reg, 0, dsz, sext);
                    vs.cur = vval_gpr(dst);
                }
                else if (addr.kind == VK_ADDR_DISP && !addr.base_pin && vs.gpr_ref[addr.reg] == 1)
                {
                    dst = addr.reg;
                    emit_load_mem_disp_sz(&cb, dst, addr.reg, (i32)addr.imm, dsz, sext);
                    vs.cur = vval_gpr(dst);
                }
                else if (addr.kind == VK_ADDR_SIB)
                {
                    dst = vs_alloc_gpr(&vs, &cb);
                    emit_load_sib_sz(&cb, dst, addr.reg, addr.idx, addr.scale,
                                     (i32)addr.imm, dsz, sext);
                    vs_release(&vs, addr);
                    vs.cur = vval_gpr(dst);
                }
                else if (addr.kind == VK_ADDR_DISP)
                {
                    dst = vs_alloc_gpr(&vs, &cb);
                    emit_load_mem_disp_sz(&cb, dst, addr.reg, (i32)addr.imm, dsz, sext);
                    vs_release(&vs, addr);
                    vs.cur = vval_gpr(dst);
                }
                else if (addr.kind == VK_PIN_GPR)
                {
                    dst = vs_alloc_gpr(&vs, &cb);
                    emit_load_mem_disp_sz(&cb, dst, addr.reg, 0, dsz, sext);
                    vs.cur = vval_gpr(dst);
                }
                else
                {
                    vval_t ag = vs_materialize_gpr(&vs, &cb, addr, true);
                    emit_load_mem_disp_sz(&cb, ag.reg, ag.reg, 0, dsz, sext);
                    vs.cur = ag;
                }
            }
            break;
        }

        case IC_LOCAL_PP_:
        case IC_LOCAL_MM_:
        case IC_LOCAL__PP:
        case IC_LOCAL__MM:
        {
            i32 off = (i32)node->ic_data;
            i64 sz = local_access_size(node->ic_class);
            bool sext = local_access_is_signed(node->ic_class);
            i64 stride = 1;
            if (node->ic_class && node->ic_class->ptr_stars_cnt > 0
                && node->ic_class->base_class && node->ic_class->base_class->size > 1)
            {
                stride = node->ic_class->base_class->size;
            }
            bool is_dec = (node->ic_code == IC_LOCAL_MM_ || node->ic_code == IC_LOCAL__MM);
            bool is_post = (node->ic_code == IC_LOCAL__PP || node->ic_code == IC_LOCAL__MM);
            bool dead_res = (node->next != &cc->ic_head
                             && node->next->ic_code == IC_END_EXP);

            vs_clear_cur(&vs);
            const pin_entry_t *pe = pin_find(&pins, off);
            if (pe && !pe->is_xmm)
            {
                vs_detach_pin(&vs, &cb, pe->reg, false);
                if (!dead_res && is_post)
                {
                    i8 old_r = vs_alloc_gpr(&vs, &cb);
                    emit_mov_rr(&cb, old_r, pe->reg);
                    emit_alu_reg_imm(&cb, pe->reg, is_dec ? 5 : 0, stride);
                    emit_canonicalize_reg(&cb, pe->reg, pe->sz, pe->sext);
                    vs.cur = vval_gpr(old_r);
                }
                else
                {
                    emit_alu_reg_imm(&cb, pe->reg, is_dec ? 5 : 0, stride);
                    emit_canonicalize_reg(&cb, pe->reg, pe->sz, pe->sext);
                    if (!dead_res)
                    {
                        vs.cur = vval_pin_gpr(pe->reg);
                    }
                }
            }
            else
            {
                if (!dead_res && is_post)
                {
                    i8 r = vs_alloc_gpr(&vs, &cb);
                    emit_load_mem_disp_sz(&cb, r, 5, off, sz, sext);
                    emit_local_step_rbp(&cb, off, sz, stride, is_dec);
                    vs.cur = vval_gpr(r);
                }
                else if (!dead_res)
                {
                    emit_local_step_rbp(&cb, off, sz, stride, is_dec);
                    i8 r = vs_alloc_gpr(&vs, &cb);
                    emit_load_mem_disp_sz(&cb, r, 5, off, sz, sext);
                    vs.cur = vval_gpr(r);
                }
                else
                {
                    emit_local_step_rbp(&cb, off, sz, stride, is_dec);
                }
            }
            break;
        }

        case IC_PP_:
        case IC_MM_:
        case IC__PP:
        case IC__MM:
        {
            vs_spill_stk(&vs, &cb);
            vs_to_rax(&vs, &cb);
            i64 sz = node->ic_data;
            bool is_dec = (node->ic_code == IC_MM_ || node->ic_code == IC__MM);
            bool is_post = (node->ic_code == IC__PP || node->ic_code == IC__MM);
            bool sext = (node->ic_class && node->ic_class->ptr_stars_cnt == 0
                         && !node->ic_class->member_lst
                         && type_is_signed(node->ic_class));
            bool dead_res = (node->next != &cc->ic_head
                             && node->next->ic_code == IC_END_EXP);
            emit_mov_rr(&cb, 1, 0);      /* rcx = addr */
            if (!dead_res && is_post)
            {
                if (sz < 0 || sz == 0 || sz == 8)
                {
                    emit_load_mem(&cb, 0, 1);
                }
                else
                {
                    emit_load_mem_sz(&cb, 0, 1, sz, sext);
                }
            }
            if (sz < 0)
            {
                i64 stride = -sz;
                emit8(&cb, rex(true, false, false, false));
                emit8(&cb, 0x81); emit8(&cb, is_dec ? 0x29 : 0x01);
                emit32(&cb, (u32)stride);
            }
            else if (sz == 1)
            {
                emit8(&cb, 0xFE); emit8(&cb, is_dec ? 0x09 : 0x01);
            }
            else if (sz == 2)
            {
                emit8(&cb, 0x66);
                emit8(&cb, 0xFF); emit8(&cb, is_dec ? 0x09 : 0x01);
            }
            else if (sz == 4)
            {
                emit8(&cb, 0xFF); emit8(&cb, is_dec ? 0x09 : 0x01);
            }
            else
            {
                emit8(&cb, rex(true, false, false, false));
                emit8(&cb, 0xFF); emit8(&cb, is_dec ? 0x09 : 0x01);
            }
            if (!dead_res && !is_post)
            {
                if (sz < 0 || sz == 0 || sz == 8)
                {
                    emit_load_mem(&cb, 0, 1);
                }
                else
                {
                    emit_load_mem_sz(&cb, 0, 1, sz, sext);
                }
            }
            vs_init(&vs);
            if (!dead_res)
            {
                vs.gpr_ref[0] = 1;
                vs.cur = vval_gpr(0);
            }
            break;
        }

        case IC_MEMBER:
        {
            i32 offset = (i32)node->ic_data;
            if (offset == 0)
            {
                break;
            }
            vval_t v = vs.cur;
            if (v.kind == VK_GPR || v.kind == VK_PIN_GPR)
            {
                vs.cur = vval_addr_disp(v.reg, offset, v.kind == VK_PIN_GPR);
            }
            else if (v.kind == VK_ADDR_DISP && _fits_i32(v.imm + offset))
            {
                vs.cur.imm += offset;
            }
            else if (v.kind == VK_ADDR_SIB && _fits_i32(v.imm + offset))
            {
                vs.cur.imm += offset;
            }
            else
            {
                vval_t g = vs_materialize_gpr(&vs, &cb, v, false);
                vs.cur = vval_addr_disp(g.reg, offset, g.kind == VK_PIN_GPR);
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
                if (tgt->ptr_stars_cnt > 0)
                {
                    /* pointer cast: pure reinterpretation */
                }
                else if ((rt == RT_F64 && src_rt == RT_F32)
                         || (rt == RT_F32 && src_rt == RT_F64))
                {
                    bool src_f32 = (src_rt == RT_F32);
                    vval_t x = vs_materialize_xmm(&vs, &cb, vs.cur, true, src_f32);
                    emit_cvtf2f_rr(&cb, x.reg, x.reg, src_f32);
                    x.is_f32 = !src_f32;
                    vs.cur = x;
                }
                else if ((rt == RT_F64 || rt == RT_F32)
                         && src_rt != RT_F64 && src_rt != RT_F32)
                {
                    bool dst_f32 = (rt == RT_F32);
                    vval_t g = vs_materialize_gpr(&vs, &cb, vs.cur, false);
                    vs.cur = vval_none();
                    i8 x = vs_alloc_xmm(&vs, &cb);
                    emit_cvtsi2f_rr(&cb, x, g.reg, dst_f32);
                    vs_release(&vs, g);
                    vs.cur = vval_xmm_f(x, dst_f32);
                }
                else if (rt != RT_F64 && rt != RT_F32
                         && (src_rt == RT_F64 || src_rt == RT_F32))
                {
                    bool src_f32 = (src_rt == RT_F32);
                    vval_t x = vs_materialize_xmm(&vs, &cb, vs.cur, false, src_f32);
                    vs.cur = vval_none();
                    i8 g = vs_alloc_gpr(&vs, &cb);
                    emit_cvttf2si_rr(&cb, g, x.reg, src_f32);
                    vs_release(&vs, x);
                    if (rt == RT_U8 || rt == RT_I8 || rt == RT_U16 || rt == RT_I16
                        || rt == RT_U32 || rt == RT_I32)
                    {
                        i64 sz = (rt == RT_U8 || rt == RT_I8) ? 1
                               : (rt == RT_U16 || rt == RT_I16) ? 2 : 4;
                        bool sext = (rt == RT_I8 || rt == RT_I16 || rt == RT_I32);
                        emit_canonicalize_reg(&cb, g, sz, sext);
                    }
                    vs.cur = vval_gpr(g);
                }
                else if (rt == RT_U8 || rt == RT_I8 || rt == RT_U16 || rt == RT_I16
                         || rt == RT_U32 || rt == RT_I32)
                {
                    i64 sz = (rt == RT_U8 || rt == RT_I8) ? 1
                           : (rt == RT_U16 || rt == RT_I16) ? 2 : 4;
                    bool sext = (rt == RT_I8 || rt == RT_I16 || rt == RT_I32);
                    if (vs.cur.kind == VK_IMM)
                    {
                        i64 v = vs.cur.imm;
                        if (rt == RT_U8)
                        {
                            v = (i64)(u8)v;
                        }
                        else if (rt == RT_I8)
                        {
                            v = (i64)(i8)v;
                        }
                        else if (rt == RT_U16)
                        {
                            v = (i64)(u16)v;
                        }
                        else if (rt == RT_I16)
                        {
                            v = (i64)(i16)v;
                        }
                        else if (rt == RT_U32)
                        {
                            v = (i64)(u32)v;
                        }
                        else if (rt == RT_I32)
                        {
                            v = (i64)(i32)v;
                        }
                        vs.cur.imm = v;
                    }
                    else
                    {
                        vval_t g = vs_materialize_gpr(&vs, &cb, vs.cur, true);
                        emit_canonicalize_reg(&cb, g.reg, sz, sext);
                        vs.cur = g;
                    }
                }
            }
            break;
        }

        case IC_CALL_INDIRECT2:
        {
            vs_spill_stk(&vs, &cb);
            vs_clear_cur(&vs);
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
            emit_load_mem(&cb, 0, 0);
            emit_test_rr(&cb, 0);
            i32 skip_call = emit_jcc(&cb, 0x04);
            emit_call_reg(&cb, 0);
            patch_jmp(&cb, skip_call);
            if (argc > 6)
            {
                emit_add_rsp_imm(&cb, (i32)((argc + argc - 6) * 8));
            }
            vs_init(&vs);
            vs.gpr_ref[0] = 1;
            vs.cur = vval_gpr(0);
            break;
        }

        case IC_LOAD_ARG:
        {
            i32 idx = (i32)(node->ic_data & 0xFFFFFFFF);
            i32 offset = (i32)(node->ic_data >> 32);
            const pin_entry_t *pe = pin_find(&pins, offset);
            if (pe)
            {
                if (pe->is_xmm)
                {
                    if (idx < 6)
                    {
                        emit_mov_xmm_gpr(&cb, pe->reg, arg_regs[idx], pe->is_f32);
                    }
                    else
                    {
                        emit_movf_load_disp(&cb, pe->reg, 5, 16 + (idx - 6) * 8, pe->is_f32);
                    }
                }
                else
                {
                    if (idx < 6)
                    {
                        emit_mov_rr(&cb, pe->reg, arg_regs[idx]);
                    }
                    else
                    {
                        emit_load_rbp(&cb, pe->reg, 16 + (idx - 6) * 8);
                    }
                    emit_canonicalize_reg(&cb, pe->reg, pe->sz, pe->sext);
                }
            }
            else if (idx < 6)
            {
                emit_store_rbp(&cb, arg_regs[idx], offset);
            }
            else
            {
                emit_load_rbp(&cb, 0, 16 + (idx - 6) * 8);
                emit_store_rbp(&cb, 0, offset);
            }
            break;
        }

        case IC_AND_AND:
        case IC_OR_OR:
            break;

        case IC_ASM:
        {
            vs_spill_stk(&vs, &cb);
            vs_to_rax(&vs, &cb);
            u8 *bytes = (u8 *)(uintptr_t)node->ic_data;
            u32 len = node->ic_flags;
            for (u32 i = 0; i < len; i++)
            {
                emit8(&cb, bytes[i]);
            }
            vs_init(&vs);
            vs.gpr_ref[0] = 1;
            vs.cur = vval_gpr(0);
            break;
        }

        case IC_VA_START:
        {
            vs_spill_stk(&vs, &cb);
            vs_clear_cur(&vs);
            i32 save_off = (i32)(node->ic_data & 0xFFFFFFFF);
            i32 pos_off  = (i32)(node->ic_data >> 32);
            u32 init_pos = node->ic_flags;
            for (i32 i = 0; i < 6; i++)
            {
                emit_store_rbp(&cb, arg_regs[i], save_off + i * 8);
            }
            emit_load_imm(&cb, 0, (i64)init_pos);
            emit_store_rbp(&cb, 0, pos_off);
            break;
        }

        case IC_VA_ARG:
        {
            vs_spill_stk(&vs, &cb);
            vs_clear_cur(&vs);
            i32 pos_off  = (i32)(node->ic_data & 0xFFFFFFFF);
            i32 save_off = (i32)(node->ic_data >> 32);
            emit_load_rbp(&cb, 1, pos_off);
            emit_lea_rbp(&cb, 0, save_off);
            emit8(&cb, 0x48); emit8(&cb, 0x8B); emit8(&cb, 0x04); emit8(&cb, 0xC8);
            emit_load_rbp(&cb, 1, pos_off);
            emit8(&cb, 0x48); emit8(&cb, 0xFF); emit8(&cb, 0xC1);
            emit_store_rbp(&cb, 1, pos_off);
            vs_init(&vs);
            vs.gpr_ref[0] = 1;
            vs.cur = vval_gpr(0);
            break;
        }

        case IC_VA_LIST_PTR:
        {
            i32 save_off = (i32)(node->ic_data & 0xFFFFFFFF);
            u32 arg_cnt  = (u32)(node->ic_data >> 32);
            i32 first_va_off = save_off + (i32)(arg_cnt * 8);
            vs_set_cur(&vs, vval_addr_disp(5, first_va_off, true));
            break;
        }

        case IC_NOP1:
            emit8(&cb, 0x90);
            break;

        case IC_END_EXP:
            vs_clear_cur(&vs);
            break;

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

    void *exe = (0);
    if (heap)
    {
        exe = code_alloc(heap, (u32)cb.len);
        for (u32 fi = 0; fi < call_fixup_cnt; fi++)
        {
            i64 rel = (i64)call_fixups[fi].target
                    - (i64)((u64)(uintptr_t)exe + (u64)call_fixups[fi].patch_off + 4);
            patch32(&cb, call_fixups[fi].patch_off, (i32)rel);
        }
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
