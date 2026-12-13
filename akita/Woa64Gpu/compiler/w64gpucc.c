/*
 * w64gpucc: NIR to Valhall through Mesa's panfrost compiler (pan_preprocess_nir, pan_postprocess_nir,
 * pan_shader_compile), and the self-test both build.sh targets run.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "w64gpucc.h"
#include "w64dxbc.h"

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

/* How a draw's shader gets what the compiler leaves to the driver. */
struct draw_options {
   unsigned fixed_viewport;        /* n: the viewport of an n x n target and zero bases as immediates; 0: FAU words */
   uint32_t noperspective_varyings; /* VS: bit k: VAR0 + k is read without perspective correction */
   unsigned num_ubos;              /* UBO indices the shader may use (DXBC: the 14 constant buffer slots) */
   uint32_t pushable_ubos;         /* UBOs whose words at constant offsets the compiler may promote to FAU */
};

static nir_def *
fau_words(nir_builder *b, unsigned components, unsigned word)
{
   return nir_load_push_constant(b, components, 32, nir_imm_int(b, (int)(4 * word)), .base = 0, .range = 0);
}

/* The system values: as immediates for a fixed n x n target (y down in memory, bases 0), else from the vertex
 * shader's reserved FAU words (w64gpucc_vs_sysval). */
static bool
lower_draw_sysvals(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   const struct draw_options *o = data;
   const float n = (float)o->fixed_viewport;
   nir_def *value;

   b->cursor = nir_before_instr(&in->instr);
   switch (in->intrinsic) {
   case nir_intrinsic_load_viewport_scale:
      value = o->fixed_viewport ? nir_imm_vec3(b, n / 2, -n / 2, 1.0f) : fau_words(b, 3, W64GPUCC_VS_VIEWPORT_SCALE);
      break;
   case nir_intrinsic_load_viewport_offset:
      value = o->fixed_viewport ? nir_imm_vec3(b, n / 2, n / 2, 0.0f) : fau_words(b, 3, W64GPUCC_VS_VIEWPORT_OFFSET);
      break;
   case nir_intrinsic_load_first_vertex:
      value = o->fixed_viewport ? nir_imm_int(b, 0) : fau_words(b, 1, W64GPUCC_VS_FIRST_VERTEX);
      break;
   case nir_intrinsic_load_base_instance:
      value = o->fixed_viewport ? nir_imm_int(b, 0) : fau_words(b, 1, W64GPUCC_VS_BASE_INSTANCE);
      break;
   case nir_intrinsic_load_noperspective_varyings_pan:
      value = nir_imm_int(b, (int)o->noperspective_varyings);
      break;
   default:
      return false;
   }
   nir_def_replace(&in->def, value);
   return true;
}

/* The binding model's indices to Valhall resource handles (table << 24 | index), what Mesa's panfrost driver does
 * for itself before pan_postprocess_nir: textures, samplers, UBOs, vertex attributes and varyings. */
static nir_def *
res_handle(nir_builder *b, unsigned table, nir_def *index)
{
   if (nir_src_is_const(nir_src_for_ssa(index)))
      return nir_imm_int(b, (int)pan_res_handle(table, nir_src_as_uint(nir_src_for_ssa(index))));
   return nir_ior_imm(b, index, pan_res_handle(table, 0));
}

static bool
lower_res_indices(nir_builder *b, nir_instr *instr, void *data)
{
   (void)data;
   if (instr->type == nir_instr_type_tex) {
      nir_tex_instr *tex = nir_instr_as_tex(instr);
      tex->texture_index = pan_res_handle(W64GPUCC_TABLE_TEXTURE, tex->texture_index);
      /* TEX_FETCH and the queries take no sampler of their own: by the compiler's ABI one is valid at index 0 */
      tex->sampler_index = pan_res_handle(W64GPUCC_TABLE_SAMPLER,
                                          nir_tex_instr_need_sampler(tex) ? tex->sampler_index : 0);
      return true;
   }
   if (instr->type != nir_instr_type_intrinsic)
      return false;
   nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
   switch (in->intrinsic) {
   case nir_intrinsic_load_ubo:
      b->cursor = nir_before_instr(instr);
      nir_src_rewrite(&in->src[0], res_handle(b, W64GPUCC_TABLE_UBO, in->src[0].ssa));
      return true;
   case nir_intrinsic_load_input:
   case nir_intrinsic_load_interpolated_input:
      if (b->shader->info.stage != MESA_SHADER_VERTEX && b->shader->info.stage != MESA_SHADER_FRAGMENT)
         return false;
      nir_intrinsic_set_base(in, pan_res_handle(W64GPUCC_TABLE_ATTRIBUTE, nir_intrinsic_base(in)));
      return true;
   default:
      return false;
   }
}

/* A vertex or fragment shader through the compiler, in the order Mesa fixes (pan_compiler.h): the stage's variables
 * to I/O intrinsics after the preprocessing, the varying layout (built from the vertex shader, given to the fragment
 * shader), the postprocessing, then the system values. Takes ownership of nir. */
static int
compile_draw(nir_shader *nir, uint64_t gpu_id, const struct draw_options *opt, struct pan_varying_layout *varyings,
             struct w64gpucc_result *out)
{
   memset(out, 0, sizeof(*out));
   const bool vs = nir->info.stage == MESA_SHADER_VERTEX;
   struct pan_compile_inputs inputs = {
      .gpu_id = gpu_id,
      .fau = { .reserved = vs && !opt->fixed_viewport ? W64GPUCC_VS_SYSVAL_WORDS : 0,
               .pushable_ubos = opt->pushable_ubos },
      .varying_layout = varyings,
      .trust_varying_flat_highp_types = true,
   };
   struct pan_shader_info *info = calloc(1, sizeof(*info));
   if (!info) {
      ralloc_free(nir);
      return -1;
   }

   pan_preprocess_nir(nir, gpu_id);
   if (vs) {
      /* vertex attributes keep their binding-model index (driver_location = N for vN) */
      unsigned n = 0;
      nir_foreach_shader_in_variable(var, nir) {
         if (var->data.location >= VERT_ATTRIB_GENERIC0)
            var->data.driver_location = var->data.location - VERT_ATTRIB_GENERIC0;
         n = MAX2(n, var->data.driver_location + 1);
      }
      nir->num_inputs = n;
   } else {
      nir_assign_io_var_locations(nir, nir_var_shader_in);
   }
   nir_assign_io_var_locations(nir, nir_var_shader_out);
   NIR_PASS(_, nir, nir_lower_io, nir_var_shader_in | nir_var_shader_out, attribute_slots,
            nir_lower_io_use_interpolated_input_intrinsics);
   NIR_PASS(_, nir, nir_opt_constant_folding);
   nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
   NIR_PASS(_, nir, nir_shader_instructions_pass, lower_res_indices, nir_metadata_control_flow, NULL);
   if (vs) {
      pan_varying_collect_formats(varyings, nir, gpu_id, true, false);
      pan_build_varying_layout_compact(varyings, nir, gpu_id);
   }
   pan_postprocess_nir(nir, &inputs, info);
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_draw_sysvals, nir_metadata_control_flow, (void *)opt);
   NIR_PASS(_, nir, nir_opt_constant_folding);
   NIR_PASS(_, nir, nir_opt_dce);
   nir->info.num_ubos = opt->num_ubos;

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
   const struct draw_options opt = {.fixed_viewport = size};
   if (compile_draw(b.shader, gpu_id, &opt, varyings, vs)) {
      free(varyings);
      return -1;
   }

   b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, w64gpucc_nir_options(gpu_id, MESA_SHADER_FRAGMENT),
                                      "w64gpucc_draw_fs");
   b.shader->info.fs.origin_upper_left = true;
   var = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "color");
   var->data.location = FRAG_RESULT_DATA0;
   nir_store_var(&b, var, nir_imm_vec4(&b, rgba[0], rgba[1], rgba[2], rgba[3]), 0xf);
   int ret = compile_draw(b.shader, gpu_id, &opt, varyings, fs);
   free(varyings);
   if (ret) {
      w64gpucc_free(vs);
      return -1;
   }
   return 0;
}

/* -- DXBC ---------------------------------------------------------------------------------------------------------- */

/* What w64gpucc_varying_layout holds. */
struct varying_blob {
   struct pan_varying_layout pan;
   uint32_t map_count;
   struct w64dxbc_varying map[W64DXBC_MAX_VARYINGS];
};
static_assert(sizeof(struct varying_blob) <= sizeof(struct w64gpucc_varying_layout),
              "w64gpucc_varying_layout too small");

/* A pixel shader without its vertex shader: the layout a vertex shader writing exactly the varyings this pixel
 * shader reads (in the same slots) would have. */
static void
layout_from_fs_inputs(struct pan_varying_layout *layout, nir_shader *fs, uint64_t gpu_id)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, w64gpucc_nir_options(gpu_id, MESA_SHADER_VERTEX),
                                                  "w64gpucc_fs_layout");
   nir_foreach_shader_in_variable(in, fs) {
      if (in->data.location < VARYING_SLOT_VAR0)
         continue;
      nir_variable *var = nir_variable_create(b.shader, nir_var_shader_out, in->type, in->name);
      var->data.location = in->data.location;
      const unsigned n = glsl_get_vector_elements(in->type);
      nir_store_var(&b, var, nir_imm_zero(&b, n, 32), (1u << n) - 1);
   }
   nir_assign_io_var_locations(b.shader, nir_var_shader_out);
   NIR_PASS(_, b.shader, nir_lower_io, nir_var_shader_out, attribute_slots, (nir_lower_io_options)0);
   memset(layout, 0, sizeof(*layout));
   pan_varying_collect_formats(layout, b.shader, gpu_id, true, false);
   pan_build_varying_layout_compact(layout, b.shader, gpu_id);
   ralloc_free(b.shader);
}

int
w64gpucc_compile_dxbc(const void *blob, size_t size, const struct w64gpucc_dxbc_options *options,
                      struct w64gpucc_result *out, char *error, size_t error_size)
{
   static const struct w64gpucc_dxbc_options defaults = {0};
   const struct w64gpucc_dxbc_options *o = options ? options : &defaults;
   const uint64_t gpu_id = o->gpu_id ? o->gpu_id : W64GPUCC_GPU_ID_G715;
   struct varying_blob *vb = calloc(1, sizeof(*vb));
   struct w64dxbc_nir_info *ni = calloc(1, sizeof(*ni));
   nir_shader *nir = NULL;
   int ret;

   memset(out, 0, sizeof(*out));
   if (!vb || !ni) {
      free(vb);
      free(ni);
      snprintf(error, error_size, "out of memory");
      return W64DXBC_ERROR_INTERNAL;
   }
   if (pan_arch(gpu_id) < 9) {
      ret = W64DXBC_ERROR_UNSUPPORTED;
      snprintf(error, error_size, "GPU 0x%llx: only Valhall (arch 9+)", (unsigned long long)gpu_id);
      goto out;
   }

   struct w64dxbc_nir_options nopt = {
      .nir_options = w64gpucc_nir_options(gpu_id, MESA_SHADER_FRAGMENT), /* the same for every stage */
      .flags = (o->flags & W64GPUCC_DXBC_LIBRARY_AS_PS) ? W64DXBC_LIBRARY_AS_PS : 0,
   };
   if (o->vs_varyings) {
      memcpy(vb, o->vs_varyings, sizeof(*vb));
      if (vb->map_count > W64DXBC_MAX_VARYINGS) {
         ret = W64DXBC_ERROR_FORMAT;
         snprintf(error, error_size, "vs_varyings is not a vertex shader's layout");
         goto out;
      }
      nopt.varyings = vb->map;
      nopt.varying_count = vb->map_count;
   }
   if ((ret = w64dxbc_to_nir(blob, size, &nopt, &nir, ni, error, error_size)))
      goto out;

   const bool vs = nir->info.stage == MESA_SHADER_VERTEX;
   if (vs) {
      memset(vb, 0, sizeof(*vb));
      vb->map_count = ni->varying_count;
      memcpy(vb->map, ni->varyings_map, sizeof(vb->map[0]) * ni->varying_count);
   } else if (!o->vs_varyings) {
      layout_from_fs_inputs(&vb->pan, nir, gpu_id);
      vb->map_count = ni->varying_count;
      memcpy(vb->map, ni->varyings_map, sizeof(vb->map[0]) * ni->varying_count);
   }

   /* Constant buffer words read at constant offsets go to FAU (info.fau[] relocations) in pixel shaders; not in
    * vertex shaders, where the compiler cannot mix them with the system value words it reads as push constants. A
    * fragment shader that pushes always gets UBO 1 bytes 0-15 (cb1[0]) relocated to its FAU words 0-3: the
    * compiler keeps that slot for blend constants. */
   const struct draw_options dopt = {
      .fixed_viewport = vs ? o->fixed_viewport : 0,
      .noperspective_varyings = vs ? o->noperspective_varyings : 0,
      .num_ubos = 14,
      .pushable_ubos = !vs && ni->cb_used ? ni->cb_used | 0x2 : 0,
   };
   if (compile_draw(nir, gpu_id, &dopt, &vb->pan, out)) {
      ret = W64DXBC_ERROR_INTERNAL;
      snprintf(error, error_size, "the Valhall compiler failed");
      goto out;
   }

   struct w64gpucc_info *i = &out->info;
   i->dxbc_type = ni->program_type;
   i->dxbc_instructions = ni->instructions;
   i->ubos_used = ni->cb_used;
   memcpy(i->ubo_vec4s, ni->cb_size, sizeof(i->ubo_vec4s));
   i->textures_used[0] = ni->textures_used[0];
   i->textures_used[1] = ni->textures_used[1];
   i->samplers_used = ni->samplers_used;
   i->attributes_read = ni->inputs;
   i->varyings = ni->varyings;
   i->flat_varyings = ni->flat_varyings;
   i->noperspective_varyings = ni->noperspective_varyings;
   i->centroid_varyings = ni->centroid_varyings;
   i->sample_varyings = ni->sample_varyings;
   i->targets_written = ni->outputs;
   i->uses_discard = ni->uses_discard;
   i->uses_derivatives = ni->uses_derivatives;
   i->writes_sample_mask = ni->writes_sample_mask;
   i->sample_shading = ni->sample_varyings || ni->reads_sample_index;
   i->early_depth_stencil = ni->early_depth_stencil;
   i->reads_position = ni->reads_position;
   i->reads_front_face = ni->reads_front_face;
   i->reads_primitive_id = ni->reads_primitive_id;
   i->reads_sample_index = ni->reads_sample_index;
   i->reads_vertex_id = ni->reads_vertex_id;
   i->reads_instance_id = ni->reads_instance_id;
   for (unsigned s = 0; s < vb->pan.count && i->varying_slot_count < 64; ++s) {
      const struct pan_varying_slot *slot = &vb->pan.slots[s];
      if (pan_varying_slot_is_empty(slot))
         continue;
      i->varying_slots[i->varying_slot_count].location = slot->location;
      i->varying_slots[i->varying_slot_count].components = slot->ncomps;
      i->varying_slots[i->varying_slot_count].type = slot->alu_type;
      i->varying_slots[i->varying_slot_count].offset = slot->section == PAN_VARYING_SECTION_GENERIC ? slot->offset : -1;
      i->varying_slot_count++;
   }
   memcpy(&out->varyings, vb, sizeof(*vb));
   ret = 0;

out:
   free(vb);
   free(ni);
   return ret;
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
