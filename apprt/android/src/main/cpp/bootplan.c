// libbootplan.so is a program, not a library: an app may run programs from its native library folder only. It gets
// the boot arguments and environment from the shared host logic (apprt/shared/host_boot.cpp) without a second copy
// of it in Java. BootPlan.java runs it as
//
//     libbootplan.so plan <libpurplish.so> <arguments of `purplish`, with the command `boot ...`>
//
// It calls purplish_tool_main() with itself as --ios-user. `purplish boot` prepares the overlay, sets the
// environment and ends by running --ios-user with argv[0] "ios-user": this program again, which writes down what it
// got into $BOOTPLAN_OUT, as NUL terminated records: A<argument>, E<name=value>, L<the package lock it was handed>,
// and "." at the end.
#include <dirent.h>
#include <dlfcn.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern char **environ;
typedef int (*tool_main_fn)(int argc, char **argv);   // native/plat/android/entry.h

static void record(FILE *f, char type, const char *s) {
    fputc(type, f);
    fputs(s, f);
    fputc(0, f);
}

static int write_plan(int argc, char **argv) {
    const char *out = getenv("BOOTPLAN_OUT");
    FILE *f = out ? fopen(out, "w") : NULL;
    if (!f) {
        perror("bootplan: BOOTPLAN_OUT");
        return 1;
    }
    for (int i = 0; i < argc; i++) record(f, 'A', argv[i]);
    for (char **e = environ; *e; e++) record(f, 'E', *e);
    // `purplish boot` keeps its lock over the exec.
    DIR *d = opendir("/proc/self/fd");
    for (struct dirent *n; d && (n = readdir(d));) {
        char link[64], path[PATH_MAX];
        snprintf(link, sizeof link, "/proc/self/fd/%s", n->d_name);
        const ssize_t len = readlink(link, path, sizeof path - 1);
        if (len < 5) continue;
        path[len] = 0;
        if (!strcmp(path + len - 5, ".lock")) record(f, 'L', path);
    }
    if (d) closedir(d);
    record(f, '.', "");
    return fclose(f) ? 1 : 0;
}

int main(int argc, char **argv) {
    if (!strcmp(argv[0], "ios-user")) return write_plan(argc, argv);
    if (argc < 4 || strcmp(argv[1], "plan")) {
        fputs("usage: libbootplan.so plan <libpurplish.so> <purplish arguments>\n", stderr);
        return 2;
    }
    static char self[PATH_MAX];
    if (readlink("/proc/self/exe", self, sizeof self - 1) <= 0) {
        perror("bootplan: /proc/self/exe");
        return 1;
    }
    void *h = dlopen(argv[2], RTLD_NOW | RTLD_LOCAL);
    tool_main_fn tool = h ? (tool_main_fn)dlsym(h, "purplish_tool_main") : NULL;
    if (!tool) {
        fprintf(stderr, "bootplan: %s\n", dlerror());
        return 127;
    }
    char **av = calloc((size_t)argc + 1, sizeof *av);
    int n = 0;
    av[n++] = "purplish";
    av[n++] = "--ios-user";
    av[n++] = self;
    for (int i = 3; i < argc; i++) av[n++] = argv[i];
    const int rc = tool(n, av);   // returns only when there is no plan
    return rc ? rc : 1;
}
