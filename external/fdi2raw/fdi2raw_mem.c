/* Peekaboo: what fdi2raw.c takes from the rest of UAE - a zfile over memory, the CRC-32 and a
 * silent write_log. Not part of upstream. GPL-2.0-or-later, as fdi2raw.c. */
#include "fdi2raw_mem.h"
#include "compat/crc32.h"
#include "compat/zfile.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct zfile
{
    const uae_u8* data;
    size_t len;
    size_t pos;
};

struct zfile* fdi2raw_mem_open(const uae_u8* data, size_t len)
{
    struct zfile* z = (struct zfile*)calloc(1, sizeof(struct zfile));
    if (z) {
        z->data = data;
        z->len = len;
    }
    return z;
}

void fdi2raw_mem_close(struct zfile* z)
{
    free(z);
}

int zfile_fseek(struct zfile* z, uae_s64 offset, int mode)
{
    uae_s64 base = 0;
    if (mode == SEEK_CUR)
        base = (uae_s64)z->pos;
    else if (mode == SEEK_END)
        base = (uae_s64)z->len;
    base += offset;
    if (base < 0)
        base = 0;
    if ((uae_u64)base > z->len)
        base = (uae_s64)z->len;
    z->pos = (size_t)base;
    return 0;
}

/* A short read leaves the rest of the buffer as it was; fdi2raw only reads the header and
 * whole tracks the track table says are there, so a truncated image reads garbage for the
 * missing tail rather than past the end. */
size_t zfile_fread(void* b, size_t l1, size_t l2, struct zfile* z)
{
    size_t want = l1 * l2;
    size_t have = z->pos < z->len ? z->len - z->pos : 0;
    size_t n = want < have ? want : have;
    if (n)
        memcpy(b, z->data + z->pos, n);
    z->pos += n;
    return l1 ? n / l1 : 0;
}

uae_u32 zfile_ftell32(struct zfile* z)
{
    return (uae_u32)z->pos;
}

uae_u32 get_crc32(void* vbuf, int len)
{
    static uae_u32 table[256];
    static int made;
    const uae_u8* buf = (const uae_u8*)vbuf;
    uae_u32 crc = 0xffffffff;
    if (!made) {
        for (uae_u32 n = 0; n < 256; n++) {
            uae_u32 c = n;
            for (int k = 0; k < 8; k++)
                c = (c & 1) ? 0xedb88320 ^ (c >> 1) : c >> 1;
            table[n] = c;
        }
        made = 1;
    }
    while (len-- > 0)
        crc = table[(crc ^ *buf++) & 0xff] ^ (crc >> 8);
    return crc ^ 0xffffffff;
}

void write_log(const TCHAR* format, ...)
{
    (void)format;
}
