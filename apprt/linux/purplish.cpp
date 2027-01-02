// purplish: build and start iOS devices from a terminal. All the logic is apprt/shared/host_*; this reads the command
// line, prints, and replaces itself with ios-user, or prints what it would start (plan). See usage() below.
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <string>
#include <unistd.h>
#include <vector>

#include "host_boot.h"
#include "host_jobs.h"

extern char** environ;

using namespace purplish;

namespace {

std::atomic<bool> g_cancel{false};

void on_signal(int) { g_cancel = true; }

int usage() {
    fputs("usage: purplish [--state DIR] [--resources DIR]... [--ipsw-dir DIR]... [--ios-user PATH] COMMAND\n"
          "  list                             every device and what is built\n"
          "  status [device]\n"
          "  build <device> [--ipsw FILE|URL] [--keep-download] [--rebuild]\n"
          "  boot [device] [--ipsw FILE|URL] [--headless] [--package DIR] [--script FILE] [--png-dir DIR --png-every SEC]\n"
          "       [-- ios-user arguments]     builds first if needed (downloading the IPSW if there is none);\n"
          "                                   headless by itself where there is no display\n"
          "       [--no-build]                use what is there: never build or download\n"
          "       [--no-installer]            do not ask for the app installer and app fixes (an overlay that has them\n"
          "                                   keeps them)\n"
          "  plan [device] [boot's options] [--out FILE] [--hold-lock]\n"
          "                                   prepare a boot and print it as one JSON object instead of starting it;\n"
          "                                   never builds. --hold-lock: keep the device's lock, for a program that\n"
          "                                   runs this command in its own process\n"
          "                                   With --package and no device, the package says which device it is for\n"
          "  reset <device>                   erase the phone's data, keep the package\n"
          "  erase <device>                   delete the package\n"
          "  jailbreak <device> [--source FILE|URL] [--cancel]\n"
          "  safemode <device>                next start without Substrate tweaks\n"
          "  select <device>                  the device a bare 'boot' starts\n"
          "  set <device|all> KEY=VALUE       a setting (empty value: remove); e.g. PURPLISH_GL=off\n"
          "  for an app (JSON to --out or stdout; see apprt/shared/host_jobs.h):\n"
          "    catalog [--status FILE]          the list; FILE: the running job's state\n"
          "    identify --ipsw FILE|fd://N      what an IPSW is for\n"
          "    job [device] --ipsw FILE|fd://N [--size BYTES] | --download [--url URL] [--keep-download] [--wifi-only]\n"
          "        --status FILE --control FILE one job from a file or a download to a built package\n"
          "    erase-data <device> | delete <device> | delete-ipsw <device> | tidy\n"
          "A device is ios6.1.3, ios6.1.3:n41ap, ... (see list). The state folder is --state, else $PURPLISH_STATE,\n"
          "else ~/.local/share/purplish.\n",
          stderr);
    return 2;
}

// `plan`: the JSON object, to --out (readable by its owner only: it holds the environment) or to stdout.
bool write_plan(const std::string& out, const BootPlan& plan, const std::vector<std::string>& log) {
    const std::string json = plan_json(plan, log) + "\n";
    if (out.empty()) return fputs(json.c_str(), stdout) >= 0 && fflush(stdout) == 0;
    const int fd = open(out.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    bool ok = fd >= 0 && write(fd, json.data(), json.size()) == (ssize_t)json.size();
    if (fd >= 0 && close(fd) != 0) ok = false;
    if (!ok) fprintf(stderr, "purplish: %s: %s\n", out.c_str(), strerror(errno));
    return ok;
}

// A JSON text to --out, or to stdout.
int reply(const std::string& out, const std::string& json) {
    if (out.empty()) return printf("%s\n", json.c_str()) > 0 ? 0 : 1;
    std::string err;
    if (fsutil::write_file(out, json + "\n", &err)) return 0;
    fprintf(stderr, "purplish: %s\n", err.c_str());
    return 1;
}

int die(const std::string& what) {
    fprintf(stderr, "purplish: %s\n", what.c_str());
    return 1;
}

bool show_progress(const Progress& p) {
    static std::string stage;
    static int shown = -1;
    const int percent = (int)(p.fraction * 100);
    if (p.stage != stage || percent >= shown + 5 || percent < shown) {
        stage = p.stage;
        shown = percent;
        fprintf(stderr, "purplish: %3d%% %s\n", percent, p.stage.c_str());
    }
    return !g_cancel.load();
}

const char* state_name(PackageState s) {
    return s == PackageState::Ready ? "ready" : s == PackageState::Incomplete ? "incomplete" : "-";
}

void print_status(const Host& h, const Device& d, const Device& selected) {
    const Status s = status(h, d);
    std::string extra;
    if (s.busy) extra += " in-use";
    if (s.user_data) extra += " user-data";
    if (s.erase_queued) extra += " erase-queued";
    if (s.safe_mode_queued) extra += " safe-mode-queued";
    if (s.jailbreak == JailbreakState::Queued) extra += " jailbreak-queued";
    if (s.jailbreak == JailbreakState::Installed) extra += " jailbroken";
    if (s.partial_download) extra += " partial-download=" + std::to_string(s.partial_download);
    printf("%c %-18s %-6s %-7s %-10s%s\n", d.id == selected.id ? '*' : ' ', d.id.c_str(), d.version.c_str(), d.build.c_str(),
           state_name(s.state), extra.c_str());
}

std::string own_dir() {
    char buf[4096];
    const ssize_t n = readlink("/proc/self/exe", buf, sizeof buf - 1);
    if (n <= 0) return ".";
    const std::string p(buf, (size_t)n);
    const size_t slash = p.find_last_of('/');
    return slash == std::string::npos ? "." : p.substr(0, slash);
}

std::string absolute(const std::string& p) {
    if (p.empty() || p[0] == '/' || p.find("://") != std::string::npos) return p;
    char* cwd = getcwd(nullptr, 0);
    const std::string out = (cwd ? std::string(cwd) + "/" : std::string()) + p;
    free(cwd);
    return out;
}

void cancel_on_signals(bool on) {
    signal(SIGINT, on ? on_signal : SIG_DFL);
    signal(SIGTERM, on ? on_signal : SIG_DFL);
}

int build(const Host& h, const Device& d, const InstallOptions& o) {
    cancel_on_signals(true);
    const InstallResult r = install(h, d, o);
    cancel_on_signals(false);
    if (r.code == InstallResult::Cancelled) {
        fputs("purplish: cancelled\n", stderr);
        return 130;
    }
    if (!r.ok()) return die(r.error);
    fprintf(stderr, "purplish: %s %s\n", d.id.c_str(), r.code == InstallResult::AlreadyReady ? "is already built" : "is built");
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    Host h;
    std::string ios_user;
    std::vector<std::string> args;
    InstallOptions install_options;
    BootOptions boot_options;
    std::string source, out;
    JobRequest job;
    job.wifi_only = false;
    bool hold_lock = false;
#ifdef _WIN32
    bool cancel = false, headless = false;
#else
    bool cancel = false, headless = !getenv("DISPLAY") && !getenv("WAYLAND_DISPLAY");
#endif

    for (int i = 1; i < argc; i++) {
        const std::string a = argv[i];
        auto value = [&]() -> std::string {
            if (i + 1 >= argc) {
                fprintf(stderr, "purplish: %s needs a value\n", a.c_str());
                exit(2);
            }
            return argv[++i];
        };
        if (a == "--") {
            boot_options.extra_args.assign(argv + i + 1, argv + argc);
            break;
        }
        if (a == "--state") h.state_dir = absolute(value());
        else if (a == "--resources") h.resource_dirs.push_back(absolute(value()));
        else if (a == "--ipsw-dir") h.ipsw_dirs.push_back(absolute(value()));
        else if (a == "--ios-user") ios_user = absolute(value());
        else if (a == "--ipsw") install_options.source = absolute(value());
        else if (a == "--keep-download") install_options.keep_download = true;
        else if (a == "--rebuild") install_options.rebuild = true;
        else if (a == "--package") boot_options.external = absolute(value());
        else if (a == "--no-build") boot_options.no_build = true;
        else if (a == "--no-installer") boot_options.installer = false;
        else if (a == "--out") out = absolute(value());
        else if (a == "--hold-lock") hold_lock = true;
        else if (a == "--script") boot_options.script = absolute(value());
        else if (a == "--png-dir") boot_options.png_dir = absolute(value());
        else if (a == "--png-every") boot_options.png_every = atof(value().c_str());
        else if (a == "--source") source = absolute(value());
        else if (a == "--cancel") cancel = true;
        else if (a == "--headless") headless = true;
        else if (a == "--status") job.status_file = absolute(value());
        else if (a == "--control") job.control_file = absolute(value());
        else if (a == "--download") job.download = true;
        else if (a == "--url") job.url = value();
        else if (a == "--size") job.file_size = atoll(value().c_str());
        else if (a == "--wifi-only") job.wifi_only = true;
        else if (a == "-h" || a == "--help") return usage();
        else if (a.size() > 1 && a[0] == '-') {
            fprintf(stderr, "purplish: unknown option %s\n", a.c_str());
            return usage();
        } else args.push_back(a);
    }
    if (args.empty()) return usage();

    if (h.state_dir.empty()) {
        const char* s = getenv("PURPLISH_STATE");
        const char* data = getenv("XDG_DATA_HOME");
        const char* home = getenv("HOME");
        if (s && *s) h.state_dir = absolute(s);
        else if (data && *data == '/') h.state_dir = std::string(data) + "/purplish";
        else if (home && *home) h.state_dir = std::string(home) + "/.local/share/purplish";
        else return die("no state folder: give --state");
    }
    if (const char* r = getenv("PURPLISH_RESOURCES")) h.resource_dirs.push_back(absolute(r));
#ifdef _WIN32
    if (ios_user.empty()) ios_user = own_dir() + "/ios-user.exe";
#else
    if (ios_user.empty()) ios_user = own_dir() + "/ios-user";
#endif
    std::vector<std::string> said;   // what `plan` puts into its "log"
    h.log = [&said](const std::string& line) {
        fprintf(stderr, "purplish: %s\n", line.c_str());
        said.push_back(line);
    };
    install_options.progress = show_progress;
    // Tests of the space checks: as if no more than this were free.
    if (const fsutil::KeyValues all = settings(h, nullptr); const std::string* v = fsutil::find_value(all, "PURPLISH_FREE_LIMIT")) {
        const uint64_t limit = strtoull(v->c_str(), nullptr, 10);
        h.free_space = [limit](const std::string& path) { return std::min(limit, fsutil::free_bytes(path)); };
    }

    const std::string cmd = args[0];
    const bool planning = cmd == "plan";
    // For `boot` and `plan`, errors: `plan` reports them in the object too, for a caller that cannot read stderr.
    auto fail = [&](const std::string& why) {
        if (planning) {
            BootPlan failed;
            failed.error = why;
            write_plan(out, failed, said);
        }
        return die(why);
    };
    const Device selected = selected_device(h);
    if (cmd == "list") {
        for (const Device& d : devices()) print_status(h, d, selected);
        return 0;
    }

    // What an app asks: the answer is JSON, a refusal included.
    if (cmd == "catalog") return reply(out, catalog_json(h, job.status_file));
    if (cmd == "identify") return reply(out, identify_json(h, install_options.source));
    if (cmd == "tidy") {
        tidy(h);
        return 0;
    }
    if (cmd == "job") {
        job.device = args.size() > 1 ? args[1] : "";
        job.file = install_options.source;
        job.keep = install_options.keep_download;
        if (job.status_file.empty() || (!job.download && job.file.empty()) || (job.download && job.device.empty())) return usage();
        Failure why;
        const std::string end = run_job(h, job, &why);
        fprintf(stderr, "purplish: job %s\n", end.c_str());
        return end == "done" ? 0 : end == "failed" ? 1 : 130;
    }
    // With --out: for a front end, answered as JSON.
    if (cmd == "erase-data" || cmd == "delete" || cmd == "delete-ipsw" || cmd == "delete-precompiled" ||
        (!out.empty() && !cancel && (cmd == "jailbreak" || cmd == "safemode"))) {
        Device which;
        Failure f;
        if (args.size() < 2 || !find_device(args[1], &which))
            f = {"unsupported", "Purplish does not know this iOS.", "unknown device"};
        else f = cmd == "delete"               ? delete_ios(h, which)
                 : cmd == "erase-data"         ? erase_data(h, which)
                 : cmd == "delete-precompiled" ? delete_precompiled(h, which)
                 : cmd == "jailbreak"          ? jailbreak_device(h, which, job.status_file)
                 : cmd == "safemode"           ? safe_mode_next(h, which)
                                               : delete_ipsw(h, which);
        if (!f.ok()) fprintf(stderr, "purplish: %s: %s\n", cmd.c_str(), f.detail.c_str());
        return reply(out, failure_json(f));
    }

    Device d = selected;
    const bool all = cmd == "set" && args.size() > 1 && args[1] == "all";
    if (args.size() > 1 && !all) {
        if (!find_device(args[1], &d)) return fail("unknown device " + args[1] + " (see 'purplish list')");
    } else if (args.size() == 1) {
        if ((cmd == "boot" || planning) && !boot_options.external.empty()) {
            std::string why;
            if (!device_of_package(boot_options.external, &d, &why)) return fail(why);
        } else if (cmd == "boot") {
            // 'boot --ipsw FILE' means the device that file is for.
            if (!install_options.source.empty() && !find_device_by_ipsw(install_options.source, &d))
                return die("do not know which device " + install_options.source + " is for: name it");
        } else if (!planning && cmd != "status") return usage();
    }

    std::string err;
    if (cmd == "status") {
        print_status(h, d, selected);
        for (const auto& e : settings(h, &d)) printf("  %s=%s\n", e.first.c_str(), e.second.c_str());
        return 0;
    }
    if (cmd == "build") return build(h, d, install_options);
    if (cmd == "select") return select_device(h, d, &err) ? 0 : die(err);
    if (cmd == "set") {
        const size_t eq = args.size() == 3 ? args[2].find('=') : std::string::npos;
        if (eq == std::string::npos) return usage();
        return set_setting(h, all ? nullptr : &d, args[2].substr(0, eq), args[2].substr(eq + 1), &err) ? 0 : die(err);
    }
    if (cmd == "reset" || cmd == "erase") {
        const Erase r = cmd == "reset" ? erase_user_data(h, d, &err) : erase_device(h, d, &err);
        if (r == Erase::Refused) return die(err);
        fprintf(stderr, "purplish: %s: %s\n", d.id.c_str(),
                r == Erase::Done ? (cmd == "reset" ? "user data erased" : "erased")
                : r == Erase::Queued ? "in use; it is erased at the next start"
                                     : "nothing to erase");
        return 0;
    }
    if (cmd == "jailbreak") {
        if (cancel) return cancel_jailbreak(h, d, &err) ? 0 : die(err);
        cancel_on_signals(true);
        if (!request_jailbreak(h, d, source, show_progress, &err)) return die(err);
        fputs("purplish: downloaded; it is installed at the next start\n", stderr);
        return 0;
    }
    if (cmd == "safemode") return request_safe_mode(h, d, &err) ? 0 : die(err);
    if (cmd != "boot" && !planning) return usage();

    if (planning) boot_options.no_build = true;
    if (boot_options.no_build && (install_options.rebuild || !install_options.source.empty()))
        return fail("--rebuild and --ipsw build a package: not with --no-build or plan");
    if (!planning && access(ios_user.c_str(), X_OK) != 0) return die("no ios-user at " + ios_user + " (give --ios-user)");
    if (needs_build(h, d, boot_options, install_options.rebuild)) {
        if (const int rc = build(h, d, install_options)) return rc;
    }
    // Held before anything of the package is read. --hold-lock: never released, so that it lasts as long as the
    // process, which goes on to run iOS itself.
    auto held = std::make_unique<DeviceLock>(h, d);
    DeviceLock& lock = *held;
    if (!lock.held()) return fail(lock.error());
    // What the caller set wins over the settings files.
    for (char** e = environ; *e; e++) {
        const std::string v = *e;
        const size_t eq = v.find('=');
        if (eq != std::string::npos && (v.rfind("PURPLISH_", 0) == 0 || v.rfind("IOSUSER_", 0) == 0))
            boot_options.env.emplace_back(v.substr(0, eq), v.substr(eq + 1));
    }
    if (headless) boot_options.extra_args.insert(boot_options.extra_args.begin(), "--headless");
    const BootPlan plan = prepare_boot(h, d, lock, boot_options);
    if (planning) {
        if (!write_plan(out, plan, said)) return 1;
        if (!plan.ok) return die(plan.error);
        if (hold_lock) held.release();
        return 0;
    }
    if (!plan.ok) return die(plan.error);
    for (const EnvVar& e : plan.env)
        if (e.set) setenv(e.name.c_str(), e.value.c_str(), 1);
        else unsetenv(e.name.c_str());
    std::vector<char*> av;
    for (const std::string& a : plan.argv) av.push_back(const_cast<char*>(a.c_str()));
    av.push_back(nullptr);
    lock.keep_on_exec();
    fflush(stdout);
    fflush(stderr);
    execv(ios_user.c_str(), av.data());
    return die("cannot start " + ios_user + ": " + strerror(errno));
}
