/* Peekaboo: fdi2raw.c reads its image through these three calls; fdi2raw_mem.c answers them
 * from a buffer in memory. Not part of upstream. */
#ifndef FDI2RAW_COMPAT_ZFILE_H
#define FDI2RAW_COMPAT_ZFILE_H

#include "sysdeps.h"

#ifdef __cplusplus
extern "C" {
#endif
struct zfile;
int zfile_fseek(struct zfile* z, uae_s64 offset, int mode);
size_t zfile_fread(void* b, size_t l1, size_t l2, struct zfile* z);
uae_u32 zfile_ftell32(struct zfile* z);
#ifdef __cplusplus
}
#endif

#endif
