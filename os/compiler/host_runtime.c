/* host_runtime.c -- what the compiler needs from outside (cc.h section 1), on the PC:
 * the C library does what runtime.c does on DeviOS. */
#include "cc.h"
#include <stdio.h>
#include <stdlib.h>

uint32_t syscall_print(const char *s)
{
    fputs(s, stdout);
    return 0;
}

uint32_t syscall_read_file(const char *path, char *buf, uint32_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 1;
    uint32_t cap = *len;
    uint32_t n = (uint32_t)fread(buf, 1, cap, f);
    fclose(f);
    *len = n;
    return 0;
}

void *heap_alloc(uint32_t size) { return malloc(size); }
