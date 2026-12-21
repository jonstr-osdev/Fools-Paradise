/*************************************************************************************//*
/
/ JON-STR 12-03-2026
/  - x86_64 disassembler for JIT code -- register tables, ModRM/SIB decode, variable annotations
/
*//*************************************************************************************/

#include "lang/lang.h"
#include "task/task.h"
#include "mm/code_heap.h"
#include "video/console.h"
#include "stdlib/stdio.h"
#include "stdlib/string.h"

/* ---- register name tables (reg64/reg32/cc/alu shared via lang.h) ---- */

static const char *const reg16_names[16] = {
    "ax",  "cx",  "dx",  "bx",  "sp",  "bp",  "si",  "di",
    "r8w", "r9w", "r10w","r11w","r12w","r13w","r14w","r15w"
};

static const char *const reg8_names[16] = {
    "al",  "cl",  "dl",  "bl",  "spl", "bpl", "sil", "dil",
    "r8b", "r9b", "r10b","r11b","r12b","r13b","r14b","r15b"
};

static const char *const xmm_names[16] = {
    "xmm0", "xmm1", "xmm2",  "xmm3",  "xmm4",  "xmm5",  "xmm6",  "xmm7",
    "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15"
};

/* ---- helpers ---- */

static inline u8 modrm_mod(u8 b) { return (b >> 6) & 3; }
static inline u8 modrm_reg(u8 b) { return (b >> 3) & 7; }
static inline u8 modrm_rm(u8 b)  { return b & 7; }

static inline i32 read_i32(const u8 *p)
{
    return (i32)((u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24));
}

static inline u32 read_u32(const u8 *p)
{
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static inline u64 read_u64(const u8 *p)
{
    u64 lo = read_u32(p);
    u64 hi = read_u32(p + 4);
    return lo | (hi << 32);
}

/* Print hex bytes for the current instruction */
static void print_hex_bytes(const u8 *start, u32 len, u64 base_addr, u32 offset)
{
    printf("  %08x:  ", offset);
    for (u32 i = 0; i < len; i++)
    {
        printf("%02x ", start[i]);
    }
    /* pad to 12 bytes column width */
    for (u32 i = len; i < 12; i++)
    {
        printf("   ");
    }
}

/* Map primary opcode to ALU operation index for REX.W xx ModRM(11,...) forms */
static int alu_op_from_primary(u8 op)
{
    switch (op)
    {
        case 0x01: return 0;  /* add */
        case 0x09: return 1;  /* or  */
        case 0x21: return 4;  /* and */
        case 0x29: return 5;  /* sub */
        case 0x31: return 6;  /* xor */
        case 0x39: return 7;  /* cmp */
        default:   return -1;
    }
}

/* ---- variable name annotation for [rbp+disp] operands ---- */

static char _var_buf[80];

static const char *var_ann(debug_info_t *dbg, i32 disp)
{
    if (dbg)
    {
        for (u32 i = 0; i < dbg->var_count; i++)
        {
            if ((i32)dbg->vars[i].rbp_offset == disp)
            {
                snprintf(_var_buf, sizeof(_var_buf), "  ; %s", dbg->vars[i].name);
                return _var_buf;
            }
        }
    }
    return "";
}

/* ---- ModRM/SIB/disp effective address formatting ---- */

static bool format_modrm_ea(const u8 *code, u32 size, u32 *pos,
                            u8 modrm, bool rex_x, bool rex_b,
                            debug_info_t *dbg, char *buf, size_t buf_sz,
                            const char **ann_out)
{
    u8 mod = modrm_mod(modrm);
    u8 rm_low = modrm_rm(modrm);
    u8 rm = rm_low | (rex_b ? 8 : 0);
    *ann_out = "";

    if (mod == 3)
    {
        return false;
    }

    bool has_sib = (rm_low == 4);
    u8 sib_base = rm;
    u8 sib_idx = 4;
    u8 sib_scale = 1;

    if (has_sib)
    {
        if (*pos >= size)
        {
            return false;
        }
        u8 sib = code[(*pos)++];
        sib_scale = (u8)(1u << ((sib >> 6) & 3));
        sib_idx = ((sib >> 3) & 7) | (rex_x ? 8 : 0);
        sib_base = (sib & 7) | (rex_b ? 8 : 0);
    }

    bool has_disp = false;
    i32 disp = 0;

    if (mod == 1)
    {
        if (*pos >= size)
        {
            return false;
        }
        disp = (i8)code[(*pos)++];
        has_disp = true;
    }
    else if (mod == 2)
    {
        if (*pos + 4 > size)
        {
            return false;
        }
        disp = read_i32(code + *pos);
        *pos += 4;
        has_disp = true;
    }
    else if (mod == 0 && (sib_base & 7) == 5)
    {
        if (*pos + 4 > size)
        {
            return false;
        }
        disp = read_i32(code + *pos);
        *pos += 4;
        if (!has_sib)
        {
            snprintf(buf, buf_sz, "[rip%+d]", disp);
        }
        else if (sib_idx == 4)
        {
            snprintf(buf, buf_sz, "[0x%x]", (u32)disp);
        }
        else
        {
            snprintf(buf, buf_sz, "[%s*%u%+d]", g_x86_reg64_names[sib_idx], sib_scale, disp);
        }
        return true;
    }

    if (has_sib)
    {
        if (sib_idx == 4)
        {
            if (has_disp)
            {
                snprintf(buf, buf_sz, "[%s%+d]", g_x86_reg64_names[sib_base], disp);
            }
            else
            {
                snprintf(buf, buf_sz, "[%s]", g_x86_reg64_names[sib_base]);
            }
        }
        else
        {
            if (has_disp)
            {
                snprintf(buf, buf_sz, "[%s+%s*%u%+d]", g_x86_reg64_names[sib_base],
                         g_x86_reg64_names[sib_idx], sib_scale, disp);
            }
            else
            {
                snprintf(buf, buf_sz, "[%s+%s*%u]", g_x86_reg64_names[sib_base],
                         g_x86_reg64_names[sib_idx], sib_scale);
            }
        }
    }
    else if (has_disp)
    {
        snprintf(buf, buf_sz, "[%s%+d]", g_x86_reg64_names[rm], disp);
        if (rm == 5)
        {
            *ann_out = var_ann(dbg, disp);
        }
    }
    else
    {
        snprintf(buf, buf_sz, "[%s]", g_x86_reg64_names[rm]);
    }
    return true;
}

/* ---- label offset lookup ---- */

static i32 find_label_idx(u32 *offsets, u32 count, u32 offset)
{
    for (u32 i = 0; i < count; i++)
    {
        if (offsets[i] == offset)
        {
            return (i32)i;
        }
    }
    return -1;
}

/* ---- main decode loop ---- */

void disasm(const char *name)
{
    if (!name || !*name)
    {
        con_puts("disasm: no function name given\n");
        return;
    }

    task_t *t = task_current();
    hash_fun_t *hf = (hash_fun_t *)hash_find(name, t->ht, HTT_FUN);
    if (!hf)
    {
        printf("disasm: '%s' not found\n", name);
        return;
    }

    if (!hf->exe_addr)
    {
        printf("disasm: '%s' has no compiled code (exe_addr is null)\n", name);
        return;
    }

    if (hf->flags & Cf_EXTERN)
    {
        printf("disasm: '%s' is a forward declaration (no body)\n", name);
        return;
    }

    if (!code_heap_contains(&t->code_heap, (uint64_t)(uintptr_t)hf->exe_addr))
    {
        printf("disasm: '%s' at %p is not MOSL code (not in code_heap)\n",
               name, hf->exe_addr);
        return;
    }

    if (hf->code_size == 0)
    {
        printf("disasm: '%s' has code_size 0 (empty function)\n", name);
        return;
    }

    u8 *code = (u8 *)hf->exe_addr;
    u32 size = hf->code_size;
    u64 base = (u64)code;

    printf("--- disasm: %s (%u bytes at %p) ---\n", name, size, hf->exe_addr);

    u32 *lbl_offs = hf->label_offsets;
    u32  lbl_cnt  = hf->label_count;

    u64 last_movabs_val = 0;
    u8  last_movabs_reg = 0xFF;

    u32 pos = 0;
    while (pos < size)
    {
        /* ---- synthetic label output ---- */
        i32 li = find_label_idx(lbl_offs, lbl_cnt, pos);
        if (li >= 0)
        {
            printf(".L%d:\n", li);
        }

        u32 start = pos;

        /* ---- prefix scan ---- */
        u8 rex = 0;
        bool has_66 = false;
        bool has_f2 = false;
        bool has_f3 = false;
        bool has_gs = false;

        while (pos < size)
        {
            u8 b = code[pos];
            if (b == 0x66)
            {
                has_66 = true;
                pos++;
            }
            else if (b == 0x65)
            {
                has_gs = true;
                pos++;
            }
            else if (b == 0xF2)
            {
                has_f2 = true;
                pos++;
            }
            else if (b == 0xF3)
            {
                has_f3 = true;
                pos++;
            }
            else if ((b & 0xF0) == 0x40)
            {
                rex = b;
                pos++;
            }
            else
            {
                break;
            }
        }

        if (pos >= size)
        {
            print_hex_bytes(code + start, pos - start, base, start);
            printf(".db ...\n");
            break;
        }

        bool rex_w = (rex & 0x08) != 0;
        bool rex_r = (rex & 0x04) != 0;
        bool rex_x = (rex & 0x02) != 0;
        bool rex_b = (rex & 0x01) != 0;

        u8 op = code[pos++];

        /* ---- Single-byte / zero-operand table (PUSHFQ/POPFQ/RET/INT3/NOP/CLD/REP MOVSB/CQO) ---- */
        {
            static const struct { u8 op; u8 req; const char *mnem; } zero_ops[] = {
                { 0x9C, 1, "pushfq"    },
                { 0x9D, 1, "popfq"     },
                { 0xC3, 0, "ret"       },
                { 0xCC, 0, "int3"      },
                { 0x90, 2, "nop"       },
                { 0xFC, 0, "cld"       },
                { 0xA4, 4, "rep movsb" },
                { 0x99, 8, "cqo"       },
            };
            bool matched_zero = false;
            for (u32 zi = 0; zi < sizeof(zero_ops) / sizeof(zero_ops[0]); zi++)
            {
                if (op != zero_ops[zi].op)
                {
                    continue;
                }
                u8 req = zero_ops[zi].req;
                if ((req == 1 && (has_66 || has_f2 || has_f3))
                    || (req == 2 && rex_b)
                    || (req == 4 && !has_f3)
                    || (req == 8 && !rex_w))
                {
                    continue;
                }
                print_hex_bytes(code + start, pos - start, base, start);
                printf("%s\n", zero_ops[zi].mnem);
                last_movabs_reg = 0xFF;
                matched_zero = true;
                break;
            }
            if (matched_zero)
            {
                continue;
            }
        }

        /* ---- PUSH / POP reg64 (50-5F) ---- */
        if (op >= 0x50 && op <= 0x5F)
        {
            u8 reg = (op & 7) | (rex_b ? 8 : 0);
            print_hex_bytes(code + start, pos - start, base, start);
            printf("%s %s\n", (op < 0x58) ? "push" : "pop", g_x86_reg64_names[reg]);
            last_movabs_reg = 0xFF;
            continue;
        }

        /* ---- Short Jcc rel8: 70-7F cc rel8 ---- */
        if (op >= 0x70 && op <= 0x7F)
        {
            if (pos >= size) { goto unknown; }
            i8 rel = (i8)code[pos++];
            u32 target = pos + (u32)(i32)rel;
            u8 cc_idx = op & 0x0F;
            print_hex_bytes(code + start, pos - start, base, start);
            i32 tli = find_label_idx(lbl_offs, lbl_cnt, target);
            if (tli >= 0)
            {
                printf("j%s .L%d\n", g_x86_cc_names[cc_idx], tli);
            }
            else
            {
                printf("j%s 0x%08x\n", g_x86_cc_names[cc_idx], target);
            }
            last_movabs_reg = 0xFF;
            continue;
        }

        /* ---- MOV r8, imm8 (B0-B7) ---- */
        if (op >= 0xB0 && op <= 0xB7)
        {
            u8 reg = (op - 0xB0) | (rex_b ? 8 : 0);
            if (pos >= size) { goto unknown; }
            u8 imm = code[pos++];
            print_hex_bytes(code + start, pos - start, base, start);
            printf("mov %s, 0x%02x\n", reg8_names[reg], imm);
            last_movabs_reg = 0xFF;
            continue;
        }

        /* ---- MOV reg64, imm64 (REX.W B8+rd imm64) ---- */
        if (op >= 0xB8 && op <= 0xBF && rex_w)
        {
            u8 reg = (op - 0xB8) | (rex_b ? 8 : 0);
            if (pos + 8 > size) { goto unknown; }
            u64 imm = read_u64(code + pos);
            pos += 8;
            print_hex_bytes(code + start, pos - start, base, start);
            const char *sym = hash_reverse_lookup((void *)imm, t->ht);
            if (sym)
            {
                printf("movabs %s, 0x%llx  ; %s\n", g_x86_reg64_names[reg], (unsigned long long)imm, sym);
            }
            else
            {
                printf("movabs %s, 0x%llx\n", g_x86_reg64_names[reg], (unsigned long long)imm);
            }
            last_movabs_val = imm;
            last_movabs_reg = reg;
            continue;
        }

        /* ---- MOV reg32, imm32 (B8+rd imm32, no REX.W) ---- */
        if (op >= 0xB8 && op <= 0xBF && !rex_w)
        {
            u8 reg = (op - 0xB8) | (rex_b ? 8 : 0);
            if (pos + 4 > size) { goto unknown; }
            u32 imm = read_u32(code + pos);
            pos += 4;
            print_hex_bytes(code + start, pos - start, base, start);
            printf("mov %s, 0x%x\n", g_x86_reg32_names[reg], imm);
            last_movabs_reg = 0xFF;
            continue;
        }

        /* ---- Two-byte opcode escape (0F xx) ---- */
        if (op == 0x0F)
        {
            if (pos >= size) { goto unknown; }
            u8 op2 = code[pos++];

            /* ---- IMUL reg64, reg64: REX.W 0F AF ModRM(11,...) ---- */
            if (op2 == 0xAF && rex_w)
            {
                if (pos >= size) { goto unknown; }
                u8 modrm = code[pos++];
                if (modrm_mod(modrm) == 3)
                {
                    u8 dst = modrm_reg(modrm) | (rex_r ? 8 : 0);
                    u8 src = modrm_rm(modrm) | (rex_b ? 8 : 0);
                    print_hex_bytes(code + start, pos - start, base, start);
                    printf("imul %s, %s\n", g_x86_reg64_names[dst], g_x86_reg64_names[src]);
                    continue;
                }
                goto unknown;
            }

            /* ---- SETcc al: 0F 9x cc ---- */
            if (op2 >= 0x90 && op2 <= 0x9F && !has_66 && !has_f2 && !has_f3)
            {
                if (pos >= size) { goto unknown; }
                u8 modrm = code[pos++];
                u8 cc_idx = op2 & 0x0F;
                u8 reg = modrm_rm(modrm) | (rex_b ? 8 : 0);
                print_hex_bytes(code + start, pos - start, base, start);
                printf("set%s %s\n", g_x86_cc_names[cc_idx], reg8_names[reg]);
                continue;
            }

            /* ---- Jcc rel32: 0F 8x cc rel32 ---- */
            if (op2 >= 0x80 && op2 <= 0x8F)
            {
                if (pos + 4 > size) { goto unknown; }
                i32 rel = read_i32(code + pos);
                pos += 4;
                u32 target = pos + (u32)rel;
                u8 cc_idx = op2 & 0x0F;
                print_hex_bytes(code + start, pos - start, base, start);
                i32 tli = find_label_idx(lbl_offs, lbl_cnt, target);
                if (tli >= 0)
                {
                    printf("j%s .L%d\n", g_x86_cc_names[cc_idx], tli);
                }
                else
                {
                    printf("j%s 0x%08x\n", g_x86_cc_names[cc_idx], target);
                }
                last_movabs_reg = 0xFF;
                continue;
            }

            /* ---- MOVZX / MOVSX (0F B6/B7/BE/BF) ---- */
            if (op2 == 0xB6 || op2 == 0xB7 || op2 == 0xBE || op2 == 0xBF)
            {
                if (pos >= size) { goto unknown; }
                u8 modrm = code[pos++];
                u8 mod = modrm_mod(modrm);
                u8 dst = modrm_reg(modrm) | (rex_r ? 8 : 0);
                u8 rm = modrm_rm(modrm) | (rex_b ? 8 : 0);

                bool is_byte_src = (op2 == 0xB6 || op2 == 0xBE);
                const char *mnemonic = (op2 == 0xB6 || op2 == 0xB7) ? "movzx" : "movsx";
                const char *src_size = is_byte_src ? "byte" : "word";
                const char *dst_name = rex_w ? g_x86_reg64_names[dst] : g_x86_reg32_names[dst];

                if (mod == 3)
                {
                    const char *src_name = is_byte_src ? reg8_names[rm] : reg16_names[rm];
                    print_hex_bytes(code + start, pos - start, base, start);
                    printf("%s %s, %s\n", mnemonic, dst_name, src_name);
                    continue;
                }
                char ea_buf[64];
                const char *ann = "";
                if (!format_modrm_ea(code, size, &pos, modrm, rex_x, rex_b,
                                     hf->dbg, ea_buf, sizeof(ea_buf), &ann))
                {
                    goto unknown;
                }
                print_hex_bytes(code + start, pos - start, base, start);
                printf("%s %s, %s %s%s\n", mnemonic, dst_name, src_size, ea_buf, ann);
                continue;
            }

            /* ---- SSE2 66/F2 0F xx register-register table ---- */
            {
                static const struct {
                    u8          op2;
                    u8          pfx;
                    bool        need_rex_w;
                    u8          fmt; /* 0:xmm,xmm  1:xmm,gpr  2:gpr(rm),xmm(reg)  3:gpr,xmm */
                    const char *mnem;
                } sse_rr_ops[] = {
                    { 0x2E, 0x66, false, 0, "ucomisd"   },
                    { 0x6E, 0x66, true,  1, "movq"      },
                    { 0x7E, 0x66, true,  2, "movq"      },
                    { 0x58, 0xF2, false, 0, "addsd"     },
                    { 0x5C, 0xF2, false, 0, "subsd"     },
                    { 0x59, 0xF2, false, 0, "mulsd"     },
                    { 0x5E, 0xF2, false, 0, "divsd"     },
                    { 0x2A, 0xF2, true,  1, "cvtsi2sd"  },
                    { 0x2C, 0xF2, true,  3, "cvttsd2si" },
                };
                bool matched_sse = false;
                for (u32 si = 0; si < sizeof(sse_rr_ops) / sizeof(sse_rr_ops[0]); si++)
                {
                    if (op2 != sse_rr_ops[si].op2)
                    {
                        continue;
                    }
                    bool pfx_ok = (sse_rr_ops[si].pfx == 0x66) ? (has_66 && !has_f2) : has_f2;
                    if (!pfx_ok || (sse_rr_ops[si].need_rex_w && !rex_w))
                    {
                        continue;
                    }
                    if (pos >= size) { goto unknown; }
                    u8 modrm = code[pos++];
                    u8 r_reg = modrm_reg(modrm) | (rex_r ? 8 : 0);
                    u8 r_rm  = modrm_rm(modrm)  | (rex_b ? 8 : 0);
                    const char *op1, *op2_s;
                    switch (sse_rr_ops[si].fmt)
                    {
                        case 0:  op1 = xmm_names[r_reg];         op2_s = xmm_names[r_rm];         break;
                        case 1:  op1 = xmm_names[r_reg];         op2_s = g_x86_reg64_names[r_rm]; break;
                        case 2:  op1 = g_x86_reg64_names[r_rm];  op2_s = xmm_names[r_reg];        break;
                        default: op1 = g_x86_reg64_names[r_reg]; op2_s = xmm_names[r_rm];         break;
                    }
                    print_hex_bytes(code + start, pos - start, base, start);
                    printf("%s %s, %s\n", sse_rr_ops[si].mnem, op1, op2_s);
                    matched_sse = true;
                    break;
                }
                if (matched_sse)
                {
                    continue;
                }
            }

            /* ---- F2 0F 10/11 (MOVSD load/store) ---- */
            if (has_f2 && (op2 == 0x10 || op2 == 0x11))
            {
                if (pos >= size) { goto unknown; }
                u8 modrm = code[pos++];
                u8 xreg = modrm_reg(modrm) | (rex_r ? 8 : 0);
                char ea_buf[64];
                const char *ann = "";
                if (!format_modrm_ea(code, size, &pos, modrm, rex_x, rex_b,
                                     hf->dbg, ea_buf, sizeof(ea_buf), &ann))
                {
                    goto unknown;
                }
                print_hex_bytes(code + start, pos - start, base, start);
                if (op2 == 0x11)
                {
                    printf("movsd qword %s, %s%s\n", ea_buf, xmm_names[xreg], ann);
                }
                else
                {
                    printf("movsd %s, qword %s%s\n", xmm_names[xreg], ea_buf, ann);
                }
                continue;
            }

            goto unknown;
        }

        /* ---- JMP rel32: E9 rel32 ---- */
        if (op == 0xE9)
        {
            if (pos + 4 > size) { goto unknown; }
            i32 rel = read_i32(code + pos);
            pos += 4;
            u32 target = pos + (u32)rel;
            print_hex_bytes(code + start, pos - start, base, start);
            i32 tli = find_label_idx(lbl_offs, lbl_cnt, target);
            if (tli >= 0)
            {
                printf("jmp .L%d\n", tli);
            }
            else
            {
                printf("jmp 0x%08x\n", target);
            }
            last_movabs_reg = 0xFF;
            continue;
        }

        /* ---- CALL rel32: E8 rel32 ---- */
        if (op == 0xE8)
        {
            if (pos + 4 > size) { goto unknown; }
            i32 rel = read_i32(code + pos);
            pos += 4;
            u64 target = base + pos + (i64)rel;
            print_hex_bytes(code + start, pos - start, base, start);
            const char *sym = hash_reverse_lookup((void *)target, t->ht);
            if (sym)
            {
                printf("call 0x%llx  ; %s\n", (unsigned long long)target, sym);
            }
            else
            {
                printf("call 0x%llx\n", (unsigned long long)target);
            }
            last_movabs_reg = 0xFF;
            continue;
        }

        /* ---- AND rax, imm32: REX.W 25 imm32 ---- */
        if (op == 0x25 && rex_w)
        {
            if (pos + 4 > size) { goto unknown; }
            i32 imm = read_i32(code + pos);
            pos += 4;
            print_hex_bytes(code + start, pos - start, base, start);
            printf("and rax, 0x%x\n", (u32)imm);
            last_movabs_reg = 0xFF;
            continue;
        }

        /* ---- TEST reg, reg: 85 ModRM(11,...) ---- */
        if (op == 0x85)
        {
            if (pos >= size) { goto unknown; }
            u8 modrm = code[pos++];
            if (modrm_mod(modrm) == 3)
            {
                u8 src = modrm_reg(modrm) | (rex_r ? 8 : 0);
                u8 dst = modrm_rm(modrm) | (rex_b ? 8 : 0);
                const char *const *tbl = rex_w ? g_x86_reg64_names : g_x86_reg32_names;
                print_hex_bytes(code + start, pos - start, base, start);
                printf("test %s, %s\n", tbl[dst], tbl[src]);
                last_movabs_reg = 0xFF;
                continue;
            }
            goto unknown;
        }

        /* ---- ALU reg64, reg64 (01/09/21/29/31/39) ---- */
        {
            int alu = alu_op_from_primary(op);
            if (alu >= 0 && rex_w)
            {
                if (pos >= size) { goto unknown; }
                u8 modrm = code[pos++];
                if (modrm_mod(modrm) == 3)
                {
                    u8 src = modrm_reg(modrm) | (rex_r ? 8 : 0);
                    u8 dst = modrm_rm(modrm) | (rex_b ? 8 : 0);
                    print_hex_bytes(code + start, pos - start, base, start);
                    printf("%s %s, %s\n", g_x86_alu_names[alu], g_x86_reg64_names[dst], g_x86_reg64_names[src]);
                    last_movabs_reg = 0xFF;
                    continue;
                }
                goto unknown;
            }
        }

        /* ---- ALU reg64, imm32: REX.W 81 /ext ModRM(11,...) imm32 ---- */
        if (op == 0x81 && rex_w)
        {
            if (pos >= size) { goto unknown; }
            u8 modrm = code[pos++];
            u8 ext = modrm_reg(modrm);
            u8 rm = modrm_rm(modrm) | (rex_b ? 8 : 0);
            if (modrm_mod(modrm) == 3 && pos + 4 <= size)
            {
                i32 imm = read_i32(code + pos);
                pos += 4;
                print_hex_bytes(code + start, pos - start, base, start);
                printf("%s %s, 0x%x\n", g_x86_alu_names[ext], g_x86_reg64_names[rm], (u32)imm);
                last_movabs_reg = 0xFF;
                continue;
            }
            goto unknown;
        }

        /* ---- CMP dword [abs32] / gs:[disp32], imm8 (JIT break-check) ---- */
        if (op == 0x83 && !rex_w && pos + 7 <= size
            && code[pos] == 0x3C && code[pos + 1] == 0x25)
        {
            u32 disp = read_u32(code + pos + 2);
            i8 imm = (i8)code[pos + 6];
            pos += 7;
            print_hex_bytes(code + start, pos - start, base, start);
            if (has_gs)
            {
                printf("cmp dword gs:[0x%x], 0x%x\n", disp, (u32)(u8)imm);
            }
            else
            {
                printf("cmp dword [0x%x], 0x%x\n", disp, (u32)(u8)imm);
            }
            last_movabs_reg = 0xFF;
            continue;
        }

        /* ---- ALU reg64, imm8 (sign-ext): REX.W 83 /ext ModRM(11,...) imm8 ---- */
        if (op == 0x83 && rex_w)
        {
            if (pos >= size) { goto unknown; }
            u8 modrm = code[pos++];
            u8 ext = modrm_reg(modrm);
            u8 rm = modrm_rm(modrm) | (rex_b ? 8 : 0);
            if (modrm_mod(modrm) == 3 && pos < size)
            {
                i8 imm = (i8)code[pos++];
                print_hex_bytes(code + start, pos - start, base, start);
                printf("%s %s, 0x%x\n", g_x86_alu_names[ext], g_x86_reg64_names[rm], (u32)(u8)imm);
                last_movabs_reg = 0xFF;
                continue;
            }
            goto unknown;
        }

        /* ---- MOV reg64, imm32 (sign-ext): REX.W C7 /0 imm32 ---- */
        if (op == 0xC7 && rex_w)
        {
            if (pos >= size) { goto unknown; }
            u8 modrm = code[pos++];
            if (modrm_mod(modrm) == 3 && modrm_reg(modrm) == 0)
            {
                u8 dst = modrm_rm(modrm) | (rex_b ? 8 : 0);
                if (pos + 4 > size) { goto unknown; }
                i32 imm = read_i32(code + pos);
                pos += 4;
                print_hex_bytes(code + start, pos - start, base, start);
                printf("mov %s, 0x%x\n", g_x86_reg64_names[dst], (u32)imm);
                last_movabs_reg = 0xFF;
                continue;
            }
            goto unknown;
        }

        /* ---- MOVSXD reg64, reg/mem: REX.W 63 ---- */
        if (op == 0x63 && rex_w)
        {
            if (pos >= size) { goto unknown; }
            u8 modrm = code[pos++];
            u8 mod = modrm_mod(modrm);
            u8 dst = modrm_reg(modrm) | (rex_r ? 8 : 0);
            u8 rm = modrm_rm(modrm) | (rex_b ? 8 : 0);
            if (mod == 3)
            {
                print_hex_bytes(code + start, pos - start, base, start);
                printf("movsxd %s, %s\n", g_x86_reg64_names[dst], g_x86_reg32_names[rm]);
                continue;
            }
            char ea_buf[64];
            const char *ann = "";
            if (!format_modrm_ea(code, size, &pos, modrm, rex_x, rex_b,
                                 hf->dbg, ea_buf, sizeof(ea_buf), &ann))
            {
                goto unknown;
            }
            print_hex_bytes(code + start, pos - start, base, start);
            printf("movsxd %s, dword %s%s\n", g_x86_reg64_names[dst], ea_buf, ann);
            continue;
        }

        /* ---- F7 group (NEG/NOT/IDIV/DIV/TEST/MUL/IMUL): REX.W F7 /ext ---- */
        if (op == 0xF7 && rex_w)
        {
            if (pos >= size) { goto unknown; }
            u8 modrm = code[pos++];
            u8 ext = modrm_reg(modrm);
            u8 rm = modrm_rm(modrm) | (rex_b ? 8 : 0);
            if (modrm_mod(modrm) == 3)
            {
                const char *mn;
                switch (ext)
                {
                    case 2: mn = "not";  break;
                    case 3: mn = "neg";  break;
                    case 4: mn = "mul";  break;
                    case 6: mn = "div";  break;
                    case 7: mn = "idiv"; break;
                    default: goto unknown;
                }
                print_hex_bytes(code + start, pos - start, base, start);
                printf("%s %s\n", mn, g_x86_reg64_names[rm]);
                continue;
            }
            goto unknown;
        }

        /* ---- FF group (INC/DEC/CALL): REX/FF /ext ---- */
        if (op == 0xFF)
        {
            if (pos >= size) { goto unknown; }
            u8 modrm = code[pos++];
            u8 ext = modrm_reg(modrm);
            u8 mod = modrm_mod(modrm);
            u8 rm = modrm_rm(modrm) | (rex_b ? 8 : 0);

            /* INC/DEC [mem] or reg */
            if (ext == 0 || ext == 1)
            {
                const char *mn = (ext == 0) ? "inc" : "dec";
                if (mod == 3)
                {
                    print_hex_bytes(code + start, pos - start, base, start);
                    printf("%s %s\n", mn, rex_w ? g_x86_reg64_names[rm] : g_x86_reg32_names[rm]);
                    continue;
                }
                char ea_buf[64];
                const char *ann = "";
                if (!format_modrm_ea(code, size, &pos, modrm, rex_x, rex_b,
                                     hf->dbg, ea_buf, sizeof(ea_buf), &ann))
                {
                    goto unknown;
                }
                print_hex_bytes(code + start, pos - start, base, start);
                printf("%s qword %s%s\n", mn, ea_buf, ann);
                continue;
            }

            /* CALL reg64: FF /2 */
            if (ext == 2 && mod == 3)
            {
                print_hex_bytes(code + start, pos - start, base, start);
                if (rm == last_movabs_reg)
                {
                    const char *sym = hash_reverse_lookup((void *)last_movabs_val, t->ht);
                    if (sym)
                    {
                        printf("call %s  ; %s\n", g_x86_reg64_names[rm], sym);
                    }
                    else
                    {
                        printf("call %s\n", g_x86_reg64_names[rm]);
                    }
                }
                else
                {
                    printf("call %s\n", g_x86_reg64_names[rm]);
                }
                last_movabs_reg = 0xFF;
                continue;
            }
            goto unknown;
        }

        /* ---- D3 group (shifts by CL): REX.W D3 /ext ---- */
        if (op == 0xD3 && rex_w)
        {
            if (pos >= size) { goto unknown; }
            u8 modrm = code[pos++];
            u8 ext = modrm_reg(modrm);
            u8 rm = modrm_rm(modrm) | (rex_b ? 8 : 0);
            if (modrm_mod(modrm) == 3)
            {
                const char *mn;
                switch (ext)
                {
                    case 4: mn = "shl"; break;
                    case 5: mn = "shr"; break;
                    case 7: mn = "sar"; break;
                    default: goto unknown;
                }
                print_hex_bytes(code + start, pos - start, base, start);
                printf("%s %s, cl\n", mn, g_x86_reg64_names[rm]);
                continue;
            }
            goto unknown;
        }

        /* ---- MOV / LEA with ModRM (89/8B/88/8A/8D) ---- */
        if (op == 0x89 || op == 0x8B || op == 0x88 || op == 0x8A || op == 0x8D)
        {
            if (pos >= size) { goto unknown; }
            u8 modrm = code[pos++];
            u8 mod = modrm_mod(modrm);
            u8 reg = modrm_reg(modrm) | (rex_r ? 8 : 0);
            u8 rm = modrm_rm(modrm) | (rex_b ? 8 : 0);

            /* Determine size and direction */
            bool is_store = (op == 0x89 || op == 0x88);
            bool is_byte = (op == 0x88 || op == 0x8A);
            bool is_lea = (op == 0x8D);

            const char *const *reg_tbl;
            const char *size_hint;
            if (is_byte)
            {
                reg_tbl = reg8_names;
                size_hint = "byte";
            }
            else if (has_66 && !rex_w)
            {
                reg_tbl = reg16_names;
                size_hint = "word";
            }
            else if (rex_w)
            {
                reg_tbl = g_x86_reg64_names;
                size_hint = "qword";
            }
            else
            {
                reg_tbl = g_x86_reg32_names;
                size_hint = "dword";
            }

            if (is_lea)
            {
                reg_tbl = g_x86_reg64_names;
                size_hint = "";
            }

            /* ModRM(11, reg, rm) -- register to register */
            if (mod == 3 && !is_lea)
            {
                print_hex_bytes(code + start, pos - start, base, start);
                if (is_store)
                {
                    printf("mov %s, %s\n", reg_tbl[rm], reg_tbl[reg]);
                }
                else
                {
                    printf("mov %s, %s\n", reg_tbl[reg], reg_tbl[rm]);
                }
                continue;
            }

            char ea_buf[64];
            const char *ann = "";
            if (!format_modrm_ea(code, size, &pos, modrm, rex_x, rex_b,
                                 hf->dbg, ea_buf, sizeof(ea_buf), &ann))
            {
                goto unknown;
            }
            print_hex_bytes(code + start, pos - start, base, start);
            if (is_lea)
            {
                printf("lea %s, %s%s\n", g_x86_reg64_names[reg], ea_buf, ann);
            }
            else if (is_store)
            {
                printf("mov %s %s, %s%s\n", size_hint, ea_buf, reg_tbl[reg], ann);
            }
            else
            {
                printf("mov %s, %s %s%s\n", reg_tbl[reg], size_hint, ea_buf, ann);
            }
            last_movabs_reg = 0xFF;
            continue;
        }

        /* ---- unknown byte fallback ---- */
unknown:
        pos = start + 1;
        print_hex_bytes(code + start, 1, base, start);
        printf(".db 0x%02x\n", code[start]);
    }

    printf("--- end ---\n");
}
