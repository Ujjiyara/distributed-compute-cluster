// hello - Prints where and as whom it runs, on stdout and stderr.
// Tests: basic run, output capture, the job folder, later the cache.
#include <stdio.h>
#include <unistd.h>

int main(void)
{
    char cwd[512];
    printf("Hello from a job! pid %d, uid %d\n", (int)getpid(), (int)getuid());
    printf("Working directory: %s\n", getcwd(cwd, sizeof cwd) ? cwd : "(unknown)");
    fprintf(stderr, "This line was written to stderr.\n");
    return 0;
}
