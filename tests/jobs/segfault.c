// segfault - Writes through a NULL pointer.
// Tests: crash diagnosis "Terminated by signal 11 (SIGSEGV - Segmentation Fault)".
#include <stdio.h>

int main(void)
{
    printf("About to write through a NULL pointer...\n");
    fflush(stdout);
    volatile int *p = NULL;
    *p = 42;
    return 0;
}
