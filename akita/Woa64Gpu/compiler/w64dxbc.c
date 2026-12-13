/*
 * w64dxbc: DXBC container and SM4/SM5 token parser, and the translator from SM4 vertex and pixel shaders to NIR
 * (see w64dxbc.h for the binding model). The parser never trusts a length or an offset: every dword is read through
 * a bounds-checked cursor. The translator decodes the program twice: once for the declarations and the control-flow
 * structure (checked before any NIR is built, so the NIR builder never sees unbalanced IF/LOOP), then to emit.
 *
 * Registers are untyped vec4s of 32-bit words, as in D3D: r#, v#, o# and x# are NIR function_temp variables of
 * uvec4, inputs are loaded into theirs at the start, outputs stored from theirs at the end (where the panfrost
 * passes expect I/O). Float instructions operate on the bit patterns; nothing converts on moves.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "w64dxbc.h"

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include "compiler/glsl_types.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"

/* -- helpers ----------------------------------------------------------------------------------------------------- */

static uint32_t
rd32(const uint8_t *p)
{
   return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static int
fail(char *error, size_t error_size, int code, const char *fmt, ...)
{
   if (error && error_size) {
      va_list ap;
      va_start(ap, fmt);
      vsnprintf(error, error_size, fmt, ap);
      va_end(ap);
   }
   return code;
}

uint32_t
w64dxbc_semantic_hash(const char *name)
{
   uint32_t h = 2166136261u;
   for (const unsigned char *p = (const unsigned char *)name; *p; ++p) {
      unsigned char ch = *p >= 'a' && *p <= 'z' ? *p - 'a' + 'A' : *p;
      h = (h ^ ch) * 16777619u;
   }
   return h;
}

static bool
semantic_is(const char *name, const char *upper)
{
   for (; *name && *upper; ++name, ++upper) {
      char ch = *name >= 'a' && *name <= 'z' ? *name - 'a' + 'A' : *name;
      if (ch != *upper)
         return false;
   }
   return !*name && !*upper;
}

/* -- names ------------------------------------------------------------------------------------------------------- */

static const char *const opcode_names[W64DXBC_OP_COUNT] = {
   "ADD", "AND", "BREAK", "BREAKC", "CALL", "CALLC", "CASE", "CONTINUE", "CONTINUEC", "CUT", "DEFAULT", "DERIV_RTX",
   "DERIV_RTY", "DISCARD", "DIV", "DP2", "DP3", "DP4", "ELSE", "EMIT", "EMITTHENCUT", "ENDIF", "ENDLOOP",
   "ENDSWITCH", "EQ", "EXP", "FRC", "FTOI", "FTOU", "GE", "IADD", "IF", "IEQ", "IGE", "ILT", "IMAD", "IMAX", "IMIN",
   "IMUL", "INE", "INEG", "ISHL", "ISHR", "ITOF", "LABEL", "LD", "LD_MS", "LOG", "LOOP", "LT", "MAD", "MIN", "MAX",
   "CUSTOMDATA", "MOV", "MOVC", "MUL", "NE", "NOP", "NOT", "OR", "RESINFO", "RET", "RETC", "ROUND_NE", "ROUND_NI",
   "ROUND_PI", "ROUND_Z", "RSQ", "SAMPLE", "SAMPLE_C", "SAMPLE_C_LZ", "SAMPLE_L", "SAMPLE_D", "SAMPLE_B", "SQRT",
   "SWITCH", "SINCOS", "UDIV", "ULT", "UGE", "UMUL", "UMAD", "UMAX", "UMIN", "USHR", "UTOF", "XOR", "DCL_RESOURCE",
   "DCL_CONSTANT_BUFFER", "DCL_SAMPLER", "DCL_INDEX_RANGE", "DCL_GS_OUTPUT_PRIMITIVE_TOPOLOGY",
   "DCL_GS_INPUT_PRIMITIVE", "DCL_MAX_OUTPUT_VERTEX_COUNT", "DCL_INPUT", "DCL_INPUT_SGV", "DCL_INPUT_SIV",
   "DCL_INPUT_PS", "DCL_INPUT_PS_SGV", "DCL_INPUT_PS_SIV", "DCL_OUTPUT", "DCL_OUTPUT_SGV", "DCL_OUTPUT_SIV",
   "DCL_TEMPS", "DCL_INDEXABLE_TEMP", "DCL_GLOBAL_FLAGS", "RESERVED_107", "LOD", "GATHER4", "SAMPLE_POS",
   "SAMPLE_INFO", "RESERVED_112", "HS_DECLS", "HS_CONTROL_POINT_PHASE", "HS_FORK_PHASE", "HS_JOIN_PHASE",
   "EMIT_STREAM", "CUT_STREAM", "EMITTHENCUT_STREAM", "INTERFACE_CALL", "BUFINFO", "DERIV_RTX_COARSE",
   "DERIV_RTX_FINE", "DERIV_RTY_COARSE", "DERIV_RTY_FINE", "GATHER4_C", "GATHER4_PO", "GATHER4_PO_C", "RCP",
   "F32TOF16", "F16TOF32", "UADDC", "USUBB", "COUNTBITS", "FIRSTBIT_HI", "FIRSTBIT_LO", "FIRSTBIT_SHI", "UBFE",
   "IBFE", "BFI", "BFREV", "SWAPC", "DCL_STREAM", "DCL_FUNCTION_BODY", "DCL_FUNCTION_TABLE", "DCL_INTERFACE",
   "DCL_INPUT_CONTROL_POINT_COUNT", "DCL_OUTPUT_CONTROL_POINT_COUNT", "DCL_TESS_DOMAIN", "DCL_TESS_PARTITIONING",
   "DCL_TESS_OUTPUT_PRIMITIVE", "DCL_HS_MAX_TESSFACTOR", "DCL_HS_FORK_PHASE_INSTANCE_COUNT",
   "DCL_HS_JOIN_PHASE_INSTANCE_COUNT", "DCL_THREAD_GROUP", "DCL_UNORDERED_ACCESS_VIEW_TYPED",
   "DCL_UNORDERED_ACCESS_VIEW_RAW", "DCL_UNORDERED_ACCESS_VIEW_STRUCTURED", "DCL_THREAD_GROUP_SHARED_MEMORY_RAW",
   "DCL_THREAD_GROUP_SHARED_MEMORY_STRUCTURED", "DCL_RESOURCE_RAW", "DCL_RESOURCE_STRUCTURED", "LD_UAV_TYPED",
   "STORE_UAV_TYPED", "LD_RAW", "STORE_RAW", "LD_STRUCTURED", "STORE_STRUCTURED", "ATOMIC_AND", "ATOMIC_OR",
   "ATOMIC_XOR", "ATOMIC_CMP_STORE", "ATOMIC_IADD", "ATOMIC_IMAX", "ATOMIC_IMIN", "ATOMIC_UMAX", "ATOMIC_UMIN",
   "IMM_ATOMIC_ALLOC", "IMM_ATOMIC_CONSUME", "IMM_ATOMIC_IADD", "IMM_ATOMIC_AND", "IMM_ATOMIC_OR",
   "IMM_ATOMIC_XOR", "IMM_ATOMIC_EXCH", "IMM_ATOMIC_CMP_EXCH", "IMM_ATOMIC_IMAX", "IMM_ATOMIC_IMIN",
   "IMM_ATOMIC_UMAX", "IMM_ATOMIC_UMIN", "SYNC", "DADD", "DMAX", "DMIN", "DMUL", "DEQ", "DGE", "DLT", "DNE", "DMOV",
   "DMOVC", "DTOF", "FTOD", "EVAL_SNAPPED", "EVAL_SAMPLE_INDEX", "EVAL_CENTROID", "DCL_GS_INSTANCE_COUNT", "ABORT",
   "DEBUG_BREAK", "RESERVED_209", "DDIV", "DFMA", "DRCP", "MSAD", "DTOI", "DTOU", "ITOD", "UTOD",
};

const char *
w64dxbc_opcode_name(uint32_t opcode)
{
   static char buf[24];
   if (opcode < W64DXBC_OP_COUNT)
      return opcode_names[opcode];
   snprintf(buf, sizeof(buf), "OPCODE_%u", opcode);
   return buf;
}

bool
w64dxbc_is_declaration(uint32_t opcode)
{
   return opcode == W64DXBC_OP_CUSTOMDATA || (opcode >= W64DXBC_OP_DCL_RESOURCE && opcode <= W64DXBC_OP_DCL_GLOBAL_FLAGS) ||
          (opcode >= 143 && opcode <= 162) || opcode == 206 || opcode == 113;
}

/* Operands a declaration starts with (the rest of it is w64dxbc_instr.extra). */
static unsigned
declaration_operands(uint32_t opcode)
{
   switch (opcode) {
   case W64DXBC_OP_DCL_RESOURCE:
   case W64DXBC_OP_DCL_CONSTANT_BUFFER:
   case W64DXBC_OP_DCL_SAMPLER:
   case W64DXBC_OP_DCL_INDEX_RANGE:
   case W64DXBC_OP_DCL_INPUT:
   case W64DXBC_OP_DCL_INPUT_SGV:
   case W64DXBC_OP_DCL_INPUT_SIV:
   case W64DXBC_OP_DCL_INPUT_PS:
   case W64DXBC_OP_DCL_INPUT_PS_SGV:
   case W64DXBC_OP_DCL_INPUT_PS_SIV:
   case W64DXBC_OP_DCL_OUTPUT:
   case W64DXBC_OP_DCL_OUTPUT_SGV:
   case W64DXBC_OP_DCL_OUTPUT_SIV:
   case 143: /* DCL_STREAM */
   case 156: case 157: case 158: /* DCL_UNORDERED_ACCESS_VIEW_* */
   case 159: case 160:           /* DCL_THREAD_GROUP_SHARED_MEMORY_* */
   case 161: case 162:           /* DCL_RESOURCE_RAW, _STRUCTURED */
      return 1;
   default:
      return 0;
   }
}

/* -- container --------------------------------------------------------------------------------------------------- */

static int
parse_signature(const uint8_t *d, uint32_t len, unsigned kind, struct w64dxbc_signature *s, const char *tag,
                char *error, size_t error_size)
{
   /* kind 0: 24-byte elements (ISGN/OSGN), 1: 28 bytes, stream first (OSG5), 2: 32 bytes (ISG1/OSG1) */
   static const unsigned sizes[3] = {24, 28, 32};
   const unsigned esz = sizes[kind];

   if (len < 8)
      return fail(error, error_size, W64DXBC_ERROR_FORMAT, "%s chunk too small (%u bytes)", tag, len);
   uint32_t count = rd32(d), base = rd32(d + 4);
   if (count > W64DXBC_MAX_SIGNATURE)
      return fail(error, error_size, W64DXBC_ERROR_UNSUPPORTED, "%s has %u elements (at most %u)", tag, count,
                  W64DXBC_MAX_SIGNATURE);
   if (base < 8 || base > len || count > (len - base) / esz)
      return fail(error, error_size, W64DXBC_ERROR_FORMAT, "%s elements out of the chunk", tag);

   s->count = count;
   for (uint32_t i = 0; i < count; ++i) {
      const uint8_t *e = d + base + i * esz;
      struct w64dxbc_signature_element *el = &s->elements[i];
      memset(el, 0, sizeof(*el));
      if (kind != 0) {
         el->stream = rd32(e);
         e += 4;
      }
      uint32_t name = rd32(e);
      el->semantic_index = rd32(e + 4);
      el->system_value = rd32(e + 8);
      el->component_type = rd32(e + 12);
      el->reg = rd32(e + 16);
      el->mask = e[20];
      el->rw_mask = e[21];
      if (kind == 2)
         el->min_precision = rd32(e + 24);
      if (name >= len || !memchr(d + name, 0, len - name))
         return fail(error, error_size, W64DXBC_ERROR_FORMAT, "%s element %u: name out of the chunk", tag, i);
      el->name = (const char *)d + name;
   }
   return W64DXBC_OK;
}

int
w64dxbc_parse(const void *blob, size_t size, struct w64dxbc_container *c, char *error, size_t error_size)
{
   const uint8_t *p = blob;
   int ret;

   memset(c, 0, sizeof(*c));
   if (!blob || size < 32)
      return fail(error, error_size, W64DXBC_ERROR_FORMAT, "not a DXBC blob (%zu bytes)", size);
   if (memcmp(p, "DXBC", 4) != 0)
      return fail(error, error_size, W64DXBC_ERROR_FORMAT, "no DXBC magic");
   uint32_t total = rd32(p + 24), count = rd32(p + 28);
   if (total < 32 || total > size)
      return fail(error, error_size, W64DXBC_ERROR_FORMAT, "container size %u, blob %zu bytes", total, size);
   if (count > (total - 32) / 4)
      return fail(error, error_size, W64DXBC_ERROR_FORMAT, "%u chunks do not fit", count);

   bool have_program = false;
   for (uint32_t i = 0; i < count; ++i) {
      uint32_t off = rd32(p + 32 + 4 * i);
      if (off > total - 8)
         return fail(error, error_size, W64DXBC_ERROR_FORMAT, "chunk %u at %u out of the container", i, off);
      uint32_t len = rd32(p + off + 4);
      if (len > total - off - 8)
         return fail(error, error_size, W64DXBC_ERROR_FORMAT, "chunk %u: %u bytes out of the container", i, len);
      const uint8_t *tag = p + off, *d = p + off + 8;
      char name[5] = {0};
      for (unsigned k = 0; k < 4; ++k)
         name[k] = tag[k] >= 0x20 && tag[k] < 0x7f ? (char)tag[k] : '?';

      if (!memcmp(tag, "SHDR", 4) || !memcmp(tag, "SHEX", 4)) {
         if (have_program)
            return fail(error, error_size, W64DXBC_ERROR_FORMAT, "two program chunks");
         if (len < 8)
            return fail(error, error_size, W64DXBC_ERROR_FORMAT, "%s chunk too small", name);
         uint32_t ntok = rd32(d + 4);
         if (ntok < 2 || ntok > len / 4)
            return fail(error, error_size, W64DXBC_ERROR_FORMAT, "%s: %u tokens in a %u-byte chunk", name, ntok, len);
         have_program = true;
         c->code = d;
         c->num_tokens = ntok;
         c->version = rd32(d);
         c->program_type = c->version >> 16;
         c->major = (c->version >> 4) & 0xf;
         c->minor = c->version & 0xf;
      } else if (!memcmp(tag, "ISGN", 4) || !memcmp(tag, "ISG1", 4)) {
         if ((ret = parse_signature(d, len, tag[3] == '1' ? 2 : 0, &c->isgn, name, error, error_size)))
            return ret;
         c->has_isgn = true;
      } else if (!memcmp(tag, "OSGN", 4) || !memcmp(tag, "OSG5", 4) || !memcmp(tag, "OSG1", 4)) {
         if ((ret = parse_signature(d, len, tag[3] == '1' ? 2 : tag[3] == '5' ? 1 : 0, &c->osgn, name, error,
                                    error_size)))
            return ret;
         c->has_osgn = true;
      } else if (!memcmp(tag, "LIBH", 4) || !memcmp(tag, "LIBF", 4)) {
         c->is_library_container = true;
      }
   }
   if (!have_program && !c->is_library_container)
      return fail(error, error_size, W64DXBC_ERROR_FORMAT, "no SHDR/SHEX chunk");
   return W64DXBC_OK;
}

/* -- instructions ------------------------------------------------------------------------------------------------ */

struct decoder {
   const struct w64dxbc_container *c;
   struct w64dxbc_instr *in;
   char *error;
   size_t error_size;
};

static int
decode_operand(struct decoder *d, uint32_t *p, uint32_t end, struct w64dxbc_operand *op, unsigned depth)
{
   const uint8_t *code = d->c->code;

   memset(op, 0, sizeof(*op));
   for (unsigned i = 0; i < 3; ++i)
      op->index[i].rel = -1;
   if (*p >= end)
      return fail(d->error, d->error_size, W64DXBC_ERROR_FORMAT, "truncated operand at dword %u", *p);
   uint32_t tok = rd32(code + 4 * (*p)++);

   op->type = (tok >> 12) & 0xff;
   switch (tok & 3) {
   case 0:
      op->num_components = 0;
      break;
   case 1:
      op->num_components = 1;
      op->mask = 0x1;
      break;
   case 2:
      op->num_components = 4;
      op->sel_mode = (tok >> 2) & 3;
      switch (op->sel_mode) {
      case 0:
         op->mask = (tok >> 4) & 0xf;
         for (unsigned i = 0; i < 4; ++i)
            op->swizzle[i] = i;
         break;
      case 1:
         op->mask = 0xf;
         for (unsigned i = 0; i < 4; ++i)
            op->swizzle[i] = (tok >> (4 + 2 * i)) & 3;
         break;
      case 2:
         op->mask = 1u << ((tok >> 4) & 3);
         for (unsigned i = 0; i < 4; ++i)
            op->swizzle[i] = (tok >> 4) & 3;
         break;
      default:
         return fail(d->error, d->error_size, W64DXBC_ERROR_FORMAT, "operand selection mode 3");
      }
      break;
   default:
      return fail(d->error, d->error_size, W64DXBC_ERROR_UNSUPPORTED, "N-component operand");
   }
   op->index_dim = (tok >> 20) & 3;
   for (unsigned i = 0; i < 3; ++i)
      op->index[i].rep = (tok >> (22 + 3 * i)) & 7;

   bool ext = tok >> 31;
   while (ext) {
      if (*p >= end)
         return fail(d->error, d->error_size, W64DXBC_ERROR_FORMAT, "truncated extended operand");
      uint32_t t = rd32(code + 4 * (*p)++);
      switch (t & 0x3f) {
      case 0:
         break;
      case 1: /* D3D10_SB_EXTENDED_OPERAND_MODIFIER */
         op->modifier = (t >> 6) & 0xff;
         op->min_precision = (t >> 14) & 7;
         if (op->modifier > 3)
            return fail(d->error, d->error_size, W64DXBC_ERROR_FORMAT, "operand modifier %u", op->modifier);
         break;
      default:
         return fail(d->error, d->error_size, W64DXBC_ERROR_UNSUPPORTED, "extended operand token type %u", t & 0x3f);
      }
      ext = t >> 31;
   }

   if (op->type == W64DXBC_OPERAND_IMMEDIATE32) {
      unsigned n = op->num_components;
      if (n == 0)
         return fail(d->error, d->error_size, W64DXBC_ERROR_FORMAT, "immediate without components");
      if (end - *p < n)
         return fail(d->error, d->error_size, W64DXBC_ERROR_FORMAT, "truncated immediate");
      for (unsigned i = 0; i < n; ++i)
         op->imm[i] = rd32(code + 4 * (*p)++);
   } else if (op->type == W64DXBC_OPERAND_IMMEDIATE64) {
      return fail(d->error, d->error_size, W64DXBC_ERROR_UNSUPPORTED, "64-bit immediate (double precision)");
   }

   for (unsigned i = 0; i < op->index_dim; ++i) {
      struct w64dxbc_index *ix = &op->index[i];
      switch (ix->rep) {
      case 0: /* IMMEDIATE32 */
      case 3: /* IMMEDIATE32_PLUS_RELATIVE */
         if (*p >= end)
            return fail(d->error, d->error_size, W64DXBC_ERROR_FORMAT, "truncated operand index");
         ix->imm = rd32(code + 4 * (*p)++);
         break;
      case 1: /* IMMEDIATE64 */
      case 4: /* IMMEDIATE64_PLUS_RELATIVE */
         if (end - *p < 2)
            return fail(d->error, d->error_size, W64DXBC_ERROR_FORMAT, "truncated operand index");
         if (rd32(code + 4 * *p) != 0)
            return fail(d->error, d->error_size, W64DXBC_ERROR_UNSUPPORTED, "64-bit operand index");
         ix->imm = rd32(code + 4 * (*p + 1));
         *p += 2;
         break;
      case 2: /* RELATIVE */
         break;
      default:
         return fail(d->error, d->error_size, W64DXBC_ERROR_FORMAT, "operand index representation %u", ix->rep);
      }
      if (ix->rep >= 2) {
         if (depth >= 3)
            return fail(d->error, d->error_size, W64DXBC_ERROR_UNSUPPORTED, "relative indices nested too deep");
         if (d->in->num_rel >= W64DXBC_MAX_RELATIVE)
            return fail(d->error, d->error_size, W64DXBC_ERROR_UNSUPPORTED, "too many relative indices");
         unsigned r = d->in->num_rel++;
         ix->rel = (int8_t)r;
         int ret = decode_operand(d, p, end, &d->in->rel[r], depth + 1);
         if (ret)
            return ret;
      }
   }
   return W64DXBC_OK;
}

static int8_t
sext4(uint32_t v)
{
   return (int8_t)((v & 0x8) ? (int)(v & 0xf) - 16 : (int)(v & 0xf));
}

int
w64dxbc_decode(const struct w64dxbc_container *c, uint32_t *pos, struct w64dxbc_instr *in, char *error,
               size_t error_size)
{
   const uint8_t *code = c->code;
   const uint32_t at = *pos, end = c->num_tokens;
   struct decoder d = {c, in, error, error_size};

   memset(in, 0, offsetof(struct w64dxbc_instr, op));
   in->num_rel = 0;
   in->extra = NULL;
   in->extra_count = 0;
   if (!code || at >= end)
      return fail(error, error_size, W64DXBC_ERROR_FORMAT, "no instruction at dword %u", at);

   uint32_t tok = rd32(code + 4 * at);
   in->token = tok;
   in->opcode = tok & 0x7ff;
   in->offset = at;

   if (in->opcode == W64DXBC_OP_CUSTOMDATA) {
      if (end - at < 2)
         return fail(error, error_size, W64DXBC_ERROR_FORMAT, "truncated custom data");
      uint32_t len = rd32(code + 4 * (at + 1));
      if (len < 2 || len > end - at)
         return fail(error, error_size, W64DXBC_ERROR_FORMAT, "custom data of %u dwords at %u", len, at);
      in->length = len;
      in->extra = code + 4 * (at + 2);
      in->extra_count = len - 2;
      *pos = at + len;
      return W64DXBC_OK;
   }

   uint32_t len = (tok >> 24) & 0x7f;
   if (len == 0 || len > end - at)
      return fail(error, error_size, W64DXBC_ERROR_FORMAT, "%s at dword %u: length %u (program %u)",
                  w64dxbc_opcode_name(in->opcode), at, len, end);
   in->length = len;
   const bool decl = w64dxbc_is_declaration(in->opcode);
   if (!decl) {
      in->saturate = (tok >> 13) & 1;
      in->test_nz = (tok >> 18) & 1;
      in->precise = ((tok >> 19) & 0xf) != 0;
   }

   uint32_t p = at + 1, iend = at + len;
   bool ext = tok >> 31;
   while (ext) {
      if (p >= iend)
         return fail(error, error_size, W64DXBC_ERROR_FORMAT, "truncated extended opcode at %u", at);
      uint32_t t = rd32(code + 4 * p++);
      switch (t & 0x3f) {
      case 1: /* SAMPLE_CONTROLS */
         in->texel_offset[0] = sext4(t >> 9);
         in->texel_offset[1] = sext4(t >> 13);
         in->texel_offset[2] = sext4(t >> 17);
         break;
      case 2: /* RESOURCE_DIM (SM5, informative: the declaration has it) */
      case 3: /* RESOURCE_RETURN_TYPE (SM5) */
         break;
      default:
         return fail(error, error_size, W64DXBC_ERROR_UNSUPPORTED, "%s: extended opcode token type %u",
                     w64dxbc_opcode_name(in->opcode), t & 0x3f);
      }
      ext = t >> 31;
   }

   if (decl) {
      unsigned n = declaration_operands(in->opcode);
      for (unsigned i = 0; i < n; ++i) {
         int ret = decode_operand(&d, &p, iend, &in->op[in->num_operands++], 0);
         if (ret)
            return ret;
      }
      in->extra = code + 4 * p;
      in->extra_count = iend - p;
   } else {
      while (p < iend) {
         if (in->num_operands >= W64DXBC_MAX_OPERANDS)
            return fail(error, error_size, W64DXBC_ERROR_FORMAT, "%s at %u: too many operands",
                        w64dxbc_opcode_name(in->opcode), at);
         int ret = decode_operand(&d, &p, iend, &in->op[in->num_operands++], 0);
         if (ret)
            return ret;
      }
   }
   if (p > iend)
      return fail(error, error_size, W64DXBC_ERROR_FORMAT, "%s at %u: operands past the instruction",
                  w64dxbc_opcode_name(in->opcode), at);
   *pos = iend;
   return W64DXBC_OK;
}

static void
print_operand(FILE *fp, const struct w64dxbc_instr *in, const struct w64dxbc_operand *op, unsigned depth)
{
   static const char *const prefix[] = {"r", "v", "o", "x", "l", "d", "s", "t", "cb", "icb", "label", "vPrim",
                                        "oDepth", "null", "rasterizer", "oMask"};
   static const char comp[] = "xyzw";

   if (op->modifier & 1)
      fprintf(fp, "-");
   if (op->modifier & 2)
      fprintf(fp, "|");
   if (op->type < sizeof(prefix) / sizeof(prefix[0]))
      fprintf(fp, "%s", prefix[op->type]);
   else
      fprintf(fp, "operand%u", op->type);
   if (op->type == W64DXBC_OPERAND_IMMEDIATE32) {
      fprintf(fp, "(");
      for (unsigned i = 0; i < op->num_components; ++i)
         fprintf(fp, "%s0x%08x", i ? ", " : "", op->imm[i]);
      fprintf(fp, ")");
   }
   for (unsigned i = 0; i < op->index_dim; ++i) {
      const struct w64dxbc_index *ix = &op->index[i];
      bool bracket = i > 0 || ix->rel >= 0 || op->type == W64DXBC_OPERAND_CONSTANT_BUFFER;
      if (bracket)
         fprintf(fp, "[");
      if (ix->rel >= 0 && depth < 3 && ix->rel < in->num_rel) {
         print_operand(fp, in, &in->rel[ix->rel], depth + 1);
         if (ix->imm)
            fprintf(fp, " + %u", ix->imm);
      } else {
         fprintf(fp, "%u", ix->imm);
      }
      if (bracket)
         fprintf(fp, "]");
   }
   if (op->num_components == 4) {
      fprintf(fp, ".");
      if (op->sel_mode == 0) {
         for (unsigned i = 0; i < 4; ++i)
            if (op->mask & (1u << i))
               fprintf(fp, "%c", comp[i]);
      } else if (op->sel_mode == 1) {
         for (unsigned i = 0; i < 4; ++i)
            fprintf(fp, "%c", comp[op->swizzle[i]]);
      } else {
         fprintf(fp, "%c", comp[op->swizzle[0]]);
      }
   }
   if (op->modifier & 2)
      fprintf(fp, "|");
}

void
w64dxbc_print_instr(FILE *fp, const struct w64dxbc_instr *in)
{
   fprintf(fp, "%s%s%s", w64dxbc_opcode_name(in->opcode), in->saturate ? "_sat" : "",
           (in->opcode == W64DXBC_OP_IF || in->opcode == W64DXBC_OP_BREAKC || in->opcode == W64DXBC_OP_CONTINUEC ||
            in->opcode == W64DXBC_OP_RETC || in->opcode == W64DXBC_OP_DISCARD)
              ? (in->test_nz ? "_nz" : "_z")
              : "");
   if (in->texel_offset[0] || in->texel_offset[1] || in->texel_offset[2])
      fprintf(fp, "(%d,%d,%d)", in->texel_offset[0], in->texel_offset[1], in->texel_offset[2]);
   for (unsigned i = 0; i < in->num_operands; ++i) {
      fprintf(fp, i ? ", " : " ");
      print_operand(fp, in, &in->op[i], 0);
   }
   for (unsigned i = 0; i < in->extra_count && i < 4; ++i)
      fprintf(fp, "%s0x%x", i || in->num_operands ? ", " : " ", rd32(in->extra + 4 * i));
   fprintf(fp, "\n");
}

/* -- translation ------------------------------------------------------------------------------------------------- */

#define MAX_REGS 32      /* v#, o# (D3D10: 16 vertex inputs, 32 PS inputs, 8 targets) */
#define MAX_IO_DCLS 96
#define MAX_CF 64
#define MAX_XTEMPS 64
#define MAX_RESOURCES 128
#define MAX_SAMPLERS 16
#define MAX_CBS 14

enum src_type { SRC_FLOAT, SRC_INT, SRC_UINT };

struct io_dcl {
   uint32_t opcode, reg, name, interp;
   uint8_t mask;
};

struct cf_entry {
   bool is_loop, has_else, has_return;
   nir_if *nif;
   nir_loop *loop;
};

struct ctx {
   nir_builder b;
   const struct w64dxbc_container *dx;
   const struct w64dxbc_nir_options *opt;
   struct w64dxbc_nir_info *info;
   char *error;
   size_t error_size;
   int status;

   mesa_shader_stage stage;
   bool library;

   /* declarations */
   unsigned num_temps;
   nir_variable **temps;
   struct {
      nir_variable *var;
      unsigned size;
   } xtemps[MAX_XTEMPS];
   nir_variable *icb;
   unsigned icb_size;
   struct io_dcl in_dcls[MAX_IO_DCLS], out_dcls[MAX_IO_DCLS];
   unsigned num_in_dcls, num_out_dcls;
   nir_variable *in[MAX_REGS], *out[MAX_REGS];
   nir_variable *depth, *sample_mask;
   struct {
      bool declared;
      unsigned dim;
      nir_alu_type type;
   } res[MAX_RESOURCES];
   struct {
      bool declared;
      unsigned mode;
   } samp[MAX_SAMPLERS];
   struct {
      bool declared;
      unsigned size;
   } cb[MAX_CBS];

   /* varyings: the element -> slot map */
   struct w64dxbc_varying map[W64DXBC_MAX_VARYINGS];
   unsigned map_count;
   uint32_t slots_taken;

   /* control flow */
   struct cf_entry cf[MAX_CF];
   unsigned cf_depth, loop_depth;
   bool need_wrapper;
   nir_variable *returned;
   uint32_t last_offset;  /* the program's last instruction */
};

static bool
err(struct ctx *c, int code, const char *fmt, ...)
{
   if (c->status == W64DXBC_OK) {
      c->status = code;
      if (c->error && c->error_size) {
         va_list ap;
         va_start(ap, fmt);
         vsnprintf(c->error, c->error_size, fmt, ap);
         va_end(ap);
      }
   }
   return false;
}

static nir_alu_type
component_alu_type(uint32_t component_type)
{
   switch (component_type) {
   case 1:
      return nir_type_uint32;
   case 2:
      return nir_type_int32;
   default:
      return nir_type_float32;
   }
}

static const struct glsl_type *
vector_type(nir_alu_type t, unsigned n)
{
   switch (t) {
   case nir_type_uint32:
      return glsl_uvec_type(n);
   case nir_type_int32:
      return glsl_ivec_type(n);
   default:
      return glsl_vec_type(n);
   }
}

/* The varying slot of a signature element (assigned once, in the order the caller asks). */
static int
varying_slot(struct ctx *c, const char *name, uint32_t index)
{
   const uint32_t h = w64dxbc_semantic_hash(name);
   for (unsigned i = 0; i < c->map_count; ++i)
      if (c->map[i].name_hash == h && c->map[i].semantic_index == index)
         return (int)c->map[i].slot;
   if (c->map_count >= W64DXBC_MAX_VARYINGS) {
      err(c, W64DXBC_ERROR_UNSUPPORTED, "more than %u varyings", W64DXBC_MAX_VARYINGS);
      return -1;
   }
   unsigned slot = 0;
   while (slot < W64DXBC_MAX_VARYINGS && (c->slots_taken & (1u << slot)))
      ++slot;
   if (slot >= W64DXBC_MAX_VARYINGS) {
      err(c, W64DXBC_ERROR_UNSUPPORTED, "no free varying slot");
      return -1;
   }
   c->slots_taken |= 1u << slot;
   c->map[c->map_count++] = (struct w64dxbc_varying){h, index, slot};
   return (int)slot;
}

static void
init_map(struct ctx *c)
{
   if (c->opt && c->opt->varyings) {
      for (unsigned i = 0; i < c->opt->varying_count && c->map_count < W64DXBC_MAX_VARYINGS; ++i) {
         const struct w64dxbc_varying *v = &c->opt->varyings[i];
         if (v->slot >= W64DXBC_MAX_VARYINGS || (c->slots_taken & (1u << v->slot)))
            continue;
         c->map[c->map_count++] = *v;
         c->slots_taken |= 1u << v->slot;
      }
   }
   /* the shader's own elements in signature order (so a VS and a PS with the same signature agree) */
   const struct w64dxbc_signature *sig =
      c->stage == MESA_SHADER_VERTEX ? (c->dx->has_osgn ? &c->dx->osgn : NULL) : (c->dx->has_isgn ? &c->dx->isgn : NULL);
   if (sig && !c->library) {
      for (unsigned i = 0; i < sig->count; ++i)
         if (sig->elements[i].system_value == W64DXBC_NAME_UNDEFINED)
            varying_slot(c, sig->elements[i].name, sig->elements[i].semantic_index);
   }
}

/* -- pass 1: declarations and structure -------------------------------------------------------------------------- */

static bool
add_io_dcl(struct ctx *c, const struct w64dxbc_instr *in, bool output)
{
   const struct w64dxbc_operand *op = &in->op[0];
   struct io_dcl d = {in->opcode, 0, 0, 0, op->mask};
   const bool sv = in->opcode == W64DXBC_OP_DCL_INPUT_SGV || in->opcode == W64DXBC_OP_DCL_INPUT_SIV ||
                   in->opcode == W64DXBC_OP_DCL_INPUT_PS_SGV || in->opcode == W64DXBC_OP_DCL_INPUT_PS_SIV ||
                   in->opcode == W64DXBC_OP_DCL_OUTPUT_SGV || in->opcode == W64DXBC_OP_DCL_OUTPUT_SIV;
   const bool ps_in = in->opcode == W64DXBC_OP_DCL_INPUT_PS || in->opcode == W64DXBC_OP_DCL_INPUT_PS_SGV ||
                      in->opcode == W64DXBC_OP_DCL_INPUT_PS_SIV;

   if (sv) {
      if (in->extra_count < 1)
         return err(c, W64DXBC_ERROR_FORMAT, "%s without a system value", w64dxbc_opcode_name(in->opcode));
      d.name = rd32(in->extra) & 0xffff;
   }
   if (ps_in)
      d.interp = (in->token >> 11) & 0xf;

   if (op->type == W64DXBC_OPERAND_OUTPUT_DEPTH || op->type == W64DXBC_OPERAND_OUTPUT_COVERAGE_MASK ||
       op->type == W64DXBC_OPERAND_INPUT_PRIMITIVEID) {
      d.reg = ~0u;
   } else {
      if (op->type != (output ? W64DXBC_OPERAND_OUTPUT : W64DXBC_OPERAND_INPUT))
         return err(c, W64DXBC_ERROR_UNSUPPORTED, "%s of operand type %u", w64dxbc_opcode_name(in->opcode),
                    op->type);
      if (op->index_dim != 1 || op->index[0].rel >= 0)
         return err(c, W64DXBC_ERROR_UNSUPPORTED, "%s with %u-D or relative index",
                    w64dxbc_opcode_name(in->opcode), op->index_dim);
      if (op->index[0].imm >= MAX_REGS)
         return err(c, W64DXBC_ERROR_UNSUPPORTED, "%s register %u", w64dxbc_opcode_name(in->opcode),
                    op->index[0].imm);
      d.reg = op->index[0].imm;
   }
   if (output) {
      if (c->num_out_dcls >= MAX_IO_DCLS)
         return err(c, W64DXBC_ERROR_UNSUPPORTED, "too many output declarations");
      c->out_dcls[c->num_out_dcls++] = d;
   } else {
      if (c->num_in_dcls >= MAX_IO_DCLS)
         return err(c, W64DXBC_ERROR_UNSUPPORTED, "too many input declarations");
      c->in_dcls[c->num_in_dcls++] = d;
   }
   return true;
}

static bool
declare(struct ctx *c, const struct w64dxbc_instr *in)
{
   const struct w64dxbc_operand *op = &in->op[0];

   switch (in->opcode) {
   case W64DXBC_OP_DCL_GLOBAL_FLAGS: {
      uint32_t flags = (in->token >> 11) & 0x1fff;
      c->info->refactoring_allowed = flags & 1;
      c->info->early_depth_stencil = (flags >> 2) & 1;
      /* bit 1: double precision, bit 3: raw/structured buffers in non-CS (SM5): nothing to do until used */
      return true;
   }
   case W64DXBC_OP_DCL_TEMPS:
      if (in->extra_count < 1)
         return err(c, W64DXBC_ERROR_FORMAT, "DCL_TEMPS without a count");
      if (rd32(in->extra) > 4096)
         return err(c, W64DXBC_ERROR_FORMAT, "DCL_TEMPS %u", rd32(in->extra));
      c->num_temps = rd32(in->extra);
      return true;
   case W64DXBC_OP_DCL_INDEXABLE_TEMP: {
      if (in->extra_count < 3)
         return err(c, W64DXBC_ERROR_FORMAT, "truncated DCL_INDEXABLE_TEMP");
      uint32_t reg = rd32(in->extra), size = rd32(in->extra + 4);
      if (reg >= MAX_XTEMPS || size == 0 || size > 4096)
         return err(c, W64DXBC_ERROR_UNSUPPORTED, "indexable temp x%u[%u]", reg, size);
      c->xtemps[reg].size = size;
      return true;
   }
   case W64DXBC_OP_DCL_CONSTANT_BUFFER:
      if (op->type != W64DXBC_OPERAND_CONSTANT_BUFFER || op->index_dim != 2 || op->index[0].rel >= 0 ||
          op->index[1].rel >= 0)
         return err(c, W64DXBC_ERROR_UNSUPPORTED, "DCL_CONSTANT_BUFFER form");
      if (op->index[0].imm >= MAX_CBS || op->index[1].imm > 4096)
         return err(c, W64DXBC_ERROR_FORMAT, "constant buffer cb%u[%u]", op->index[0].imm, op->index[1].imm);
      c->cb[op->index[0].imm].declared = true;
      c->cb[op->index[0].imm].size = op->index[1].imm;
      c->info->cb_size[op->index[0].imm] = op->index[1].imm;
      return true;
   case W64DXBC_OP_DCL_SAMPLER:
      if (op->type != W64DXBC_OPERAND_SAMPLER || op->index_dim != 1 || op->index[0].rel >= 0 ||
          op->index[0].imm >= MAX_SAMPLERS)
         return err(c, W64DXBC_ERROR_UNSUPPORTED, "DCL_SAMPLER form");
      c->samp[op->index[0].imm].declared = true;
      c->samp[op->index[0].imm].mode = (in->token >> 11) & 0xf;
      return true;
   case W64DXBC_OP_DCL_RESOURCE: {
      if (op->type != W64DXBC_OPERAND_RESOURCE || op->index_dim != 1 || op->index[0].rel >= 0 ||
          op->index[0].imm >= MAX_RESOURCES || in->extra_count < 1)
         return err(c, W64DXBC_ERROR_UNSUPPORTED, "DCL_RESOURCE form");
      unsigned t = op->index[0].imm, dim = (in->token >> 11) & 0x1f;
      uint32_t ret = rd32(in->extra);
      unsigned rt = ret & 0xf;
      for (unsigned i = 1; i < 4; ++i)
         if (((ret >> (4 * i)) & 0xf) != rt)
            return err(c, W64DXBC_ERROR_UNSUPPORTED, "t%u: mixed return types 0x%x", t, ret);
      if (dim < 1 || dim > 10)
         return err(c, W64DXBC_ERROR_UNSUPPORTED, "t%u: resource dimension %u", t, dim);
      c->res[t].declared = true;
      c->res[t].dim = dim;
      switch (rt) {
      case 1: /* UNORM */
      case 2: /* SNORM */
      case 5: /* FLOAT */
         c->res[t].type = nir_type_float32;
         break;
      case 3:
         c->res[t].type = nir_type_int32;
         break;
      case 4:
         c->res[t].type = nir_type_uint32;
         break;
      default:
         return err(c, W64DXBC_ERROR_UNSUPPORTED, "t%u: return type %u", t, rt);
      }
      return true;
   }
   case W64DXBC_OP_DCL_INPUT:
   case W64DXBC_OP_DCL_INPUT_SGV:
   case W64DXBC_OP_DCL_INPUT_SIV:
   case W64DXBC_OP_DCL_INPUT_PS:
   case W64DXBC_OP_DCL_INPUT_PS_SGV:
   case W64DXBC_OP_DCL_INPUT_PS_SIV:
      return add_io_dcl(c, in, false);
   case W64DXBC_OP_DCL_OUTPUT:
   case W64DXBC_OP_DCL_OUTPUT_SGV:
   case W64DXBC_OP_DCL_OUTPUT_SIV:
      return add_io_dcl(c, in, true);
   case W64DXBC_OP_CUSTOMDATA: {
      unsigned cls = in->token >> 11;
      if (cls != 3) /* comments, debug info, opaque data, shader messages */
         return true;
      if (c->icb_size)
         return err(c, W64DXBC_ERROR_FORMAT, "two immediate constant buffers");
      if (in->extra_count % 4 || in->extra_count / 4 > 4096)
         return err(c, W64DXBC_ERROR_FORMAT, "immediate constant buffer of %u dwords", in->extra_count);
      c->icb_size = in->extra_count / 4;
      return true;
   }
   case W64DXBC_OP_DCL_INDEX_RANGE:
      /* only matters for relative input/output indexing, which the translator refuses */
      return true;
   default:
      return err(c, W64DXBC_ERROR_UNSUPPORTED, "declaration %s", w64dxbc_opcode_name(in->opcode));
   }
}

/* Declarations, the control-flow structure, whether RET needs the return loop, the instruction count. */
static bool
scan(struct ctx *c)
{
   struct w64dxbc_instr *in = malloc(sizeof(*in));
   uint32_t pos = 2;
   int depth = 0, loops = 0;
   bool kinds[MAX_CF] = {0}; /* true: loop */
   bool has_else[MAX_CF] = {0};
   bool ret_seen = false; /* a RET at depth 0 was seen; anything executable after it needs the loop */

   if (!in)
      return err(c, W64DXBC_ERROR_INTERNAL, "out of memory");
   while (pos < c->dx->num_tokens && c->status == W64DXBC_OK) {
      int ret = w64dxbc_decode(c->dx, &pos, in, c->error, c->error_size);
      if (ret) {
         c->status = ret;
         break;
      }
      if (w64dxbc_is_declaration(in->opcode)) {
         declare(c, in);
         continue;
      }
      c->info->instructions++;
      c->last_offset = in->offset;
      if (ret_seen && in->opcode != W64DXBC_OP_NOP)
         c->need_wrapper = true;
      switch (in->opcode) {
      case W64DXBC_OP_IF:
      case W64DXBC_OP_LOOP:
         if (depth >= MAX_CF) {
            err(c, W64DXBC_ERROR_UNSUPPORTED, "control flow nested deeper than %u", MAX_CF);
            break;
         }
         kinds[depth] = in->opcode == W64DXBC_OP_LOOP;
         has_else[depth] = false;
         loops += kinds[depth];
         depth++;
         break;
      case W64DXBC_OP_ELSE:
         if (depth == 0 || kinds[depth - 1] || has_else[depth - 1])
            err(c, W64DXBC_ERROR_FORMAT, "ELSE without IF at dword %u", in->offset);
         else
            has_else[depth - 1] = true;
         break;
      case W64DXBC_OP_ENDIF:
      case W64DXBC_OP_ENDLOOP:
         if (depth == 0 || kinds[depth - 1] != (in->opcode == W64DXBC_OP_ENDLOOP)) {
            err(c, W64DXBC_ERROR_FORMAT, "%s without its opening at dword %u", w64dxbc_opcode_name(in->opcode),
                in->offset);
         } else {
            depth--;
            loops -= kinds[depth];
         }
         break;
      case W64DXBC_OP_BREAK:
      case W64DXBC_OP_BREAKC:
      case W64DXBC_OP_CONTINUE:
      case W64DXBC_OP_CONTINUEC:
         if (loops == 0)
            err(c, W64DXBC_ERROR_UNSUPPORTED, "%s outside a loop at dword %u", w64dxbc_opcode_name(in->opcode),
                in->offset);
         break;
      case W64DXBC_OP_RET:
         if (depth > 0)
            c->need_wrapper = true;
         else
            ret_seen = true;
         break;
      case W64DXBC_OP_RETC:
         c->need_wrapper = true;
         break;
      default:
         break;
      }
   }
   if (c->status == W64DXBC_OK && depth != 0)
      err(c, W64DXBC_ERROR_FORMAT, "unterminated IF/LOOP at the end of the program");
   free(in);
   return c->status == W64DXBC_OK;
}

/* -- operands ---------------------------------------------------------------------------------------------------- */

static nir_def *load_src(struct ctx *c, const struct w64dxbc_instr *in, const struct w64dxbc_operand *op,
                         enum src_type type);

static nir_def *
zero4(struct ctx *c)
{
   return nir_imm_zero(&c->b, 4, 32);
}

/* Value of index i of op: immediate, plus the relative operand's first selected component. */
static nir_def *
index_value(struct ctx *c, const struct w64dxbc_instr *in, const struct w64dxbc_operand *op, unsigned i)
{
   const struct w64dxbc_index *ix = &op->index[i];
   nir_def *v = nir_imm_int(&c->b, (int)ix->imm);
   if (ix->rel >= 0) {
      if (ix->rel >= in->num_rel) {
         err(c, W64DXBC_ERROR_FORMAT, "bad relative index");
         return v;
      }
      nir_def *r = nir_channel(&c->b, load_src(c, in, &in->rel[ix->rel], SRC_UINT), 0);
      v = ix->imm ? nir_iadd(&c->b, r, v) : r;
   }
   return v;
}

static bool
imm_index(struct ctx *c, const struct w64dxbc_operand *op, unsigned dims, const char *what)
{
   if (op->index_dim != dims)
      return err(c, W64DXBC_ERROR_FORMAT, "%s with %u indices", what, op->index_dim);
   for (unsigned i = 0; i < dims; ++i)
      if (op->index[i].rel >= 0)
         return err(c, W64DXBC_ERROR_UNSUPPORTED, "relative index on %s", what);
   return true;
}

static nir_variable *
temp_var(struct ctx *c, const struct w64dxbc_operand *op)
{
   if (!imm_index(c, op, 1, "r#"))
      return NULL;
   unsigned r = op->index[0].imm;
   if (r >= c->num_temps) {
      err(c, W64DXBC_ERROR_FORMAT, "r%u beyond DCL_TEMPS %u", r, c->num_temps);
      return NULL;
   }
   if (!c->temps[r])
      c->temps[r] = nir_local_variable_create(c->b.impl, glsl_uvec4_type(), NULL);
   return c->temps[r];
}

/* x#[i]: the deref of element i, NULL if i is out of range (reads give 0, writes are dropped, as D3D says for
 * indexable temps... out-of-range indexing is undefined there; we keep it harmless). */
static nir_deref_instr *
xtemp_deref(struct ctx *c, const struct w64dxbc_instr *in, const struct w64dxbc_operand *op, nir_def **in_range)
{
   if (op->index_dim != 2 || op->index[0].rel >= 0) {
      err(c, W64DXBC_ERROR_FORMAT, "x# operand form");
      return NULL;
   }
   unsigned x = op->index[0].imm;
   if (x >= MAX_XTEMPS || !c->xtemps[x].size) {
      err(c, W64DXBC_ERROR_FORMAT, "x%u not declared", x);
      return NULL;
   }
   if (!c->xtemps[x].var)
      c->xtemps[x].var = nir_local_variable_create(c->b.impl, glsl_array_type(glsl_uvec4_type(), c->xtemps[x].size, 0),
                                                   NULL);
   nir_def *i = index_value(c, in, op, 1);
   *in_range = nir_ult_imm(&c->b, i, c->xtemps[x].size);
   i = nir_umin(&c->b, i, nir_imm_int(&c->b, (int)c->xtemps[x].size - 1));
   return nir_build_deref_array(&c->b, nir_build_deref_var(&c->b, c->xtemps[x].var), i);
}

/* The register an operand names, as a raw vec4 (no swizzle, no modifier). */
static nir_def *
load_reg(struct ctx *c, const struct w64dxbc_instr *in, const struct w64dxbc_operand *op)
{
   nir_builder *b = &c->b;

   switch (op->type) {
   case W64DXBC_OPERAND_TEMP: {
      nir_variable *v = temp_var(c, op);
      return v ? nir_load_var(b, v) : zero4(c);
   }
   case W64DXBC_OPERAND_INPUT: {
      if (!imm_index(c, op, 1, "v#"))
         return zero4(c);
      unsigned r = op->index[0].imm;
      if (r >= MAX_REGS || !c->in[r]) {
         err(c, W64DXBC_ERROR_FORMAT, "v%u read but not declared", r);
         return zero4(c);
      }
      return nir_load_var(b, c->in[r]);
   }
   case W64DXBC_OPERAND_IMMEDIATE32:
      if (op->num_components == 1)
         return nir_imm_ivec4(b, (int)op->imm[0], (int)op->imm[0], (int)op->imm[0], (int)op->imm[0]);
      return nir_imm_ivec4(b, (int)op->imm[0], (int)op->imm[1], (int)op->imm[2], (int)op->imm[3]);
   case W64DXBC_OPERAND_CONSTANT_BUFFER: {
      if (op->index_dim != 2 || op->index[0].rel >= 0) {
         err(c, W64DXBC_ERROR_UNSUPPORTED, "constant buffer operand form");
         return zero4(c);
      }
      unsigned slot = op->index[0].imm;
      if (slot >= MAX_CBS || !c->cb[slot].declared) {
         err(c, W64DXBC_ERROR_FORMAT, "cb%u not declared", slot);
         return zero4(c);
      }
      const unsigned size = c->cb[slot].size;
      c->info->cb_used |= 1u << slot;
      if (op->index[1].rel < 0) {
         if (op->index[1].imm >= size)
            return zero4(c);
         return nir_load_ubo(b, 4, 32, nir_imm_int(b, (int)slot), nir_imm_int(b, (int)op->index[1].imm * 16),
                             .align_mul = 16, .align_offset = 0, .range_base = 0, .range = size * 16);
      }
      nir_def *off = nir_imul_imm(b, index_value(c, in, op, 1), 16);
      return nir_load_ubo(b, 4, 32, nir_imm_int(b, (int)slot), off, .align_mul = 16, .align_offset = 0,
                          .range_base = 0, .range = size * 16);
   }
   case W64DXBC_OPERAND_IMMEDIATE_CONSTANT_BUFFER: {
      if (op->index_dim != 1 || !c->icb) {
         err(c, W64DXBC_ERROR_FORMAT, "icb operand without an immediate constant buffer");
         return zero4(c);
      }
      nir_def *i = index_value(c, in, op, 0);
      nir_def *ok = nir_ult_imm(b, i, c->icb_size);
      i = nir_umin(b, i, nir_imm_int(b, (int)c->icb_size - 1));
      nir_def *v = nir_load_deref(b, nir_build_deref_array(b, nir_build_deref_var(b, c->icb), i));
      return nir_bcsel(b, ok, v, zero4(c));
   }
   case W64DXBC_OPERAND_INDEXABLE_TEMP: {
      nir_def *ok;
      nir_deref_instr *d = xtemp_deref(c, in, op, &ok);
      if (!d)
         return zero4(c);
      return nir_bcsel(b, ok, nir_load_deref(b, d), zero4(c));
   }
   case W64DXBC_OPERAND_OUTPUT:
      err(c, W64DXBC_ERROR_FORMAT, "output register read");
      return zero4(c);
   default:
      err(c, W64DXBC_ERROR_UNSUPPORTED, "source operand type %u", op->type);
      return zero4(c);
   }
}

/* A source: swizzled vec4 with its modifier applied as the instruction's type says. */
static nir_def *
load_src(struct ctx *c, const struct w64dxbc_instr *in, const struct w64dxbc_operand *op, enum src_type type)
{
   nir_builder *b = &c->b;

   if (op->num_components == 0) {
      err(c, W64DXBC_ERROR_FORMAT, "source operand without components");
      return zero4(c);
   }
   nir_def *v = load_reg(c, in, op);
   unsigned swz[4];
   for (unsigned i = 0; i < 4; ++i)
      swz[i] = op->num_components == 1 ? 0 : op->swizzle[i];
   v = nir_swizzle(b, v, swz, 4);

   if (op->modifier & 2)
      v = type == SRC_FLOAT ? nir_fabs(b, v) : nir_iabs(b, v);
   if (op->modifier & 1)
      v = type == SRC_FLOAT ? nir_fneg(b, v) : nir_ineg(b, v);
   return v;
}

static nir_def *
src_scalar(struct ctx *c, const struct w64dxbc_instr *in, unsigned i, enum src_type type)
{
   return nir_channel(&c->b, load_src(c, in, &in->op[i], type), 0);
}

/* Writes vec4 v to a destination operand, component i of v to component i of the register, as its mask says. */
static void
store_dst(struct ctx *c, const struct w64dxbc_instr *in, const struct w64dxbc_operand *op, nir_def *v, bool is_float)
{
   nir_builder *b = &c->b;

   if (in->saturate) {
      if (!is_float) {
         err(c, W64DXBC_ERROR_FORMAT, "%s_sat on an integer result", w64dxbc_opcode_name(in->opcode));
         return;
      }
      v = nir_fsat(b, v);
   }
   if (op->type == W64DXBC_OPERAND_NULL)
      return;
   if (op->modifier) {
      err(c, W64DXBC_ERROR_FORMAT, "modifier on a destination");
      return;
   }
   unsigned mask;
   if (op->num_components == 1) {
      mask = 0x1;
   } else if (op->num_components == 4 && op->sel_mode == 0) {
      mask = op->mask;
   } else {
      err(c, W64DXBC_ERROR_FORMAT, "destination operand not in mask mode");
      return;
   }
   if (!mask)
      return;

   switch (op->type) {
   case W64DXBC_OPERAND_TEMP: {
      nir_variable *var = temp_var(c, op);
      if (var)
         nir_store_var(b, var, v, mask);
      return;
   }
   case W64DXBC_OPERAND_OUTPUT: {
      if (!imm_index(c, op, 1, "o#"))
         return;
      unsigned r = op->index[0].imm;
      if (r >= MAX_REGS || !c->out[r]) {
         err(c, W64DXBC_ERROR_FORMAT, "o%u written but not declared", r);
         return;
      }
      nir_store_var(b, c->out[r], v, mask);
      return;
   }
   case W64DXBC_OPERAND_INDEXABLE_TEMP: {
      nir_def *ok;
      nir_deref_instr *d = xtemp_deref(c, in, op, &ok);
      if (!d)
         return;
      nir_push_if(b, ok);
      nir_store_deref(b, d, v, mask);
      nir_pop_if(b, NULL);
      return;
   }
   case W64DXBC_OPERAND_OUTPUT_DEPTH:
      if (!c->depth) {
         err(c, W64DXBC_ERROR_FORMAT, "oDepth written but not declared");
         return;
      }
      nir_store_var(b, c->depth, nir_channel(b, v, 0), 0x1);
      return;
   case W64DXBC_OPERAND_OUTPUT_COVERAGE_MASK:
      if (!c->sample_mask) {
         err(c, W64DXBC_ERROR_FORMAT, "oMask written but not declared");
         return;
      }
      nir_store_var(b, c->sample_mask, nir_channel(b, v, 0), 0x1);
      return;
   default:
      err(c, W64DXBC_ERROR_UNSUPPORTED, "destination operand type %u", op->type);
      return;
   }
}

static nir_def *
rep4(nir_builder *b, nir_def *s)
{
   return nir_vec4(b, s, s, s, s);
}

/* D3D booleans: 0xFFFFFFFF or 0 */
static nir_def *
d3d_bool(nir_builder *b, nir_def *cond)
{
   return nir_ineg(b, nir_b2i32(b, cond));
}

static nir_def *
test(struct ctx *c, const struct w64dxbc_instr *in, unsigned i)
{
   nir_def *v = src_scalar(c, in, i, SRC_UINT);
   return in->test_nz ? nir_ine_imm(&c->b, v, 0) : nir_ieq_imm(&c->b, v, 0);
}

static bool
need_operands(struct ctx *c, const struct w64dxbc_instr *in, unsigned n)
{
   if (in->num_operands != n)
      return err(c, W64DXBC_ERROR_FORMAT, "%s with %u operands (needs %u)", w64dxbc_opcode_name(in->opcode),
                 in->num_operands, n);
   return true;
}

/* -- control flow ------------------------------------------------------------------------------------------------ */

/* A jump that may be followed by more code in the same DXBC block: NIR wants a jump to end its block, so it goes
 * inside an if (condition); later passes drop the dead code. */
static void
jump_if(struct ctx *c, nir_def *cond, nir_jump_type type)
{
   nir_push_if(&c->b, cond ? cond : nir_imm_true(&c->b));
   nir_jump(&c->b, type);
   nir_pop_if(&c->b, NULL);
}

static void
emit_return(struct ctx *c, nir_def *cond)
{
   if (!c->need_wrapper) /* the final RET */
      return;
   if (c->loop_depth == 0) {
      jump_if(c, cond, nir_jump_break); /* out of the return loop */
      return;
   }
   nir_push_if(&c->b, cond ? cond : nir_imm_true(&c->b));
   nir_store_var(&c->b, c->returned, nir_imm_true(&c->b), 0x1);
   nir_jump(&c->b, nir_jump_break);
   nir_pop_if(&c->b, NULL);
   for (unsigned i = 0; i < c->cf_depth; ++i)
      if (c->cf[i].is_loop)
         c->cf[i].has_return = true;
}

/* -- textures ---------------------------------------------------------------------------------------------------- */

enum { DIM_BUFFER = 1, DIM_1D, DIM_2D, DIM_2DMS, DIM_3D, DIM_CUBE, DIM_1DARRAY, DIM_2DARRAY, DIM_2DMSARRAY,
       DIM_CUBEARRAY };

static void
dim_info(unsigned dim, enum glsl_sampler_dim *sd, bool *array, unsigned *coords)
{
   static const struct {
      enum glsl_sampler_dim sd;
      bool array;
      unsigned coords;
   } t[] = {
      [DIM_BUFFER] = {GLSL_SAMPLER_DIM_BUF, false, 1},
      [DIM_1D] = {GLSL_SAMPLER_DIM_1D, false, 1},
      [DIM_2D] = {GLSL_SAMPLER_DIM_2D, false, 2},
      [DIM_2DMS] = {GLSL_SAMPLER_DIM_MS, false, 2},
      [DIM_3D] = {GLSL_SAMPLER_DIM_3D, false, 3},
      [DIM_CUBE] = {GLSL_SAMPLER_DIM_CUBE, false, 3},
      [DIM_1DARRAY] = {GLSL_SAMPLER_DIM_1D, true, 2},
      [DIM_2DARRAY] = {GLSL_SAMPLER_DIM_2D, true, 3},
      [DIM_2DMSARRAY] = {GLSL_SAMPLER_DIM_MS, true, 3},
      [DIM_CUBEARRAY] = {GLSL_SAMPLER_DIM_CUBE, true, 4},
   };
   *sd = t[dim].sd;
   *array = t[dim].array;
   *coords = t[dim].coords;
}

static bool
resource_operand(struct ctx *c, const struct w64dxbc_operand *op, unsigned *t)
{
   if (op->type != W64DXBC_OPERAND_RESOURCE || !imm_index(c, op, 1, "t#"))
      return err(c, W64DXBC_ERROR_FORMAT, "expected a t# operand");
   *t = op->index[0].imm;
   if (*t >= MAX_RESOURCES || !c->res[*t].declared)
      return err(c, W64DXBC_ERROR_FORMAT, "t%u not declared", *t);
   c->info->textures_used[*t / 64] |= 1ull << (*t % 64);
   return true;
}

static bool
sampler_operand(struct ctx *c, const struct w64dxbc_operand *op, unsigned *s)
{
   if (op->type != W64DXBC_OPERAND_SAMPLER || !imm_index(c, op, 1, "s#"))
      return err(c, W64DXBC_ERROR_FORMAT, "expected an s# operand");
   *s = op->index[0].imm;
   if (*s >= MAX_SAMPLERS || !c->samp[*s].declared)
      return err(c, W64DXBC_ERROR_FORMAT, "s%u not declared", *s);
   c->info->samplers_used |= 1u << *s;
   return true;
}

/* Result of a texture instruction: as many components as dest_size (1 for shadow), widened to vec4 (replicated for
 * one component), then the resource operand's swizzle, then the destination mask. */
static void
store_tex_result(struct ctx *c, const struct w64dxbc_instr *in, const struct w64dxbc_operand *res_op, nir_def *v,
                 bool is_float)
{
   nir_builder *b = &c->b;
   if (v->num_components == 1)
      v = rep4(b, v);
   else if (v->num_components < 4)
      v = nir_pad_vector_imm_int(b, v, 0, 4);
   unsigned swz[4];
   for (unsigned i = 0; i < 4; ++i)
      swz[i] = res_op->num_components == 4 ? res_op->swizzle[i] : i;
   store_dst(c, in, &in->op[0], nir_swizzle(b, v, swz, 4), is_float);
}

static void
emit_sample(struct ctx *c, const struct w64dxbc_instr *in)
{
   nir_builder *b = &c->b;
   const unsigned op = in->opcode;
   unsigned n = op == W64DXBC_OP_SAMPLE ? 4 : op == W64DXBC_OP_SAMPLE_D ? 6 : 5;
   unsigned t, s;
   enum glsl_sampler_dim sd;
   bool array;
   unsigned coords;

   if (!need_operands(c, in, n) || !resource_operand(c, &in->op[2], &t) || !sampler_operand(c, &in->op[3], &s))
      return;
   dim_info(c->res[t].dim, &sd, &array, &coords);
   if (sd == GLSL_SAMPLER_DIM_BUF || sd == GLSL_SAMPLER_DIM_MS) {
      err(c, W64DXBC_ERROR_FORMAT, "%s on a buffer or multisampled texture", w64dxbc_opcode_name(op));
      return;
   }
   const bool implicit = op == W64DXBC_OP_SAMPLE || op == W64DXBC_OP_SAMPLE_B || op == W64DXBC_OP_SAMPLE_C;
   if (implicit && c->stage != MESA_SHADER_FRAGMENT) {
      err(c, W64DXBC_ERROR_FORMAT, "%s (implicit level of detail) outside a pixel shader", w64dxbc_opcode_name(op));
      return;
   }
   const bool shadow = op == W64DXBC_OP_SAMPLE_C || op == W64DXBC_OP_SAMPLE_C_LZ;
   if (c->res[t].type != nir_type_float32) {
      err(c, W64DXBC_ERROR_FORMAT, "%s on an integer texture", w64dxbc_opcode_name(op));
      return;
   }
   const unsigned spatial = coords - array;
   const bool has_offset = (in->texel_offset[0] || in->texel_offset[1] || in->texel_offset[2]) &&
                           sd != GLSL_SAMPLER_DIM_CUBE;

   nir_def *srcs[6];
   nir_tex_src_type types[6];
   unsigned ns = 0;
   srcs[ns] = nir_channels(b, load_src(c, in, &in->op[1], SRC_FLOAT), (1u << coords) - 1);
   types[ns++] = nir_tex_src_coord;
   nir_texop texop = nir_texop_tex;
   switch (op) {
   case W64DXBC_OP_SAMPLE_L:
      texop = nir_texop_txl;
      srcs[ns] = src_scalar(c, in, 4, SRC_FLOAT);
      types[ns++] = nir_tex_src_lod;
      break;
   case W64DXBC_OP_SAMPLE_B:
      texop = nir_texop_txb;
      srcs[ns] = src_scalar(c, in, 4, SRC_FLOAT);
      types[ns++] = nir_tex_src_bias;
      break;
   case W64DXBC_OP_SAMPLE_D:
      texop = nir_texop_txd;
      srcs[ns] = nir_channels(b, load_src(c, in, &in->op[4], SRC_FLOAT), (1u << spatial) - 1);
      types[ns++] = nir_tex_src_ddx;
      srcs[ns] = nir_channels(b, load_src(c, in, &in->op[5], SRC_FLOAT), (1u << spatial) - 1);
      types[ns++] = nir_tex_src_ddy;
      break;
   case W64DXBC_OP_SAMPLE_C:
      srcs[ns] = src_scalar(c, in, 4, SRC_FLOAT);
      types[ns++] = nir_tex_src_comparator;
      break;
   case W64DXBC_OP_SAMPLE_C_LZ:
      texop = nir_texop_txl;
      srcs[ns] = src_scalar(c, in, 4, SRC_FLOAT);
      types[ns++] = nir_tex_src_comparator;
      srcs[ns] = nir_imm_float(b, 0.0f);
      types[ns++] = nir_tex_src_lod;
      break;
   default:
      break;
   }
   if (has_offset) {
      srcs[ns] = nir_channels(b, nir_imm_ivec4(b, in->texel_offset[0], in->texel_offset[1], in->texel_offset[2], 0),
                              (1u << spatial) - 1);
      types[ns++] = nir_tex_src_offset;
   }
   if (c->status != W64DXBC_OK)
      return;

   nir_tex_instr *tex = nir_tex_instr_create(b->shader, ns);
   tex->op = texop;
   tex->sampler_dim = sd;
   tex->is_array = array;
   tex->is_shadow = shadow;
   tex->is_new_style_shadow = shadow;
   tex->coord_components = coords;
   tex->dest_type = nir_type_float32;
   tex->texture_index = t;
   tex->sampler_index = s;
   for (unsigned i = 0; i < ns; ++i)
      tex->src[i] = nir_tex_src_for_ssa(types[i], srcs[i]);
   nir_def_init(&tex->instr, &tex->def, nir_tex_instr_dest_size(tex), 32);
   nir_builder_instr_insert(b, &tex->instr);
   if (implicit)
      c->info->uses_derivatives = true;
   store_tex_result(c, in, &in->op[2], &tex->def, true);
}

/* LD / LD_MS: integer address; out-of-range addresses are the hardware's business (D3D returns 0). */
static void
emit_ld(struct ctx *c, const struct w64dxbc_instr *in)
{
   nir_builder *b = &c->b;
   const bool ms = in->opcode == W64DXBC_OP_LD_MS;
   unsigned t;
   enum glsl_sampler_dim sd;
   bool array;
   unsigned coords;

   if (!need_operands(c, in, ms ? 4 : 3) || !resource_operand(c, &in->op[2], &t))
      return;
   dim_info(c->res[t].dim, &sd, &array, &coords);
   if (ms != (sd == GLSL_SAMPLER_DIM_MS)) {
      err(c, W64DXBC_ERROR_FORMAT, "%s on resource dimension %u", w64dxbc_opcode_name(in->opcode), c->res[t].dim);
      return;
   }
   const unsigned spatial = coords - array;
   nir_def *addr = load_src(c, in, &in->op[1], SRC_INT);
   nir_def *srcs[4];
   nir_tex_src_type types[4];
   unsigned ns = 0;
   srcs[ns] = nir_channels(b, addr, (1u << coords) - 1);
   types[ns++] = nir_tex_src_coord;
   if (sd != GLSL_SAMPLER_DIM_BUF && !ms) {
      srcs[ns] = nir_channel(b, addr, 3);
      types[ns++] = nir_tex_src_lod;
   }
   if (ms) {
      srcs[ns] = src_scalar(c, in, 3, SRC_INT);
      types[ns++] = nir_tex_src_ms_index;
   }
   if ((in->texel_offset[0] || in->texel_offset[1] || in->texel_offset[2]) && sd != GLSL_SAMPLER_DIM_BUF) {
      srcs[ns] = nir_channels(b, nir_imm_ivec4(b, in->texel_offset[0], in->texel_offset[1], in->texel_offset[2], 0),
                              (1u << spatial) - 1);
      types[ns++] = nir_tex_src_offset;
   }
   if (c->status != W64DXBC_OK)
      return;

   nir_tex_instr *tex = nir_tex_instr_create(b->shader, ns);
   tex->op = ms ? nir_texop_txf_ms : nir_texop_txf;
   tex->sampler_dim = sd;
   tex->is_array = array;
   tex->coord_components = coords;
   tex->dest_type = c->res[t].type;
   tex->texture_index = t;
   tex->sampler_index = 0;
   for (unsigned i = 0; i < ns; ++i)
      tex->src[i] = nir_tex_src_for_ssa(types[i], srcs[i]);
   nir_def_init(&tex->instr, &tex->def, nir_tex_instr_dest_size(tex), 32);
   nir_builder_instr_insert(b, &tex->instr);
   store_tex_result(c, in, &in->op[2], &tex->def, c->res[t].type == nir_type_float32);
}

/* RESINFO dest, mip, t#: (width, height, depth or array size, mip count), 0 for an out-of-range mip; the return type
 * (bits 11-12) is float, 1/size (float, xyz only) or uint. */
static void
emit_resinfo(struct ctx *c, const struct w64dxbc_instr *in)
{
   nir_builder *b = &c->b;
   unsigned t;
   enum glsl_sampler_dim sd;
   bool array;
   unsigned coords;

   if (!need_operands(c, in, 3) || !resource_operand(c, &in->op[2], &t))
      return;
   const unsigned rtype = (in->token >> 11) & 3;
   dim_info(c->res[t].dim, &sd, &array, &coords);
   if (sd == GLSL_SAMPLER_DIM_BUF || rtype == 3) {
      err(c, W64DXBC_ERROR_UNSUPPORTED, "RESINFO on a buffer or with return type %u", rtype);
      return;
   }
   nir_def *mip = src_scalar(c, in, 1, SRC_UINT);

   nir_tex_instr *lv = nir_tex_instr_create(b->shader, 0);
   lv->op = nir_texop_query_levels;
   lv->sampler_dim = sd;
   lv->is_array = array;
   lv->dest_type = nir_type_int32;
   lv->texture_index = t;
   nir_def_init(&lv->instr, &lv->def, 1, 32);
   nir_builder_instr_insert(b, &lv->instr);

   nir_tex_instr *sz = nir_tex_instr_create(b->shader, sd == GLSL_SAMPLER_DIM_MS ? 0 : 1);
   sz->op = nir_texop_txs;
   sz->sampler_dim = sd;
   sz->is_array = array;
   sz->dest_type = nir_type_int32;
   sz->texture_index = t;
   if (sd != GLSL_SAMPLER_DIM_MS)
      sz->src[0] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_umin(b, mip, nir_iadd_imm(b, &lv->def, -1)));
   nir_def_init(&sz->instr, &sz->def, nir_tex_instr_dest_size(sz), 32);
   nir_builder_instr_insert(b, &sz->instr);

   /* txs gives the dimensions D3D returns, in order (w, h or array size, depth or array size); the rest are 0 */
   nir_def *size = nir_pad_vector_imm_int(b, &sz->def, 0, 3);
   nir_def *ok = nir_ult(b, mip, &lv->def);
   size = nir_bcsel(b, ok, size, nir_imm_zero(b, 3, 32));
   nir_def *v;
   if (rtype == 2) {
      v = nir_vec4(b, nir_channel(b, size, 0), nir_channel(b, size, 1), nir_channel(b, size, 2), &lv->def);
   } else {
      nir_def *f = nir_u2f32(b, size);
      if (rtype == 1) /* 1/size, 0 where the size is 0 (an unused dimension or an out-of-range mip) */
         f = nir_bcsel(b, nir_ieq_imm(b, size, 0), nir_imm_zero(b, 3, 32), nir_frcp(b, f));
      v = nir_vec4(b, nir_channel(b, f, 0), nir_channel(b, f, 1), nir_channel(b, f, 2), nir_u2f32(b, &lv->def));
   }
   store_tex_result(c, in, &in->op[2], v, rtype != 2);
}

/* -- ALU --------------------------------------------------------------------------------------------------------- */

/* FTOI: NaN -> 0, out of range -> INT_MIN/INT_MAX (D3D10). */
static nir_def *
ftoi(nir_builder *b, nir_def *x)
{
   nir_def *r = nir_f2i32(b, nir_fmax(b, x, nir_imm_float(b, -2147483648.0f)));
   r = nir_bcsel(b, nir_fge_imm(b, x, 2147483648.0f), nir_imm_int(b, INT32_MAX), r);
   return nir_bcsel(b, nir_fneu(b, x, x), nir_imm_int(b, 0), r);
}

/* FTOU: NaN and negatives -> 0, >= 2^32 -> UINT_MAX. */
static nir_def *
ftou(nir_builder *b, nir_def *x)
{
   nir_def *r = nir_f2u32(b, nir_fmax(b, x, nir_imm_float(b, 0.0f)));
   r = nir_bcsel(b, nir_fge_imm(b, x, 4294967296.0f), nir_imm_int(b, -1), r);
   return nir_bcsel(b, nir_fge_imm(b, x, 0.0f), r, nir_imm_int(b, 0)); /* NaN fails the test too */
}

/* UBFE/IBFE: width = src0 & 31, offset = src1 & 31; width 0 -> 0; width + offset >= 32 -> plain shift. */
static nir_def *
bfe(nir_builder *b, nir_def *width, nir_def *offset, nir_def *value, bool is_signed)
{
   width = nir_iand_imm(b, width, 31);
   offset = nir_iand_imm(b, offset, 31);
   nir_def *shifted = is_signed ? nir_ishr(b, value, offset) : nir_ushr(b, value, offset);
   nir_def *left = nir_ishl(b, value, nir_isub(b, nir_isub_imm(b, 32, width), offset));
   nir_def *ext = is_signed ? nir_ishr(b, left, nir_isub_imm(b, 32, width)) : nir_ushr(b, left, nir_isub_imm(b, 32, width));
   nir_def *r = nir_bcsel(b, nir_ult_imm(b, nir_iadd(b, width, offset), 32), ext, shifted);
   return nir_bcsel(b, nir_ieq_imm(b, width, 0), nir_imm_zero(b, value->num_components, 32), r);
}

static void
emit_alu(struct ctx *c, const struct w64dxbc_instr *in)
{
   nir_builder *b = &c->b;
   const struct w64dxbc_operand *d = &in->op[0];
   nir_def *x, *y, *z, *r;

#define F(i) load_src(c, in, &in->op[i], SRC_FLOAT)
#define I(i) load_src(c, in, &in->op[i], SRC_INT)
#define U(i) load_src(c, in, &in->op[i], SRC_UINT)
#define N(n)                                                                                                         \
   do {                                                                                                              \
      if (!need_operands(c, in, n))                                                                                  \
         return;                                                                                                     \
   } while (0)

   switch (in->opcode) {
   /* float */
   case W64DXBC_OP_MOV:
      N(2);
      store_dst(c, in, d, F(1), true);
      break;
   case W64DXBC_OP_MOVC:
      N(4);
      x = nir_ine_imm(b, U(1), 0);
      store_dst(c, in, d, nir_bcsel(b, x, F(2), F(3)), true);
      break;
   case W64DXBC_OP_SWAPC:
      N(5);
      x = nir_ine_imm(b, U(2), 0);
      y = F(3);
      z = F(4);
      store_dst(c, in, &in->op[0], nir_bcsel(b, x, z, y), true);
      store_dst(c, in, &in->op[1], nir_bcsel(b, x, y, z), true);
      break;
   case W64DXBC_OP_ADD:
      N(3);
      store_dst(c, in, d, nir_fadd(b, F(1), F(2)), true);
      break;
   case W64DXBC_OP_MUL:
      N(3);
      store_dst(c, in, d, nir_fmul(b, F(1), F(2)), true);
      break;
   case W64DXBC_OP_MAD:
      N(4);
      store_dst(c, in, d, nir_ffma(b, F(1), F(2), F(3)), true);
      break;
   case W64DXBC_OP_DIV:
      N(3);
      store_dst(c, in, d, nir_fdiv(b, F(1), F(2)), true);
      break;
   case W64DXBC_OP_MIN:
      N(3);
      store_dst(c, in, d, nir_fmin(b, F(1), F(2)), true);
      break;
   case W64DXBC_OP_MAX:
      N(3);
      store_dst(c, in, d, nir_fmax(b, F(1), F(2)), true);
      break;
   case W64DXBC_OP_DP2:
   case W64DXBC_OP_DP3:
   case W64DXBC_OP_DP4: {
      N(3);
      const unsigned n = in->opcode - W64DXBC_OP_DP2 + 2;
      x = nir_trim_vector(b, F(1), n);
      y = nir_trim_vector(b, F(2), n);
      r = n == 2 ? nir_fdot2(b, x, y) : n == 3 ? nir_fdot3(b, x, y) : nir_fdot4(b, x, y);
      store_dst(c, in, d, rep4(b, r), true);
      break;
   }
   case W64DXBC_OP_FRC:
      N(2);
      store_dst(c, in, d, nir_ffract(b, F(1)), true);
      break;
   case W64DXBC_OP_RSQ:
      N(2);
      store_dst(c, in, d, nir_frsq(b, F(1)), true);
      break;
   case W64DXBC_OP_RCP:
      N(2);
      store_dst(c, in, d, nir_frcp(b, F(1)), true);
      break;
   case W64DXBC_OP_SQRT:
      N(2);
      store_dst(c, in, d, nir_fsqrt(b, F(1)), true);
      break;
   case W64DXBC_OP_LOG:
      N(2);
      store_dst(c, in, d, nir_flog2(b, F(1)), true);
      break;
   case W64DXBC_OP_EXP:
      N(2);
      store_dst(c, in, d, nir_fexp2(b, F(1)), true);
      break;
   case W64DXBC_OP_ROUND_NE:
      N(2);
      store_dst(c, in, d, nir_fround_even(b, F(1)), true);
      break;
   case W64DXBC_OP_ROUND_NI:
      N(2);
      store_dst(c, in, d, nir_ffloor(b, F(1)), true);
      break;
   case W64DXBC_OP_ROUND_PI:
      N(2);
      store_dst(c, in, d, nir_fceil(b, F(1)), true);
      break;
   case W64DXBC_OP_ROUND_Z:
      N(2);
      store_dst(c, in, d, nir_ftrunc(b, F(1)), true);
      break;
   case W64DXBC_OP_SINCOS:
      N(3);
      x = F(2);
      store_dst(c, in, &in->op[0], nir_fsin(b, x), true);
      store_dst(c, in, &in->op[1], nir_fcos(b, x), true);
      break;
   case W64DXBC_OP_EQ:
      N(3);
      store_dst(c, in, d, d3d_bool(b, nir_feq(b, F(1), F(2))), false);
      break;
   case W64DXBC_OP_NE:
      N(3);
      store_dst(c, in, d, d3d_bool(b, nir_fneu(b, F(1), F(2))), false);
      break;
   case W64DXBC_OP_LT:
      N(3);
      store_dst(c, in, d, d3d_bool(b, nir_flt(b, F(1), F(2))), false);
      break;
   case W64DXBC_OP_GE:
      N(3);
      store_dst(c, in, d, d3d_bool(b, nir_fge(b, F(1), F(2))), false);
      break;
   case W64DXBC_OP_FTOI:
      N(2);
      store_dst(c, in, d, ftoi(b, F(1)), false);
      break;
   case W64DXBC_OP_FTOU:
      N(2);
      store_dst(c, in, d, ftou(b, F(1)), false);
      break;
   case W64DXBC_OP_ITOF:
      N(2);
      store_dst(c, in, d, nir_i2f32(b, I(1)), true);
      break;
   case W64DXBC_OP_UTOF:
      N(2);
      store_dst(c, in, d, nir_u2f32(b, U(1)), true);
      break;
   case W64DXBC_OP_DERIV_RTX:
   case W64DXBC_OP_DERIV_RTY:
   case W64DXBC_OP_DERIV_RTX_COARSE:
   case W64DXBC_OP_DERIV_RTY_COARSE:
   case W64DXBC_OP_DERIV_RTX_FINE:
   case W64DXBC_OP_DERIV_RTY_FINE:
      N(2);
      if (c->stage != MESA_SHADER_FRAGMENT) {
         err(c, W64DXBC_ERROR_FORMAT, "derivative outside a pixel shader");
         return;
      }
      x = F(1);
      switch (in->opcode) {
      case W64DXBC_OP_DERIV_RTX: r = nir_ddx(b, x); break;
      case W64DXBC_OP_DERIV_RTY: r = nir_ddy(b, x); break;
      case W64DXBC_OP_DERIV_RTX_COARSE: r = nir_ddx_coarse(b, x); break;
      case W64DXBC_OP_DERIV_RTY_COARSE: r = nir_ddy_coarse(b, x); break;
      case W64DXBC_OP_DERIV_RTX_FINE: r = nir_ddx_fine(b, x); break;
      default: r = nir_ddy_fine(b, x); break;
      }
      c->info->uses_derivatives = true;
      store_dst(c, in, d, r, true);
      break;

   /* integer */
   case W64DXBC_OP_IADD:
      N(3);
      store_dst(c, in, d, nir_iadd(b, I(1), I(2)), false);
      break;
   case W64DXBC_OP_INEG:
      N(2);
      store_dst(c, in, d, nir_ineg(b, I(1)), false);
      break;
   case W64DXBC_OP_IMAD:
   case W64DXBC_OP_UMAD:
      N(4);
      store_dst(c, in, d, nir_iadd(b, nir_imul(b, I(1), I(2)), I(3)), false);
      break;
   case W64DXBC_OP_IMUL:
   case W64DXBC_OP_UMUL:
      N(4);
      x = I(2);
      y = I(3);
      store_dst(c, in, &in->op[0], in->opcode == W64DXBC_OP_IMUL ? nir_imul_high(b, x, y) : nir_umul_high(b, x, y),
                false);
      store_dst(c, in, &in->op[1], nir_imul(b, x, y), false);
      break;
   case W64DXBC_OP_UDIV:
      N(4);
      x = U(2);
      y = U(3);
      z = nir_ieq_imm(b, y, 0);
      store_dst(c, in, &in->op[0], nir_bcsel(b, z, nir_imm_ivec4(b, -1, -1, -1, -1), nir_udiv(b, x, y)), false);
      store_dst(c, in, &in->op[1], nir_bcsel(b, z, nir_imm_ivec4(b, -1, -1, -1, -1), nir_umod(b, x, y)), false);
      break;
   case W64DXBC_OP_IMAX:
      N(3);
      store_dst(c, in, d, nir_imax(b, I(1), I(2)), false);
      break;
   case W64DXBC_OP_IMIN:
      N(3);
      store_dst(c, in, d, nir_imin(b, I(1), I(2)), false);
      break;
   case W64DXBC_OP_UMAX:
      N(3);
      store_dst(c, in, d, nir_umax(b, U(1), U(2)), false);
      break;
   case W64DXBC_OP_UMIN:
      N(3);
      store_dst(c, in, d, nir_umin(b, U(1), U(2)), false);
      break;
   case W64DXBC_OP_IEQ:
      N(3);
      store_dst(c, in, d, d3d_bool(b, nir_ieq(b, I(1), I(2))), false);
      break;
   case W64DXBC_OP_INE:
      N(3);
      store_dst(c, in, d, d3d_bool(b, nir_ine(b, I(1), I(2))), false);
      break;
   case W64DXBC_OP_ILT:
      N(3);
      store_dst(c, in, d, d3d_bool(b, nir_ilt(b, I(1), I(2))), false);
      break;
   case W64DXBC_OP_IGE:
      N(3);
      store_dst(c, in, d, d3d_bool(b, nir_ige(b, I(1), I(2))), false);
      break;
   case W64DXBC_OP_ULT:
      N(3);
      store_dst(c, in, d, d3d_bool(b, nir_ult(b, U(1), U(2))), false);
      break;
   case W64DXBC_OP_UGE:
      N(3);
      store_dst(c, in, d, d3d_bool(b, nir_uge(b, U(1), U(2))), false);
      break;
   case W64DXBC_OP_AND:
      N(3);
      store_dst(c, in, d, nir_iand(b, U(1), U(2)), false);
      break;
   case W64DXBC_OP_OR:
      N(3);
      store_dst(c, in, d, nir_ior(b, U(1), U(2)), false);
      break;
   case W64DXBC_OP_XOR:
      N(3);
      store_dst(c, in, d, nir_ixor(b, U(1), U(2)), false);
      break;
   case W64DXBC_OP_NOT:
      N(2);
      store_dst(c, in, d, nir_inot(b, U(1)), false);
      break;
   case W64DXBC_OP_ISHL: /* the shift count's low 5 bits, as NIR's shifts */
      N(3);
      store_dst(c, in, d, nir_ishl(b, I(1), U(2)), false);
      break;
   case W64DXBC_OP_ISHR:
      N(3);
      store_dst(c, in, d, nir_ishr(b, I(1), U(2)), false);
      break;
   case W64DXBC_OP_USHR:
      N(3);
      store_dst(c, in, d, nir_ushr(b, U(1), U(2)), false);
      break;
   case W64DXBC_OP_COUNTBITS:
      N(2);
      store_dst(c, in, d, nir_bit_count(b, U(1)), false);
      break;
   case W64DXBC_OP_FIRSTBIT_LO: /* -1 for 0 */
      N(2);
      store_dst(c, in, d, nir_find_lsb(b, U(1)), false);
      break;
   case W64DXBC_OP_FIRSTBIT_HI: /* counted from the MSB; -1 for 0 */
      N(2);
      r = nir_ufind_msb(b, U(1));
      store_dst(c, in, d, nir_bcsel(b, nir_ilt_imm(b, r, 0), r, nir_isub_imm(b, 31, r)), false);
      break;
   case W64DXBC_OP_FIRSTBIT_SHI: /* first bit differing from the sign, from the MSB; -1 for 0 and -1 */
      N(2);
      r = nir_ifind_msb(b, I(1));
      store_dst(c, in, d, nir_bcsel(b, nir_ilt_imm(b, r, 0), r, nir_isub_imm(b, 31, r)), false);
      break;
   case W64DXBC_OP_UBFE:
   case W64DXBC_OP_IBFE:
      N(4);
      store_dst(c, in, d, bfe(b, U(1), U(2), U(3), in->opcode == W64DXBC_OP_IBFE), false);
      break;
   case W64DXBC_OP_BFI: {
      N(5);
      x = nir_iand_imm(b, U(1), 31); /* width */
      y = nir_iand_imm(b, U(2), 31); /* offset */
      nir_def *ones = nir_bcsel(b, nir_ieq_imm(b, x, 0), nir_imm_zero(b, 4, 32),
                                nir_ushr(b, nir_imm_ivec4(b, -1, -1, -1, -1), nir_isub_imm(b, 32, x)));
      nir_def *mask = nir_ishl(b, ones, y);
      r = nir_ior(b, nir_iand(b, nir_ishl(b, U(3), y), mask), nir_iand(b, U(4), nir_inot(b, mask)));
      store_dst(c, in, d, r, false);
      break;
   }
   case W64DXBC_OP_BFREV:
      N(2);
      store_dst(c, in, d, nir_bitfield_reverse(b, U(1)), false);
      break;
   default:
      err(c, W64DXBC_ERROR_UNSUPPORTED, "opcode %s", w64dxbc_opcode_name(in->opcode));
      break;
   }
#undef F
#undef I
#undef U
#undef N
}

static void
emit(struct ctx *c, const struct w64dxbc_instr *in)
{
   nir_builder *b = &c->b;

   switch (in->opcode) {
   case W64DXBC_OP_NOP:
      return;
   case W64DXBC_OP_IF:
      if (!need_operands(c, in, 1))
         return;
      c->cf[c->cf_depth] = (struct cf_entry){.nif = nir_push_if(b, test(c, in, 0))};
      c->cf_depth++;
      return;
   case W64DXBC_OP_ELSE:
      nir_push_else(b, c->cf[c->cf_depth - 1].nif);
      return;
   case W64DXBC_OP_ENDIF:
      nir_pop_if(b, c->cf[--c->cf_depth].nif);
      return;
   case W64DXBC_OP_LOOP:
      c->cf[c->cf_depth] = (struct cf_entry){.is_loop = true, .loop = nir_push_loop(b)};
      c->cf_depth++;
      c->loop_depth++;
      return;
   case W64DXBC_OP_ENDLOOP: {
      struct cf_entry e = c->cf[--c->cf_depth];
      nir_pop_loop(b, e.loop);
      c->loop_depth--;
      if (e.has_return) /* a RET inside: leave the next loop out too */
         jump_if(c, nir_load_var(b, c->returned), nir_jump_break);
      return;
   }
   case W64DXBC_OP_BREAK:
      jump_if(c, NULL, nir_jump_break);
      return;
   case W64DXBC_OP_CONTINUE:
      jump_if(c, NULL, nir_jump_continue);
      return;
   case W64DXBC_OP_BREAKC:
      if (need_operands(c, in, 1))
         jump_if(c, test(c, in, 0), nir_jump_break);
      return;
   case W64DXBC_OP_CONTINUEC:
      if (need_operands(c, in, 1))
         jump_if(c, test(c, in, 0), nir_jump_continue);
      return;
   case W64DXBC_OP_RET:
      emit_return(c, NULL);
      return;
   case W64DXBC_OP_RETC:
      if (need_operands(c, in, 1))
         emit_return(c, test(c, in, 0));
      return;
   case W64DXBC_OP_DISCARD:
      if (!need_operands(c, in, 1))
         return;
      if (c->stage != MESA_SHADER_FRAGMENT) {
         err(c, W64DXBC_ERROR_FORMAT, "DISCARD outside a pixel shader");
         return;
      }
      nir_demote_if(b, test(c, in, 0));
      c->info->uses_discard = true;
      b->shader->info.fs.uses_discard = true;
      return;
   case W64DXBC_OP_SAMPLE:
   case W64DXBC_OP_SAMPLE_L:
   case W64DXBC_OP_SAMPLE_B:
   case W64DXBC_OP_SAMPLE_D:
   case W64DXBC_OP_SAMPLE_C:
   case W64DXBC_OP_SAMPLE_C_LZ:
      emit_sample(c, in);
      return;
   case W64DXBC_OP_LD:
   case W64DXBC_OP_LD_MS:
      emit_ld(c, in);
      return;
   case W64DXBC_OP_RESINFO:
      emit_resinfo(c, in);
      return;
   default:
      emit_alu(c, in);
      return;
   }
}

/* -- I/O --------------------------------------------------------------------------------------------------------- */

static const struct w64dxbc_signature_element *
find_element(const struct w64dxbc_signature *sig, bool present, uint32_t reg, uint8_t mask, unsigned *start)
{
   if (!present)
      return NULL;
   for (unsigned i = *start; i < sig->count; ++i) {
      if (sig->elements[i].reg == reg && (sig->elements[i].mask & mask)) {
         *start = i + 1;
         return &sig->elements[i];
      }
   }
   return NULL;
}

static void
write_components(struct ctx *c, nir_variable *reg, nir_def *v, unsigned first, unsigned mask)
{
   /* v holds components first.. of the register */
   nir_def *comps[4];
   nir_def *undef = nir_undef(&c->b, 1, 32);
   for (unsigned i = 0; i < 4; ++i)
      comps[i] = i >= first && i - first < v->num_components ? nir_channel(&c->b, v, i - first) : undef;
   nir_store_var(&c->b, reg, nir_vec(&c->b, comps, 4), mask);
}

static void
mask_range(uint8_t mask, unsigned *first, unsigned *count)
{
   unsigned f = 0, l = 0;
   while (f < 4 && !(mask & (1u << f)))
      ++f;
   for (unsigned i = 0; i < 4; ++i)
      if (mask & (1u << i))
         l = i;
   *first = f < 4 ? f : 0;
   *count = f < 4 ? l - f + 1 : 1;
}

/* A PS input element (or a library function's register) as a varying. */
static nir_variable *
ps_varying(struct ctx *c, const char *name, uint32_t index, uint8_t mask, uint32_t component_type, uint32_t interp,
           unsigned *first)
{
   int slot = varying_slot(c, name, index);
   if (slot < 0)
      return NULL;
   unsigned count;
   mask_range(mask, first, &count);
   const nir_alu_type t = component_alu_type(component_type);
   nir_variable *var = nir_variable_create(c->b.shader, nir_var_shader_in, vector_type(t, count), name);
   var->data.location = VARYING_SLOT_VAR0 + slot;
   switch (interp) {
   case 1: /* constant */
      var->data.interpolation = INTERP_MODE_FLAT;
      break;
   case 4: /* linear noperspective */
   case 5: /* + centroid */
   case 7: /* + sample */
      var->data.interpolation = INTERP_MODE_NOPERSPECTIVE;
      break;
   default: /* 0 undefined, 2 linear, 3 centroid, 6 sample */
      var->data.interpolation = INTERP_MODE_SMOOTH;
      break;
   }
   var->data.centroid = interp == 3 || interp == 5;
   var->data.sample = interp == 6 || interp == 7;
   if (t != nir_type_float32)
      var->data.interpolation = INTERP_MODE_FLAT; /* integers are never interpolated */
   const uint32_t bit = 1u << slot;
   if (var->data.interpolation == INTERP_MODE_FLAT)
      c->info->flat_varyings |= bit;
   if (var->data.interpolation == INTERP_MODE_NOPERSPECTIVE)
      c->info->noperspective_varyings |= bit;
   if (var->data.centroid)
      c->info->centroid_varyings |= bit;
   if (var->data.sample) {
      c->info->sample_varyings |= bit;
      c->b.shader->info.fs.uses_sample_shading = true;
   }
   c->info->varyings |= BITFIELD64_BIT(var->data.location);
   return var;
}

static void
load_inputs(struct ctx *c)
{
   nir_builder *b = &c->b;

   for (unsigned i = 0; i < c->num_in_dcls && c->status == W64DXBC_OK; ++i) {
      const struct io_dcl *d = &c->in_dcls[i];
      if (d->reg == ~0u) {
         err(c, W64DXBC_ERROR_UNSUPPORTED, "input operand of %s", w64dxbc_opcode_name(d->opcode));
         return;
      }
      if (!c->in[d->reg])
         c->in[d->reg] = nir_local_variable_create(b->impl, glsl_uvec4_type(), NULL);
      nir_variable *reg = c->in[d->reg];
      const unsigned mask = d->mask ? d->mask : 0xf;

      if (d->name != W64DXBC_NAME_UNDEFINED) {
         nir_def *v;
         switch (d->name) {
         case W64DXBC_NAME_POSITION: {
            if (c->stage != MESA_SHADER_FRAGMENT)
               goto unsupported;
            /* D3D: x, y at the pixel centre (the hardware's integer pixel coordinate + 0.5), z the depth, w the
             * clip-space w (load_frag_coord_w is 1/w, as GL's gl_FragCoord.w). */
            nir_def *fc = nir_load_frag_coord(b);
            v = nir_vec4(b, nir_fadd_imm(b, nir_channel(b, fc, 0), 0.5f), nir_fadd_imm(b, nir_channel(b, fc, 1), 0.5f),
                         nir_channel(b, fc, 2), nir_frcp(b, nir_channel(b, fc, 3)));
            c->info->reads_position = true;
            break;
         }
         case W64DXBC_NAME_IS_FRONT_FACE:
            if (c->stage != MESA_SHADER_FRAGMENT)
               goto unsupported;
            v = rep4(b, d3d_bool(b, nir_load_front_face(b, 1)));
            c->info->reads_front_face = true;
            break;
         case W64DXBC_NAME_PRIMITIVE_ID:
            if (c->stage != MESA_SHADER_FRAGMENT)
               goto unsupported;
            v = rep4(b, nir_load_primitive_id(b));
            c->info->reads_primitive_id = true;
            break;
         case W64DXBC_NAME_SAMPLE_INDEX:
            if (c->stage != MESA_SHADER_FRAGMENT)
               goto unsupported;
            v = rep4(b, nir_load_sample_id(b));
            b->shader->info.fs.uses_sample_shading = true;
            c->info->reads_sample_index = true;
            break;
         case W64DXBC_NAME_VERTEX_ID:
            if (c->stage != MESA_SHADER_VERTEX)
               goto unsupported;
            v = rep4(b, nir_isub(b, nir_load_vertex_id(b), nir_load_first_vertex(b)));
            c->info->reads_vertex_id = true;
            break;
         case W64DXBC_NAME_INSTANCE_ID:
            if (c->stage != MESA_SHADER_VERTEX)
               goto unsupported;
            v = rep4(b, nir_isub(b, nir_load_instance_id(b), nir_load_base_instance(b)));
            c->info->reads_instance_id = true;
            break;
         default:
         unsupported:
            err(c, W64DXBC_ERROR_UNSUPPORTED, "input system value %u in a %s shader", d->name,
                c->stage == MESA_SHADER_VERTEX ? "vertex" : "pixel");
            return;
         }
         nir_store_var(b, reg, v, mask);
         continue;
      }

      if (c->stage == MESA_SHADER_VERTEX) {
         if (d->reg >= 16) {
            err(c, W64DXBC_ERROR_UNSUPPORTED, "vertex input v%u (at most 16)", d->reg);
            return;
         }
         unsigned start = 0;
         const struct w64dxbc_signature_element *e = find_element(&c->dx->isgn, c->dx->has_isgn, d->reg, mask, &start);
         nir_variable *var = nir_variable_create(b->shader, nir_var_shader_in,
                                                 vector_type(component_alu_type(e ? e->component_type : 3), 4),
                                                 e ? e->name : "v");
         var->data.location = VERT_ATTRIB_GENERIC0 + d->reg;
         var->data.driver_location = d->reg;
         nir_store_var(b, reg, nir_load_var(b, var), mask);
         c->info->inputs |= 1u << d->reg;
         continue;
      }

      /* pixel shader varyings: one per signature element of this register */
      unsigned start = 0, found = 0;
      const struct w64dxbc_signature_element *e;
      const bool sig = c->dx->has_isgn && !c->library;
      while ((e = find_element(&c->dx->isgn, sig, d->reg, mask, &start))) {
         if (e->system_value != W64DXBC_NAME_UNDEFINED)
            continue;
         unsigned first;
         nir_variable *var = ps_varying(c, e->name, e->semantic_index, e->mask, e->component_type, d->interp, &first);
         if (!var)
            return;
         write_components(c, reg, nir_load_var(b, var), first, mask & e->mask);
         found++;
      }
      if (!found) {
         /* no signature (a library function) or no element for it: the register itself, by number */
         unsigned first;
         nir_variable *var = ps_varying(c, "W64DXBC_REGISTER", d->reg, mask, 3, d->interp ? d->interp : 2, &first);
         if (!var)
            return;
         write_components(c, reg, nir_load_var(b, var), first, mask);
      }
   }
}

static void
declare_outputs(struct ctx *c)
{
   nir_builder *b = &c->b;
   for (unsigned i = 0; i < c->num_out_dcls; ++i) {
      const struct io_dcl *d = &c->out_dcls[i];
      if (d->reg == ~0u) {
         /* oDepth / oMask: their variables were made with the immediate constant buffer */
         if (c->stage != MESA_SHADER_FRAGMENT) {
            err(c, W64DXBC_ERROR_UNSUPPORTED, "oDepth/oMask outside a pixel shader");
            return;
         }
         continue;
      }
      if (!c->out[d->reg]) {
         c->out[d->reg] = nir_local_variable_create(b->impl, glsl_uvec4_type(), NULL);
         nir_store_var(b, c->out[d->reg], nir_imm_zero(b, 4, 32), 0xf);
      }
   }
}

static void
store_outputs(struct ctx *c)
{
   nir_builder *b = &c->b;
   uint32_t done = 0;

   if (c->depth) {
      nir_variable *var = nir_variable_create(b->shader, nir_var_shader_out, glsl_float_type(), "oDepth");
      var->data.location = FRAG_RESULT_DEPTH;
      nir_store_var(b, var, nir_load_var(b, c->depth), 0x1);
      c->info->writes_depth = true;
   }
   if (c->sample_mask) {
      nir_variable *var = nir_variable_create(b->shader, nir_var_shader_out, glsl_uint_type(), "oMask");
      var->data.location = FRAG_RESULT_SAMPLE_MASK;
      nir_store_var(b, var, nir_load_var(b, c->sample_mask), 0x1);
      c->info->writes_sample_mask = true;
   }

   for (unsigned i = 0; i < c->num_out_dcls && c->status == W64DXBC_OK; ++i) {
      const struct io_dcl *d = &c->out_dcls[i];
      if (d->reg == ~0u)
         continue;
      const unsigned mask = d->mask ? d->mask : 0xf;
      nir_def *v = nir_load_var(b, c->out[d->reg]);

      if (c->stage == MESA_SHADER_FRAGMENT) {
         if (done & (1u << d->reg))
            continue;
         done |= 1u << d->reg;
         if (d->reg >= 8) {
            err(c, W64DXBC_ERROR_UNSUPPORTED, "render target o%u", d->reg);
            return;
         }
         unsigned start = 0;
         const struct w64dxbc_signature_element *e =
            find_element(&c->dx->osgn, c->dx->has_osgn && !c->library, d->reg, 0xf, &start);
         if (e && e->system_value != W64DXBC_NAME_TARGET && e->system_value != W64DXBC_NAME_UNDEFINED) {
            err(c, W64DXBC_ERROR_UNSUPPORTED, "pixel shader output o%u with system value %u", d->reg,
                e->system_value);
            return;
         }
         const nir_alu_type t = component_alu_type(e ? e->component_type : 3);
         nir_variable *var = nir_variable_create(b->shader, nir_var_shader_out, vector_type(t, 4), "target");
         var->data.location = FRAG_RESULT_DATA0 + d->reg;
         nir_store_var(b, var, v, 0xf);
         c->info->outputs |= 1u << d->reg;
         continue;
      }

      /* vertex shader */
      if (d->name == W64DXBC_NAME_POSITION) {
         nir_variable *var = nir_variable_create(b->shader, nir_var_shader_out, glsl_vec4_type(), "SV_Position");
         var->data.location = VARYING_SLOT_POS;
         nir_store_var(b, var, v, 0xf);
         c->info->varyings |= VARYING_BIT_POS;
         continue;
      }
      if (d->name != W64DXBC_NAME_UNDEFINED) {
         err(c, W64DXBC_ERROR_UNSUPPORTED, "vertex shader output system value %u", d->name);
         return;
      }
      unsigned start = 0, found = 0;
      const struct w64dxbc_signature_element *e;
      while ((e = find_element(&c->dx->osgn, c->dx->has_osgn, d->reg, mask, &start))) {
         if (e->system_value == W64DXBC_NAME_POSITION) {
            /* SV_Position declared with plain DCL_OUTPUT: same as the SIV form */
            nir_variable *var = nir_variable_create(b->shader, nir_var_shader_out, glsl_vec4_type(), "SV_Position");
            var->data.location = VARYING_SLOT_POS;
            nir_store_var(b, var, v, 0xf);
            c->info->varyings |= VARYING_BIT_POS;
            found++;
            continue;
         }
         if (e->system_value != W64DXBC_NAME_UNDEFINED) {
            err(c, W64DXBC_ERROR_UNSUPPORTED, "vertex shader output %s (system value %u)", e->name, e->system_value);
            return;
         }
         int slot = varying_slot(c, e->name, e->semantic_index);
         if (slot < 0)
            return;
         unsigned first, count;
         mask_range(e->mask, &first, &count);
         nir_variable *var = nir_variable_create(b->shader, nir_var_shader_out,
                                                 vector_type(component_alu_type(e->component_type), count), e->name);
         var->data.location = VARYING_SLOT_VAR0 + slot;
         unsigned swz[4] = {first, first + 1, first + 2, first + 3};
         nir_store_var(b, var, nir_swizzle(b, v, swz, count), (1u << count) - 1);
         c->info->varyings |= BITFIELD64_BIT(var->data.location);
         found++;
      }
      if (!found) {
         int slot = varying_slot(c, "W64DXBC_REGISTER", d->reg);
         if (slot < 0)
            return;
         nir_variable *var = nir_variable_create(b->shader, nir_var_shader_out, glsl_vec4_type(), "o");
         var->data.location = VARYING_SLOT_VAR0 + slot;
         nir_store_var(b, var, v, 0xf);
         c->info->varyings |= BITFIELD64_BIT(var->data.location);
      }
   }
}

/* -- entry point ------------------------------------------------------------------------------------------------- */

int
w64dxbc_to_nir(const void *blob, size_t size, const struct w64dxbc_nir_options *options, struct nir_shader **nir_out,
               struct w64dxbc_nir_info *info, char *error, size_t error_size)
{
   struct w64dxbc_container *dx = calloc(1, sizeof(*dx));
   struct ctx *c = calloc(1, sizeof(*c));
   struct w64dxbc_instr *in = malloc(sizeof(*in));
   int ret;

   *nir_out = NULL;
   memset(info, 0, sizeof(*info));
   if (error && error_size)
      error[0] = 0;
   if (!dx || !c || !in) {
      ret = fail(error, error_size, W64DXBC_ERROR_INTERNAL, "out of memory");
      goto out;
   }
   if ((ret = w64dxbc_parse(blob, size, dx, error, error_size)))
      goto out;

   c->dx = dx;
   c->opt = options;
   c->info = info;
   c->error = error;
   c->error_size = error_size;
   if (dx->is_library_container && !dx->code) {
      ret = fail(error, error_size, W64DXBC_ERROR_UNSUPPORTED, "a function library container (LIBH/LIBF), not a shader");
      goto out;
   }
   if (dx->major < 4 || dx->major > 5) {
      ret = fail(error, error_size, W64DXBC_ERROR_UNSUPPORTED, "shader model %u.%u", dx->major, dx->minor);
      goto out;
   }
   switch (dx->program_type) {
   case W64DXBC_VERTEX:
      c->stage = MESA_SHADER_VERTEX;
      break;
   case W64DXBC_PIXEL:
      c->stage = MESA_SHADER_FRAGMENT;
      break;
   case W64DXBC_LIBRARY:
      if (options && (options->flags & W64DXBC_LIBRARY_AS_PS)) {
         c->stage = MESA_SHADER_FRAGMENT;
         c->library = true;
         break;
      }
      ret = fail(error, error_size, W64DXBC_ERROR_UNSUPPORTED, "a library function (lib_%u_%u), not a shader",
                 dx->major, dx->minor);
      goto out;
   default:
      ret = fail(error, error_size, W64DXBC_ERROR_UNSUPPORTED, "program type %u (only vertex and pixel shaders)",
                 dx->program_type);
      goto out;
   }
   info->program_type = c->stage == MESA_SHADER_VERTEX ? W64DXBC_VERTEX : W64DXBC_PIXEL;
   if (!options || !options->nir_options) {
      ret = fail(error, error_size, W64DXBC_ERROR_INTERNAL, "no NIR options");
      goto out;
   }

   if (!scan(c)) {
      ret = c->status;
      goto out;
   }

   /* the shader */
   c->b = nir_builder_init_simple_shader(c->stage, options->nir_options, "w64dxbc_%s",
                                         c->stage == MESA_SHADER_VERTEX ? "vs" : "ps");
   nir_builder *b = &c->b;
   nir_shader *s = b->shader;
   s->info.float_controls_execution_mode = FLOAT_CONTROLS_DENORM_FLUSH_TO_ZERO_FP32;
   if (c->stage == MESA_SHADER_FRAGMENT) {
      s->info.fs.origin_upper_left = true;
      s->info.fs.early_fragment_tests = info->early_depth_stencil;
   }
   if (c->num_temps) {
      c->temps = calloc(c->num_temps, sizeof(*c->temps));
      if (!c->temps) {
         err(c, W64DXBC_ERROR_INTERNAL, "out of memory");
         goto done;
      }
   }
   init_map(c);

   /* the immediate constant buffer, oDepth/oMask */
   {
      uint32_t pos = 2;
      while (pos < dx->num_tokens && c->status == W64DXBC_OK) {
         if ((ret = w64dxbc_decode(dx, &pos, in, error, error_size))) {
            c->status = ret;
            break;
         }
         if (in->opcode == W64DXBC_OP_CUSTOMDATA && (in->token >> 11) == 3 && !c->icb) {
            c->icb = nir_local_variable_create(b->impl, glsl_array_type(glsl_uvec4_type(), c->icb_size, 0), "icb");
            for (unsigned e = 0; e < c->icb_size; ++e) {
               const uint8_t *p = in->extra + 16 * e;
               nir_store_deref(b, nir_build_deref_array_imm(b, nir_build_deref_var(b, c->icb), e),
                               nir_imm_ivec4(b, (int)rd32(p), (int)rd32(p + 4), (int)rd32(p + 8), (int)rd32(p + 12)),
                               0xf);
            }
         } else if (in->opcode == W64DXBC_OP_DCL_OUTPUT && in->op[0].type == W64DXBC_OPERAND_OUTPUT_DEPTH &&
                    !c->depth) {
            c->depth = nir_local_variable_create(b->impl, glsl_float_type(), "depth");
            nir_store_var(b, c->depth, nir_imm_float(b, 0.0f), 0x1);
         } else if (in->opcode == W64DXBC_OP_DCL_OUTPUT &&
                    in->op[0].type == W64DXBC_OPERAND_OUTPUT_COVERAGE_MASK && !c->sample_mask) {
            c->sample_mask = nir_local_variable_create(b->impl, glsl_uint_type(), "mask");
            nir_store_var(b, c->sample_mask, nir_imm_int(b, -1), 0x1);
         } else if (in->opcode == W64DXBC_OP_DCL_OUTPUT && in->op[0].type >= 38 && in->op[0].type <= 39) {
            err(c, W64DXBC_ERROR_UNSUPPORTED, "conservative depth output");
         }
      }
   }

   load_inputs(c);
   declare_outputs(c);
   if (c->status != W64DXBC_OK)
      goto done;

   nir_loop *wrapper = NULL;
   if (c->need_wrapper) {
      c->returned = nir_local_variable_create(b->impl, glsl_bool_type(), "returned");
      nir_store_var(b, c->returned, nir_imm_false(b), 0x1);
      wrapper = nir_push_loop(b);
   }

   uint32_t pos = 2;
   while (pos < dx->num_tokens && c->status == W64DXBC_OK) {
      if ((ret = w64dxbc_decode(dx, &pos, in, error, error_size))) {
         c->status = ret;
         break;
      }
      if (w64dxbc_is_declaration(in->opcode))
         continue;
      emit(c, in);
   }
   if (c->status != W64DXBC_OK)
      goto done;

   if (wrapper) {
      nir_jump(b, nir_jump_break);
      nir_pop_loop(b, wrapper);
   }
   store_outputs(c);
   if (c->status != W64DXBC_OK)
      goto done;

   info->varying_count = c->map_count;
   memcpy(info->varyings_map, c->map, sizeof(c->map[0]) * c->map_count);
   nir_validate_shader(s, "after the DXBC translation");
   *nir_out = s;

done:
   ret = c->status;
   if (ret != W64DXBC_OK)
      ralloc_free(b->shader);
out:
   if (c)
      free(c->temps);
   free(in);
   free(c);
   free(dx);
   return ret;
}
