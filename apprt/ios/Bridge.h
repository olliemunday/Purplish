// Swift bridging header: host-app and emulator C functions the SwiftUI layer (ui/Sources, Bridge.swift) calls.
#import <UIKit/UIKit.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

UIView* purplish_make_screen_view(void);        // native/host/display_ios.mm
void purplish_button(int b, bool down);         // 0 home, 1 power, 2 vol+, 3 vol-, 4 ringer (true = ring)
uint64_t purplish_frames_presented(void);
bool purplish_frame_lit(void);                  // native/host/display_ios.mm: first non-black frame presented
int purplish_ui_poll(char* buf, size_t n);      // apprt/ios/main.mm: phase + last status line
void purplish_open_jit_helper(void);            // apprt/ios/main.mm: stikdebug://enable-jit
void purplish_rootfs_build(void);              // apprt/ios/main.mm: build the iOS package (phase 6 = waiting for this)
double purplish_rootfs_progress(void);          // 0...1 while phase 7 (building) and phase 8 (first boot)
int purplish_erase_ios(void);                   // apprt/ios/main.mm: fresh iOS overlay, never boots; 1 = iOS powers off now
void purplish_start(void);                      // apprt/ios/main.mm: boot iOS (phase 5 = waiting for this)
bool purplish_install_ipa(const char* path);    // apprt/ios/main.mm: queue an IPA (moved from path) for guest installd
void purplish_jailbreak(void);                  // apprt/ios/main.mm: Settings > Jailbreak (Cydia bootstrap into the overlay)
int purplish_jailbreak_poll(double* progress, char* buf, size_t n);   // -1 failed (buf = why), 0 no, 1 downloading, 2 pending, 3 installing, 4 done
int purplish_install_poll(char* buf, size_t n);// IPAs waiting; buf = guest status line (state\tpercent\tfile\tdetail)
