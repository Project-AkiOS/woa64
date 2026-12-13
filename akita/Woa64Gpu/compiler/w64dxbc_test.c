/*
 * w64dxbc_test: the DXBC front end's host test (build.sh test runs it).
 *  - semantic unit tests: tiny SM4 programs assembled here, translated to NIR, constant-folded on the host, the
 *    values stored to the outputs compared bit for bit with what D3D10 defines;
 *  - robustness: malformed and randomly mutated blobs must fail cleanly;
 *  - blob sets: every .dxbc file of each directory given (-r DIR: every vertex and pixel shader must compile,
 *    -o DIR: report only) compiled to Valhall, one line per blob and a summary. A missing directory is skipped.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <dirent.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "w64dxbc.h"
#include "w64gpucc.h"

#include "compiler/glsl_types.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"

/* -- a mini assembler ------------------------------------------------------------------------------------------- */

struct prog {
   uint32_t t[512];
   unsigned n, start;
};

enum { T_TEMP = 0, T_INPUT = 1, T_OUTPUT = 2, T_XTEMP = 3, T_IMM = 4, T_SAMPLER = 6, T_RESOURCE = 7, T_CB = 8,
       T_ICB = 9, T_DEPTH = 12, T_NULL = 13 };

#define SWZ(x, y, z, w) ((x) | (y) << 2 | (z) << 4 | (w) << 6)
#define XYZW SWZ(0, 1, 2, 3)
#define NEG 1
#define ABS 2

static void
op(struct prog *p, unsigned opcode, uint32_t flags)
{
   p->start = p->n;
   p->t[p->n++] = opcode | flags;
}

static void
end(struct prog *p)
{
   p->t[p->start] |= (p->n - p->start) << 24;
}

/* a whole instruction without operands */
static void
op0(struct prog *p, unsigned opcode, uint32_t flags)
{
   op(p, opcode, flags);
   end(p);
}

static void
word(struct prog *p, uint32_t w)
{
   p->t[p->n++] = w;
}

/* destination (mask mode), 1-D immediate index */
static void
dst(struct prog *p, unsigned type, unsigned reg, unsigned mask)
{
   word(p, 2 | mask << 4 | type << 12 | 1u << 20);
   word(p, reg);
}

static void
src_mod(struct prog *p, unsigned type, unsigned reg, unsigned swz, unsigned mod)
{
   word(p, 2 | 1u << 2 | swz << 4 | type << 12 | 1u << 20 | (mod ? 1u << 31 : 0));
   if (mod)
      word(p, 1 | mod << 6);
   word(p, reg);
}

static void
src(struct prog *p, unsigned type, unsigned reg, unsigned swz)
{
   src_mod(p, type, reg, swz, 0);
}

/* select_1 */
static void
sel(struct prog *p, unsigned type, unsigned reg, unsigned comp)
{
   word(p, 2 | 2u << 2 | comp << 4 | type << 12 | 1u << 20);
   word(p, reg);
}

static void
imm4(struct prog *p, uint32_t x, uint32_t y, uint32_t z, uint32_t w)
{
   word(p, 2 | T_IMM << 12);
   word(p, x);
   word(p, y);
   word(p, z);
   word(p, w);
}

static void
immf(struct prog *p, float x, float y, float z, float w)
{
   union { float f; uint32_t u; } a = {x}, b = {y}, c = {z}, d = {w};
   imm4(p, a.u, b.u, c.u, d.u);
}

static void
imm1(struct prog *p, uint32_t v)
{
   word(p, 1 | T_IMM << 12);
   word(p, v);
}

static void
cb(struct prog *p, unsigned slot, unsigned element, unsigned swz)
{
   word(p, 2 | 1u << 2 | swz << 4 | T_CB << 12 | 2u << 20);
   word(p, slot);
   word(p, element);
}

/* declarations */
static void
dcl_temps(struct prog *p, unsigned n)
{
   op(p, W64DXBC_OP_DCL_TEMPS, 0);
   word(p, n);
   end(p);
}

static void
dcl_output(struct prog *p, unsigned reg, unsigned mask)
{
   op(p, W64DXBC_OP_DCL_OUTPUT, 0);
   dst(p, T_OUTPUT, reg, mask);
   end(p);
}

static void
dcl_input_ps(struct prog *p, unsigned reg, unsigned mask, unsigned interp)
{
   op(p, W64DXBC_OP_DCL_INPUT_PS, interp << 11);
   dst(p, T_INPUT, reg, mask);
   end(p);
}

static void
dcl_input(struct prog *p, unsigned reg, unsigned mask)
{
   op(p, W64DXBC_OP_DCL_INPUT, 0);
   dst(p, T_INPUT, reg, mask);
   end(p);
}

static void
dcl_cb(struct prog *p, unsigned slot, unsigned size)
{
   op(p, W64DXBC_OP_DCL_CONSTANT_BUFFER, 0);
   word(p, 2 | 1u << 2 | XYZW << 4 | T_CB << 12 | 2u << 20);
   word(p, slot);
   word(p, size);
   end(p);
}

static void
dcl_sampler(struct prog *p, unsigned s)
{
   op(p, W64DXBC_OP_DCL_SAMPLER, 0);
   word(p, T_SAMPLER << 12 | 1u << 20);
   word(p, s);
   end(p);
}

static void
dcl_resource_2d(struct prog *p, unsigned t)
{
   op(p, W64DXBC_OP_DCL_RESOURCE, 3u << 11);
   word(p, T_RESOURCE << 12 | 1u << 20);
   word(p, t);
   word(p, 0x5555); /* float x4 */
   end(p);
}

struct sig_el {
   const char *name;
   unsigned index, sysval, type, reg, mask;
};

/* A DXBC container: SHDR (program type, SM 4.0) and the signatures. Returns its size. */
static size_t
container(uint8_t *out, size_t cap, unsigned type, const struct prog *p, const struct sig_el *in, unsigned nin,
          const struct sig_el *outs, unsigned nout)
{
   uint8_t chunk[3][4096];
   size_t clen[3];
   const char *tags[3] = {"ISGN", "OSGN", "SHDR"};
   for (unsigned k = 0; k < 2; ++k) {
      const struct sig_el *e = k ? outs : in;
      unsigned n = k ? nout : nin;
      uint8_t *c = chunk[k];
      size_t names = 8 + 24 * n;
      memset(c, 0, sizeof(chunk[k]));
      memcpy(c, &n, 4);
      c[4] = 8;
      for (unsigned i = 0; i < n; ++i) {
         uint32_t v[6] = {(uint32_t)names, e[i].index, e[i].sysval, e[i].type, e[i].reg, e[i].mask | e[i].mask << 8};
         memcpy(c + 8 + 24 * i, v, sizeof(v));
         strcpy((char *)c + names, e[i].name);
         names += strlen(e[i].name) + 1;
      }
      clen[k] = (names + 3) & ~3u;
   }
   uint32_t hdr[2] = {type << 16 | 0x40, p->n + 2};
   memcpy(chunk[2], hdr, 8);
   memcpy(chunk[2] + 8, p->t, 4 * p->n);
   clen[2] = 8 + 4 * p->n;

   size_t total = 32 + 4 * 3;
   for (unsigned k = 0; k < 3; ++k)
      total += 8 + clen[k];
   if (total > cap)
      return 0;
   memset(out, 0, total);
   memcpy(out, "DXBC", 4);
   uint32_t one = 1, cnt = 3, tot = (uint32_t)total;
   memcpy(out + 20, &one, 4);
   memcpy(out + 24, &tot, 4);
   memcpy(out + 28, &cnt, 4);
   size_t at = 44;
   for (unsigned k = 0; k < 3; ++k) {
      uint32_t off = (uint32_t)at, len = (uint32_t)clen[k];
      memcpy(out + 32 + 4 * k, &off, 4);
      memcpy(out + at, tags[k], 4);
      memcpy(out + at + 4, &len, 4);
      memcpy(out + at + 8, chunk[k], clen[k]);
      at += 8 + clen[k];
   }
   return total;
}

/* -- evaluation ------------------------------------------------------------------------------------------------- */

static const void *nir_opts;
static unsigned failures, checks;

static nir_shader *
translate(const uint8_t *blob, size_t size, struct w64dxbc_nir_info *info)
{
   struct w64dxbc_nir_options o = {.nir_options = nir_opts};
   nir_shader *s = NULL;
   char e[256];
   if (w64dxbc_to_nir(blob, size, &o, &s, info, e, sizeof(e))) {
      printf("    translation failed: %s\n", e);
      return NULL;
   }
   return s;
}

static void
fold(nir_shader *s)
{
   bool progress;
   do {
      progress = false;
      NIR_PASS(progress, s, nir_lower_vars_to_ssa);
      NIR_PASS(progress, s, nir_opt_copy_prop);
      NIR_PASS(progress, s, nir_opt_constant_folding);
      NIR_PASS(progress, s, nir_opt_dead_cf);
      NIR_PASS(progress, s, nir_opt_remove_phis);
      NIR_PASS(progress, s, nir_opt_dce);
   } while (progress);
}

/* The value stored to the output variable at location (constant after folding); false if not constant. */
static bool
output_value(nir_shader *s, int location, uint32_t v[4], nir_def **def)
{
   nir_foreach_function_impl(impl, s) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
            if (in->intrinsic != nir_intrinsic_store_deref)
               continue;
            nir_variable *var = nir_intrinsic_get_var(in, 0);
            if (!var || var->data.mode != nir_var_shader_out || var->data.location != location)
               continue;
            nir_def *val = in->src[1].ssa;
            if (def)
               *def = val;
            for (unsigned c = 0; c < 4; ++c) {
               if (c >= val->num_components) {
                  v[c] = 0;
                  continue;
               }
               nir_scalar sc = nir_scalar_resolved(val, c);
               if (!nir_scalar_is_const(sc))
                  return false;
               v[c] = nir_scalar_as_uint(sc);
            }
            return true;
         }
      }
   }
   return false;
}

#define ANY_NAN 0x7fc0dead

static uint32_t
fb(float f)
{
   union { float f; uint32_t u; } x = {f};
   return x.u;
}

static bool
match(uint32_t got, uint32_t want)
{
   if (want == ANY_NAN)
      return (got & 0x7f800000) == 0x7f800000 && (got & 0x7fffff);
   return got == want;
}

static void
check4(const char *name, nir_shader *s, int location, uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
   uint32_t v[4], want[4] = {a, b, c, d};
   checks++;
   if (!s) {
      printf("  FAIL %s: no shader\n", name);
      failures++;
      return;
   }
   if (!output_value(s, location, v, NULL)) {
      printf("  FAIL %s: output %d not constant\n", name, location);
      nir_print_shader(s, stdout);
      failures++;
      return;
   }
   for (unsigned i = 0; i < 4; ++i) {
      if (!match(v[i], want[i])) {
         printf("  FAIL %s: got %08x %08x %08x %08x, want %08x %08x %08x %08x\n", name, v[0], v[1], v[2], v[3], a, b,
                c, d);
         failures++;
         return;
      }
   }
   printf("  ok   %s\n", name);
}

static void
check(const char *name, bool ok)
{
   checks++;
   if (!ok)
      failures++;
   printf("  %s %s\n", ok ? "ok  " : "FAIL", name);
}

/* A pixel shader writing targets o0..o(ntargets-1) (float). */
static nir_shader *
ps(const struct prog *p, unsigned ntargets, struct w64dxbc_nir_info *info)
{
   static const struct sig_el targets[4] = {
      {"SV_Target", 0, 64, 3, 0, 0xf}, {"SV_Target", 1, 64, 3, 1, 0xf},
      {"SV_Target", 2, 64, 3, 2, 0xf}, {"SV_Target", 3, 64, 3, 3, 0xf},
   };
   static const struct sig_el inputs[1] = {{"TEXCOORD", 0, 0, 3, 0, 0x3}};
   uint8_t blob[8192];
   struct w64dxbc_nir_info dummy;
   size_t n = container(blob, sizeof(blob), W64DXBC_PIXEL, p, inputs, 1, targets, ntargets);
   nir_shader *s = translate(blob, n, info ? info : &dummy);
   if (s)
      fold(s);
   return s;
}

static void
begin_ps(struct prog *p, unsigned ntargets, unsigned temps)
{
   memset(p, 0, sizeof(*p));
   for (unsigned i = 0; i < ntargets; ++i)
      dcl_output(p, i, 0xf);
   if (temps)
      dcl_temps(p, temps);
}

#define O(n) (FRAG_RESULT_DATA0 + (n))

static void
unit_tests(void)
{
   struct prog p;
   nir_shader *s;
   const uint32_t T = 0xffffffffu;

   printf("unit tests (constant-folded NIR):\n");

   /* 1: immediate swizzle */
   begin_ps(&p, 1, 0);
   op(&p, W64DXBC_OP_MOV, 0); dst(&p, T_OUTPUT, 0, 0xf);
   word(&p, 2 | 1u << 2 | SWZ(3, 2, 1, 0) << 4 | T_IMM << 12); /* l(1, 2, 3, 4).wzyx */
   word(&p, fb(1)); word(&p, fb(2)); word(&p, fb(3)); word(&p, fb(4)); end(&p);
   op0(&p, W64DXBC_OP_RET, 0);
   s = ps(&p, 1, NULL);
   check4("MOV immediate .wzyx", s, O(0), fb(4), fb(3), fb(2), fb(1));
   ralloc_free(s);

   /* 2: write mask: component i of the result goes to component i of the register */
   begin_ps(&p, 1, 1);
   op(&p, W64DXBC_OP_MOV, 0); dst(&p, T_TEMP, 0, 0xf); immf(&p, 1, 1, 1, 1); end(&p);
   op(&p, W64DXBC_OP_MOV, 0); dst(&p, T_TEMP, 0, 0xa); immf(&p, 5, 6, 7, 8); end(&p);
   op(&p, W64DXBC_OP_MOV, 0); dst(&p, T_OUTPUT, 0, 0xf); src(&p, T_TEMP, 0, XYZW); end(&p);
   op0(&p, W64DXBC_OP_RET, 0);
   s = ps(&p, 1, NULL);
   check4("write mask .yw", s, O(0), fb(1), fb(6), fb(1), fb(8));
   ralloc_free(s);

   /* 3: MAD with |x| and -x modifiers, swizzled temp source */
   begin_ps(&p, 1, 1);
   op(&p, W64DXBC_OP_MOV, 0); dst(&p, T_TEMP, 0, 0xf); immf(&p, 2, -4, 0.5f, 8); end(&p);
   op(&p, W64DXBC_OP_MAD, 0); dst(&p, T_OUTPUT, 0, 0xf); src(&p, T_TEMP, 0, SWZ(1, 0, 2, 3)); immf(&p, 3, 3, 3, 3);
   src_mod(&p, T_TEMP, 0, SWZ(1, 0, 2, 3), NEG | ABS); end(&p);
   op0(&p, W64DXBC_OP_RET, 0);
   s = ps(&p, 1, NULL);
   check4("MAD r0.yxzw, 3, -|r0.yxzw|", s, O(0), fb(-16), fb(4), fb(1), fb(16));
   ralloc_free(s);

   /* 4: DP2/DP3/DP4 replicate the scalar into the mask */
   begin_ps(&p, 3, 0);
   op(&p, W64DXBC_OP_DP3, 0); dst(&p, T_OUTPUT, 0, 0x5); immf(&p, 1, 2, 3, 4); immf(&p, 5, 6, 7, 8); end(&p);
   op(&p, W64DXBC_OP_DP4, 0); dst(&p, T_OUTPUT, 1, 0xf); immf(&p, 1, 2, 3, 4); immf(&p, 5, 6, 7, 8); end(&p);
   op(&p, W64DXBC_OP_DP2, 0); dst(&p, T_OUTPUT, 2, 0x8); immf(&p, 1, 2, 3, 4); immf(&p, 5, 6, 7, 8); end(&p);
   op0(&p, W64DXBC_OP_RET, 0);
   s = ps(&p, 3, NULL);
   check4("DP3 o0.xz", s, O(0), fb(38), 0, fb(38), 0);
   check4("DP4 o1", s, O(1), fb(70), fb(70), fb(70), fb(70));
   check4("DP2 o2.w", s, O(2), 0, 0, 0, fb(17));
   ralloc_free(s);

   /* 5: comparisons: 0xFFFFFFFF/0, ordered except NE */
   begin_ps(&p, 4, 0);
   const uint32_t nan = 0x7fc00000;
   for (unsigned k = 0; k < 4; ++k) {
      static const unsigned ops[4] = {W64DXBC_OP_LT, W64DXBC_OP_GE, W64DXBC_OP_EQ, W64DXBC_OP_NE};
      op(&p, ops[k], 0); dst(&p, T_OUTPUT, k, 0xf);
      imm4(&p, fb(1), nan, fb(2), nan); imm4(&p, fb(2), fb(1), fb(2), nan); end(&p);
   }
   op0(&p, W64DXBC_OP_RET, 0);
   s = ps(&p, 4, NULL);
   check4("LT with NaN", s, O(0), T, 0, 0, 0);
   check4("GE with NaN", s, O(1), 0, 0, T, 0);
   check4("EQ with NaN", s, O(2), 0, 0, T, 0);
   check4("NE with NaN (unordered)", s, O(3), T, T, 0, T);
   ralloc_free(s);

   /* 6: MOVC tests the bit pattern: -0.0 is true */
   begin_ps(&p, 1, 0);
   op(&p, W64DXBC_OP_MOVC, 0); dst(&p, T_OUTPUT, 0, 0xf); imm4(&p, 0x80000000, 0, 1, T);
   immf(&p, 10, 10, 10, 10); immf(&p, 20, 20, 20, 20); end(&p);
   op0(&p, W64DXBC_OP_RET, 0);
   s = ps(&p, 1, NULL);
   check4("MOVC on -0.0, 0, 1, ~0", s, O(0), fb(10), fb(20), fb(10), fb(10));
   ralloc_free(s);

   /* 7: saturate: NaN -> 0 */
   begin_ps(&p, 1, 0);
   op(&p, W64DXBC_OP_ADD, 1u << 13); dst(&p, T_OUTPUT, 0, 0xf); imm4(&p, fb(0.5f), fb(2), fb(-1), nan);
   immf(&p, 0, 0, 0, 0); end(&p);
   op0(&p, W64DXBC_OP_RET, 0);
   s = ps(&p, 1, NULL);
   check4("ADD_SAT 0.5, 2, -1, NaN", s, O(0), fb(0.5f), fb(1), 0, 0);
   ralloc_free(s);

   /* 8: RSQ and DIV edge cases */
   begin_ps(&p, 2, 0);
   op(&p, W64DXBC_OP_RSQ, 0); dst(&p, T_OUTPUT, 0, 0xf); imm4(&p, 0, 0x80000000, fb(4), fb(-1)); end(&p);
   op(&p, W64DXBC_OP_DIV, 0); dst(&p, T_OUTPUT, 1, 0xf); immf(&p, 1, -1, 0, 6); immf(&p, 0, 0, 0, 3); end(&p);
   op0(&p, W64DXBC_OP_RET, 0);
   s = ps(&p, 2, NULL);
   check4("RSQ 0, -0, 4, -1", s, O(0), fb(INFINITY), fb(-INFINITY), fb(0.5f), ANY_NAN);
   check4("DIV 1/0, -1/0, 0/0, 6/3", s, O(1), fb(INFINITY), fb(-INFINITY), ANY_NAN, fb(2));
   ralloc_free(s);

   /* 9: integers: IADD with a negated source, ITOF, AND/OR, FTOI clamping, UDIV by 0 */
   begin_ps(&p, 4, 1);
   op(&p, W64DXBC_OP_MOV, 0); dst(&p, T_TEMP, 0, 0xf); imm4(&p, 5, (uint32_t)-7, 0x7fffffff, 0); end(&p);
   op(&p, W64DXBC_OP_IADD, 0); dst(&p, T_OUTPUT, 0, 0xf); imm4(&p, 1, 1, 1, 1); src_mod(&p, T_TEMP, 0, XYZW, NEG);
   end(&p);
   op(&p, W64DXBC_OP_ITOF, 0); dst(&p, T_OUTPUT, 1, 0x3); src(&p, T_TEMP, 0, XYZW); end(&p);
   op(&p, W64DXBC_OP_AND, 0); dst(&p, T_OUTPUT, 1, 0x4); imm4(&p, 0, 0, 0xf0f0f0f0, 0); imm4(&p, 0, 0, 0x3c3c3c3c, 0);
   end(&p);
   op(&p, W64DXBC_OP_OR, 0); dst(&p, T_OUTPUT, 1, 0x8); imm4(&p, 0, 0, 0, 0xf0000000); imm4(&p, 0, 0, 0, 0x0000000f);
   end(&p);
   op(&p, W64DXBC_OP_FTOI, 0); dst(&p, T_OUTPUT, 2, 0xf); imm4(&p, nan, fb(3e9f), fb(-3e9f), fb(-2.7f)); end(&p);
   op(&p, W64DXBC_OP_UDIV, 0); dst(&p, T_OUTPUT, 3, 0x3); dst(&p, T_OUTPUT, 3, 0xc); imm4(&p, 7, 7, 7, 7);
   imm4(&p, 0, 2, 2, 0); end(&p);
   op0(&p, W64DXBC_OP_RET, 0);
   s = ps(&p, 4, NULL);
   check4("IADD 1 + -r0", s, O(0), (uint32_t)-4, 8, (uint32_t)(1 - 0x7fffffff), 1);
   check4("ITOF / AND / OR", s, O(1), fb(5), fb(-7), 0x30303030, 0xf000000f);
   check4("FTOI NaN, 3e9, -3e9, -2.7", s, O(2), 0, 0x7fffffff, 0x80000000, (uint32_t)-2);
   check4("UDIV 7/0, 7/2 (quotient xy, remainder zw)", s, O(3), T, 3, 1, T);
   ralloc_free(s);

   /* 10: IF_NZ/ELSE on a select_1 operand, IF_Z */
   begin_ps(&p, 1, 1);
   op(&p, W64DXBC_OP_MOV, 0); dst(&p, T_TEMP, 0, 0xf); imm4(&p, 0, 0x80000000, 0, 0); end(&p);
   op(&p, W64DXBC_OP_MOV, 0); dst(&p, T_OUTPUT, 0, 0xf); immf(&p, 0, 0, 0, 0); end(&p);
   op(&p, W64DXBC_OP_IF, 1u << 18); sel(&p, T_TEMP, 0, 0); end(&p);       /* if_nz r0.x (0): no */
   op(&p, W64DXBC_OP_MOV, 0); dst(&p, T_OUTPUT, 0, 0x1); immf(&p, 1, 1, 1, 1); end(&p);
   op0(&p, W64DXBC_OP_ELSE, 0);
   op(&p, W64DXBC_OP_MOV, 0); dst(&p, T_OUTPUT, 0, 0x1); immf(&p, 2, 2, 2, 2); end(&p);
   op0(&p, W64DXBC_OP_ENDIF, 0);
   op(&p, W64DXBC_OP_IF, 1u << 18); sel(&p, T_TEMP, 0, 1); end(&p);       /* if_nz r0.y (-0.0): yes */
   op(&p, W64DXBC_OP_MOV, 0); dst(&p, T_OUTPUT, 0, 0x2); immf(&p, 3, 3, 3, 3); end(&p);
   op0(&p, W64DXBC_OP_ENDIF, 0);
   op(&p, W64DXBC_OP_IF, 0); sel(&p, T_TEMP, 0, 2); end(&p);              /* if_z r0.z (0): yes */
   op(&p, W64DXBC_OP_MOV, 0); dst(&p, T_OUTPUT, 0, 0x4); immf(&p, 4, 4, 4, 4); end(&p);
   op0(&p, W64DXBC_OP_ENDIF, 0);
   op0(&p, W64DXBC_OP_RET, 0);
   s = ps(&p, 1, NULL);
   check4("IF_NZ/ELSE/IF_Z on select_1", s, O(0), fb(2), fb(3), fb(4), 0);
   ralloc_free(s);

   /* 11: LOG/EXP/FRC edge cases */
   begin_ps(&p, 3, 0);
   op(&p, W64DXBC_OP_LOG, 0); dst(&p, T_OUTPUT, 0, 0xf); imm4(&p, 0, fb(1), fb(8), fb(-1)); end(&p);
   op(&p, W64DXBC_OP_EXP, 0); dst(&p, T_OUTPUT, 1, 0xf); imm4(&p, fb(-INFINITY), fb(3), 0, fb(-1)); end(&p);
   op(&p, W64DXBC_OP_FRC, 0); dst(&p, T_OUTPUT, 2, 0xf); immf(&p, -1.25f, 2.5f, 0, -0.5f); end(&p);
   op0(&p, W64DXBC_OP_RET, 0);
   s = ps(&p, 3, NULL);
   check4("LOG 0, 1, 8, -1", s, O(0), fb(-INFINITY), 0, fb(3), ANY_NAN);
   check4("EXP -inf, 3, 0, -1", s, O(1), 0, fb(8), fb(1), fb(0.5f));
   check4("FRC -1.25, 2.5, 0, -0.5", s, O(2), fb(0.75f), fb(0.5f), 0, fb(0.5f));
   ralloc_free(s);

   /* 12: MIN/MAX, ROUND_* */
   begin_ps(&p, 3, 0);
   op(&p, W64DXBC_OP_MIN, 0); dst(&p, T_OUTPUT, 0, 0x3); immf(&p, 1, -2, 0, 0); immf(&p, 3, -5, 0, 0); end(&p);
   op(&p, W64DXBC_OP_MAX, 0); dst(&p, T_OUTPUT, 0, 0xc); immf(&p, 0, 0, 1, -2); immf(&p, 0, 0, 3, -5); end(&p);
   op(&p, W64DXBC_OP_ROUND_NE, 0); dst(&p, T_OUTPUT, 1, 0xf); immf(&p, 2.5f, -2.5f, 3.5f, -0.4f); end(&p);
   op(&p, W64DXBC_OP_ROUND_NI, 0); dst(&p, T_OUTPUT, 2, 0x1); immf(&p, -1.5f, 0, 0, 0); end(&p);
   op(&p, W64DXBC_OP_ROUND_PI, 0); dst(&p, T_OUTPUT, 2, 0x2); immf(&p, 0, -1.5f, 0, 0); end(&p);
   op(&p, W64DXBC_OP_ROUND_Z, 0); dst(&p, T_OUTPUT, 2, 0x4); immf(&p, 0, 0, -1.7f, 0); end(&p);
   op(&p, W64DXBC_OP_SQRT, 0); dst(&p, T_OUTPUT, 2, 0x8); imm4(&p, 0, 0, 0, fb(16)); end(&p);
   op0(&p, W64DXBC_OP_RET, 0);
   s = ps(&p, 3, NULL);
   check4("MIN xy / MAX zw", s, O(0), fb(1), fb(-5), fb(3), fb(-2));
   check4("ROUND_NE 2.5, -2.5, 3.5, -0.4", s, O(1), fb(2), fb(-2), fb(4), 0x80000000);
   check4("ROUND_NI / ROUND_PI / ROUND_Z / SQRT", s, O(2), fb(-2), 0x80000000 | fb(1), fb(-1), fb(4));
   ralloc_free(s);

   /* 13: an indexable temp with immediate indices; out-of-range constant buffer element reads 0 */
   begin_ps(&p, 2, 0);
   dcl_cb(&p, 0, 4);
   op(&p, W64DXBC_OP_DCL_INDEXABLE_TEMP, 0); word(&p, 0); word(&p, 4); word(&p, 4); end(&p);
   op(&p, W64DXBC_OP_MOV, 0); word(&p, 2 | 0xfu << 4 | T_XTEMP << 12 | 2u << 20); word(&p, 0); word(&p, 2);
   immf(&p, 9, 8, 7, 6); end(&p);
   op(&p, W64DXBC_OP_MOV, 0); dst(&p, T_OUTPUT, 0, 0xf);
   word(&p, 2 | 1u << 2 | SWZ(3, 3, 0, 1) << 4 | T_XTEMP << 12 | 2u << 20); word(&p, 0); word(&p, 2); end(&p);
   op(&p, W64DXBC_OP_MOV, 0); dst(&p, T_OUTPUT, 1, 0xf); cb(&p, 0, 10, XYZW); end(&p);
   op0(&p, W64DXBC_OP_RET, 0);
   s = ps(&p, 2, NULL);
   check4("x0[2].wwxy", s, O(0), fb(6), fb(6), fb(9), fb(8));
   check4("cb0[10] past a 4-vec4 buffer", s, O(1), 0, 0, 0, 0);
   ralloc_free(s);

   /* 14: a constant buffer read: load_ubo(0, 48), swizzled */
   begin_ps(&p, 1, 0);
   dcl_cb(&p, 2, 8);
   op(&p, W64DXBC_OP_MOV, 0); dst(&p, T_OUTPUT, 0, 0xf); cb(&p, 2, 3, SWZ(1, 0, 3, 2)); end(&p);
   op0(&p, W64DXBC_OP_RET, 0);
   {
      struct w64dxbc_nir_info info;
      s = ps(&p, 1, &info);
      bool ok = false;
      nir_def *v = NULL;
      uint32_t dummy[4];
      if (s) {
         output_value(s, O(0), dummy, &v);
         if (v && v->num_components == 4) {
            ok = true;
            for (unsigned c = 0; c < 4; ++c) {
               static const unsigned want[4] = {1, 0, 3, 2};
               nir_scalar sc = nir_scalar_resolved(v, c);
               nir_instr *pi = nir_def_instr(sc.def);
               if (pi->type != nir_instr_type_intrinsic) {
                  ok = false;
                  break;
               }
               nir_intrinsic_instr *ld = nir_instr_as_intrinsic(pi);
               ok &= ld->intrinsic == nir_intrinsic_load_ubo && nir_src_is_const(ld->src[0]) &&
                     nir_src_as_uint(ld->src[0]) == 2 && nir_src_is_const(ld->src[1]) &&
                     nir_src_as_uint(ld->src[1]) + 4 * sc.comp == 48 + 4 * want[c];
            }
         }
      }
      check("cb2[3].yxwz -> load_ubo(2, byte 48) swizzled", ok && info.cb_used == 4 && info.cb_size[2] == 8);
      ralloc_free(s);
   }

   /* 15: SAMPLE with the resource's swizzle, DISCARD_NZ, DERIV_RTX */
   begin_ps(&p, 1, 1);
   dcl_sampler(&p, 2);
   dcl_resource_2d(&p, 1);
   dcl_input_ps(&p, 0, 0x3, 2);
   op(&p, W64DXBC_OP_SAMPLE, 0); dst(&p, T_TEMP, 0, 0xf); src(&p, T_INPUT, 0, SWZ(0, 1, 0, 0));
   word(&p, 2 | 1u << 2 | SWZ(2, 0, 1, 3) << 4 | T_RESOURCE << 12 | 1u << 20); word(&p, 1); /* t1.zxyw */
   word(&p, T_SAMPLER << 12 | 1u << 20); word(&p, 2); end(&p);
   op(&p, W64DXBC_OP_DISCARD, 1u << 18); sel(&p, T_TEMP, 0, 3); end(&p);
   op(&p, W64DXBC_OP_DERIV_RTX, 0); dst(&p, T_OUTPUT, 0, 0x8); src(&p, T_TEMP, 0, XYZW); end(&p);
   op(&p, W64DXBC_OP_MOV, 0); dst(&p, T_OUTPUT, 0, 0x7); src(&p, T_TEMP, 0, XYZW); end(&p);
   op0(&p, W64DXBC_OP_RET, 0);
   {
      struct w64dxbc_nir_info info;
      s = ps(&p, 1, &info);
      bool ok = false, demote = false, ddx = false;
      nir_def *v = NULL;
      uint32_t dummy[4];
      if (s) {
         output_value(s, O(0), dummy, &v);
         nir_foreach_block(block, nir_shader_get_entrypoint(s)) {
            nir_foreach_instr(instr, block) {
               if (instr->type == nir_instr_type_intrinsic) {
                  nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
                  demote |= in->intrinsic == nir_intrinsic_demote_if;
                  ddx |= in->intrinsic == nir_intrinsic_ddx;
               }
            }
         }
         if (v) {
            ok = true;
            static const unsigned want[3] = {2, 0, 1};
            for (unsigned c = 0; c < 3; ++c) {
               nir_scalar sc = nir_scalar_resolved(v, c);
               nir_instr *pi = nir_def_instr(sc.def);
               if (pi->type != nir_instr_type_tex) {
                  ok = false;
                  break;
               }
               nir_tex_instr *tex = nir_instr_as_tex(pi);
               ok &= tex->op == nir_texop_tex && tex->texture_index == 1 && tex->sampler_index == 2 &&
                     tex->coord_components == 2 && sc.comp == want[c];
            }
         }
      }
      check("SAMPLE t1.zxyw, s2 -> tex(texture 1, sampler 2), result swizzled", ok);
      check("DISCARD_NZ -> demote_if, DERIV_RTX -> ddx", demote && ddx && info.uses_discard && info.uses_derivatives);
      ralloc_free(s);
   }

   /* 16: the whole compile: a VS and a PS linked by semantics, info for the driver */
   {
      static const struct sig_el vs_in[2] = {{"POSITION", 0, 0, 3, 0, 0xf}, {"COLOR", 0, 0, 3, 3, 0xf}};
      static const struct sig_el vs_out[3] = {
         {"SV_Position", 0, 1, 3, 0, 0xf}, {"COLOR", 0, 0, 3, 1, 0xf}, {"TEXCOORD", 0, 0, 3, 2, 0x3}};
      static const struct sig_el ps_in[2] = {{"TEXCOORD", 0, 0, 3, 0, 0x3}, {"COLOR", 0, 0, 3, 1, 0xf}};
      static const struct sig_el ps_out[1] = {{"SV_Target", 0, 64, 3, 0, 0xf}};
      uint8_t vblob[4096], pblob[4096];
      struct prog v = {0}, f = {0};

      dcl_cb(&v, 0, 4);
      dcl_input(&v, 0, 0xf);
      dcl_input(&v, 3, 0xf);
      op(&v, W64DXBC_OP_DCL_OUTPUT_SIV, 0); dst(&v, T_OUTPUT, 0, 0xf); word(&v, 1); end(&v);
      dcl_output(&v, 1, 0xf);
      dcl_output(&v, 2, 0x3);
      op(&v, W64DXBC_OP_DP4, 0); dst(&v, T_OUTPUT, 0, 0x1); src(&v, T_INPUT, 0, XYZW); cb(&v, 0, 0, XYZW); end(&v);
      op(&v, W64DXBC_OP_DP4, 0); dst(&v, T_OUTPUT, 0, 0x2); src(&v, T_INPUT, 0, XYZW); cb(&v, 0, 1, XYZW); end(&v);
      op(&v, W64DXBC_OP_MOV, 0); dst(&v, T_OUTPUT, 0, 0xc); immf(&v, 0, 0, 0.5f, 1); end(&v);
      op(&v, W64DXBC_OP_MOV, 0); dst(&v, T_OUTPUT, 1, 0xf); src(&v, T_INPUT, 3, XYZW); end(&v);
      op(&v, W64DXBC_OP_MOV, 0); dst(&v, T_OUTPUT, 2, 0x3); src(&v, T_INPUT, 0, XYZW); end(&v);
      op0(&v, W64DXBC_OP_RET, 0);

      dcl_sampler(&f, 0);
      dcl_resource_2d(&f, 3);
      dcl_input_ps(&f, 0, 0x3, 2);
      dcl_input_ps(&f, 1, 0xf, 4); /* noperspective */
      dcl_output(&f, 0, 0xf);
      dcl_temps(&f, 1);
      op(&f, W64DXBC_OP_SAMPLE, 0); dst(&f, T_TEMP, 0, 0xf); src(&f, T_INPUT, 0, XYZW);
      word(&f, 2 | 1u << 2 | XYZW << 4 | T_RESOURCE << 12 | 1u << 20); word(&f, 3);
      word(&f, T_SAMPLER << 12 | 1u << 20); word(&f, 0); end(&f);
      op(&f, W64DXBC_OP_MUL, 0); dst(&f, T_OUTPUT, 0, 0xf); src(&f, T_TEMP, 0, XYZW); src(&f, T_INPUT, 1, XYZW); end(&f);
      op0(&f, W64DXBC_OP_RET, 0);

      size_t vn = container(vblob, sizeof(vblob), W64DXBC_VERTEX, &v, vs_in, 2, vs_out, 3);
      size_t pn = container(pblob, sizeof(pblob), W64DXBC_PIXEL, &f, ps_in, 2, ps_out, 1);
      struct w64gpucc_result *vr = calloc(1, sizeof(*vr)), *pr = calloc(1, sizeof(*pr)),
                             *pr2 = calloc(1, sizeof(*pr2));
      char e[256] = "";
      int ret = w64gpucc_compile_dxbc(pblob, pn, NULL, pr2, e, sizeof(e)); /* stand-alone first */
      check("stand-alone PS compiles", ret == 0);
      if (ret)
         printf("    %s\n", e);
      w64gpucc_free(pr2);
      ret = w64gpucc_compile_dxbc(vblob, vn, NULL, vr, e, sizeof(e));
      check("VS compiles (viewport from FAU)", ret == 0);
      if (ret)
         printf("    %s\n", e);
      struct w64gpucc_dxbc_options po = {.vs_varyings = &vr->varyings};
      int ret2 = w64gpucc_compile_dxbc(pblob, pn, &po, pr, e, sizeof(e));
      check("PS compiles against the VS layout", ret2 == 0);
      if (ret2)
         printf("    %s\n", e);
      if (!ret && !ret2) {
         /* the driver's VS variant for this PS: its noperspective varyings premultiplied by w */
         struct w64gpucc_dxbc_options vo = {.noperspective_varyings = pr->info.noperspective_varyings};
         ret = w64gpucc_compile_dxbc(vblob, vn, &vo, pr2, e, sizeof(e));
         check("VS variant with the PS's noperspective varyings compiles", ret == 0 && (pr2->size != vr->size || memcmp(pr2->code, vr->code, vr->size)));
      }
      if (!ret && !ret2) {
         printf("    VS: %zu bytes, fau %u/%u, attributes 0x%x, ubos 0x%x, varyings 0x%llx, %u varying bytes\n",
                vr->size, vr->info.fau_reserved, vr->info.fau_count, vr->info.attributes_read, vr->info.ubos_used,
                (unsigned long long)vr->info.varyings, vr->info.varying_bytes);
         printf("    PS: %zu bytes, textures 0x%llx, samplers 0x%x, varyings 0x%llx, noperspective 0x%x\n", pr->size,
                (unsigned long long)pr->info.textures_used[0], pr->info.samplers_used,
                (unsigned long long)pr->info.varyings, pr->info.noperspective_varyings);
         /* COLOR is VS slot 0 (first in its signature), TEXCOORD slot 1; the PS must read the same slots */
         check("VS info: v0, v3, cb0, FAU sysvals reserved",
               vr->info.attributes_read == 0x9 && vr->info.ubos_used == 1 &&
                  vr->info.fau_reserved == W64GPUCC_VS_SYSVAL_WORDS && vr->info.dxbc_type == 1);
         check("varyings matched by semantic: VS writes POS, VAR0 (COLOR), VAR1 (TEXCOORD); PS reads VAR0, VAR1",
               vr->info.varyings == (VARYING_BIT_POS | VARYING_BIT_VAR(0) | VARYING_BIT_VAR(1)) &&
                  pr->info.varyings == (VARYING_BIT_VAR(0) | VARYING_BIT_VAR(1)) &&
                  pr->info.noperspective_varyings == 0x1);
         check("PS info: t3, s0, SV_Target0", pr->info.textures_used[0] == 0x8 && pr->info.samplers_used == 1 &&
                                                 pr->info.targets_written == 1 && pr->info.dxbc_type == 0);
      }
      w64gpucc_free(vr);
      w64gpucc_free(pr);
      w64gpucc_free(pr2);
      free(vr);
      free(pr);
      free(pr2);
   }

   /* 17: RET inside a loop and an IF goes through the return loop; it must compile */
   {
      begin_ps(&p, 1, 1);
      op(&p, W64DXBC_OP_MOV, 0); dst(&p, T_TEMP, 0, 0xf); immf(&p, 0, 0, 0, 0); end(&p);
      op(&p, W64DXBC_OP_MOV, 0); dst(&p, T_OUTPUT, 0, 0xf); immf(&p, 1, 1, 1, 1); end(&p);
      op0(&p, W64DXBC_OP_LOOP, 0);
      op(&p, W64DXBC_OP_IADD, 0); dst(&p, T_TEMP, 0, 0x1); src(&p, T_TEMP, 0, XYZW); imm4(&p, 1, 1, 1, 1); end(&p);
      op(&p, W64DXBC_OP_IEQ, 0); dst(&p, T_TEMP, 0, 0x2); src(&p, T_TEMP, 0, XYZW); imm4(&p, 3, 3, 3, 3); end(&p);
      op(&p, W64DXBC_OP_RETC, 1u << 18); sel(&p, T_TEMP, 0, 1); end(&p);
      op0(&p, W64DXBC_OP_ENDLOOP, 0);
      op(&p, W64DXBC_OP_MOV, 0); dst(&p, T_OUTPUT, 0, 0xf); immf(&p, 2, 2, 2, 2); end(&p);
      op0(&p, W64DXBC_OP_RET, 0);
      uint8_t blob[4096];
      static const struct sig_el t0[1] = {{"SV_Target", 0, 64, 3, 0, 0xf}};
      size_t n = container(blob, sizeof(blob), W64DXBC_PIXEL, &p, NULL, 0, t0, 1);
      struct w64gpucc_result *r = calloc(1, sizeof(*r));
      char e[256] = "";
      int ret = w64gpucc_compile_dxbc(blob, n, NULL, r, e, sizeof(e));
      check("RETC inside LOOP (return loop) compiles", ret == 0);
      if (ret)
         printf("    %s\n", e);
      w64gpucc_free(r);
      free(r);
   }
}

/* -- robustness ------------------------------------------------------------------------------------------------- */

static uint64_t rng = 0x9e3779b97f4a7c15ull;

static uint32_t
rnd(void)
{
   rng ^= rng << 13;
   rng ^= rng >> 7;
   rng ^= rng << 17;
   return (uint32_t)rng;
}

/* Mutations of blob must give an error or a valid shader (nir_validate runs on it), never a crash. */
static unsigned
fuzz(const uint8_t *blob, size_t size, unsigned iterations)
{
   uint8_t *m = malloc(size + 64);
   unsigned errors = 0;
   for (unsigned it = 0; it < iterations; ++it) {
      size_t n = size;
      memcpy(m, blob, size);
      unsigned k = 1 + rnd() % 4;
      for (unsigned j = 0; j < k; ++j) {
         switch (rnd() % 4) {
         case 0: m[rnd() % n] = (uint8_t)rnd(); break;                          /* a byte */
         case 1: m[rnd() % n] ^= (uint8_t)(1u << (rnd() % 8)); break;           /* a bit */
         case 2: { size_t at = (rnd() % n) & ~3u; uint32_t v = rnd() % 8 == 0 ? 0xffffffffu : rnd() % 64;
                   if (at + 4 <= n) memcpy(m + at, &v, 4); break; }              /* a small or huge word */
         default: n = 32 + rnd() % (n - 31); break;                             /* truncation */
         }
      }
      struct w64dxbc_nir_options o = {.nir_options = nir_opts, .flags = W64DXBC_LIBRARY_AS_PS};
      struct w64dxbc_nir_info info;
      nir_shader *s = NULL;
      char e[256];
      if (w64dxbc_to_nir(m, n, &o, &s, &info, e, sizeof(e)))
         errors++;
      else
         ralloc_free(s);
   }
   free(m);
   return errors;
}

static void
robustness_tests(void)
{
   printf("robustness:\n");
   struct w64dxbc_nir_options o = {.nir_options = nir_opts};
   struct w64dxbc_nir_info info;
   nir_shader *s;
   char e[256];
   uint8_t junk[64] = "DXBC";

   check("empty blob -> format error", w64dxbc_to_nir(junk, 0, &o, &s, &info, e, sizeof(e)) == W64DXBC_ERROR_FORMAT);
   check("header only -> format error", w64dxbc_to_nir(junk, 32, &o, &s, &info, e, sizeof(e)) == W64DXBC_ERROR_FORMAT);

   /* a valid small shader, then broken copies of it */
   struct prog p;
   begin_ps(&p, 1, 1);
   dcl_cb(&p, 0, 2);
   op(&p, W64DXBC_OP_ADD, 0); dst(&p, T_TEMP, 0, 0xf); cb(&p, 0, 1, XYZW); immf(&p, 1, 2, 3, 4); end(&p);
   op(&p, W64DXBC_OP_IF, 1u << 18); sel(&p, T_TEMP, 0, 0); end(&p);
   op(&p, W64DXBC_OP_MUL, 1u << 13); dst(&p, T_OUTPUT, 0, 0xf); src(&p, T_TEMP, 0, XYZW); src(&p, T_TEMP, 0, 0); end(&p);
   op0(&p, W64DXBC_OP_ENDIF, 0);
   op0(&p, W64DXBC_OP_RET, 0);
   static const struct sig_el t0[1] = {{"SV_Target", 0, 64, 3, 0, 0xf}};
   uint8_t blob[4096];
   size_t n = container(blob, sizeof(blob), W64DXBC_PIXEL, &p, NULL, 0, t0, 1);
   int ret = w64dxbc_to_nir(blob, n, &o, &s, &info, e, sizeof(e));
   check("the fuzz seed translates", ret == 0);
   if (!ret)
      ralloc_free(s);

   /* unbalanced control flow, an operand past the instruction, an unknown opcode */
   struct prog q = p;
   q.n -= 2; /* drop ENDIF and RET */
   n = container(blob, sizeof(blob), W64DXBC_PIXEL, &q, NULL, 0, t0, 1);
   check("unterminated IF -> format error", w64dxbc_to_nir(blob, n, &o, &s, &info, e, sizeof(e)) == W64DXBC_ERROR_FORMAT);
   q = p;
   q.t[q.n - 1] = W64DXBC_OP_RET | 2u << 24; /* RET claiming 2 dwords at the end */
   n = container(blob, sizeof(blob), W64DXBC_PIXEL, &q, NULL, 0, t0, 1);
   check("instruction past the program -> format error",
         w64dxbc_to_nir(blob, n, &o, &s, &info, e, sizeof(e)) == W64DXBC_ERROR_FORMAT);
   q = p;
   q.t[q.n - 1] = 207 | 1u << 24; /* ABORT */
   n = container(blob, sizeof(blob), W64DXBC_PIXEL, &q, NULL, 0, t0, 1);
   ret = w64dxbc_to_nir(blob, n, &o, &s, &info, e, sizeof(e));
   check("unsupported opcode -> unsupported error naming it", ret == W64DXBC_ERROR_UNSUPPORTED && strstr(e, "ABORT"));

   n = container(blob, sizeof(blob), W64DXBC_PIXEL, &p, NULL, 0, t0, 1);
   unsigned errs = fuzz(blob, n, 4000);
   printf("  ok   4000 mutations of a small shader: %u errors, no crash\n", errs);
   checks++;
}

/* -- blob sets -------------------------------------------------------------------------------------------------- */

struct blob_file {
   char name[256];
   uint8_t *data;
   size_t size;
   struct w64dxbc_container c;
   int status; /* w64dxbc_parse result */
   struct w64gpucc_varying_layout *varyings; /* vertex shaders that compiled */
};

static int
by_name(const void *a, const void *b)
{
   return strcmp(((const struct blob_file *)a)->name, ((const struct blob_file *)b)->name);
}

static bool
sig_has(const struct w64dxbc_signature *s, const struct w64dxbc_signature_element *e)
{
   for (unsigned i = 0; i < s->count; ++i)
      if (s->elements[i].semantic_index == e->semantic_index &&
          w64dxbc_semantic_hash(s->elements[i].name) == w64dxbc_semantic_hash(e->name) &&
          (s->elements[i].mask & e->mask) == e->mask)
         return true;
   return false;
}

/* A vertex shader of the set whose outputs cover every varying input of ps. */
static const struct blob_file *
find_vs(const struct blob_file *set, unsigned n, const struct blob_file *ps)
{
   for (unsigned i = 0; i < n; ++i) {
      const struct blob_file *v = &set[i];
      if (!v->varyings || !v->c.has_osgn || !ps->c.has_isgn)
         continue;
      bool all = true;
      for (unsigned k = 0; k < ps->c.isgn.count && all; ++k) {
         const struct w64dxbc_signature_element *e = &ps->c.isgn.elements[k];
         if (e->system_value == 0 && !sig_has(&v->c.osgn, e))
            all = false;
      }
      if (all)
         return v;
   }
   return NULL;
}

struct tally {
   unsigned total, ok;
};

static int
run_set(const char *dir, bool required)
{
   DIR *d = opendir(dir);
   if (!d) {
      printf("%s: not found, skipped\n", dir);
      return 0;
   }
   struct blob_file *set = NULL;
   unsigned n = 0, cap = 0;
   struct dirent *de;
   while ((de = readdir(d))) {
      size_t l = strlen(de->d_name);
      if (l < 6 || strcmp(de->d_name + l - 5, ".dxbc") || l >= sizeof(set[0].name))
         continue;
      if (n == cap) {
         cap = cap ? 2 * cap : 256;
         set = realloc(set, cap * sizeof(*set));
      }
      memset(&set[n], 0, sizeof(set[n]));
      strcpy(set[n].name, de->d_name);
      n++;
   }
   closedir(d);
   qsort(set, n, sizeof(*set), by_name);

   for (unsigned i = 0; i < n; ++i) {
      char path[1024];
      snprintf(path, sizeof(path), "%s/%s", dir, set[i].name);
      FILE *f = fopen(path, "rb");
      if (!f)
         continue;
      fseek(f, 0, SEEK_END);
      long sz = ftell(f);
      fseek(f, 0, SEEK_SET);
      set[i].data = malloc(sz > 0 ? (size_t)sz : 1);
      set[i].size = fread(set[i].data, 1, sz > 0 ? (size_t)sz : 0, f);
      fclose(f);
      set[i].status = w64dxbc_parse(set[i].data, set[i].size, &set[i].c, NULL, 0);
   }

   struct tally vs = {0}, ps = {0}, lib = {0};
   unsigned skipped = 0, paired = 0;
   char reasons[64][160];
   unsigned reason_count[64] = {0}, nreasons = 0;
   struct w64gpucc_result *r = calloc(1, sizeof(*r));

   printf("%s: %u blobs\n", dir, n);
   /* vertex shaders first (their layouts feed the pixel shaders), then pixel shaders, then library functions */
   for (unsigned pass = 0; pass < 3; ++pass) {
      for (unsigned i = 0; i < n; ++i) {
         struct blob_file *b = &set[i];
         const struct w64dxbc_container *c = &b->c;
         const bool lib_fn = !b->status && c->code && c->program_type == W64DXBC_LIBRARY;
         const bool is_vs = !b->status && c->code && c->program_type == W64DXBC_VERTEX;
         const bool is_ps = !b->status && c->code && c->program_type == W64DXBC_PIXEL;
         if ((pass == 0) != is_vs || (pass == 1) != is_ps || (pass == 2) != lib_fn) {
            if (pass == 2 && !is_vs && !is_ps && !lib_fn) {
               const char *what = b->status ? "malformed" : c->is_library_container && !c->code ? "library container"
                                                                                                 : "not VS/PS";
               printf("  %-40s %-6s skipped (%s", b->name, "-", what);
               if (!b->status && c->code)
                  printf(", program type %u, SM %u.%u", c->program_type, c->major, c->minor);
               printf(")\n");
               skipped++;
            }
            continue;
         }
         struct w64gpucc_dxbc_options o = {0};
         const struct blob_file *v = NULL;
         if (is_ps && (v = find_vs(set, n, b)))
            o.vs_varyings = v->varyings;
         if (lib_fn)
            o.flags = W64GPUCC_DXBC_LIBRARY_AS_PS;
         char e[256] = "";
         int ret = w64gpucc_compile_dxbc(b->data, b->size, &o, r, e, sizeof(e));
         struct tally *t = is_vs ? &vs : is_ps ? &ps : &lib;
         t->total++;
         const char *kind = is_vs ? "vs" : is_ps ? "ps" : "lib>ps";
         if (!ret) {
            t->ok++;
            paired += v != NULL;
            printf("  %-40s %-6s %3u instrs  OK   %5zu bytes  tex 0x%llx  ubo 0x%x  fau %u/%u%s%s\n", b->name, kind,
                   r->info.dxbc_instructions, r->size, (unsigned long long)r->info.textures_used[0],
                   r->info.ubos_used, r->info.fau_reserved, r->info.fau_count, v ? "  with " : "", v ? v->name : "");
            if (is_vs) {
               b->varyings = malloc(sizeof(*b->varyings));
               memcpy(b->varyings, &r->varyings, sizeof(*b->varyings));
            }
            w64gpucc_free(r);
         } else {
            printf("  %-40s %-6s FAIL %s\n", b->name, kind, e);
            unsigned k;
            for (k = 0; k < nreasons; ++k)
               if (!strcmp(reasons[k], e))
                  break;
            if (k == nreasons && nreasons < 64)
               snprintf(reasons[nreasons++], sizeof(reasons[0]), "%s", e);
            if (k < 64)
               reason_count[k]++;
         }
      }
   }
   printf("summary %s: vertex %u/%u, pixel %u/%u (%u against a matching VS), library functions as PS %u/%u, "
          "%u skipped\n", dir, vs.ok, vs.total, ps.ok, ps.total, paired, lib.ok, lib.total, skipped);
   for (unsigned k = 0; k < nreasons; ++k)
      printf("  %3u x %s\n", reason_count[k], reasons[k]);

   for (unsigned i = 0; i < n; ++i) {
      free(set[i].data);
      free(set[i].varyings);
   }
   free(r);
   free(set);
   if (required && (vs.ok != vs.total || ps.ok != ps.total))
      return 1;
   return 0;
}

int
main(int argc, char **argv)
{
   int ret = 0;

   if (w64gpucc_init())
      return 1;
   nir_opts = w64gpucc_nir_options(W64GPUCC_GPU_ID_G715, MESA_SHADER_FRAGMENT);

   unit_tests();
   robustness_tests();
   printf("unit tests: %u/%u passed\n", checks - failures, checks);
   if (failures)
      ret = 1;

   for (int i = 1; i + 1 < argc; i += 2) {
      bool required = !strcmp(argv[i], "-r");
      if (!required && strcmp(argv[i], "-o")) {
         fprintf(stderr, "usage: %s [-r DIR | -o DIR]...\n", argv[0]);
         return 2;
      }
      if (run_set(argv[i + 1], required))
         ret = 1;
   }

   /* the real blobs mutated: every directory's files, a few mutations each */
   unsigned fuzzed = 0;
   for (int i = 1; i + 1 < argc; i += 2) {
      DIR *d = opendir(argv[i + 1]);
      if (!d)
         continue;
      struct dirent *de;
      unsigned files = 0;
      while ((de = readdir(d)) && files < 64) {
         size_t l = strlen(de->d_name);
         if (l < 6 || strcmp(de->d_name + l - 5, ".dxbc"))
            continue;
         char path[1024];
         snprintf(path, sizeof(path), "%s/%s", argv[i + 1], de->d_name);
         FILE *f = fopen(path, "rb");
         if (!f)
            continue;
         uint8_t buf[65536];
         size_t sz = fread(buf, 1, sizeof(buf), f);
         fclose(f);
         if (sz > 32) {
            fuzz(buf, sz, 50);
            fuzzed += 50;
            files++;
         }
      }
      closedir(d);
   }
   if (fuzzed)
      printf("robustness: %u mutations of the blob sets translated or refused, no crash\n", fuzzed);

   w64gpucc_finish();
   printf("%s\n", ret ? "FAIL" : "PASS");
   return ret;
}
