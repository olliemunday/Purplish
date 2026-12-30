// ios-user for `adb shell`: the same entry as the app's.
#include <malloc.h>

#include "plat/android/entry.h"

int main(int argc, char** argv) {
    // No tag in the top byte of heap pointers, as the app sets in its manifest (android:allowNativeHeapPointerTagging).
    // The option is newer than API 30: on Android 11 the call returns 0 and the tags stay. Nothing in the core needs
    // them off.
    mallopt(M_BIONIC_SET_HEAP_TAGGING_LEVEL, M_HEAP_TAGGING_LEVEL_NONE);
    return purplish_core_main(argc, argv);
}
