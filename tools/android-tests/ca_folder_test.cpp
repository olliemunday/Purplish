// Android only: plat/http.cpp and the folder of root certificates that PURPLISH_CA_PATH names. Run against
// native/plat/tests/http_test_server.py on the computer, whose CA stands in for the system's certificates: the server
// is trusted only while that CA is in the folder, so each step shows what the client read.
//   ca_folder_test --https PORT --ca FILE --tmp DIR [--http PORT]
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>

#include "plat/http.h"

namespace {
int g_failures = 0;
std::string g_url;

long get(plat::http::Client& c) {
    plat::http::Request q;
    q.url = g_url;
    q.timeout_s = 30;
    const auto r = c.fetch(q);
    return r.status;
}

void expect(const char* what, plat::http::Client& c, bool trusted) {
    const auto start = std::chrono::steady_clock::now();
    const long status = get(c);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    const bool ok = status == (trusted ? 200 : 0);
    printf("%s %s: status %ld, %.0f ms\n", ok ? "ok  " : "FAIL", what, status, ms);
    g_failures += !ok;
}
void expect(const char* what, bool trusted) {   // on a connection of its own
    plat::http::Client c;
    expect(what, c, trusted);
}
}  // namespace

int main(int argc, char** argv) {
    std::string port, ca, tmp;
    for (int i = 1; i + 1 < argc; i++) {
        if (!strcmp(argv[i], "--https")) port = argv[i + 1];
        else if (!strcmp(argv[i], "--ca")) ca = argv[i + 1];
        else if (!strcmp(argv[i], "--tmp")) tmp = argv[i + 1];
    }
    std::stringstream pem;
    pem << std::ifstream(ca).rdbuf();
    if (port.empty() || tmp.empty() || pem.str().empty()) {
        fprintf(stderr, "usage: ca_folder_test --https PORT --ca FILE --tmp DIR\n");
        return 2;
    }
    g_url = "https://localhost:" + port + "/data?size=100";
    const std::string one = tmp + "/one", two = tmp + "/two", file = one + "/0.0", other = two + "/1.0";
    // As Android writes them: the certificate, then its text form.
    auto put = [&](const std::string& path) { std::ofstream(path) << pem.str() << "Certificate:\n    Data: a test\n"; };
    mkdir(one.c_str(), 0700);
    mkdir(two.c_str(), 0700);
    // A file system's times are coarse: two changes to a folder within a few milliseconds look like one.
    auto settle = [] { usleep(50 * 1000); };

    unsetenv("PURPLISH_CA_PATH");
    expect("no folder named", false);
    setenv("PURPLISH_CA_PATH", (tmp + "/absent").c_str(), 1);
    expect("no such folder", false);
    setenv("PURPLISH_CA_PATH", one.c_str(), 1);
    expect("an empty folder", false);
    settle();
    put(file);
    plat::http::Client kept;
    expect("the certificate added: read again", kept, true);
    expect("nothing changed", true);
    settle();
    unlink(file.c_str());
    expect("the certificate removed: read again", false);
    expect("and not reused on the connection made before", kept, false);
    put(other);
    setenv("PURPLISH_CA_PATH", two.c_str(), 1);
    expect("another folder named", true);
    plat::http::set_ca_file(tmp + "/no-such-file.pem");
    expect("a file set by the program is the only trust", false);
    plat::http::set_ca_file(ca);
    setenv("PURPLISH_CA_PATH", one.c_str(), 1);
    expect("and needs no folder", true);
    plat::http::set_ca_file("");
    unlink(other.c_str());
    printf("%s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}
