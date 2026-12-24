// app.h: installing an IPA into the running guest, as the iPhone app does (apprt/shared/ipa_server.h). T76.
#include "plat/android/app.h"

#include <cstdio>

void purplish_app_before_boot(const char*, const char*, const char*) {}
bool purplish_app_install_ipa(const char*, char* why, size_t n) {
    snprintf(why, n, "installing into a running iOS is not built yet");
    return false;
}
