// syslogd-wrap: put in the overlay at /usr/sbin/syslogd (the real one at /usr/sbin/syslogd.real). launchd starts
// syslogd at every boot, and iOS 6 launchd ignores job plists added in the overlay, so this is how
// /usr/local/bin/appinstalld (the IPA inbox watcher) gets started. The parent execs <argv[0]>.real.
// Jailbroken (Settings > Jailbreak put a Cydia bootstrap in the overlay): also runs Cydia's boot job
// (/Library/LaunchDaemons/com.saurik.Cydia.Startup.plist: firmware packages, uicache on first boot). Its plist can't
// be loaded: iOS 6 launchctl only takes plists from the xpcd cache ("no plist was returned").
int fork(void); int execv(const char*, char* const*); int open(const char*, int, ...); int close(int);
int main(int argc, char** argv) {
    (void)argc;
    static char real[256]; int n = 0;
    while (argv[0][n] && n < 248) { real[n] = argv[0][n]; n++; }
    real[n++] = '.'; real[n++] = 'r'; real[n++] = 'e'; real[n++] = 'a'; real[n++] = 'l'; real[n] = 0;
    if (fork() == 0) {
        char* a[] = { "/usr/local/bin/appinstalld", 0 };
        execv(a[0], a);
        return 1;
    }
    int fd = open("/usr/libexec/cydia/startup", 0);
    if (fd >= 0) {
        close(fd);
        if (fork() == 0) {
            char* a[] = { "/bin/bash", "/usr/libexec/cydia/startup", 0 };
            execv(a[0], a);
            return 1;
        }
    }
    execv(real, argv);
    return 1;
}
