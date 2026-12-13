/*
 * w64gpucc_test: runs the w64gpucc self-test. Output goes to stdout, or to the file named by the first argument
 * (the Windows build is a GUI-subsystem program without a console). Exit code 0 on success, 1 on failure.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <stdio.h>

#include "w64gpucc.h"

int
main(int argc, char **argv)
{
   FILE *log = stdout;
   if (argc > 1 && !(log = fopen(argv[1], "w")))
      return 1;
   int ret = w64gpucc_selftest(log);
   fflush(log);
   if (log != stdout)
      fclose(log);
   return ret;
}
