// memleak - Leaks 10 MB every 250 ms and touches it, so RAM really grows.
// Tests: the -ram limit (RLIMIT_AS), live RAM telemetry. Stops at 2 GB.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define STEP_MB 10

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    for (int mb = STEP_MB; mb <= 2048; mb += STEP_MB) {
        char *p = malloc(STEP_MB * 1024 * 1024);
        if (!p) {
            printf("Allocation failed after %d MB.\n", mb - STEP_MB);
            return 1;
        }
        memset(p, 1, STEP_MB * 1024 * 1024);
        printf("Leaked %d MB\n", mb);
        usleep(250 * 1000);
    }
    printf("Reached 2048 MB without hitting a limit.\n");
    return 0;
}
