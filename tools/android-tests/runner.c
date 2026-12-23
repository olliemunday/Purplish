// Runs one test with a time limit and writes how it ended: exit code or signal, seconds, peak memory.
//   runner [-k] <seconds> <result file> <program> [args...]
// The signal mask and the handlers are reset first, because an app process hands blocked and ignored signals to
// its children; -k keeps what was inherited. The program's output starts with the context it ran in ("# ..."
// lines): SELinux domain, system-call filter and blocked signals.
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static void show(const char *path, const char *const *keys) {
    char line[256];
    FILE *f = fopen(path, "r");
    if (!f) return;
    while (fgets(line, sizeof line, f)) {
        if (!keys) {
            printf("# domain %s\n", line);
            break;
        }
        for (const char *const *k = keys; *k; k++)
            if (!strncmp(line, *k, strlen(*k))) printf("# %s", line);
    }
    fclose(f);
}

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

int main(int argc, char **argv) {
    int keep = argc > 1 && !strcmp(argv[1], "-k");
    argv += keep, argc -= keep;
    if (argc < 4) return fprintf(stderr, "usage: runner [-k] seconds result program [args...]\n"), 2;
    const double limit = atof(argv[1]), start = now();
    const pid_t pid = fork();
    if (pid < 0) return perror("fork"), 2;
    if (!pid) {
        setpgid(0, 0);
        if (!keep) {
            sigset_t none;
            sigemptyset(&none);
            sigprocmask(SIG_SETMASK, &none, NULL);
            for (int s = 1; s < 32; s++) signal(s, SIG_DFL);
            for (int fd = 3; fd < 1024; fd++) close(fd);   // adb shell's own: the tests count what is open
        }
        static const char *const keys[] = {"SigBlk", "SigIgn", "Seccomp:", NULL};
        show("/proc/self/attr/current", NULL);
        show("/proc/self/status", keys);
        fflush(stdout);
        execv(argv[3], argv + 3);
        perror(argv[3]);
        _exit(127);
    }
    setpgid(pid, pid);
    int status = 0, late = 0;
    struct rusage ru;
    for (;;) {
        const pid_t r = wait4(pid, &status, WNOHANG, &ru);
        if (r == pid) break;
        if (r < 0) return perror("wait4"), 2;
        if (!late && now() - start > limit) late = 1, kill(-pid, SIGKILL);
        usleep(10000);
    }
    const double secs = now() - start;
    kill(-pid, SIGKILL);  // whatever the test left behind
    char how[64];
    if (late) snprintf(how, sizeof how, "TIMEOUT");
    else if (WIFSIGNALED(status)) snprintf(how, sizeof how, "SIG%d", WTERMSIG(status));
    else snprintf(how, sizeof how, "%d", WEXITSTATUS(status));
    FILE *f = fopen(argv[2], "w");
    if (!f) return perror(argv[2]), 2;
    fprintf(f, "%s %.1f %ld\n", how, secs, ru.ru_maxrss / 1024);
    fclose(f);
    return 0;
}
