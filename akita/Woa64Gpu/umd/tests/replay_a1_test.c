/*
 * replay_a1_test.c: the A1 replay job (a captured dwm frame) on the host.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 *  1. The translations of D3D state: every blend the fixed function can do, evaluated both ways (D3D's equation and
 *     the descriptor's A + B * C) over a grid of colours; samplers, texture and attribute formats through genxml.
 *  2. Captures: a synthetic frame (a clear, an indexed textured quad, a blended strip, draws that must be skipped)
 *     and the frame r152 captured on the phone (its report: state only, no content), with dwmcore's shaders; the
 *     latter twice: as captured (every buffer and texture unknown) and with made-up content in every resource the
 *     UMD would have shadowed. Each job is built as the DLL builds it, checked and loaded as the miniport loads it,
 *     then its command stream is walked: at every RUN_IDVS the registers are followed into the loaded buffers and
 *     every descriptor is checked against the capture (attributes against the vertex bytes the draw's indices
 *     reach, constant buffers, the index buffer, textures row by row, samplers, blend, scissor, viewport words).
 */
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>

#include "w64umd.h"
#include "w64cap.h"
#include "w64rj.h"
#include "w64rj_apply.h"
#include "w64rj_compare.h"
#include "w64gpucc.h"
#include "w64dxbc.h"
#include "genxml/v10_pack.h"

static int gFails;

void w64gpucc_fatal(const char *file, int line, int kind);
void w64gpucc_fatal(const char *file, int line, int kind)
{
    fprintf(stderr, "FAIL: the compiler gave up at %s:%d (kind %d)\n", file, line, kind);
    exit(2);
}

#define CHECK(c, ...) do { if (!(c)) { gFails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__);   \
                                       printf("\n"); } } while (0)

/* ---------------------------------------------------------------------------------------------------------------- */
/* 1. translations                                                                                                   */

static float D3dFactor(ULONG f, const float *s, const float *d, float k, int Ch)
{
    switch (f) {
    case 1: return 0;
    case 2: return 1;
    case 3: return s[Ch];
    case 4: return 1 - s[Ch];
    case 5: return s[3];
    case 6: return 1 - s[3];
    case 7: return d[3];
    case 8: return 1 - d[3];
    case 9: return d[Ch];
    case 10: return 1 - d[Ch];
    case 14: return k;
    case 15: return 1 - k;
    default: return NAN;
    }
}

static float D3dBlend(ULONG Sf, ULONG Df, ULONG Op, const float *s, const float *d, float k, int Ch)
{
    float a = s[Ch] * D3dFactor(Sf, s, d, k, Ch), b = d[Ch] * D3dFactor(Df, s, d, k, Ch), r;

    r = Op == 1 ? a + b : Op == 2 ? a - b : b - a;
    return r < 0 ? 0 : r > 1 ? 1 : r;
}

static float MaliBlend(const struct MALI_BLEND_FUNCTION *f, const float *s, const float *d, float k, int Ch)
{
    float A, B, C, r;

    A = f->a == MALI_BLEND_OPERAND_A_SRC ? s[Ch] : f->a == MALI_BLEND_OPERAND_A_DEST ? d[Ch] : 0;
    B = f->b == MALI_BLEND_OPERAND_B_SRC_MINUS_DEST ? s[Ch] - d[Ch] :
        f->b == MALI_BLEND_OPERAND_B_SRC_PLUS_DEST ? s[Ch] + d[Ch] :
        f->b == MALI_BLEND_OPERAND_B_SRC ? s[Ch] : d[Ch];
    switch (f->c) {
    case MALI_BLEND_OPERAND_C_ZERO: C = 0; break;
    case MALI_BLEND_OPERAND_C_SRC: C = s[Ch]; break;
    case MALI_BLEND_OPERAND_C_DEST: C = d[Ch]; break;
    case MALI_BLEND_OPERAND_C_SRC_X_2: C = 2 * s[Ch]; break;
    case MALI_BLEND_OPERAND_C_SRC_ALPHA: C = s[3]; break;
    case MALI_BLEND_OPERAND_C_DEST_ALPHA: C = d[3]; break;
    case MALI_BLEND_OPERAND_C_CONSTANT: C = k; break;
    default: C = NAN;
    }
    if (f->negate_a) A = -A;
    if (f->negate_b) B = -B;
    if (f->invert_c) C = 1 - C;
    r = A + B * C;
    return r < 0 ? 0 : r > 1 ? 1 : r;
}

static W64UMD_BLEND BlendOf(UCHAR En, UCHAR S, UCHAR D, UCHAR Op, UCHAR Sa, UCHAR Da, UCHAR OpA, UCHAR Mask)
{
    W64UMD_BLEND b;

    memset(&b, 0, sizeof(b));
    b.Rt0.Enable = En;
    b.Rt0.Src = S;
    b.Rt0.Dst = D;
    b.Rt0.Op = Op;
    b.Rt0.SrcA = Sa;
    b.Rt0.DstA = Da;
    b.Rt0.OpA = OpA;
    b.Rt0.Mask = Mask;
    return b;
}

static void TestBlend(void)
{
    static const UCHAR F[] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 14, 15 };
    static const float V[] = { 0.0f, 0.2f, 0.5f, 0.85f, 1.0f };
    ULONG Done = 0, Refused = 0, Bad = 0, i, j, Op, x, y, Ch;
    UCHAR Out[16];
    float k4[4] = { 0.25f, 0.25f, 0.25f, 0.25f };

    for (i = 0; i < sizeof(F); i++) {
        for (j = 0; j < sizeof(F); j++) {
            for (Op = 1; Op <= 3; Op++) {
                W64UMD_BLEND b = BlendOf(1, F[i], F[j], (UCHAR)Op, F[i] == 3 || F[i] == 4 || F[i] == 9 ||
                                         F[i] == 10 ? 2 : F[i], F[j] == 3 || F[j] == 4 || F[j] == 9 || F[j] == 10 ?
                                         1 : F[j], (UCHAR)Op, 0xF);
                if (w64u_a1_blend(&b, k4, Out) != 0) {
                    Refused++;
                    continue;
                }
                Done++;
                pan_unpack((const struct mali_blend_packed *)Out, BLEND, u);
                for (x = 0; x < 5; x++) {
                    for (y = 0; y < 5; y++) {
                        float s[4] = { V[x], V[(x + 1) % 5], V[y], V[(x + y) % 5] };
                        float d[4] = { V[y], V[(y + 2) % 5], V[x], V[(y + 3) % 5] };
                        float k = (float)(int)(0.25f * 255 + 0.5f) / 255;
                        for (Ch = 0; Ch < 4; Ch++) {
                            float Want = Ch < 3 ? D3dBlend(b.Rt0.Src, b.Rt0.Dst, Op, s, d, k, Ch)
                                                : D3dBlend(b.Rt0.SrcA, b.Rt0.DstA, Op, s, d, k, Ch);
                            float Got = MaliBlend(Ch < 3 ? &u.equation.rgb : &u.equation.alpha, s, d, k, Ch);
                            if (fabsf(Want - Got) > 1e-5f && Bad++ < 5) {
                                printf("  blend %u/%u op %u ch %u: d3d %f mali %f\n", F[i], F[j], Op, Ch, Want, Got);
                            }
                        }
                    }
                }
                CHECK(u.internal.mode == MALI_BLEND_MODE_FIXED_FUNCTION && u.equation.color_mask == 0xF &&
                      u.internal.fixed_function.num_comps == 4, "blend descriptor fields");
            }
        }
    }
    CHECK(Bad == 0, "%u blend evaluations differ", Bad);
    /* the pairs dwm uses must all be translated */
    {
        static const UCHAR Dwm[][6] = { { 5, 6, 1, 2, 6, 1 }, { 2, 6, 1, 2, 6, 1 }, { 1, 6, 1, 1, 6, 1 },
                                        { 2, 1, 1, 2, 1, 1 } };
        for (i = 0; i < 4; i++) {
            W64UMD_BLEND b = BlendOf(1, Dwm[i][0], Dwm[i][1], Dwm[i][2], Dwm[i][3], Dwm[i][4], Dwm[i][5], 0xF);
            CHECK(w64u_a1_blend(&b, NULL, Out) == 0, "dwm blend %u refused", i);
        }
    }
    /* dwm's class 27 (SRC_ALPHA, INV_SRC_ALPHA, ADD | ONE, INV_SRC_ALPHA, ADD): D + (S - D) * Sa | S + D * (1 - Sa) */
    {
        W64UMD_BLEND b = BlendOf(1, 5, 6, 1, 2, 6, 1, 0xF);
        CHECK(w64u_a1_blend(&b, NULL, Out) == 0, "class 27");
        pan_unpack((const struct mali_blend_packed *)Out, BLEND, u);
        CHECK(u.equation.rgb.a == MALI_BLEND_OPERAND_A_DEST && u.equation.rgb.b == MALI_BLEND_OPERAND_B_SRC_MINUS_DEST &&
              u.equation.rgb.c == MALI_BLEND_OPERAND_C_SRC_ALPHA && !u.equation.rgb.invert_c &&
              !u.equation.rgb.negate_a && !u.equation.rgb.negate_b, "class 27 rgb");
        CHECK(u.equation.alpha.a == MALI_BLEND_OPERAND_A_SRC && u.equation.alpha.b == MALI_BLEND_OPERAND_B_DEST &&
              u.equation.alpha.c == MALI_BLEND_OPERAND_C_SRC_ALPHA && u.equation.alpha.invert_c, "class 27 alpha");
        CHECK(u.load_destination && u.round_to_fb_precision && u.enable, "class 27 flags");
    }
    /* off: opaque; a partial mask: the fixed function replacing with the mask; no channel: off */
    {
        W64UMD_BLEND b = BlendOf(0, 2, 1, 1, 2, 1, 1, 0xF);
        CHECK(w64u_a1_blend(&b, NULL, Out) == 0, "off");
        {
            pan_unpack((const struct mali_blend_packed *)Out, BLEND, u);
            CHECK(u.internal.mode == MALI_BLEND_MODE_OPAQUE && !u.load_destination, "off: opaque");
        }
        b.Rt0.Mask = 0x7;
        CHECK(w64u_a1_blend(&b, NULL, Out) == 0, "rgb only");
        {
            pan_unpack((const struct mali_blend_packed *)Out, BLEND, u);
            CHECK(u.internal.mode == MALI_BLEND_MODE_FIXED_FUNCTION && u.load_destination &&
                  u.equation.color_mask == 7 && u.equation.rgb.a == MALI_BLEND_OPERAND_A_SRC &&
                  u.equation.rgb.c == MALI_BLEND_OPERAND_C_ZERO, "rgb only: replace under a mask");
        }
        b.Rt0.Mask = 0;
        CHECK(w64u_a1_blend(&b, NULL, Out) == 0, "no channel");
        {
            pan_unpack((const struct mali_blend_packed *)Out, BLEND, u);
            CHECK(u.internal.mode == MALI_BLEND_MODE_OFF, "no channel: off");
        }
        CHECK(w64u_a1_blend(NULL, NULL, Out) == 0, "default");
        {
            pan_unpack((const struct mali_blend_packed *)Out, BLEND, u);
            CHECK(u.internal.mode == MALI_BLEND_MODE_OPAQUE, "default: opaque");
        }
    }
    /* refused: MIN/MAX, SRC1, SRC_ALPHA_SAT, a non-uniform constant, logic, alpha to coverage */
    {
        W64UMD_BLEND b = BlendOf(1, 2, 2, 4, 2, 2, 1, 0xF);
        float k[4] = { 0.1f, 0.2f, 0.3f, 0.4f };
        CHECK(w64u_a1_blend(&b, NULL, Out) == W64RJ_W_BLEND, "MIN");
        b = BlendOf(1, 16, 6, 1, 2, 6, 1, 0xF);
        CHECK(w64u_a1_blend(&b, NULL, Out) == W64RJ_W_BLEND, "SRC1");
        b = BlendOf(1, 11, 6, 1, 2, 6, 1, 0xF);
        CHECK(w64u_a1_blend(&b, NULL, Out) == W64RJ_W_BLEND, "SRC_ALPHA_SAT");
        b = BlendOf(1, 14, 15, 1, 2, 1, 1, 0xF);
        CHECK(w64u_a1_blend(&b, k, Out) == W64RJ_W_BLEND, "a colour constant");
        k[1] = k[2] = k[3] = k[0];
        CHECK(w64u_a1_blend(&b, k, Out) == 0, "a grey constant");
        b = BlendOf(1, 5, 6, 1, 2, 6, 1, 0xF);
        b.AlphaToCoverage = 1;
        CHECK(w64u_a1_blend(&b, NULL, Out) == W64RJ_W_BLEND, "alpha to coverage");
    }
    printf("blend: %u function pairs translated and evaluated equal to D3D's over 25 colour pairs, %u refused\n", Done,
           Refused);
}

static void TestSampler(void)
{
    W64UMD_SAMPLER s;
    UCHAR Out[32];
    int Approx;

    memset(&s, 0, sizeof(s));
    s.Filter = 0x15;                                    /* MIN_MAG_MIP_LINEAR */
    s.U = 3; s.V = 1; s.W = 2;
    s.MaxLod = 3.402823466e+38f;
    s.Border[3] = 1.0f;
    w64u_a1_sampler(&s, Out, &Approx);
    {
        pan_unpack((const struct mali_sampler_packed *)Out, SAMPLER, u);
        CHECK(!u.minify_nearest && !u.magnify_nearest && u.mipmap_mode == MALI_MIPMAP_MODE_TRILINEAR &&
              u.wrap_mode_s == MALI_WRAP_MODE_CLAMP_TO_EDGE && u.wrap_mode_t == MALI_WRAP_MODE_REPEAT &&
              u.wrap_mode_r == MALI_WRAP_MODE_MIRRORED_REPEAT && u.normalized_coordinates && !Approx &&
              u.border_color_a == 0x3f800000 && u.maximum_lod > 15.0f && u.minimum_lod == 0,
              "linear sampler: min %d mag %d mip %d wrap %d/%d/%d lod %f..%f", u.minify_nearest, u.magnify_nearest,
              u.mipmap_mode, u.wrap_mode_s, u.wrap_mode_t, u.wrap_mode_r, u.minimum_lod, u.maximum_lod);
    }
    s.Filter = 0;                                       /* MIN_MAG_MIP_POINT */
    s.U = 4; s.V = 5;
    w64u_a1_sampler(&s, Out, &Approx);
    {
        pan_unpack((const struct mali_sampler_packed *)Out, SAMPLER, u);
        CHECK(u.minify_nearest && u.magnify_nearest && u.mipmap_mode == MALI_MIPMAP_MODE_NEAREST &&
              u.wrap_mode_s == MALI_WRAP_MODE_CLAMP_TO_BORDER &&
              u.wrap_mode_t == MALI_WRAP_MODE_MIRRORED_CLAMP_TO_EDGE, "point sampler");
    }
    s.Filter = 0x14;                                    /* MIN_MAG_LINEAR_MIP_POINT */
    w64u_a1_sampler(&s, Out, &Approx);
    {
        pan_unpack((const struct mali_sampler_packed *)Out, SAMPLER, u);
        CHECK(!u.minify_nearest && !u.magnify_nearest && u.mipmap_mode == MALI_MIPMAP_MODE_NEAREST, "mip point");
    }
    s.Filter = 0x95;                                    /* COMPARISON_MIN_MAG_MIP_LINEAR, LESS */
    s.Compare = 2;
    w64u_a1_sampler(&s, Out, &Approx);
    {
        pan_unpack((const struct mali_sampler_packed *)Out, SAMPLER, u);
        CHECK(u.compare_function == MALI_FUNC_LESS, "comparison");
    }
    s.Filter = 0x55;                                    /* ANISOTROPIC */
    w64u_a1_sampler(&s, Out, &Approx);
    CHECK(Approx, "anisotropic: approximate");
    w64u_a1_sampler(NULL, Out, &Approx);
    {
        pan_unpack((const struct mali_sampler_packed *)Out, SAMPLER, u);
        CHECK(!u.minify_nearest && u.wrap_mode_s == MALI_WRAP_MODE_CLAMP_TO_EDGE, "the default sampler");
    }
    printf("samplers: filters, address modes, comparison, border, defaults\n");
}

static void TestFormats(void)
{
    static const struct { ULONG Dxgi, Mali, Order, Bytes; } T[] = {
        { 87, MALI_RGBA8_UNORM, MALI_RGB_COMPONENT_ORDER_BGRA, 4 }, { 88, MALI_RGBA8_UNORM, MALI_RGB_COMPONENT_ORDER_BGR1, 4 },
        { 28, MALI_RGBA8_UNORM, MALI_RGB_COMPONENT_ORDER_RGBA, 4 }, { 61, MALI_R8_UNORM, MALI_RGB_COMPONENT_ORDER_RGB1, 1 },
        { 49, MALI_RG8_UNORM, MALI_RGB_COMPONENT_ORDER_RGB1, 2 }, { 10, MALI_RGBA16F, MALI_RGB_COMPONENT_ORDER_RGBA, 8 },
        { 2, MALI_RGBA32F, MALI_RGB_COMPONENT_ORDER_RGBA, 16 }, { 41, MALI_R32F, MALI_RGB_COMPONENT_ORDER_RGB1, 4 },
        { 54, MALI_R16F, MALI_RGB_COMPONENT_ORDER_RGB1, 2 },
    }, A[] = {
        { 6, MALI_RGB32F, MALI_RGB_COMPONENT_ORDER_RGB1, 12 }, { 16, MALI_RG32F, MALI_RGB_COMPONENT_ORDER_RGB1, 8 },
        { 28, MALI_RGBA8_UNORM, MALI_RGB_COMPONENT_ORDER_RGBA, 4 }, { 2, MALI_RGBA32F, MALI_RGB_COMPONENT_ORDER_RGBA, 16 },
        { 31, MALI_RGBA8_SNORM, MALI_RGB_COMPONENT_ORDER_RGBA, 4 }, { 34, MALI_RG16F, MALI_RGB_COMPONENT_ORDER_RGB1, 4 },
        { 35, MALI_RG16_UNORM, MALI_RGB_COMPONENT_ORDER_RGB1, 4 }, { 42, MALI_R32UI, MALI_RGB_COMPONENT_ORDER_RGB1, 4 },
        { 30, MALI_RGBA8UI, MALI_RGB_COMPONENT_ORDER_RGBA, 4 }, { 11, MALI_RGBA16_UNORM, MALI_RGB_COMPONENT_ORDER_RGBA, 8 },
    };
    ULONG i, b, f;

    for (i = 0; i < sizeof(T) / sizeof(T[0]); i++) {
        f = w64u_a1_texture_format(T[i].Dxgi, &b);
        CHECK(f == (T[i].Mali << 12 | T[i].Order) && b == T[i].Bytes && b == w64c_format_bytes(T[i].Dxgi),
              "texture format %u: %x/%u", T[i].Dxgi, f, b);
    }
    f = w64u_a1_texture_format(91, &b);
    CHECK(f == (MALI_RGBA8_UNORM << 12 | MALI_RGB_COMPONENT_ORDER_BGRA | 1u << 20), "sRGB");
    CHECK(w64u_a1_texture_format(65, &b) == 0 && w64u_a1_texture_format(71, &b) == 0, "A8, BC1 not handled");
    for (i = 0; i < sizeof(A) / sizeof(A[0]); i++) {
        f = w64u_a1_attribute_format(A[i].Dxgi, &b);
        CHECK(f == (A[i].Mali << 12 | A[i].Order) && b == A[i].Bytes, "attribute format %u: %x/%u", A[i].Dxgi, f, b);
    }
    printf("formats: %zu texture, %zu attribute\n", sizeof(T) / sizeof(T[0]), sizeof(A) / sizeof(A[0]));
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* 2. captures                                                                                                       */

static W64U_JOB *JobOf(const void *Blob, size_t Size)
{
    struct w64dxbc_container c;
    W64U_JOB *j;
    unsigned i;
    char Why[128];

    if (w64dxbc_parse(Blob, Size, &c, Why, sizeof(Why)) != 0 || c.code == NULL ||
        (c.program_type != 0 && c.program_type != 1) || c.isgn.count > W64U_SIG_MAX || c.osgn.count > W64U_SIG_MAX) {
        return NULL;
    }
    j = calloc(1, offsetof(W64U_JOB, Code) + (size_t)c.num_tokens * 4);
    j->Stage = c.program_type;
    j->Tokens = c.num_tokens;
    memcpy(j->Code, c.code, (size_t)c.num_tokens * 4);
    j->Inputs = c.isgn.count;
    j->Outputs = c.osgn.count;
    for (i = 0; i < c.isgn.count + c.osgn.count; i++) {
        const struct w64dxbc_signature_element *e = i < c.isgn.count ? &c.isgn.elements[i] :
                                                                         &c.osgn.elements[i - c.isgn.count];
        W64D_SIGENTRY *d = i < c.isgn.count ? &j->In[i] : &j->Out[i - c.isgn.count];
        d->SystemValue = e->system_value >= 64 ? 0 : e->system_value;
        d->Register = e->reg;
        d->Mask = e->mask;
        d->RegisterComponentType = e->component_type;
        d->MinPrecision = e->min_precision;
    }
    return j;
}

/* -- stand-ins for the shaders dwm links at run time (its pixel shaders and some vertex shaders are made by the
      runtime's function linking from dwmcore's shader libraries, so no blob holds them): the same stage and
      signature sizes, reading what such a shader reads (constant buffer 0, texture 0 through sampler 0, varyings) -- */

typedef struct ASM {
    ULONG t[256];
    ULONG n, start;
} ASM;

#define T_TEMP 0
#define T_INPUT 1
#define T_OUTPUT 2
#define T_IMM 4
#define T_SAMPLER 6
#define T_RESOURCE 7
#define T_CB 8
#define XYZW (0 | 1 << 2 | 2 << 4 | 3 << 6)
#define XYXY (0 | 1 << 2 | 0 << 4 | 1 << 6)
#define ZWZW (2 | 3 << 2 | 2 << 4 | 3 << 6)

static void AOp(ASM *p, ULONG Op, ULONG Flags) { p->start = p->n; p->t[p->n++] = Op | Flags; }
static void AEnd(ASM *p) { p->t[p->start] |= (p->n - p->start) << 24; }
static void AW(ASM *p, ULONG w) { p->t[p->n++] = w; }
static void ADst(ASM *p, ULONG Type, ULONG Reg, ULONG Mask) { AW(p, 2 | Mask << 4 | Type << 12 | 1u << 20); AW(p, Reg); }
static void ASrc(ASM *p, ULONG Type, ULONG Reg, ULONG Swz) { AW(p, 2 | 1u << 2 | Swz << 4 | Type << 12 | 1u << 20); AW(p, Reg); }
static void ACb(ASM *p, ULONG Slot, ULONG El, ULONG Swz)
{
    AW(p, 2 | 1u << 2 | Swz << 4 | T_CB << 12 | 2u << 20);
    AW(p, Slot);
    AW(p, El);
}
static void AImm(ASM *p, float x, float y, float z, float w)
{
    ULONG u[4];

    memcpy(&u[0], &x, 4);
    memcpy(&u[1], &y, 4);
    memcpy(&u[2], &z, 4);
    memcpy(&u[3], &w, 4);
    AW(p, 2 | T_IMM << 12);
    AW(p, u[0]); AW(p, u[1]); AW(p, u[2]); AW(p, u[3]);
}

static W64U_JOB *StandIn(ULONG Stage, ULONG Inputs, ULONG Outputs)
{
    ASM a;
    W64U_JOB *j;
    ULONG i;

    memset(&a, 0, sizeof(a));
    AOp(&a, W64DXBC_OP_DCL_CONSTANT_BUFFER, 0);
    ACb(&a, 0, 2, XYZW);
    AEnd(&a);
    if (Stage == 1) {
        for (i = 0; i < Inputs; i++) {
            AOp(&a, W64DXBC_OP_DCL_INPUT, 0); ADst(&a, T_INPUT, i, i == 0 ? 0x7 : i == 1 ? 0xf : 0x3); AEnd(&a);
        }
        AOp(&a, W64DXBC_OP_DCL_OUTPUT_SIV, 0); ADst(&a, T_OUTPUT, 0, 0xf); AW(&a, 1); AEnd(&a);
        for (i = 1; i < Outputs; i++) {
            AOp(&a, W64DXBC_OP_DCL_OUTPUT, 0); ADst(&a, T_OUTPUT, i, 0xf); AEnd(&a);
        }
        /* o0 = (v0.xy * cb0[0].xy + cb0[0].zw, 0.5, 1); o(k) = v(k) */
        AOp(&a, W64DXBC_OP_MAD, 0); ADst(&a, T_OUTPUT, 0, 0x3); ASrc(&a, T_INPUT, 0, XYZW); ACb(&a, 0, 0, XYZW);
        ACb(&a, 0, 0, ZWZW); AEnd(&a);
        AOp(&a, W64DXBC_OP_MOV, 0); ADst(&a, T_OUTPUT, 0, 0xc); AImm(&a, 0, 0, 0.5f, 1); AEnd(&a);
        for (i = 1; i < Outputs; i++) {
            AOp(&a, W64DXBC_OP_MOV, 0); ADst(&a, T_OUTPUT, i, 0xf);
            ASrc(&a, T_INPUT, i < Inputs ? i : Inputs - 1, XYZW); AEnd(&a);
        }
    } else {
        AOp(&a, W64DXBC_OP_DCL_SAMPLER, 0); AW(&a, T_SAMPLER << 12 | 1u << 20); AW(&a, 0); AEnd(&a);
        AOp(&a, W64DXBC_OP_DCL_RESOURCE, 3u << 11); AW(&a, T_RESOURCE << 12 | 1u << 20); AW(&a, 0); AW(&a, 0x5555);
        AEnd(&a);
        AOp(&a, W64DXBC_OP_DCL_INPUT_PS_SIV, 4u << 11); ADst(&a, T_INPUT, 0, 0xf); AW(&a, 1); AEnd(&a);
        for (i = 1; i < Inputs; i++) {
            AOp(&a, W64DXBC_OP_DCL_INPUT_PS, 2u << 11); ADst(&a, T_INPUT, i, 0xf); AEnd(&a);
        }
        AOp(&a, W64DXBC_OP_DCL_OUTPUT, 0); ADst(&a, T_OUTPUT, 0, 0xf); AEnd(&a);
        AOp(&a, W64DXBC_OP_DCL_TEMPS, 0); AW(&a, 1); AEnd(&a);
        /* r0 = sample(t0, s0, v(last).xy) * cb0[0]; o0 = r0 * v1 (when there are colours) */
        AOp(&a, W64DXBC_OP_SAMPLE, 0); ADst(&a, T_TEMP, 0, 0xf); ASrc(&a, T_INPUT, Inputs - 1, XYXY);
        ASrc(&a, T_RESOURCE, 0, XYZW); AW(&a, T_SAMPLER << 12 | 1u << 20); AW(&a, 0); AEnd(&a);
        AOp(&a, W64DXBC_OP_MUL, 0); ADst(&a, T_TEMP, 0, 0xf); ASrc(&a, T_TEMP, 0, XYZW); ACb(&a, 0, 0, XYZW); AEnd(&a);
        AOp(&a, W64DXBC_OP_MUL, 0); ADst(&a, T_OUTPUT, 0, 0xf); ASrc(&a, T_TEMP, 0, XYZW);
        ASrc(&a, Inputs > 2 ? T_INPUT : T_TEMP, Inputs > 2 ? 1 : 0, XYZW); AEnd(&a);
    }
    AOp(&a, W64DXBC_OP_RET, 0); AEnd(&a);
    j = calloc(1, offsetof(W64U_JOB, Code) + (size_t)(a.n + 2) * 4);
    j->Stage = Stage;
    j->Tokens = a.n + 2;
    j->Code[0] = Stage << 16 | 0x40;
    j->Code[1] = a.n + 2;
    memcpy(j->Code + 2, a.t, a.n * 4);
    j->Inputs = Inputs;
    j->Outputs = Outputs;
    for (i = 0; i < Inputs; i++) {
        j->In[i].Register = i;
        j->In[i].Mask = Stage == 1 ? (i == 0 ? 0x7 : i == 1 ? 0xf : 0x3) : 0xf;
        j->In[i].SystemValue = Stage == 0 && i == 0 ? 1 : 0;
        j->In[i].RegisterComponentType = 3;
    }
    for (i = 0; i < Outputs; i++) {
        j->Out[i].Register = i;
        j->Out[i].Mask = 0xf;
        j->Out[i].SystemValue = Stage == 1 && i == 0 ? 1 : 0;
        j->Out[i].RegisterComponentType = 3;
    }
    return j;
}

#define NBLOBS 256
static W64U_JOB *gBlob[NBLOBS];
static ULONG gNBlob;

static void LoadBlobs(const char *Dir)
{
    DIR *d = opendir(Dir);
    struct dirent *de;

    while (d != NULL && (de = readdir(d)) != NULL && gNBlob < NBLOBS) {
        char Path[1024];
        FILE *f;
        long n;
        void *b;
        if (strstr(de->d_name, ".dxbc") == NULL) {
            continue;
        }
        snprintf(Path, sizeof(Path), "%s/%s", Dir, de->d_name);
        f = fopen(Path, "rb");
        if (f == NULL) {
            continue;
        }
        fseek(f, 0, SEEK_END);
        n = ftell(f);
        fseek(f, 0, SEEK_SET);
        b = malloc(n);
        if (fread(b, 1, n, f) == (size_t)n) {
            W64U_JOB *j = JobOf(b, n);
            if (j != NULL) {
                gBlob[gNBlob++] = j;
            }
        }
        free(b);
        fclose(f);
    }
    if (d != NULL) {
        closedir(d);
    }
}

/* the blob of a census shader: the same version, token count and signature sizes, and one such blob only */
static const W64U_JOB *BlobOf(const W64UMD_SHADER *s, int *Unique)
{
    const W64U_JOB *Found = NULL;
    ULONG i, n = 0;

    for (i = 0; i < gNBlob; i++) {
        const W64U_JOB *j = gBlob[i];
        if (j->Tokens == s->Tokens && j->Code[0] == s->Version && j->Inputs == s->Inputs &&
            j->Outputs == s->Outputs) {
            if (Found == NULL || memcmp(Found->Code, j->Code, j->Tokens * 4) != 0) {
                n++;
            }
            Found = Found != NULL ? Found : j;
        }
    }
    *Unique = n == 1;
    if (Found == NULL && (s->Stage == 0 || s->Stage == 1) && gNBlob < NBLOBS) {
        Found = gBlob[gNBlob++] = StandIn(s->Stage, s->Inputs, s->Outputs);
        *Unique = -1;
    }
    return Found;
}

static W64C_SNAP *NewSnap(W64U_CAPTURE *c, ULONG Id, UCHAR Status, UCHAR Dim, USHORT Format, ULONG W, ULONG H,
                          ULONG Pitch, ULONG Bind)
{
    W64C_SNAP *s = &c->Snap[c->Snaps++];

    memset(s, 0, sizeof(*s));
    s->Id = Id;
    s->Status = Status;
    s->Dim = Dim;
    s->Format = Format;
    s->W = W;
    s->H = H;
    s->Pitch = Pitch;
    s->Bind = Bind;
    if (Status != W64C_S_UNKNOWN) {
        s->Bytes = Pitch * H;
        s->Data = (UCHAR *)calloc(1, s->Bytes);
    }
    return s;
}

static ULONG gSeed = 1;
static ULONG Rand(void)
{
    gSeed = gSeed * 1103515245u + 12345u;
    return gSeed >> 8;
}

static void FreeCapture(W64U_CAPTURE *c)
{
    ULONG i;

    for (i = 0; i < c->Snaps; i++) {
        free(c->Snap[i].Data);
    }
    free(c);
}

static void InitDraw(W64C_DRAW *d)
{
    ULONG i, k;

    memset(d, 0, sizeof(*d));
    for (i = 0; i < 16; i++) {
        d->Vb[i].Snap = W64C_NONE;
        d->Srv[0][i].Snap = d->Srv[1][i].Snap = W64C_NONE;
    }
    for (k = 0; k < 2; k++) {
        for (i = 0; i < 14; i++) {
            d->Cb[k][i].Snap = W64C_NONE;
        }
    }
    d->Ib = W64C_NONE;
    d->SampleMask = 0xFFFFFFFF;
}

/* -- the r152 report -- */

typedef struct REPORT {
    const W64UMD_FRAME *Frame;
    const W64UMD_EVENT *Ev;
    const W64UMD_OBJECT *Obj;
    const W64UMD_SHADER *Sh;
    const W64UMD_BLEND *Blend;
    const W64UMD_DEPTH *Depth;
    const W64UMD_RASTER *Raster;
    const W64UMD_SAMPLER *Smp;
    const W64UMD_LAYOUT *Lay;
    ULONG NEv, NObj, NSh, NBlend, NDepth, NRaster, NSmp, NLay;
} REPORT;

static int ParseReport(const UCHAR *p, ULONG Avail, REPORT *r)
{
    const W64UMD_REPORT *h = (const W64UMD_REPORT *)p;
    ULONG At = sizeof(*h), i;

    memset(r, 0, sizeof(*r));
    if (Avail < sizeof(*h) || h->Magic != 0x52343657u || h->Version != 1 || h->Size > Avail) {
        return -1;
    }
    for (i = 0; i < h->Sections; i++) {
        const W64UMD_SECTION *s = (const W64UMD_SECTION *)(p + At);
        const void *R = s + 1;
        if (At + sizeof(*s) > h->Size || At + sizeof(*s) + s->Bytes > h->Size) {
            return -1;
        }
        switch (s->Type) {
        case W64UMD_S_FRAME: r->Frame = R; break;
        case W64UMD_S_EVENTS: r->Ev = R; r->NEv = s->Count; break;
        case W64UMD_S_OBJECTS: r->Obj = R; r->NObj = s->Count; break;
        case W64UMD_S_SHADERS: r->Sh = R; r->NSh = s->Count; break;
        case W64UMD_S_BLEND: r->Blend = R; r->NBlend = s->Count; break;
        case W64UMD_S_DEPTH: r->Depth = R; r->NDepth = s->Count; break;
        case W64UMD_S_RASTER: r->Raster = R; r->NRaster = s->Count; break;
        case W64UMD_S_SAMPLERS: r->Smp = R; r->NSmp = s->Count; break;
        case W64UMD_S_LAYOUTS: r->Lay = R; r->NLay = s->Count; break;
        default: break;
        }
        At += sizeof(*s) + s->Bytes;
    }
    return r->Frame != NULL && r->Frame->Draws != 0 ? 0 : -1;
}

static const W64UMD_OBJECT *Obj(const REPORT *r, ULONG Id)
{
    ULONG i;

    for (i = 0; Id != 0 && i < r->NObj; i++) {
        if (r->Obj[i].Id == Id) {
            return &r->Obj[i];
        }
    }
    return NULL;
}

static ULONG Info(const REPORT *r, ULONG Id)
{
    const W64UMD_OBJECT *o = Obj(r, Id);

    return o != NULL ? o->Info : 0;
}

/* A2: the surfaces of other processes as the miniport would read them (a pixel of handle Km), or not (gSurfFail) */
static int gSurfFail;
static ULONG gSurfReads;

static ULONG SurfPixel(ULONG Km, ULONG x, ULONG y)
{
    return 0xFF000000u | ((x * 3 + Km) & 0xFF) << 16 | ((y * 5) & 0xFF) << 8 | ((x ^ y) & 0xFF);
}

static int SurfRead(void *Ctx, ULONG Km, UCHAR *Dst, ULONG Pitch, ULONG W, ULONG H)
{
    ULONG x, y;

    (void)Ctx;
    if (gSurfFail) {
        return 0;
    }
    for (y = 0; y < H; y++) {
        for (x = 0; x < W; x++) {
            ((ULONG *)(Dst + (size_t)y * Pitch))[x] = SurfPixel(Km, x, y);
        }
    }
    gSurfReads++;
    return 1;
}

#define SURF_KM(Id)     (0x40000000u | (Id))
#define SURF_W          1440u
#define SURF_H          3200u
#define SURF_PITCH      6016u           /* (Content 3: the surface's own, 1440 * 4 rounded up to 256) */

/* the snapshot of resource Id (one per resource: the r152 frame writes none between its draws); Content: made-up
   bytes for what the UMD would shadow (buffers, textures of a known size and format); 2: opened resources too, as
   surfaces the miniport reads (step A2) */
static ULONG SnapOfRes(W64U_CAPTURE *c, const REPORT *r, ULONG Id, ULONG ViewFormat, int Content, ULONG Stride,
                       ULONG Verts)
{
    const W64UMD_OBJECT *o = Obj(r, Id);
    W64C_SNAP *s;
    ULONG i, Bind;

    for (i = 0; i < c->Snaps; i++) {
        if (c->Snap[i].Id == Id) {
            return i;
        }
    }
    if (c->Snaps == W64C_SNAPS) {
        return W64C_NONE;
    }
    if (Content >= 2 && o != NULL && o->Kind == 1 && o->Dim == 0xFF) {
        s = NewSnap(c, Id, W64C_S_UNKNOWN, 0xFF, (USHORT)ViewFormat, SURF_W, SURF_H, 0, 0);
        s->Status = W64C_S_SURFACE;
        s->Km = SURF_KM(Id);
        s->Pitch = Content == 3 ? SURF_PITCH : 0;
        return c->Snaps - 1;
    }
    if (o == NULL || o->Kind != 1 || (o->Dim != 1 && o->Dim != 3) ||
        (o->Dim == 3 && (o->W == 0 || w64c_format_bytes(o->Format) == 0))) {
        s = NewSnap(c, Id, W64C_S_UNKNOWN, o != NULL ? o->Dim : 0xFF, (USHORT)ViewFormat, 0, 0, 0, 0);
        return c->Snaps - 1;
    }
    Bind = o->Info;
    if (o->Dim == 1) {
        ULONG Bytes = o->W;
        s = NewSnap(c, Id, Content ? W64C_S_EXACT : W64C_S_UNKNOWN, 1, 0, Bytes, 1, Bytes, Bind);
        if (Content && (Bind & 2)) {
            /* indices: quads (0 1 2, 0 2 3) of the vertices there are */
            for (i = 0; i + 2 <= Bytes; i += 2) {
                static const USHORT Q[6] = { 0, 1, 2, 0, 2, 3 };
                ULONG q = (i / 2) / 6, v = 4 * q + Q[(i / 2) % 6];
                *(USHORT *)(s->Data + i) = (USHORT)(Verts != 0 ? v % Verts : v);
            }
        } else if (Content) {
            for (i = 0; i + 4 <= Bytes; i += 4) {
                float f = (float)(Rand() % 1000) / 1000.0f;
                memcpy(s->Data + i, &f, 4);
            }
            (void)Stride;
        }
    } else {
        ULONG Bpp = w64c_format_bytes(o->Format);
        s = NewSnap(c, Id, Content ? W64C_S_EXACT : W64C_S_UNKNOWN, 3, o->Format, o->W, o->H, o->W * Bpp, Bind);
        for (i = 0; Content && i < s->Bytes; i++) {
            s->Data[i] = (UCHAR)(i * 7 + i / s->Pitch * 13);
        }
    }
    return c->Snaps - 1;
}

static W64U_CAPTURE *CaptureOfReport(const REPORT *r, int Content, ULONG *ShadersFound, ULONG *ShadersUnique)
{
    W64U_CAPTURE *c = (W64U_CAPTURE *)calloc(1, sizeof(*c));
    ULONG i, k;

    c->Frame = r->Frame->Number;
    c->NBlend = r->NBlend < W64C_BLENDS ? r->NBlend : W64C_BLENDS;
    c->NDepth = r->NDepth < W64C_DEPTHS ? r->NDepth : W64C_DEPTHS;
    c->NRaster = r->NRaster < W64C_RASTERS ? r->NRaster : W64C_RASTERS;
    c->NSampler = r->NSmp < W64C_SAMPLERS ? r->NSmp : W64C_SAMPLERS;
    c->NLayout = r->NLay < W64C_LAYOUTS ? r->NLay : W64C_LAYOUTS;
    memcpy(c->Blend, r->Blend, c->NBlend * sizeof(*r->Blend));
    memcpy(c->Depth, r->Depth, c->NDepth * sizeof(*r->Depth));
    memcpy(c->Raster, r->Raster, c->NRaster * sizeof(*r->Raster));
    memcpy(c->Sampler, r->Smp, c->NSampler * sizeof(*r->Smp));
    memcpy(c->Layout, r->Lay, c->NLayout * sizeof(*r->Lay));
    c->NShader = r->NSh < W64C_SHADERS ? r->NSh : W64C_SHADERS;
    *ShadersFound = *ShadersUnique = 0;
    for (i = 0; i < c->NShader; i++) {
        int Unique;
        c->Shader[i] = BlobOf(&r->Sh[i], &Unique);
        if (Content == 0) {
            printf("  shader %u: %s_%u tokens %u sig %u/%u: %s\n", i + 1, r->Sh[i].Stage ? "vs" : "ps",
                   r->Sh[i].Version & 0xff, r->Sh[i].Tokens, r->Sh[i].Inputs, r->Sh[i].Outputs,
                   Unique < 0 ? "stand-in (linked at run time)" : c->Shader[i] ? (Unique ? "found" :
                   "found (ambiguous)") : "none");
        }
        *ShadersFound += c->Shader[i] != NULL;
        *ShadersUnique += c->Shader[i] != NULL && Unique > 0;
    }
    for (i = 0; i < r->NEv && c->Draws < W64C_DRAWS; i++) {
        const W64UMD_EVENT *e = &r->Ev[i];
        W64C_DRAW *d;
        const W64UMD_OBJECT *Rtv;
        if (e->Kind > W64UMD_E_CLEAR_RTV) {
            continue;
        }
        d = &c->Draw[c->Draws++];
        InitDraw(d);
        d->Kind = e->Kind;
        d->Topology = e->Topology;
        d->A = e->A; d->B = e->B; d->C = e->C; d->D = e->D;
        Rtv = Obj(r, e->Kind == W64UMD_E_CLEAR_RTV ? e->A : e->Rtv0);
        d->Rtvs = e->Rtvs;
        d->RtId = Rtv != NULL ? Rtv->Info : 0;
        d->RtFormat = Rtv != NULL ? Rtv->Format : 0;
        d->RtW = Rtv != NULL ? Rtv->W : 0;
        d->RtH = Rtv != NULL ? Rtv->H : 0;
        if (e->Kind == W64UMD_E_CLEAR_RTV) {
            continue;
        }
        d->Vs = (USHORT)Info(r, e->Vs);
        d->Ps = (USHORT)Info(r, e->Ps);
        d->Layout = (USHORT)Info(r, e->Layout);
        d->Blend = (USHORT)Info(r, e->Blend);
        d->Depth = (USHORT)Info(r, e->Depth);
        d->Raster = (USHORT)Info(r, e->Raster);
        d->DsvFormat = e->Dsv != 0 ? 55 : 0;
        if (e->Vbs != 0 && e->Vb0 != 0) {
            const W64UMD_OBJECT *v = Obj(r, e->Vb0);
            ULONG Verts = v != NULL && e->Vb0Stride != 0 ? v->W / e->Vb0Stride : 0;
            d->Vb[0].Snap = SnapOfRes(c, r, e->Vb0, 0, Content, e->Vb0Stride, 0);
            d->Vb[0].A = e->Vb0Stride;
            d->Vb[0].B = e->Vb0Offset;
            if (e->Ib != 0) {
                d->Ib = SnapOfRes(c, r, e->Ib, 0, Content, 0, Verts);
                d->IbFormat = e->IbFormat;
                d->IbOffset = e->IbOffset;
            }
        }
        if (e->VsCbs != 0 && e->VsCb0 != 0) {
            d->Cb[0][0].Snap = SnapOfRes(c, r, e->VsCb0, 0, Content, 0, 0);
        }
        if (e->PsCbs != 0 && e->PsCb0 != 0) {
            d->Cb[1][0].Snap = SnapOfRes(c, r, e->PsCb0, 0, Content, 0, 0);
        }
        for (k = 0; k < 2 && k < e->PsSrvs; k++) {
            const W64UMD_OBJECT *v = Obj(r, e->PsSrv[k]);
            if (v != NULL) {
                d->Srv[1][k].Snap = SnapOfRes(c, r, v->Info, v->Format, Content, 0, 0);
                d->Srv[1][k].Format = v->Format;
                d->Srv[1][k].Dim = v->Dim;
            }
        }
        for (k = 0; k < 2 && k < e->PsSmps; k++) {
            d->Smp[1][k] = (USHORT)Info(r, e->PsSmp[k]);
        }
        d->Vps = e->Viewports;
        d->Vp[0].TopLeftX = e->Vp0[0];
        d->Vp[0].TopLeftY = e->Vp0[1];
        d->Vp[0].Width = e->Vp0[2];
        d->Vp[0].Height = e->Vp0[3];
        d->Vp[0].MaxDepth = 1.0f;
        d->Scs = 1;
        d->Sc[0].left = e->Sc0[0];
        d->Sc[0].top = e->Sc0[1];
        d->Sc[0].right = e->Sc0[2];
        d->Sc[0].bottom = e->Sc0[3];
        d->StencilRef = e->StencilRef;
    }
    for (i = 0; i < c->Snaps; i++) {
        c->SnapBytes += c->Snap[i].Bytes;
    }
    return c;
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* the job, loaded, and its stream walked                                                                            */

typedef struct LOADED {
    W64RJ_VIEW V;
    UCHAR *Cpu[W64RJ_BUFFERS_MOST];
    ULONG64 Va[W64RJ_BUFFERS_MOST];
    ULONG64 HeapVa, ChunkVa;
} LOADED;

static int Load(const UCHAR *Job, ULONG Bytes, LOADED *L)
{
    ULONG i;
    ULONG64 At = 0x100000000ull;

    memset(L, 0, sizeof(*L));
    if (w64rj_check(Job, Bytes, &L->V) != 0) {
        return -1;
    }
    for (i = 0; i < L->V.H->Buffers; i++) {
        L->Cpu[i] = (UCHAR *)calloc(1, L->V.Buf[i].Bytes);
        L->Va[i] = At;
        At += ((ULONG64)L->V.Buf[i].Bytes + 0x1FFFFF) & ~0x1FFFFFull;
    }
    L->HeapVa = At;
    L->ChunkVa = At + 0x200000;
    w64rj_load_ex(&L->V, L->Cpu, L->Va, L->HeapVa, L->ChunkVa, SurfRead, NULL, NULL);
    return 0;
}

static void Unload(LOADED *L)
{
    ULONG i;

    for (i = 0; i < W64RJ_BUFFERS_MOST; i++) {
        free(L->Cpu[i]);
    }
}

/* a GPU address in the loaded buffers: its bytes (Bytes of them must be there), else NULL */
static const UCHAR *At(const LOADED *L, ULONG64 Va, ULONG64 Bytes, ULONG *Buf)
{
    ULONG i;

    for (i = 0; i < L->V.H->Buffers; i++) {
        if (Va >= L->Va[i] && Va + Bytes <= L->Va[i] + L->V.Buf[i].Bytes) {
            if (Buf != NULL) {
                *Buf = i;
            }
            return L->Cpu[i] + (Va - L->Va[i]);
        }
    }
    return NULL;
}

#define WALK_OFFS 16

typedef struct WALK {
    ULONG Idvs, Fragments, Checked, AttrBytes, UboBytes, IbBytes, TexRows, PatternTex, SurfTex, BaseTex, Zeroed;
    /* the other targets' passes met so far: the resource, its buffer and rows in each pass, the draws drawn there */
    ULONG OffId[WALK_OFFS], OffStride[WALK_OFFS], NOff, OffPasses, OffTex, OffFilled;
    ULONG64 OffVa[2][WALK_OFFS], OffSet[2][WALK_OFFS];
} WALK;

static ULONG Rgba8Of(const float *f)
{
    ULONG v = 0, k;

    for (k = 0; k < 4; k++) {
        float x = f[k] < 0 ? 0 : f[k] > 1 ? 1 : f[k];
        v |= (ULONG)(x * 255.0f + 0.5f) << (8 * k);
    }
    return v;
}

/* the first content of resource Id the frame gave it before event Before: 1 a clear (*Rgba, R in the low byte), 2 a
   whole discard (0), 0 neither (a draw, a copy, nothing) */
static int InitOf(const W64U_CAPTURE *Cap, ULONG Id, ULONG Before, ULONG *Rgba)
{
    ULONG m;

    *Rgba = 0;
    for (m = 0; m < Before && m < Cap->Draws; m++) {
        const W64C_DRAW *d = &Cap->Draw[m];
        if (d->RtId != Id || (d->Kind <= W64UMD_E_DRAW_INSTANCED && d->Rtvs == 0)) {
            continue;
        }
        if (d->Kind == W64UMD_E_CLEAR_RTV) {
            *Rgba = Rgba8Of(d->BlendFactor);
            return 1;
        }
        return d->Kind == W64UMD_E_DISCARD && d->A == 0 ? 2 : 0;
    }
    return 0;
}

static ULONG WalkOff(WALK *w, ULONG Id)
{
    ULONG j;

    for (j = 0; j < w->NOff && w->OffId[j] != Id; j++) {
    }
    return j;
}

static ULONG64 Reg64(const ULONG *R, ULONG r)
{
    return (ULONG64)R[r] | (ULONG64)R[r + 1] << 32;
}

static int Table(const LOADED *L, ULONG64 Srt, ULONG t, ULONG64 *Addr, ULONG *Count)
{
    const UCHAR *p = At(L, Srt + 16 * t, 16, NULL);

    *Addr = 0;
    *Count = 0;
    if (p == NULL) {
        return -1;
    }
    {
        pan_unpack((const struct mali_resource_packed *)p, RESOURCE, u);
        if (u.size == 0) {
            return 0;
        }
        *Addr = u.address;
        *Count = (ULONG)(u.size / 32);
        return u.contains_descriptors ? 0 : -1;
    }
}

/* the bytes a BUFFER descriptor names, Bytes of them at Off */
static const UCHAR *BufferAt(const LOADED *L, ULONG64 Desc, ULONG Off, ULONG Bytes, ULONG *Size)
{
    const UCHAR *p = At(L, Desc, 32, NULL);

    if (p == NULL) {
        return NULL;
    }
    {
        pan_unpack((const struct mali_buffer_packed *)p, BUFFER, u);
        *Size = u.size;
        return At(L, u.address + Off, Bytes, NULL);
    }
}

/* the buffer at Va when it is one of another target's (a snapshot s's size, 64-byte rows), else ~0u */
static ULONG OffBuffer(const LOADED *L, ULONG64 Va, const W64C_SNAP *s)
{
    const W64RJ_A1INFO *Info = (const W64RJ_A1INFO *)L->V.Info;
    ULONG b;

    for (b = 0; b < L->V.H->Buffers; b++) {
        if (L->Va[b] == Va && b != L->V.H->TargetBuffer && b != Info->Target2Buffer && L->V.Buf[b].Flags == 0 &&
            L->V.Buf[b].Bytes == ((s->W * 4 + 63) & ~63u) * s->H) {
            return b;
        }
    }
    return ~0u;
}

static void CheckDraw(const W64U_CAPTURE *Cap, const W64RJ_A1INFO *Info, const LOADED *L, const ULONG *R, ULONG Di,
                      ULONG Pass, WALK *w)
{
    const W64C_DRAW *d = &Cap->Draw[Di];
    const W64RJ_A1DRAW *e = &Info->Draw[Di];
    ULONG64 Vsrt = Reg64(R, 0), Fsrt = Reg64(R, 4), A, Ab, U, T, S;
    ULONG Na, Nab, Nu, Nt, Ns, k, Isz = d->IbFormat == 42 ? 4 : 2, n, Bad = 0, Size;
    const UCHAR *Ib = NULL;
    const W64UMD_LAYOUT *Lay = d->Layout ? &Cap->Layout[d->Layout - 1] : NULL;

    w->Checked++;
    CHECK((Vsrt & 63) == 8 && (Fsrt & 63) == 8, "draw %u: resource tables %llx %llx", Di,
          (unsigned long long)Vsrt, (unsigned long long)Fsrt);
    Vsrt &= ~63ull;
    Fsrt &= ~63ull;
    /* the scissor: the draw's rectangle */
    CHECK(R[42] == ((ULONG)e->X0 | (ULONG)e->Y0 << 16) && R[43] == ((ULONG)(e->X1 - 1) | (ULONG)(e->Y1 - 1) << 16),
          "draw %u: scissor %x %x", Di, R[42], R[43]);
    CHECK(R[33] == d->A, "draw %u: count", Di);
    /* the vertex FAU: the viewport */
    {
        const float *Fau = (const float *)At(L, Reg64(R, 8) & 0xffffffffffffull, 32, NULL);
        CHECK(Fau != NULL && Fau[0] == d->Vp[0].Width / 2 && Fau[1] == -d->Vp[0].Height / 2 &&
              Fau[3] == d->Vp[0].TopLeftX + d->Vp[0].Width / 2 && Fau[4] == d->Vp[0].TopLeftY + d->Vp[0].Height / 2,
              "draw %u: viewport words", Di);
        CHECK((R[9] >> 24) >= 4, "draw %u: FAU count %u", Di, R[9] >> 24);
    }
    /* the index buffer: the draw's indices */
    if (d->Kind == W64UMD_E_DRAW_INDEXED || d->Kind == W64UMD_E_DRAW_INDEXED_INSTANCED) {
        const W64C_SNAP *s = d->Ib < Cap->Snaps ? &Cap->Snap[d->Ib] : NULL;
        Ib = At(L, Reg64(R, 54), (ULONG64)d->A * Isz, NULL);
        CHECK(Ib != NULL && R[39] == d->A * Isz && ((R[56] >> 8) & 7) == (Isz == 4 ? 3u : 2u), "draw %u: index buffer",
              Di);
        if (s != NULL && s->Data != NULL && Ib != NULL) {
            CHECK(memcmp(Ib, s->Data + d->IbOffset + d->B * Isz, d->A * Isz) == 0, "draw %u: indices", Di);
            w->IbBytes += d->A * Isz;
        }
        CHECK(R[36] == d->C, "draw %u: base vertex", Di);
    } else {
        CHECK(R[36] == d->B, "draw %u: first vertex", Di);
    }
    /* attributes: for every vertex the draw reads, the bytes the descriptor reaches are the vertex buffer's */
    CHECK(Table(L, Vsrt, W64GPUCC_TABLE_ATTRIBUTE, &A, &Na) == 0 &&
          Table(L, Vsrt, W64GPUCC_TABLE_ATTRIBUTE_BUFFER, &Ab, &Nab) == 0, "draw %u: attribute tables", Di);
    for (k = 0; k < Na && Lay != NULL; k++) {
        const UCHAR *p = At(L, A + 32 * k, 32, NULL);
        ULONG m, Fmt, Eb, i;
        const W64UMD_ELEMENT *El = NULL;
        const W64C_BUF *Vb;
        const W64C_SNAP *s;
        if (p == NULL) {
            continue;
        }
        pan_unpack((const struct mali_attribute_packed *)p, ATTRIBUTE, u);
        if (u.format == 0) {
            continue;                                   /* a register the shader does not read */
        }
        for (m = 0; m < Lay->Elements; m++) {
            if (Lay->E[m].Register == k) {
                El = &Lay->E[m];
            }
        }
        CHECK(El != NULL, "draw %u: attribute %u has no element", Di, k);
        if (El == NULL) {
            continue;
        }
        Fmt = w64u_a1_attribute_format(El->Format, &Eb);
        CHECK(u.format == Fmt && u.buffer_index == El->Slot && u.table == W64GPUCC_TABLE_ATTRIBUTE_BUFFER &&
              u.attribute_type == MALI_ATTRIBUTE_TYPE_1D && u.offset_enable && u.stride == d->Vb[El->Slot].A,
              "draw %u attribute %u: format %x buffer %u stride %u", Di, k, (unsigned)u.format, (unsigned)u.buffer_index,
              (unsigned)u.stride);
        Vb = &d->Vb[El->Slot];
        s = Vb->Snap < Cap->Snaps ? &Cap->Snap[Vb->Snap] : NULL;
        if (s == NULL || s->Data == NULL) {
            w->Zeroed++;
            continue;
        }
        for (i = 0; i < d->A; i++) {
            ULONG v = Ib != NULL ? (Isz == 4 ? ((const ULONG *)Ib)[i] : ((const USHORT *)Ib)[i]) + R[36] : d->B + i;
            ULONG Off = v * u.stride + u.offset;
            const UCHAR *Got = BufferAt(L, Ab + 32 * u.buffer_index, Off, Eb, &Size);
            if (Got == NULL || Off + Eb > Size || memcmp(Got, s->Data + Vb->B + Off, Eb) != 0) {
                Bad++;
            } else {
                w->AttrBytes += Eb;
            }
        }
    }
    CHECK(Bad == 0, "draw %u: %u vertex fetches differ from the vertex buffer", Di, Bad);
    /* constant buffers */
    for (k = 0; k < 2; k++) {
        ULONG b;
        if (Table(L, k == 0 ? Vsrt : Fsrt, W64GPUCC_TABLE_UBO, &U, &Nu) != 0) {
            CHECK(0, "draw %u: UBO table", Di);
            continue;
        }
        for (b = 0; b < Nu; b++) {
            const W64C_BUF *Cb = &d->Cb[k][b];
            const W64C_SNAP *s = Cb->Snap < Cap->Snaps ? &Cap->Snap[Cb->Snap] : NULL;
            const UCHAR *p;
            if (s == NULL || s->Data == NULL) {
                continue;
            }
            n = s->Bytes - Cb->A * 16;
            p = BufferAt(L, U + 32 * b, 0, n, &Size);
            CHECK(p != NULL && Size == n && memcmp(p, s->Data + Cb->A * 16, n) == 0, "draw %u: cb%u of stage %u", Di,
                  b, k);
            w->UboBytes += n;
        }
    }
    /* textures (the pass's pattern for those not known), samplers */
    if (Table(L, Fsrt, W64GPUCC_TABLE_TEXTURE, &T, &Nt) == 0) {
        for (k = 0; k < Nt; k++) {
            const UCHAR *p = At(L, T + 32 * k, 32, NULL), *Pl, *Px;
            const W64C_SNAP *s = d->Srv[1][k].Snap < Cap->Snaps ? &Cap->Snap[d->Srv[1][k].Snap] : NULL;
            ULONG y, Bytes;
            if (p == NULL) {
                continue;
            }
            pan_unpack((const struct mali_texture_packed *)p, TEXTURE, u);
            if (u.format == 0) {
                continue;
            }
            Pl = At(L, u.surfaces, 32, NULL);
            CHECK(Pl != NULL, "draw %u: texture %u plane", Di, k);
            if (Pl == NULL) {
                continue;
            }
            pan_unpack((const struct mali_generic_plane_packed *)Pl, GENERIC_PLANE, v);
            if (s != NULL && s->Status == W64C_S_BASE) {
                /* step B: the preload reads the base buffer, as the target: same size, rows of the base's pitch (the
                   target's, 64-byte aligned: W64RJ_BASE_STRIDE) */
                ULONG j, Bb = ~0u;
                for (j = 0; j < L->V.H->Buffers; j++) {
                    if (L->V.Buf[j].Flags == W64RJ_B_BASE) {
                        Bb = j;
                    }
                }
                CHECK(Bb != ~0u && v.pointer == L->Va[Bb] && u.width == L->V.H->TargetWidth &&
                      u.height == L->V.H->TargetHeight && v.row_stride == W64RJ_BASE_STRIDE(L->V.H->TargetWidth) &&
                      u.format == w64u_a1_texture_format(d->Srv[1][k].Format, &Bytes) && Di == 0 &&
                      !(e->Flags & (W64RJ_D_PATTERN | W64RJ_D_SURFACE)), "draw %u: base texture %u: %ux%u stride %u",
                      Di, k, (unsigned)u.width, (unsigned)u.height, (unsigned)v.row_stride);
                w->BaseTex++;
            } else if (s != NULL && s->Status == W64C_S_SURFACE) {
                /* the miniport's copy of the surface (or the pass's pattern where it could not read it) */
                ULONG x = 300 % s->W, yy = 300 / s->W + 7, Want = gSurfFail ?
                          w64rj_pattern(x, yy, s->W, s->H, Pass ? W64RJ_A1_SEED2 : W64RJ_A1_SEED1) :
                          SurfPixel(s->Km, x, yy);
                Px = At(L, v.pointer + (ULONG64)yy * v.row_stride, 4 * s->W, NULL);
                CHECK(u.width == s->W && u.height == s->H && v.row_stride >= s->W * 4 && v.row_stride % 64 == 0 &&
                      u.format == w64u_a1_texture_format(d->Srv[1][k].Format, &Bytes) && Px != NULL &&
                      ((const ULONG *)Px)[x] == Want, "draw %u: surface texture %u (pass %u): %ux%u, %08x want %08x",
                      Di, k, Pass, (unsigned)u.width, (unsigned)u.height, Px ? ((const ULONG *)Px)[x] : 0, Want);
                CHECK((e->Flags & W64RJ_D_SURFACE) && !(e->Flags & W64RJ_D_PATTERN), "draw %u: surface flags %x", Di,
                      e->Flags);
                w->SurfTex++;
            } else if (s != NULL && s->Status == W64C_S_UNKNOWN && s->Dim == 3 && OffBuffer(L, v.pointer, s) != ~0u) {
                /* another target of the frame: what it held when this draw ran, its first content (a clear or a
                   discard) and every draw into it before this one drawn in its pass, none after; that pass already
                   run in this pass of the stream (else no draw into it and the buffer its first content) */
                ULONG j = WalkOff(w, s->Id), m, Rgba, Init = InitOf(Cap, s->Id, Di, &Rgba);
                ULONG Stride = (s->W * 4 + 63) & ~63u;
                ULONG64 Set = j < w->NOff ? w->OffSet[Pass][j] : 0;
                const ULONG *Px0 = (const ULONG *)At(L, v.pointer, (ULONG64)Stride * s->H, NULL);
                CHECK(Init != 0, "draw %u: texture %u: other target %u sampled without a first content", Di, k, s->Id);
                CHECK(u.width == s->W && u.height == s->H && v.row_stride == Stride && v.size == Stride * s->H &&
                      u.format == w64u_a1_texture_format(d->Srv[1][k].Format, &Bytes) && Px0 != NULL,
                      "draw %u: other target texture %u: %ux%u rows %u", Di, k, (unsigned)u.width, (unsigned)u.height,
                      (unsigned)v.row_stride);
                for (m = 0; m < Cap->Draws && m < Info->Draws; m++) {
                    const W64C_DRAW *dm = &Cap->Draw[m];
                    int In = (Set >> m) & 1;
                    if (dm->RtId != s->Id || dm->Kind > W64UMD_E_DRAW_INSTANCED) {
                        CHECK(!In, "draw %u: event %u in other target %u's pass", Di, m, s->Id);
                        continue;
                    }
                    CHECK(m < Di ? In && (Info->Draw[m].Flags & W64RJ_D_DRAWN) : !In, "draw %u: other target %u's "
                          "pass %s draw %u", Di, s->Id, m < Di ? "lacks" : "has the later", m);
                }
                for (m = 0, n = 0; m < Di; m++) {
                    const W64C_DRAW *dm = &Cap->Draw[m];
                    if (dm->RtId != s->Id || (dm->Kind <= W64UMD_E_DRAW_INSTANCED && dm->Rtvs == 0)) {
                        continue;
                    }
                    CHECK(n++ == 0 || dm->Kind <= W64UMD_E_DRAW_INSTANCED, "draw %u: other target %u written by event "
                          "%u (kind %u) after its first content", Di, s->Id, m, dm->Kind);
                }
                if (j < w->NOff) {
                    CHECK(w->OffVa[Pass][j] == v.pointer && w->OffStride[j] == v.row_stride, "draw %u: other target "
                          "%u not the buffer its pass %u drew", Di, s->Id, Pass);
                } else if (Px0 != NULL) {
                    /* no pass: its first content, filled */
                    ULONG Want = Init == 1 ? (Rgba & 0xff00ff00u) | (Rgba & 0xffu) << 16 | (Rgba >> 16 & 0xffu) : 0;
                    CHECK(Px0[0] == Want && Px0[(s->H - 1) * (Stride / 4) + s->W - 1] == Want, "draw %u: other target "
                          "%u filled %08x, want %08x", Di, s->Id, Px0[0], Want);
                    w->OffFilled++;
                }
                w->OffTex++;
            } else if (s != NULL && s->Data != NULL) {
                CHECK(u.width == s->W && u.height == s->H && u.format == w64u_a1_texture_format(d->Srv[1][k].Format,
                      &Bytes) && v.row_stride % 64 == 0 && v.pointer % 256 == 0, "draw %u: texture %u", Di, k);
                for (y = 0; y < s->H; y++) {
                    Px = At(L, v.pointer + (ULONG64)y * v.row_stride, s->Pitch, NULL);
                    if (Px == NULL || memcmp(Px, s->Data + (size_t)y * s->Pitch, s->Pitch) != 0) {
                        Bad++;
                    } else {
                        w->TexRows++;
                    }
                }
                CHECK(Bad == 0, "draw %u: texture %u: %u rows differ", Di, k, Bad);
            } else {
                Px = At(L, v.pointer, 4 * 256 * 256, NULL);
                CHECK(u.width == 256 && u.height == 256 && Px != NULL &&
                      *(const ULONG *)(Px + 4 * 300) == w64rj_pattern(300 % 256, 300 / 256, 256, 256,
                                                                      Pass ? W64RJ_A1_SEED2 : W64RJ_A1_SEED1),
                      "draw %u: pattern texture %u (pass %u): %ux%u at %llx, %08x", Di, k, Pass, (unsigned)u.width,
                      (unsigned)u.height, (unsigned long long)v.pointer, Px ? *(const ULONG *)(Px + 4 * 300) : 0);
                CHECK(e->Flags & W64RJ_D_PATTERN, "draw %u: a pattern, not flagged", Di);
                w->PatternTex++;
            }
        }
    }
    CHECK(Table(L, Fsrt, W64GPUCC_TABLE_SAMPLER, &S, &Ns) == 0 && Ns >= 1, "draw %u: sampler table", Di);
    for (k = 0; k < Ns && k < 16; k++) {
        UCHAR Want[32];
        int Ap;
        const UCHAR *p = At(L, S + 32 * k, 32, NULL);
        w64u_a1_sampler(d->Smp[1][k] ? &Cap->Sampler[d->Smp[1][k] - 1] : NULL, Want, &Ap);
        CHECK(p != NULL && memcmp(p, Want, 32) == 0, "draw %u: sampler %u", Di, k);
    }
    /* blend */
    {
        UCHAR Want[16];
        const UCHAR *p = At(L, Reg64(R, 50) & ~0xfull, 16, NULL);
        w64u_a1_blend(d->Blend ? &Cap->Blend[d->Blend - 1] : NULL, d->BlendFactor, Want);
        CHECK(p != NULL && memcmp(p, Want, 16) == 0 && (R[50] & 1), "draw %u: blend", Di);
    }
    /* the shader programs: in the code buffer */
    {
        ULONG Xb;
        const UCHAR *p = At(L, Reg64(R, 16) & 0xffffffffffffull, 32, NULL);
        CHECK(p != NULL, "draw %u: position shader", Di);
        if (p != NULL) {
            pan_unpack((const struct mali_shader_program_packed *)p, SHADER_PROGRAM, u);
            CHECK(At(L, u.binary, 16, &Xb) != NULL && L->V.Buf[Xb].Flags == W64RJ_B_EXECUTE &&
                  u.stage == MALI_SHADER_STAGE_VERTEX, "draw %u: position shader binary", Di);
        }
        p = At(L, Reg64(R, 20) & 0xffffffffffffull, 32, NULL);
        CHECK(p != NULL, "draw %u: fragment shader", Di);
        if (p != NULL) {
            pan_unpack((const struct mali_shader_program_packed *)p, SHADER_PROGRAM, u);
            CHECK(At(L, u.binary, 16, &Xb) != NULL && L->V.Buf[Xb].Flags == W64RJ_B_EXECUTE &&
                  u.stage == MALI_SHADER_STAGE_FRAGMENT, "draw %u: fragment shader binary", Di);
        }
    }
}

/* the stream: registers followed, every RUN_IDVS checked, every RUN_FRAGMENT against the draws tiled before it. The
   passes it must hold, in each pass of the job: the other targets' (each target's draws, the targets in the order of
   their last draws), then the target's */
static void Walk(const W64U_CAPTURE *Cap, const LOADED *L, WALK *w)
{
    const W64RJ_HEADER *H = L->V.H;
    const W64RJ_A1INFO *Info = (const W64RJ_A1INFO *)L->V.Info;
    const ULONG64 *S = (const ULONG64 *)(L->Cpu[H->StreamBuffer] + H->StreamOffset);
    ULONG R[96], i, g, n = H->StreamBytes / 8, Seq[W64RJ_A1_DRAWS], NSeq = 0, NOrder = 0, Fbd[2], Main = 0, Pass = 0;
    ULONG GId[W64RJ_A1_DRAWS], GLast[W64RJ_A1_DRAWS], NG = 0, Np = Info->Passes == 1 ? 1 : 2, RunId = 0, Run = 0;
    ULONG64 RunTiler = 0, RunSet = 0;

    memset(w, 0, sizeof(*w));
    memset(R, 0, sizeof(R));
    for (i = 0; i < Info->Draws; i++) {
        if (!(Info->Draw[i].Flags & W64RJ_D_DRAWN)) {
            continue;
        }
        NOrder++;
        if (Info->Draw[i].Flags & W64RJ_D_OFFSCREEN) {
            for (g = 0; g < NG && GId[g] != Cap->Draw[i].RtId; g++) {
            }
            if (g == NG) {
                GId[NG++] = Cap->Draw[i].RtId;
            }
            GLast[g] = i;
        }
    }
    /* the groups by their last draws (insertion), their draws, then the target's */
    for (g = 1; g < NG; g++) {
        ULONG Id = GId[g], La = GLast[g], h = g;
        for (; h > 0 && GLast[h - 1] > La; h--) {
            GId[h] = GId[h - 1];
            GLast[h] = GLast[h - 1];
        }
        GId[h] = Id;
        GLast[h] = La;
    }
    for (g = 0; g <= NG; g++) {
        for (i = 0; i < Info->Draws; i++) {
            ULONG F = Info->Draw[i].Flags;
            if ((F & W64RJ_D_DRAWN) && (g < NG ? (F & W64RJ_D_OFFSCREEN) && Cap->Draw[i].RtId == GId[g] :
                                                  !(F & W64RJ_D_OFFSCREEN))) {
                Seq[NSeq++] = i;
            }
        }
    }
    CHECK(NOrder == Info->Drawn && NOrder == H->Draws && NSeq == NOrder, "drawn: %u flagged, info %u, header %u, %u "
          "in passes", NOrder, Info->Drawn, H->Draws, NSeq);
    CHECK(Info->Offscreens >= NG, "%u other targets drawn, info %u", NG, Info->Offscreens);
    for (i = 0; i < n; i++) {
        ULONG Op = (ULONG)(S[i] >> 56), r = (ULONG)(S[i] >> 48) & 0xff;
        if (Op == 1) {
            R[r] = (ULONG)S[i];
            R[r + 1] = (ULONG)(S[i] >> 32) & 0xffff;
        } else if (Op == 2) {
            R[r] = (ULONG)S[i];
        } else if (Op == 6) {
            if (NSeq != 0) {
                ULONG Di = Seq[w->Idvs % NSeq];
                ULONG Id = (Info->Draw[Di].Flags & W64RJ_D_OFFSCREEN) ? Cap->Draw[Di].RtId : 0;
                Pass = w->Idvs / NSeq;
                CHECK(Pass < Np, "more draws than %u passes", Np);
                if (Pass < Np) {
                    CheckDraw(Cap, Info, L, R, Di, Pass, w);
                    if (Run == 0) {
                        RunTiler = Reg64(R, 40);
                        RunId = Id;
                        RunSet = 0;
                    }
                    CHECK(Reg64(R, 40) == RunTiler && Id == RunId, "draw %u: a pass's draws share its target and tiler "
                          "context", Di);
                    RunSet |= 1ull << Di;
                    Run++;
                }
            }
            w->Idvs++;
        } else if (Op == 7) {
            const UCHAR *p = At(L, Reg64(R, 40) & ~63ull, 0x100, NULL);
            CHECK(p != NULL && (R[40] & 1) && Run != 0, "fragment: framebuffer, %u draws before it", Run);
            if (p != NULL) {
                ULONG64 Tiler;
                pan_unpack((const struct mali_framebuffer_parameters_packed *)p, FRAMEBUFFER_PARAMETERS, u);
                pan_unpack((const struct mali_rgb_render_target_packed *)(p + 0x80), RGB_RENDER_TARGET, t);
                memcpy(&Tiler, p + 56, 8);
                CHECK(Run == 0 || Tiler == RunTiler, "fragment %u: the tiler context its draws were tiled into",
                      w->Fragments);
                if (RunId == 0) {
                    ULONG Tb = Main == 0 ? H->TargetBuffer : Info->Target2Buffer;
                    if (Main < 2) {
                        Fbd[Main] = R[40];
                    }
                    CHECK(u.width == H->TargetWidth && u.height == H->TargetHeight, "fragment: size");
                    CHECK(t.writeback_buffer.base == L->Va[Tb] && t.writeback_buffer.row_stride == H->TargetWidth * 4,
                          "fragment %u: target", w->Fragments);
                    Main++;
                } else {
                    /* another target's pass: its size, a buffer of its own (per pass), 64-byte rows, its first
                       content as the clear, memory B, G, R, A for B8G8R8A8 */
                    const W64C_DRAW *d0 = &Cap->Draw[Seq[(w->Idvs - 1) % NSeq]];
                    ULONG j = WalkOff(w, RunId), Stride = (d0->RtW * 4 + 63) & ~63u, Rgba, b,
                          Init = InitOf(Cap, RunId, Seq[(w->Idvs - Run) % NSeq], &Rgba);
                    for (b = 0; b < H->Buffers && L->Va[b] != t.writeback_buffer.base; b++) {
                    }
                    CHECK(u.width == d0->RtW && u.height == d0->RtH && b < H->Buffers && b != H->TargetBuffer &&
                          b != Info->Target2Buffer && t.writeback_buffer.row_stride == Stride &&
                          t.writeback_buffer.surface_stride == Stride * d0->RtH &&
                          L->V.Buf[b].Bytes >= Stride * d0->RtH && Init != 0 &&
                          t.clear.color_0 == (Init == 1 ? Rgba : 0) &&
                          t.swizzle == (d0->RtFormat == 87 ? (2u | 1u << 3 | 0u << 6 | 3u << 9)
                                                           : (0u | 1u << 3 | 2u << 6 | 3u << 9)),
                          "fragment %u: other target %u: %ux%u rows %u, buffer %u, first content %u (%08x)",
                          w->Fragments, RunId, (unsigned)u.width, (unsigned)u.height,
                          (unsigned)t.writeback_buffer.row_stride, b, Init, (unsigned)t.clear.color_0);
                    if (j == w->NOff && j < WALK_OFFS) {
                        w->OffId[w->NOff++] = RunId;
                    }
                    if (j < WALK_OFFS) {
                        CHECK(Pass == 0 || w->OffVa[0][j] != t.writeback_buffer.base || Np == 1,
                              "other target %u: one buffer for both passes", RunId);
                        w->OffVa[Pass][j] = t.writeback_buffer.base;
                        w->OffSet[Pass][j] = RunSet;
                        w->OffStride[j] = Stride;
                    }
                    w->OffPasses++;
                }
            }
            Run = 0;
            w->Fragments++;
        }
    }
    CHECK(w->Idvs == Np * NSeq && Main == Np && w->Fragments == Np * (NG + 1) && (Np == 1 || Fbd[0] != Fbd[1]),
          "stream: %u RUN_IDVS for %u draws, %u RUN_FRAGMENT (%u of the target), %u passes, %u other targets",
          w->Idvs, NSeq, w->Fragments, Main, Np, NG);
}

/* builds, checks, loads and walks a capture's job; returns its INFO copy */
static ULONG RunCapture(const char *Name, const W64U_CAPTURE *Cap, W64RJ_A1INFO *Out, ULONG *JobBytes)
{
    static UCHAR Job[W64U_REPLAY_BUF];
    ULONG Why = 0, Bytes = w64u_replay_a1(Cap, Job, sizeof(Job), &Why), i;
    LOADED L;
    WALK w;
    const W64RJ_A1INFO *Info;

    *JobBytes = Bytes;
    CHECK(Bytes != 0, "%s: no job (why %u)", Name, Why);
    if (Bytes == 0) {
        return Why;
    }
    CHECK(Load(Job, Bytes, &L) == 0, "%s: job refused (%d)", Name, w64rj_check(Job, Bytes, &L.V));
    if (L.V.H == NULL) {
        return 99;
    }
    Info = (const W64RJ_A1INFO *)L.V.Info;
    CHECK(w64rj_a1info(&L.V) == Info, "%s: the miniport's INFO check refuses it", Name);
    CHECK(Info != NULL && L.V.InfoBytes == sizeof(*Info) && Info->Magic == W64RJ_A1_MAGIC &&
          L.V.H->Kind == W64RJ_KIND_A1 && Info->Target2Buffer < L.V.H->Buffers &&
          (Info->Passes == 1 ? Info->Target2Buffer == L.V.H->TargetBuffer :
           Info->Passes != 1 && Info->Target2Buffer != L.V.H->TargetBuffer), "%s: info (%u passes)", Name,
          Info != NULL ? Info->Passes : 0);
    if (Info == NULL) {
        Unload(&L);
        return 98;
    }
    memcpy(Out, Info, sizeof(*Out));
    /* both targets: the sentinel until the GPU writes them */
    CHECK(((ULONG *)L.Cpu[L.V.H->TargetBuffer])[12345] == L.V.H->Sentinel &&
          ((ULONG *)L.Cpu[Info->Target2Buffer])[777] == L.V.H->Sentinel, "%s: sentinels", Name);
    if (Cap->StepB) {
        ULONG Pre = 0;
        Cap = w64u_stepb_capture(Cap, &Pre);            /* (the draws as the build saw them: the preload first) */
        CHECK(Cap != NULL && Pre == 1, "%s: step B capture", Name);
        if (Cap == NULL) {
            Unload(&L);
            return 97;
        }
    }
    Walk(Cap, &L, &w);
    printf("%s: job %u bytes, %u buffers, %u relocations, %u records, stream %u instructions; %u of %u draws drawn "
           "(flags/why:", Name, Bytes, L.V.H->Buffers, L.V.H->Relocs, L.V.H->Records, L.V.H->StreamBytes / 8,
           Info->Drawn, Info->FrameDraws);
    for (i = 0; i < Info->Draws; i++) {
        printf(" %x/%u", Info->Draw[i].Flags & 0xff, W64RJ_D_WHY(Info->Draw[i].Flags));
    }
    printf(");\n  walked: %u draws checked, %u attribute bytes, %u constant bytes, %u index bytes, %u texture rows "
           "matched, %u pattern textures, %u surface textures, %u unknown vertex streams; %u passes of other targets, "
           "%u textures of them (%u filled only)\n", w.Checked, w.AttrBytes, w.UboBytes, w.IbBytes, w.TexRows,
           w.PatternTex, w.SurfTex, w.Zeroed, w.OffPasses, w.OffTex, w.OffFilled);
    /* the checker refuses a second INFO, an INFO in another buffer */
    {
        UCHAR *Copy = (UCHAR *)malloc(Bytes);
        const UCHAR *Rec = L.V.Rec;
        W64RJ_VIEW V;
        for (i = 0; i < L.V.H->Records; i++) {
            const W64RJ_RECORD *Rr = (const W64RJ_RECORD *)Rec;
            if (Rr->Type == W64RJ_R_INFO) {
                break;
            }
            Rec += sizeof(*Rr) + (Rr->Type == W64RJ_R_DATA ? ((Rr->Bytes + 7) & ~7u) : 0);
        }
        memcpy(Copy, Job, Bytes);
        ((W64RJ_RECORD *)(Copy + (Rec - Job)))->Buffer = 1;
        ((W64RJ_HEADER *)Copy)->Crc32 = w64rj_crc32(0, Copy + sizeof(W64RJ_HEADER), Bytes - sizeof(W64RJ_HEADER));
        CHECK(w64rj_check(Copy, Bytes, &V) == W64RJ_E_RECORD, "%s: info in buffer 1 accepted", Name);
        memcpy(Copy, Job, Bytes);
        ((W64RJ_RECORD *)(Copy + (Rec - Job)))->Bytes = W64RJ_INFO_MOST + 8;
        ((W64RJ_HEADER *)Copy)->Crc32 = w64rj_crc32(0, Copy + sizeof(W64RJ_HEADER), Bytes - sizeof(W64RJ_HEADER));
        CHECK(w64rj_check(Copy, Bytes, &V) == W64RJ_E_RECORD, "%s: a long info accepted", Name);
        free(Copy);
    }
    Unload(&L);
    return 0;
}

/* -- a synthetic frame: the dwm shaders of r152's draw 2 (vs 18, ps 17), a clear, an indexed quad of a texture,
      a blended non-indexed strip, then draws that must be skipped -- */
static W64U_CAPTURE *Synthetic(const REPORT *r)
{
    W64U_CAPTURE *c = (W64U_CAPTURE *)calloc(1, sizeof(*c));
    W64C_SNAP *Vb, *Ib, *Cb, *Tex, *Unk;
    W64C_DRAW *d;
    ULONG i;
    int Unique;

    /* the classes and shaders of r152 */
    c->NBlend = r->NBlend;
    memcpy(c->Blend, r->Blend, r->NBlend * sizeof(*r->Blend));
    c->NRaster = r->NRaster;
    memcpy(c->Raster, r->Raster, r->NRaster * sizeof(*r->Raster));
    c->NDepth = r->NDepth;
    memcpy(c->Depth, r->Depth, r->NDepth * sizeof(*r->Depth));
    c->NSampler = r->NSmp;
    memcpy(c->Sampler, r->Smp, r->NSmp * sizeof(*r->Smp));
    c->NLayout = r->NLay;
    memcpy(c->Layout, r->Lay, r->NLay * sizeof(*r->Lay));
    c->NShader = r->NSh;
    for (i = 0; i < r->NSh; i++) {
        c->Shader[i] = BlobOf(&r->Sh[i], &Unique);
    }
    c->Frame = 42;
    /* content: 8 vertices of 32 bytes (float3 position, rgba8, float2, float2), indices, constants, a 300x200
       texture with an odd pitch, and a texture of another process */
    Vb = NewSnap(c, 1000, W64C_S_EXACT, 1, 0, 8 * 32 + 64, 1, 8 * 32 + 64, 1);
    for (i = 0; i < Vb->Bytes / 4; i++) {
        float f = (float)i / 7.0f;
        memcpy(Vb->Data + 4 * i, &f, 4);
    }
    Ib = NewSnap(c, 1001, W64C_S_EXACT, 1, 0, 64, 1, 64, 2);
    {
        static const USHORT I[] = { 9, 9, 0, 1, 2, 0, 2, 3, 4, 5, 6, 4, 6, 7 };
        memcpy(Ib->Data, I, sizeof(I));
    }
    Cb = NewSnap(c, 1002, W64C_S_EXACT, 1, 0, 128, 1, 128, 4);
    for (i = 0; i < 32; i++) {
        float f = 0.5f + i;
        memcpy(Cb->Data + 4 * i, &f, 4);
    }
    Tex = NewSnap(c, 1003, W64C_S_EXACT, 3, 87, 300, 200, 1200, 8);
    for (i = 0; i < Tex->Bytes; i++) {
        Tex->Data[i] = (UCHAR)(i * 31 + i / 1200);
    }
    Unk = NewSnap(c, 1004, W64C_S_UNKNOWN, 0xFF, 87, 0, 0, 0, 8);
    (void)Unk;
    c->Snaps = 5;
    c->SnapBytes = Vb->Bytes + Ib->Bytes + Cb->Bytes + Tex->Bytes;

    /* 0: the clear */
    d = &c->Draw[c->Draws++];
    InitDraw(d);
    d->Kind = W64UMD_E_CLEAR_RTV;
    d->RtId = 114;
    d->RtFormat = 87;
    d->RtW = 1440;
    d->RtH = 3200;
    d->BlendFactor[0] = 0.25f;
    d->BlendFactor[1] = 0.5f;
    d->BlendFactor[2] = 0.75f;
    d->BlendFactor[3] = 1.0f;
    /* 1: an indexed quad (indices from the third on, base vertex 0), the texture */
    d = &c->Draw[c->Draws++];
    InitDraw(d);
    d->Kind = W64UMD_E_DRAW_INDEXED;
    d->Topology = 4;
    d->A = 6;
    d->B = 2;
    d->C = 0;
    d->Vs = 18;
    d->Ps = 17;
    d->Layout = 1;
    d->Raster = r->NRaster >= 8 ? 8 : 0;
    d->Rtvs = 1;
    d->RtId = 114;
    d->RtFormat = 87;
    d->RtW = 1440;
    d->RtH = 3200;
    d->Vb[0].Snap = 0;
    d->Vb[0].A = 32;
    d->Vb[0].B = 0;
    d->Ib = 1;
    d->IbFormat = 57;
    d->IbOffset = 0;
    d->Cb[0][0].Snap = 2;
    d->Cb[1][0].Snap = 2;
    d->Srv[1][0].Snap = 3;
    d->Srv[1][0].Format = 87;
    d->Srv[1][0].Dim = 3;
    d->Smp[1][0] = 18;
    d->Vps = 1;
    d->Vp[0].Width = 1440;
    d->Vp[0].Height = 3200;
    d->Vp[0].MaxDepth = 1;
    d->Scs = 1;
    d->Sc[0].right = 1440;
    d->Sc[0].bottom = 3200;
    /* 2: the same, the second quad with base vertex 4 and a vertex buffer offset, blended (class 27 if there), the
          other process's texture, a scissor */
    c->Draw[c->Draws] = *d;
    d = &c->Draw[c->Draws++];
    d->B = 2;
    d->C = 1;
    d->Vb[0].B = 32;
    d->Blend = r->NBlend >= 27 ? 27 : 0;
    d->Srv[1][0].Snap = 4;
    d->Sc[0].top = 2816;
    /* 3: non-indexed, from vertex 3 */
    c->Draw[c->Draws] = *d;
    d = &c->Draw[c->Draws++];
    d->Kind = W64UMD_E_DRAW;
    d->A = 3;
    d->B = 3;
    d->Ib = W64C_NONE;
    d->Srv[1][0].Snap = 3;
    /* 4: into another target: skipped */
    c->Draw[c->Draws] = *d;
    d = &c->Draw[c->Draws++];
    d->RtId = 99;
    /* 5: a late clear of the target: flagged */
    d = &c->Draw[c->Draws++];
    InitDraw(d);
    d->Kind = W64UMD_E_CLEAR_RTV;
    d->RtId = 114;
    /* 6: MIN blend: refused (class 1 made MIN) */
    c->Draw[c->Draws] = c->Draw[3];
    d = &c->Draw[c->Draws++];
    c->Blend[c->NBlend] = c->Blend[0];
    c->Blend[c->NBlend].Rt0.Enable = 1;
    c->Blend[c->NBlend].Rt0.Op = 4;
    d->Blend = (USHORT)++c->NBlend;
    /* 7: depth on: refused */
    c->Draw[c->Draws] = c->Draw[3];
    d = &c->Draw[c->Draws++];
    d->Depth = 1;
    /* 8: a line list: refused */
    c->Draw[c->Draws] = c->Draw[3];
    d = &c->Draw[c->Draws++];
    d->Topology = 2;
    /* 9: the frame's last draw: the target the frame presents */
    c->Draw[c->Draws] = c->Draw[1];
    c->Draws++;
    return c;
}

/* -- a frame of its own (no report needed: stand-in shaders, classes made here) that draws into other targets of the
      frame and samples them, as Windows 11's dwm does: a clear, then for each target the draws its pass holds, the
      ones out of the order its pass keeps, a copy, a target never sampled; Want: each event's flags -- */
#define OT_T    200u            /* cleared, two draws (one samples a pattern), sampled; drawn again after: late */
#define OT_U    201u            /* drawn over content not known */
#define OT_V    202u            /* discarded, a draw sampling T, sampled; a copy into it after */
#define OT_W    203u            /* cleared, sampled, no draw: its buffer filled */
#define OT_X    204u            /* cleared and drawn, never sampled */
#define OT_Y    205u            /* cleared, drawn, cleared again (late), sampled */
#define OT_MAIN 114u

static W64C_DRAW *OtDraw(W64U_CAPTURE *c, ULONG Rt, ULONG W, ULONG H, ULONG Tex)
{
    W64C_DRAW *d = &c->Draw[c->Draws++];

    InitDraw(d);
    d->Kind = W64UMD_E_DRAW_INDEXED;
    d->Topology = 4;
    d->A = 6;
    d->B = 2;
    d->Vs = 1;
    d->Ps = 2;
    d->Layout = 1;
    d->Raster = 1;
    d->Rtvs = 1;
    d->RtId = Rt;
    d->RtFormat = 87;
    d->RtW = (USHORT)W;
    d->RtH = (USHORT)H;
    d->Vb[0].Snap = 0;
    d->Vb[0].A = 24;
    d->Ib = 1;
    d->IbFormat = 57;
    d->Cb[0][0].Snap = 2;
    d->Cb[1][0].Snap = 2;
    d->Srv[1][0].Snap = Tex;
    d->Srv[1][0].Format = 87;
    d->Srv[1][0].Dim = 3;
    d->Smp[1][0] = 1;
    d->Vps = 1;
    d->Vp[0].Width = (float)W;
    d->Vp[0].Height = (float)H;
    d->Vp[0].MaxDepth = 1;
    d->Scs = 1;
    d->Sc[0].right = (LONG)W;
    d->Sc[0].bottom = (LONG)H;
    return d;
}

static void OtEvent(W64U_CAPTURE *c, UCHAR Kind, ULONG Rt, ULONG W, ULONG H, float Grey)
{
    W64C_DRAW *d = &c->Draw[c->Draws++];

    InitDraw(d);
    d->Kind = Kind;
    d->RtId = Rt;
    d->RtFormat = 87;
    d->RtW = (USHORT)W;
    d->RtH = (USHORT)H;
    d->BlendFactor[0] = Grey;
    d->BlendFactor[1] = Grey / 2;
    d->BlendFactor[2] = 1 - Grey;
    d->BlendFactor[3] = 1;
}

/* Big: T, V and W 2048 x 2048 (W's buffers then do not fit: W_ROOM, its sampler a pattern); MainClear 0: the
   target not cleared (step B: the preload takes event 0's place) */
static W64U_CAPTURE *Offscreen(USHORT *Want, ULONG *NWant, int Big, int MainClear)
{
    ULONG Ts = Big ? 2048 : 128, Th = Big ? 2048 : 192, Vs = Big ? 2048 : 96;
    ULONG Ws = Big ? 2048 : 40, Wh = Big ? 2048 : 24;
    W64U_CAPTURE *c = (W64U_CAPTURE *)calloc(1, sizeof(*c));
    W64C_SNAP *s;
    ULONG i, n = 0, T, U, V, Wt, Y, Tex, Unk;
    W64C_DRAW *d;

    c->Shader[0] = StandIn(1, 3, 3);
    c->Shader[1] = StandIn(0, 3, 1);
    c->NShader = 2;
    c->NLayout = 1;
    c->Layout[0].Elements = 3;
    c->Layout[0].E[0] = (W64UMD_ELEMENT){ 0, 0, 0, 0, 6, 0 };          /* float3 position */
    c->Layout[0].E[1] = (W64UMD_ELEMENT){ 1, 0, 0, 0, 28, 12 };        /* rgba8 colour */
    c->Layout[0].E[2] = (W64UMD_ELEMENT){ 2, 0, 0, 0, 16, 16 };        /* float2 texture coordinates */
    c->NBlend = 1;
    c->Blend[0] = BlendOf(1, 5, 6, 1, 2, 6, 1, 0xF);
    c->NRaster = 1;
    c->Raster[0].Fill = 3;
    c->Raster[0].Cull = 1;
    c->Raster[0].Scissor = 1;
    c->NSampler = 1;
    c->Sampler[0].Filter = 0x15;
    c->Sampler[0].U = c->Sampler[0].V = c->Sampler[0].W = 3;
    c->Sampler[0].MaxLod = 1000;
    c->Frame = 77;
    /* 0 vertices, 1 indices, 2 constants, 3 a texture, 4 another process's, 5.. the other targets */
    s = NewSnap(c, 1000, W64C_S_EXACT, 1, 0, 8 * 24, 1, 8 * 24, 1);
    for (i = 0; i < s->Bytes / 4; i++) {
        float f = (float)(i % 6) / 5.0f;
        memcpy(s->Data + 4 * i, &f, 4);
    }
    s = NewSnap(c, 1001, W64C_S_EXACT, 1, 0, 64, 1, 64, 2);
    {
        static const USHORT I[] = { 9, 9, 0, 1, 2, 0, 2, 3, 4, 5, 6, 4, 6, 7 };
        memcpy(s->Data, I, sizeof(I));
    }
    s = NewSnap(c, 1002, W64C_S_EXACT, 1, 0, 128, 1, 128, 4);
    for (i = 0; i < 32; i++) {
        float f = 0.25f + i;
        memcpy(s->Data + 4 * i, &f, 4);
    }
    s = NewSnap(c, 1003, W64C_S_EXACT, 3, 87, 64, 32, 256, 8);
    for (i = 0; i < s->Bytes; i++) {
        s->Data[i] = (UCHAR)(i * 13 + i / 256);
    }
    Tex = 3;
    NewSnap(c, 1004, W64C_S_UNKNOWN, 0xFF, 87, 0, 0, 0, 8);
    Unk = 4;
    T = c->Snaps;
    NewSnap(c, OT_T, W64C_S_UNKNOWN, 3, 87, Ts, Th, 0, 0x28)->Shape = W64C_SHAPE_ONE;
    U = c->Snaps;
    NewSnap(c, OT_U, W64C_S_UNKNOWN, 3, 87, 64, 64, 0, 0x28)->Shape = W64C_SHAPE_ONE;
    V = c->Snaps;
    NewSnap(c, OT_V, W64C_S_UNKNOWN, 3, 87, Vs, Vs, 0, 0x28)->Shape = W64C_SHAPE_ONE;
    Wt = c->Snaps;
    NewSnap(c, OT_W, W64C_S_UNKNOWN, 3, 87, Ws, Wh, 0, 0x28)->Shape = W64C_SHAPE_ONE;
    Y = c->Snaps;
    NewSnap(c, OT_Y, W64C_S_UNKNOWN, 3, 87, 32, 32, 0, 0x28)->Shape = W64C_SHAPE_ONE;
    for (i = 0; i < c->Snaps; i++) {
        c->SnapBytes += c->Snap[i].Bytes;
    }

#define MAIN(tex) OtDraw(c, OT_MAIN, 1080, 2400, (tex))
    if (MainClear) {
        OtEvent(c, W64UMD_E_CLEAR_RTV, OT_MAIN, 1080, 2400, 0.25f);
    }
    Want[n++] = MainClear ? W64RJ_D_CLEAR : W64RJ_D_DRAWN;       /* (step B: the preload) */
    OtEvent(c, W64UMD_E_CLEAR_RTV, OT_T, Ts, Th, 0.5f);           Want[n++] = W64RJ_D_CLEAR | W64RJ_D_OFFSCREEN;
    OtDraw(c, OT_T, Ts, Th, Tex);                                 Want[n++] = W64RJ_D_DRAWN | W64RJ_D_OFFSCREEN;
    d = OtDraw(c, OT_T, Ts, Th, Unk);
    d->Blend = 1;
    d->Sc[0].top = 64;                                          Want[n++] = W64RJ_D_DRAWN | W64RJ_D_OFFSCREEN |
                                                                            W64RJ_D_PATTERN;
    OtEvent(c, W64UMD_E_DISCARD, OT_V, Vs, Vs, 0);                Want[n++] = W64RJ_D_CLEAR | W64RJ_D_OFFSCREEN;
    OtDraw(c, OT_V, Vs, Vs, T);                                   Want[n++] = W64RJ_D_DRAWN | W64RJ_D_OFFSCREEN;
    OtDraw(c, OT_U, 64, 64, Tex);                                 Want[n++] = W64RJ_W_ORDER << 8;
    MAIN(T);                                                      Want[n++] = W64RJ_D_DRAWN;
    d = MAIN(V);
    d->Blend = 1;                                               Want[n++] = W64RJ_D_DRAWN;
    MAIN(U);                                                      Want[n++] = W64RJ_D_DRAWN | W64RJ_D_PATTERN;
    OtEvent(c, W64UMD_E_CLEAR_RTV, OT_W, Ws, Wh, 0.75f);
    Want[n++] = Big ? W64RJ_W_ROOM << 8 : W64RJ_D_CLEAR | W64RJ_D_OFFSCREEN;
    MAIN(Wt)->Srv[1][0].Format = 91;                              /* its sRGB view */
    Want[n++] = W64RJ_D_DRAWN | (Big ? W64RJ_D_PATTERN : 0);
    OtDraw(c, OT_T, Ts, Th, Tex);                                 Want[n++] = W64RJ_W_ORDER << 8;
    MAIN(T);                                                      Want[n++] = W64RJ_D_DRAWN | W64RJ_D_PATTERN;
    OtEvent(c, W64UMD_E_COPY, OT_V, 0, 0, 0);                     Want[n++] = W64RJ_W_WRITE << 8;
    MAIN(V);                                                      Want[n++] = W64RJ_D_DRAWN | W64RJ_D_PATTERN;
    OtEvent(c, W64UMD_E_CLEAR_RTV, OT_X, 50, 50, 0.1f);           Want[n++] = W64RJ_W_TARGET << 8;
    OtDraw(c, OT_X, 50, 50, Tex);                                 Want[n++] = W64RJ_W_TARGET << 8;
    OtEvent(c, W64UMD_E_CLEAR_RTV, OT_Y, 32, 32, 0.3f);           Want[n++] = W64RJ_W_TARGET << 8;
    OtDraw(c, OT_Y, 32, 32, Tex);                                 Want[n++] = W64RJ_W_TARGET << 8;
    OtEvent(c, W64UMD_E_CLEAR_RTV, OT_Y, 32, 32, 0.6f);           Want[n++] = W64RJ_W_LATE_CLEAR << 8;
    MAIN(Y);                                                      Want[n++] = W64RJ_D_DRAWN | W64RJ_D_PATTERN;
    MAIN(Tex);                                                    Want[n++] = W64RJ_D_DRAWN;
#undef MAIN
    *NWant = n;
    return c;
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* the miniport's verdict (w64rj_compare.h) on pictures of known content                                            */

static void TestCompare(void)
{
    enum { W = 200, H = 136, S = 216 * 4, RP = 208 * 4 };
    static UCHAR Job[0x2000];
    W64RJ_HEADER *Hd = (W64RJ_HEADER *)Job;
    W64RJ_BUFFER *B = (W64RJ_BUFFER *)(Hd + 1);
    W64RJ_RECORD *Rc = (W64RJ_RECORD *)(B + 2);
    W64RJ_A1INFO *I = (W64RJ_A1INFO *)(Rc + 1);
    W64RJ_VIEW V;
    W64RJ_COMPARE C;
    W64RJ_TILE Tiles[4 * 3];
    UCHAR *T1 = (UCHAR *)calloc(H, S), *T2 = (UCHAR *)calloc(H, S), *Rf = (UCHAR *)calloc(H + 4, RP);
    ULONG *Gpu4 = (ULONG *)calloc((W / 4) * (H / 4), 4), *Ref4 = (ULONG *)calloc((W / 4) * (H / 4), 4);
    UCHAR *Mask4 = (UCHAR *)calloc((W / 4) * (H / 4), 1);
    ULONG x, y, Tx, Ty, Crc = 0;

    /* the job as far as w64rj_a1info reads it */
    memset(Job, 0, sizeof(Job));
    Hd->Kind = W64RJ_KIND_A1;
    Hd->Buffers = 2;
    Hd->TargetBuffer = 0;
    Hd->TargetWidth = W;
    Hd->TargetHeight = H;
    Hd->TargetStride = S;
    Hd->Sentinel = 0x55555555u;
    B[0].Bytes = B[1].Bytes = S * H;
    I->Magic = W64RJ_A1_MAGIC;
    I->Size = sizeof(*I);
    I->Target2Buffer = 1;
    I->Draws = 3;
    I->Drawn = 2;
    I->Draw[0] = (W64RJ_A1DRAW){ 0, W64RJ_D_DRAWN, 0, 0, W, H };
    I->Draw[1] = (W64RJ_A1DRAW){ 1, W64RJ_D_DRAWN, 10, 20, 30, 40 };         /* 20 x 20 */
    I->Draw[2] = (W64RJ_A1DRAW){ 2, W64RJ_W_BLEND << 8, 0, 0, W, H };
    memset(&V, 0, sizeof(V));
    V.H = Hd;
    V.Buf = B;
    V.Info = I;
    V.InfoBytes = sizeof(*I);
    CHECK(w64rj_a1info(&V) == I, "a1info: refused");
    I->Target2Buffer = 0;
    CHECK(w64rj_a1info(&V) == NULL, "a1info: both passes in one buffer");
    I->Target2Buffer = 2;
    CHECK(w64rj_a1info(&V) == NULL, "a1info: no such buffer");
    I->Target2Buffer = 1;
    I->Draws = 65;
    CHECK(w64rj_a1info(&V) == NULL, "a1info: draws");
    I->Draws = 3;
    B[1].Bytes = S * H - 4;
    CHECK(w64rj_a1info(&V) == NULL, "a1info: a short second target");
    B[1].Bytes = S * H;
    V.InfoBytes = 0x20;
    CHECK(w64rj_a1info(&V) == NULL, "a1info: short");
    V.InfoBytes = sizeof(*I);
    Hd->Kind = W64RJ_KIND_A0;
    CHECK(w64rj_a1info(&V) == NULL, "a1info: kind");
    Hd->Kind = W64RJ_KIND_A1;

    /* both passes and the reference the same grey; then: a tainted column, a +1 and a +2 pixel, a +9 in the small
       draw, an unwritten pixel in the last tile, an alpha difference; the reference is one row and column larger */
    for (y = 0; y < H + 4; y++) {
        for (x = 0; x < 208; x++) {
            ((ULONG *)(Rf + y * RP))[x] = 0xFF808080u;
            if (y < H && x < W) {
                ((ULONG *)(T1 + y * S))[x] = ((ULONG *)(T2 + y * S))[x] = 0xFF808080u;
            }
        }
    }
    for (y = 0; y < H; y++) {
        ((ULONG *)(T2 + y * S))[5] = 0xFF808081u;          /* column 5: tainted */
    }
    ((ULONG *)(T1 + 70 * S))[100] = ((ULONG *)(T2 + 70 * S))[100] = 0xFF807F80u;     /* -1 green */
    ((ULONG *)(T1 + 71 * S))[100] = ((ULONG *)(T2 + 71 * S))[100] = 0xFF828080u;     /* +2 red */
    ((ULONG *)(T1 + 25 * S))[15] = ((ULONG *)(T2 + 25 * S))[15] = 0xFF808089u;       /* +9 blue, in draw 1 */
    ((ULONG *)(T1 + 130 * S))[199] = Hd->Sentinel;                                     /* unwritten */
    ((ULONG *)(T1 + 3 * S))[50] = ((ULONG *)(T2 + 3 * S))[50] = 0x10808080u;         /* alpha only */

    w64rj_compare(Hd, I, T1, T2, Rf, 208, H + 4, RP, &C, Tiles, Gpu4, Ref4, Mask4);
    CHECK(C.Width == W && C.Height == H && C.TilesX == 4 && C.TilesY == 3, "compare: area %ux%u, tiles %ux%u",
          C.Width, C.Height, C.TilesX, C.TilesY);
    CHECK(C.All.Tainted == H && C.All.Unwritten == 1 && C.All.Compared == W * H - H - 1 && C.All.Near == 1 &&
          C.All.Different == 2 && C.All.Exact == C.All.Compared - 3 && C.All.MaxDiff == 9 && C.All.AlphaDiff == 1,
          "compare: all %u compared, %u exact, %u near, %u different, %u tainted, %u unwritten, max %u, alpha %u",
          C.All.Compared, C.All.Exact, C.All.Near, C.All.Different, C.All.Tainted, C.All.Unwritten, C.All.MaxDiff,
          C.All.AlphaDiff);
    CHECK(C.Draw[1].Compared == 400 && C.Draw[1].Different == 1 && C.Draw[1].MaxDiff == 9 && C.Draw[1].Tainted == 0,
          "compare: draw 1: %u compared, %u different", C.Draw[1].Compared, C.Draw[1].Different);
    CHECK(C.Draw[0].Compared == C.All.Compared && C.Draw[2].Compared == 0 && C.Draw[2].Tainted == 0,
          "compare: draws 0 and 2");
    CHECK(w64rj_tile_letter(&Tiles[0].N) == 'x' && w64rj_tile_letter(&Tiles[1].N) == '.' &&
          w64rj_tile_letter(&Tiles[4 + 1].N) == 'x' && w64rj_tile_letter(&Tiles[2 * 4 + 3].N) == '!' &&
          Tiles[0].N.Tainted == 64 && Tiles[2 * 4 + 3].N.Compared == 8 * 8 - 1, "compare: tiles %c%c%c%c",
          w64rj_tile_letter(&Tiles[0].N), w64rj_tile_letter(&Tiles[1].N), w64rj_tile_letter(&Tiles[5].N),
          w64rj_tile_letter(&Tiles[11].N));
    /* tile (1, 1): rows 64..127, columns 64..127 of pass 1 and of the reference */
    for (y = 64; y < 128; y++) {
        Crc = w64rj_crc32(Crc, T1 + y * S + 64 * 4, 64 * 4);
    }
    CHECK(Tiles[5].Crc1 == Crc && Tiles[5].CrcRef != Crc && Tiles[1].Crc1 == Tiles[1].CrcRef, "compare: tile CRCs");
    w64rj_tiles_of(1440, 3200, &Tx, &Ty);
    CHECK(Tx == 23 && Ty == 50, "tiles of the panel");
    /* the reduction: block (1, 0) holds column 5 (4 tainted) and the alpha pixel of row 3 */
    CHECK(Mask4[0] == 255 && Mask4[1] == 12 * 16 && Gpu4[0] == 0xFF808080u && Ref4[1] == 0xFF808080u &&
          Gpu4[50 / 4] == ((0xFFu * 15 + 0x10 + 8) / 16 << 24 | 0x808080u) && Mask4[(130 / 4) * 50 + 49] == 15 * 16,
          "compare: reduction %02x %02x %08x %08x", Mask4[0], Mask4[1], Gpu4[0], Gpu4[50 / 4]);
    CHECK(w64rj_a1_verdict(&C.All) == 0, "verdict: unwritten");
    C.All.Unwritten = 0;
    CHECK(w64rj_a1_verdict(&C.All) == 1, "verdict: 2 of %u different", C.All.Compared);
    C.All.Different = 0;
    CHECK(w64rj_a1_verdict(&C.All) == 2, "verdict: exact");
    C.All.Different = C.All.Compared / 500;
    CHECK(w64rj_a1_verdict(&C.All) == 0, "verdict: too many");

    /* no reference: only the passes told apart */
    w64rj_compare(Hd, I, T1, T2, NULL, 0, 0, 0, &C, Tiles, Gpu4, NULL, NULL);
    CHECK(C.All.Compared == 0 && C.All.Tainted == H && C.All.Unwritten == 1 && w64rj_tile_letter(&Tiles[1].N) == ' ' &&
          w64rj_tile_letter(&Tiles[0].N) == ':' && Tiles[1].CrcRef == 0, "compare without a reference");
    /* the two passes' stand-ins differ in every channel of every pixel */
    for (y = 0; y < 256; y++) {
        for (x = 0; x < 256; x++) {
            ULONG a = w64rj_pattern(x, y, 256, 256, W64RJ_A1_SEED1), b = w64rj_pattern(x, y, 256, 256, W64RJ_A1_SEED2);
            if (((a ^ b) & 0xFF) == 0 || ((a ^ b) & 0xFF00) == 0 || ((a ^ b) & 0xFF0000) == 0 || (a >> 24) != 0xFF ||
                (b >> 24) != 0xFF) {
                CHECK(0, "pattern at %u,%u: %08x %08x", x, y, a, b);
                y = 256;
                break;
            }
        }
    }
    CHECK(w64rj_pattern(16, 0, 64, 32, 5) == (0xFF000000u | (16 * 255 / 63) << 16 | 0xC0), "pattern of A0 unchanged");
    printf("compare: %u compared, %u tainted, tiles and reduction as made; the passes' stand-ins differ everywhere\n",
           W * H - H - 1, H);
    free(T1);
    free(T2);
    free(Rf);
    free(Gpu4);
    free(Ref4);
    free(Mask4);
}

/* the host bench (W64UMD_BENCH=N): the kept loop's job (one pass, the surface) built N times as the compile thread
   builds it, then loaded N times as the miniport's kept loop loads it (buffers made once): the times, and the bytes
   copied, left as they were, filled and cleaned (cleaning whole buffers, as before, and only what a load wrote) */
static double Now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e6 + t.tv_nsec / 1e3;
}

static void Bench(const W64U_CAPTURE *c, ULONG N)
{
    static UCHAR Job[W64U_REPLAY_BUF];
    UCHAR *Cpu[W64RJ_BUFFERS_MOST];
    ULONG64 Va[W64RJ_BUFFERS_MOST], At = 0x100000000ull, Whole = 0, Clean = 0, Copied = 0, Same = 0, Filled = 0;
    double First = 0, Min = 1e30, Sum = 0, LMin = 1e30, LSum = 0, t;
    ULONG i, k, Why = 0, Bytes = 0;
    W64RJ_VIEW V;
    W64RJ_LOADED Ld;

    for (i = 0; i < N; i++) {
        t = Now();
        Bytes = w64u_replay_a1(c, Job, sizeof(Job), &Why);
        t = Now() - t;
        if (i == 0) {
            First = t;
        }
        Min = t < Min ? t : Min;
        Sum += t;
    }
    printf("bench build: %u builds of %u bytes, first %.0f us, min %.0f us, avg %.0f us\n", N, Bytes, First, Min,
           Sum / N);
    if (Bytes == 0 || w64rj_check(Job, Bytes, &V) != 0) {
        CHECK(0, "bench: no job (%u)", Why);
        return;
    }
    memset(Cpu, 0, sizeof(Cpu));
    for (i = 0; i < V.H->Buffers; i++) {
        Cpu[i] = (UCHAR *)calloc(1, V.Buf[i].Bytes);
        Va[i] = At;
        At += ((ULONG64)V.Buf[i].Bytes + 0x1FFFFF) & ~0x1FFFFFull;
    }
    for (k = 0; k < N; k++) {
        Bytes = w64u_replay_a1(c, Job, sizeof(Job), &Why);     /* (a new job each time, as the loop gets) */
        memset(&Ld, 0, sizeof(Ld));
        for (i = 0; i < V.H->Buffers; i++) {
            Ld.Kept[i] = k != 0;
        }
        t = Now();
        if (w64rj_check(Job, Bytes, &V) == 0) {
            w64rj_load_kept(&V, Cpu, Va, At, At + 0x200000, SurfRead, NULL, NULL, &Ld);
        }
        t = Now() - t;
        LMin = t < LMin ? t : LMin;
        LSum += t;
        if (k != 0) {
            for (i = 0; i < V.H->Buffers; i++) {
                Whole += V.Buf[i].Bytes;
                Clean += Ld.Hi[i] - Ld.Lo[i];
            }
            Copied += Ld.Copied;
            Same += Ld.Same;
            Filled += Ld.Filled;
        }
    }
    if (N > 1) {
        printf("bench load (kept buffers, after the first): check and load min %.0f us, avg %.0f us; a load: copied %llu "
               "KiB, left %llu KiB, filled %llu KiB; caches to clean %llu KiB (whole buffers: %llu KiB)\n", LMin,
               LSum / N, (unsigned long long)(Copied / (N - 1) >> 10), (unsigned long long)(Same / (N - 1) >> 10),
               (unsigned long long)(Filled / (N - 1) >> 10),
               (unsigned long long)(Clean / (N - 1) >> 10), (unsigned long long)(Whole / (N - 1) >> 10));
    }
    for (i = 0; i < W64RJ_BUFFERS_MOST; i++) {
        free(Cpu[i]);
    }
}

/* the other targets: drawn in passes of their own and sampled from their buffers in the simple order, the pattern
   (and why) wherever the order breaks; two passes, one asked for (patterns: still two), step B, no room */
static void TestOffscreen(void)
{
    USHORT Want[W64C_DRAWS];
    ULONG NWant, i, Why, Bytes, Run;
    W64RJ_A1INFO Info;
    static const struct { const char *Name; int Big, MainClear, OnePass, StepB; ULONG Passes, Offscreens; } R[] = {
        { "other targets", 0, 1, 0, 0, 2, 3 },
        { "other targets, one pass asked", 0, 1, 1, 0, 2, 3 },
        { "other targets, step B", 0, 0, 1, 1, 1, 3 },
        { "other targets, no room for one", 1, 1, 0, 0, 2, 2 },
    };

    for (Run = 0; Run < sizeof(R) / sizeof(R[0]); Run++) {
        W64U_CAPTURE *c = Offscreen(Want, &NWant, R[Run].Big, R[Run].MainClear);
        c->OnePass = (ULONG)R[Run].OnePass;
        c->StepB = (ULONG)R[Run].StepB;
        Why = RunCapture(R[Run].Name, c, &Info, &Bytes);
        CHECK(Why == 0 && Info.Draws == NWant && Info.Passes == R[Run].Passes && Info.Offscreens == R[Run].Offscreens,
              "%s: why %u, %u of %u events, %u passes, %u other targets", R[Run].Name, Why, Info.Draws, NWant,
              Info.Passes, Info.Offscreens);
        for (i = 0; Why == 0 && i < NWant && i < Info.Draws; i++) {
            CHECK(Info.Draw[i].Flags == Want[i], "%s: event %u: flags %x why %u, want %x why %u", R[Run].Name, i,
                  Info.Draw[i].Flags & 0xff, W64RJ_D_WHY(Info.Draw[i].Flags), Want[i] & 0xff, W64RJ_D_WHY(Want[i]));
        }
        CHECK(Why != 0 || (Info.Draw[1].X1 == (R[Run].Big ? 2048 : 128) && Info.Draw[3].Y0 == 64 &&
                           Info.Draw[3].Y1 == (R[Run].Big ? 2048 : 192) &&
                           Info.Drawn == (R[Run].MainClear ? 11u : 12u)),
              "%s: rectangles in the other targets, %u drawn", R[Run].Name, Info.Drawn);
        FreeCapture(c);
    }
    printf("other targets: passes of their own before their samplers, the order kept, fallbacks flagged\n");
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* targets kept between jobs (W64RJ_R_KEPT): the job run by a model of the GPU's passes on buffers that hold what an
   earlier job left                                                                                                  */

#define KT_T    300u            /* the kept target drawn over (T), sampled */
#define KT_U    301u            /* only sampled */
#define KT_W    100u            /* neither a multiple of the tile blocks nor of the rows' 64 bytes */
#define KT_H    150u
#define KT_OLD(x, y)    (0x80000000u | (x) << 12 | (y))     /* what an earlier job left in every kept buffer */
#define KT_NEW(n)       (0xFF000000u | ((n) + 1) * 0x010101u)   /* what draw n of a pass writes */

typedef struct KRUN {
    LOADED  L;
    const W64RJ_A1INFO *Info;
    const W64RJ_RECORD *Kept[W64RJ_KEPT_MOST];
    ULONG   NKept, Filled[W64RJ_BUFFERS_MOST];
    ULONG   Main;                       /* the target's pass: its draws' texture buffers (~0: none) */
    ULONG   Tex[W64RJ_A1_DRAWS];
    ULONG   Passes;                     /* of other targets */
    ULONG   Region[2];                  /* the last of them: what its fragment job ran */
} KRUN;

static const W64RJ_RECORD *KeptRec(const KRUN *k, ULONG Id)
{
    ULONG i;

    for (i = 0; i < k->NKept; i++) {
        if (k->Kept[i]->A == Id) {
            return k->Kept[i];
        }
    }
    return NULL;
}

/* the fragment job of framebuffer Fbd over the region of R[42], R[43]: each tile starts as the clear colour, the
   draws in their order (a draw that samples the buffer the pass writes copies pixel to pixel, the others a colour of
   their own), then goes out to the target; nothing outside the region is written */
static void KeptPass(const char *Name, KRUN *k, const ULONG *R, ULONG N, const ULONG Rect[][2], const ULONG *Tex)
{
    const UCHAR *p = At(&k->L, Reg64(R, 40) & ~63ull, 0x100, NULL);
    ULONG x, y, d, b = ~0u, x0 = R[42] & 0xFFFF, y0 = R[42] >> 16, x1 = (R[43] & 0xFFFF) + 1, y1 = (R[43] >> 16) + 1;
    ULONG *Px;

    CHECK(p != NULL && N != 0, "%s: a pass without a framebuffer or draws", Name);
    if (p == NULL) {
        return;
    }
    pan_unpack((const struct mali_framebuffer_parameters_packed *)p, FRAMEBUFFER_PARAMETERS, u);
    pan_unpack((const struct mali_rgb_render_target_packed *)(p + 0x80), RGB_RENDER_TARGET, t);
    Px = (ULONG *)At(&k->L, t.writeback_buffer.base, (ULONG64)t.writeback_buffer.row_stride * u.height, &b);
    CHECK(Px != NULL && (x0 & 31) == 0 && (y0 & 31) == 0 && x1 <= u.width && y1 <= u.height && x0 < x1 && y0 < y1 &&
          ((x1 & 31) == 0 || x1 == u.width) && ((y1 & 31) == 0 || y1 == u.height), "%s: region %u,%u-%u,%u of %ux%u",
          Name, x0, y0, x1, y1, (unsigned)u.width, (unsigned)u.height);
    if (Px == NULL) {
        return;
    }
    if (b == k->L.V.H->TargetBuffer) {
        k->Main = N;
        memcpy(k->Tex, Tex, N * sizeof(*Tex));
    } else {
        k->Passes++;
        k->Region[0] = R[42];
        k->Region[1] = R[43];
    }
    for (y = y0; y < y1; y++) {
        for (x = x0; x < x1; x++) {
            ULONG *At_ = Px + (size_t)y * (t.writeback_buffer.row_stride / 4) + x, v = t.clear.color_0, New = 0;
            for (d = 0; d < N; d++) {
                if (x >= (Rect[d][0] & 0xFFFF) && y >= (Rect[d][0] >> 16) && x <= (Rect[d][1] & 0xFFFF) &&
                    y <= (Rect[d][1] >> 16)) {
                    v = Tex[d] == b ? *At_ : KT_NEW(New);
                }
                New += Tex[d] != b;
            }
            *At_ = v;
        }
    }
}

/* builds, checks, loads (the kept buffers as an earlier job left them) and runs a capture's job: 1 */
static int KeptRun(const char *Name, const W64U_CAPTURE *Cap, KRUN *k)
{
    static UCHAR Job[W64U_REPLAY_BUF];
    ULONG Why = 0, Bytes = w64u_replay_a1(Cap, Job, sizeof(Job), &Why), i, n, x, y, N = 0, R[96];
    ULONG Rect[W64RJ_A1_DRAWS][2], Tex[W64RJ_A1_DRAWS];
    ULONG64 Va = 0x100000000ull;
    const UCHAR *p;
    const ULONG64 *S;
    W64RJ_LOADED Ld;

    memset(k, 0, sizeof(*k));
    CHECK(Bytes != 0 && w64rj_check(Job, Bytes, &k->L.V) == 0, "%s: no job (why %u)", Name, Why);
    if (Bytes == 0 || w64rj_check(Job, Bytes, &k->L.V) != 0) {
        return 0;
    }
    k->Info = w64rj_a1info(&k->L.V);
    CHECK(k->Info != NULL, "%s: info", Name);
    if (k->Info == NULL) {
        return 0;
    }
    for (i = 0; i < k->L.V.H->Buffers; i++) {
        k->L.Cpu[i] = (UCHAR *)calloc(1, k->L.V.Buf[i].Bytes);
        k->L.Va[i] = Va;
        Va += ((ULONG64)k->L.V.Buf[i].Bytes + 0x1FFFFF) & ~0x1FFFFFull;
    }
    for (i = 0, p = k->L.V.Rec; i < k->L.V.H->Records; i++) {
        const W64RJ_RECORD *r = (const W64RJ_RECORD *)p;
        if (r->Type == W64RJ_R_KEPT) {
            ULONG W = r->E & 0xFFFF, H = r->E >> 16, Row = ((W * 4 + 63) & ~63u) / 4;
            CHECK(r->Bytes == Row * 4 * H, "%s: a kept buffer's rows", Name);
            k->Kept[k->NKept++] = r;
            for (y = 0; y < H; y++) {
                for (x = 0; x < W; x++) {
                    ((ULONG *)k->L.Cpu[r->Buffer])[y * Row + x] = KT_OLD(x, y);
                }
            }
        } else if (r->Type != W64RJ_R_INFO) {
            k->Filled[r->Buffer]++;
        }
        p += sizeof(*r) + (r->Type == W64RJ_R_DATA || r->Type == W64RJ_R_INFO ? ((r->Bytes + 7) & ~7u) : 0);
    }
    CHECK(k->Info->Kept == k->NKept, "%s: info counts %u kept, %u records", Name, k->Info->Kept, k->NKept);
    k->L.HeapVa = Va;
    k->L.ChunkVa = Va + 0x200000;
    memset(&Ld, 0, sizeof(Ld));
    w64rj_load_kept(&k->L.V, k->L.Cpu, k->L.Va, k->L.HeapVa, k->L.ChunkVa, SurfRead, NULL, NULL, &Ld);
    for (i = 0; i < k->NKept; i++) {
        CHECK(Ld.Hi[k->Kept[i]->Buffer] == 0, "%s: the loader wrote a kept buffer", Name);
    }
    /* the stream */
    S = (const ULONG64 *)(k->L.Cpu[k->L.V.H->StreamBuffer] + k->L.V.H->StreamOffset);
    memset(R, 0, sizeof(R));
    for (i = 0, n = k->L.V.H->StreamBytes / 8; i < n; i++) {
        ULONG Op = (ULONG)(S[i] >> 56), r = (ULONG)(S[i] >> 48) & 0xff;
        if (Op == 1) {
            R[r] = (ULONG)S[i];
            R[r + 1] = (ULONG)(S[i] >> 32) & 0xffff;
        } else if (Op == 2) {
            R[r] = (ULONG)S[i];
        } else if (Op == 6 && N < W64RJ_A1_DRAWS) {
            ULONG64 T;
            ULONG Nt = 0;
            Rect[N][0] = R[42];
            Rect[N][1] = R[43];
            Tex[N] = ~0u;
            if (Table(&k->L, Reg64(R, 4) & ~63ull, W64GPUCC_TABLE_TEXTURE, &T, &Nt) == 0 && Nt != 0 &&
                (p = At(&k->L, T, 32, NULL)) != NULL) {
                pan_unpack((const struct mali_texture_packed *)p, TEXTURE, u);
                if ((p = At(&k->L, u.surfaces, 32, NULL)) != NULL) {
                    pan_unpack((const struct mali_generic_plane_packed *)p, GENERIC_PLANE, v);
                    CHECK(At(&k->L, v.pointer, (ULONG64)v.row_stride * u.height, &Tex[N]) != NULL, "%s: a texture's "
                          "bytes", Name);
                }
            }
            N++;
        } else if (Op == 7) {
            KeptPass(Name, k, R, N, Rect, Tex);
            N = 0;
        }
    }
    CHECK(N == 0 && k->Main != 0, "%s: the passes", Name);
    return 1;
}

/* the pixels of kept target r that are an earlier job's, those of draw 0 and draw 1 of its pass, any other */
static void KeptCount(const KRUN *k, const W64RJ_RECORD *r, ULONG Got[4])
{
    ULONG W = r->E & 0xFFFF, H = r->E >> 16, Row = ((W * 4 + 63) & ~63u) / 4, x, y;

    memset(Got, 0, 4 * sizeof(ULONG));
    for (y = 0; y < H; y++) {
        for (x = 0; x < W; x++) {
            ULONG v = ((const ULONG *)k->L.Cpu[r->Buffer])[y * Row + x];
            Got[v == KT_OLD(x, y) ? 0 : v == KT_NEW(0) ? 1 : v == KT_NEW(1) ? 2 : 3]++;
        }
    }
}

/* a capture with nothing drawn yet: Offscreen's classes and content (snapshots 0..4), on the direct path in place */
static W64U_CAPTURE *KeptCapture(ULONG *T, ULONG *U)
{
    USHORT Want[W64C_DRAWS];
    ULONG NWant;
    W64U_CAPTURE *c = Offscreen(Want, &NWant, 0, 0);

    memset(c->Draw, 0, sizeof(c->Draw));
    c->Draws = 0;
    c->OnePass = c->StepB = c->Direct = c->InPlace = 1;
    *T = c->Snaps;
    NewSnap(c, KT_T, W64C_S_UNKNOWN, 3, 87, KT_W, KT_H, 0, 0x28)->Shape = W64C_SHAPE_ONE;
    *U = c->Snaps;
    NewSnap(c, KT_U, W64C_S_UNKNOWN, 3, 28, 64, 40, 0, 0x28)->Shape = W64C_SHAPE_ONE;
    c->NKept = 2;
    c->Kept[0] = (W64C_KEEP){ KT_T, 71, 5 };
    c->Kept[1] = (W64C_KEEP){ KT_U, 72, 9 };
    return c;
}

/* a draw into T (one that covers x0, y0 - x1, y1) */
static W64C_DRAW *KeptDraw(W64U_CAPTURE *c, ULONG Tex, LONG x0, LONG y0, LONG x1, LONG y1)
{
    W64C_DRAW *d = OtDraw(c, KT_T, KT_W, KT_H, Tex);

    d->Sc[0].left = x0;
    d->Sc[0].top = y0;
    d->Sc[0].right = x1;
    d->Sc[0].bottom = y1;
    return d;
}

static ULONG SampleOf(W64U_CAPTURE *c, ULONG Snap)
{
    OtDraw(c, OT_MAIN, 1080, 2400, Snap)->Srv[1][0].Format = c->Snap[Snap].Format;
    return c->Draws;                                    /* (its index in the job: the preload is draw 0) */
}

/* no record, not the whole frame, the samplers' stand-ins for the reasons Why */
static void KeptNone(const char *Name, const KRUN *k, ULONG Sampler, ULONG Why)
{
    CHECK(k->NKept == 0 && k->Info->KeptNeeds == 0 && k->Info->KeptWrites == 0 && k->Info->PatternWhy == Why &&
          !(k->L.V.H->Flags & W64RJ_F_WHOLE) && (k->Info->Draw[Sampler].Flags & W64RJ_D_PATTERN),
          "%s: %u records, why %x (want %x), flags %x, sampler %x", Name, k->NKept, k->Info->PatternWhy, Why,
          k->L.V.H->Flags, k->Info->Draw[Sampler].Flags);
}

/* the checker refuses record r changed by one field */
static void KeptRefused(const W64U_CAPTURE *c)
{
    static UCHAR Job[W64U_REPLAY_BUF];
    static const char *What[] = { "no flags", "a flag not known", "an offset", "fewer bytes", "a size too large",
                                  "the target", "the stream", "the other's buffer", "the other's key", "filled too" };
    ULONG Why, Bytes, i, m;
    W64RJ_VIEW V;

    for (m = 0; m < sizeof(What) / sizeof(What[0]); m++) {
        W64RJ_RECORD *K[2] = { NULL, NULL }, *Fill = NULL;
        ULONG n = 0;
        const UCHAR *p;
        Bytes = w64u_replay_a1(c, Job, sizeof(Job), &Why);
        CHECK(Bytes != 0 && w64rj_check(Job, Bytes, &V) == 0, "the record tests' job");
        if (Bytes == 0) {
            return;
        }
        for (i = 0, p = V.Rec; i < V.H->Records; i++) {
            W64RJ_RECORD *r = (W64RJ_RECORD *)p;
            if (r->Type == W64RJ_R_KEPT && n < 2) {
                K[n++] = r;
            }
            Fill = r->Type == W64RJ_R_FILL ? r : Fill;
            p += sizeof(*r) + (r->Type == W64RJ_R_DATA || r->Type == W64RJ_R_INFO ? ((r->Bytes + 7) & ~7u) : 0);
        }
        CHECK(n == 2 && Fill != NULL, "the record tests' records: %u", n);
        if (n != 2 || Fill == NULL) {
            return;
        }
        switch (m) {
        case 0: K[0]->D = 0; break;
        case 1: K[0]->D |= 4; break;
        case 2: K[0]->Offset = 64; K[0]->Bytes -= 64; break;
        case 3: K[0]->Bytes -= 64; break;
        case 4: K[0]->E += 64u << 16; break;
        case 5: K[0]->Buffer = V.H->TargetBuffer; K[0]->Bytes = V.Buf[K[0]->Buffer].Bytes; break;
        case 6: K[0]->Buffer = V.H->StreamBuffer; K[0]->Bytes = V.Buf[K[0]->Buffer].Bytes; break;
        case 7: K[1]->Buffer = K[0]->Buffer; K[1]->Bytes = K[0]->Bytes; K[1]->E = K[0]->E; break;
        case 8: K[1]->A = K[0]->A; K[1]->B = K[0]->B; break;
        default: Fill->Buffer = K[0]->Buffer; Fill->Offset = 0; Fill->Bytes = 64; Fill->A = W64RJ_P_WORD; break;
        }
        ((W64RJ_HEADER *)Job)->Crc32 = w64rj_crc32(0, Job + sizeof(W64RJ_HEADER), Bytes - sizeof(W64RJ_HEADER));
        CHECK(w64rj_check(Job, Bytes, &V) == W64RJ_E_RECORD, "a kept record with %s accepted", What[m]);
    }
}

static void TestKept(void)
{
    const ULONG Tex = 3, Unk = 4, All = KT_W * KT_H;
    ULONG T, U, i, n, Got[4];
    W64U_CAPTURE *c;
    const W64RJ_RECORD *r;
    KRUN k;

    /* drawn over what an earlier job left: two draws, the box of tile blocks around them, the rest untouched */
    c = KeptCapture(&T, &U);
    KeptDraw(c, Tex, 40, 50, 70, 90);
    KeptDraw(c, Tex, 60, 80, 100, 100);
    n = SampleOf(c, T);
    if (KeptRun("kept, drawn over", c, &k)) {
        r = KeptRec(&k, KT_T);
        CHECK(k.NKept == 1 && r != NULL && r->B == 71 && r->C == 5 && r->D == (W64RJ_K_NEEDS | W64RJ_K_WRITES) &&
              r->E == (KT_W | KT_H << 16) && k.Info->KeptNeeds == 1 && k.Info->KeptWrites == 1, "kept: the record");
        CHECK((k.L.V.H->Flags & W64RJ_F_WHOLE) && k.Info->PatternWhy == 0 && k.Info->Reserved == 0 &&
              k.Info->Passes == 1 && k.Info->Drawn == 4 && k.Passes == 1, "kept: flags %x, why %x %x, %u drawn, %u "
              "passes", k.L.V.H->Flags, k.Info->PatternWhy, k.Info->Reserved, k.Info->Drawn, k.Passes);
        CHECK(k.Info->Draw[1].Flags == (W64RJ_D_DRAWN | W64RJ_D_OFFSCREEN) && k.Info->Draw[n].Flags == W64RJ_D_DRAWN,
              "kept: draws %x %x", k.Info->Draw[1].Flags, k.Info->Draw[n].Flags);
        if (r != NULL) {
            KeptCount(&k, r, Got);
            CHECK(Got[1] == 30 * 40 - 10 * 10 && Got[2] == 40 * 20 && Got[0] == All - 1100 - 800 && Got[3] == 0,
                  "kept: pixels %u as before, %u and %u drawn, %u other", Got[0], Got[1], Got[2], Got[3]);
            CHECK(k.Region[0] == (32 | 32 << 16) && k.Region[1] == (99 | 127 << 16), "kept: the region %x %x",
                  k.Region[0], k.Region[1]);
            CHECK(k.Filled[r->Buffer] == 0 && k.Main == 2 && k.Tex[1] == r->Buffer, "kept: sampled from its buffer");
        }
        Unload(&k.L);
    }
    /* the same frame where nothing may be kept: two passes, a job that is compared, an event cut: as before */
    c->StepB = c->InPlace = 0;
    c->Direct = 0;
    if (KeptRun("kept, two passes", c, &k)) {
        CHECK(k.Info->Passes == 2, "kept: two passes");
        KeptNone("kept, two passes", &k, n - 1, W64RJ_PW_OFF_INIT);
        Unload(&k.L);
    }
    c->StepB = c->InPlace = 1;
    if (KeptRun("kept, not the direct path", c, &k)) {
        KeptNone("kept, not the direct path", &k, n, W64RJ_PW_OFF_INIT);
        Unload(&k.L);
    }
    c->Direct = c->Cut = 1;
    if (KeptRun("kept, events cut", c, &k)) {
        KeptNone("kept, events cut", &k, n, W64RJ_PW_OFF_INIT);
        Unload(&k.L);
    }
    FreeCapture(c);

    /* a draw at the far corner: the box ends with the target */
    c = KeptCapture(&T, &U);
    KeptDraw(c, U, 98, 149, 100, 150)->Srv[1][0].Format = 28;       /* (it samples another kept one) */
    SampleOf(c, T);
    if (KeptRun("kept, from another kept", c, &k)) {
        r = KeptRec(&k, KT_T);
        CHECK(k.NKept == 2 && r != NULL && r->D == (W64RJ_K_NEEDS | W64RJ_K_WRITES) && KeptRec(&k, KT_U) != NULL &&
              KeptRec(&k, KT_U)->D == W64RJ_K_NEEDS && (k.L.V.H->Flags & W64RJ_F_WHOLE), "kept from kept: records");
        if (r != NULL) {
            KeptCount(&k, r, Got);
            CHECK(Got[0] == All - 2 && Got[1] == 2 && k.Region[0] == (96 | 128 << 16) &&
                  k.Region[1] == (KT_W - 1 | (KT_H - 1) << 16), "kept, corner: %u as before, %u drawn", Got[0], Got[1]);
        }
        Unload(&k.L);
        KeptRefused(c);
    }
    FreeCapture(c);

    /* cleared, then drawn: WRITES only, every pixel the job's, no fill; cleared only: its fill, no record */
    for (i = 0; i < 2; i++) {
        c = KeptCapture(&T, &U);
        OtEvent(c, W64UMD_E_CLEAR_RTV, KT_T, KT_W, KT_H, 0.5f);
        if (i == 0) {
            KeptDraw(c, Tex, 40, 50, 70, 90);
        }
        n = SampleOf(c, T);
        if (KeptRun(i == 0 ? "kept, cleared and drawn" : "kept, cleared only", c, &k)) {
            r = KeptRec(&k, KT_T);
            CHECK((k.L.V.H->Flags & W64RJ_F_WHOLE) && k.Info->Draw[n].Flags == W64RJ_D_DRAWN && k.NKept == 1 - i &&
                  k.Main == 2, "cleared: flags %x, %u records", k.L.V.H->Flags, k.NKept);
            if (i == 0 && r != NULL) {
                KeptCount(&k, r, Got);
                CHECK(k.Region[0] == 0 && k.Region[1] == (KT_W - 1 | (KT_H - 1) << 16), "cleared: the region");
                CHECK(r->C == 5 && r->D == W64RJ_K_WRITES && Got[0] == 0 && Got[1] == 1200 && Got[3] == All - 1200 &&
                      k.Filled[r->Buffer] == 0 && k.Tex[1] == r->Buffer, "cleared and drawn: %u %u %u %u", Got[0],
                      Got[1], Got[2], Got[3]);
            } else if (i == 1) {
                CHECK(k.Filled[k.Tex[1]] == 1 && k.Passes == 0, "cleared only: filled");
            }
            Unload(&k.L);
        }
        FreeCapture(c);
    }

    /* only sampled: NEEDS, no pass, untouched; never written by a frame: not known, as before */
    for (i = 0; i < 2; i++) {
        c = KeptCapture(&T, &U);
        c->Kept[1].Gen = i == 0 ? 9 : 0;
        n = SampleOf(c, U);
        if (KeptRun(i == 0 ? "kept, only sampled" : "never written, sampled", c, &k)) {
            r = KeptRec(&k, KT_U);
            if (i == 0) {
                CHECK(k.NKept == 1 && r != NULL && r->B == 72 && r->C == 9 && r->D == W64RJ_K_NEEDS && k.Passes == 0 &&
                      (k.L.V.H->Flags & W64RJ_F_WHOLE) && k.Info->PatternWhy == 0 && k.Info->KeptWrites == 0 &&
                      k.Info->Draw[n].Flags == W64RJ_D_DRAWN, "only sampled: flags %x", k.L.V.H->Flags);
                if (r != NULL) {
                    KeptCount(&k, r, Got);
                    CHECK(Got[0] == 64 * 40 && k.Tex[1] == r->Buffer, "only sampled: its buffer");
                }
            } else {
                KeptNone("never written, sampled", &k, n, W64RJ_PW_UNKNOWN);
            }
            Unload(&k.L);
        }
        FreeCapture(c);
    }

    /* more of them than records: the rest as before */
    c = KeptCapture(&T, &U);
    for (i = 0; i < W64RJ_KEPT_MOST + 2; i++) {
        n = c->Snaps;
        NewSnap(c, 400 + i, W64C_S_UNKNOWN, 3, 87, 64, 64, 0, 0x28)->Shape = W64C_SHAPE_ONE;
        c->Kept[c->NKept++] = (W64C_KEEP){ 400 + i, 80 + i, 1 };
        SampleOf(c, n);
    }
    if (KeptRun("kept, too many", c, &k)) {
        CHECK(k.NKept == W64RJ_KEPT_MOST && k.Info->PatternWhy == W64RJ_PW_UNKNOWN &&
              !(k.L.V.H->Flags & W64RJ_F_WHOLE), "too many: %u records, why %x", k.NKept, k.Info->PatternWhy);
        Unload(&k.L);
    }
    FreeCapture(c);

    /* writes the job cannot carry: no record. 0: drawn again after it was sampled; 1: a copy into it first; 2: a copy
       after; 3: a draw into it from content not known; 4: cleared, drawn, sampled, drawn again (its first draw and
       sampler as before) */
    for (i = 0; i < 5; i++) {
        static const char *Name[] = { "kept, sampled then drawn", "kept, a copy first", "kept, a copy after",
                                      "kept, from a stand-in", "cleared, sampled then drawn" };
        c = KeptCapture(&T, &U);
        if (i == 1) {
            OtEvent(c, W64UMD_E_COPY, KT_T, KT_W, KT_H, 0);
        } else if (i == 4) {
            OtEvent(c, W64UMD_E_CLEAR_RTV, KT_T, KT_W, KT_H, 0.5f);
        }
        KeptDraw(c, i == 3 ? Unk : Tex, 40, 50, 70, 90);
        n = SampleOf(c, T);
        if (i == 0 || i == 4) {
            KeptDraw(c, Tex, 0, 0, 10, 10);
            SampleOf(c, Tex);                           /* (the last draw's target is the frame's) */
        } else if (i == 2) {
            OtEvent(c, W64UMD_E_COPY, KT_T, KT_W, KT_H, 0);
        }
        if (KeptRun(Name[i], c, &k)) {
            if (i < 4) {
                KeptNone(Name[i], &k, n, W64RJ_PW_OFF_INIT);
                CHECK(k.Passes == 0 && k.Info->Draw[n - 1].Flags == W64RJ_W_ORDER << 8, "%s: %u passes, the draw %x",
                      Name[i], k.Passes, k.Info->Draw[n - 1].Flags);
            } else {
                CHECK(k.NKept == 0 && k.Info->Draw[n].Flags == W64RJ_D_DRAWN && k.Filled[k.Tex[1]] == 1 &&
                      k.Info->Draw[n + 1].Flags == W64RJ_W_ORDER << 8, "%s: %u records", Name[i], k.NKept);
            }
            Unload(&k.L);
        }
        FreeCapture(c);
    }
    printf("kept targets: drawn over in place, started anew, only sampled; no record where a write is not the job's\n");
}

int main(int argc, char **argv)
{
    const char *Report = argc > 1 ? argv[1] : "/mnt/c/AkiWP/re/r152-umd1.bin";
    const char *Blobs = argc > 2 ? argv[2] : "/mnt/c/AkiWP/re/gpu/dxbc/blobs";
    UCHAR *File = NULL;
    long n = 0;
    FILE *f;
    REPORT r;
    ULONG i, Found = 0, Unique = 0, Why, Bytes;
    W64U_CAPTURE *c;
    W64RJ_A1INFO Info;

    TestBlend();
    TestSampler();
    TestFormats();
    TestCompare();
    CHECK(w64u_cc_ready() == 0, "compiler");
    TestOffscreen();
    TestKept();

    f = fopen(Report, "rb");
    if (f == NULL) {
        printf("no r152 report at %s: the capture tests skipped\n", Report);
        return gFails != 0;
    }
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    File = (UCHAR *)malloc(n);
    if (fread(File, 1, n, f) != (size_t)n) {
        n = 0;
    }
    fclose(f);
    memset(&r, 0, sizeof(r));
    /* the reports in the file (not aligned there): each copied out before it is read */
    for (i = 0; i + sizeof(W64UMD_REPORT) <= (ULONG)n; i++) {
        ULONG Magic;
        memcpy(&Magic, File + i, 4);
        if (Magic == 0x52343657u) {
            UCHAR *Copy = (UCHAR *)malloc(n - i);
            memcpy(Copy, File + i, n - i);
            if (ParseReport(Copy, (ULONG)n - i, &r) == 0) {
                free(File);
                File = Copy;
                break;
            }
            free(Copy);
        }
    }
    CHECK(r.Frame != NULL, "no captured frame in %s", Report);
    if (r.Frame == NULL) {
        return 1;
    }
    LoadBlobs(Blobs);
    printf("r152: frame after %u presents, %u events (%u draws), %u objects, %u shaders; %u dwmcore blobs\n",
           r.Frame->Number, r.NEv, r.Frame->Draws, r.NObj, r.NSh, gNBlob);

    /* the synthetic frame */
    c = Synthetic(&r);
    Why = RunCapture("synthetic", c, &Info, &Bytes);
    if (Why == 0) {
        static const USHORT Want[10] = { W64RJ_D_CLEAR, W64RJ_D_DRAWN, W64RJ_D_DRAWN | W64RJ_D_PATTERN, W64RJ_D_DRAWN,
                                         W64RJ_W_TARGET << 8, W64RJ_W_LATE_CLEAR << 8, W64RJ_W_BLEND << 8,
                                         W64RJ_W_DEPTH << 8, W64RJ_W_TOPOLOGY << 8, W64RJ_D_DRAWN };
        for (i = 0; i < 10; i++) {
            CHECK(Info.Draw[i].Flags == Want[i], "synthetic draw %u: flags %x, want %x", i, Info.Draw[i].Flags,
                  Want[i]);
        }
        CHECK(Info.Draw[2].Y0 == 2816 && Info.Draw[2].Y1 == 3200 && Info.Draw[1].X1 == 1440, "rectangles");
        CHECK(Info.Drawn == 4 && Info.FrameDraws == 10, "synthetic counts");
    }
    FreeCapture(c);

    /* r152 as captured: state only */
    c = CaptureOfReport(&r, 0, &Found, &Unique);
    printf("r152 shaders: %u of %u from dwmcore's blobs, the others stand-ins\n", Unique, c->NShader);
    Why = RunCapture("r152 as captured", c, &Info, &Bytes);
    if (Why == 0) {
        for (i = 0; i < Info.Draws; i++) {
            if (Info.Draw[i].Flags & W64RJ_D_DRAWN) {
                CHECK(Info.Draw[i].Flags & W64RJ_D_MISSING, "r152 draw %u: content not known, not flagged", i);
            }
        }
        CHECK(Info.Drawn == r.Frame->Draws, "r152: %u of %u draws", Info.Drawn, r.Frame->Draws);
    }
    FreeCapture(c);

    /* r152 with content where the UMD would have it */
    c = CaptureOfReport(&r, 1, &Found, &Unique);
    Why = RunCapture("r152 with content", c, &Info, &Bytes);
    if (Why == 0) {
        CHECK(Info.Drawn == r.Frame->Draws, "r152 with content: %u of %u draws", Info.Drawn, r.Frame->Draws);
        /* the first draw samples the surface of another process: a pattern; the others know everything */
        CHECK(Info.Draw[0].Flags == (W64RJ_D_DRAWN | W64RJ_D_PATTERN), "r152 draw 0: %x", Info.Draw[0].Flags);
        for (i = 1; i < Info.Draws; i++) {
            CHECK(Info.Draw[i].Flags == W64RJ_D_DRAWN, "r152 draw %u: %x", i, Info.Draw[i].Flags);
        }
        for (i = 0; i < Info.Draws; i++) {
            printf("  draw %u: flags %02x why %u rectangle %u,%u-%u,%u\n", i, Info.Draw[i].Flags & 0xff,
                   W64RJ_D_WHY(Info.Draw[i].Flags), Info.Draw[i].X0, Info.Draw[i].Y0, Info.Draw[i].X1,
                   Info.Draw[i].Y1);
        }
    }
    FreeCapture(c);

    /* A2: the opened surface read by the miniport, then not readable (each pass's pattern) */
    c = CaptureOfReport(&r, 2, &Found, &Unique);
    gSurfReads = 0;
    Why = RunCapture("r152 with the surface", c, &Info, &Bytes);
    if (Why == 0) {
        CHECK(Info.Drawn == r.Frame->Draws && Info.Surfaces == 1 && gSurfReads == 2, "surface: %u drawn, %u surfaces, "
              "%u reads", Info.Drawn, Info.Surfaces, gSurfReads);
        CHECK(Info.Draw[0].Flags == (W64RJ_D_DRAWN | W64RJ_D_SURFACE), "r152 draw 0 with the surface: %x",
              Info.Draw[0].Flags);
        for (i = 1; i < Info.Draws; i++) {
            CHECK(Info.Draw[i].Flags == W64RJ_D_DRAWN, "r152 draw %u: %x", i, Info.Draw[i].Flags);
        }
        /* the checker refuses a surface record of rows shorter than its width */
        {
            static UCHAR Job[W64U_REPLAY_BUF];
            ULONG W2, n = w64u_replay_a1(c, Job, sizeof(Job), &W2), Found2 = 0;
            W64RJ_VIEW V;
            CHECK(n != 0 && w64rj_check(Job, n, &V) == 0, "surface job");
            if (n != 0 && w64rj_check(Job, n, &V) == 0) {
                const UCHAR *p = V.Rec;
                for (i = 0; i < V.H->Records; i++) {
                    W64RJ_RECORD *Rr = (W64RJ_RECORD *)p;
                    if (Rr->Type == W64RJ_R_SURFACE) {
                        Found2++;
                        CHECK(Rr->A == SURF_KM(Rr->A & 0xFFFF) && Rr->B == SURF_W && Rr->C == SURF_H &&
                              Rr->D >= SURF_W * 4 && (Rr->E == W64RJ_A1_SEED1 || Rr->E == W64RJ_A1_SEED2),
                              "surface record %u", i);
                        Rr->D = Rr->B * 4 - 4;
                        ((W64RJ_HEADER *)Job)->Crc32 = w64rj_crc32(0, Job + sizeof(W64RJ_HEADER),
                                                                   n - sizeof(W64RJ_HEADER));
                        CHECK(w64rj_check(Job, n, &V) == W64RJ_E_RECORD, "a short surface row accepted");
                        break;
                    }
                    p += sizeof(*Rr) + (Rr->Type == W64RJ_R_DATA || Rr->Type == W64RJ_R_INFO ? ((Rr->Bytes + 7) & ~7u)
                                                                                              : 0);
                }
                CHECK(Found2 == 1, "no surface record");
            }
        }
    }
    gSurfFail = 1;
    Why = RunCapture("r152, the surface not readable", c, &Info, &Bytes);
    gSurfFail = 0;
    CHECK(Why == 0 && Info.Draw[0].Flags == (W64RJ_D_DRAWN | W64RJ_D_SURFACE), "surface fallback");
    FreeCapture(c);

    /* the kept loop (UmdConfig KEEP): this frame does not clear its target, so two passes still (r168: one pass
       compared the pixels no draw touched as the pass's clear colour) */
    c = CaptureOfReport(&r, 3, &Found, &Unique);
    c->OnePass = 1;
    gSurfReads = 0;
    Why = RunCapture("r152 with the surface, kept loop, no clear", c, &Info, &Bytes);
    CHECK(Why == 0 && Info.Passes == 2 && Info.Surfaces == 1 && Info.Draw[0].Flags == (W64RJ_D_DRAWN | W64RJ_D_SURFACE),
          "kept loop without a clear: why %u, %u passes, %u surfaces, draw 0 %x", Why, Info.Passes, Info.Surfaces,
          Info.Draw[0].Flags);
    /* step B: one pass, the preload first (from the base buffer), the surface at its own pitch, one sentinel fill */
    c->StepB = 1;
    gSurfReads = 0;
    Why = RunCapture("r152 with the surface, step B", c, &Info, &Bytes);
    CHECK(Why == 0 && Info.Passes == 1 && Info.Surfaces == 1 && gSurfReads == 1 && Info.Draws == c->Draws + 1 &&
          Info.Draw[0].Flags == W64RJ_D_DRAWN && Info.Draw[1].Flags == (W64RJ_D_DRAWN | W64RJ_D_SURFACE),
          "step B: why %u, %u passes, %u surfaces, %u reads, %u draws, draw 0 %x, draw 1 %x", Why, Info.Passes,
          Info.Surfaces, gSurfReads, Info.Draws, Info.Draw[0].Flags, Info.Draw[1].Flags);
    {
        static UCHAR Job[W64U_REPLAY_BUF];
        ULONG W2, n = w64u_replay_a1(c, Job, sizeof(Job), &W2), Surf = 0, Fills = 0, Base = 0;
        W64RJ_VIEW V;
        if (n != 0 && w64rj_check(Job, n, &V) == 0) {
            const UCHAR *p = V.Rec;
            for (i = 0; i < V.H->Records; i++) {
                const W64RJ_RECORD *Rr = (const W64RJ_RECORD *)p;
                Surf += Rr->Type == W64RJ_R_SURFACE && Rr->D == SURF_PITCH;
                Fills += Rr->Type == W64RJ_R_FILL && Rr->A == W64RJ_P_WORD;
                p += sizeof(*Rr) + (Rr->Type == W64RJ_R_DATA || Rr->Type == W64RJ_R_INFO ? ((Rr->Bytes + 7) & ~7u) : 0);
            }
            for (i = 0; i < V.H->Buffers; i++) {
                Base += V.Buf[i].Flags == W64RJ_B_BASE && V.Buf[i].Bytes == W64RJ_BASE_STRIDE(V.H->TargetWidth) * V.H->TargetHeight;
            }
            CHECK((V.H->Flags & (W64RJ_F_STEPB | W64RJ_F_CLEARS)) == W64RJ_F_STEPB, "step B: flags %x", V.H->Flags);
        }
        CHECK(n != 0 && Surf == 1 && Fills == 1 && Base == 1, "step B: %u bytes, %u surface records at the surface's "
              "pitch, %u sentinel fills, %u base buffers", n, Surf, Fills, Base);
    }
    c->StepB = 0;
    if (getenv("W64UMD_BENCH") != NULL && atoi(getenv("W64UMD_BENCH")) > 0) {
        Bench(c, (ULONG)atoi(getenv("W64UMD_BENCH")));
    }
    FreeCapture(c);
    c = CaptureOfReport(&r, 1, &Found, &Unique);
    c->OnePass = 1;
    Why = RunCapture("r152 with content, one pass asked (a pattern stands in)", c, &Info, &Bytes);
    CHECK(Why == 0 && Info.Passes == 2, "patterns: %u passes", Info.Passes);
    FreeCapture(c);

    /* B0's statistics: verdicts, the worst replay, the ranges, the stops */
    {
        static W64RJ_LOOP L;
        W64RJ_COUNTS Good, Bad;
        ULONG Stop1, Stop2, Stop3;

        memset(&Good, 0, sizeof(Good));
        Good.Compared = Good.Exact = 691200;
        Bad = Good;
        Bad.Exact = 600000;
        Bad.Different = 91200;
        w64rj_range_add(&L.GpuUs, 12000);
        w64rj_range_add(&L.GpuUs, 14000);
        w64rj_range_add(&L.GpuUs, 10000);
        Stop1 = w64rj_loop_replay(&L, 10, W64RJ_S_DONE, 0, 0, 0, 0, &Good, 1);
        Stop2 = w64rj_loop_replay(&L, 14, W64RJ_S_DONE, 0, 0, 0, 0, &Bad, 1);
        w64rj_loop_replay(&L, 18, W64RJ_S_DONE, 0, 0, 0, 0, &Good, 0);
        w64rj_loop_refused(&L, 3);
        w64rj_loop_refused(&L, 99);
        Stop3 = w64rj_loop_replay(&L, 22, W64RJ_S_DONE, 0, (LONG)0xC00000B5, 0, 0, &Good, 1);
        w64rj_loop_replay(&L, 26, -W64RJ_S_SUBMITTED, (LONG)0xC0000001, 0, 0, 0, NULL, 0);
        CHECK(Stop1 == 0 && Stop2 == 0 && Stop3 == W64RJ_STOP_TIMEOUT && L.Stopped == W64RJ_STOP_TIMEOUT &&
              L.StopFrame == 22, "loop stops: %u %u %u, stopped %u at %u", Stop1, Stop2, Stop3, L.Stopped,
              L.StopFrame);
        CHECK(L.Replays == 5 && L.Verdict[2] == 2 && L.Verdict[0] == 1 && L.Verdict[1] == 0 && L.NoReference == 1 &&
              L.WorstDifferent == 91200 && L.WorstFrame == 14 && L.Compared == 3 * 691200ull,
              "loop: %u replays, verdicts %u/%u/%u, worst %u at %u", L.Replays, L.Verdict[0], L.Verdict[1],
              L.Verdict[2], L.WorstDifferent, L.WorstFrame);
        CHECK(L.Refused[3] == 1 && L.Refused[W64RJ_WHYS - 1] == 1, "loop: refusals");
        CHECK(L.GpuUs.N == 3 && L.GpuUs.Min == 10000 && L.GpuUs.Max == 14000 && w64rj_range_avg(&L.GpuUs) == 12000,
              "loop: range %u %u %u", L.GpuUs.Min, w64rj_range_avg(&L.GpuUs), L.GpuUs.Max);
        CHECK(w64rj_loop_replay(&L, 30, W64RJ_S_DONE, 0, (LONG)0xC0000005, 0x41, 0x1000, NULL, 1) ==
              W64RJ_STOP_FAULT && L.Stopped == W64RJ_STOP_TIMEOUT, "loop: a fault after the stop keeps the first");
        printf("loop statistics: verdict histogram, worst replay, ranges, first stop kept\n");
    }

    /* nothing to replay */
    c = (W64U_CAPTURE *)calloc(1, sizeof(*c));
    CHECK(w64u_replay_a1(c, File, 0x1000, &Why) == 0 && Why == 10, "an empty capture: why %u", Why);
    CHECK(w64u_replay_a1(NULL, File, 0x1000, &Why) == 0 && Why == 10, "no capture");
    free(c);
    free(File);
    printf("replay A1 test: %s (%d failures)\n", gFails ? "FAILED" : "passed", gFails);
    return gFails != 0;
}
