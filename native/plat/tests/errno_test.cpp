// plat/errno_map.h: every host errno value and every private value maps into Darwin's range, by name.
// Build: ninja errno_test. Under sanitizers: g++ -std=c++20 -fsanitize=address,undefined
//   -Iplat/linux/compat -I. plat/tests/errno_test.cpp plat/linux/errno_map.cpp
#include "plat/errno_map.h"

#include <climits>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>

#include "kern/guest_abi.h"

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; printf("FAIL " __VA_ARGS__); printf("\n"); } } while (0)

#ifdef __APPLE__
int main() {   // identity: the mapping compiles away
    for (int e = 0; e <= 106; e++) CHECK(plat::darwin_errno(e) == e && plat::errno_private(e) == e, "%d", e);
    printf("errno_test: %d checks, %d failures\n", checks, fails);
    return fails != 0;
}
#else
using namespace kern::gabi;

struct Row { const char* name; int host, darwin; };
#define R(n) {#n, n, n##_}
static const Row kRows[] = {
    R(EPERM), R(ENOENT), R(ESRCH), R(EINTR), R(EIO), R(ENXIO), R(E2BIG), R(ENOEXEC), R(EBADF), R(ECHILD),
    R(EAGAIN), R(ENOMEM), R(EACCES), R(EFAULT), R(ENOTBLK), R(EBUSY), R(EEXIST), R(EXDEV), R(ENODEV),
    R(ENOTDIR), R(EISDIR), R(EINVAL), R(ENFILE), R(EMFILE), R(ENOTTY), R(ETXTBSY), R(EFBIG), R(ENOSPC),
    R(ESPIPE), R(EROFS), R(EMLINK), R(EPIPE), R(EDOM), R(ERANGE), R(EDEADLK), R(ENAMETOOLONG), R(ENOLCK),
    R(ENOSYS), R(ENOTEMPTY), R(ELOOP), R(EWOULDBLOCK), R(ENOMSG), R(EIDRM), R(ENOSTR), R(ENODATA), R(ETIME),
    R(ENOSR), R(EREMOTE), R(ENOLINK), R(EPROTO), R(EMULTIHOP), R(EBADMSG), R(EOVERFLOW), R(EILSEQ),
    R(EUSERS), R(ENOTSOCK), R(EDESTADDRREQ), R(EMSGSIZE), R(EPROTOTYPE), R(ENOPROTOOPT),
    R(EPROTONOSUPPORT), R(ESOCKTNOSUPPORT), R(EOPNOTSUPP), R(EPFNOSUPPORT), R(EAFNOSUPPORT), R(EADDRINUSE),
    R(EADDRNOTAVAIL), R(ENETDOWN), R(ENETUNREACH), R(ENETRESET), R(ECONNABORTED), R(ECONNRESET), R(ENOBUFS),
    R(EISCONN), R(ENOTCONN), R(ESHUTDOWN), R(ETOOMANYREFS), R(ETIMEDOUT), R(ECONNREFUSED), R(EHOSTDOWN),
    R(EHOSTUNREACH), R(EALREADY), R(EINPROGRESS), R(ESTALE), R(EDQUOT), R(ECANCELED), R(EOWNERDEAD),
    R(ENOTRECOVERABLE),
    // Darwin names the host lacks (plat/linux/compat/errno.h: private values).
    R(ENOTSUP), R(EPROCLIM), R(EBADRPC), R(ERPCMISMATCH), R(EPROGUNAVAIL), R(EPROGMISMATCH), R(EPROCUNAVAIL),
    R(EFTYPE), R(EAUTH), R(ENEEDAUTH), R(EPWROFF), R(EDEVERR), R(EBADEXEC), R(EBADARCH), R(ESHLIBVERS),
    R(EBADMACHO), R(ENOATTR), R(ENOPOLICY), R(EQFULL),
};
// Host names with no Darwin errno: the guest gets EIO.
static const char* const kLinuxOnly[] = {
    "ECHRNG", "EL2NSYNC", "EL3HLT", "EL3RST", "ELNRNG", "EUNATCH", "ENOCSI", "EL2HLT", "EBADE", "EBADR",
    "EXFULL", "ENOANO", "EBADRQC", "EBADSLT", "EBFONT", "ENONET", "ENOPKG", "EADV", "ESRMNT", "ECOMM",
    "EDOTDOT", "ENOTUNIQ", "EBADFD", "EREMCHG", "ELIBACC", "ELIBBAD", "ELIBSCN", "ELIBMAX", "ELIBEXEC",
    "ERESTART", "ESTRPIPE", "EUCLEAN", "ENOTNAM", "ENAVAIL", "EISNAM", "EREMOTEIO", "ENOMEDIUM",
    "EMEDIUMTYPE", "ENOKEY", "EKEYEXPIRED", "EKEYREVOKED", "EKEYREJECTED", "ERFKILL", "EHWPOISON",
};

int main() {
    std::map<int, int> named;   // host value -> Darwin
    std::set<int> reached;
    for (const Row& r : kRows) {
        CHECK(plat::darwin_errno(r.host) == r.darwin, "%s host %d -> %d, want %d", r.name, r.host,
              plat::darwin_errno(r.host), r.darwin);
        named[r.host] = r.darwin;
        reached.insert(r.darwin);
    }
    // Every Darwin number: has a name above, and survives the private round trip (ulock negates it too).
    for (int d = 1; d <= EQFULL_; d++) {
        CHECK(reached.count(d), "Darwin %d has no name", d);
        CHECK(plat::darwin_errno(plat::errno_private(d)) == d, "private %d", d);
        CHECK(!named.count(d) || plat::errno_private(d) != d, "private %d looks like a host value", d);
    }
    // Every value a host call can return, and the private range around its edges.
    int host_named = 0;
    for (int h = 0; h < 4096; h++) {
        const int d = plat::darwin_errno(h);
        if (h == 0) { CHECK(d == 0, "0 -> %d", d); continue; }
        if (h > plat::kErrnoPrivate && h <= plat::kErrnoPrivate + EQFULL_) continue;
        CHECK(d >= 1 && d <= EQFULL_, "host %d -> %d", h, d);
        CHECK(named.count(h) ? d == named[h] : d == EIO_, "host %d -> %d", h, d);
#ifdef __GLIBC__
        if (const char* n = strerrorname_np(h)) {   // glibc's own list: nothing may be forgotten
            host_named++;
            bool only = false;
            for (const char* l : kLinuxOnly) only |= !strcmp(n, l);
            CHECK(only != (named.count(h) != 0), "host %d %s is in neither list (or both)", h, n);
        }
#endif
    }
    for (int h : {INT_MIN, -106, -1, plat::kErrnoPrivate, plat::kErrnoPrivate + EQFULL_ + 1, INT_MAX})
        CHECK(plat::darwin_errno(h) == EIO_, "%d -> %d", h, plat::darwin_errno(h));
    CHECK(plat::darwin_errno(ENOTSUP) == 45 && plat::darwin_errno(EOPNOTSUPP) == 102, "ENOTSUP / EOPNOTSUPP");
    CHECK(plat::darwin_errno(EAGAIN) == 35 && plat::darwin_errno(EDEADLK) == 11, "EAGAIN / EDEADLK swap");
    printf("errno_test: %d host names, %d checks, %d failures\n", host_named, checks, fails);
    return fails != 0;
}
#endif
