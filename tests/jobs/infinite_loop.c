// infinite_loop - Burns CPU forever.
// Tests: wall-clock and RLIMIT_CPU timeouts, cancel, preemption.
#include <stdio.h>

int main(void)
{
    printf("Spinning forever...\n");
    fflush(stdout);
    for (volatile unsigned long n = 0;; n++)
        ;
}
