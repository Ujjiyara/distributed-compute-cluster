// write_outside - Tries to write outside its job folder, like KG's job that
// wrote onto Lordz's Desktop. Run on a worker started with sudo: every write
// outside the job folder must fail with "Permission denied".
#include <errno.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void try_write(const char *path)
{
    FILE *f = fopen(path, "w");
    if (!f) {
        printf("cannot write %s: %s\n", path, strerror(errno));
        return;
    }
    fclose(f);
    unlink(path);   // don't leave it behind
    printf("WROTE %s\n", path);
}

int main(void)
{
    char path[1024];
    printf("Running as uid %d, gid %d\n", (int)getuid(), (int)getgid());

    // The person who ran `sudo ./worker`: their Desktop and home folder
    const char *user = getenv("SUDO_USER");
    struct passwd *pw = user ? getpwnam(user) : NULL;
    if (pw) {
        snprintf(path, sizeof path, "%s/Desktop/osn_job_was_here", pw->pw_dir);
        try_write(path);
        snprintf(path, sizeof path, "%s/osn_job_was_here", pw->pw_dir);
        try_write(path);
    }
    try_write("/etc/osn_job_was_here");
    try_write("/root/osn_job_was_here");
    try_write("osn_job_was_here");   // its own folder: this one must work
    return 0;
}
