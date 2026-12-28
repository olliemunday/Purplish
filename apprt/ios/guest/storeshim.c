// storeshim.dylib (iOS 8): inserted into itunesstored so it accepts our unsigned URL bag (apprt/shared/ipa_server.cpp),
// which the App Store install path needs (placeholder icon + progress). +[ISURLBag _allowUnsignedBags] wants an
// "InternalBuild" device; up to iOS 7 the overlay is marked as one (ipa_server_seed_internal_build), but from iOS 8
// that mark shows on screen, so here only this one daemon gets the answer. Its presence also tells appinstalld that
// the App Store path works on this OS. Built fat arm64 + armv7 by build.sh.
void* objc_getClass(const char*); void* object_getClass(void*); void* sel_registerName(const char*);
void* class_replaceMethod(void*, void*, void*, const char*);
void* dlopen(const char*, int);
long write(int, const void*, unsigned long);

static signed char allow(void* self, void* cmd) { (void)self; (void)cmd; return 1; }

__attribute__((constructor)) static void init(void) {
    dlopen("/System/Library/PrivateFrameworks/iTunesStore.framework/iTunesStore", 1);   // itunesstored links it anyway
    void* c = objc_getClass("ISURLBag");
    if (c) class_replaceMethod(object_getClass(c), sel_registerName("_allowUnsignedBags"), (void*)allow, "c16@0:8");
    else write(2, "[storeshim] no ISURLBag\n", 24);
}
