// purplishcam: the camera capture source for iOS 6 guests (armv7) and iOS 9 (arm64: -DCAM_ISP=6 n71ap).
//
// Celestial finds the camera by IOService name and loads a capture plugin for it: AppleH1CamIn means
// /System/Library/MediaCapture/H1ISP.mediacapture, symbol H1ISPCaptureDeviceCreate. It tries H1 first, and that
// path is not in the iOS 6.1.3 shared cache, so a file there loads (Apple's H3 one drives the ISP's firmware).
// kern/seed.cpp writes this plugin there; media/camera.cpp serves the AppleH1CamIn user client, which writes the
// host camera's picture into the planes of the pixel buffers made here.
//
// ABI (from H3ISP.mediacapture 10B329): H1ISPCaptureDeviceCreate(allocator, flags, &device) makes a CMDerivedObject
// of class FigCaptureDeviceGetClassID(); vtable {0, &base class, &device class {1}}; base class {1, storage size,
// equal, invalidate, finalize, copyDebugDescription, copyProperty, setProperty}. The device has the properties
// Clock and StreamArray. Each stream (FigCaptureStreamGetClassID(), stream class {1, start, stop}) delivers
// CMSampleBuffers into the CMBufferQueue its BufferQueue / StillImageBufferQueue properties return.
//
// Everything outside the stub libSystem (dlopen, dlsym, malloc, free, memset) is looked up with dlsym.
typedef unsigned int u32;
typedef int i32;
typedef long long i64;
typedef unsigned long long u64;
typedef const void* CFTypeRef;
typedef i32 OSStatus;
typedef unsigned long size_t;
#ifdef __LP64__
typedef long cfidx;           // CFIndex / CMItemCount / CFNumberType
#else
typedef i32 cfidx;
#endif
#ifndef CAM_ISP
#define CAM_ISP 1             // 1: H1ISP / AppleH1CamIn (iOS 6); 6: H6ISP / AppleH6CamIn (iOS 9, iPhone 6s)
#endif
#define CAT2(a, b) a##b
#define CAT(a, b) CAT2(a, b)
#define STR2(a) #a
#define STR(a) STR2(a)

void* dlopen(const char*, int);
void* dlsym(void*, const char*);
void* malloc(size_t);
void free(void*);
void* memset(void*, int, size_t);

#pragma pack(push, 4)
typedef struct { i64 value; i32 timescale; u32 flags; i64 epoch; } CMTime;
typedef struct { CMTime duration, pts, dts; } Timing;
#pragma pack(pop)

enum { kErrParam = -12780, kErrNoProperty = -12784, kFmt420v = 0x34323076 };

static struct {
    int ready;
    // CoreFoundation
    CFTypeRef (*CFStringCreateWithCString)(CFTypeRef, const char*, u32);
    int (*CFStringGetCString)(CFTypeRef, char*, cfidx, u32);
    CFTypeRef (*CFDictionaryCreate)(CFTypeRef, const void**, const void**, cfidx, const void*, const void*);
    CFTypeRef (*CFArrayCreate)(CFTypeRef, const void**, cfidx, const void*);
    CFTypeRef (*CFDictionaryCreateMutable)(CFTypeRef, cfidx, const void*, const void*);
    void (*CFDictionarySetValue)(CFTypeRef, const void*, const void*);
    CFTypeRef (*CFArrayCreateMutable)(CFTypeRef, cfidx, const void*);
    void (*CFArrayAppendValue)(CFTypeRef, const void*);
    CFTypeRef (*CFNumberCreate)(CFTypeRef, cfidx, const void*);
    int (*CFNumberGetValue)(CFTypeRef, cfidx, void*);
    u32 (*CFGetTypeID)(CFTypeRef);
    u32 (*CFNumberGetTypeID)(void);
    int (*CFEqual)(CFTypeRef, CFTypeRef);
    unsigned long (*CFHash)(CFTypeRef);
    CFTypeRef (*CFRetain)(CFTypeRef);
    void (*CFRelease)(CFTypeRef);
    void (*CMSetAttachment)(CFTypeRef, CFTypeRef, CFTypeRef, u32);
#if CAM_ISP >= 6
    const void* (*CFDictionaryGetValue)(CFTypeRef, const void*);
#endif
    const void *keyCB, *valCB, *arrayCB;
    const CFTypeRef *kTrue, *kFalse;
    // CoreMedia
    OSStatus (*CMDerivedObjectCreate)(CFTypeRef, const void*, u32, void*);
    void* (*CMBaseObjectGetDerivedStorage)(CFTypeRef);
    OSStatus (*CMVideoFormatDescriptionCreate)(CFTypeRef, u32, i32, i32, CFTypeRef, CFTypeRef*);
    OSStatus (*CMVideoFormatDescriptionCreateForImageBuffer)(CFTypeRef, CFTypeRef, CFTypeRef*);
    OSStatus (*CMSampleBufferCreateForImageBuffer)(CFTypeRef, CFTypeRef, int, void*, void*, CFTypeRef, const Timing*, CFTypeRef*);
    const void* (*CMBufferQueueGetCallbacksForUnsortedSampleBuffers)(void);
    OSStatus (*CMBufferQueueCreate)(CFTypeRef, cfidx, const void*, CFTypeRef*);
    OSStatus (*CMBufferQueueEnqueue)(CFTypeRef, CFTypeRef);
    CFTypeRef (*CMBufferQueueDequeueAndRetain)(CFTypeRef);
    cfidx (*CMBufferQueueGetBufferCount)(CFTypeRef);
    OSStatus (*CMNotificationCenterPostNotification)(CFTypeRef, CFTypeRef, const void*, CFTypeRef, u32);
    CFTypeRef (*CMClockGetHostTimeClock)(void);
    i64 (*FigHostTimeToNanoseconds)(i64);
    // MediaToolbox
    u32 (*FigCaptureDeviceGetClassID)(void);
    u32 (*FigCaptureStreamGetClassID)(void);
    CFTypeRef (*FigCaptureStreamGetFigBaseObject)(CFTypeRef);
    CFTypeRef (*FigCaptureDeviceGetNotificationCenter)(void);
    // CoreVideo
    OSStatus (*CVPixelBufferPoolCreate)(CFTypeRef, CFTypeRef, CFTypeRef, CFTypeRef*);
    OSStatus (*CVPixelBufferPoolCreatePixelBuffer)(CFTypeRef, CFTypeRef, CFTypeRef*);
    OSStatus (*CVPixelBufferLockBaseAddress)(CFTypeRef, u32);
    OSStatus (*CVPixelBufferUnlockBaseAddress)(CFTypeRef, u32);
    void* (*CVPixelBufferGetBaseAddressOfPlane)(CFTypeRef, size_t);
    size_t (*CVPixelBufferGetBytesPerRowOfPlane)(CFTypeRef, size_t);
    size_t (*CVPixelBufferGetHeightOfPlane)(CFTypeRef, size_t);
    size_t (*CVPixelBufferGetWidthOfPlane)(CFTypeRef, size_t);
    // IOKit, libSystem
    CFTypeRef (*IOServiceMatching)(const char*);
    u32 (*IOServiceGetMatchingService)(u32, CFTypeRef);
    i32 (*IOServiceOpen)(u32, u32, u32, u32*);
    i32 (*IOServiceClose)(u32);
    i32 (*IOObjectRelease)(u32);
    i32 (*IOConnectCallStructMethod)(u32, u32, const void*, size_t, void*, size_t*);
    u32* mach_task_self_;
    int (*pthread_create)(void**, const void*, void* (*)(void*), void*);
    int (*pthread_join)(void*, void**);
    int (*usleep)(u32);
    i64 (*mach_absolute_time)(void);
    void *mt, *cm, *cv;
} F;

#define SYM(h, n) (*(void**)&F.n = dlsym(h, #n))

static int load(void) {
    if (F.ready) return F.ready > 0;
    F.ready = -1;
    void* cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", 1);
    void* cm = dlopen("/System/Library/Frameworks/CoreMedia.framework/CoreMedia", 1);
    void* cv = dlopen("/System/Library/Frameworks/CoreVideo.framework/CoreVideo", 1);
    void* mt = dlopen("/System/Library/Frameworks/MediaToolbox.framework/MediaToolbox", 1);
    void* io = dlopen("/System/Library/Frameworks/IOKit.framework/Versions/A/IOKit", 1);
    void* sys = dlopen("/usr/lib/libSystem.B.dylib", 1);
    if (!cf || !cm || !cv || !mt || !io || !sys) return 0;
    F.mt = mt; F.cm = cm; F.cv = cv;
    SYM(cf, CFStringCreateWithCString); SYM(cf, CFStringGetCString); SYM(cf, CFDictionaryCreate); SYM(cf, CFArrayCreate); SYM(cf, CFDictionaryCreateMutable); SYM(cf, CFDictionarySetValue); SYM(cf, CFArrayCreateMutable); SYM(cf, CFArrayAppendValue);
    SYM(cf, CFNumberCreate); SYM(cf, CFNumberGetValue); SYM(cf, CFGetTypeID); SYM(cf, CFNumberGetTypeID); SYM(cf, CFEqual); SYM(cf, CFHash);
    SYM(cf, CFRetain); SYM(cf, CFRelease);
#if CAM_ISP >= 6
    SYM(cf, CFDictionaryGetValue);
#endif
    F.keyCB = dlsym(cf, "kCFTypeDictionaryKeyCallBacks"); F.valCB = dlsym(cf, "kCFTypeDictionaryValueCallBacks");
    F.arrayCB = dlsym(cf, "kCFTypeArrayCallBacks");
    F.kTrue = dlsym(cf, "kCFBooleanTrue"); F.kFalse = dlsym(cf, "kCFBooleanFalse");
    SYM(cm, CMDerivedObjectCreate); SYM(cm, CMBaseObjectGetDerivedStorage); SYM(cm, CMVideoFormatDescriptionCreate);
    SYM(cm, CMVideoFormatDescriptionCreateForImageBuffer); SYM(cm, CMSampleBufferCreateForImageBuffer);
    SYM(cm, CMBufferQueueGetCallbacksForUnsortedSampleBuffers); SYM(cm, CMBufferQueueCreate); SYM(cm, CMBufferQueueEnqueue);
    SYM(cm, CMBufferQueueDequeueAndRetain); SYM(cm, CMBufferQueueGetBufferCount); SYM(cm, CMNotificationCenterPostNotification);
    SYM(cm, CMClockGetHostTimeClock); SYM(cm, CMSetAttachment); SYM(cm, FigHostTimeToNanoseconds);
    SYM(mt, FigCaptureDeviceGetClassID); SYM(mt, FigCaptureStreamGetClassID); SYM(mt, FigCaptureStreamGetFigBaseObject);
    SYM(mt, FigCaptureDeviceGetNotificationCenter);
    SYM(cv, CVPixelBufferPoolCreate); SYM(cv, CVPixelBufferPoolCreatePixelBuffer); SYM(cv, CVPixelBufferLockBaseAddress);
    SYM(cv, CVPixelBufferUnlockBaseAddress); SYM(cv, CVPixelBufferGetBaseAddressOfPlane);
    SYM(cv, CVPixelBufferGetBytesPerRowOfPlane); SYM(cv, CVPixelBufferGetHeightOfPlane); SYM(cv, CVPixelBufferGetWidthOfPlane);
    SYM(io, IOServiceMatching); SYM(io, IOServiceGetMatchingService); SYM(io, IOServiceOpen); SYM(io, IOServiceClose);
    SYM(io, IOObjectRelease); SYM(io, IOConnectCallStructMethod);
    F.mach_task_self_ = dlsym(sys, "mach_task_self_");
    SYM(sys, pthread_create); SYM(sys, pthread_join); SYM(sys, usleep); SYM(sys, mach_absolute_time);
    if (!F.CMDerivedObjectCreate || !F.CMBufferQueueCreate || !F.FigCaptureDeviceGetClassID || !F.CVPixelBufferPoolCreate ||
        !F.IOConnectCallStructMethod || !F.mach_task_self_ || !F.pthread_create || !F.CMClockGetHostTimeClock)
        return 0;
    F.ready = 1;
    return 1;
}

static CFTypeRef str(const char* s) { return F.CFStringCreateWithCString(0, s, 0x08000100); }
static CFTypeRef num(i32 v) { return F.CFNumberCreate(0, 3 /* kCFNumberSInt32Type */, &v); }
#if CAM_ISP >= 6
static int same(const char* a, const char* b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}
#endif
// An exported CFStringRef constant, or null.
static CFTypeRef konst(void* image, const char* name) {
    const CFTypeRef* p = dlsym(image, name);
    // iOS 9 moved some Fig constants between CoreMedia and MediaToolbox: dlsym on one handle misses re-exports.
    if (!p && F.cm && image != F.cm) p = dlsym(F.cm, name);
    if (!p && F.mt && image != F.mt) p = dlsym(F.mt, name);
#if CAM_ISP >= 6
    // iOS 10 renamed two constants (CFRetain(NULL) in mediaserverd with the old port type). Not on iOS 6: there the
    // second name exists as well, and iOS's own code adds to the dictionary under it (mediaserverd traps on ours).
    if (!p && same(name, "kFigCapturePortType_Camera")) return konst(image, "kFigCapturePortType_BackFacingCamera");
    if (!p && same(name, "kFigCaptureStreamSampleBufferAttachmentKey_MetadataDictionary"))
        return konst(image, "kFigCaptureSampleBufferAttachmentKey_MetadataDictionary");
#endif
#ifdef CAM_TRACE
    if (!p) { extern void cam_log_missing(const char*); cam_log_missing(name); }
#endif
    return p ? *p : 0;
}
static CFTypeRef dict(const void** k, const void** v, cfidx n) { return F.CFDictionaryCreate(0, k, v, n, F.keyCB, F.valCB); }
// iOS 9 Celestial adds keys to the dictionaries it is handed (the supported formats): they must be mutable.
#ifdef CAM_TRACE
// Debug: log every key Celestial looks up in a format entry (the key callbacks' hash runs on each lookup).
static int g_tracing;
static struct { cfidx version; void *retain, *release, *desc, *equal, *hash; } g_tcb;
static void host_log(const char* what, CFTypeRef key);
static unsigned long thash(CFTypeRef k) {
    if (g_tracing) host_log("lookup", k);
    return F.CFHash(k);
}
#endif
static CFTypeRef mdict(const void** k, const void** v, cfidx n) {
#ifdef CAM_TRACE
    if (!g_tcb.hash) { const void* const* src = F.keyCB; for (int i = 0; i < 6; i++) ((const void**)&g_tcb)[i] = src[i]; g_tcb.hash = (void*)thash; }
    CFTypeRef d = F.CFDictionaryCreateMutable(0, 0, &g_tcb, F.valCB);
#else
    CFTypeRef d = F.CFDictionaryCreateMutable(0, 0, F.keyCB, F.valCB);
#endif
    for (cfidx i = 0; d && i < n; i++) F.CFDictionarySetValue(d, k[i], v[i]);
    return d;
}

// Host user client (media/camera.cpp). sel 0 start, 1 frame, 2 stop, 3 log; see there.
static u32 host_open(void) {
    CFTypeRef m = F.IOServiceMatching("AppleH" STR(CAM_ISP) "CamIn");
    u32 svc = m ? F.IOServiceGetMatchingService(0, m) : 0;
    if (!svc) return 0;
    u32 conn = 0;
    if (F.IOServiceOpen(svc, *F.mach_task_self_, 0, &conn)) conn = 0;
    F.IOObjectRelease(svc);
    return conn;
}

static u32 g_conn;
static void host_log(const char* what, CFTypeRef key);
#ifdef CAM_TRACE
void cam_log_missing(const char* n) { CFTypeRef k = F.CFStringCreateWithCString(0, n, 0x08000100); host_log("no const", k); F.CFRelease(k); }
#endif
static void host_log(const char* what, CFTypeRef key) {
    char b[160];
    int n = 0;
    while (*what && n < 60) b[n++] = *what++;
    b[n++] = ' ';
    b[n] = 0;
    if (key && !F.CFStringGetCString(key, b + n, (cfidx)sizeof b - n, 0x08000100)) b[n] = 0;
    while (b[n]) n++;
    size_t out = 0;
    if (g_conn) F.IOConnectCallStructMethod(g_conn, 3, b, (size_t)n, 0, &out);
}

#if CAM_ISP >= 6
// Debug line "<what> a b c d" to the host log.
static void host_num(char* what, i32 a, i32 b, i32 c, i32 d) {
    i32 v[4] = {a, b, c, d};
    int n = 0;
    while (what[n]) n++;
    for (int i = 0; i < 4; i++) {
        char t[12];
        int l = 0;
        unsigned u = (unsigned)v[i];
        do { t[l++] = "0123456789abcdef"[u & 15]; u >>= 4; } while (u);
        while (l) what[n++] = t[--l];
        what[n++] = ' ';
    }
    what[n] = 0;
    size_t out = 0;
    if (g_conn) F.IOConnectCallStructMethod(g_conn, 3, what, (size_t)n, 0, &out);
}
#endif

typedef struct { i32 w, h, fps, binned, sw, sh, hdr; } Fmt;   // sw/sh: sensor size when the output is a FES crop (0 = same)
static const Fmt kBack[] = {{2592, 1936, 15}, {1280, 720, 30}, {960, 540, 30}, {640, 480, 30}, {352, 288, 30}};
static const Fmt kFront[] = {{640, 480, 30}, {352, 288, 30}, {320, 240, 30}};
// iPhone 5 (MediaToolbox N41/AVCaptureSession.plist).
static const Fmt kBack5[] = {{3264, 2448, 20}, {2592, 1936, 20}, {1920, 1080, 30}, {1280, 720, 30}, {960, 540, 30}, {640, 480, 30}, {480, 360, 30}};
static const Fmt kFront5[] = {{1280, 960, 30}, {1280, 720, 30}, {960, 540, 30}, {640, 480, 30}, {480, 360, 30}, {352, 288, 30}, {320, 240, 30}};
// iPhone 4S (MediaToolbox N94/AVCaptureSession.plist; 720p60 left out as on the iPhone 5).
static const Fmt kBack4S[] = {{3264, 2448, 20}, {2592, 1936, 20}, {2048, 1536, 20}, {1920, 1080, 30}, {1280, 720, 30}, {960, 540, 30}, {640, 480, 30}, {480, 360, 30}};
static const Fmt kFront4S[] = {{640, 480, 30}, {480, 360, 30}, {352, 288, 30}, {320, 240, 30}};
// iPod touch 5G (MediaToolbox N78/AVCaptureSession.plist): 5 MP back, the iPhone 5's front camera.
static const Fmt kBackIpod5[] = {{2592, 1936, 24}, {1920, 1080, 30}, {1280, 720, 30}, {960, 540, 30}, {640, 480, 30}, {480, 360, 30}};
// iPod touch 4G (MediaToolbox N81/AVCaptureSession.plist): 720p back (960x720 stills); the front is the iPhone 4's.
static const Fmt kBackIpod4[] = {{960, 720, 30}, {1280, 720, 30}, {960, 540, 30}, {640, 480, 30}, {352, 288, 30}, {320, 240, 30}};
// iPhone 6s (MediaToolbox N71/AVCaptureSession.plist, subset).
// One entry per ISP mode, in the order the real H6ISP plugin lists them; matches the FigCaptureStreamFormats of N71/AVCaptureSession.plist
// ({w, h, fps, binned, sensor w, sensor h}; the sensor size is given where the output is a front-end-scaler crop).
static const Fmt kBack6s[] = {{4096, 3024, 30, 0, 0, 0},      // FullSensor
                              {4032, 3024, 30, 0, 0, 0},      // Photo
                              {1440, 1080, 30, 0, 4032, 3024},  // Video-4by3-Low-Resolution (FES) and the Photo FES companion
                              {4096, 2304, 30, 0, 0, 0},      // Video-BES-30
                              {1920, 1080, 30, 0, 4096, 2304},  // Video-FES-30
                              {1920, 1080, 60, 0, 4096, 2304},  // Video-FES-60
                              {2048, 1152, 120, 1, 0, 0},     // Video-Binned-120
                              {1280, 720, 240, 1, 2048, 1152}};  // Video-Binned-240 (FES)
static const Fmt kFront6s[] = {{1376, 968, 60, 0, 0, 0, 0}, {1376, 968, 60, 0, 0, 0, 1}};   // + its sensor-HDR companion
#define COUNT(a) (int)(sizeof(a) / sizeof *(a))

#if CAM_ISP >= 6
enum { NOUT = 6 };
static const char* const kOutID[NOUT] = {
    "kFigCaptureStreamVideoOutputID_PrimaryScaler", "kFigCaptureStreamVideoOutputID_SecondaryScaler",
    "kFigCaptureStreamVideoOutputID_IntermediateTap", "kFigCaptureStreamVideoOutputID_StillImage",
    "kFigCaptureStreamVideoOutputID_StillImageIntermediateTap", "kFigCaptureStreamVideoOutputID_StillImageQuadra"};
#endif

typedef struct {
    CFTypeRef self;           // the stream object (not retained)
    int front;
    const Fmt* fmts;
    int nfmt, fmt, fps;
    i32 sensor;   // SensorID in the board's CameraSetup.plist
    u32 conn;
    CFTypeRef queue, stillQueue;
    CFTypeRef pool;
    CFTypeRef desc;           // format description of the pool's buffers
    void* thread;
    volatile int run, still;
    volatile int flash;       // FlashMode is ForceFlashOn
#if CAM_ISP >= 6
    // iOS 9 multi-stream: Celestial hands the stream one pixel buffer handler (a block) per output and turns outputs on.
    CFTypeRef handler[NOUT];  // the handler blocks (retained)
    CFTypeRef opool[NOUT];    // one pixel buffer pool per output, sized by VideoOutputConfigurations
    i32 ow[NOUT], oh[NOUT], ofmt[NOUT];
    int oen[NOUT];
    CFTypeRef cfg;            // VideoOutputConfigurations as set (retained)
#endif
} Stream;

static Stream* stream_of(CFTypeRef base) { return (Stream*)F.CMBaseObjectGetDerivedStorage(base); }

static CFTypeRef make_pool(i32 w, i32 h, i32 fmt) {
    CFTypeRef empty = dict(0, 0, 0);
    const void* k[4] = {konst(F.cv, "kCVPixelBufferPixelFormatTypeKey"), konst(F.cv, "kCVPixelBufferWidthKey"),
                        konst(F.cv, "kCVPixelBufferHeightKey"), konst(F.cv, "kCVPixelBufferIOSurfacePropertiesKey")};
    const void* v[4] = {num(fmt), num(w), num(h), empty};
    CFTypeRef attrs = dict(k, v, 4), pool = 0;
    F.CVPixelBufferPoolCreate(0, 0, attrs, &pool);
    for (int i = 0; i < 4; i++) F.CFRelease(v[i]);
    F.CFRelease(attrs);
    return pool;
}

// What the ISP says about each frame: a picture that needs no more focus or exposure work.
static void attach_metadata(CFTypeRef sb) {
    static CFTypeRef meta;
    if (!meta) {
        static const char* const stable[] = {"kFigCaptureStreamMetadata_AEStable", "kFigCaptureStreamMetadata_AFStable",
                                             "kFigCaptureStreamMetadata_AWBStable"};
        const void* k[3];
        const void* v[3];
        for (int i = 0; i < 3; i++) {
            k[i] = konst(F.mt, stable[i]);
            v[i] = *F.kTrue;
            if (!k[i]) return;
        }
        meta = dict(k, v, 3);
    }
    CFTypeRef key = konst(F.mt, "kFigCaptureStreamSampleBufferAttachmentKey_MetadataDictionary");
    if (key) F.CMSetAttachment(sb, key, meta, 1 /* propagate */);
}

#if CAM_ISP >= 6
// iOS 9 (multi-stream): the pixel buffer handed to an output handler carries the frame's metadata dictionary
// (kFigCaptureSampleBufferAttachmentKey_MetadataDictionary). When the still comes from the video stream (front camera:
// CaptureStillsFromVideoStream, no StillImage output) Celestial takes the frame of the capture output that has a
// BracketedCaptureSequenceNumber for the picture.
static void attach_frame_metadata(CFTypeRef pb, int still) {
    const void* k[5];
    const void* v[5];
    int n = 0;
    static const char* const stable[] = {"kFigCaptureStreamMetadata_AEStable", "kFigCaptureStreamMetadata_AFStable",
                                         "kFigCaptureStreamMetadata_AWBStable"};
    for (int i = 0; i < 3; i++) {
        k[n] = konst(F.mt, stable[i]);
        v[n] = *F.kTrue;
        if (k[n]) n++;
    }
    CFTypeRef seq = 0;
    if (still && (k[n] = konst(F.mt, "kFigCaptureStreamMetadata_BracketedCaptureSequenceNumber"))) {
        seq = num(1);
        v[n++] = seq;
    }
    CFTypeRef meta = dict(k, v, n);
    CFTypeRef key = konst(F.mt, "kFigCaptureSampleBufferAttachmentKey_MetadataDictionary");
    if (key && meta) F.CMSetAttachment(pb, key, meta, 1);
    if (meta) F.CFRelease(meta);
    if (seq) F.CFRelease(seq);
}
#endif

// One picture from the host into `queue`.
static void deliver(Stream* s, CFTypeRef queue) {
    CFTypeRef pb = 0;
    if (!s->pool || F.CVPixelBufferPoolCreatePixelBuffer(0, s->pool, &pb) || !pb) return;
    u32 out[2] = {1, 0};
    size_t outSize = sizeof out;
    F.CVPixelBufferLockBaseAddress(pb, 0);
#ifdef __LP64__
    // 64-bit guests: {fmt, 0, then per plane {u64 base, bytes per row, width, height, 0}} (host takes the low 32 bits).
    u32 in[14] = {kFmt420v};
    for (int p = 0; p < 2; p++) {
        u64 base = (u64)F.CVPixelBufferGetBaseAddressOfPlane(pb, (size_t)p);
        in[2 + 6 * p] = (u32)base;
        in[3 + 6 * p] = (u32)(base >> 32);
        in[4 + 6 * p] = (u32)F.CVPixelBufferGetBytesPerRowOfPlane(pb, (size_t)p);
        in[5 + 6 * p] = (u32)F.CVPixelBufferGetWidthOfPlane(pb, (size_t)p);
        in[6 + 6 * p] = (u32)F.CVPixelBufferGetHeightOfPlane(pb, (size_t)p);
    }
    i32 kr = F.IOConnectCallStructMethod(s->conn, 5, in, sizeof in, out, &outSize);
#else
    u32 in[9] = {kFmt420v};
    for (int p = 0; p < 2; p++) {
        in[1 + 4 * p] = (u32)F.CVPixelBufferGetBaseAddressOfPlane(pb, (size_t)p);
        in[2 + 4 * p] = (u32)F.CVPixelBufferGetBytesPerRowOfPlane(pb, (size_t)p);
        in[3 + 4 * p] = (u32)F.CVPixelBufferGetWidthOfPlane(pb, (size_t)p);
        in[4 + 4 * p] = (u32)F.CVPixelBufferGetHeightOfPlane(pb, (size_t)p);
    }
    i32 kr = F.IOConnectCallStructMethod(s->conn, 1, in, sizeof in, out, &outSize);
#endif
    F.CVPixelBufferUnlockBaseAddress(pb, 0);
    CFTypeRef sb = 0;
    if (!kr && !out[0]) {
        if (!s->desc) F.CMVideoFormatDescriptionCreateForImageBuffer(0, pb, &s->desc);
        Timing t;
        memset(&t, 0, sizeof t);
        t.duration.value = 1; t.duration.timescale = s->fps; t.duration.flags = 1;
        t.pts.value = F.FigHostTimeToNanoseconds(F.mach_absolute_time()); t.pts.timescale = 1000000000; t.pts.flags = 1;
        if (s->desc) F.CMSampleBufferCreateForImageBuffer(0, pb, 1, 0, 0, s->desc, &t, &sb);
    }
    if (sb) {
        attach_metadata(sb);
        while (F.CMBufferQueueGetBufferCount(queue) > 1) {   // the consumer is behind: drop the oldest
            CFTypeRef old = F.CMBufferQueueDequeueAndRetain(queue);
            if (!old) break;
            F.CFRelease(old);
        }
        F.CMBufferQueueEnqueue(queue, sb);
        F.CFRelease(sb);
    }
    F.CFRelease(pb);
}

#if CAM_ISP >= 6
typedef struct { void* isa; i32 flags, reserved; void (*invoke)(void*, CFTypeRef, const CMTime*); } Block;

static int has_handlers(const Stream* s) {
    for (int i = 0; i < NOUT; i++) if (s->handler[i]) return 1;
    return 0;
}

// One picture for output `o`: its pool's buffer filled by the host, then the pixel buffer handler Celestial set for it
// (a block taking the CVPixelBuffer and its presentation CMTime).
static void deliver_out(Stream* s, int o) {
    CFTypeRef pb = 0;
    if (!s->opool[o] && s->ow[o] > 0 && s->oh[o] > 0) s->opool[o] = make_pool(s->ow[o], s->oh[o], s->ofmt[o]);
    if (!s->opool[o] || F.CVPixelBufferPoolCreatePixelBuffer(0, s->opool[o], &pb) || !pb) return;
    u32 out[2] = {1, 0};
    size_t outSize = sizeof out;
    F.CVPixelBufferLockBaseAddress(pb, 0);
    u32 in[14] = {kFmt420v};
    for (int p = 0; p < 2; p++) {
        u64 base = (u64)F.CVPixelBufferGetBaseAddressOfPlane(pb, (size_t)p);
        in[2 + 6 * p] = (u32)base;
        in[3 + 6 * p] = (u32)(base >> 32);
        in[4 + 6 * p] = (u32)F.CVPixelBufferGetBytesPerRowOfPlane(pb, (size_t)p);
        in[5 + 6 * p] = (u32)F.CVPixelBufferGetWidthOfPlane(pb, (size_t)p);
        in[6 + 6 * p] = (u32)F.CVPixelBufferGetHeightOfPlane(pb, (size_t)p);
    }
    i32 kr = F.IOConnectCallStructMethod(s->conn, 5, in, sizeof in, out, &outSize);
    F.CVPixelBufferUnlockBaseAddress(pb, 0);
    if (!kr && !out[0] && s->handler[o]) {
        attach_frame_metadata(pb, s->still && o == 0 && !s->oen[3]);
        CMTime t;
        memset(&t, 0, sizeof t);
        t.value = F.FigHostTimeToNanoseconds(F.mach_absolute_time()); t.timescale = 1000000000; t.flags = 1;
        ((Block*)s->handler[o])->invoke((void*)s->handler[o], pb, &t);
    }
    F.CFRelease(pb);
}
#endif

static void post(Stream* s, const char* name);

static void* pump(void* arg) {
    Stream* s = arg;
    while (s->run) {
#if CAM_ISP >= 6
        if (has_handlers(s)) {
            for (int o = 0; o < NOUT; o++)
                if (s->handler[o] && s->oen[o] && (o < 3 || (s->still && o == 3))) deliver_out(s, o);

            s->still = 0;
        } else
#endif
        {
            deliver(s, s->queue);
            if (s->still) {
                // With the flash on, Celestial tells the app "will capture photo" only when the pre-flash is over. Without
                // that Camera's PLCameraView gets a release and no retain for each photo, and is gone after the fourth.
                if (s->flash) post(s, "kFigCaptureStreamNotification_PreFlashComplete");
                s->still = 0;
                deliver(s, s->stillQueue);
            }
        }
        F.usleep(s->fps >= 24 ? 33000 : 66000);   // no divide: no libgcc helpers here
    }
    return 0;
}

static void drop_pool(Stream* s) {
#if CAM_ISP >= 6
    for (int o = 0; o < NOUT; o++) { if (s->opool[o]) F.CFRelease(s->opool[o]); s->opool[o] = 0; }
#endif
    if (s->pool) F.CFRelease(s->pool);
    if (s->desc) F.CFRelease(s->desc);
    s->pool = s->desc = 0;
}

static void post(Stream* s, const char* name) {
    CFTypeRef n = konst(F.mt, name);
    if (n) F.CMNotificationCenterPostNotification(F.FigCaptureDeviceGetNotificationCenter(), n, s->self, 0, 0);
}

static OSStatus stream_stop(CFTypeRef stream) {
    Stream* s = stream_of(F.FigCaptureStreamGetFigBaseObject(stream));
    host_log("stop", 0);
    if (!s->run) return 0;
    s->run = 0;
    F.pthread_join(s->thread, 0);
    u32 in = 0;
    size_t out = 0;
    F.IOConnectCallStructMethod(s->conn, 2, &in, sizeof in, 0, &out);
    drop_pool(s);
    post(s, "kFigCaptureStreamNotification_StreamStopped");
    return 0;
}

static OSStatus stream_start(CFTypeRef stream) {
    Stream* s = stream_of(F.FigCaptureStreamGetFigBaseObject(stream));
    host_log("start", 0);
    if (s->run) return 0;
    const Fmt* f = &s->fmts[s->fmt];
    u32 in[4] = {0x50434d31 /* PCM1 */, (u32)s->front, (u32)f->w, (u32)f->h};
    u32 out = 1;
    size_t outSize = sizeof out;
    if (F.IOConnectCallStructMethod(s->conn, 0, in, sizeof in, &out, &outSize) || out) return kErrParam;
    drop_pool(s);
    s->pool = make_pool(f->w, f->h, kFmt420v);
    s->run = 1;
    if (F.pthread_create(&s->thread, 0, pump, s)) { s->run = 0; return kErrParam; }
    post(s, "kFigCaptureStreamNotification_StreamStarted");
    return 0;
}

#if CAM_ISP >= 6
static void set_i(CFTypeRef d, const char* key, i32 v) {
    CFTypeRef k = konst(F.mt, key), n = num(v);
    if (k) F.CFDictionarySetValue(d, k, n);
    F.CFRelease(n);
}
// One entry of kFigCaptureStreamVideoFormatKey_SupportedOutputs (what the real ISP plugin publishes per sensor mode).
static void add_output(CFTypeRef outs, const char* id, i32 w, i32 h) {
    CFTypeRef o = F.CFDictionaryCreateMutable(0, 0, F.keyCB, F.valCB), idk = konst(F.mt, id);
    if (!o || !idk) { if (o) F.CFRelease(o); return; }
    set_i(o, "kFigCaptureStreamVideoOutputKey_NativeWidth", w);
    set_i(o, "kFigCaptureStreamVideoOutputKey_NativeHeight", h);
    float down = 0.25f;
    CFTypeRef dk = konst(F.mt, "kFigCaptureStreamVideoOutputKey_MaxDownscaleFactor"), dn = F.CFNumberCreate(0, 12, &down);
    if (dk) F.CFDictionarySetValue(o, dk, dn);
    F.CFRelease(dn);
    // DefaultCropRect: a CGRect dictionary ({X, Y, Width, Height} as doubles)
    CFTypeRef rk = konst(F.mt, "kFigCaptureStreamVideoOutputKey_DefaultCropRect");
    if (rk) {
        CFTypeRef r = F.CFDictionaryCreateMutable(0, 0, F.keyCB, F.valCB);
        const char* nm[4] = {"X", "Y", "Width", "Height"};
        double val[4] = {0, 0, (double)w, (double)h};
        for (int i = 0; i < 4; i++) {
            CFTypeRef ks = str(nm[i]), n = F.CFNumberCreate(0, 6 /* kCFNumberFloat64Type */, &val[i]);
            F.CFDictionarySetValue(r, ks, n);
            F.CFRelease(ks); F.CFRelease(n);
        }
        F.CFDictionarySetValue(o, rk, r);
        F.CFRelease(r);
    }
    CFTypeRef pk = konst(F.mt, "kFigCaptureStreamVideoOutputKey_SupportedPixelFormats");
    if (pk) {
        CFTypeRef arr = F.CFArrayCreateMutable(0, 0, F.arrayCB);
        const i32 pf[4] = {0x79757673 /* yuvs */, 0x79757666 /* yuvf */, 0x34323076 /* 420v */, 0x34323066 /* 420f */};
        for (int i = 0; i < 4; i++) { CFTypeRef n = num(pf[i]); F.CFArrayAppendValue(arr, n); F.CFRelease(n); }
        F.CFDictionarySetValue(o, pk, arr);
        F.CFRelease(arr);
    }
    F.CFDictionarySetValue(outs, idk, o);
    F.CFRelease(o);
}
#endif

static CFTypeRef supported_formats(const Stream* s) {
#ifdef CAM_TRACE
    g_tracing = 0;
#endif
    const void* k[4] = {konst(F.mt, "kFigSupportedFormat_FormatDescription"), konst(F.mt, "kFigSupportedFormat_VideoIsBinned"),
                        konst(F.mt, "kFigSupportedFormat_VideoScaleFactor"), konst(F.mt, "kFigSupportedFormat_VideoMaxFrameRate")};
    const void* all[16];
    for (int i = 0; i < s->nfmt; i++) {
        CFTypeRef d = 0;
        F.CMVideoFormatDescriptionCreate(0, kFmt420v, s->fmts[i].w, s->fmts[i].h, 0, &d);
        float one = 1.0f;
        const void* v[4] = {d, s->fmts[i].binned ? *F.kTrue : *F.kFalse, F.CFNumberCreate(0, 12 /* kCFNumberFloatType */, &one), num(s->fmts[i].fps)};
        all[i] = mdict(k, v, 4);
#if CAM_ISP >= 6
        {   // iOS 9: the rest of the sensor mode (the plugin fills these from the ISP's camera config)
            float fov = 63.0f;
            const char* const names[] = {"VideoMaxWidth", "VideoMaxHeight", "VideoMinFrameRate", "VideoMinIntegrationTime",
                                         "VideoMaxIntegrationTime", "VideoRawBitDepth"};
            const i32 vals[] = {s->fmts[i].sw ? s->fmts[i].sw : s->fmts[i].w, s->fmts[i].sh ? s->fmts[i].sh : s->fmts[i].h, 1, 100, 33333, 10};
            for (int n = 0; n < 6; n++) {
                char nm[64] = "kFigSupportedFormat_";
                int a = 0;
                while (nm[a]) a++;
                for (const char* q = names[n]; (nm[a++] = *q); q++) {}
                CFTypeRef key = konst(F.mt, nm), val = num(vals[n]);
                if (key) F.CFDictionarySetValue(all[i], key, val);
                F.CFRelease(val);
            }
            CFTypeRef key = konst(F.mt, "kFigSupportedFormat_VideoFieldOfView"), val = F.CFNumberCreate(0, 12, &fov);
            if (key) F.CFDictionarySetValue(all[i], key, val);
            F.CFRelease(val);
            for (int j = 0; j < s->nfmt; j++)
                if (s->fmts[j].sw == s->fmts[i].w && s->fmts[j].sh == s->fmts[i].h && !s->fmts[i].sw) {
                    // output i is the full-size mode; j is its FES companion
                    key = konst(F.mt, "kFigSupportedFormat_VideoOverscannedCompanionModeIndex");
                    val = num(j);
                    if (key) F.CFDictionarySetValue(all[i], key, val);
                    F.CFRelease(val);
                    break;
                }
            {   // kFigCaptureStreamVideoFormatKey_*: sensor geometry, front-end-scaler size and the outputs the mode can feed
                i32 sw = s->fmts[i].sw ? s->fmts[i].sw : s->fmts[i].w, sh = s->fmts[i].sh ? s->fmts[i].sh : s->fmts[i].h;
                set_i(all[i], "kFigCaptureStreamVideoFormatKey_SensorWidth", sw);
                set_i(all[i], "kFigCaptureStreamVideoFormatKey_SensorHeight", sh);
                if (s->fmts[i].sw) {
                    set_i(all[i], "kFigCaptureStreamVideoFormatKey_FrontEndScalerOutputWidth", s->fmts[i].w);
                    set_i(all[i], "kFigCaptureStreamVideoFormatKey_FrontEndScalerOutputHeight", s->fmts[i].h);
                }
                set_i(all[i], "kFigCaptureStreamVideoFormatKey_ISOBase", 50);
                set_i(all[i], "kFigCaptureStreamVideoFormatKey_SensorHDRMode", s->fmts[i].hdr);
                float aeg = 32.0f;
                CFTypeRef gk = konst(F.mt, "kFigCaptureStreamVideoFormatKey_DefaultAEMaxGain"), gv = F.CFNumberCreate(0, 12, &aeg);
                if (gk) F.CFDictionarySetValue(all[i], gk, gv);
                F.CFRelease(gv);
                CFTypeRef ok = konst(F.mt, "kFigCaptureStreamVideoFormatKey_SupportedOutputs");
                CFTypeRef outs = F.CFDictionaryCreateMutable(0, 0, F.keyCB, F.valCB);
                if (ok && outs) {
                    add_output(outs, "kFigCaptureStreamVideoOutputID_PrimaryScaler", s->fmts[i].w, s->fmts[i].h);
                    add_output(outs, "kFigCaptureStreamVideoOutputID_SecondaryScaler", s->fmts[i].w, s->fmts[i].h);
                    add_output(outs, "kFigCaptureStreamVideoOutputID_IntermediateTap", sw, sh);
                    add_output(outs, "kFigCaptureStreamVideoOutputID_StillImage", sw, sh);
                    F.CFDictionarySetValue(all[i], ok, outs);
                }
                if (outs) F.CFRelease(outs);
            }
            key = konst(F.mt, "kFigSupportedFormat_Experimental");
            if (key) F.CFDictionarySetValue(all[i], key, *F.kFalse);
            key = konst(F.mt, "kFigSupportedFormat_VideoLowLightContextSwitchSupported");
            if (key) F.CFDictionarySetValue(all[i], key, *F.kFalse);
        }
#endif
        F.CFRelease(v[0]); F.CFRelease(v[2]); F.CFRelease(v[3]);
    }
#ifdef CAM_TRACE
    g_tracing = 1;
#endif
    CFTypeRef a = F.CFArrayCreateMutable(0, 0, F.arrayCB);   // iOS 9 edits the list it is handed
    for (int i = 0; i < s->nfmt; i++) F.CFArrayAppendValue(a, all[i]);
    for (int i = 0; i < s->nfmt; i++) F.CFRelease(all[i]);
    return a;
}

static int is(CFTypeRef key, const char* name) {
    CFTypeRef k = konst(F.mt, name);
    return k && F.CFEqual(key, k);
}

// Celestial asks which properties a stream has: {name: {type, read/write status, serialised}}.
static CFTypeRef supported_properties(void) {
    static const char* const props[][3] = {
        {"BufferQueue", "BufferQueue", "ReadOnly"}, {"StillImageBufferQueue", "BufferQueue", "ReadOnly"},
        {"SupportedFormatsArray", "Collection", "ReadOnly"}, {"FormatIndex", "Number", "ReadWrite"},
        {"FormatDescription", "FormatDescription", "ReadOnly"}, {"MaximumFrameRate", "Number", "ReadWrite"},
        {"MinimumFrameRate", "Number", "ReadWrite"}, {"PortType", "String", "ReadOnly"},
        {"StillImageCaptureNow", "Unused", "WriteOnly"}, {"ModuleInfo", "Collection", "ReadOnly"}
#if CAM_ISP >= 6
        , {"MultipleOutputSupportEnabled", "Boolean", "ReadWrite"}   // Celestial: UseMultiStream needs this in the supported set
#endif
    };
    enum { N = sizeof props / sizeof *props };
    const void *names[N], *entries[N];
    const void* k[3] = {konst(F.mt, "kFigCapturePropertyTypeKey"), konst(F.mt, "kFigCapturePropertyReadWriteStatusKey"),
                        konst(F.mt, "kFigCapturePropertyShouldBeSerializedKey")};
    for (int i = 0; i < N; i++) {
        char sym[96] = "kFigCapturePropertyType_";
        char rw[96] = "kFigCapturePropertyReadWriteStatus_";
        char prop[96] = "kFigCaptureStreamProperty_";
        int a = 0, b = 0, c = 0;
        while (sym[a]) a++;
        while (rw[b]) b++;
        while (prop[c]) c++;
        for (const char* q = props[i][1]; (sym[a++] = *q); q++) {}
        for (const char* q = props[i][2]; (rw[b++] = *q); q++) {}
        for (const char* q = props[i][0]; (prop[c++] = *q); q++) {}
        const void* v[3] = {konst(F.mt, sym), konst(F.mt, rw), *F.kFalse};
        names[i] = konst(F.mt, prop);
        entries[i] = names[i] && v[0] && v[1] ? dict(k, v, 3) : 0;
        if (!entries[i]) return 0;
    }
    CFTypeRef d = dict(names, entries, N);
    for (int i = 0; i < N; i++) F.CFRelease(entries[i]);
    return d;
}

static CFTypeRef module_info(i32 id) {
    const void* k[2] = {konst(F.mt, "kFigCapturePropertyValue_SensorID"), konst(F.mt, "kFigCapturePropertyValue_ModuleIntegratorInfo")};
    const void* v[2] = {num(id), num(0)};
    CFTypeRef d = dict(k, v, 2);
    F.CFRelease(v[0]);
    F.CFRelease(v[1]);
    return d;
}

static int named(CFTypeRef key, const char* name) {
    CFTypeRef k = str(name);
    int same = F.CFEqual(key, k);
    F.CFRelease(k);
    return same;
}

static OSStatus stream_copy(CFTypeRef base, CFTypeRef key, CFTypeRef alloc, CFTypeRef* out) {
    (void)alloc;
    Stream* s = stream_of(base);
    if (!out) return kErrParam;
    *out = 0;
#ifdef CAM_TRACE
    host_log("stream get", key);
#endif
    if (is(key, "kFigCaptureStreamProperty_BufferQueue")) *out = F.CFRetain(s->queue);
    else if (is(key, "kFigCaptureStreamProperty_StillImageBufferQueue")) *out = F.CFRetain(s->stillQueue);
    else if (is(key, "kFigCaptureStreamProperty_PortType"))
        *out = F.CFRetain(konst(F.mt, s->front ? "kFigCapturePortType_FrontFacingCamera" : "kFigCapturePortType_Camera"));
    else if (is(key, "kFigCaptureStreamProperty_SupportedFormatsArray")) *out = supported_formats(s);
#if CAM_ISP >= 6
    else if (is(key, "kFigCaptureStreamProperty_MultipleOutputSupportEnabled")) *out = F.CFRetain(*F.kTrue);
    else if (is(key, "kFigCaptureStreamProperty_VideoOutputConfigurations"))
        *out = s->cfg ? F.CFRetain(s->cfg) : F.CFDictionaryCreateMutable(0, 0, F.keyCB, F.valCB);
    else if (is(key, "kFigCaptureStreamProperty_MaxZoomFactor")) { float v = 4.0f; *out = F.CFNumberCreate(0, 12, &v); }   // _updateMaxISPZoomFactor
    else if (is(key, "kFigCaptureStreamProperty_VideoOutputsColorInfo")) {
        // {output ID: {ColorPrimaries, TransferFunction, YCbCrMatrix}} (BT.709, what BWMultiStreamCameraSourceNode expects of 420v)
        CFTypeRef d = F.CFDictionaryCreateMutable(0, 0, F.keyCB, F.valCB);
        const void* k[3] = {konst(F.cv, "kCVImageBufferColorPrimariesKey"), konst(F.cv, "kCVImageBufferTransferFunctionKey"),
                            konst(F.cv, "kCVImageBufferYCbCrMatrixKey")};
        const void* v[3] = {konst(F.cv, "kCVImageBufferColorPrimaries_ITU_R_709_2"), konst(F.cv, "kCVImageBufferTransferFunction_ITU_R_709_2"),
                            konst(F.cv, "kCVImageBufferYCbCrMatrix_ITU_R_709_2")};
        if (k[0] && k[1] && k[2] && v[0] && v[1] && v[2])
            for (int o = 0; o < NOUT; o++) {
                CFTypeRef id = konst(F.mt, kOutID[o]), c = dict(k, v, 3);
                if (id) F.CFDictionarySetValue(d, id, c);
                F.CFRelease(c);
            }
        *out = d;
    }
    else if (named(key, "LensFNumber")) { float v = 2.2f; *out = F.CFNumberCreate(0, 12, &v); }
    else if (named(key, "WhiteBalanceGain")) {
        float one = 1.0f; const char* nm[3] = {"RedGain", "GreenGain", "BlueGain"};
        CFTypeRef d = F.CFDictionaryCreateMutable(0, 0, F.keyCB, F.valCB);
        for (int i = 0; i < 3; i++) { CFTypeRef k = str(nm[i]), n = F.CFNumberCreate(0, 12, &one); F.CFDictionarySetValue(d, k, n); F.CFRelease(k); F.CFRelease(n); }
        *out = d;
    }
    else if (named(key, "WhiteBalanceCalibrations") || named(key, "VibeMitigationInfo")) *out = F.CFDictionaryCreateMutable(0, 0, F.keyCB, F.valCB);
#endif
    else if (is(key, "kFigCaptureStreamProperty_FormatIndex")) *out = num(s->fmt);
    else if (is(key, "kFigCaptureStreamProperty_FormatDescription"))
        F.CMVideoFormatDescriptionCreate(0, kFmt420v, s->fmts[s->fmt].w, s->fmts[s->fmt].h, 0, out);
    else if (is(key, "kFigCaptureStreamProperty_MaximumFrameRate")) *out = num(s->fps);
    else if (is(key, "kFigCaptureStreamProperty_MinimumFrameRate")) *out = num(s->fps);
    else if (is(key, "kFigCaptureProperty_SupportedPropertiesDictionary")) *out = supported_properties();
    else if (is(key, "kFigCaptureStreamProperty_ModuleInfo")) *out = module_info(s->sensor);
    else if (named(key, "ColorPrimaries")) *out = F.CFRetain(konst(F.cv, "kCVImageBufferColorPrimaries_ITU_R_709_2"));
    else if (named(key, "TransferFunction")) *out = F.CFRetain(konst(F.cv, "kCVImageBufferTransferFunction_ITU_R_709_2"));
    else if (named(key, "YCbCrMatrix")) *out = F.CFRetain(konst(F.cv, "kCVImageBufferYCbCrMatrix_ITU_R_601_4"));
    else {
        host_log("stream copy?", key);
        return kErrNoProperty;
    }
    return 0;
}

static OSStatus stream_set(CFTypeRef base, CFTypeRef key, CFTypeRef value) {
    Stream* s = stream_of(base);
    i32 v = 0;
    if (value && F.CFGetTypeID(value) == F.CFNumberGetTypeID()) F.CFNumberGetValue(value, 3, &v);
    if (is(key, "kFigCaptureStreamProperty_FormatIndex")) {
        if (v < 0 || v >= s->nfmt) return kErrParam;
        s->fmt = v;
        host_log(s->front ? "front format index" : "back format index", 0);
    } else if (is(key, "kFigCaptureStreamProperty_MaximumFrameRate")) {
        if (v > 0 && v <= 60) s->fps = v;
    } else if (is(key, "kFigCaptureStreamProperty_StillImageCaptureNow")) {
        s->still = 1;
        host_log("still", 0);
    } else if (is(key, "kFigCaptureStreamProperty_FlashMode")) {
        s->flash = value && is(value, "kFigCaptureFlashMode_ForceFlashOn");
        host_log(s->flash ? "flash on" : "flash off", 0);
#if CAM_ISP >= 6
    } else if (is(key, "kFigCaptureStreamProperty_VideoOutputHandlers")) {
        // {output ID: {kFigCaptureStreamVideoOutputHandlerKey_PixelBufferHandler: block}}; Celestial sets it once per output
        CFTypeRef hk = konst(F.mt, "kFigCaptureStreamVideoOutputHandlerKey_PixelBufferHandler");
        for (int o = 0; value && hk && o < NOUT; o++) {
            CFTypeRef id = konst(F.mt, kOutID[o]);
            CFTypeRef inner = id ? F.CFDictionaryGetValue(value, id) : 0;
            CFTypeRef blk = inner ? F.CFDictionaryGetValue(inner, hk) : 0;
            if (!blk) continue;
            F.CFRetain(blk);
            if (s->handler[o]) F.CFRelease(s->handler[o]);
            s->handler[o] = blk;
        }
        host_log("output handlers set", 0);
    } else if (is(key, "kFigCaptureStreamProperty_VideoOutputConfigurations")) {
        // {output ID: {Width, Height, PixelFormat, RetainedBufferCount, BufferCacheMode[, CropRect]}}
        CFTypeRef kw = konst(F.mt, "kFigCaptureStreamVideoOutputConfigurationKey_Width"),
                  kh = konst(F.mt, "kFigCaptureStreamVideoOutputConfigurationKey_Height"),
                  kf = konst(F.mt, "kFigCaptureStreamVideoOutputConfigurationKey_PixelFormat");
        for (int o = 0; value && o < NOUT; o++) {
            CFTypeRef id = konst(F.mt, kOutID[o]);
            CFTypeRef c = id ? F.CFDictionaryGetValue(value, id) : 0;
            if (!c) continue;
            i32 w = 0, h = 0, f = 0;
            CFTypeRef n;
            if (kw && (n = F.CFDictionaryGetValue(c, kw))) F.CFNumberGetValue(n, 3, &w);
            if (kh && (n = F.CFDictionaryGetValue(c, kh))) F.CFNumberGetValue(n, 3, &h);
            if (kf && (n = F.CFDictionaryGetValue(c, kf))) F.CFNumberGetValue(n, 3, &f);
            if (w != s->ow[o] || h != s->oh[o] || f != s->ofmt[o]) {
                if (s->opool[o]) F.CFRelease(s->opool[o]);
                s->opool[o] = 0;
            }
            s->ow[o] = w & ~1; s->oh[o] = h; s->ofmt[o] = f == 0x34323066 ? f : kFmt420v;   // the host writes 4:2:0 only
            char msg[96] = "output cfg (hex o w h fmt) ";
            host_num(msg, o, w, h, f);
        }
        F.CFRetain(value);
        if (s->cfg) F.CFRelease(s->cfg);
        s->cfg = value;
    } else if (is(key, "kFigCaptureStreamProperty_VideoOutputsEnabled")) {
        for (int o = 0; value && o < NOUT; o++) {
            CFTypeRef id = konst(F.mt, kOutID[o]);
            CFTypeRef b = id ? F.CFDictionaryGetValue(value, id) : 0;
            s->oen[o] = b && F.CFEqual(b, *F.kTrue);
        }
        {   // debug line: enabled mask, handler mask
            char msg[96] = "outputs enabled (hex en handlers) ";
            i32 en = 0, hm = 0;
            for (int o = 0; o < NOUT; o++) { en |= s->oen[o] << o; hm |= (s->handler[o] != 0) << o; }
            host_num(msg, en, hm, 0, 0);
        }
#endif
    } else {
        host_log("stream set", key);
    }
    return 0;   // the ISP's tuning knobs: accepted and ignored
}

static void stream_finalize(CFTypeRef base) {
    Stream* s = stream_of(base);
    if (s->run) { s->run = 0; F.pthread_join(s->thread, 0); }
    drop_pool(s);
    if (s->queue) F.CFRelease(s->queue);
    if (s->stillQueue) F.CFRelease(s->stillQueue);
#if CAM_ISP >= 6
    for (int o = 0; o < NOUT; o++) if (s->handler[o]) F.CFRelease(s->handler[o]);
    if (s->cfg) F.CFRelease(s->cfg);
#endif
    if (s->conn) F.IOServiceClose(s->conn);
}

typedef struct { CFTypeRef clock, streams; } Device;

static OSStatus device_copy(CFTypeRef base, CFTypeRef key, CFTypeRef alloc, CFTypeRef* out) {
    (void)alloc;
    Device* d = (Device*)F.CMBaseObjectGetDerivedStorage(base);
    if (!out) return kErrParam;
    *out = 0;
#ifdef CAM_TRACE
    host_log("device get", key);
#endif
    if (is(key, "kFigCaptureDeviceProperty_StreamArray")) *out = F.CFRetain(d->streams);
    else if (named(key, "SupportedPropertiesDictionary")) *out = F.CFDictionaryCreateMutable(0, 0, F.keyCB, F.valCB);   // iOS 10
    else if (is(key, "kFigCaptureDeviceProperty_Clock")) *out = F.CFRetain(d->clock);
    else {
        host_log("device copy?", key);
        return kErrNoProperty;
    }
    return 0;
}
static OSStatus device_set(CFTypeRef base, CFTypeRef key, CFTypeRef value) {
    (void)base; (void)value;
    host_log("device set", key);
    return 0;
}
static OSStatus invalidate(CFTypeRef base) { (void)base; return 0; }
static void device_finalize(CFTypeRef base) {
    Device* d = (Device*)F.CMBaseObjectGetDerivedStorage(base);
    if (d->streams) F.CFRelease(d->streams);
}
static CFTypeRef copy_desc(CFTypeRef base) { (void)base; return str("<purplish camera>"); }

#pragma pack(push, 4)   // CoreMedia's class structs are packed to 4 (arm64: pointers at 4 mod 8)
typedef struct {
    u32 version;
    size_t size;
    void* equal;
    void* invalidate;
    void* finalize;
    void* copyDesc;
    void* copyProperty;
    void* setProperty;
    void* notificationBarrier;
} BaseClass;
typedef struct { u32 version; void* start; void* stop; void* reserved[4]; } StreamClass;
typedef struct { const void* reserved; const void* base; const void* cls; } VTable;
#pragma pack(pop)

static BaseClass g_devBase, g_streamBase;
static StreamClass g_streamClass, g_devClass;
static VTable g_devVT, g_streamVT;

static CFTypeRef make_stream(CFTypeRef alloc, int front, u32 conn) {
    CFTypeRef obj = 0;
    if (F.CMDerivedObjectCreate(alloc, &g_streamVT, F.FigCaptureStreamGetClassID(), &obj) || !obj) return 0;
    Stream* s = stream_of(F.FigCaptureStreamGetFigBaseObject(obj));
    memset(s, 0, sizeof *s);
    s->self = obj;
    s->front = front;
    u32 in = 0, board = 0;   // 5 = iPhone 5, 41 = iPhone 4S (iPhone4,1), 78 = iPod touch 5G, 81 = 4G, else iPhone 4
    size_t boardSize = sizeof board;
    if (F.IOConnectCallStructMethod(conn, 4, &in, sizeof in, &board, &boardSize)) board = 4;
    // Sensor IDs as in each board's CameraSetup.plist (the 4S keeps the iPhone 4's, as before).
    if (board == 71) {
        s->fmts = front ? kFront6s : kBack6s;
        s->nfmt = front ? COUNT(kFront6s) : COUNT(kBack6s);
        s->sensor = front ? 0x0190 : 0x0247;
    } else if (board == 5) {
        s->fmts = front ? kFront5 : kBack5;
        s->nfmt = front ? COUNT(kFront5) : COUNT(kBack5);
        s->sensor = front ? 0x9760 : 0x0149;
    } else if (board == 78) {
        s->fmts = front ? kFront5 : kBackIpod5;
        s->nfmt = front ? COUNT(kFront5) : COUNT(kBackIpod5);
        s->sensor = front ? 0x9760 : 0x5690;
    } else if (board == 81) {
        s->fmts = front ? kFront : kBackIpod4;
        s->nfmt = front ? COUNT(kFront) : COUNT(kBackIpod4);
        s->sensor = front ? 0x7738 : 0x9726;
    } else if (board == 41) {
        s->fmts = front ? kFront4S : kBack4S;
        s->nfmt = front ? COUNT(kFront4S) : COUNT(kBack4S);
        s->sensor = front ? 0x7738 : 0x5651;
    } else {
        s->fmts = front ? kFront : kBack;
        s->nfmt = front ? COUNT(kFront) : COUNT(kBack);
        s->sensor = front ? 0x7738 : 0x5651;
    }
    s->fps = 30;
    s->conn = conn;
    const void* cb = F.CMBufferQueueGetCallbacksForUnsortedSampleBuffers();
    F.CMBufferQueueCreate(alloc, 0, cb, &s->queue);
    F.CMBufferQueueCreate(alloc, 0, cb, &s->stillQueue);
    return obj;
}

__attribute__((visibility("default"))) OSStatus CAT(CAT(H, CAM_ISP), ISPCaptureDeviceCreate)(CFTypeRef alloc, u32 flags, CFTypeRef* out) {
    (void)flags;
    if (!out || !load()) return kErrParam;
    // One connection per stream: each runs its own host capture.
    u32 conn[2] = {host_open(), host_open()};
    if (!conn[0] || !conn[1]) return kErrParam;
    g_conn = conn[0];
    host_log("create", 0);
    g_devBase = (BaseClass){1, sizeof(Device), 0, (void*)invalidate, (void*)device_finalize, (void*)copy_desc,
                            (void*)device_copy, (void*)device_set};
    g_streamBase = (BaseClass){1, sizeof(Stream), 0, (void*)invalidate, (void*)stream_finalize, (void*)copy_desc,
                               (void*)stream_copy, (void*)stream_set};
    g_devClass = (StreamClass){1, 0, 0, {0}};
    g_streamClass = (StreamClass){1, (void*)stream_start, (void*)stream_stop, {0}};
    g_devVT = (VTable){0, &g_devBase, &g_devClass};
    g_streamVT = (VTable){0, &g_streamBase, &g_streamClass};

    CFTypeRef dev = 0;
    if (F.CMDerivedObjectCreate(alloc, &g_devVT, F.FigCaptureDeviceGetClassID(), &dev) || !dev) return kErrParam;
    // A CMDerivedObject is its own base object.
    Device* d = (Device*)F.CMBaseObjectGetDerivedStorage(dev);
    d->clock = F.CMClockGetHostTimeClock();
    const void* st[2] = {make_stream(alloc, 0, conn[0]), make_stream(alloc, 1, conn[1])};
    if (!st[0] || !st[1]) return kErrParam;
    d->streams = F.CFArrayCreate(0, st, 2, F.arrayCB);
    F.CFRelease(st[0]);
    F.CFRelease(st[1]);
    *out = dev;
    return 0;
}
