/*
 * w64dxbc: the DXBC front end of w64gpucc. A self-contained parser for the DXBC container (chunks, ISGN/OSGN
 * signatures) and the Shader Model 4/5 token stream, and a translator from SM4 vertex and pixel shaders to NIR that
 * follows the Direct3D 10 functional rules (untyped 32-bit registers, masks and swizzles, comparison results
 * 0xFFFFFFFF/0, D3D's saturate/RSQ/DIV/FTOI edge cases). Every read of the blob is bounds-checked: malformed input
 * gives an error code and a message, never a crash or an assertion.
 *
 * Binding model (what a driver implements; w64gpucc_compile_dxbc turns the NIR indices below into Valhall resource
 * handles, table << 24 | index, with the W64GPUCC_TABLE_* numbers of w64gpucc.h):
 *
 *  - Constant buffer cbN (N < 14 = D3D10_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT) is UBO N: element cbN[e] is
 *    the vec4 at byte 16 * e. NIR: load_ubo(src0 = N, src1 = byte offset), constant offsets wherever the shader
 *    indexes with an immediate (in pixel shaders the compiler pushes those words into FAU, w64gpucc_info.fau[]).
 *    Elements at or past
 *    the declared size read as 0 when the index is an immediate; dynamic indices rely on the buffer descriptor's size.
 *    The immediate constant buffer (icb) is a constant array inside the shader.
 *  - Texture tN (N < 128) is texture N, sampler sN (N < 16) is sampler N: NIR tex instructions with texture_index N,
 *    sampler_index N and no deref sources. LD (txf) uses no sampler; Valhall's TEX_FETCH still needs a valid sampler
 *    descriptor, at sampler index 0 (the driver keeps one there, as Mesa's panfrost does).
 *  - Vertex input vN (N < 16) is the generic attribute VERT_ATTRIB_GENERIC0 + N; the attribute table index is N (not
 *    a packed index). Its type (float, sint, uint) comes from the input signature. SV_VertexID is the hardware vertex
 *    index minus load_first_vertex, SV_InstanceID the hardware instance index minus load_base_instance (w64gpucc
 *    turns both into per-draw FAU words, see w64gpucc.h).
 *  - VS outputs and PS inputs are matched by signature element (semantic name, case-insensitive, and index), each
 *    element its own varying VARYING_SLOT_VAR0 + slot (components from its first mask bit): the slot comes from the
 *    caller's map (w64dxbc_nir_options.varyings), else the lowest free slot in signature order. SV_Position output is
 *    VARYING_SLOT_POS; SV_Position input of a PS is the fragment coordinate (x, y at the pixel centre, z depth,
 *    w = clip-space w as D3D defines it). Interpolation comes from DCL_INPUT_PS (constant, linear, noperspective,
 *    centroid, sample variants); integer elements are always flat. SV_IsFrontFace, SV_PrimitiveID, SV_SampleIndex
 *    are system values.
 *  - PS output oN (SV_Target N, N < 8) is FRAG_RESULT_DATA0 + N with the signature's type; oDepth is
 *    FRAG_RESULT_DEPTH; oMask is FRAG_RESULT_SAMPLE_MASK.
 *  - Library functions (lib_4_0, program type 0xFFF0, as dwmcore links with the function linking graph) have no
 *    signatures: w64dxbc can translate one as a stand-alone pixel shader (W64DXBC_LIBRARY_AS_PS) for testing, vN
 *    being varyings by register and oN colour outputs.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef W64DXBC_H
#define W64DXBC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

struct nir_shader;

enum w64dxbc_result {
   W64DXBC_OK = 0,
   W64DXBC_ERROR_FORMAT = -1,      /* malformed container or token stream */
   W64DXBC_ERROR_UNSUPPORTED = -2, /* valid, but not handled (the message names the opcode or feature) */
   W64DXBC_ERROR_INTERNAL = -3,    /* out of memory, compiler failure */
};

/* D3D10_SB_TOKENIZED_PROGRAM_TYPE (the high 16 bits of the version token) */
enum w64dxbc_program_type {
   W64DXBC_PIXEL = 0,
   W64DXBC_VERTEX = 1,
   W64DXBC_GEOMETRY = 2,
   W64DXBC_HULL = 3,
   W64DXBC_DOMAIN = 4,
   W64DXBC_COMPUTE = 5,
   W64DXBC_LIBRARY = 0xfff0,
};

/* D3D10_SB_OPCODE_TYPE values used by name in the translator (all of them have names, w64dxbc_opcode_name) */
enum w64dxbc_opcode {
   W64DXBC_OP_ADD = 0, W64DXBC_OP_AND = 1, W64DXBC_OP_BREAK = 2, W64DXBC_OP_BREAKC = 3, W64DXBC_OP_CALL = 4,
   W64DXBC_OP_CALLC = 5, W64DXBC_OP_CASE = 6, W64DXBC_OP_CONTINUE = 7, W64DXBC_OP_CONTINUEC = 8, W64DXBC_OP_CUT = 9,
   W64DXBC_OP_DEFAULT = 10, W64DXBC_OP_DERIV_RTX = 11, W64DXBC_OP_DERIV_RTY = 12, W64DXBC_OP_DISCARD = 13,
   W64DXBC_OP_DIV = 14, W64DXBC_OP_DP2 = 15, W64DXBC_OP_DP3 = 16, W64DXBC_OP_DP4 = 17, W64DXBC_OP_ELSE = 18,
   W64DXBC_OP_EMIT = 19, W64DXBC_OP_EMITTHENCUT = 20, W64DXBC_OP_ENDIF = 21, W64DXBC_OP_ENDLOOP = 22,
   W64DXBC_OP_ENDSWITCH = 23, W64DXBC_OP_EQ = 24, W64DXBC_OP_EXP = 25, W64DXBC_OP_FRC = 26, W64DXBC_OP_FTOI = 27,
   W64DXBC_OP_FTOU = 28, W64DXBC_OP_GE = 29, W64DXBC_OP_IADD = 30, W64DXBC_OP_IF = 31, W64DXBC_OP_IEQ = 32,
   W64DXBC_OP_IGE = 33, W64DXBC_OP_ILT = 34, W64DXBC_OP_IMAD = 35, W64DXBC_OP_IMAX = 36, W64DXBC_OP_IMIN = 37,
   W64DXBC_OP_IMUL = 38, W64DXBC_OP_INE = 39, W64DXBC_OP_INEG = 40, W64DXBC_OP_ISHL = 41, W64DXBC_OP_ISHR = 42,
   W64DXBC_OP_ITOF = 43, W64DXBC_OP_LABEL = 44, W64DXBC_OP_LD = 45, W64DXBC_OP_LD_MS = 46, W64DXBC_OP_LOG = 47,
   W64DXBC_OP_LOOP = 48, W64DXBC_OP_LT = 49, W64DXBC_OP_MAD = 50, W64DXBC_OP_MIN = 51, W64DXBC_OP_MAX = 52,
   W64DXBC_OP_CUSTOMDATA = 53, W64DXBC_OP_MOV = 54, W64DXBC_OP_MOVC = 55, W64DXBC_OP_MUL = 56, W64DXBC_OP_NE = 57,
   W64DXBC_OP_NOP = 58, W64DXBC_OP_NOT = 59, W64DXBC_OP_OR = 60, W64DXBC_OP_RESINFO = 61, W64DXBC_OP_RET = 62,
   W64DXBC_OP_RETC = 63, W64DXBC_OP_ROUND_NE = 64, W64DXBC_OP_ROUND_NI = 65, W64DXBC_OP_ROUND_PI = 66,
   W64DXBC_OP_ROUND_Z = 67, W64DXBC_OP_RSQ = 68, W64DXBC_OP_SAMPLE = 69, W64DXBC_OP_SAMPLE_C = 70,
   W64DXBC_OP_SAMPLE_C_LZ = 71, W64DXBC_OP_SAMPLE_L = 72, W64DXBC_OP_SAMPLE_D = 73, W64DXBC_OP_SAMPLE_B = 74,
   W64DXBC_OP_SQRT = 75, W64DXBC_OP_SWITCH = 76, W64DXBC_OP_SINCOS = 77, W64DXBC_OP_UDIV = 78, W64DXBC_OP_ULT = 79,
   W64DXBC_OP_UGE = 80, W64DXBC_OP_UMUL = 81, W64DXBC_OP_UMAD = 82, W64DXBC_OP_UMAX = 83, W64DXBC_OP_UMIN = 84,
   W64DXBC_OP_USHR = 85, W64DXBC_OP_UTOF = 86, W64DXBC_OP_XOR = 87, W64DXBC_OP_DCL_RESOURCE = 88,
   W64DXBC_OP_DCL_CONSTANT_BUFFER = 89, W64DXBC_OP_DCL_SAMPLER = 90, W64DXBC_OP_DCL_INDEX_RANGE = 91,
   W64DXBC_OP_DCL_GS_OUTPUT_PRIMITIVE_TOPOLOGY = 92, W64DXBC_OP_DCL_GS_INPUT_PRIMITIVE = 93,
   W64DXBC_OP_DCL_MAX_OUTPUT_VERTEX_COUNT = 94, W64DXBC_OP_DCL_INPUT = 95, W64DXBC_OP_DCL_INPUT_SGV = 96,
   W64DXBC_OP_DCL_INPUT_SIV = 97, W64DXBC_OP_DCL_INPUT_PS = 98, W64DXBC_OP_DCL_INPUT_PS_SGV = 99,
   W64DXBC_OP_DCL_INPUT_PS_SIV = 100, W64DXBC_OP_DCL_OUTPUT = 101, W64DXBC_OP_DCL_OUTPUT_SGV = 102,
   W64DXBC_OP_DCL_OUTPUT_SIV = 103, W64DXBC_OP_DCL_TEMPS = 104, W64DXBC_OP_DCL_INDEXABLE_TEMP = 105,
   W64DXBC_OP_DCL_GLOBAL_FLAGS = 106,
   W64DXBC_OP_LOD = 108, W64DXBC_OP_GATHER4 = 109, W64DXBC_OP_SAMPLE_POS = 110, W64DXBC_OP_SAMPLE_INFO = 111,
   W64DXBC_OP_DERIV_RTX_COARSE = 122, W64DXBC_OP_DERIV_RTX_FINE = 123, W64DXBC_OP_DERIV_RTY_COARSE = 124,
   W64DXBC_OP_DERIV_RTY_FINE = 125, W64DXBC_OP_RCP = 129, W64DXBC_OP_F32TOF16 = 130, W64DXBC_OP_F16TOF32 = 131,
   W64DXBC_OP_COUNTBITS = 134, W64DXBC_OP_FIRSTBIT_HI = 135, W64DXBC_OP_FIRSTBIT_LO = 136,
   W64DXBC_OP_FIRSTBIT_SHI = 137, W64DXBC_OP_UBFE = 138, W64DXBC_OP_IBFE = 139, W64DXBC_OP_BFI = 140,
   W64DXBC_OP_BFREV = 141, W64DXBC_OP_SWAPC = 142,
   W64DXBC_OP_COUNT = 218,
};

/* D3D10_SB_OPERAND_TYPE values the translator handles */
enum w64dxbc_operand_type {
   W64DXBC_OPERAND_TEMP = 0,
   W64DXBC_OPERAND_INPUT = 1,
   W64DXBC_OPERAND_OUTPUT = 2,
   W64DXBC_OPERAND_INDEXABLE_TEMP = 3,
   W64DXBC_OPERAND_IMMEDIATE32 = 4,
   W64DXBC_OPERAND_IMMEDIATE64 = 5,
   W64DXBC_OPERAND_SAMPLER = 6,
   W64DXBC_OPERAND_RESOURCE = 7,
   W64DXBC_OPERAND_CONSTANT_BUFFER = 8,
   W64DXBC_OPERAND_IMMEDIATE_CONSTANT_BUFFER = 9,
   W64DXBC_OPERAND_LABEL = 10,
   W64DXBC_OPERAND_INPUT_PRIMITIVEID = 11,
   W64DXBC_OPERAND_OUTPUT_DEPTH = 12,
   W64DXBC_OPERAND_NULL = 13,
   W64DXBC_OPERAND_OUTPUT_COVERAGE_MASK = 15,
};

/* D3D10_SB_NAME (system values in SIV/SGV declarations; signatures use the same numbers below 64, and 64 = target,
 * 65 = depth, 66 = coverage) */
enum w64dxbc_name {
   W64DXBC_NAME_UNDEFINED = 0,
   W64DXBC_NAME_POSITION = 1,
   W64DXBC_NAME_CLIP_DISTANCE = 2,
   W64DXBC_NAME_CULL_DISTANCE = 3,
   W64DXBC_NAME_RENDER_TARGET_ARRAY_INDEX = 4,
   W64DXBC_NAME_VIEWPORT_ARRAY_INDEX = 5,
   W64DXBC_NAME_VERTEX_ID = 6,
   W64DXBC_NAME_PRIMITIVE_ID = 7,
   W64DXBC_NAME_INSTANCE_ID = 8,
   W64DXBC_NAME_IS_FRONT_FACE = 9,
   W64DXBC_NAME_SAMPLE_INDEX = 10,
   W64DXBC_NAME_TARGET = 64,
   W64DXBC_NAME_DEPTH = 65,
   W64DXBC_NAME_COVERAGE = 66,
};

/* -- container and signatures ------------------------------------------------------------------------------------ */

#define W64DXBC_MAX_SIGNATURE 64

struct w64dxbc_signature_element {
   const char *name;           /* NUL-terminated, inside the blob */
   uint32_t semantic_index;
   uint32_t system_value;      /* D3D_NAME */
   uint32_t component_type;    /* 0 unknown, 1 uint32, 2 sint32, 3 float32 */
   uint32_t reg;
   uint32_t stream;            /* OSG5/ISG1/OSG1 only */
   uint32_t min_precision;     /* ISG1/OSG1 only */
   uint8_t mask;               /* components the element occupies */
   uint8_t rw_mask;            /* inputs: components the shader reads; outputs: components NOT always written */
};

struct w64dxbc_signature {
   unsigned count;
   struct w64dxbc_signature_element elements[W64DXBC_MAX_SIGNATURE];
};

struct w64dxbc_container {
   const uint8_t *code;      /* the SHDR/SHEX chunk's tokens (version token first), unaligned; NULL for a library */
   uint32_t num_tokens;      /* from the length token, checked against the chunk size */
   uint32_t version;         /* version token */
   unsigned program_type;    /* enum w64dxbc_program_type */
   unsigned major, minor;
   bool has_isgn, has_osgn;  /* ISGN/ISG1 and OSGN/OSG1/OSG5 present */
   bool is_library_container; /* LIBH/LIBF chunks: a function library, no program of its own */
   struct w64dxbc_signature isgn, osgn;
};

/* Parses blob (size bytes; it must stay valid while c is used, the names point into it). Returns W64DXBC_OK or an
 * error with a message in error (if non-NULL). */
int w64dxbc_parse(const void *blob, size_t size, struct w64dxbc_container *c, char *error, size_t error_size);

/* -- instructions ------------------------------------------------------------------------------------------------ */

#define W64DXBC_MAX_OPERANDS 8
#define W64DXBC_MAX_RELATIVE 8

struct w64dxbc_index {
   uint8_t rep;     /* D3D10_SB_OPERAND_INDEX_REPRESENTATION: 0 imm32, 1 imm64, 2 relative, 3 imm32 + relative,
                     * 4 imm64 + relative */
   int8_t rel;      /* relative operand (w64dxbc_instr.rel[]), -1 if none */
   uint32_t imm;
};

struct w64dxbc_operand {
   uint32_t type;          /* enum w64dxbc_operand_type */
   uint8_t num_components; /* 0, 1 or 4 */
   uint8_t sel_mode;       /* 0 mask, 1 swizzle, 2 select_1 (4-component operands) */
   uint8_t mask;           /* write mask (mask mode; 0x1 for a 1-component operand) */
   uint8_t swizzle[4];     /* source component read for each of x y z w (identity for mask mode, replicated for
                            * select_1 and 1-component operands) */
   uint8_t modifier;       /* 0 none, 1 neg, 2 abs, 3 abs then neg */
   uint8_t min_precision;
   uint8_t index_dim;      /* 0..3 */
   struct w64dxbc_index index[3];
   uint32_t imm[4];        /* IMMEDIATE32 values (1 or 4 components) */
};

struct w64dxbc_instr {
   uint32_t opcode;       /* enum w64dxbc_opcode */
   uint32_t token;        /* the opcode token */
   uint32_t offset;       /* dword offset in the program */
   uint32_t length;       /* dwords, the opcode token included */
   bool saturate, test_nz, precise;
   int8_t texel_offset[3]; /* SAMPLE_CONTROLS extended token (aoffimmi) */
   uint8_t num_operands;
   struct w64dxbc_operand op[W64DXBC_MAX_OPERANDS];
   uint8_t num_rel;
   struct w64dxbc_operand rel[W64DXBC_MAX_RELATIVE]; /* operands of relative indices */
   const uint8_t *extra;  /* declarations: the dwords after the operand (system value name, return types, counts,
                           * custom data payload) */
   uint32_t extra_count;
};

/* True for declaration opcodes (and custom data). */
bool w64dxbc_is_declaration(uint32_t opcode);

/* Decodes the instruction at dword *pos of c's program (start at 2, after the version and length tokens), advances
 * *pos. Returns W64DXBC_OK, or an error (message in error). */
int w64dxbc_decode(const struct w64dxbc_container *c, uint32_t *pos, struct w64dxbc_instr *in, char *error,
                   size_t error_size);

/* "MOV", "DCL_TEMPS", ..., or "OPCODE_<n>". */
const char *w64dxbc_opcode_name(uint32_t opcode);

/* One-line text of an instruction (debugging). */
void w64dxbc_print_instr(FILE *fp, const struct w64dxbc_instr *in);

/* FNV-1a of the upper-cased semantic name: how varying maps name semantics. */
uint32_t w64dxbc_semantic_hash(const char *name);

/* -- translation to NIR ------------------------------------------------------------------------------------------ */

#define W64DXBC_MAX_VARYINGS 32

/* One VS output / PS input signature element and its varying, VARYING_SLOT_VAR0 + slot. */
struct w64dxbc_varying {
   uint32_t name_hash;      /* w64dxbc_semantic_hash */
   uint32_t semantic_index;
   uint32_t slot;
};

enum w64dxbc_flags {
   W64DXBC_LIBRARY_AS_PS = 1u << 0, /* translate a library function as a stand-alone pixel shader */
};

struct w64dxbc_nir_options {
   const void *nir_options;  /* const nir_shader_compiler_options * (w64gpucc_nir_options) */
   /* Fixed element -> slot assignments (a PS gets its VS's map, w64dxbc_nir_info.varyings); elements not in the map
    * take the lowest free slot in signature order. */
   const struct w64dxbc_varying *varyings;
   unsigned varying_count;
   unsigned flags;           /* enum w64dxbc_flags */
};

/* What the shader uses, for the driver's bindings. */
struct w64dxbc_nir_info {
   unsigned program_type;    /* as translated (a library as PS reads W64DXBC_PIXEL) */
   unsigned instructions;    /* non-declaration instructions */
   uint32_t cb_used;         /* bit N: cbN */
   uint32_t cb_size[16];     /* declared vec4 count of cbN */
   uint64_t textures_used[2]; /* bit N: tN */
   uint32_t samplers_used;   /* bit N: sN */
   uint32_t inputs;          /* VS: bit N: attribute vN read */
   uint32_t outputs;         /* PS: bit N: SV_Target N written */
   uint64_t varyings;        /* VS: gl_varying_slot bits written; PS: read */
   uint32_t flat_varyings, noperspective_varyings, centroid_varyings, sample_varyings; /* PS, bit k: VAR0 + k */
   bool uses_discard, uses_derivatives, writes_depth, writes_sample_mask;
   bool reads_position, reads_front_face, reads_primitive_id, reads_sample_index, reads_vertex_id, reads_instance_id;
   bool early_depth_stencil, refactoring_allowed;  /* DCL_GLOBAL_FLAGS */
   unsigned varying_count;   /* the element -> slot map used (VS: its outputs; PS: its inputs) */
   struct w64dxbc_varying varyings_map[W64DXBC_MAX_VARYINGS];
};

/* Translates an SM4/SM5 vertex or pixel shader to NIR (variables for I/O, lowered by the compile path). On success
 * *nir is a new shader (ralloc; the caller frees it or hands it to the compiler). Returns W64DXBC_OK or an error
 * with a message. Needs the glsl type singletons (w64gpucc_init). */
int w64dxbc_to_nir(const void *blob, size_t size, const struct w64dxbc_nir_options *options, struct nir_shader **nir,
                   struct w64dxbc_nir_info *info, char *error, size_t error_size);

#ifdef __cplusplus
}
#endif
#endif
