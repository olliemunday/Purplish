// purplishvd: the H.264 / MPEG-4 Part 2 video decoder for iPhone OS 1.x-3.x guests (armv6; runs on armv7 too).
//
// Before iOS 4, VideoToolbox loads its decoders from fixed paths: /System/Library/VideoDecoders/H264H1.videodecoder
// (H264H1Register) and MP4VH1.videodecoder (MP4VH1Register), among others. Apple's ones drive the SoC's decoder
// hardware with a hardware-level protocol (iPhone 3G: AppleH264BPDDriver / AppleMPVDDriver; iPhone 3GS: the MSVDX
// command buffers built by AppleVXD375Framework). kern/seed.cpp writes this one at both paths instead, and it hands
// each frame to the host's PurplishVideoDecoder user client (media/vxd.cpp), which decodes it with the host's
// VideoToolbox and writes the picture into the pixel buffer's planes.
//
// Plugin ABI (H264H1.videodecoder 5H11): <Name>Register() calls VTRegisterVideoDecoder(codec, CreateInstance);
// CreateInstance(codec, allocator, &decoder) makes a Fig derived object (FigDerivedObjectCreate(allocator, vtable,
// VTVideoDecoderGetClassID(), &obj)) whose vtable is {0, &base class, &video decoder class}:
//   base class {1, storage size, equal, invalidate, finalize, copyDebugDescription, copyProperty, setProperty}
//   video decoder class {1, startSession, decodeFrame, copySupportedPropertyDictionary, 0, 0}
// decodeFrame(decoder, frameRefCon, sampleBuffer, flags, &infoFlags) emits with
// VTDecoderSessionEmitDecodedFrame(session, frameRefCon, status, infoFlags, pixelBuffer).
// Output format as H264H1: 'y420' (8-bit planar 4:2:0) CoreSurface-backed buffers from the session's pool.
//
// Everything outside the stub libSystem (dlopen, dlsym, malloc, free, memset) is looked up with dlsym.
typedef unsigned int u32;
typedef int i32;
typedef const void* CFTypeRef;
typedef i32 OSStatus;
typedef unsigned long size_t;

void* dlopen(const char*, int);
void* dlsym(void*, const char*);
void* malloc(size_t);
void free(void*);
void* memset(void*, int, size_t);

enum { kCodecAVC = 0x61766331 /* avc1 */, kCodecMP4V = 0x6d703476 /* mp4v */, kFmtY420 = 0x79343230 /* y420 */ };
enum { kErrParam = -12902, kErrNotSupported = -12900, kErrDecode = -12909, kErrAlloc = -12904 };

typedef struct { i32 w, h; } Dims;

static struct {
    int ready;
    void *cf, *cm, *cv, *vt, *io;
    // CoreFoundation
    CFTypeRef (*CFStringCreateWithCString)(CFTypeRef, const char*, u32);
    CFTypeRef (*CFDictionaryGetValue)(CFTypeRef, CFTypeRef);
    CFTypeRef (*CFDictionaryCreate)(CFTypeRef, const void**, const void**, i32, const void*, const void*);
    CFTypeRef (*CFNumberCreate)(CFTypeRef, i32, const void*);
    i32 (*CFDataGetLength)(CFTypeRef);
    const unsigned char* (*CFDataGetBytePtr)(CFTypeRef);
    void (*CFRelease)(CFTypeRef);
    u32 (*CFGetTypeID)(CFTypeRef);
    u32 (*CFDataGetTypeID)(void);
    u32 (*CFDictionaryGetTypeID)(void);
    const void *keyCB, *valCB;
    // CoreMedia (Fig names before iOS 4)
    OSStatus (*FigDerivedObjectCreate)(CFTypeRef, const void*, u32, void*);
    void* (*FigBaseObjectGetDerivedStorage)(CFTypeRef);
    CFTypeRef (*FigFormatDescriptionGetExtension)(CFTypeRef, CFTypeRef);
    u32 (*FigFormatDescriptionGetMediaSubType)(CFTypeRef);
    Dims (*FigVideoFormatDescriptionGetDimensions)(CFTypeRef);
    CFTypeRef (*FigSampleBufferGetDataBuffer)(CFTypeRef);
    size_t (*FigBlockBufferGetDataLength)(CFTypeRef);
    OSStatus (*FigBlockBufferCopyDataBytes)(CFTypeRef, size_t, size_t, void*);
    // VideoToolbox
    OSStatus (*VTRegisterVideoDecoder)(u32, void*);
    u32 (*VTVideoDecoderGetClassID)(void);
    CFTypeRef (*VTVideoDecoderGetFigBaseObject)(CFTypeRef);
    OSStatus (*VTDecoderSessionSetPixelBufferAttributes)(CFTypeRef, CFTypeRef);
    CFTypeRef (*VTDecoderSessionGetPixelBufferPool)(CFTypeRef);
    OSStatus (*VTDecoderSessionEmitDecodedFrame)(CFTypeRef, void*, OSStatus, u32, CFTypeRef);
    // CoreVideo
    OSStatus (*CVPixelBufferPoolCreatePixelBuffer)(CFTypeRef, CFTypeRef, CFTypeRef*);
    OSStatus (*CVPixelBufferLockBaseAddress)(CFTypeRef, u32);
    OSStatus (*CVPixelBufferUnlockBaseAddress)(CFTypeRef, u32);
    void (*CVPixelBufferRelease)(CFTypeRef);
    size_t (*CVPixelBufferGetPlaneCount)(CFTypeRef);
    void* (*CVPixelBufferGetBaseAddressOfPlane)(CFTypeRef, size_t);
    size_t (*CVPixelBufferGetBytesPerRowOfPlane)(CFTypeRef, size_t);
    size_t (*CVPixelBufferGetHeightOfPlane)(CFTypeRef, size_t);
    size_t (*CVPixelBufferGetWidthOfPlane)(CFTypeRef, size_t);
    u32 (*CVPixelBufferGetPixelFormatType)(CFTypeRef);
    const CFTypeRef *kPixelFormat, *kWidth, *kHeight, *kCoreSurfaceProps;
    // IOKit
    CFTypeRef (*IOServiceMatching)(const char*);
    u32 (*IOServiceGetMatchingService)(u32, CFTypeRef);
    i32 (*IOServiceOpen)(u32, u32, u32, u32*);
    i32 (*IOServiceClose)(u32);
    i32 (*IOObjectRelease)(u32);
    i32 (*IOConnectCallStructMethod)(u32, u32, const void*, size_t, void*, size_t*);
    u32* mach_task_self_;
    long (*write)(int, const void*, size_t);
    int (*access)(const char*, int);
    int (*open)(const char*, int, ...);
    int dbg;
} F;

// Test trace (native/tests/vxdtest app mode): plugin calls to stderr, only where the test's media folder exists.
static void dbg(const char* s, u32 v) {
    if (F.dbg <= 0 || !F.write) return;
    char b[96];
    int n = 0;
    while (*s && n < 70) b[n++] = *s++;
    b[n++] = ' '; b[n++] = '0'; b[n++] = 'x';
    for (int i = 28; i >= 0; i -= 4) b[n++] = "0123456789abcdef"[(v >> i) & 15];
    b[n++] = '\n';
    F.write(F.dbg, "pvd: ", 5);
    F.write(F.dbg, b, n);
}

static void* open1(const char* a, const char* b) {
    void* h = dlopen(a, 1);
    return h ? h : (b ? dlopen(b, 1) : 0);
}
#define SYM(h, n) (*(void**)&F.n = dlsym(h, #n))

static int load(void) {
    if (F.ready) return F.ready > 0;
    F.ready = -1;
    F.cf = open1("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", 0);
    F.cm = open1("/System/Library/PrivateFrameworks/CoreMedia.framework/CoreMedia", "/System/Library/Frameworks/CoreMedia.framework/CoreMedia");
    F.cv = open1("/System/Library/PrivateFrameworks/CoreVideo.framework/CoreVideo", "/System/Library/Frameworks/CoreVideo.framework/CoreVideo");
    F.vt = open1("/System/Library/PrivateFrameworks/VideoToolbox.framework/VideoToolbox", "/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox");
    F.io = open1("/System/Library/Frameworks/IOKit.framework/IOKit", "/System/Library/Frameworks/IOKit.framework/Versions/A/IOKit");
    void* sys = dlopen("/usr/lib/libSystem.B.dylib", 1);
    if (!F.cf || !F.cm || !F.cv || !F.vt || !F.io || !sys) return 0;
    SYM(F.cf, CFStringCreateWithCString); SYM(F.cf, CFDictionaryGetValue); SYM(F.cf, CFDictionaryCreate);
    SYM(F.cf, CFNumberCreate); SYM(F.cf, CFDataGetLength); SYM(F.cf, CFDataGetBytePtr); SYM(F.cf, CFRelease);
    SYM(F.cf, CFGetTypeID); SYM(F.cf, CFDataGetTypeID); SYM(F.cf, CFDictionaryGetTypeID);
    F.keyCB = dlsym(F.cf, "kCFTypeDictionaryKeyCallBacks"); F.valCB = dlsym(F.cf, "kCFTypeDictionaryValueCallBacks");
    SYM(F.cm, FigDerivedObjectCreate); SYM(F.cm, FigBaseObjectGetDerivedStorage); SYM(F.cm, FigFormatDescriptionGetExtension);
    SYM(F.cm, FigFormatDescriptionGetMediaSubType); SYM(F.cm, FigVideoFormatDescriptionGetDimensions);
    SYM(F.cm, FigSampleBufferGetDataBuffer); SYM(F.cm, FigBlockBufferGetDataLength); SYM(F.cm, FigBlockBufferCopyDataBytes);
    SYM(F.vt, VTRegisterVideoDecoder); SYM(F.vt, VTVideoDecoderGetClassID); SYM(F.vt, VTVideoDecoderGetFigBaseObject);
    SYM(F.vt, VTDecoderSessionSetPixelBufferAttributes); SYM(F.vt, VTDecoderSessionGetPixelBufferPool);
    SYM(F.vt, VTDecoderSessionEmitDecodedFrame);
    SYM(F.cv, CVPixelBufferPoolCreatePixelBuffer); SYM(F.cv, CVPixelBufferLockBaseAddress); SYM(F.cv, CVPixelBufferUnlockBaseAddress);
    SYM(F.cv, CVPixelBufferRelease); SYM(F.cv, CVPixelBufferGetPlaneCount); SYM(F.cv, CVPixelBufferGetBaseAddressOfPlane);
    SYM(F.cv, CVPixelBufferGetBytesPerRowOfPlane); SYM(F.cv, CVPixelBufferGetHeightOfPlane); SYM(F.cv, CVPixelBufferGetWidthOfPlane);
    SYM(F.cv, CVPixelBufferGetPixelFormatType);
    F.kPixelFormat = dlsym(F.cv, "kCVPixelBufferPixelFormatTypeKey"); F.kWidth = dlsym(F.cv, "kCVPixelBufferWidthKey");
    F.kHeight = dlsym(F.cv, "kCVPixelBufferHeightKey"); F.kCoreSurfaceProps = dlsym(F.cv, "kCVPixelBufferCoreSurfacePropertiesKey");
    SYM(F.io, IOServiceMatching); SYM(F.io, IOServiceGetMatchingService); SYM(F.io, IOServiceOpen); SYM(F.io, IOServiceClose);
    SYM(F.io, IOObjectRelease); SYM(F.io, IOConnectCallStructMethod);
    F.mach_task_self_ = dlsym(sys, "mach_task_self_");
    *(void**)&F.write = dlsym(sys, "write"); *(void**)&F.access = dlsym(sys, "access");
    *(void**)&F.open = dlsym(sys, "open");
    // Test trace (vxdtest app mode only): appended to pvd.txt beside the test's app.conf.
    F.dbg = F.access && F.open && F.access("/private/var/mobile/Media/vxdtest/app.conf", 0) == 0
                ? F.open("/private/var/mobile/Media/vxdtest/pvd.txt", 0x209 /* O_WRONLY|O_CREAT|O_APPEND */, 0666) : -1;
    if (!F.FigDerivedObjectCreate || !F.VTRegisterVideoDecoder || !F.VTDecoderSessionEmitDecodedFrame || !F.IOConnectCallStructMethod ||
        !F.CVPixelBufferGetBaseAddressOfPlane || !F.mach_task_self_ || !F.kPixelFormat)
        return 0;
    F.ready = 1;
    return 1;
}

static CFTypeRef str(const char* s) { return F.CFStringCreateWithCString(0, s, 0x08000100 /* UTF-8 */); }

// Host user client (media/vxd.cpp PvdClient). sel 0 open, sel 1 decode, sel 2 close; see there.
static u32 host_open(void) {
    CFTypeRef m = F.IOServiceMatching("PurplishVideoDecoder");
    u32 svc = m ? F.IOServiceGetMatchingService(0, m) : 0;   // consumes m
    if (!svc) return 0;
    u32 conn = 0;
    if (F.IOServiceOpen(svc, *F.mach_task_self_, 0, &conn)) conn = 0;
    F.IOObjectRelease(svc);
    return conn;
}

typedef struct {
    CFTypeRef session;
    u32 conn;
    u32 codec;
    i32 w, h;
    u32 frames;
} Dec;

static Dec* dec_of_base(CFTypeRef base) { return (Dec*)F.FigBaseObjectGetDerivedStorage(base); }
static Dec* dec_of(CFTypeRef decoder) { return dec_of_base(F.VTVideoDecoderGetFigBaseObject(decoder)); }

static void base_finalize(CFTypeRef base) {
    Dec* d = dec_of_base(base);
    if (d && d->conn) { F.IOServiceClose(d->conn); d->conn = 0; }
}
static CFTypeRef base_copy_desc(CFTypeRef base) { (void)base; return str("<purplish video decoder>"); }
static OSStatus base_copy_property(CFTypeRef base, CFTypeRef key, CFTypeRef alloc, CFTypeRef* out) {
    (void)base; (void)alloc;
    dbg("copy_property", (u32)key);
    if (out) *out = 0;
    return kErrNotSupported;
}
static OSStatus base_set_property(CFTypeRef base, CFTypeRef key, CFTypeRef value) {
    (void)base; (void)key; (void)value;
    return 0;   // accepted and ignored (OnlyTheseFrames and the like)
}

static CFTypeRef num(i32 v) { return F.CFNumberCreate(0, 3 /* kCFNumberSInt32Type */, &v); }

static OSStatus start_session(CFTypeRef decoder, CFTypeRef session, CFTypeRef fmt) {
    Dec* d = dec_of(decoder);
    dbg("start_session", fmt ? F.FigFormatDescriptionGetMediaSubType(fmt) : 0);
    if (!d || !fmt) return kErrParam;
    d->session = session;
    d->codec = F.FigFormatDescriptionGetMediaSubType(fmt);
    Dims dm = F.FigVideoFormatDescriptionGetDimensions(fmt);
    d->w = dm.w; d->h = dm.h;
    // Codec configuration: the avcC / esds sample description extension atom.
    const unsigned char* cfg = 0;
    i32 cfgLen = 0;
    CFTypeRef k = str("SampleDescriptionExtensionAtoms");
    CFTypeRef atoms = F.FigFormatDescriptionGetExtension(fmt, k);
    F.CFRelease(k);
    if (atoms && F.CFGetTypeID(atoms) == F.CFDictionaryGetTypeID()) {
        CFTypeRef ak = str(d->codec == kCodecMP4V ? "esds" : "avcC");
        CFTypeRef data = F.CFDictionaryGetValue(atoms, ak);
        F.CFRelease(ak);
        if (data && F.CFGetTypeID(data) == F.CFDataGetTypeID()) { cfg = F.CFDataGetBytePtr(data); cfgLen = F.CFDataGetLength(data); }
    }
    dbg("config bytes", (u32)cfgLen);
    if (!d->conn) d->conn = host_open();
    dbg("host conn", d->conn);
    if (!d->conn) return kErrDecode;
    u32 in[6] = {0x50564431 /* PVD1 */, d->codec, (u32)d->w, (u32)d->h, (u32)cfg, (u32)cfgLen};
    u32 out[2] = {0, 0};
    size_t outSize = sizeof out;
    if (F.IOConnectCallStructMethod(d->conn, 0, in, sizeof in, out, &outSize) || out[0]) return kErrDecode;
    // Output buffers: 'y420' at the stream's size, CoreSurface-backed (displayable), as H264H1. (The movie renderer
    // asks for 'y420' itself: VideoToolbox converts any other decoder format back to it.)
    const void* keys[4] = {*F.kPixelFormat, *F.kWidth, *F.kHeight, 0};
    const void* vals[4] = {num(kFmtY420), num(d->w), num(d->h), 0};
    i32 n = 3;
    CFTypeRef csProps = 0;
    if (F.kCoreSurfaceProps) {
        csProps = F.CFDictionaryCreate(0, 0, 0, 0, F.keyCB, F.valCB);
        keys[3] = *F.kCoreSurfaceProps; vals[3] = csProps; n = 4;
    }
    CFTypeRef attrs = F.CFDictionaryCreate(0, keys, vals, n, F.keyCB, F.valCB);
    for (int i = 0; i < n; i++) F.CFRelease(vals[i]);
    OSStatus st = F.VTDecoderSessionSetPixelBufferAttributes(session, attrs);
    F.CFRelease(attrs);
    dbg("set attributes", (u32)st);
    return st;
}

static OSStatus decode_frame(CFTypeRef decoder, void* frameRefCon, CFTypeRef sample, u32 flags, u32* infoOut) {
    (void)flags;
    if (infoOut) *infoOut = 0;
    Dec* d = dec_of(decoder);
    if (d && d->frames < 3) dbg("decode_frame", d->frames);
    if (!d || !d->conn || !sample) return kErrParam;
    CFTypeRef bb = F.FigSampleBufferGetDataBuffer(sample);
    size_t len = bb ? F.FigBlockBufferGetDataLength(bb) : 0;
    if (!len) return kErrParam;
    unsigned char* au = malloc(len);
    if (!au) return kErrAlloc;
    OSStatus st = F.FigBlockBufferCopyDataBytes(bb, 0, len, au);
    CFTypeRef pb = 0;
    if (!st) {
        CFTypeRef pool = F.VTDecoderSessionGetPixelBufferPool(d->session);
        st = pool ? F.CVPixelBufferPoolCreatePixelBuffer(0, pool, &pb) : kErrAlloc;
    }
    u32 got = 0;
    if (!st && pb) {
        F.CVPixelBufferLockBaseAddress(pb, 0);
        // in: au, length, pixel format, plane count, then per plane {base, bytes per row, width, height} (3 max)
        u32 in[4 + 12];
        memset(in, 0, sizeof in);
        size_t np = F.CVPixelBufferGetPlaneCount(pb);
        if (np > 3) np = 3;
        in[0] = (u32)au; in[1] = (u32)len; in[2] = F.CVPixelBufferGetPixelFormatType(pb); in[3] = (u32)np;
        for (size_t p = 0; p < np; p++) {
            in[4 + 4 * p] = (u32)F.CVPixelBufferGetBaseAddressOfPlane(pb, p);
            in[5 + 4 * p] = (u32)F.CVPixelBufferGetBytesPerRowOfPlane(pb, p);
            in[6 + 4 * p] = (u32)F.CVPixelBufferGetWidthOfPlane(pb, p);
            in[7 + 4 * p] = (u32)F.CVPixelBufferGetHeightOfPlane(pb, p);
        }
        u32 out[2] = {0, 0};
        size_t outSize = sizeof out;
        if (F.IOConnectCallStructMethod(d->conn, 1, in, sizeof in, out, &outSize)) st = kErrDecode;
        else { st = (OSStatus)out[0]; got = out[1]; }
        F.CVPixelBufferUnlockBaseAddress(pb, 0);
    }
    free(au);
    d->frames++;
    if (d->frames <= 3 || st) dbg(st ? "decode error" : "emit", st ? (u32)st : got);
    F.VTDecoderSessionEmitDecodedFrame(d->session, frameRefCon, st, 0, got ? pb : 0);
    if (pb) F.CVPixelBufferRelease(pb);
    return st;
}

static OSStatus copy_supported_props(CFTypeRef decoder, CFTypeRef* out) {
    (void)decoder;
    dbg("copy_supported_props", 0);
    if (out) *out = F.CFDictionaryCreate(0, 0, 0, 0, F.keyCB, F.valCB);
    return 0;
}

// Filled at run time (fill_classes), not as initialized data: no pointer in __DATA needs a rebase, so the image works
// at any address even where dyld cannot read ld64's rebase info (iPhone OS 2 dyld; the 3.1 shared cache may sit at
// the preferred address).
static const void* kVideoDecoderClass[6];
static const void* kBaseClass[8];
static const void* kVTable[3];
static void fill_classes(void) {
    kVideoDecoderClass[0] = (void*)1; kVideoDecoderClass[1] = start_session; kVideoDecoderClass[2] = decode_frame;
    kVideoDecoderClass[3] = copy_supported_props;
    kBaseClass[0] = (void*)1; kBaseClass[1] = (void*)(sizeof(Dec) + 16); kBaseClass[4] = base_finalize;
    kBaseClass[5] = base_copy_desc; kBaseClass[6] = base_copy_property; kBaseClass[7] = base_set_property;
    kVTable[1] = kBaseClass; kVTable[2] = kVideoDecoderClass;
}

static OSStatus create_instance(u32 codec, CFTypeRef alloc, CFTypeRef* out) {
    dbg("create_instance", codec);
    if (!out) return kErrParam;
    *out = 0;
    CFTypeRef obj = 0;
    OSStatus st = F.FigDerivedObjectCreate(alloc, kVTable, F.VTVideoDecoderGetClassID(), &obj);
    if (st || !obj) return st ? st : kErrAlloc;
    Dec* d = dec_of_base(obj);
    if (d) memset(d, 0, sizeof *d);
    *out = obj;
    return 0;
}

// The host serves the decoder only where it registered PurplishVideoDecoder; otherwise register nothing, so a
// missing host side reads as "no decoder" (-12906), not as a decoder that fails.
static int host_present(void) {
    CFTypeRef m = F.IOServiceMatching("PurplishVideoDecoder");
    u32 svc = m ? F.IOServiceGetMatchingService(0, m) : 0;
    if (svc) F.IOObjectRelease(svc);
    return svc != 0;
}

void H264H1Register(void) {
    fill_classes();
    if (load() && host_present()) F.VTRegisterVideoDecoder(kCodecAVC, create_instance);
}
void MP4VH1Register(void) {
    fill_classes();
    if (load() && host_present()) F.VTRegisterVideoDecoder(kCodecMP4V, create_instance);
}
