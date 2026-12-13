/*
 * Stand-ins for the parts of Mesa's panfrost compiler we do not vendor. pan_compiler.c dispatches on the GPU
 * architecture; arch < 9 never reaches these on a Mali-G715 (arch 11):
 *  - the Midgard backend (arch 4/5: T6xx-T8xx),
 *  - the Bifrost (arch 6/7: G71-G76) disassembler.
 * Called anyway, they report it and abort, like Mesa's own UNREACHABLE.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <stdio.h>
#include <stdlib.h>

#include "panfrost/compiler/bifrost/bifrost/disassemble.h"
#include "panfrost/compiler/midgard/disassemble.h"
#include "panfrost/compiler/midgard/midgard_compile.h"

static void
not_vendored(const char *what)
{
   fprintf(stderr, "w64gpucc: %s is not part of the vendored Mesa subset\n", what);
   abort();
}

bool
midgard_will_dump_shaders(void)
{
   return false;
}

void
midgard_preprocess_nir(nir_shader *nir, uint64_t gpu_id)
{
   (void)nir, (void)gpu_id;
   not_vendored("midgard_preprocess_nir");
}

void
midgard_postprocess_nir(nir_shader *nir, uint64_t gpu_id)
{
   (void)nir, (void)gpu_id;
   not_vendored("midgard_postprocess_nir");
}

void
midgard_compile_shader_nir(nir_shader *nir, const struct pan_compile_inputs *inputs, struct util_dynarray *binary,
                           struct pan_shader_info *info)
{
   (void)nir, (void)inputs, (void)binary, (void)info;
   not_vendored("midgard_compile_shader_nir");
}

void
disassemble_midgard(FILE *fp, const void *code, size_t size, uint64_t gpu_id, bool verbose)
{
   (void)code, (void)size, (void)gpu_id, (void)verbose;
   fprintf(fp, "(Midgard disassembler not vendored)\n");
}

void
disassemble_bifrost(FILE *fp, const void *code, size_t size, bool verbose)
{
   (void)code, (void)size, (void)verbose;
   fprintf(fp, "(Bifrost disassembler not vendored)\n");
}
