/*
 * util_qsort_adapter in C. Mesa defines it in src/util/u_qsort.cpp, the only C++ file the compiler would need; with
 * HAVE_QSORT_S (Windows) util_qsort_r (u_qsort.h) calls qsort_s through it. On Linux HAVE_GNU_QSORT_R is used and
 * this is unreferenced.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "util/u_qsort.h"

int
util_qsort_adapter(void *ctx, const void *elem1, const void *elem2)
{
   struct util_qsort_adapter_data *data = ctx;
   return data->compar(elem1, elem2, data->args);
}
