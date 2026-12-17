/* Peekaboo: run fdi2raw over an FDI held in memory. Not part of upstream. */
#ifndef FDI2RAW_MEM_H
#define FDI2RAW_MEM_H

#include <stddef.h>

#include "compat/uae_types.h"

/* Before fdi2raw.h, whose prototypes name it: C would scope it to the parameter list. */
struct zfile;

#include "fdi2raw.h"

#ifdef __cplusplus
extern "C" {
#endif

/* A zfile reading `len` bytes at `data`. The bytes are not copied: they must outlive it. */
struct zfile* fdi2raw_mem_open(const uae_u8* data, size_t len);
void fdi2raw_mem_close(struct zfile* z);

#ifdef __cplusplus
}
#endif

#endif
