// tlsshim.dylib: TLS 1.3 / 1.2 for old iOS guests. iOS 4.x SecureTransport stops at TLS 1.0, which most servers now refuse;
// iOS 6 and 7 have TLS 1.2 but old ciphers and roots (iOS 7 on the 5s: arm64 build, fat with armv7). iOS 6 CFNetwork creates and configures its contexts with Security's private
// "_SSL*" functions (Mach-O "__SSLNewContext"), so those are hooked too.
// Inserted into apps (DYLD_INSERT_LIBRARIES via IOSUSER_EXEC_ENV). Its constructor rebinds CFNetwork's lazy/non-lazy
// pointers to Security's SSL* functions (and SecTrustEvaluate) to the ones below, which run mbedTLS over CFNetwork's
// own I/O callbacks. Only CFNetwork is rebound: lockdown, AFC, EAP and PrintKit keep Apple's SecureTransport.
//
// Certificates are checked by mbedTLS against an up-to-date root list (native/tools/truststore/roots.pem). CFNetwork
// breaks on server auth and evaluates the peer trust itself with SecTrustEvaluate; iOS 4's roots do not know today's
// CAs, so for a trust this shim handed out, a chain mbedTLS accepted (hostname included) counts as trusted.
//
// SecureTransport semantics kept: errSSLWouldBlock with partial counts from SSLRead/SSLWrite, errSSLClosedGraceful on
// close_notify, errSSLServerAuthCompleted once when kSSLSessionOptionBreakOnServerAuth is set.
//
// Porting to another iOS version: README.md next to this file (a local doc, not in git; *.md is ignored) and dsc.py
// (checks CFNetwork's SSL imports, stub-only calls and the dylib's imports against a firmware's shared cache).
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
#include <pthread.h>
#include <dlfcn.h>
#include "mbedtls/ssl.h"
#include "mbedtls/entropy.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/x509_crt.h"
#include "mbedtls/error.h"
#include "mbedtls/net_sockets.h"   // MBEDTLS_ERR_NET_* codes only
#include "psa/crypto.h"

typedef struct RootCa RootCa;
#include "roots.inc"   // kRootCAs[] (make_truststore.py, built by build.sh)

// ---- Types (iOS 4 SecureTransport / CoreFoundation / Security, 32-bit) ----
typedef int32_t OSStatus;
typedef unsigned char Boolean;
typedef const void* CFTypeRef;
typedef const struct __CFArray* CFArrayRef;
typedef struct __CFArray* CFMutableArrayRef;
typedef const struct __CFData* CFDataRef;
typedef const struct __CFString* CFStringRef;
typedef const struct __CFAllocator* CFAllocatorRef;
typedef struct __SecCertificate* SecCertificateRef;
typedef struct __SecTrust* SecTrustRef;
typedef struct __SecPolicy* SecPolicyRef;
typedef long CFIndex;
typedef uint32_t SecTrustResultType;
typedef const void* SSLConnectionRef;
typedef OSStatus (*SSLReadFunc)(SSLConnectionRef, void*, size_t*);
typedef OSStatus (*SSLWriteFunc)(SSLConnectionRef, const void*, size_t*);
typedef struct TlsCtx* SSLContextRef;

enum {
    noErr = 0, errSSLProtocol = -9800, errSSLNegotiation = -9801, errSSLFatalAlert = -9802, errSSLWouldBlock = -9803,
    errSSLSessionNotFound = -9804, errSSLClosedGraceful = -9805, errSSLClosedAbort = -9806,
    errSSLXCertChainInvalid = -9807, errSSLBadCert = -9808, errSSLCrypto = -9809, errSSLInternal = -9810,
    errSSLUnknownRootCert = -9812, errSSLNoRootCert = -9813, errSSLCertExpired = -9814, errSSLClosedNoNotify = -9816,
    errSSLBufferOverflow = -9817, errSSLPeerHandshakeFail = -9824, errSSLServerAuthCompleted = -9841,
    errSSLClientCertRequested = -9842, paramErr = -50,
};
enum { kSSLIdle, kSSLHandshake, kSSLConnected, kSSLClosed, kSSLAborted };
enum { kSSLProtocolUnknown = 0, kSSLProtocol3 = 2, kTLSProtocol1 = 4, kSSLProtocolAll = 6, kTLSProtocol11 = 7, kTLSProtocol12 = 8 };
enum { kSSLSessionOptionBreakOnServerAuth = 0, kSSLSessionOptionBreakOnCertRequested = 1 };
enum { kSecTrustResultProceed = 1, kSecTrustResultUnspecified = 4, kSecTrustResultRecoverableTrustFailure = 5 };

// CoreFoundation / Security, resolved at load (no link-time dependency).
static CFDataRef (*p_CFDataCreate)(CFAllocatorRef, const uint8_t*, CFIndex);
static CFMutableArrayRef (*p_CFArrayCreateMutable)(CFAllocatorRef, CFIndex, const void*);
static void (*p_CFArrayAppendValue)(CFMutableArrayRef, const void*);
static CFIndex (*p_CFArrayGetCount)(CFArrayRef);
static void (*p_CFRelease)(CFTypeRef);
static CFTypeRef (*p_CFRetain)(CFTypeRef);
static const void* p_kCFTypeArrayCallBacks;
static SecCertificateRef (*p_SecCertificateCreateWithData)(CFAllocatorRef, CFDataRef);
static SecPolicyRef (*p_SecPolicyCreateSSL)(Boolean, CFStringRef);
static OSStatus (*p_SecTrustCreateWithCertificates)(CFTypeRef, CFTypeRef, SecTrustRef*);
static OSStatus (*p_SecTrustEvaluate)(SecTrustRef, SecTrustResultType*);
static CFStringRef (*p_CFStringCreateWithBytes)(CFAllocatorRef, const uint8_t*, CFIndex, uint32_t, Boolean);
// Contexts are CF objects, as iOS 5+ SecureTransport's are, so a caller may CFRetain/CFRelease one.
// LP64 CoreFoundation: {isa; u8 info[4]; u32 rc} (16 bytes); 32-bit: {isa; u8 info[4]}.
typedef struct { uintptr_t isa; uint8_t info[sizeof(void*) == 8 ? 8 : 4]; } CFRuntimeBase;
typedef struct {
    CFIndex version;
    const char* className;
    void (*init)(CFTypeRef);
    CFTypeRef (*copy)(CFAllocatorRef, CFTypeRef);
    void (*finalize)(CFTypeRef);
    Boolean (*equal)(CFTypeRef, CFTypeRef);
    unsigned long (*hash)(CFTypeRef);
    CFStringRef (*copyFormattingDesc)(CFTypeRef, const void*);
    CFStringRef (*copyDebugDesc)(CFTypeRef);
} CFRuntimeClass;
static unsigned long (*p__CFRuntimeRegisterClass)(const CFRuntimeClass*);
static void* (*p__CFRuntimeCreateInstance)(CFAllocatorRef, unsigned long, CFIndex, unsigned char*);
static unsigned long g_ctx_type;
static int g_tls12;   // the OS's SecureTransport knows TLS 1.2 (iOS 5+)

#include <sys/time.h>
mbedtls_ms_time_t mbedtls_ms_time(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (mbedtls_ms_time_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

#include <stdarg.h>
#include <stdio.h>
// One write per line (the host's stderr echo prints each guest write as its own line).
static void tlog(const char* fmt, ...) {
    char b[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b, sizeof b - 1, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof b - 2) n = sizeof b - 2;
    b[n++] = '\n';
    write(2, b, (size_t)n);
}
static int g_trace;

// ---- Shared state: RNG and roots ----
static mbedtls_entropy_context g_entropy;
static mbedtls_ctr_drbg_context g_drbg;
static mbedtls_x509_crt g_roots;
static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static int g_ready;

// The only entropy source (MBEDTLS_ENTROPY_HARDWARE_ALT): every mbedtls_entropy_context gets it, PSA's own included.
int mbedtls_hardware_poll(void* d, unsigned char* out, size_t len, size_t* olen) {
    (void)d;
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0) return MBEDTLS_ERR_ENTROPY_SOURCE_FAILED;
    size_t got = 0;
    while (got < len) {
        ssize_t r = read(fd, out + got, len - got);
        if (r <= 0) break;
        got += (size_t)r;
    }
    close(fd);
    *olen = got;
    return got ? 0 : MBEDTLS_ERR_ENTROPY_SOURCE_FAILED;
}

static void global_init(void) {
    psa_status_t ps = psa_crypto_init();   // TLS 1.3 key schedule, HKDF, key shares
    if (ps != PSA_SUCCESS) {
        tlog("tlsshim: psa_crypto_init failed (%d)", (int)ps);
        return;
    }
    mbedtls_entropy_init(&g_entropy);
    mbedtls_ctr_drbg_init(&g_drbg);
    static const unsigned char pers[] = "purplish-tlsshim";
    if (mbedtls_ctr_drbg_seed(&g_drbg, mbedtls_entropy_func, &g_entropy, pers, sizeof pers - 1) != 0) {
        tlog("tlsshim: RNG seed failed");
        return;
    }
    mbedtls_x509_crt_init(&g_roots);
    int n = 0;
    for (size_t i = 0; i < sizeof kRootCAs / sizeof kRootCAs[0]; i++)
        if (mbedtls_x509_crt_parse_der_nocopy(&g_roots, kRootCAs[i].der, kRootCAs[i].der_len) == 0) n++;
    if (g_trace) tlog("tlsshim: %d roots", n);
    g_ready = 1;
}

// ---- Contexts ----
#define CTX_MAGIC 0x544c5331u   // "TLS1"
struct TlsCtx {
    CFRuntimeBase base;
    uint32_t magic;
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config conf;
    int setup;
    SSLReadFunc rf;
    SSLWriteFunc wf;
    SSLConnectionRef conn;
    char host[256];
    size_t hostlen;
    Boolean verify, any_root, exp_certs, exp_roots, break_auth;
    int state;
    int auth_reported;
    mbedtls_ms_time_t t_start;   // first SSLHandshake call (trace)
    int trust_ok;         // mbedTLS accepted the chain and hostname
    int pend_write;       // bytes of a record mbedTLS still has to flush (same length must be passed again)
    OSStatus io_err;      // last non-would-block status from the I/O callbacks
    CFArrayRef cert;
    void* peer_id;
    size_t peer_id_len;
};

static int ctx_ok(SSLContextRef c) { return c && c->magic == CTX_MAGIC; }

static int bio_send(void* p, const unsigned char* buf, size_t len) {
    SSLContextRef c = p;
    size_t n = len;
    OSStatus s = c->wf(c->conn, buf, &n);
    if (n > 0) return (int)n;
    if (s == errSSLWouldBlock || s == noErr) return MBEDTLS_ERR_SSL_WANT_WRITE;
    c->io_err = s;
    return MBEDTLS_ERR_NET_SEND_FAILED;
}

static int bio_recv(void* p, unsigned char* buf, size_t len) {
    SSLContextRef c = p;
    size_t n = len;
    OSStatus s = c->rf(c->conn, buf, &n);
    if (n > 0) return (int)n;
    if (s == errSSLWouldBlock || s == noErr) return MBEDTLS_ERR_SSL_WANT_READ;
    c->io_err = s;
    if (s == errSSLClosedGraceful || s == errSSLClosedNoNotify) return 0;   // EOF
    return MBEDTLS_ERR_NET_RECV_FAILED;
}

static OSStatus my_SSLNewContext(Boolean isServer, SSLContextRef* out) {
    if (!out) return paramErr;
    if (isServer) return errSSLInternal;   // CFNetwork client streams only
    SSLContextRef c = p__CFRuntimeCreateInstance(NULL, g_ctx_type, (CFIndex)(sizeof *c - sizeof c->base), NULL);
    if (!c) return errSSLInternal;
    c->magic = CTX_MAGIC;
    c->verify = 1;
    mbedtls_ssl_init(&c->ssl);
    mbedtls_ssl_config_init(&c->conf);
    *out = c;
    return noErr;
}

// iOS 5+ SSLCreateContext(alloc, kSSLClientSide 1 / kSSLServerSide 0, kSSLStreamType 0 / kSSLDatagramType 1): iOS 7 CFNetwork's
// way in (it no longer calls SSLNewContext).
static SSLContextRef my_SSLCreateContext(CFAllocatorRef a, int side, int type) {
    (void)a;
    if (side != 1 || type != 0) return NULL;
    SSLContextRef c = NULL;
    return my_SSLNewContext(0, &c) == noErr ? c : NULL;
}

static void ctx_finalize(CFTypeRef cf) {
    SSLContextRef c = (SSLContextRef)cf;
    mbedtls_ssl_free(&c->ssl);
    mbedtls_ssl_config_free(&c->conf);
    if (c->cert) p_CFRelease(c->cert);
    free(c->peer_id);
    c->magic = 0;
}
static const CFRuntimeClass kCtxClass = { .className = "TlsShimContext", .finalize = ctx_finalize };

static OSStatus my_SSLDisposeContext(SSLContextRef c) {
    if (!ctx_ok(c)) return paramErr;
    p_CFRelease(c);
    return noErr;
}

static OSStatus my_SSLSetIOFuncs(SSLContextRef c, SSLReadFunc r, SSLWriteFunc w) {
    if (!ctx_ok(c)) return paramErr;
    c->rf = r; c->wf = w;
    return noErr;
}
static OSStatus my_SSLSetConnection(SSLContextRef c, SSLConnectionRef conn) {
    if (!ctx_ok(c)) return paramErr;
    c->conn = conn;
    return noErr;
}
static OSStatus my_SSLGetConnection(SSLContextRef c, SSLConnectionRef* conn) {
    if (!ctx_ok(c) || !conn) return paramErr;
    *conn = c->conn;
    return noErr;
}
static OSStatus my_SSLSetPeerDomainName(SSLContextRef c, const char* name, size_t len) {
    if (!ctx_ok(c)) return paramErr;
    if (!name) len = 0;
    while (len && name[len - 1] == 0) len--;
    if (len >= sizeof c->host) return paramErr;
    memcpy(c->host, name, len);
    c->host[len] = 0;
    c->hostlen = len;
    return noErr;
}
static OSStatus my_SSLGetPeerDomainNameLength(SSLContextRef c, size_t* len) {
    if (!ctx_ok(c) || !len) return paramErr;
    *len = c->hostlen;
    return noErr;
}
static OSStatus my_SSLGetPeerDomainName(SSLContextRef c, char* name, size_t* len) {
    if (!ctx_ok(c) || !len) return paramErr;
    if (*len < c->hostlen) return errSSLBufferOverflow;
    memcpy(name, c->host, c->hostlen);
    *len = c->hostlen;
    return noErr;
}
// Protocol limits from the caller are ignored: mbedTLS negotiates TLS 1.3 or 1.2. Reported as the newest the OS's callers
// know: TLS 1.2 where SecureTransport has it, else TLS 1.0.
#define NEWEST (g_tls12 ? kTLSProtocol12 : kTLSProtocol1)
static OSStatus my_SSLSetProtocolVersionEnabled(SSLContextRef c, int p, Boolean on) {
    (void)p; (void)on;
    return ctx_ok(c) ? noErr : paramErr;
}
static OSStatus my_SSLGetProtocolVersionEnabled(SSLContextRef c, int p, Boolean* on) {
    if (!ctx_ok(c) || !on) return paramErr;
    *on = (p == kTLSProtocol1 || p == kSSLProtocolAll || (g_tls12 && (p == kTLSProtocol11 || p == kTLSProtocol12)));
    return noErr;
}
static OSStatus my_SSLGetProtocolVersion(SSLContextRef c, int* p) {
    if (!ctx_ok(c) || !p) return paramErr;
    *p = NEWEST;
    return noErr;
}
static OSStatus my_SSLGetNegotiatedProtocolVersion(SSLContextRef c, int* p) {
    if (!ctx_ok(c) || !p) return paramErr;
    *p = c->state == kSSLConnected ? NEWEST : kSSLProtocolUnknown;
    return noErr;
}
static OSStatus my_SSLSetProtocolVersionMin(SSLContextRef c, int p) { (void)p; return ctx_ok(c) ? noErr : paramErr; }
static OSStatus my_SSLSetProtocolVersionMax(SSLContextRef c, int p) { (void)p; return ctx_ok(c) ? noErr : paramErr; }
static OSStatus my_SSLGetProtocolVersionMin(SSLContextRef c, int* p) {
    if (!ctx_ok(c) || !p) return paramErr;
    *p = kTLSProtocol1;
    return noErr;
}
static OSStatus my_SSLGetProtocolVersionMax(SSLContextRef c, int* p) {
    if (!ctx_ok(c) || !p) return paramErr;
    *p = NEWEST;
    return noErr;
}
// Cipher choice and PSK (iOS 7 CFNetwork sets them on every context; PSK is only for streams that ask for it): mbedTLS
// picks its own suites, PSK is not offered.
static OSStatus my_SSLSetEnabledCiphers(SSLContextRef c, const void* ciphers, size_t n) {
    (void)ciphers; (void)n;
    return ctx_ok(c) ? noErr : paramErr;
}
static OSStatus my_SSLSetPSKSharedSecret(SSLContextRef c, const void* s, size_t n) {
    (void)s; (void)n;
    return ctx_ok(c) ? noErr : paramErr;
}
static OSStatus my_SSLSetPSKIdentity(SSLContextRef c, const void* s, size_t n) {
    (void)s; (void)n;
    return ctx_ok(c) ? noErr : paramErr;
}
static OSStatus my_SSLSetDiffieHellmanParams(SSLContextRef c, const void* p, size_t len) {
    (void)p; (void)len;
    return ctx_ok(c) ? noErr : paramErr;
}
static OSStatus my_SSLGetDiffieHellmanParams(SSLContextRef c, const void** p, size_t* len) {
    if (!ctx_ok(c) || !p || !len) return paramErr;
    *p = NULL; *len = 0;
    return noErr;
}
static OSStatus my_SSLGetClientSideAuthenticate(SSLContextRef c, int* a) {
    if (!ctx_ok(c) || !a) return paramErr;
    *a = 0;   // kNeverAuthenticate
    return noErr;
}
#define BOOL_SETTER(fn, field) \
    static OSStatus fn(SSLContextRef c, Boolean v) { if (!ctx_ok(c)) return paramErr; c->field = v; return noErr; }
BOOL_SETTER(my_SSLSetEnableCertVerify, verify)
BOOL_SETTER(my_SSLSetAllowsAnyRoot, any_root)
BOOL_SETTER(my_SSLSetAllowsExpiredCerts, exp_certs)
BOOL_SETTER(my_SSLSetAllowsExpiredRoots, exp_roots)
static OSStatus my_SSLSetAllowAnonymousCiphers(SSLContextRef c, Boolean v) {
    (void)v;
    return ctx_ok(c) ? noErr : paramErr;
}
static OSStatus my_SSLSetSessionOption(SSLContextRef c, int opt, Boolean v) {
    if (!ctx_ok(c)) return paramErr;
    if (opt == kSSLSessionOptionBreakOnServerAuth) c->break_auth = v;
    return noErr;
}
// Client certificates are not sent (mbedTLS would need the private key, which SecureTransport keeps in an identity).
static OSStatus my_SSLSetCertificate(SSLContextRef c, CFArrayRef certs) {
    if (!ctx_ok(c)) return paramErr;
    if (certs) p_CFRetain(certs);
    if (c->cert) p_CFRelease(c->cert);
    c->cert = certs;
    return noErr;
}
static OSStatus my_SSLGetCertificate(SSLContextRef c, CFArrayRef* certs) {
    if (!ctx_ok(c) || !certs) return paramErr;
    *certs = c->cert;
    return noErr;
}
static OSStatus my_SSLSetClientSideAuthenticate(SSLContextRef c, int a) {
    (void)a;
    return ctx_ok(c) ? noErr : paramErr;
}
static OSStatus my_SSLGetClientCertificateState(SSLContextRef c, int* s) {
    if (!ctx_ok(c) || !s) return paramErr;
    *s = 0;   // kSSLClientCertNone
    return noErr;
}
static OSStatus my_SSLSetPeerID(SSLContextRef c, const void* id, size_t len) {
    if (!ctx_ok(c)) return paramErr;
    free(c->peer_id);
    c->peer_id = NULL; c->peer_id_len = 0;
    if (id && len && (c->peer_id = malloc(len))) { memcpy(c->peer_id, id, len); c->peer_id_len = len; }
    return noErr;
}
static OSStatus my_SSLGetPeerID(SSLContextRef c, const void** id, size_t* len) {
    if (!ctx_ok(c) || !id || !len) return paramErr;
    *id = c->peer_id; *len = c->peer_id_len;
    return noErr;
}
static OSStatus my_SSLGetSessionState(SSLContextRef c, int* s) {
    if (!ctx_ok(c) || !s) return paramErr;
    *s = c->state;
    return noErr;
}
static OSStatus my_SSLCopyDistinguishedNames(SSLContextRef c, CFArrayRef* names) {
    if (!ctx_ok(c) || !names) return paramErr;
    *names = NULL;
    return noErr;
}
static OSStatus my_SSLGetBufferedReadSize(SSLContextRef c, size_t* n) {
    if (!ctx_ok(c) || !n) return paramErr;
    *n = c->setup ? mbedtls_ssl_get_bytes_avail(&c->ssl) : 0;
    return noErr;
}

static OSStatus fail(SSLContextRef c, int ret, OSStatus dflt) {
    c->state = kSSLAborted;
    if (g_trace) {
        char e[128];
        mbedtls_strerror(ret, e, sizeof e);
        tlog("tlsshim: %s: %s (io %d)", c->host, e, (int)c->io_err);
    }
    if (c->io_err) return c->io_err == errSSLClosedGraceful ? errSSLClosedAbort : c->io_err;
    if (ret == MBEDTLS_ERR_SSL_FATAL_ALERT_MESSAGE) return errSSLPeerHandshakeFail;
    return dflt;
}

static int setup(SSLContextRef c) {
    pthread_once(&g_once, global_init);
    if (!g_ready || !c->rf || !c->wf) return -1;
    if (mbedtls_ssl_config_defaults(&c->conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                    MBEDTLS_SSL_PRESET_DEFAULT) != 0) return -1;
    mbedtls_ssl_conf_authmode(&c->conf, MBEDTLS_SSL_VERIFY_OPTIONAL);
    mbedtls_ssl_conf_ca_chain(&c->conf, &g_roots, NULL);
    mbedtls_ssl_conf_rng(&c->conf, mbedtls_ctr_drbg_random, &g_drbg);
    if (mbedtls_ssl_setup(&c->ssl, &c->conf) != 0) return -1;
    if (c->hostlen && mbedtls_ssl_set_hostname(&c->ssl, c->host) != 0) return -1;
    mbedtls_ssl_set_bio(&c->ssl, c, bio_send, bio_recv, NULL);
    c->setup = 1;
    return 0;
}

static OSStatus my_SSLHandshake(SSLContextRef c) {
    if (!ctx_ok(c)) return paramErr;
    if (c->state == kSSLConnected) {
        if (c->break_auth && !c->auth_reported) { c->auth_reported = 1; return errSSLServerAuthCompleted; }
        return noErr;
    }
    if (c->state == kSSLClosed || c->state == kSSLAborted) return errSSLClosedAbort;
    if (!c->setup) {
        if (setup(c) != 0) { c->state = kSSLAborted; return errSSLInternal; }
        c->state = kSSLHandshake;
    }
    if (!c->t_start) c->t_start = mbedtls_ms_time();
    int ret;
    do ret = mbedtls_ssl_handshake(&c->ssl);
    while (ret == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET);
    if (ret == MBEDTLS_ERR_SSL_WANT_READ || ret == MBEDTLS_ERR_SSL_WANT_WRITE) return errSSLWouldBlock;
    if (ret != 0) return fail(c, ret, errSSLNegotiation);

    uint32_t flags = mbedtls_ssl_get_verify_result(&c->ssl);
    c->trust_ok = flags == 0;
    uint32_t ignore = 0;
    if (c->any_root) ignore |= MBEDTLS_X509_BADCERT_NOT_TRUSTED;
    if (c->exp_certs || c->exp_roots) ignore |= MBEDTLS_X509_BADCERT_EXPIRED | MBEDTLS_X509_BADCERT_FUTURE;
    c->state = kSSLConnected;
    if (g_trace) {
        tlog("tlsshim: %s: %s %s, verify flags 0x%x, handshake %ld ms", c->host, mbedtls_ssl_get_version(&c->ssl),
             mbedtls_ssl_get_ciphersuite(&c->ssl), (unsigned)flags, (long)(mbedtls_ms_time() - c->t_start));
    }
    if (c->break_auth) { c->auth_reported = 1; return errSSLServerAuthCompleted; }
    if (c->verify && (flags & ~ignore)) { c->state = kSSLAborted; return errSSLXCertChainInvalid; }
    return noErr;
}

static OSStatus my_SSLRead(SSLContextRef c, void* data, size_t len, size_t* processed) {
    if (!ctx_ok(c) || !processed) return paramErr;
    *processed = 0;
    if (c->state == kSSLClosed) return errSSLClosedGraceful;
    if (c->state != kSSLConnected) return errSSLClosedAbort;
    while (*processed < len) {
        int r = mbedtls_ssl_read(&c->ssl, (unsigned char*)data + *processed, len - *processed);
        if (r > 0) { *processed += (size_t)r; continue; }
        if (r == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET) continue;   // TLS 1.3 post-handshake message
        if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) return errSSLWouldBlock;
        if (r == 0 || r == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) { c->state = kSSLClosed; return errSSLClosedGraceful; }
        if (c->io_err == errSSLClosedGraceful || c->io_err == errSSLClosedNoNotify) {
            c->state = kSSLClosed;
            return errSSLClosedNoNotify;
        }
        return fail(c, r, errSSLClosedAbort);
    }
    return noErr;
}

static OSStatus my_SSLWrite(SSLContextRef c, const void* data, size_t len, size_t* processed) {
    if (!ctx_ok(c) || !processed) return paramErr;
    *processed = 0;
    if (c->state != kSSLConnected) return errSSLClosedAbort;
    if (c->pend_write) {   // a record mbedTLS already took: flush it (it wants the same length again)
        int r = mbedtls_ssl_write(&c->ssl, (const unsigned char*)"", (size_t)c->pend_write);
        if (r == MBEDTLS_ERR_SSL_WANT_WRITE || r == MBEDTLS_ERR_SSL_WANT_READ) return errSSLWouldBlock;
        if (r < 0) return fail(c, r, errSSLClosedAbort);
        c->pend_write = 0;
    }
    while (*processed < len) {
        size_t chunk = len - *processed;
        int max = mbedtls_ssl_get_max_out_record_payload(&c->ssl);
        if (max > 0 && chunk > (size_t)max) chunk = (size_t)max;
        int r = mbedtls_ssl_write(&c->ssl, (const unsigned char*)data + *processed, chunk);
        if (r > 0) { *processed += (size_t)r; continue; }
        if (r == MBEDTLS_ERR_SSL_WANT_READ) return errSSLWouldBlock;   // nothing taken
        if (r == MBEDTLS_ERR_SSL_WANT_WRITE) {
            // The data is in mbedTLS's record buffer already: report it taken, flush on the next call.
            c->pend_write = (int)chunk;
            *processed += chunk;
            return errSSLWouldBlock;
        }
        return fail(c, r, errSSLClosedAbort);
    }
    return noErr;
}

static OSStatus my_SSLClose(SSLContextRef c) {
    if (!ctx_ok(c)) return paramErr;
    if (c->state == kSSLConnected) mbedtls_ssl_close_notify(&c->ssl);
    c->state = kSSLClosed;
    return noErr;
}

static CFArrayRef peer_certs(SSLContextRef c) {
    const mbedtls_x509_crt* crt = c->setup ? mbedtls_ssl_get_peer_cert(&c->ssl) : NULL;
    if (!crt) return NULL;
    CFMutableArrayRef a = p_CFArrayCreateMutable(NULL, 0, p_kCFTypeArrayCallBacks);
    for (; crt; crt = crt->next) {
        CFDataRef d = p_CFDataCreate(NULL, crt->raw.p, (CFIndex)crt->raw.len);
        SecCertificateRef sc = d ? p_SecCertificateCreateWithData(NULL, d) : NULL;
        if (d) p_CFRelease(d);
        if (sc) { p_CFArrayAppendValue(a, sc); p_CFRelease(sc); }
        else if (g_trace) tlog("tlsshim: SecCertificateCreateWithData failed for a peer certificate");
    }
    if (!p_CFArrayGetCount(a)) { p_CFRelease(a); return NULL; }
    return a;
}

static OSStatus my_SSLCopyPeerCertificates(SSLContextRef c, CFArrayRef* certs) {
    if (!ctx_ok(c) || !certs) return paramErr;
    *certs = peer_certs(c);
    return noErr;
}

// Trusts handed out for verified chains: SecTrustEvaluate on them reports a pass even when iOS 4's roots disagree.
static pthread_mutex_t g_tmu = PTHREAD_MUTEX_INITIALIZER;
static SecTrustRef g_trusted[64];
static unsigned g_tnext;

static OSStatus my_SSLCopyPeerTrust(SSLContextRef c, SecTrustRef* trust) {
    if (!ctx_ok(c) || !trust) return paramErr;
    *trust = NULL;
    CFArrayRef certs = peer_certs(c);
    if (!certs) return noErr;
    CFStringRef host = c->hostlen ? p_CFStringCreateWithBytes(NULL, (const uint8_t*)c->host, (CFIndex)c->hostlen,
                                                              0x08000100 /* UTF-8 */, 0) : NULL;
    SecPolicyRef pol = p_SecPolicyCreateSSL(1, host);
    OSStatus s = p_SecTrustCreateWithCertificates(certs, pol, trust);
    if (pol) p_CFRelease(pol);
    if (host) p_CFRelease(host);
    p_CFRelease(certs);
    if (s == noErr && *trust && c->trust_ok) {
        // Retained while in the ring, so a freed trust's address cannot be reused by one mbedTLS never checked.
        p_CFRetain(*trust);
        pthread_mutex_lock(&g_tmu);
        SecTrustRef old = g_trusted[g_tnext % 64];
        g_trusted[g_tnext++ % 64] = *trust;
        pthread_mutex_unlock(&g_tmu);
        if (old) p_CFRelease(old);
    }
    return s;
}

static OSStatus my_SecTrustEvaluate(SecTrustRef t, SecTrustResultType* result) {
    OSStatus s = p_SecTrustEvaluate(t, result);
    int ours = 0;
    pthread_mutex_lock(&g_tmu);
    for (int i = 0; i < 64; i++) if (t && g_trusted[i] == t) ours = 1;
    pthread_mutex_unlock(&g_tmu);
    if (ours && result && (s != noErr || (*result != kSecTrustResultProceed && *result != kSecTrustResultUnspecified))) {
        if (g_trace) tlog("tlsshim: SecTrustEvaluate: verified chain passes (the OS said %d)", s ? (int)s : (int)*result);
        *result = kSecTrustResultUnspecified;
        return noErr;
    }
    return s;
}

// ---- Rebinding CFNetwork's pointers ----
struct Hook { const char* name; void* repl; void* orig; };
#define H(n) {#n, (void*)my_##n, NULL}
#define HP(n) {"_" #n, (void*)my_##n, NULL}   // Security's private twin of a function
static struct Hook g_hooks[] = {
    H(SSLNewContext), H(SSLDisposeContext), H(SSLSetIOFuncs), H(SSLSetConnection), H(SSLGetConnection),
    H(SSLSetPeerDomainName), H(SSLGetPeerDomainNameLength), H(SSLGetPeerDomainName),
    H(SSLSetProtocolVersionEnabled), H(SSLGetProtocolVersionEnabled), H(SSLGetProtocolVersion),
    H(SSLGetNegotiatedProtocolVersion), H(SSLSetEnableCertVerify), H(SSLSetAllowsAnyRoot),
    H(SSLSetAllowsExpiredCerts), H(SSLSetAllowsExpiredRoots), H(SSLSetAllowAnonymousCiphers),
    H(SSLSetSessionOption), H(SSLSetCertificate), H(SSLGetCertificate), H(SSLSetClientSideAuthenticate),
    H(SSLGetClientCertificateState), H(SSLSetPeerID), H(SSLGetPeerID), H(SSLGetSessionState),
    H(SSLCopyDistinguishedNames), H(SSLGetBufferedReadSize), H(SSLHandshake), H(SSLRead), H(SSLWrite),
    H(SSLClose), H(SSLCopyPeerCertificates), H(SSLCopyPeerTrust), H(SecTrustEvaluate),
    // iOS 6 CFNetwork
    H(SSLSetProtocolVersionMin), H(SSLSetProtocolVersionMax), H(SSLGetClientSideAuthenticate),
    HP(SSLNewContext), HP(SSLDisposeContext), HP(SSLCopyPeerCertificates), HP(SSLSetEnableCertVerify),
    HP(SSLSetAllowsAnyRoot), HP(SSLSetAllowsExpiredCerts), HP(SSLSetAllowsExpiredRoots), HP(SSLGetProtocolVersion),
    HP(SSLGetProtocolVersionEnabled), HP(SSLSetDiffieHellmanParams), HP(SSLGetDiffieHellmanParams),
    // iOS 7 CFNetwork (arm64 and armv7s)
    H(SSLCreateContext), H(SSLGetProtocolVersionMin), H(SSLGetProtocolVersionMax), H(SSLSetEnabledCiphers),
    H(SSLSetPSKSharedSecret), H(SSLSetPSKIdentity),
};

struct mach_header { uint32_t magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags; };
struct load_command { uint32_t cmd, cmdsize; };
#if __LP64__
#define LC_SEG 0x19   // LC_SEGMENT_64; the header has one more u32 (reserved)
struct segment_command {
    uint32_t cmd, cmdsize; char segname[16]; uint64_t vmaddr, vmsize, fileoff, filesize; uint32_t maxprot, initprot, nsects, flags;
};
struct section {
    char sectname[16], segname[16]; uint64_t addr, size; uint32_t offset, align, reloff, nreloc, flags, reserved1, reserved2, reserved3;
};
#define MH_SIZE 32
#else
#define LC_SEG 1      // LC_SEGMENT
struct segment_command {
    uint32_t cmd, cmdsize; char segname[16]; uint32_t vmaddr, vmsize, fileoff, filesize, maxprot, initprot, nsects, flags;
};
struct section {
    char sectname[16], segname[16]; uint32_t addr, size, offset, align, reloff, nreloc, flags, reserved1, reserved2;
};
#define MH_SIZE 28
#endif
uint32_t _dyld_image_count(void);
const struct mach_header* _dyld_get_image_header(uint32_t);
intptr_t _dyld_get_image_vmaddr_slide(uint32_t);
const char* _dyld_get_image_name(uint32_t);

// Every function Security exports that takes a context (iOS 4.3.3 and 6.1.3). If CFNetwork imports one the shim does not
// replace, Apple's code would get a shim context: then nothing is rebound. SSLContextGetTypeID is left out on purpose:
// CFNetwork only uses it to recognise a context the app made itself.
static const char* const kAllSsl[] = {
    "SSLAddDistinguishedName", "SSLClose", "SSLCopyDistinguishedNames", "SSLCopyPeerCertificates", "SSLCopyPeerTrust",
    "SSLDisposeContext", "SSLGetAllowAnonymousCiphers", "SSLGetAllowsAnyRoot", "SSLGetAllowsExpiredCerts",
    "SSLGetAllowsExpiredRoots", "SSLGetBufferedReadSize", "SSLGetCertificate", "SSLGetCipherSizes",
    "SSLGetClientCertificateState", "SSLGetConnection", "SSLGetDiffieHellmanParams", "SSLGetEnableCertVerify",
    "SSLGetEnabledCiphers", "SSLGetEncryptionCertificate", "SSLGetNegotiatedCipher", "SSLGetNegotiatedCurve",
    "SSLGetNegotiatedProtocolVersion", "SSLGetNumberEnabledCiphers", "SSLGetNumberSupportedCiphers",
    "SSLGetPeerCertificates", "SSLGetPeerDomainName", "SSLGetPeerDomainNameLength", "SSLGetPeerID",
    "SSLGetPeerSecTrust", "SSLGetProtocolVersion", "SSLGetProtocolVersionEnabled", "SSLGetResumableSessionInfo",
    "SSLGetRsaBlinding", "SSLGetSessionOption", "SSLGetSessionState", "SSLGetSupportedCiphers", "SSLGetTrustedRoots",
    "SSLHandshake", "SSLInternalClientRandom", "SSLInternalMasterSecret", "SSLInternalServerRandom",
    "SSLInternalSetMasterSecretFunction", "SSLInternalSetSessionTicket", "SSLInternal_PRF", "SSLNewContext", "SSLRead",
    "SSLSetAllowAnonymousCiphers", "SSLSetAllowsAnyRoot", "SSLSetAllowsExpiredCerts", "SSLSetAllowsExpiredRoots",
    "SSLSetCertificate", "SSLSetClientSideAuthenticate", "SSLSetConnection", "SSLSetDiffieHellmanParams",
    "SSLSetECDSACurves", "SSLSetEnableCertVerify", "SSLSetEnabledCiphers", "SSLSetEncryptionCertificate",
    "SSLSetIOFuncs", "SSLSetPeerDomainName", "SSLSetPeerID", "SSLSetProtocolVersion", "SSLSetProtocolVersionEnabled",
    "SSLSetRsaBlinding", "SSLSetSessionCacheTimeout", "SSLSetSessionOption", "SSLSetTrustedRoots", "SSLWrite",
    "SSLCreateContext", "SSLSetSessionConfig",   // later iOS versions
    "SSLCreateContextWithRecordFuncs", "SSLGetClientSideAuthenticate", "SSLGetDatagramWriteSize",
    "SSLGetMaxDatagramRecordSize", "SSLGetNumberOfSignatureAlgorithms", "SSLGetProtocolVersionMax",
    "SSLGetProtocolVersionMin", "SSLGetSignatureAlgorithms", "SSLSetDatagramHelloCookie", "SSLSetMaxDatagramRecordSize",
    "SSLSetProtocolVersionMax", "SSLSetProtocolVersionMin", "SSLSetRecordContext",
    "SSLSetPSKSharedSecret", "SSLSetPSKIdentity", "SSLGetPSKIdentity", "SSLSetSessionTicketsEnabled",
    "SSLSetSessionStrengthPolicy",   // iOS 7
    // private (iOS 6)
    "_SSLCopyPeerCertificates", "_SSLDisposeContext", "_SSLGetAllowsAnyRoot", "_SSLGetAllowsExpiredCerts",
    "_SSLGetAllowsExpiredRoots", "_SSLGetDiffieHellmanParams", "_SSLGetEnableCertVerify", "_SSLGetPeerCertificates",
    "_SSLGetProtocolVersion", "_SSLGetProtocolVersionEnabled", "_SSLGetRsaBlinding", "_SSLGetTrustedRoots",
    "_SSLNewContext", "_SSLNewDatagramContext", "_SSLSetAllowsAnyRoot", "_SSLSetAllowsExpiredCerts",
    "_SSLSetAllowsExpiredRoots", "_SSLSetDiffieHellmanParams", "_SSLSetEnableCertVerify", "_SSLSetProtocolVersion",
    "_SSLSetProtocolVersionEnabled", "_SSLSetRsaBlinding", "_SSLSetTrustedRoots",
};
static void* g_unhooked[sizeof kAllSsl / sizeof kAllSsl[0]];

// apply 0: count pointers to SSL functions the shim does not replace; apply 1: rebind the hooked ones.
static int rebind_image(const struct mach_header* mh, intptr_t slide, int apply) {
    int n = 0;
    const uint8_t* p = (const uint8_t*)mh + MH_SIZE;
    for (uint32_t i = 0; i < mh->ncmds; i++, p += ((const struct load_command*)p)->cmdsize) {
        const struct segment_command* sg = (const struct segment_command*)p;
        if (sg->cmd != LC_SEG || strncmp(sg->segname, "__DATA", 16)) continue;
        const struct section* s = (const struct section*)(sg + 1);
        for (uint32_t k = 0; k < sg->nsects; k++, s++) {
            uint32_t type = s->flags & 0xff;
            if (type != 6 /* S_NON_LAZY_SYMBOL_POINTERS */ && type != 7 /* S_LAZY_SYMBOL_POINTERS */) continue;
            void** ptr = (void**)(s->addr + slide);
            for (size_t j = 0; j < s->size / sizeof(void*); j++) {
                if (!apply) {
                    for (size_t u = 0; u < sizeof g_unhooked / sizeof g_unhooked[0]; u++)
                        if (g_unhooked[u] && ptr[j] == g_unhooked[u]) {
                            tlog("tlsshim: CFNetwork imports %s, which the shim does not replace: off", kAllSsl[u]);
                            n++;
                        }
                    continue;
                }
                for (size_t h = 0; h < sizeof g_hooks / sizeof g_hooks[0]; h++)
                    if (g_hooks[h].orig && ptr[j] == g_hooks[h].orig) {
                        ptr[j] = g_hooks[h].repl;
                        if (ptr[j] == g_hooks[h].repl) n++;
                        break;
                    }
            }
        }
    }
    return n;
}

__attribute__((constructor)) static void tlsshim_init(void) {
    g_trace = getenv("TLSSHIM_TRACE") != NULL;
    if (getenv("TLSSHIM_OFF")) return;
    void* sec = dlopen("/System/Library/Frameworks/Security.framework/Security", RTLD_LAZY);
    void* cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", RTLD_LAZY);
    if (!sec || !cf) return;
#define R(h, n) (*(void**)&p_##n = dlsym(h, #n))
    R(cf, CFDataCreate); R(cf, CFArrayCreateMutable); R(cf, CFArrayAppendValue); R(cf, CFArrayGetCount);
    R(cf, CFRelease); R(cf, CFRetain); R(cf, CFStringCreateWithBytes);
    p_kCFTypeArrayCallBacks = dlsym(cf, "kCFTypeArrayCallBacks");
    R(sec, SecCertificateCreateWithData); R(sec, SecPolicyCreateSSL); R(sec, SecTrustCreateWithCertificates);
    R(sec, SecTrustEvaluate);
    R(cf, _CFRuntimeRegisterClass); R(cf, _CFRuntimeCreateInstance);
    if (!p_CFDataCreate || !p_CFArrayCreateMutable || !p_CFArrayAppendValue || !p_CFArrayGetCount || !p_CFRelease ||
        !p_CFRetain || !p_CFStringCreateWithBytes || !p_kCFTypeArrayCallBacks || !p_SecCertificateCreateWithData ||
        !p_SecPolicyCreateSSL || !p_SecTrustCreateWithCertificates || !p_SecTrustEvaluate || !p__CFRuntimeRegisterClass ||
        !p__CFRuntimeCreateInstance) {
        tlog("tlsshim: missing CoreFoundation/Security symbols, off");
        return;
    }
    // A function this OS lacks stays NULL: CFNetwork cannot import it.
    for (size_t h = 0; h < sizeof g_hooks / sizeof g_hooks[0]; h++) g_hooks[h].orig = dlsym(sec, g_hooks[h].name);
    g_tls12 = dlsym(sec, "SSLSetProtocolVersionMax") != NULL;
    for (size_t u = 0; u < sizeof kAllSsl / sizeof kAllSsl[0]; u++) {
        int hooked = 0;
        for (size_t h = 0; h < sizeof g_hooks / sizeof g_hooks[0]; h++) hooked |= !strcmp(kAllSsl[u], g_hooks[h].name);
        if (!hooked) g_unhooked[u] = dlsym(sec, kAllSsl[u]);
    }
    int cfn = -1;
    for (uint32_t i = 0; i < _dyld_image_count(); i++) {
        const char* name = _dyld_get_image_name(i);
        if (name && strstr(name, "/CFNetwork.framework/CFNetwork")) { cfn = (int)i; break; }
    }
    if (cfn < 0) return;
    const struct mach_header* mh = _dyld_get_image_header((uint32_t)cfn);
    intptr_t slide = _dyld_get_image_vmaddr_slide((uint32_t)cfn);
    if (rebind_image(mh, slide, 0)) return;
    g_ctx_type = p__CFRuntimeRegisterClass(&kCtxClass);
    if (!g_ctx_type) return;
    int n = rebind_image(mh, slide, 1);
    if (g_trace) tlog("tlsshim: %d CFNetwork pointers rebound", n);
}
