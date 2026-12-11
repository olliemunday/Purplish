// Store dev server: the store backend (store_server.cpp) on its own, for PURPLISH_STORE_DEV in the Mac app.
// The app forwards /s/ here with its base URL, so this can be rebuilt and restarted while iOS keeps running.
#include "ipa_server.h"
#include "store_server.h"
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string>
int main(int argc, char** argv) {
    if (argc < 3) { fprintf(stderr, "usage: store-dev <Store dir> <profile, e.g. ios6.1.4:n41ap>\n"); return 2; }
    setenv("PURPLISH_STORE_DEV_SERVER", "1", 1);
    store_set_ipa_dir(argv[1]);
    store_set_os(argv[2]);
    std::string work = std::string(getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp") + "/purplish-store-dev";
    std::string url = ipa_server_start(work);
    fprintf(stderr, "store dev server on %s\n", url.c_str());
    for (;;) pause();
}
