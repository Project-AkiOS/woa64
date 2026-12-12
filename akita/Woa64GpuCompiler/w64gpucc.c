/*
 * w64gpucc: NIR to Valhall through Mesa's panfrost compiler (pan_preprocess_nir, pan_postprocess_nir,
 * pan_shader_compile), and the self-test both build.sh targets run.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "w64gpucc.h"

#include <stdlib.h>
#include <string.h>

#include "compiler/glsl_types.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "panfrost/compiler/pan_compiler.h"
#include "panfrost/compiler/bifrost/valhall/disassemble.h"
#include "panfrost/model/pan_model.h"
#include "util/u_dynarray.h"

int
w64gpucc_init(void)
{
   glsl_type_singleton_init_or_ref();
   return 0;
}

void
w64gpucc_finish(void)
{
   glsl_type_singleton_decref();
}

const void *
w64gpucc_nir_options(uint64_t gpu_id, unsigned stage)
{
   return pan_get_nir_shader_compiler_options(pan_arch(gpu_id), (mesa_shader_stage)stage, false);
}

static void
copy_info(struct w64gpucc_info *o, const struct pan_shader_info *i, const nir_shader *nir)
{
   memset(o, 0, sizeof(*o));
   o->stage = i->stage;
   o->work_reg_count = i->work_reg_count;
   o->tls_size = i->tls_size;
   o->wls_size = i->wls_size;
   o->preload = i->preload;
   o->ftz_fp16 = i->ftz_fp16;
   o->ftz_fp32 = i->ftz_fp32;
   o->contains_barrier = i->contains_barrier;
   o->writes_global = i->writes_global;
   if (i->stage == MESA_SHADER_COMPUTE) {
      o->allow_merging_workgroups = i->cs.allow_merging_workgroups;
      for (unsigned c = 0; c < 3; ++c)
         o->workgroup_size[c] = nir->info.workgroup_size[c];
   }
   if (i->stage == MESA_SHADER_FRAGMENT) {
      o->fs_can_discard = i->fs.can_discard;
      o->fs_writes_depth = i->fs.writes_depth;
      o->fs_writes_stencil = i->fs.writes_stencil;
      o->fs_writes_coverage = i->fs.writes_coverage;
      o->fs_reads_frag_coord = i->fs.reads_frag_coord;
      o->fs_sidefx = i->fs.sidefx;
      o->fs_can_early_z = i->fs.can_early_z;
      o->fs_can_fpk = i->fs.can_fpk;
   }
   o->ubo_count = i->ubo_count;
   o->texture_count = i->texture_count;
   o->sampler_count = i->sampler_count;
   o->ubo_mask = i->ubo_mask;
   o->images_used = i->images_used;
   o->fau_reserved = i->fau.reserved;
   o->fau_count = i->fau.count;
   for (unsigned w = i->fau.reserved; w < i->fau.count && w < 128; ++w) {
      o->fau[w].is_const = BITSET_TEST(i->fau.is_const, w) ? 1 : 0;
      if (o->fau[w].is_const) {
         o->fau[w].value = i->fau.words[w].constant;
      } else {
         o->fau[w].ubo = i->fau.words[w].relocation.ubo;
         o->fau[w].offset = i->fau.words[w].relocation.offset;
      }
   }
   if (i->stage == MESA_SHADER_VERTEX) {
      o->vs_idvs = i->vs.idvs;
      o->vs_needs_extended_fifo = i->vs.needs_extended_fifo;
      o->vs_secondary_enable = i->vs.secondary_enable;
      o->vs_secondary_offset = i->vs.secondary_offset;
      o->vs_secondary_work_reg_count = i->vs.secondary_work_reg_count;
      o->vs_secondary_preload = i->vs.secondary_preload;
   }
   if (i->stats.isa == PAN_STAT_VALHALL) {
      o->instructions = i->stats.valhall.instrs;
      o->threads = i->stats.valhall.threads;
   }
}

int
w64gpucc_compile_nir(struct nir_shader *nir, uint64_t gpu_id, unsigned fau_reserved, struct w64gpucc_result *out)
{
   memset(out, 0, sizeof(*out));
   if (pan_arch(gpu_id) < 9) {
      ralloc_free(nir);
      return -1;
   }

   struct pan_compile_inputs inputs = {
      .gpu_id = gpu_id,
      .fau = { .reserved = fau_reserved },
   };
   struct pan_shader_info *info = calloc(1, sizeof(*info));
   if (!info) {
      ralloc_free(nir);
      return -1;
   }

   pan_preprocess_nir(nir, gpu_id);
   pan_postprocess_nir(nir, &inputs, info);

   struct util_dynarray binary;
   util_dynarray_init(&binary, NULL);
   pan_shader_compile(nir, &inputs, &binary, info);

   int ret = -1;
   if (binary.size) {
      out->code = malloc(binary.size);
      if (out->code) {
         memcpy(out->code, binary.data, binary.size);
         out->size = binary.size;
         copy_info(&out->info, info, nir);
         ret = 0;
      }
   }
   util_dynarray_fini(&binary);
   free(info);
   ralloc_free(nir);
   return ret;
}

/* -- draws: a vertex and a fragment shader ------------------------------------------------------------------------- */

static unsigned
attribute_slots(const struct glsl_type *type, bool bindless)
{
   (void)bindless;
   return glsl_count_attribute_slots(type, false);
}

/* What the compiler leaves to the driver in a draw's shaders, as immediates: the viewport of a size x size target
 * (y down in memory), first vertex and base instance 0. */
static bool
lower_draw_sysvals(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   const float n = (float)*(const unsigned *)data;
   nir_def *value;

   b->cursor = nir_before_instr(&in->instr);
   switch (in->intrinsic) {
   case nir_intrinsic_load_viewport_scale:
      value = nir_imm_vec3(b, n / 2, -n / 2, 1.0f);
      break;
   case nir_intrinsic_load_viewport_offset:
      value = nir_imm_vec3(b, n / 2, n / 2, 0.0f);
      break;
   case nir_intrinsic_load_first_vertex:
   case nir_intrinsic_load_base_instance:
      value = nir_imm_int(b, 0);
      break;
   default:
      return false;
   }
   nir_def_replace(&in->def, value);
   return true;
}

/* A vertex or fragment shader through the compiler, in the order Mesa fixes (pan_compiler.h): the stage's variables
 * to I/O intrinsics after the preprocessing, the varying layout (built from the vertex shader, given to the fragment
 * shader), the postprocessing, then the system values. Takes ownership of nir. */
static int
compile_draw(nir_shader *nir, uint64_t gpu_id, unsigned size, struct pan_varying_layout *varyings,
             struct w64gpucc_result *out)
{
   memset(out, 0, sizeof(*out));
   struct pan_compile_inputs inputs = {
      .gpu_id = gpu_id,
      .fau = { .reserved = 0 },
      .varying_layout = varyings,
      .trust_varying_flat_highp_types = true,
   };
   struct pan_shader_info *info = calloc(1, sizeof(*info));
   if (!info) {
      ralloc_free(nir);
      return -1;
   }

   pan_preprocess_nir(nir, gpu_id);
   nir_assign_io_var_locations(nir, nir_var_shader_in);
   nir_assign_io_var_locations(nir, nir_var_shader_out);
   NIR_PASS(_, nir, nir_lower_io, nir_var_shader_in | nir_var_shader_out, attribute_slots,
            nir_lower_io_use_interpolated_input_intrinsics);
   NIR_PASS(_, nir, nir_opt_constant_folding);
   if (nir->info.stage == MESA_SHADER_VERTEX) {
      pan_varying_collect_formats(varyings, nir, gpu_id, true, false);
      pan_build_varying_layout_compact(varyings, nir, gpu_id);
   }
   pan_postprocess_nir(nir, &inputs, info);
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_draw_sysvals, nir_metadata_control_flow, &size);
   NIR_PASS(_, nir, nir_opt_constant_folding);
   NIR_PASS(_, nir, nir_opt_dce);

   struct util_dynarray binary;
   util_dynarray_init(&binary, NULL);
   pan_shader_compile(nir, &inputs, &binary, info);

   int ret = -1;
   if (binary.size) {
      out->code = malloc(binary.size);
      if (out->code) {
         memcpy(out->code, binary.data, binary.size);
         out->size = binary.size;
         copy_info(&out->info, info, nir);
         out->info.varying_bytes = varyings->generic_size_B;
         ret = 0;
      }
   }
   util_dynarray_fini(&binary);
   free(info);
   ralloc_free(nir);
   return ret;
}

int
w64gpucc_test_draw(unsigned size, const float rgba[4], struct w64gpucc_result *vs, struct w64gpucc_result *fs)
{
   const uint64_t gpu_id = W64GPUCC_GPU_ID_G715;
   struct pan_varying_layout *varyings = calloc(1, sizeof(*varyings));
   nir_variable *var;
   nir_builder b;

   memset(vs, 0, sizeof(*vs));
   memset(fs, 0, sizeof(*fs));
   if (!varyings)
      return -1;

   /* (-0.5,-0.5) (0.5,-0.5) (0,0.5) by the vertex's number */
   b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, w64gpucc_nir_options(gpu_id, MESA_SHADER_VERTEX),
                                      "w64gpucc_draw_vs");
   {
      nir_def *id = nir_umod_imm(&b, nir_load_vertex_id(&b), 3);    /* (every three vertices the same triangle) */
      nir_def *x = nir_bcsel(&b, nir_ieq_imm(&b, id, 0), nir_imm_float(&b, -0.5f),
                             nir_bcsel(&b, nir_ieq_imm(&b, id, 1), nir_imm_float(&b, 0.5f), nir_imm_float(&b, 0.0f)));
      nir_def *y = nir_bcsel(&b, nir_ieq_imm(&b, id, 2), nir_imm_float(&b, 0.5f), nir_imm_float(&b, -0.5f));

      var = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "position");
      var->data.location = VARYING_SLOT_POS;
      nir_store_var(&b, var, nir_vec4(&b, x, y, nir_imm_float(&b, 0.0f), nir_imm_float(&b, 1.0f)), 0xf);
   }
   if (compile_draw(b.shader, gpu_id, size, varyings, vs)) {
      free(varyings);
      return -1;
   }

   b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, w64gpucc_nir_options(gpu_id, MESA_SHADER_FRAGMENT),
                                      "w64gpucc_draw_fs");
   b.shader->info.fs.origin_upper_left = true;
   var = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "color");
   var->data.location = FRAG_RESULT_DATA0;
   nir_store_var(&b, var, nir_imm_vec4(&b, rgba[0], rgba[1], rgba[2], rgba[3]), 0xf);
   int ret = compile_draw(b.shader, gpu_id, size, varyings, fs);
   free(varyings);
   if (ret) {
      w64gpucc_free(vs);
      return -1;
   }
   return 0;
}

void
w64gpucc_free(struct w64gpucc_result *res)
{
   free(res->code);
   res->code = NULL;
   res->size = 0;
}

void
w64gpucc_disassemble(FILE *fp, const void *code, size_t size)
{
   disassemble_valhall(fp, code, size, false);
}

/* kind 0: *(uint32_t *)push[0..1] = value. kind 1: ((uint32_t *)push[0..1])[x] = x * x + value, x the invocation's
 * global id along the first axis. One invocation per 1x1x1 workgroup. */
static nir_shader *
build_test_shader(uint64_t gpu_id, unsigned kind, uint32_t value)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, w64gpucc_nir_options(gpu_id, MESA_SHADER_COMPUTE),
                                                  "w64gpucc_selftest");
   b.shader->info.workgroup_size[0] = 1;
   b.shader->info.workgroup_size[1] = 1;
   b.shader->info.workgroup_size[2] = 1;

   nir_def *addr = nir_load_push_constant(&b, 1, 64, nir_imm_int(&b, 0), .base = 0, .range = 0);
   if (kind == 0) {
      nir_store_global(&b, nir_imm_int(&b, value), addr, .write_mask = 0x1, .align_mul = 4);
   } else {
      nir_def *x = nir_channel(&b, nir_load_global_invocation_id(&b, 32), 0);
      nir_def *at = nir_iadd(&b, addr, nir_ishl_imm(&b, nir_u2u64(&b, x), 2));
      nir_store_global(&b, nir_iadd_imm(&b, nir_imul(&b, x, x), value), at, .write_mask = 0x1, .align_mul = 4);
   }
   return b.shader;
}

/* What the kernel driver runs today, hand-assembled with Mesa's Valhall assembler. */
static const uint8_t reference[32] = {
   0x80, 0x00, 0x00, 0x00, 0x00, 0xc2, 0x91, 0x00, 0x81, 0x00, 0x00, 0x00, 0x00, 0xc3, 0x91, 0x00,
   0xc0, 0x0d, 0xf0, 0x0d, 0x60, 0xc0, 0x10, 0x01, 0x42, 0x00, 0x00, 0x18, 0x02, 0x40, 0x61, 0x78,
};

int
w64gpucc_test_shader(unsigned kind, uint32_t value, struct w64gpucc_result *out)
{
   const uint64_t gpu_id = W64GPUCC_GPU_ID_G715;

   return w64gpucc_compile_nir(build_test_shader(gpu_id, kind, value), gpu_id, 2, out);
}

int
w64gpucc_selftest(FILE *log)
{
   const uint64_t gpu_id = W64GPUCC_GPU_ID_G715;
   struct w64gpucc_result res;

   fprintf(log, "w64gpucc self-test: gpu_id 0x%08llx, arch %u\n", (unsigned long long)gpu_id, pan_arch(gpu_id));
   if (w64gpucc_init())
      return 1;

   if (w64gpucc_compile_nir(build_test_shader(gpu_id, 0, 0x600DF00D), gpu_id, 2, &res)) {
      fprintf(log, "FAIL: compilation failed\n");
      w64gpucc_finish();
      return 1;
   }

   fprintf(log, "binary: %zu bytes, work_reg_count %u, tls %u, wls %u, preload 0x%llx, fau %u/%u, instrs %u\n",
           res.size, res.info.work_reg_count, res.info.tls_size, res.info.wls_size,
           (unsigned long long)res.info.preload, res.info.fau_reserved, res.info.fau_count, res.info.instructions);
   const uint8_t *p = res.code;
   for (size_t i = 0; i < res.size; ++i)
      fprintf(log, "%02x%s", p[i], (i % 16) == 15 ? "\n" : ((i % 8) == 7 ? "  " : " "));
   if (res.size % 16)
      fprintf(log, "\n");

   /* Instructions are 8 bytes; Mesa pads the program with zero words (instruction prefetch). */
   size_t code = 0;
   while (code + 8 <= res.size && memcmp(p + code, (const uint8_t[8]){0}, 8) != 0)
      code += 8;
   fprintf(log, "code: %zu instructions (%zu bytes), then %zu bytes of zero padding\n", code / 8, code,
           res.size - code);
   fprintf(log, "disassembly:\n");
   w64gpucc_disassemble(log, res.code, res.size);

   /* Compare with the hand-assembled reference the kernel driver runs today, instruction by instruction. */
   fprintf(log, "reference (%zu bytes, hand-assembled):\n", sizeof(reference));
   w64gpucc_disassemble(log, reference, sizeof(reference));
   int has_imm = 0;
   for (size_t i = 0; i < code; i += 8) {
      int found = -1;
      for (size_t r = 0; r < sizeof(reference); r += 8)
         if (memcmp(p + i, reference + r, 8) == 0)
            found = (int)(r / 8);
      if (found >= 0)
         fprintf(log, "  instruction %zu: identical to reference instruction %d\n", i / 8, found);
      else
         fprintf(log, "  instruction %zu: not in the reference\n", i / 8);
      for (size_t b = 0; b + 4 <= 8; ++b)
         has_imm |= p[i + b] == 0x0d && p[i + b + 1] == 0xf0 && p[i + b + 2] == 0x0d && p[i + b + 3] == 0x60;
   }

   int ok = code > 0 && res.size % 8 == 0 && res.info.fau_count >= 2 && has_imm;
   w64gpucc_free(&res);

   /* the second test shader (a store per invocation, indexed by its global id) */
   if (w64gpucc_test_shader(1, 0x1000, &res)) {
      fprintf(log, "FAIL: the indexed shader did not compile\n");
      ok = 0;
   } else {
      fprintf(log, "indexed shader: %zu bytes, preload 0x%llx, fau %u/%u\n", res.size,
              (unsigned long long)res.info.preload, res.info.fau_reserved, res.info.fau_count);
      w64gpucc_disassemble(log, res.code, res.size);
      w64gpucc_free(&res);
   }
   /* a draw's shaders */
   {
      static const float colour[4] = {1.0f, 0.5f, 0.25f, 1.0f};
      struct w64gpucc_result vs, fs;

      if (w64gpucc_test_draw(256, colour, &vs, &fs)) {
         fprintf(log, "FAIL: the draw's shaders did not compile\n");
         ok = 0;
      } else {
         fprintf(log, "vertex shader: %zu bytes, idvs %u, secondary %u at %u, extended fifo %u, regs %u, preload "
                 "0x%llx, tls %u, fau %u/%u, varying bytes %u\n", vs.size, vs.info.vs_idvs,
                 vs.info.vs_secondary_enable, vs.info.vs_secondary_offset, vs.info.vs_needs_extended_fifo,
                 vs.info.work_reg_count, (unsigned long long)vs.info.preload, vs.info.tls_size,
                 vs.info.fau_reserved, vs.info.fau_count, vs.info.varying_bytes);
         for (unsigned w = 0; w < vs.info.fau_count; ++w)
            fprintf(log, "  vs fau %u: %s %08x\n", w, vs.info.fau[w].is_const ? "const" : "ubo", vs.info.fau[w].value);
         w64gpucc_disassemble(log, vs.code, vs.size);
         fprintf(log, "fragment shader: %zu bytes, regs %u, preload 0x%llx, tls %u, fau %u/%u, early z %u, discard %u, "
                 "writes depth %u\n", fs.size, fs.info.work_reg_count, (unsigned long long)fs.info.preload,
                 fs.info.tls_size, fs.info.fau_reserved, fs.info.fau_count, fs.info.fs_can_early_z,
                 fs.info.fs_can_discard, fs.info.fs_writes_depth);
         for (unsigned w = 0; w < fs.info.fau_count; ++w)
            fprintf(log, "  fs fau %u: %s %08x\n", w, fs.info.fau[w].is_const ? "const" : "ubo", fs.info.fau[w].value);
         w64gpucc_disassemble(log, fs.code, fs.size);
         if (!vs.info.vs_idvs || vs.info.tls_size || fs.info.tls_size)
            ok = 0;
         w64gpucc_free(&vs);
         w64gpucc_free(&fs);
      }
   }
   fprintf(log, "%s\n", ok ? "PASS" : "FAIL");
   w64gpucc_finish();
   return ok ? 0 : 1;
}
