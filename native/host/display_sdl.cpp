// T03 stub for the SDL3 window (built only with PURPLISH_SDL=ON). Owner: T16.
#include "host/display.h"
#include "plat/linux/stub.h"

namespace host {
std::unique_ptr<Display> create_sdl_display(int, int, const std::string&, DisplayCallbacks) { PLAT_STUB_ABORT("T16"); }
}
