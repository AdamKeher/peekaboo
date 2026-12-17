/* Peekaboo: the CRC fdi2raw.c checks an FDI 2.1 header with. Not part of upstream. */
#ifndef FDI2RAW_COMPAT_CRC32_H
#define FDI2RAW_COMPAT_CRC32_H

#include "sysdeps.h"

#ifdef __cplusplus
extern "C" {
#endif
uae_u32 get_crc32(void* vbuf, int len);
#ifdef __cplusplus
}
#endif

#endif
