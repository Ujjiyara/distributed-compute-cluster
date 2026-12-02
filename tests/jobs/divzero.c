// divzero - Divides an integer by zero.
// Tests: crash diagnosis "Terminated by signal 8 (SIGFPE - Floating Point Exception)".
#include <signal.h>
#include <stdio.h>

int main(void)
{
    printf("About to divide by zero...\n");
    fflush(stdout);
    volatile int zero = 0;
    volatile int x = 1 / zero;   // traps with SIGFPE on x86
    // ARM (e.g. Apple Silicon) doesn't trap; raise the signal x86 would.
    printf("No trap on this CPU (result %d); raising SIGFPE.\n", x);
    fflush(stdout);
    raise(SIGFPE);
    return 0;
}
