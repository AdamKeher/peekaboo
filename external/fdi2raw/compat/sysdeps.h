/* Peekaboo: the few UAE definitions fdi2raw.c takes from sysdeps.h. Not part of upstream. */
#ifndef FDI2RAW_COMPAT_SYSDEPS_H
#define FDI2RAW_COMPAT_SYSDEPS_H

#include <stddef.h>
#include <stdlib.h>

#include "uae_types.h"

typedef char uae_char;
typedef char TCHAR;

#ifndef _T
#define _T(x) x
#endif
#define STATIC_INLINE static inline

#define xmalloc(type, num) ((type*)malloc(sizeof(type) * (num)))
#define xcalloc(type, num) ((type*)calloc(sizeof(type), num))
#define xfree(p) free(p)

/* fdi2raw jitters a pulse between its minimum and maximum. FdiConverter passes neither, so
   nothing it decodes depends on these. */
#define uaerand() rand()
#define UAE_RAND_MAX RAND_MAX

#ifdef __cplusplus
extern "C" {
#endif
void write_log(const TCHAR* format, ...);
#ifdef __cplusplus
}
#endif

#endif
