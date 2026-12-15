/*
 * w64gpucc: the shader compiler of our Direct3D driver for the Pixel 8a's Mali-G715 (arch 11, Valhall ISA, CSF).
 * A thin C interface over the vendored subset of Mesa's panfrost compiler (mesa/, see README.md): NIR in, Valhall
 * machine code plus what the driver needs to build descriptors out. w64gpucc_compile_dxbc puts the DXBC front end
 * (w64dxbc.h) on top of it.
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
   uint8_t is_const;  /* 1: value is an immediate; 0: copy UBO ubo from byte offset offset */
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

   /* w64gpucc_compile_dxbc: what the shader binds (indices are the binding model's, w64dxbc.h) */
   unsigned dxbc_type;          /* 0 pixel, 1 vertex (a library function compiled as PS reads 0) */
   unsigned dxbc_instructions;  /* DXBC instructions, declarations not counted */
   uint32_t ubos_used;          /* bit N: cbN = UBO table index N */
   uint32_t ubo_vec4s[16];      /* declared size of cbN in vec4s */
   uint64_t textures_used[2];   /* bit N: tN = texture table index N */
   uint32_t samplers_used;      /* bit N: sN = sampler table index N (LD needs a valid sampler at index 0) */
   uint32_t attributes_read;    /* VS: bit N: vN = attribute table index N */
   uint64_t varyings;           /* gl_varying_slot bits: VS written, PS read */
   uint32_t flat_varyings, noperspective_varyings, centroid_varyings, sample_varyings; /* PS, bit k: VAR0 + k */
   uint32_t targets_written;    /* PS: bit N: SV_Target N */
   unsigned uses_discard, uses_derivatives, writes_sample_mask, sample_shading, early_depth_stencil;
   unsigned reads_position, reads_front_face, reads_primitive_id, reads_sample_index;
   unsigned reads_vertex_id, reads_instance_id;
   /* the varying layout (VS: built from its outputs; PS: the one it was compiled against): slot i holds location
    * (gl_varying_slot), components, nir_alu_type and byte offset in the vertex's varyings (-1: special/position) */
   unsigned varying_slot_count;
   struct {
      uint16_t location;
      uint8_t components, type;
      int32_t offset;
   } varying_slots[64];
};

/* A vertex shader's varying layout and its semantic -> slot map, opaque: give it to the pixel shaders drawn with it
 * (w64gpucc_dxbc_options.vs_varyings). */
struct w64gpucc_varying_layout {
   uint32_t words[256];
};

struct w64gpucc_result {
   void *code;   /* Valhall machine code, malloc'd */
   size_t size;  /* bytes */
   struct w64gpucc_info info;
   struct w64gpucc_varying_layout varyings; /* draws (vertex shaders: the layout their pixel shaders need) */
};

/* Resource tables of the binding model: a Valhall resource handle is table << 24 | index; the driver points the
 * shader's resource tables at descriptor arrays in this order (as Mesa's panfrost does). The compiler itself uses
 * table 61 (IDVS output buffers) and 62 (the table of tables) internally. */
enum w64gpucc_table {
   W64GPUCC_TABLE_UBO = 0,               /* cbN: a buffer descriptor per constant buffer */
   W64GPUCC_TABLE_ATTRIBUTE = 1,         /* vN: attribute descriptors (vertex inputs) */
   W64GPUCC_TABLE_ATTRIBUTE_BUFFER = 2,  /* the attribute descriptors' buffers */
   W64GPUCC_TABLE_SAMPLER = 3,           /* sN */
   W64GPUCC_TABLE_TEXTURE = 4,           /* tN */
   W64GPUCC_TABLE_IMAGE = 5,
   W64GPUCC_TABLE_SSBO = 6,
};

/* A DXBC vertex shader's FAU words the driver fills for each draw (32-bit words from FAU word 0; the shader's
 * info.fau_reserved is W64GPUCC_VS_SYSVAL_WORDS, the compiler's own words follow). Window coordinates are
 * pos.xyz / pos.w * scale + offset; for a D3D viewport (X, Y, W, H, MinDepth, MaxDepth) on a y-down target:
 * scale = (W/2, -H/2, MaxDepth - MinDepth), offset = (X + W/2, Y + H/2, MinDepth). SV_VertexID is the hardware
 * vertex index minus FIRST_VERTEX (D3D: StartVertexLocation for Draw, BaseVertexLocation for DrawIndexed, so that
 * SV_VertexID is the vertex's number or its index-buffer value); SV_InstanceID is the hardware instance index
 * minus BASE_INSTANCE (0 if the hardware index already starts at 0). Pixel shaders reserve no words; their
 * constant buffer words read at constant offsets may be promoted to FAU (info.fau[] relocations: the driver copies
 * those words of the bound constant buffers in, at each draw). */
enum w64gpucc_vs_sysval {
   W64GPUCC_VS_VIEWPORT_SCALE = 0,  /* 3 floats */
   W64GPUCC_VS_VIEWPORT_OFFSET = 3, /* 3 floats */
   W64GPUCC_VS_FIRST_VERTEX = 6,    /* uint32 */
   W64GPUCC_VS_BASE_INSTANCE = 7,   /* uint32 */
   W64GPUCC_VS_SYSVAL_WORDS = 8,
};

enum w64gpucc_dxbc_flags {
   W64GPUCC_DXBC_LIBRARY_AS_PS = 1u << 0, /* compile a lib_4_0 function as a stand-alone pixel shader (tests) */
};

struct w64gpucc_dxbc_options {
   uint64_t gpu_id;  /* 0: W64GPUCC_GPU_ID_G715 */
   /* Pixel shaders: the vertex shader's result.varyings (its output signature decides which varying each input
    * reads, its layout where in the vertex the varying is). NULL: a layout from the pixel shader's own inputs, which
    * matches a vertex shader whose output signature lists the same elements in the same order. */
   const struct w64gpucc_varying_layout *vs_varyings;
   /* Vertex shaders: varyings the pixel shader reads without perspective correction (its
    * info.noperspective_varyings, bit k: VAR0 + k); the vertex shader premultiplies them by w. */
   uint32_t noperspective_varyings;
   /* Vertex shaders: 0: the viewport and the vertex/instance bases come from FAU words (W64GPUCC_VS_*); n: the
    * viewport of an n x n target and zero bases compiled in, no reserved words (tests). */
   unsigned fixed_viewport;
   unsigned flags;   /* enum w64gpucc_dxbc_flags */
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

/* Compiles a DXBC vertex or pixel shader (SM4/SM5 subset, w64dxbc.h: binding model and limits) to Valhall: the
 * DXBC front end, then the same pipeline as the draw shaders above. Between w64gpucc_init and w64gpucc_finish.
 * Returns 0 on success (release out with w64gpucc_free), else a negative enum w64dxbc_result with a message in
 * error. */
int w64gpucc_compile_dxbc(const void *blob, size_t size, const struct w64gpucc_dxbc_options *options,
                          struct w64gpucc_result *out, char *error, size_t error_size);

/* The self-test: builds a compute shader that stores 0x600DF00D at the 64-bit address in FAU words 0-1, compiles it
 * for the G715, dumps and disassembles it to log. Returns 0 if it compiled. */
int w64gpucc_selftest(FILE *log);

#ifdef __cplusplus
}
#endif
#endif
