/*
 * w64gpucc: the shader compiler of our Direct3D driver for the Pixel 8a's Mali-G715 (arch 11, Valhall ISA, CSF).
 * A thin C interface over the vendored subset of Mesa's panfrost compiler (mesa/, see README.md): NIR in, Valhall
 * machine code plus what the driver needs to build descriptors out. The DXBC front end will sit on top of this.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef W64GPUCC_H
#define W64GPUCC_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

struct nir_shader;

/* GPU_ID register of akita's Mali-G715 (arch 11.8, product major 2, r1p2). */
#define W64GPUCC_GPU_ID_G715 0xb8a21020u

/* One 32-bit FAU (fast access uniform) word the driver must fill in after its own reserved range. */
struct w64gpucc_fau_word {
   uint8_t is_const;  /* 1: value is an immediate; 0: copy UBO ubo, byte offset 4*offset */
   uint16_t ubo, offset;
   uint32_t value;
};

/* The pan_shader_info essentials a driver needs to build Mali shader descriptors (SHADER_PROGRAM / compute job). */
struct w64gpucc_info {
   unsigned stage;              /* mesa_shader_stage */
   unsigned work_reg_count;     /* registers used: 32 or 64 on Valhall, decides the register allocation field */
   unsigned tls_size;           /* thread-local (spill/scratch) bytes per thread */
   unsigned wls_size;           /* workgroup-local (shared) bytes per workgroup */
   uint64_t preload;            /* bit mask of preloaded registers (r0..r63) */
   unsigned ftz_fp16, ftz_fp32; /* flush denormals */
   unsigned contains_barrier;
   unsigned writes_global;
   unsigned allow_merging_workgroups; /* compute only */
   unsigned workgroup_size[3];
   unsigned ubo_count, texture_count, sampler_count;
   uint32_t ubo_mask;
   uint64_t images_used;
   unsigned fau_reserved;       /* words reserved by the driver (push constants), FAU word 0 up */
   unsigned fau_count;          /* total FAU words used, >= fau_reserved */
   struct w64gpucc_fau_word fau[128]; /* [fau_reserved, fau_count): words the compiler promoted */
   /* fragment shaders */
   unsigned fs_can_discard, fs_writes_depth, fs_writes_stencil, fs_writes_coverage;
   unsigned fs_reads_frag_coord, fs_sidefx, fs_can_early_z, fs_can_fpk;
   /* statistics (Valhall) */
   unsigned instructions, threads;
   /* vertex shaders: the binary holds the position shader at 0 and, with vs_secondary_enable, the varying shader
    * at vs_secondary_offset (IDVS) */
   unsigned vs_idvs, vs_needs_extended_fifo, vs_secondary_enable, vs_secondary_offset, vs_secondary_work_reg_count;
   uint64_t vs_secondary_preload;
   unsigned varying_bytes;      /* a vertex's varyings (the draw's VARY_SIZE) */
};

struct w64gpucc_result {
   void *code;   /* Valhall machine code, malloc'd */
   size_t size;  /* bytes */
   struct w64gpucc_info info;
};

/* Once per process (sets up Mesa's type singletons). Returns 0 on success. */
int w64gpucc_init(void);
void w64gpucc_finish(void);

/* Compile a NIR shader (created with the options from w64gpucc_nir_options) for gpu_id. The first fau_reserved
 * 32-bit FAU words are the driver's (load_push_constant reads them). Takes ownership of nir (frees it).
 * Returns 0 on success; on success out->code must be released with w64gpucc_free. */
int w64gpucc_compile_nir(struct nir_shader *nir, uint64_t gpu_id, unsigned fau_reserved, struct w64gpucc_result *out);
void w64gpucc_free(struct w64gpucc_result *res);

/* NIR options to create shaders for gpu_id and stage (a const nir_shader_compiler_options *). */
const void *w64gpucc_nir_options(uint64_t gpu_id, unsigned stage);

/* Mesa's Valhall disassembler. */
void w64gpucc_disassemble(FILE *fp, const void *code, size_t size);

/* Test shaders (compute, one invocation per 1x1x1 workgroup; FAU words 0-1 hold a 64-bit address A):
 * kind 0: *(uint32_t *)A = value; kind 1: ((uint32_t *)A)[x] = x * x + value, x the global invocation id's first
 * component. Call between w64gpucc_init and w64gpucc_finish. Returns 0 on success (out as w64gpucc_compile_nir). */
int w64gpucc_test_shader(unsigned kind, uint32_t value, struct w64gpucc_result *out);

/* A draw's test shaders for a size x size target (the viewport is compiled in, y down in memory): a vertex shader
 * placing vertex n at (-0.5,-0.5) (0.5,-0.5) (0,0.5) for n mod 3 = 0, 1, 2, with no inputs, a fragment shader storing rgba to colour
 * output 0. No reserved FAU words: info.fau[0..fau_count) are constants for each stage's FAU buffer. Between
 * w64gpucc_init and w64gpucc_finish; 0 on success. */
int w64gpucc_test_draw(unsigned size, const float rgba[4], struct w64gpucc_result *vs, struct w64gpucc_result *fs);

/* The self-test: builds a compute shader that stores 0x600DF00D at the 64-bit address in FAU words 0-1, compiles it
 * for the G715, dumps and disassembles it to log. Returns 0 if it compiled. */
int w64gpucc_selftest(FILE *log);

#ifdef __cplusplus
}
#endif
#endif
