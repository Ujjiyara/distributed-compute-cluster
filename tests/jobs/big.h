// big.h - A ~0.7 MB program, for the cache size limit test (Section 13):
// with OSN_CACHE_SIZE_MB=2, submit big_a, big_b, big_a, big_c and big_b
// must be the one evicted. Each big_*.c defines VARIANT before including this.
#include <stdio.h>

// Initialized data is stored in the file, so this makes the binary ~700 KB.
char padding[700 * 1024] = { VARIANT[0] };

int main(void)
{
    printf("big_%s: %zu KB of padding, first byte '%c'\n", VARIANT, sizeof padding / 1024,
           padding[0]);
    return 0;
}
