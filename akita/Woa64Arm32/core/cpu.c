/* Run loop and Thumb fetch / IT handling. SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "arm32int.h"
#include "fpenv.h"

uint8_t *arm32_membase;

static int thumb_is32(uint32_t hw) { return (hw >> 11) >= 0x1d; }

arm32_event arm32_step(arm32_cpu *cpu)
{
    exec_state es;
    arm32_event ev;
    uint32_t pc = R(15) & ~1u;

    if (!(CPSR & CPSR_T)) {
        /* ARM (A32) state: Windows' own code is Thumb-2 only, but interworking code and other compilers' output
         * reach it through BX / BLX / LDR PC / POP {PC} to an even address. ITSTATE is zero in ARM state. */
        uint32_t insn;
        pc &= ~3u;
        es.pc = pc;
        es.next_pc = pc + 4;
        es.branched = 0;
        insn = rd32(pc);
        ev = arm32_a32(cpu, &es, insn);
        if (ev != ARM32_EV_NONE) {
            if (ev == ARM32_EV_UNDEFINED) cpu->event_insn = insn;
            R(15) = pc;
            return ev;
        }
        R(15) = es.next_pc;
        cpu->insn_count++;
        return ARM32_EV_NONE;
    }

    es.pc = pc;
    es.branched = 0;

    unsigned it = it_state(CPSR);
    uint32_t hw = rd16(pc);
    uint32_t insn;
    int is32 = thumb_is32(hw);
    if (is32) {
        insn = (hw << 16) | rd16(pc + 2);
        es.next_pc = pc + 4;
    } else {
        insn = hw;
        es.next_pc = pc + 2;
    }

    if (it) {
        unsigned cond = it >> 4;
        if (!cond_pass(CPSR, cond)) {
            /* the IT state advances whether or not the instruction executes */
            CPSR = it_set(CPSR, it_advance(it));
            R(15) = es.next_pc;
            cpu->insn_count++;
            return ARM32_EV_NONE;
        }
    }

    /* While the instruction executes, R15 and the IT bits still describe it, so a host fault
     * inside it (a guest memory fault) leaves the context pointing at the faulting instruction. */
    ev = is32 ? arm32_thumb32(cpu, &es, insn) : arm32_thumb16(cpu, &es, insn, it != 0);
    if (ev != ARM32_EV_NONE) {
        if (ev == ARM32_EV_UNDEFINED) cpu->event_insn = insn;
        R(15) = pc;
        return ev;
    }
    if (it) CPSR = it_set(CPSR, it_advance(it));
    R(15) = es.next_pc;
    cpu->insn_count++;
    return ARM32_EV_NONE;
}

/* the host FPU in the guest's FPSCR mode, flags clear (fpenv.h) */
void arm32_fp_enter(arm32_cpu *cpu)
{
    host_fp_clear();
    host_fp_mode(FPSCR);
}

/* the host's cumulative flags into FPSCR, the host back in its own (default) mode */
void arm32_fp_leave(arm32_cpu *cpu)
{
    FPSCR |= host_fp_flags();
    host_fp_mode(0);
    host_fp_clear();
}

arm32_event arm32_run(arm32_cpu *cpu, uint64_t max_insns)
{
    arm32_event ev = ARM32_EV_LIMIT;
    /* normalise: Windows keeps the Thumb bit in Pc as well as in Cpsr.T */
    if (R(15) & 1) { CPSR |= CPSR_T; R(15) &= ~1u; }
    arm32_fp_enter(cpu);
    if (cpu->cache) {
        ev = arm32_run_blocks(cpu, max_insns);
        arm32_fp_leave(cpu);
        return ev;
    }
    for (uint64_t n = 0; !max_insns || n < max_insns; n++) {
        if (cpu->interrupt && *cpu->interrupt) { ev = ARM32_EV_INTERRUPT; break; }
        ev = arm32_step(cpu);
        if (ev != ARM32_EV_NONE) break;
    }
    if (ev == ARM32_EV_NONE) ev = ARM32_EV_LIMIT;
    arm32_fp_leave(cpu);
    return ev;
}
