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

/* ---- register name tables ---- */

static const char *reg64_names[16] = {
    "rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
    "r8",  "r9",  "r10", "r11", "r12", "r13", "r14", "r15"
};

static const char *reg32_names[16] = {
    "eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi",
    "r8d", "r9d", "r10d","r11d","r12d","r13d","r14d","r15d"
};

static const char *reg16_names[16] = {
    "ax",  "cx",  "dx",  "bx",  "sp",  "bp",  "si",  "di",
    "r8w", "r9w", "r10w","r11w","r12w","r13w","r14w","r15w"
};

static const char *reg8_names[16] = {
    "al",  "cl",  "dl",  "bl",  "spl", "bpl", "sil", "dil",
    "r8b", "r9b", "r10b","r11b","r12b","r13b","r14b","r15b"
};

static const char *xmm_names[16] = {
    "xmm0", "xmm1", "xmm2",  "xmm3",  "xmm4",  "xmm5",  "xmm6",  "xmm7",
    "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15"
};

static const char *cc_names[16] = {
    "o",  "no", "b",  "ae", "e",  "ne", "be", "a",
    "s",  "ns", "p",  "np", "l",  "ge", "le", "g"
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

/* Check if an address falls within the task's code_heap pages (MOSL code, not C) */
static bool addr_in_code_heap(code_heap_t *ch, void *addr)
{
    u64 a = (u64)addr;
    page_node_t *pg = ch->pages;
    while (pg)
    {
        u64 base = (u64)pg->base;
        if (a >= base && a < base + pg->size)
        {
            return true;
        }
        pg = pg->next;
    }
    return false;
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

/* ---- ALU opcode name tables ---- */

static const char *alu_names_01[8] = {
    "add", "or", "adc", "sbb", "and", "sub", "xor", "cmp"
};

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

    if (!addr_in_code_heap(&t->code_heap, hf->exe_addr))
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
        (void)rex_x;

        u8 op = code[pos++];

        /* ---- PUSHFQ / POPFQ / RET ---- */
        if (op == 0x9C && !has_66 && !has_f2 && !has_f3)
        {
            print_hex_bytes(code + start, pos - start, base, start);
            printf("pushfq\n");
            last_movabs_reg = 0xFF;
            continue;
        }
        if (op == 0x9D && !has_66 && !has_f2 && !has_f3)
        {
            print_hex_bytes(code + start, pos - start, base, start);
            printf("popfq\n");
            last_movabs_reg = 0xFF;
            continue;
        }
        if (op == 0xC3)
        {
            print_hex_bytes(code + start, pos - start, base, start);
            printf("ret\n");
            last_movabs_reg = 0xFF;
            continue;
        }

        /* ---- INT3 (CC) ---- */
        if (op == 0xCC)
        {
            print_hex_bytes(code + start, pos - start, base, start);
            printf("int3\n");
            last_movabs_reg = 0xFF;
            continue;
        }

        /* ---- NOP (90) ---- */
        if (op == 0x90 && !rex_b)
        {
            print_hex_bytes(code + start, pos - start, base, start);
            printf("nop\n");
            last_movabs_reg = 0xFF;
            continue;
        }

        /* ---- CLD (FC) ---- */
        if (op == 0xFC)
        {
            print_hex_bytes(code + start, pos - start, base, start);
            printf("cld\n");
            last_movabs_reg = 0xFF;
            continue;
        }

        /* ---- REP MOVSB: F3 A4 ---- */
        if (op == 0xA4 && has_f3)
        {
            print_hex_bytes(code + start, pos - start, base, start);
            printf("rep movsb\n");
            last_movabs_reg = 0xFF;
            continue;
        }

        /* ---- PUSH reg64 (50+rd) ---- */
        if (op >= 0x50 && op <= 0x57)
        {
            u8 reg = (op - 0x50) | (rex_b ? 8 : 0);
            print_hex_bytes(code + start, pos - start, base, start);
            printf("push %s\n", reg64_names[reg]);
            last_movabs_reg = 0xFF;
            continue;
        }

        /* ---- POP reg64 (58+rd) ---- */
        if (op >= 0x58 && op <= 0x5F)
        {
            u8 reg = (op - 0x58) | (rex_b ? 8 : 0);
            print_hex_bytes(code + start, pos - start, base, start);
            printf("pop %s\n", reg64_names[reg]);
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
                printf("j%s .L%d\n", cc_names[cc_idx], tli);
            }
            else
            {
                printf("j%s 0x%08x\n", cc_names[cc_idx], target);
            }
            last_movabs_reg = 0xFF;
            continue;
        }

        /* ---- CQO: REX.W 99 ---- */
        if (op == 0x99 && rex_w)
        {
            print_hex_bytes(code + start, pos - start, base, start);
            printf("cqo\n");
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
                printf("movabs %s, 0x%llx  ; %s\n", reg64_names[reg], (unsigned long long)imm, sym);
            }
            else
            {
                printf("movabs %s, 0x%llx\n", reg64_names[reg], (unsigned long long)imm);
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
            printf("mov %s, 0x%x\n", reg32_names[reg], imm);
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
                    printf("imul %s, %s\n", reg64_names[dst], reg64_names[src]);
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
                printf("set%s %s\n", cc_names[cc_idx], reg8_names[reg]);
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
                    printf("j%s .L%d\n", cc_names[cc_idx], tli);
                }
                else
                {
                    printf("j%s 0x%08x\n", cc_names[cc_idx], target);
                }
                last_movabs_reg = 0xFF;
                continue;
            }

            /* ---- MOVZX / MOVSX / MOVSXD (0F B6/B7/BE/BF) ---- */
            if (op2 == 0xB6 || op2 == 0xB7 || op2 == 0xBE || op2 == 0xBF)
            {
                if (pos >= size) { goto unknown; }
                u8 modrm = code[pos++];
                u8 mod = modrm_mod(modrm);
                u8 dst = modrm_reg(modrm) | (rex_r ? 8 : 0);
                u8 rm = modrm_rm(modrm) | (rex_b ? 8 : 0);

                const char *mnemonic;
                const char *src_size;
                if (op2 == 0xB6) { mnemonic = "movzx"; src_size = "byte"; }
                else if (op2 == 0xB7) { mnemonic = "movzx"; src_size = "word"; }
                else if (op2 == 0xBE) { mnemonic = "movsx"; src_size = "byte"; }
                else { mnemonic = "movsx"; src_size = "word"; }

                const char *dst_name = rex_w ? reg64_names[dst] : reg32_names[dst];

                if (mod == 3)
                {
                    /* reg, reg form (canonicalize) */
                    const char *src_name;
                    if (op2 == 0xB6 || op2 == 0xBE)
                    {
                        src_name = reg8_names[rm];
                    }
                    else
                    {
                        src_name = reg16_names[rm];
                    }
                    print_hex_bytes(code + start, pos - start, base, start);
                    printf("%s %s, %s\n", mnemonic, dst_name, src_name);
                    continue;
                }
                else if (mod == 2 && rm == 5)
                {
                    /* [rbp+disp32] */
                    if (pos + 4 > size) { goto unknown; }
                    i32 disp = read_i32(code + pos);
                    pos += 4;
                    print_hex_bytes(code + start, pos - start, base, start);
                    printf("%s %s, %s [rbp%+d]%s\n", mnemonic, dst_name, src_size, disp, var_ann(hf->dbg, disp));
                    continue;
                }
                else if (mod == 0)
                {
                    /* [reg] */
                    print_hex_bytes(code + start, pos - start, base, start);
                    printf("%s %s, %s [%s]\n", mnemonic, dst_name, src_size, reg64_names[rm]);
                    continue;
                }
                goto unknown;
            }

            /* ---- SSE2: 66 0F 2E (UCOMISD) ---- */
            if (op2 == 0x2E && has_66 && !has_f2)
            {
                if (pos >= size) { goto unknown; }
                u8 modrm = code[pos++];
                u8 dst = modrm_reg(modrm) | (rex_r ? 8 : 0);
                u8 src = modrm_rm(modrm) | (rex_b ? 8 : 0);
                print_hex_bytes(code + start, pos - start, base, start);
                printf("ucomisd %s, %s\n", xmm_names[dst], xmm_names[src]);
                continue;
            }

            /* ---- SSE2: 66 0F 6E (MOVQ xmm, reg64) ---- */
            if (op2 == 0x6E && has_66 && rex_w)
            {
                if (pos >= size) { goto unknown; }
                u8 modrm = code[pos++];
                u8 dst = modrm_reg(modrm) | (rex_r ? 8 : 0);
                u8 src = modrm_rm(modrm) | (rex_b ? 8 : 0);
                print_hex_bytes(code + start, pos - start, base, start);
                printf("movq %s, %s\n", xmm_names[dst], reg64_names[src]);
                continue;
            }

            /* ---- SSE2: 66 0F 7E (MOVQ reg64, xmm) ---- */
            if (op2 == 0x7E && has_66 && rex_w)
            {
                if (pos >= size) { goto unknown; }
                u8 modrm = code[pos++];
                u8 src = modrm_reg(modrm) | (rex_r ? 8 : 0);
                u8 dst = modrm_rm(modrm) | (rex_b ? 8 : 0);
                print_hex_bytes(code + start, pos - start, base, start);
                printf("movq %s, %s\n", reg64_names[dst], xmm_names[src]);
                continue;
            }

            /* ---- F2 0F xx (SSE2 scalar double) ---- */
            if (has_f2)
            {
                /* ADDSD/SUBSD/MULSD/DIVSD xmm, xmm */
                if (op2 == 0x58 || op2 == 0x5C || op2 == 0x59 || op2 == 0x5E)
                {
                    if (pos >= size) { goto unknown; }
                    u8 modrm = code[pos++];
                    u8 dst = modrm_reg(modrm) | (rex_r ? 8 : 0);
                    u8 src = modrm_rm(modrm) | (rex_b ? 8 : 0);
                    const char *mn;
                    if (op2 == 0x58) { mn = "addsd"; }
                    else if (op2 == 0x5C) { mn = "subsd"; }
                    else if (op2 == 0x59) { mn = "mulsd"; }
                    else { mn = "divsd"; }
                    print_hex_bytes(code + start, pos - start, base, start);
                    printf("%s %s, %s\n", mn, xmm_names[dst], xmm_names[src]);
                    continue;
                }

                /* CVTSI2SD xmm, reg64: F2 REX.W 0F 2A */
                if (op2 == 0x2A && rex_w)
                {
                    if (pos >= size) { goto unknown; }
                    u8 modrm = code[pos++];
                    u8 dst = modrm_reg(modrm) | (rex_r ? 8 : 0);
                    u8 src = modrm_rm(modrm) | (rex_b ? 8 : 0);
                    print_hex_bytes(code + start, pos - start, base, start);
                    printf("cvtsi2sd %s, %s\n", xmm_names[dst], reg64_names[src]);
                    continue;
                }

                /* CVTTSD2SI reg64, xmm: F2 REX.W 0F 2C */
                if (op2 == 0x2C && rex_w)
                {
                    if (pos >= size) { goto unknown; }
                    u8 modrm = code[pos++];
                    u8 dst = modrm_reg(modrm) | (rex_r ? 8 : 0);
                    u8 src = modrm_rm(modrm) | (rex_b ? 8 : 0);
                    print_hex_bytes(code + start, pos - start, base, start);
                    printf("cvttsd2si %s, %s\n", reg64_names[dst], xmm_names[src]);
                    continue;
                }

                /* MOVSD [rbp+disp32], xmm: F2 0F 11 ModRM(10,xmm,5) disp32 */
                if (op2 == 0x11)
                {
                    if (pos >= size) { goto unknown; }
                    u8 modrm = code[pos++];
                    u8 mod = modrm_mod(modrm);
                    u8 src = modrm_reg(modrm) | (rex_r ? 8 : 0);
                    u8 rm = modrm_rm(modrm) | (rex_b ? 8 : 0);
                    if (mod == 2 && (rm & 7) == 5)
                    {
                        if (pos + 4 > size) { goto unknown; }
                        i32 disp = read_i32(code + pos);
                        pos += 4;
                        print_hex_bytes(code + start, pos - start, base, start);
                        printf("movsd qword [rbp%+d], %s%s\n", disp, xmm_names[src], var_ann(hf->dbg, disp));
                        continue;
                    }
                    else if (mod == 0)
                    {
                        print_hex_bytes(code + start, pos - start, base, start);
                        printf("movsd qword [%s], %s\n", reg64_names[rm], xmm_names[src]);
                        continue;
                    }
                    goto unknown;
                }

                /* MOVSD xmm, [rbp+disp32]: F2 0F 10 ModRM(10,xmm,5) disp32 */
                if (op2 == 0x10)
                {
                    if (pos >= size) { goto unknown; }
                    u8 modrm = code[pos++];
                    u8 mod = modrm_mod(modrm);
                    u8 dst = modrm_reg(modrm) | (rex_r ? 8 : 0);
                    u8 rm = modrm_rm(modrm) | (rex_b ? 8 : 0);
                    if (mod == 2 && (rm & 7) == 5)
                    {
                        if (pos + 4 > size) { goto unknown; }
                        i32 disp = read_i32(code + pos);
                        pos += 4;
                        print_hex_bytes(code + start, pos - start, base, start);
                        printf("movsd %s, qword [rbp%+d]%s\n", xmm_names[dst], disp, var_ann(hf->dbg, disp));
                        continue;
                    }
                    else if (mod == 0)
                    {
                        print_hex_bytes(code + start, pos - start, base, start);
                        printf("movsd %s, qword [%s]\n", xmm_names[dst], reg64_names[rm]);
                        continue;
                    }
                    goto unknown;
                }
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
                const char **tbl = rex_w ? reg64_names : reg32_names;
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
                    printf("%s %s, %s\n", alu_names_01[alu], reg64_names[dst], reg64_names[src]);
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
                printf("%s %s, 0x%x\n", alu_names_01[ext], reg64_names[rm], (u32)imm);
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
                printf("%s %s, 0x%x\n", alu_names_01[ext], reg64_names[rm], (u32)(u8)imm);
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
                printf("mov %s, 0x%x\n", reg64_names[dst], (u32)imm);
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
                printf("movsxd %s, %s\n", reg64_names[dst], reg32_names[rm]);
                continue;
            }
            else if (mod == 2 && (rm & 7) == 5)
            {
                if (pos + 4 > size) { goto unknown; }
                i32 disp = read_i32(code + pos);
                pos += 4;
                print_hex_bytes(code + start, pos - start, base, start);
                printf("movsxd %s, dword [rbp%+d]%s\n", reg64_names[dst], disp, var_ann(hf->dbg, disp));
                continue;
            }
            else if (mod == 0)
            {
                print_hex_bytes(code + start, pos - start, base, start);
                printf("movsxd %s, dword [%s]\n", reg64_names[dst], reg64_names[rm]);
                continue;
            }
            goto unknown;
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
                printf("%s %s\n", mn, reg64_names[rm]);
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

            /* INC/DEC [reg64] or reg64 */
            if (ext == 0 || ext == 1)
            {
                const char *mn = (ext == 0) ? "inc" : "dec";
                if (mod == 3)
                {
                    print_hex_bytes(code + start, pos - start, base, start);
                    printf("%s %s\n", mn, rex_w ? reg64_names[rm] : reg32_names[rm]);
                    continue;
                }
                else if (mod == 0)
                {
                    print_hex_bytes(code + start, pos - start, base, start);
                    printf("%s qword [%s]\n", mn, reg64_names[rm]);
                    continue;
                }
                goto unknown;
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
                        printf("call %s  ; %s\n", reg64_names[rm], sym);
                    }
                    else
                    {
                        printf("call %s\n", reg64_names[rm]);
                    }
                }
                else
                {
                    printf("call %s\n", reg64_names[rm]);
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
                printf("%s %s, cl\n", mn, reg64_names[rm]);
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

            const char **reg_tbl;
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
                reg_tbl = reg64_names;
                size_hint = "qword";
            }
            else
            {
                reg_tbl = reg32_names;
                size_hint = "dword";
            }

            if (is_lea)
            {
                reg_tbl = reg64_names;
                size_hint = "";
            }

            /* ModRM(11, reg, rm) -- register to register */
            if (mod == 3 && !is_lea)
            {
                if (is_store)
                {
                    print_hex_bytes(code + start, pos - start, base, start);
                    printf("mov %s, %s\n", reg_tbl[rm], reg_tbl[reg]);
                }
                else
                {
                    print_hex_bytes(code + start, pos - start, base, start);
                    printf("mov %s, %s\n", reg_tbl[reg], reg_tbl[rm]);
                }
                continue;
            }

            /* ModRM(10, reg, 5) -- [rbp+disp32] */
            if (mod == 2 && (rm & 7) == 5)
            {
                if (pos + 4 > size) { goto unknown; }
                i32 disp = read_i32(code + pos);
                pos += 4;
                const char *va = var_ann(hf->dbg, disp);
                print_hex_bytes(code + start, pos - start, base, start);
                if (is_lea)
                {
                    printf("lea %s, [rbp%+d]%s\n", reg64_names[reg], disp, va);
                }
                else if (is_store)
                {
                    printf("mov %s [rbp%+d], %s%s\n", size_hint, disp, reg_tbl[reg], va);
                }
                else
                {
                    printf("mov %s, %s [rbp%+d]%s\n", reg_tbl[reg], size_hint, disp, va);
                }
                last_movabs_reg = 0xFF;
                continue;
            }

            /* ModRM(00, reg, rm) -- [reg] */
            if (mod == 0)
            {
                /* SIB byte check: rm==4 means SIB follows */
                if ((rm & 7) == 4)
                {
                    if (pos >= size) { goto unknown; }
                    u8 sib = code[pos++];
                    u8 scale = 1 << ((sib >> 6) & 3);
                    u8 idx = ((sib >> 3) & 7) | (rex_x ? 8 : 0);
                    u8 sib_base = (sib & 7) | (rex_b ? 8 : 0);
                    print_hex_bytes(code + start, pos - start, base, start);
                    if (is_lea)
                    {
                        printf("lea %s, [%s+%s*%u]\n", reg64_names[reg],
                               reg64_names[sib_base], reg64_names[idx], scale);
                    }
                    else if (is_store)
                    {
                        printf("mov %s [%s+%s*%u], %s\n", size_hint,
                               reg64_names[sib_base], reg64_names[idx], scale,
                               reg_tbl[reg]);
                    }
                    else
                    {
                        printf("mov %s, %s [%s+%s*%u]\n", reg_tbl[reg], size_hint,
                               reg64_names[sib_base], reg64_names[idx], scale);
                    }
                    continue;
                }

                print_hex_bytes(code + start, pos - start, base, start);
                if (is_lea)
                {
                    printf("lea %s, [%s]\n", reg64_names[reg], reg64_names[rm]);
                }
                else if (is_store)
                {
                    printf("mov %s [%s], %s\n", size_hint, reg64_names[rm], reg_tbl[reg]);
                }
                else
                {
                    printf("mov %s, %s [%s]\n", reg_tbl[reg], size_hint, reg64_names[rm]);
                }
                continue;
            }

            /* ModRM(10, reg, rm) with rm != 5 -- [reg+disp32] */
            if (mod == 2)
            {
                if (pos + 4 > size) { goto unknown; }
                i32 disp = read_i32(code + pos);
                pos += 4;
                print_hex_bytes(code + start, pos - start, base, start);
                if (is_lea)
                {
                    printf("lea %s, [%s%+d]\n", reg64_names[reg], reg64_names[rm], disp);
                }
                else if (is_store)
                {
                    printf("mov %s [%s%+d], %s\n", size_hint, reg64_names[rm], disp, reg_tbl[reg]);
                }
                else
                {
                    printf("mov %s, %s [%s%+d]\n", reg_tbl[reg], size_hint, reg64_names[rm], disp);
                }
                continue;
            }

            goto unknown;
        }

        /* ---- unknown byte fallback ---- */
unknown:
        pos = start + 1;
        print_hex_bytes(code + start, 1, base, start);
        printf(".db 0x%02x\n", code[start]);
    }

    printf("--- end ---\n");
}
