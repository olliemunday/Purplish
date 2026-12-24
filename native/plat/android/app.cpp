// app.h: the running core's side of the app. So far each function only keeps the last value; T70 connects the display
// and the input, T74 the background and the memory. purplish_app_before_boot and _install_ipa are in app_install.cpp,
// motion and location in host/sensors_android.cpp.
#include "plat/android/app.h"

#include <android/native_window.h>

#include <atomic>
#include <cstdio>
#include <mutex>

namespace {
std::mutex g_mu;
ANativeWindow* g_window;
std::atomic<bool> g_active{true};
}  // namespace

void purplish_app_set_window(ANativeWindow* window) {
    if (window) ANativeWindow_acquire(window);
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_window) ANativeWindow_release(g_window);
    g_window = window;
}
void purplish_app_touches(const PurplishTouch*, int) {}
void purplish_app_button(int, bool) {}
void purplish_app_battery(int, bool, bool) {}
uint32_t purplish_app_wanted(void) { return 0; }
void purplish_app_set_active(bool active) { g_active = active; }
void purplish_app_trim_memory(int) {}
size_t purplish_app_status(char* buf, size_t n) {
    return (size_t)snprintf(buf, n, "{\"phase\":\"starting\",\"width\":0,\"height\":0,\"lit\":false,\"frames\":0,"
                                    "\"presented\":0,\"wanted\":0,\"error\":\"\"}");
}
int purplish_app_shut_down(bool) { return 0; }
