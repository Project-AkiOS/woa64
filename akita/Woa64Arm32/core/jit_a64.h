/*
 * The ARM64 translator: hot blocks of the block cache become host code. Included by block.c (records, handlers).
 *
 * A block is translated after arm32_jit_hot entries (h_hot counts them in place of its first handler). Its code is
 * one host function with the handler signature that replaces r[0].fn, so the dispatcher, linked successors and the
 * hash probe of indirect branches all enter it without knowing. Per record:
 *   - the common integer, load / store, PUSH / POP, IT, DMB, VFP move / load / store / arithmetic and all branch
 *     kinds with a fast handler (B, BL, B<c>, CBZ, BX, BLX, POP {..., PC}) are host instructions; indirect branches
 *     probe the block table inline, as GOTO_IND;
 *   - every other record calls its C handler on a private copy followed by h_jret, which returns JRET instead of
 *     running on; a generic handler's copy sees bl_stop = 0, so a branch inside it ends the run at the dispatcher
 *     instead of entering blocks one call level down;
 *   - a block's last instruction, when it is a generic one (it may branch), is a tail jump to its handler on the
 *     block's own record: its GOTO_IND then enters the next block as from threaded code.
 * Registers of the frame: x19 context, x20 cpu, x21 guest base, x22 bl_stop, x23 the block's records, w24 its address;
 * x0-x17 and v0-v2 scratch. Constants that need more than two moves come from a literal pool after the function.
 * State: guest registers stay in the context (each instruction loads and stores what it uses), R15 is stored before
 * every access that can fault and before each C call, ITSTATE and NZCV are written to CPSR as the handlers write them.
 * So a fault or an event finds the same context as in threaded code, and nothing needs a side table but the unwind
 * data of the frame (fixed prologue, below). The host's NZCV is used for a condition only while it provably equals
 * the guest's (set by ADDS / SUBS / CMP / CMN, or loaded from CPSR); N and Z alone after the logical forms.
 * Direct branches chain natively: the record's link (filled by the dispatcher, as for threaded code) is checked with
 * the same conditions as enter_ok, then the function tail-jumps to the successor's r[0].fn (one shared tail per
 * function). The hot threshold and its cost model: ARM32_JIT_HOT in arm32cpu.h.
 * Code memory: per thread, two views of the same pages from the host (written through rw, run through rx, never one
 * view both); the host cleans the instruction cache over what was written before it runs. Started over with the
 * block cache, which drops every block that points into it. When the host cannot map (dynamic code prohibited, no
 * memory) the thread stays on threaded code.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#define JIT_CODE   (1u << 20)           /* code per thread */
#define JIT_DATA   (256u << 10)         /* record copies for C calls per thread */
#define JIT_MAXRF  (JIT_CODE / 64)      /* functions (unwind entries) per thread */
#define JRET       (~(uintptr_t)0)

const struct arm32_jit_host *arm32_jit_host;   /* defined here on aarch64, in block.c elsewhere */
uint32_t arm32_jit_hot, arm32_jit_count;
const char *const arm32_jit_kind_names[8] = { "gen16", "gen32", "gena32", "genit", "vfp-neon", "ldm-stm", "other", "tail" };

struct jit {
    uint8_t *rw, *rx;
    uint32_t used;
    uint8_t *data;
    uint32_t dused;
    uint32_t (*rf)[2];      /* RUNTIME_FUNCTION entries: code offset, unwind data offset */
    uint32_t nrf;
    void *table;
    uint64_t calls[8];      /* C calls by kind, added to gst when the cache is freed */
    void *jasm;             /* the assembler's state (about 15 KB, kept off the stack) */
};

/* ---------------- encoding ---------------- */
typedef struct {
    uint32_t *p, *start;
    uint32_t *limit;        /* end of the room for this function */
    uint32_t lab[512];      /* label positions (word index), ~0 = not bound */
    struct { uint32_t at; uint16_t lab; uint8_t kind; } fix[1024];
    unsigned nlab, nfix;
    int fv;                 /* host NZCV: 0 unknown, 1 N Z equal the guest's, 2 all four equal */
    int bad;
    uint32_t bpc;           /* the block's address (in w24) */
    uint32_t synced;        /* R15 holds this on the straight path here (~0: unknown) */
    unsigned lchain, lind, lmiss, lexit;    /* shared tails, emitted after the body when used */
    int uchain, uind;
    uint64_t lit[192];      /* literal pool (64-bit constants), after the code */
    unsigned nlit, litlab[192];
} jasm;

enum { X0 = 0, X1, X2, X9 = 9, X10, X11, X12, X13, X14, X15, X16, X17,
       XC = 19, XCPU = 20, XMB = 21, XSTOP = 22, XREC = 23, XBPC = 24, XZR = 31 };
#define CTX_R(n)   (4u + 4u * (n))
#define CTX_CPSR   0x44u
#define CTX_D      0x50u

static inline void E(jasm *j, uint32_t w) { *j->p++ = w; }
static unsigned lab_new(jasm *j)
{
    if (j->nlab >= 512) { j->bad = 1; return 0; }
    j->lab[j->nlab] = ~0u;
    return j->nlab++;
}
static void lab_bind(jasm *j, unsigned l) { j->lab[l] = (uint32_t)(j->p - j->start); j->synced = ~0u; }
/* kind 0: B, 1: B.cond / CBZ / CBNZ / LDR literal (imm19 at bit 5), 2: TBZ / TBNZ (imm14 at bit 5) */
static void jfix(jasm *j, unsigned l, unsigned kind)
{
    if (j->nfix >= 1024) { j->bad = 1; return; }
    j->fix[j->nfix].at = (uint32_t)(j->p - j->start); j->fix[j->nfix].lab = (uint16_t)l; j->fix[j->nfix].kind = (uint8_t)kind;
    j->nfix++;
}
static void jresolve(jasm *j)
{
    for (unsigned i = 0; i < j->nfix; i++) {
        int32_t off = (int32_t)(j->lab[j->fix[i].lab] - j->fix[i].at);
        uint32_t *w = j->start + j->fix[i].at;
        if (j->fix[i].kind == 0) *w |= (uint32_t)off & 0x3ffffffu;
        else if (j->fix[i].kind == 1) *w |= ((uint32_t)off & 0x7ffffu) << 5;
        else *w |= ((uint32_t)off & 0x3fffu) << 5;     /* TBZ / TBNZ */
    }
}
static void b_to(jasm *j, unsigned l) { jfix(j, l, 0); E(j, 0x14000000u); }
static void bcond_to(jasm *j, unsigned cond, unsigned l) { jfix(j, l, 1); E(j, 0x54000000u | cond); }
static void cbz_to(jasm *j, int x64, int nz, unsigned rt, unsigned l)
{
    jfix(j, l, 1);
    E(j, (x64 ? 0xb4000000u : 0x34000000u) | (nz ? 0x01000000u : 0) | rt);
}

static void movw(jasm *j, unsigned rd, uint32_t v)        /* 32-bit constant */
{
    E(j, 0x52800000u | ((v & 0xffff) << 5) | rd);
    if (v >> 16) E(j, 0x72a00000u | ((v >> 16) << 5) | rd);
}
static void movx(jasm *j, unsigned rd, uint64_t v)        /* 64-bit constant */
{
    E(j, 0xd2800000u | ((uint32_t)(v & 0xffff) << 5) | rd);
    for (unsigned h = 1; h < 4; h++)
        if ((v >> (16 * h)) & 0xffff) E(j, 0xf2800000u | (h << 21) | ((uint32_t)((v >> (16 * h)) & 0xffff) << 5) | rd);
}
/* a 64-bit constant from the literal pool (one LDR literal) */
static void ldr_lit(jasm *j, unsigned rd, uint64_t v)
{
    unsigned i;
    for (i = 0; i < j->nlit && j->lit[i] != v; i++) ;
    if (i == j->nlit) {
        if (i >= 192) { j->bad = 1; return; }
        j->lit[i] = v; j->litlab[i] = lab_new(j); j->nlit++;
    }
    jfix(j, j->litlab[i], 1);
    E(j, 0x58000000u | rd);
}
static void movq(jasm *j, unsigned rd, uint64_t v) { if (v >> 32) ldr_lit(j, rd, v); else movw(j, rd, (uint32_t)v); }
static void ldr_ctx(jasm *j, unsigned rt, unsigned n) { E(j, 0xb9400000u | ((CTX_R(n) / 4) << 10) | (XC << 5) | rt); }
static void str_ctx(jasm *j, unsigned rt, unsigned n) { E(j, 0xb9000000u | ((CTX_R(n) / 4) << 10) | (XC << 5) | rt); }
static void ldr_cpsr(jasm *j, unsigned rt) { E(j, 0xb9400000u | ((CTX_CPSR / 4) << 10) | (XC << 5) | rt); }
static void str_cpsr(jasm *j, unsigned rt) { E(j, 0xb9000000u | ((CTX_CPSR / 4) << 10) | (XC << 5) | rt); }
static void ldrx_off(jasm *j, unsigned rt, unsigned rn, uint32_t off) { E(j, 0xf9400000u | ((off / 8) << 10) | (rn << 5) | rt); }
static void strx_off(jasm *j, unsigned rt, unsigned rn, uint32_t off) { E(j, 0xf9000000u | ((off / 8) << 10) | (rn << 5) | rt); }
static void ldrw_off(jasm *j, unsigned rt, unsigned rn, uint32_t off) { E(j, 0xb9400000u | ((off / 4) << 10) | (rn << 5) | rt); }
static void movr(jasm *j, unsigned rd, unsigned rm) { E(j, 0xaa0003e0u | (rm << 16) | rd); }   /* 64-bit */
/* w(rd) = a guest address, from the block's own when near */
static void guest_addr(jasm *j, unsigned rd, uint32_t a)
{
    uint32_t d = a - j->bpc;
    if (d < 4096) E(j, 0x11000000u | (d << 10) | (XBPC << 5) | rd);
    else if (0u - d < 4096) E(j, 0x51000000u | ((0u - d) << 10) | (XBPC << 5) | rd);
    else movw(j, rd, a);
}
/* the guest's R15 = the instruction's address (before an access that can fault, an event, a C call) */
static void sync_pc(jasm *j, uint32_t pc)
{
    if (j->synced == pc) return;
    guest_addr(j, X9, pc); str_ctx(j, X9, 15);
    j->synced = pc;
}

/* AArch64 logical immediate (32-bit): 1 and N:immr:imms in *enc, or 0 when v has no encoding */
static int bimm32(uint32_t v, uint32_t *enc)
{
    if (v == 0 || v == ~0u) return 0;
    for (unsigned e = 2; e <= 32; e <<= 1) {
        uint64_t mask = (1ull << e) - 1, el = v & mask;
        int rep = 1;
        for (unsigned i = e; i < 32; i += e) if (((v >> i) & mask) != el) { rep = 0; break; }
        if (!rep) continue;
        for (unsigned r = 0; r < e; r++) {
            uint64_t rot = ((el >> r) | (el << (e - r))) & mask;
            if (rot && !(rot & (rot + 1))) {
                unsigned ones = (unsigned)__builtin_popcountll(rot);
                unsigned immr = (e - r) & (e - 1), imms = ((~(e - 1) << 1) & 0x3f) | (ones - 1);
                *enc = (immr << 16) | (imms << 10);
                return 1;
            }
        }
        return 0;
    }
    return 0;
}
/* rd = rn OP imm, OP: 0 and 1 orr 2 eor 3 ands (32-bit); through X9 when imm has no encoding (rn must not be X9) */
static void logic_imm(jasm *j, unsigned op, unsigned rd, unsigned rn, uint32_t imm)
{
    static const uint32_t ib[4] = { 0x12000000u, 0x32000000u, 0x52000000u, 0x72000000u };
    static const uint32_t rb[4] = { 0x0a000000u, 0x2a000000u, 0x4a000000u, 0x6a000000u };
    uint32_t enc;
    if (bimm32(imm, &enc)) { E(j, ib[op] | enc | (rn << 5) | rd); return; }
    unsigned t = rn == X9 ? X17 : X9;
    movw(j, t, imm);
    E(j, rb[op] | (t << 16) | (rn << 5) | rd);
}
/* rd = rn + imm (32-bit, wrapping); S: set flags (ADDS) */
static void add_imm(jasm *j, int s, unsigned rd, unsigned rn, uint32_t imm)
{
    uint32_t base = s ? 0x31000000u : 0x11000000u, neg = s ? 0x71000000u : 0x51000000u;
    if (imm < 4096) { E(j, base | (imm << 10) | (rn << 5) | rd); return; }
    if (!(imm & 0xfff) && imm < (1u << 24)) { E(j, base | (1u << 22) | ((imm >> 12) << 10) | (rn << 5) | rd); return; }
    uint32_t m = 0u - imm;
    if (!s && m < 4096) { E(j, neg | (m << 10) | (rn << 5) | rd); return; }
    unsigned t = rn == X9 ? X17 : X9;
    movw(j, t, imm);
    E(j, (s ? 0x2b000000u : 0x0b000000u) | (t << 16) | (rn << 5) | rd);
}

/* ---------------- flags ---------------- */
/* host NZCV (after ADDS / SUBS) into CPSR: equal from here on */
static void flags_all(jasm *j)
{
    E(j, 0xd53b4200u | X9);                         /* mrs x9, nzcv */
    ldr_cpsr(j, X10);
    logic_imm(j, 0, X10, X10, 0x0fffffffu);
    E(j, 0x2a000000u | (X9 << 16) | (X10 << 5) | X10);
    str_cpsr(j, X10);
    j->fv = 2;
}
/* N Z of w(rv), C by mode (0 kept, 1 cleared, 2 set; 3: from w(rc) bit 0), V kept */
static void flags_nz(jasm *j, unsigned rv, unsigned mode, unsigned rc)
{
    E(j, 0x6a000000u | (rv << 16) | (rv << 5) | XZR);   /* tst rv, rv */
    E(j, 0xd53b4200u | X9);
    logic_imm(j, 0, X9, X9, 0xc0000000u);
    ldr_cpsr(j, X10);
    logic_imm(j, 0, X10, X10, mode ? 0x1fffffffu : 0x3fffffffu);
    E(j, 0x2a000000u | (X9 << 16) | (X10 << 5) | X10);
    if (mode == 2) logic_imm(j, 1, X10, X10, CPSR_C);
    if (mode == 3) E(j, 0x2a000000u | (rc << 16) | (29u << 10) | (X10 << 5) | X10);   /* orr x10, x10, rc, lsl #29 */
    str_cpsr(j, X10);
    j->fv = 1;
}
/* make the host's NZCV the guest's (for a condition) */
static void flags_load(jasm *j)
{
    ldr_cpsr(j, X9);
    logic_imm(j, 0, X9, X9, 0xf0000000u);
    E(j, 0xd51b4200u | X9);                         /* msr nzcv, x9 */
    j->fv = 2;
}
/* branch to l when guest condition cond fails */
static void cond_fail_to(jasm *j, unsigned cond, unsigned l)
{
    if (cond >= 14) return;
    if (!(j->fv == 2 || (j->fv == 1 && cond <= 5 && cond != 2 && cond != 3))) flags_load(j);
    bcond_to(j, cond ^ 1, l);
}
static void set_itstate(jasm *j, unsigned it)
{
    ldr_cpsr(j, X10);
    logic_imm(j, 0, X10, X10, ~IT_MASK);
    uint32_t bits = it_set(0, it);
    if (bits) logic_imm(j, 1, X10, X10, bits);
    str_cpsr(j, X10);
}

/* ---------------- frame ---------------- */
/* prologue: stp x29, x30, [sp, #-64]!; stp x19, x20, [sp, #16]; stp x21, x22, [sp, #32]; stp x23, x24, [sp, #48];
 * mov x29, sp. The unwind codes of the function header (jit_block) describe exactly this. Then x19 = context,
 * x20 = cpu, x21 = guest memory base, x22 = bl_stop, x23 = the block's records, w24 = the block's address. */
static void prologue(jasm *j)
{
    E(j, 0xa9bc7bfdu);
    E(j, 0xa90153f3u);
    E(j, 0xa9025bf5u);
    E(j, 0xa90363f7u);
    E(j, 0x910003fdu);
    movr(j, XC, X0);
    movr(j, XCPU, X2);
    movr(j, XREC, X1);
    movw(j, XBPC, j->bpc);
#ifdef ARM32_MEMBASE_ZERO
    movr(j, XMB, XZR);
#else
    ldr_lit(j, X9, (uint64_t)(uintptr_t)&arm32_membase);   /* the tests switch it between runs */
    ldrx_off(j, XMB, X9, 0);
#endif
    ldrx_off(j, XSTOP, XCPU, offsetof(arm32_cpu, bl_stop));
}
static void restore(jasm *j)
{
    E(j, 0xa94363f7u);                              /* ldp x23, x24, [sp, #48] */
    E(j, 0xa9425bf5u);                              /* ldp x21, x22, [sp, #32] */
    E(j, 0xa94153f3u);                              /* ldp x19, x20, [sp, #16] */
    E(j, 0xa8c47bfdu);                              /* ldp x29, x30, [sp], #64 */
}
/* leave to fn(c, rec, cpu) as a tail call */
static void tail_to(jasm *j, hfn fn, const prec *rec)
{
    movr(j, X0, XC);
    ldr_lit(j, X1, (uint64_t)(uintptr_t)rec);
    movr(j, X2, XCPU);
    ldr_lit(j, X16, (uint64_t)(uintptr_t)fn);
    restore(j);
    E(j, 0xd61f0000u | (X16 << 5));                 /* br x16 */
}

/* a direct branch's continuation: R15 = target, x10 = the record's link, then the shared chain tail */
static void goto_link(jasm *j, uint32_t target, unsigned rec)
{
    guest_addr(j, X9, target); str_ctx(j, X9, 15);
    uint32_t off = rec * (uint32_t)sizeof(prec) + (uint32_t)offsetof(prec, link);
    if (off < 4096) E(j, 0x91000000u | (off << 10) | (XREC << 5) | X10);   /* add x10, x23, #off */
    else { E(j, 0x91400000u | ((off >> 12) << 10) | (XREC << 5) | X10); E(j, 0x91000000u | ((off & 0xfff) << 10) | (X10 << 5) | X10); }
    j->uchain = 1;
    b_to(j, j->lchain);
    j->fv = 0;
}
/* an indirect branch to w9 (BX semantics): the shared probe tail */
static void goto_ind(jasm *j)
{
    j->uind = j->uchain = 1;
    b_to(j, j->lind);
    j->fv = 0;
}
/* The shared tails, as GOTO_LINK / GOTO_IND:
 * chain: x10 = a link. Its block when it may be entered (enter_ok), with the count added, as a tail call; else
 *        bl_patch = x10 and back to the dispatcher.
 * ind:   w9 = a BX target. CPSR.T and R15 from it, then the block table probed for the key; a block found goes
 *        through the same checks (x10 = 0: nothing to patch). */
static void tails(jasm *j)
{
    unsigned lenter = lab_new(j), lloop = lab_new(j), lnext = lab_new(j), lfound = lab_new(j), larm = lab_new(j), lprobe = lab_new(j);
    unsigned lnone = lab_new(j);
    if (j->uind) {
        lab_bind(j, j->lind);
        jfix(j, larm, 2); E(j, 0x36000000u | X9);       /* tbz w9, #0, arm */
        ldr_cpsr(j, X10); logic_imm(j, 1, X10, X10, CPSR_T); str_cpsr(j, X10);
        logic_imm(j, 0, X9, X9, ~1u); str_ctx(j, X9, 15);
        logic_imm(j, 1, X12, X9, 1u);
        b_to(j, lprobe);
        lab_bind(j, larm);
        ldr_cpsr(j, X10); logic_imm(j, 0, X10, X10, ~CPSR_T); str_cpsr(j, X10);
        logic_imm(j, 0, X9, X9, ~3u); str_ctx(j, X9, 15);
        E(j, 0x2a0003e0u | (X9 << 16) | X12);           /* mov w12, w9 */
        lab_bind(j, lprobe);
        movw(j, X13, 0x9e3779b1u);
        E(j, 0x1b007c00u | (X13 << 16) | (X12 << 5) | X13);          /* mul w13, w12, w13 */
        E(j, 0x53000000u | ((32u - TBITS) << 16) | (31u << 10) | (X13 << 5) | X13);   /* lsr w13, w13, #(32 - TBITS) */
        ldrx_off(j, X10, XCPU, offsetof(arm32_cpu, bl_tab));
        E(j, 0xf8607800u | (X13 << 16) | (X10 << 5) | X11);          /* ldr x11, [x10, x13, lsl #3] */
        lab_bind(j, lloop);
        cbz_to(j, 1, 0, X11, lnone);
        ldrw_off(j, X14, X11, offsetof(blk, key));
        E(j, 0x6b00001fu | (X12 << 16) | (X14 << 5));                /* cmp w14, w12 */
        bcond_to(j, 1, lnext);
        E(j, 0x39400000u | ((uint32_t)offsetof(blk, it0) << 10) | (X11 << 5) | X14);   /* ldrb w14, [x11, #it0] */
        cbz_to(j, 0, 0, X14, lfound);
        lab_bind(j, lnext);
        ldrx_off(j, X11, X11, offsetof(blk, hnext));
        b_to(j, lloop);
        lab_bind(j, lnone);                                          /* not in the table: nothing to patch */
        movr(j, X10, XZR);
        b_to(j, j->lmiss);
        lab_bind(j, lfound);
        movr(j, X10, XZR);
        b_to(j, lenter);
    }
    if (j->uchain) {
        lab_bind(j, j->lchain);
        ldrx_off(j, X11, X10, 0);
        cbz_to(j, 1, 0, X11, j->lmiss);
        lab_bind(j, lenter);
        ldrw_off(j, X12, X11, offsetof(blk, gen));
        ldrw_off(j, X13, X11, offsetof(blk, page));
        ldr_lit(j, X14, (uint64_t)(uintptr_t)pgen);
        E(j, 0xb8607800u | (X13 << 16) | (X14 << 5) | X14);   /* ldr w14, [x14, x13, lsl #2] */
        E(j, 0x6b00001fu | (X14 << 16) | (X12 << 5));          /* cmp w12, w14 */
        bcond_to(j, 1, j->lmiss);
        ldrx_off(j, X12, XCPU, offsetof(arm32_cpu, bl_intr));
        ldrx_off(j, X12, X12, 0);
        cbz_to(j, 1, 1, X12, j->lmiss);
        E(j, 0x39400000u | ((uint32_t)offsetof(blk, n) << 10) | (X11 << 5) | X12);   /* ldrb w12, [x11, #n] */
        ldrx_off(j, X13, XCPU, offsetof(arm32_cpu, insn_count));
        E(j, 0x8b000000u | (X12 << 16) | (X13 << 5) | X13);   /* add x13, x13, x12 */
        E(j, 0xeb00001fu | (XSTOP << 16) | (X13 << 5));        /* cmp x13, x22 */
        bcond_to(j, 8, j->lmiss);                              /* hi */
        strx_off(j, X13, XCPU, offsetof(arm32_cpu, insn_count));
        E(j, 0x91000000u | ((uint32_t)offsetof(blk, r) << 10) | (X11 << 5) | X1);   /* add x1, x11, #r */
        ldrx_off(j, X16, X1, 0);
        movr(j, X0, XC);
        movr(j, X2, XCPU);
        restore(j);
        E(j, 0xd61f0000u | (X16 << 5));
        lab_bind(j, j->lmiss);
        strx_off(j, X10, XCPU, offsetof(arm32_cpu, bl_patch));
        movr(j, X0, XZR);
        b_to(j, j->lexit);
    }
}

/* ---------------- record kinds ---------------- */
static int is_vfp_kind(hfn f)
{
    static const hfn v[] = {
        h_vmla_s, h_vmla_d, h_vmls_s, h_vmls_d, h_vnmls_s, h_vnmls_d, h_vnmla_s, h_vnmla_d, h_vmul_s, h_vmul_d,
        h_vnmul_s, h_vnmul_d, h_vadd_s, h_vadd_d, h_vsub_s, h_vsub_d, h_vdiv_s, h_vdiv_d, h_vfnms_s, h_vfnms_d,
        h_vfnma_s, h_vfnma_d, h_vfma_s, h_vfma_d, h_vfms_s, h_vfms_d, h_vsqrt_s, h_vsqrt_d, h_vmovr_s, h_vmovr_d,
        h_vabs_s, h_vabs_d, h_vneg_s, h_vneg_d, h_vmovi_s, h_vmovi_d, h_vcmp, h_vcvt_ds, h_vcvt_sd, h_vcvt_if,
        h_vcvt_fi, h_vmrs, h_vmrs_apsr, h_vmov_rs, h_vmov_sr, h_vmov_rrd, h_vmov_drr, h_vmov_rss, h_vmov_ssr,
        h_vldr_s, h_vldr_s_a, h_vldr_d, h_vldr_d_a, h_vstr_s, h_vstr_d, h_vldm, h_vstm, h_vld1, h_vst1,
        h_vmov_rsc, h_vmov_scr, h_neondp, h_vand, h_vbic, h_vorr, h_veor, h_vbsl, h_vadd_i, h_vsub_i,
    };
    for (unsigned i = 0; i < sizeof v / sizeof v[0]; i++) if (v[i] == f) return 1;
    return 0;
}
static unsigned call_kind(hfn f)
{
    if (f == h_gen16) return 0;
    if (f == h_gen32) return 1;
    if (f == h_gena32) return 2;
    if (f == h_genit) return 3;
    if (is_vfp_kind(f)) return 4;
    if (f == h_ldm || f == h_stm) return 5;
    return 6;
}
H(h_jret) { (void)c; (void)r; (void)cpu; return JRET; }

/* a block's first handler while it is counted; at arm32_jit_hot entries it backs out (count, R15) as if it had not
 * been entered and asks the dispatcher to translate it */
H(h_hot)
{
    blk *b = (blk *)((uintptr_t)r - offsetof(blk, r));
    if (++b->hot < arm32_jit_hot) MUSTTAIL return b->fn0(c, r, cpu);
    cpu->insn_count -= b->n;
    c->R[15] = r->pc;
    cpu->cache->jit_req = b;
    return 0;
}

/* a C handler on a copy of the record: back here on JRET, otherwise leave with its result */
static int call_c(jasm *j, struct jit *t, const prec *rec, hfn fn, unsigned lexit)
{
    if (t->dused + 2 * sizeof(prec) > JIT_DATA) return 0;
    prec *cp = (prec *)(t->data + t->dused);
    t->dused += 2 * sizeof(prec);
    cp[0] = *rec; cp[0].fn = fn;
    __builtin_memset(&cp[1], 0, sizeof cp[1]);
    cp[1].fn = h_jret;
    unsigned kind = call_kind(fn);
    if (arm32_jit_count) {
        ldr_lit(j, X9, (uint64_t)(uintptr_t)&t->calls[kind]);
        ldrx_off(j, X10, X9, 0);
        E(j, 0x91000400u | (X10 << 5) | X10);       /* add x10, x10, #1 */
        strx_off(j, X10, X9, 0);
    }
    /* only the generic handlers can branch: with bl_stop 0 their GOTO_IND returns to the dispatcher instead of
     * running on one host call level down */
    int gen = kind <= 3;
    if (gen) strx_off(j, XZR, XCPU, offsetof(arm32_cpu, bl_stop));
    movr(j, X0, XC);
    ldr_lit(j, X1, (uint64_t)(uintptr_t)cp);
    movr(j, X2, XCPU);
    ldrx_off(j, X16, X1, 0);
    E(j, 0xd63f0000u | (X16 << 5));                 /* blr x16 */
    if (gen) strx_off(j, XSTOP, XCPU, offsetof(arm32_cpu, bl_stop));
    E(j, 0xb100041fu);                              /* cmn x0, #1 */
    bcond_to(j, 1, lexit);                          /* ne: an event, or 0 for the dispatcher */
    j->fv = 0;
    j->synced = ~0u;
    return 1;
}

/* shifted-register operand forms: x = 0 LSL, 1 LSR, 2 ASR by ra (AArch64 encodes the same three the same way) */
#define SHR(r) (((uint32_t)(r)->x << 22) | ((uint32_t)(r)->ra << 10))

/* the guest address of a load / store into w(X10): ri, rr, pre / post handled by the caller */
static void addr_ri(jasm *j, const prec *r) { ldr_ctx(j, X11, r->rn); add_imm(j, 0, X10, X11, r->imm); }
/* ldr / str through the guest base: op = index into the tables below, rt = host register */
static void mem_op(jasm *j, unsigned op, unsigned rt, unsigned ra)
{
    static const uint32_t ops[8] = { 0xb8604800u, 0x78604800u, 0x38604800u, 0x78e04800u, 0x38e04800u,   /* ldr ldrh ldrb ldrsh ldrsb */
                                     0xb8204800u, 0x78204800u, 0x38204800u };                          /* str strh strb */
    E(j, ops[op] | (ra << 16) | (XMB << 5) | rt);
}

/* emit one record; 1 when done natively (or by a C call), 0 to refuse the block */
static int jit_rec(jasm *j, struct jit *t, blk *b, unsigned i, hfn fn, unsigned lexit0, unsigned *skip)
{
    const prec *r = &b->r[i];
    const int last = i + 1 == b->nr;      /* the block's last record before its end record */
#define L(op) (fn == h_##op)
    if (L(nop)) return 1;
    if (L(mov_i)) { movw(j, X9, r->imm); str_ctx(j, X9, r->rd); return 1; }
    if (L(movt)) { ldr_ctx(j, X9, r->rd); movw(j, X10, r->imm >> 16); E(j, 0x33100000u | (15u << 10) | (X10 << 5) | X9); /* bfi w9, w10, #16, #16 */ str_ctx(j, X9, r->rd); return 1; }
    if (L(movs_i)) {
        movw(j, X9, r->imm); str_ctx(j, X9, r->rd);
        uint32_t clr = CPSR_N | CPSR_Z | (r->x ? CPSR_C : 0), set = (r->imm & CPSR_N) | (r->imm ? 0 : CPSR_Z) | (r->x == 2 ? CPSR_C : 0);
        ldr_cpsr(j, X10); logic_imm(j, 0, X10, X10, ~clr); if (set) logic_imm(j, 1, X10, X10, set); str_cpsr(j, X10);
        j->fv = 0;
        return 1;
    }
    if (L(add_ri)) { ldr_ctx(j, X11, r->rn); add_imm(j, 0, X12, X11, r->imm); str_ctx(j, X12, r->rd); return 1; }
    if (L(rsb_ri)) { ldr_ctx(j, X11, r->rn); movw(j, X12, r->imm); E(j, 0x4b000000u | (X11 << 16) | (X12 << 5) | X12); str_ctx(j, X12, r->rd); return 1; }
    if (L(and_ri) || L(orr_ri) || L(eor_ri)) {
        ldr_ctx(j, X11, r->rn); logic_imm(j, L(and_ri) ? 0 : L(orr_ri) ? 1 : 2, X12, X11, r->imm); str_ctx(j, X12, r->rd); return 1;
    }
    if (L(adds_ri) || L(subs_ri) || L(cmp_ri) || L(cmn_ri) || L(adds_ri_bcc) || L(subs_ri_bcc) || L(cmp_ri_bcc) || L(cmn_ri_bcc)) {
        int sub = L(subs_ri) || L(cmp_ri) || L(subs_ri_bcc) || L(cmp_ri_bcc);
        int wr = L(adds_ri) || L(subs_ri) || L(adds_ri_bcc) || L(subs_ri_bcc);
        ldr_ctx(j, X11, r->rn);
        movw(j, X12, r->imm);
        E(j, (sub ? 0x6b000000u : 0x2b000000u) | (X12 << 16) | (X11 << 5) | (wr ? X13 : XZR));
        if (wr) str_ctx(j, X13, r->rd);
        flags_all(j);
        return 1;
    }
    if (L(rsbs_ri)) {
        ldr_ctx(j, X11, r->rn); movw(j, X12, r->imm);
        E(j, 0x6b000000u | (X11 << 16) | (X12 << 5) | X13);
        str_ctx(j, X13, r->rd); flags_all(j); return 1;
    }
    if (L(ands_ri) || L(orrs_ri) || L(eors_ri) || L(tst_ri) || L(teq_ri)) {
        unsigned op = (L(ands_ri) || L(tst_ri)) ? 0 : L(orrs_ri) ? 1 : 2;
        ldr_ctx(j, X11, r->rn); logic_imm(j, op, X12, X11, r->imm);
        if (!L(tst_ri) && !L(teq_ri)) str_ctx(j, X12, r->rd);
        flags_nz(j, X12, r->x, 0);
        return 1;
    }
    /* register, shifted by a constant */
    if (L(mov_rs) || L(mvn_rs)) {
        ldr_ctx(j, X11, r->rm);
        E(j, (L(mov_rs) ? 0x2a000000u : 0x2a200000u) | SHR(r) | (X11 << 16) | (XZR << 5) | X12);
        str_ctx(j, X12, r->rd); return 1;
    }
    if (L(add_rs) || L(sub_rs) || L(and_rs) || L(bic_rs) || L(orr_rs) || L(orn_rs) || L(eor_rs)) {
        uint32_t op = L(add_rs) ? 0x0b000000u : L(sub_rs) ? 0x4b000000u : L(and_rs) ? 0x0a000000u : L(bic_rs) ? 0x0a200000u :
                      L(orr_rs) ? 0x2a000000u : L(orn_rs) ? 0x2a200000u : 0x4a000000u;
        ldr_ctx(j, X11, r->rn); ldr_ctx(j, X12, r->rm);
        E(j, op | SHR(r) | (X12 << 16) | (X11 << 5) | X13);
        str_ctx(j, X13, r->rd); return 1;
    }
    if (L(rsb_rs)) {
        ldr_ctx(j, X11, r->rn); ldr_ctx(j, X12, r->rm);
        E(j, 0x0b000000u | SHR(r) | (X12 << 16) | (XZR << 5) | X13);   /* x13 = shifted */
        E(j, 0x4b000000u | (X11 << 16) | (X13 << 5) | X13);
        str_ctx(j, X13, r->rd); return 1;
    }
    if (L(adds_rs) || L(subs_rs) || L(cmp_rs) || L(cmn_rs) || L(cmp_rs_bcc)) {
        int sub = L(subs_rs) || L(cmp_rs) || L(cmp_rs_bcc), wr = L(adds_rs) || L(subs_rs);
        ldr_ctx(j, X11, r->rn); ldr_ctx(j, X12, r->rm);
        E(j, (sub ? 0x6b000000u : 0x2b000000u) | SHR(r) | (X12 << 16) | (X11 << 5) | (wr ? X13 : XZR));
        if (wr) str_ctx(j, X13, r->rd);
        flags_all(j);
        return 1;
    }
    if (L(movs_rs) || L(mvns_rs)) {
        ldr_ctx(j, X11, r->rm);
        E(j, (L(movs_rs) ? 0x2a000000u : 0x2a200000u) | (X11 << 16) | (XZR << 5) | X12);
        str_ctx(j, X12, r->rd); flags_nz(j, X12, 0, 0); return 1;
    }
    if (L(ands_rs) || L(bics_rs) || L(orrs_rs) || L(eors_rs) || L(tst_rs) || L(teq_rs) || L(muls)) {
        uint32_t op = (L(ands_rs) || L(tst_rs)) ? 0x0a000000u : L(bics_rs) ? 0x0a200000u : L(orrs_rs) ? 0x2a000000u :
                      L(muls) ? 0x1b007c00u /* madd wzr */ : 0x4a000000u;
        ldr_ctx(j, X11, r->rn); ldr_ctx(j, X12, r->rm);
        E(j, op | (X12 << 16) | (X11 << 5) | X13);
        if (!L(tst_rs) && !L(teq_rs)) str_ctx(j, X13, r->rd);
        flags_nz(j, X13, 0, 0); return 1;
    }
    if (L(lsls_i) || L(lsrs_i) || L(asrs_i)) {
        unsigned n = r->ra;
        ldr_ctx(j, X11, r->rm);
        if (L(lsls_i)) E(j, 0x53000000u | (((32 - n) & 31) << 16) | ((31 - n) << 10) | (X11 << 5) | X12);
        else if (L(lsrs_i)) { if (n < 32) E(j, 0x53000000u | (n << 16) | (31u << 10) | (X11 << 5) | X12); else movw(j, X12, 0); }
        else E(j, 0x13000000u | ((n < 32 ? n : 31) << 16) | (31u << 10) | (X11 << 5) | X12);
        unsigned cb = L(lsls_i) ? 32 - n : n - 1;           /* the carry: bit cb of the operand */
        E(j, 0x53000000u | (cb << 16) | (cb << 10) | (X11 << 5) | X14);   /* ubfx w14, w11, #cb, #1 */
        str_ctx(j, X12, r->rd);
        flags_nz(j, X12, 3, X14);
        return 1;
    }
    if (L(lslv) || L(lsrv) || L(asrv)) {
        ldr_ctx(j, X11, r->rn); ldr_ctx(j, X12, r->rm);
        logic_imm(j, 0, X12, X12, 0xff);
        E(j, 0x7100001fu | (32u << 10) | (X12 << 5));        /* cmp w12, #32 */
        if (L(asrv)) {
            movw(j, X13, 31);
            E(j, 0x1a800000u | (X13 << 16) | (3u << 12) | (X12 << 5) | X12);   /* csel w12, w12, w13, lo */
            E(j, 0x1ac02800u | (X12 << 16) | (X11 << 5) | X13);
        } else {
            E(j, (L(lslv) ? 0x1ac02000u : 0x1ac02400u) | (X12 << 16) | (X11 << 5) | X13);
            E(j, 0x1a800000u | (XZR << 16) | (3u << 12) | (X13 << 5) | X13);   /* csel w13, w13, wzr, lo */
        }
        str_ctx(j, X13, r->rd);
        j->fv = 0;
        return 1;
    }
    if (L(sxth) || L(sxtb) || L(uxth) || L(uxtb) || L(sxtah) || L(sxtab) || L(uxtah) || L(uxtab)) {
        ldr_ctx(j, X12, r->rm);
        if (r->x) E(j, 0x13800000u | (X12 << 16) | ((uint32_t)r->x << 10) | (X12 << 5) | X12);   /* ror */
        unsigned opt = (L(sxth) || L(sxtah)) ? 5 : (L(sxtb) || L(sxtab)) ? 4 : (L(uxth) || L(uxtah)) ? 1 : 0;
        if (L(sxth) || L(sxtb) || L(uxth) || L(uxtb)) {
            static const uint32_t ext[6] = { 0x53001c00u, 0x53003c00u, 0, 0, 0x13001c00u, 0x13003c00u };   /* uxtb uxth - - sxtb sxth */
            E(j, ext[opt] | (X12 << 5) | X13);
        } else {
            ldr_ctx(j, X11, r->rn);
            E(j, 0x0b200000u | (X12 << 16) | (opt << 13) | (X11 << 5) | X13);   /* add w13, w11, w12, <ext> */
        }
        str_ctx(j, X13, r->rd);
        return 1;
    }
    if (L(ubfx)) {
        ldr_ctx(j, X11, r->rn);
        if (r->x) E(j, 0x53000000u | ((uint32_t)r->x << 16) | (31u << 10) | (X11 << 5) | X11);
        if (r->imm != ~0u) logic_imm(j, 0, X11, X11, r->imm);
        str_ctx(j, X11, r->rd); return 1;
    }
    if (L(sbfx)) {
        unsigned s = r->ra;
        ldr_ctx(j, X11, r->rn);
        if (r->x) E(j, 0x53000000u | ((uint32_t)r->x << 16) | (31u << 10) | (X11 << 5) | X11);
        if (s) {
            E(j, 0x53000000u | (((32 - s) & 31) << 16) | ((31 - s) << 10) | (X11 << 5) | X11);
            E(j, 0x13000000u | (s << 16) | (31u << 10) | (X11 << 5) | X11);
        }
        str_ctx(j, X11, r->rd); return 1;
    }
    if (L(clz) || L(rev)) { ldr_ctx(j, X11, r->rm); E(j, (L(clz) ? 0x5ac01000u : 0x5ac00800u) | (X11 << 5) | X12); str_ctx(j, X12, r->rd); return 1; }
    if (L(mul) || L(mla) || L(mls)) {
        ldr_ctx(j, X11, r->rn); ldr_ctx(j, X12, r->rm);
        unsigned ra = XZR;
        if (!L(mul)) { ldr_ctx(j, X13, r->ra); ra = X13; }
        E(j, (L(mls) ? 0x1b008000u : 0x1b000000u) | (X12 << 16) | (ra << 10) | (X11 << 5) | X14);
        str_ctx(j, X14, r->rd); return 1;
    }
    if (L(umull) || L(smull) || L(umlal) || L(smlal)) {
        int uns = L(umull) || L(umlal), acc = L(umlal) || L(smlal);
        ldr_ctx(j, X11, r->rn); ldr_ctx(j, X12, r->rm);
        unsigned ra = XZR;
        if (acc) {
            ldr_ctx(j, X13, r->rd); ldr_ctx(j, X14, r->ra);
            E(j, 0xaa000000u | (X14 << 16) | (32u << 10) | (X13 << 5) | X13);   /* orr x13, x13, x14, lsl #32 */
            ra = X13;
        }
        E(j, (uns ? 0x9ba00000u : 0x9b200000u) | (X12 << 16) | (ra << 10) | (X11 << 5) | X15);
        str_ctx(j, X15, r->rd);
        E(j, 0xd360fc00u | (X15 << 5) | X15);           /* lsr x15, x15, #32 */
        str_ctx(j, X15, r->ra);
        return 1;
    }
    if (L(sdiv) || L(udiv)) {
        ldr_ctx(j, X11, r->rn); ldr_ctx(j, X12, r->rm);
        E(j, (L(sdiv) ? 0x1ac00c00u : 0x1ac00800u) | (X12 << 16) | (X11 << 5) | X13);
        str_ctx(j, X13, r->rd); return 1;
    }
    /* loads and stores */
    {
        static const hfn lri[8] = { h_ldr_ri, h_ldrh_ri, h_ldrb_ri, h_ldrsh_ri, h_ldrsb_ri, h_str_ri, h_strh_ri, h_strb_ri };
        static const hfn lrr[8] = { h_ldr_rr, h_ldrh_rr, h_ldrb_rr, h_ldrsh_rr, h_ldrsb_rr, h_str_rr, h_strh_rr, h_strb_rr };
        static const hfn lpre[8] = { h_ldr_pre, h_ldrh_pre, h_ldrb_pre, h_ldrsh_pre, h_ldrsb_pre, h_str_pre, h_strh_pre, h_strb_pre };
        static const hfn lpost[8] = { h_ldr_post, h_ldrh_post, h_ldrb_post, h_ldrsh_post, h_ldrsb_post, h_str_post, h_strh_post, h_strb_post };
        for (unsigned op = 0; op < 8; op++) {
            int st = op >= 5;
            if (fn == lri[op] || fn == lrr[op]) {
                sync_pc(j, r->pc);
                if (fn == lri[op]) addr_ri(j, r);
                else { ldr_ctx(j, X11, r->rn); ldr_ctx(j, X12, r->rm); E(j, 0x0b000000u | ((uint32_t)r->x << 10) | (X12 << 16) | (X11 << 5) | X10); }
                if (st) { ldr_ctx(j, X13, r->rd); mem_op(j, op, X13, X10); }
                else { mem_op(j, op, X13, X10); str_ctx(j, X13, r->rd); }
                return 1;
            }
            if (fn == lpre[op] || fn == lpost[op]) {
                sync_pc(j, r->pc);
                ldr_ctx(j, X11, r->rn);
                add_imm(j, 0, X12, X11, r->imm);            /* x12 = rn + imm */
                unsigned a = fn == lpre[op] ? X12 : X11;
                if (st) { ldr_ctx(j, X13, r->rd); mem_op(j, op, X13, a); str_ctx(j, X12, r->rn); }
                else { mem_op(j, op, X13, a); str_ctx(j, X12, r->rn); str_ctx(j, X13, r->rd); }
                return 1;
            }
        }
    }
    if (L(ldr_a)) { sync_pc(j, r->pc); movw(j, X10, r->imm); mem_op(j, 0, X13, X10); str_ctx(j, X13, r->rd); return 1; }
    if (L(ldrd_ri) || L(strd_ri)) {
        sync_pc(j, r->pc);
        addr_ri(j, r);
        add_imm(j, 0, X11, X10, 4);
        if (L(ldrd_ri)) { mem_op(j, 0, X12, X10); mem_op(j, 0, X13, X11); str_ctx(j, X12, r->rd); str_ctx(j, X13, r->ra); }
        else { ldr_ctx(j, X12, r->rd); mem_op(j, 5, X12, X10); ldr_ctx(j, X13, r->ra); mem_op(j, 5, X13, X11); }
        return 1;
    }
    if (L(push)) {
        sync_pc(j, r->pc);
        ldr_ctx(j, X11, 13);
        add_imm(j, 0, X10, X11, 0u - 4u * r->ra);      /* x10 = new SP */
        unsigned k = 0;
        for (uint32_t l = r->imm; l; l &= l - 1, k++) {
            add_imm(j, 0, X11, X10, 4 * k);
            ldr_ctx(j, X12, (unsigned)__builtin_ctz(l));
            mem_op(j, 5, X12, X11);
        }
        str_ctx(j, X10, 13);
        return 1;
    }
    if (L(pop) || L(pop_pc)) {
        sync_pc(j, r->pc);
        ldr_ctx(j, X16, 13);
        unsigned k = 0;
        for (uint32_t l = r->imm; l; l &= l - 1, k++) {
            add_imm(j, 0, X17, X16, 4 * k);
            mem_op(j, 0, k, X17);                       /* x0.. hold the values: all loads before any write */
        }
        k = 0;
        for (uint32_t l = r->imm; l; l &= l - 1, k++)
            if (__builtin_ctz(l) != 15) str_ctx(j, k, (unsigned)__builtin_ctz(l));
        add_imm(j, 0, X16, X16, 4 * k);
        str_ctx(j, X16, 13);
        if (L(pop_pc)) { movr(j, X9, k - 1); goto_ind(j); *skip = 1; }
        return 1;
    }
    if (L(bx)) { ldr_ctx(j, X9, r->rm); goto_ind(j); *skip = 1; return 1; }
    if (L(blx)) {
        ldr_ctx(j, X9, r->rm);
        guest_addr(j, X10, r->pc + 2); logic_imm(j, 1, X10, X10, 1); str_ctx(j, X10, 14);
        goto_ind(j); *skip = 1; return 1;
    }
    if (L(dmb)) { E(j, 0xd5033bbfu); return 1; }   /* dmb ish */
    /* LDM / STM (no PC) and VLD1 / VST1 (whole D registers): as their handlers; an access that crosses a page end
     * takes the handler (its decoder path leaves the exact partial state of a fault) */
    if (L(ldm)) {
        sync_pc(j, r->pc);
        ldr_ctx(j, X16, r->rn);
        uint32_t n = 4u * r->ra;
        if (r->x & 2) add_imm(j, 0, X17, X16, 0u - n); else movr(j, X17, X16);   /* w17 = the lowest address */
        unsigned k = 0;
        for (uint32_t l = r->imm; l; l &= l - 1, k++) {
            if (k) add_imm(j, 0, X15, X17, 4 * k);
            mem_op(j, 0, k, k ? X15 : X17);
        }
        if ((r->x & 1) && !(r->imm & (1u << r->rn))) {
            add_imm(j, 0, X16, X16, (r->x & 2) ? 0u - n : n);
            str_ctx(j, X16, r->rn);
        }
        k = 0;
        for (uint32_t l = r->imm; l; l &= l - 1, k++) str_ctx(j, k, (unsigned)__builtin_ctz(l));
        return 1;
    }
    if (L(stm) || L(vld1) || L(vst1)) {
        int simd = !L(stm);
        uint32_t n = simd ? 8u * r->ra : 4u * r->ra;
        unsigned slow = lab_new(j), done = lab_new(j);
        sync_pc(j, r->pc);
        ldr_ctx(j, X16, r->rn);
        if (!simd && (r->x & 2)) add_imm(j, 0, X17, X16, 0u - n); else movr(j, X17, X16);
        logic_imm(j, 0, X11, X17, 0xfffu);
        add_imm(j, 0, X11, X11, n);
        E(j, 0x7140001fu | (1u << 10) | (X11 << 5));  /* cmp w11, #0x1000 (#1, lsl #12) */
        bcond_to(j, 8, slow);                          /* hi: crosses */
        E(j, 0x8b204000u | (X17 << 16) | (XMB << 5) | X15);   /* add x15, x21, w17, uxtw: the host address */
        if (L(stm)) {
            unsigned k = 0;
            for (uint32_t l = r->imm; l; l &= l - 1, k++) {
                ldr_ctx(j, X12, (unsigned)__builtin_ctz(l));
                E(j, 0xb9000000u | (k << 10) | (X15 << 5) | X12);       /* str w12, [x15, #4k] */
            }
        } else {
            for (unsigned q = 0; q < r->ra; q++) {
                uint32_t doff = CTX_D + 8u * (r->rd + q);
                if (L(vld1)) { ldrx_off(j, X12, X15, 8 * q); strx_off(j, X12, XC, doff); }
                else { ldrx_off(j, X12, XC, doff); strx_off(j, X12, X15, 8 * q); }
            }
        }
        if (simd ? r->x != 0 : (r->x & 1)) {
            if (simd && r->x == 2) { ldr_ctx(j, X12, r->rm); E(j, 0x0b000000u | (X12 << 16) | (X16 << 5) | X16); }
            else add_imm(j, 0, X16, X16, (!simd && (r->x & 2)) ? 0u - n : n);
            str_ctx(j, X16, r->rn);
        }
        b_to(j, done);
        lab_bind(j, slow);
        sync_pc(j, r->pc);
        if (!call_c(j, t, r, fn, lexit0)) return 0;
        lab_bind(j, done);
        j->fv = 0;
        return 1;
    }
    /* VFP arithmetic on the host FPU, which runs in the guest's FPSCR mode here (as for the C handlers): the same
     * operations in the same operand order as their C expressions (built with -ffp-contract=off), so results, NaN
     * choice and cumulative flags match. v0..v2 only (caller-saved). */
    {
        static const hfn f3s[8] = { h_vadd_s, h_vsub_s, h_vmul_s, h_vdiv_s, h_vnmul_s, h_vmla_s, h_vmls_s, 0 };
        static const hfn f3d[8] = { h_vadd_d, h_vsub_d, h_vmul_d, h_vdiv_d, h_vnmul_d, h_vmla_d, h_vmls_d, 0 };
        static const uint32_t op[7] = { 0x1e202800u, 0x1e203800u, 0x1e200800u, 0x1e201800u, 0x1e208800u, 0x1e200800u, 0x1e200800u };
        for (unsigned k = 0; k < 7; k++) {
            if (fn != f3s[k] && fn != f3d[k]) continue;
            int dbl = fn == f3d[k];
            uint32_t ty = dbl ? 1u << 22 : 0, ld = dbl ? 0xfd400000u : 0xbd400000u, st = dbl ? 0xfd000000u : 0xbd000000u, sz = dbl ? 8u : 4u;
            E(j, ld | ((CTX_D + sz * r->rn) / sz) << 10 | (XC << 5) | 0);            /* v0 = a */
            E(j, ld | ((CTX_D + sz * r->rm) / sz) << 10 | (XC << 5) | 1);            /* v1 = b */
            E(j, op[k] | ty | (1u << 16) | (0u << 5) | 0);                            /* v0 = a op b */
            if (k >= 5) {
                E(j, ld | ((CTX_D + sz * r->rd) / sz) << 10 | (XC << 5) | 2);        /* v2 = d */
                E(j, (k == 5 ? 0x1e202800u : 0x1e203800u) | ty | (0u << 16) | (2u << 5) | 0);   /* v0 = d +/- a * b */
            }
            E(j, st | ((CTX_D + sz * r->rd) / sz) << 10 | (XC << 5) | 0);
            return 1;
        }
    }
    /* VFP moves, loads and stores: the register file is integer data here (D at CTX_D, S as its 32-bit words) */
    if (L(vmovr_s)) { ldrw_off(j, X9, XC, CTX_D + 4u * r->rm); E(j, 0xb9000000u | (((CTX_D + 4u * r->rd) / 4) << 10) | (XC << 5) | X9); return 1; }
    if (L(vmovr_d)) { ldrx_off(j, X9, XC, CTX_D + 8u * r->rm); strx_off(j, X9, XC, CTX_D + 8u * r->rd); return 1; }
    if (L(vmov_rs)) { ldrw_off(j, X9, XC, CTX_D + 4u * r->rm); str_ctx(j, X9, r->rd); return 1; }
    if (L(vmov_sr)) { ldr_ctx(j, X9, r->rd); E(j, 0xb9000000u | (((CTX_D + 4u * r->rm) / 4) << 10) | (XC << 5) | X9); return 1; }
    if (L(vmov_rrd)) { ldrx_off(j, X9, XC, CTX_D + 8u * r->rm); str_ctx(j, X9, r->rd); E(j, 0xd360fc00u | (X9 << 5) | X9); str_ctx(j, X9, r->ra); return 1; }
    if (L(vmov_drr)) {
        ldr_ctx(j, X9, r->rd); ldr_ctx(j, X10, r->ra);
        E(j, 0xaa000000u | (X10 << 16) | (32u << 10) | (X9 << 5) | X9);   /* orr x9, x9, x10, lsl #32 */
        strx_off(j, X9, XC, CTX_D + 8u * r->rm); return 1;
    }
    if (L(vldr_s) || L(vldr_s_a) || L(vstr_s)) {
        sync_pc(j, r->pc);
        if (L(vldr_s_a)) movw(j, X10, r->imm); else addr_ri(j, r);
        if (L(vstr_s)) { ldrw_off(j, X13, XC, CTX_D + 4u * r->rd); mem_op(j, 5, X13, X10); }
        else { mem_op(j, 0, X13, X10); E(j, 0xb9000000u | (((CTX_D + 4u * r->rd) / 4) << 10) | (XC << 5) | X13); }
        return 1;
    }
    if (L(vldr_d) || L(vldr_d_a)) {
        sync_pc(j, r->pc);
        if (L(vldr_d_a)) movw(j, X10, r->imm); else addr_ri(j, r);
        E(j, 0xf8604800u | (X10 << 16) | (XMB << 5) | X13);             /* ldr x13, [x21, w10, uxtw] */
        strx_off(j, X13, XC, CTX_D + 8u * r->rd);
        return 1;
    }
    if (L(vstr_d)) {        /* two words in order, as the decoders store across a page end */
        sync_pc(j, r->pc);
        addr_ri(j, r);
        add_imm(j, 0, X11, X10, 4);
        ldrx_off(j, X13, XC, CTX_D + 8u * r->rd);
        mem_op(j, 5, X13, X10);
        E(j, 0xd360fc00u | (X13 << 5) | X13);
        mem_op(j, 5, X13, X11);
        return 1;
    }
    if (L(mrc_tpidrurw) || L(mrc_tpidruro)) {
        ldrw_off(j, X9, XCPU, L(mrc_tpidrurw) ? offsetof(arm32_cpu, tpidrurw) : offsetof(arm32_cpu, tpidruro));
        str_ctx(j, X9, r->rd); return 1;
    }
    if (L(it)) { set_itstate(j, r->imm); return 1; }
    if (L(itc)) {
        set_itstate(j, r->imm);
        unsigned skipl = lab_new(j);
        cond_fail_to(j, r->x, skipl);
        int fv = j->fv;
        unsigned dummy = 0;
        hfn f2 = b->r[i + 1].fn;
        if (!jit_rec(j, t, b, i + 1, f2, lexit0, &dummy)) return 0;
        (void)fv;
        lab_bind(j, skipl);
        j->fv = 0;
        *skip = 1;
        return 1;
    }
    /* direct branches: only as a block's last instruction, followed by its end record */
    if (L(b) || L(bl)) {
        if (L(bl)) { guest_addr(j, X9, r->pc + 4); logic_imm(j, 1, X9, X9, 1); str_ctx(j, X9, 14); }
        goto_link(j, r->imm, i);
        *skip = 1;                                      /* the end record is never reached */
        return 1;
    }
    if (L(bcc) || L(cbz) || L(cbnz)) {
        unsigned taken = lab_new(j);
        if (L(bcc)) {
            if (r->x >= 14) b_to(j, taken);
            else {
                if (!(j->fv == 2 || (j->fv == 1 && r->x <= 1) || (j->fv == 1 && (r->x == 4 || r->x == 5)))) flags_load(j);
                bcond_to(j, r->x, taken);
            }
        } else {
            ldr_ctx(j, X11, r->rn);
            cbz_to(j, 0, L(cbnz), X11, taken);
        }
        const prec *e = &b->r[i + 1];               /* the end record: not taken */
        int fv = j->fv;
        goto_link(j, e->imm, i + 1);
        lab_bind(j, taken);
        j->fv = fv;
        goto_link(j, r->imm, i);
        *skip = 1;
        return 1;
    }
    if (L(end)) { goto_link(j, r->imm, i); return 1; }
    /* anything else: its C handler; a block's last instruction that may branch by a tail call */
    if (last) {
        t->calls[7]++;
        sync_pc(j, r->pc);
        tail_to(j, fn, r);
        *skip = 1;
        return 1;
    }
    sync_pc(j, r->pc);
    return call_c(j, t, r, fn, lexit0);
#undef L
}

/* ---------------- per thread ---------------- */
static struct jit *jit_state(struct arm32_cache *k)
{
    if (k->jit || k->jit_off) return k->jit;
    const struct arm32_jit_host *h = arm32_jit_host;
    struct jit *t = arm32_host_alloc(sizeof *t);
    void *ja = t ? arm32_host_alloc(sizeof(jasm)) : 0;
    uint8_t *d = ja ? arm32_host_alloc(JIT_DATA) : 0;
    uint32_t (*rf)[2] = d ? arm32_host_alloc(JIT_MAXRF * 8) : 0;
    void *rw = 0, *rx = 0;
    uint32_t st = rf ? h->map(JIT_CODE, &rw, &rx) : 0xc0000017u;   /* STATUS_NO_MEMORY */
    if (st) {
        GST_ADD(jit_fail, 1);
        __atomic_store_n(&gst.jit_status, st, __ATOMIC_RELAXED);
        if (rf) arm32_host_free(rf, JIT_MAXRF * 8);
        if (d) arm32_host_free(d, JIT_DATA);
        if (ja) arm32_host_free(ja, sizeof(jasm));
        if (t) arm32_host_free(t, sizeof *t);
        k->jit_off = 1;
        return 0;
    }
    GST_ADD(jit_maps, 1);
    t->rw = rw; t->rx = rx; t->data = d; t->rf = rf; t->jasm = ja;
    k->jit = t;
    return t;
}
static void jit_reset(struct arm32_cache *k)
{
    struct jit *t = k->jit;
    if (!t) return;
    if (t->table && arm32_jit_host->table_free) arm32_jit_host->table_free(t->table);
    t->table = 0;
    t->used = t->dused = t->nrf = 0;
    GST_ADD(jit_resets, 1);
}
static void jit_free(struct arm32_cache *k)
{
    struct jit *t = k->jit;
    if (!t) return;
    for (unsigned i = 0; i < 8; i++) GST_ADD(jit_calls[i], t->calls[i]);
    if (t->table && arm32_jit_host->table_free) arm32_jit_host->table_free(t->table);
    arm32_jit_host->unmap(t->rw, t->rx, JIT_CODE);
    arm32_host_free(t->rf, JIT_MAXRF * 8);
    arm32_host_free(t->data, JIT_DATA);
    arm32_host_free(t->jasm, sizeof(jasm));
    arm32_host_free(t, sizeof *t);
    k->jit = 0;
}

/* Translate b. 1: installed; 0: refused (b stays threaded); -1: no room, the whole cache started over (b is gone). */
static int jit_block(struct arm32_cache *k, blk *b)
{
    struct jit *t = jit_state(k);
    if (!t) return 0;
    uint32_t bound = 256 + (b->nr + 2u) * 640u;   /* above the most one record emits (an IT-conditional PUSH) */
    if (t->used + bound > JIT_CODE || t->nrf >= JIT_MAXRF || t->dused + (b->nr + 1u) * 2 * sizeof(prec) > JIT_DATA)
        return -1;
    /* unwind data, then the function. Header: FunctionLength (words, filled in below), Vers 0, X 0, E 0, no epilogue
     * scopes, 3 code words. Codes, in unwind order: set_fp (mov x29, sp), save_regp x23 x24 at sp + 48, save_regp x21
     * x22 at sp + 32, save_regp x19 x20 at sp + 16, save_fplr_x 64 (stp x29, lr, [sp, #-64]!), end, nop padding. */
    uint32_t *xd = (uint32_t *)(t->rw + t->used);
    static const uint8_t codes[12] = { 0xe1, 0xc9, 0x06, 0xc8, 0x84, 0xc8, 0x02, 0x87, 0xe4, 0xe3, 0xe3, 0xe3 };
    uint32_t xoff = t->used, foff = t->used + 16;
    __builtin_memcpy(&xd[1], codes, 12);
    jasm *jp = t->jasm;
#define j (*jp)
    __builtin_memset(&j, 0, sizeof j);
    j.start = j.p = (uint32_t *)(t->rw + foff);
    j.limit = (uint32_t *)(t->rw + t->used + bound - 64);
    j.bpc = b->r[0].pc;
    j.synced = ~0u;
    unsigned lexit = j.lexit = lab_new(&j);
    j.lchain = lab_new(&j); j.lind = lab_new(&j); j.lmiss = lab_new(&j);
    prologue(&j);
    /* the records, then the end record (r[nr]) unless a branch or a tail call left before it */
    for (unsigned i = 0; i <= b->nr && !j.bad; i++) {
        unsigned skip = 0;
        hfn fn = i ? b->r[i].fn : b->fn0;
        if (!jit_rec(&j, t, b, i, fn, lexit, &skip)) j.bad = 1;
        i += skip;
        if (j.p > j.limit) j.bad = 1;
    }
    lab_bind(&j, lexit);
    restore(&j);
    E(&j, 0xd65f03c0u);                             /* ret */
    tails(&j);
    if ((j.p - j.start) & 1) E(&j, 0xd503201fu);    /* nop: the pool is 8-aligned (start is 16-aligned) */
    for (unsigned i = 0; i < j.nlit; i++) {
        lab_bind(&j, j.litlab[i]);
        E(&j, (uint32_t)j.lit[i]); E(&j, (uint32_t)(j.lit[i] >> 32));
    }
    if (j.p > j.limit + 16) j.bad = 1;
    if (j.bad) { GST_ADD(jit_refused, 1); return 0; }
    jresolve(&j);
    uint32_t len = (uint32_t)((uint8_t *)j.p - (t->rw + foff));
    xd[0] = (len / 4) | (3u << 27);
    t->used = (foff + len + 15) & ~15u;
    arm32_jit_host->flush(t->rx + xoff, foff + len - xoff);
    t->rf[t->nrf][0] = foff;
    t->rf[t->nrf][1] = xoff;
    t->nrf++;
    if (arm32_jit_host->table_new) {
        if (!t->table) t->table = arm32_jit_host->table_new(t->rf, t->nrf, JIT_MAXRF, (uintptr_t)t->rx, (uintptr_t)t->rx + JIT_CODE);
        else arm32_jit_host->table_grow(t->table, t->nrf);
    }
    GST_ADD(jit_blocks, 1);
    GST_ADD(jit_bytes, len + 16);
    b->r[0].fn = (hfn)(uintptr_t)(t->rx + foff);
    return 1;
#undef j
}
