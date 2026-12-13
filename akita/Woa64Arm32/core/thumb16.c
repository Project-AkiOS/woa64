/* 16-bit Thumb instructions (ARMv7-A ARM, A6.2). SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "arm32int.h"

/* value of PC as an operand: instruction address + 4 */
#define PCV (es->pc + 4)

static uint32_t rdreg(arm32_cpu *cpu, exec_state *es, unsigned n) { return n == 15 ? PCV : R(n); }

/* LoadWritePC semantics (interworking) */
static void load_write(arm32_cpu *cpu, exec_state *es, unsigned rt, uint32_t v) {
    if (rt == 15) bx_write_pc(cpu, es, v); else R(rt) = v;
}

arm32_event arm32_thumb16(arm32_cpu *cpu, exec_state *es, uint32_t hw, int in_it)
{
    unsigned setflags = !in_it;
    unsigned op = hw >> 10; /* 6 bits */
    unsigned c, v;
    uint32_t r;

    if ((op & 0x30) == 0x00) {               /* 00xxxx shift(imm), add, sub, mov, cmp */
        unsigned rd = hw & 7, rn = (hw >> 3) & 7, imm5 = (hw >> 6) & 31;
        switch ((hw >> 11) & 7) {
        case 0: case 1: case 2: {            /* LSL/LSR/ASR imm */
            unsigned t, n;
            decode_imm_shift((hw >> 11) & 3, imm5, &t, &n);
            r = shift_c(R(rn), t, n, flag_c(cpu), &c);
            R(rd) = r;
            if (setflags) set_nzc(cpu, r, c);
            return ARM32_EV_NONE;
        }
        case 3: {
            unsigned rm = (hw >> 6) & 7;
            uint32_t y = BIT(hw, 10) ? rm : R(rm);   /* imm3 or register */
            if (BIT(hw, 9)) r = addc(R(rn), ~y, 1, &c, &v);
            else            r = addc(R(rn), y, 0, &c, &v);
            R(rd) = r;
            if (setflags) set_nzcv(cpu, r, c, v);
            return ARM32_EV_NONE;
        }
        case 4: rd = (hw >> 8) & 7; R(rd) = hw & 0xff;
            if (setflags) set_nz(cpu, R(rd));
            return ARM32_EV_NONE;
        case 5: rd = (hw >> 8) & 7; r = addc(R(rd), ~(hw & 0xffu), 1, &c, &v);
            set_nzcv(cpu, r, c, v); return ARM32_EV_NONE;
        case 6: rd = (hw >> 8) & 7; r = addc(R(rd), hw & 0xff, 0, &c, &v);
            R(rd) = r; if (setflags) set_nzcv(cpu, r, c, v); return ARM32_EV_NONE;
        case 7: rd = (hw >> 8) & 7; r = addc(R(rd), ~(hw & 0xffu), 1, &c, &v);
            R(rd) = r; if (setflags) set_nzcv(cpu, r, c, v); return ARM32_EV_NONE;
        }
    }

    if (op == 0x10) {                        /* 010000 data processing */
        unsigned rdn = hw & 7, rm = (hw >> 3) & 7;
        uint32_t a = R(rdn), b = R(rm);
        c = flag_c(cpu);
        switch ((hw >> 6) & 15) {
        case 0x0: r = a & b; R(rdn) = r; if (setflags) set_nz(cpu, r); break;            /* AND */
        case 0x1: r = a ^ b; R(rdn) = r; if (setflags) set_nz(cpu, r); break;            /* EOR */
        case 0x2: r = shift_c(a, SR_LSL, b & 0xff, c, &c); goto shreg;                   /* LSL */
        case 0x3: r = shift_c(a, SR_LSR, b & 0xff, c, &c); goto shreg;                   /* LSR */
        case 0x4: r = shift_c(a, SR_ASR, b & 0xff, c, &c); goto shreg;                   /* ASR */
        case 0x7: r = shift_c(a, SR_ROR, b & 0xff, c, &c);                               /* ROR */
            if ((b & 0xff) == 0) c = flag_c(cpu);
        shreg:
            R(rdn) = r; if (setflags) set_nzc(cpu, r, c); break;
        case 0x5: r = addc(a, b, c, &c, &v); R(rdn) = r; if (setflags) set_nzcv(cpu, r, c, v); break; /* ADC */
        case 0x6: r = addc(a, ~b, c, &c, &v); R(rdn) = r; if (setflags) set_nzcv(cpu, r, c, v); break; /* SBC */
        case 0x8: set_nz(cpu, a & b); break;                                             /* TST */
        case 0x9: r = addc(~b, 0, 1, &c, &v); R(rdn) = r; if (setflags) set_nzcv(cpu, r, c, v); break; /* RSB #0 */
        case 0xa: r = addc(a, ~b, 1, &c, &v); set_nzcv(cpu, r, c, v); break;             /* CMP */
        case 0xb: r = addc(a, b, 0, &c, &v); set_nzcv(cpu, r, c, v); break;              /* CMN */
        case 0xc: r = a | b; R(rdn) = r; if (setflags) set_nz(cpu, r); break;            /* ORR */
        case 0xd: r = a * b; R(rdn) = r; if (setflags) set_nz(cpu, r); break;            /* MUL */
        case 0xe: r = a & ~b; R(rdn) = r; if (setflags) set_nz(cpu, r); break;           /* BIC */
        case 0xf: r = ~b; R(rdn) = r; if (setflags) set_nz(cpu, r); break;               /* MVN */
        }
        return ARM32_EV_NONE;
    }

    if (op == 0x11) {                        /* 010001 special data / BX / BLX */
        unsigned rdn = (hw & 7) | (BIT(hw, 7) << 3), rm = (hw >> 3) & 15;
        switch ((hw >> 8) & 3) {
        case 0: /* ADD (register) high */
            r = rdreg(cpu, es, rdn) + rdreg(cpu, es, rm);
            if (rdn == 15) branch_to(es, r); else R(rdn) = r;
            return ARM32_EV_NONE;
        case 1: /* CMP high */
            r = addc(rdreg(cpu, es, rdn), ~rdreg(cpu, es, rm), 1, &c, &v);
            set_nzcv(cpu, r, c, v);
            return ARM32_EV_NONE;
        case 2: /* MOV high */
            r = rdreg(cpu, es, rm);
            if (rdn == 15) branch_to(es, r); else R(rdn) = r;
            return ARM32_EV_NONE;
        case 3: { /* BX / BLX */
            uint32_t target = rdreg(cpu, es, rm);
            if (BIT(hw, 7)) R(14) = (es->pc + 2) | 1;
            bx_write_pc(cpu, es, target);
            return ARM32_EV_NONE;
        }
        }
    }

    if ((op & 0x3e) == 0x12) {               /* 01001x LDR literal */
        unsigned rt = (hw >> 8) & 7;
        R(rt) = rd32((PCV & ~3u) + ((hw & 0xff) << 2));
        return ARM32_EV_NONE;
    }

    if ((op & 0x3c) == 0x14) {               /* 0101xx load/store register offset */
        unsigned rt = hw & 7, rn = (hw >> 3) & 7, rm = (hw >> 6) & 7;
        uint32_t a = R(rn) + R(rm);
        switch ((hw >> 9) & 7) {
        case 0: wr32(a, R(rt)); break;
        case 1: wr16(a, (uint16_t)R(rt)); break;
        case 2: wr8(a, (uint8_t)R(rt)); break;
        case 3: R(rt) = (uint32_t)(int8_t)rd8(a); break;
        case 4: R(rt) = rd32(a); break;
        case 5: R(rt) = rd16(a); break;
        case 6: R(rt) = rd8(a); break;
        case 7: R(rt) = (uint32_t)(int16_t)rd16(a); break;
        }
        return ARM32_EV_NONE;
    }

    if ((op & 0x38) == 0x18 || (op & 0x38) == 0x20) {   /* 011xxx / 100xxx imm offset */
        unsigned rt = hw & 7, rn = (hw >> 3) & 7, imm5 = (hw >> 6) & 31;
        switch ((hw >> 11) & 0x1f) {
        case 0x0c: wr32(R(rn) + imm5 * 4, R(rt)); break;
        case 0x0d: R(rt) = rd32(R(rn) + imm5 * 4); break;
        case 0x0e: wr8(R(rn) + imm5, (uint8_t)R(rt)); break;
        case 0x0f: R(rt) = rd8(R(rn) + imm5); break;
        case 0x10: wr16(R(rn) + imm5 * 2, (uint16_t)R(rt)); break;
        case 0x11: R(rt) = rd16(R(rn) + imm5 * 2); break;
        case 0x12: wr32(R(13) + (hw & 0xff) * 4, R((hw >> 8) & 7)); break;  /* STR SP */
        case 0x13: R((hw >> 8) & 7) = rd32(R(13) + (hw & 0xff) * 4); break; /* LDR SP */
        }
        return ARM32_EV_NONE;
    }

    if ((op & 0x3e) == 0x28) {               /* ADR */
        R((hw >> 8) & 7) = (PCV & ~3u) + ((hw & 0xff) << 2);
        return ARM32_EV_NONE;
    }
    if ((op & 0x3e) == 0x2a) {               /* ADD SP, imm */
        R((hw >> 8) & 7) = R(13) + ((hw & 0xff) << 2);
        return ARM32_EV_NONE;
    }

    if ((op & 0x3c) == 0x2c) {               /* 1011xx misc */
        unsigned sub = (hw >> 5) & 0x7f;
        if ((sub & 0x7c) == 0x00) { R(13) += (hw & 0x7f) << 2; return ARM32_EV_NONE; }   /* ADD SP */
        if ((sub & 0x7c) == 0x04) { R(13) -= (hw & 0x7f) << 2; return ARM32_EV_NONE; }   /* SUB SP */
        if ((hw & 0x0500) == 0x0100) {       /* CBZ / CBNZ */
            unsigned rn = hw & 7;
            uint32_t off = (BIT(hw, 9) << 6) | (((hw >> 3) & 31) << 1);
            if ((R(rn) == 0) != BIT(hw, 11)) branch_to(es, PCV + off);
            return ARM32_EV_NONE;
        }
        if ((sub & 0x78) == 0x10) {          /* extend */
            unsigned rd = hw & 7, rm = (hw >> 3) & 7;
            switch ((hw >> 6) & 3) {
            case 0: R(rd) = (uint32_t)(int16_t)R(rm); break;
            case 1: R(rd) = (uint32_t)(int8_t)R(rm); break;
            case 2: R(rd) = R(rm) & 0xffff; break;
            case 3: R(rd) = R(rm) & 0xff; break;
            }
            return ARM32_EV_NONE;
        }
        if ((sub & 0x70) == 0x20) {          /* PUSH */
            unsigned list = (hw & 0xff) | (BIT(hw, 8) << 14);
            unsigned cnt = __builtin_popcount(list);
            uint32_t a = R(13) - 4 * cnt;
            for (unsigned i = 0, p = a; i < 15; i++)
                if (list & (1u << i)) { wr32(p, R(i)); p += 4; }
            R(13) = a;
            return ARM32_EV_NONE;
        }
        if ((sub & 0x70) == 0x60) {          /* POP */
            unsigned list = (hw & 0xff) | (BIT(hw, 8) << 15);
            uint32_t vals[16], a = R(13);
            for (unsigned i = 0; i < 16; i++)
                if (list & (1u << i)) { vals[i] = rd32(a); a += 4; }
            for (unsigned i = 0; i < 15; i++)
                if (list & (1u << i)) R(i) = vals[i];
            R(13) = a;
            if (list & 0x8000) bx_write_pc(cpu, es, vals[15]);
            return ARM32_EV_NONE;
        }
        if ((sub & 0x78) == 0x50) {          /* REV / REV16 / REVSH */
            unsigned rd = hw & 7, rm = (hw >> 3) & 7;
            uint32_t x = R(rm);
            switch ((hw >> 6) & 3) {
            case 0: R(rd) = __builtin_bswap32(x); return ARM32_EV_NONE;
            case 1: R(rd) = ((x & 0x00ff00ffu) << 8) | ((x >> 8) & 0x00ff00ffu); return ARM32_EV_NONE;
            case 3: R(rd) = (uint32_t)(int16_t)(((x & 0xff) << 8) | ((x >> 8) & 0xff)); return ARM32_EV_NONE;
            }
            return ARM32_EV_UNDEFINED;
        }
        if ((sub & 0x78) == 0x70) {          /* BKPT */
            cpu->event_imm = hw & 0xff;
            return ARM32_EV_BKPT;
        }
        if ((sub & 0x78) == 0x78) {          /* IT / hints */
            if (hw & 0xf) {
                if (in_it) return ARM32_EV_UNDEFINED;
                CPSR = it_set(CPSR, hw & 0xff);
            }
            /* NOP, YIELD, WFE, WFI, SEV: no-ops */
            return ARM32_EV_NONE;
        }
        if (sub == 0x33 && !(hw & 0x8)) {    /* CPS: a no-op at EL0 (as the T32 and A32 forms) */
            return in_it ? ARM32_EV_UNDEFINED : ARM32_EV_NONE;
        }
        /* SETEND (SCTLR.SED: undefined) */
        return ARM32_EV_UNDEFINED;
    }

    if ((op & 0x3e) == 0x30) {               /* STM (STMIA) */
        unsigned rn = (hw >> 8) & 7, list = hw & 0xff;
        uint32_t a = R(rn);
        for (unsigned i = 0; i < 8; i++)
            if (list & (1u << i)) { wr32(a, R(i)); a += 4; }
        R(rn) = a;
        return ARM32_EV_NONE;
    }
    if ((op & 0x3e) == 0x32) {               /* LDM (LDMIA) */
        unsigned rn = (hw >> 8) & 7, list = hw & 0xff;
        uint32_t vals[8], a = R(rn);
        for (unsigned i = 0; i < 8; i++)
            if (list & (1u << i)) { vals[i] = rd32(a); a += 4; }
        for (unsigned i = 0; i < 8; i++)
            if (list & (1u << i)) R(i) = vals[i];
        if (!(list & (1u << rn))) R(rn) = a;
        return ARM32_EV_NONE;
    }

    if ((op & 0x3c) == 0x34) {               /* 1101xx conditional branch, UDF, SVC */
        unsigned cond = (hw >> 8) & 15;
        if (cond == 14) { cpu->event_imm = hw & 0xff; return ARM32_EV_UDF; }
        if (cond == 15) { cpu->event_imm = hw & 0xff; return ARM32_EV_SVC; }
        if (cond_pass(CPSR, cond)) branch_to(es, PCV + (sext(hw & 0xff, 8) << 1));
        return ARM32_EV_NONE;
    }
    if ((op & 0x3e) == 0x38) {               /* B (T2) */
        branch_to(es, PCV + (sext(hw & 0x7ff, 11) << 1));
        return ARM32_EV_NONE;
    }
    (void)load_write;
    return ARM32_EV_UNDEFINED;
}
