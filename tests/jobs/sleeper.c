// sleeper - Prints a line every second for 20 seconds, mostly sleeping.
// Tests: live `logs -f`, wall-clock timeout, dead-worker rescue.
#include <stdio.h>
#include <unistd.h>

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);   // a file is fully buffered otherwise
    for (int i = 1; i <= 20; i++) {
        printf("tick %d\n", i);
        sleep(1);
    }
    return 0;
}
