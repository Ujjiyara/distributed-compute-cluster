// checkpoint_counter - Counts to 30, one step a second, saving its count in
// $OSN_CHECKPOINT_DIR/state after every step (temp file, then rename, so a
// half-written checkpoint is never seen). On start it resumes from the saved
// count; on SIGTERM (migrate) it saves and exits at once.
// Tests: checkpoints, migrate, resuming after a dead worker or preemption.
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define TARGET 30

static volatile sig_atomic_t g_stop;

static void on_term(int sig)
{
    (void)sig;
    g_stop = 1;
}

static void save(const char *dir, int count)
{
    char tmp[1024], path[1024];
    snprintf(tmp, sizeof tmp, "%s/state.tmp", dir);
    snprintf(path, sizeof path, "%s/state", dir);
    FILE *f = fopen(tmp, "w");
    if (!f)
        return;
    fprintf(f, "%d\n", count);
    if (fclose(f) == 0)
        rename(tmp, path);
}

static int load(const char *dir)
{
    char path[1024];
    int count = 0;
    snprintf(path, sizeof path, "%s/state", dir);
    FILE *f = fopen(path, "r");
    if (f) {
        if (fscanf(f, "%d", &count) != 1)
            count = 0;
        fclose(f);
    }
    return count;
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_term;   // no SA_RESTART: sleep() returns early
    sigaction(SIGTERM, &sa, NULL);

    const char *dir = getenv("OSN_CHECKPOINT_DIR");
    int count = dir ? load(dir) : 0;
    if (count > 0)
        printf("Resuming from checkpoint: count %d\n", count);
    else
        printf("No checkpoint: starting from 0\n");

    while (count < TARGET) {
        sleep(1);
        if (g_stop) {
            if (dir)
                save(dir, count);
            printf("SIGTERM: saved count %d, exiting\n", count);
            return 0;
        }
        count++;
        printf("count %d\n", count);
        if (dir)
            save(dir, count);
    }
    printf("Done: counted to %d\n", TARGET);
    return 0;
}
