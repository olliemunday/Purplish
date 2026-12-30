// Guest program (armv7): the file syscalls as the emulator answers them. The log must be the same on every host, so it
// holds no inode or device numbers, no current times and nothing that depends on the host filesystem's layout.
// Only ordinary, valid calls (it also runs on a Mac). Raw system calls: the numbers and layouts are the guest's.
// Build like native/tests/build.sh (start.s and libSystem.tbd from there):
//   xcrun clang -target armv7-apple-ios5.0 -isysroot /dev/null -nostdlib -mno-thumb -O1 filetest.c start.s -L<dir> -lSystem -Wl,-e,start
// Run: filetest. It works in /tmp/filetest, which must not exist yet.
int printf(const char*, ...);
int fflush(void*);
int fork(void);
void _exit(int);
int strcmp(const char*, const char*);
unsigned long strlen(const char*);
int memcmp(const void*, const void*, unsigned long);
void* memset(void*, int, unsigned long);
void* memcpy(void*, const void*, unsigned long);

typedef unsigned int u32;
typedef unsigned short u16;
typedef unsigned char u8;
typedef long long i64;
typedef unsigned long long u64;

static int err;   // errno of the last failed call
static i64 sys6(int n, long a, long b, long c, long d, long e, long f) {
    register long r0 __asm__("r0") = a;
    register long r1 __asm__("r1") = b;
    register long r2 __asm__("r2") = c;
    register long r3 __asm__("r3") = d;
    register long r4 __asm__("r4") = e;
    register long r5 __asm__("r5") = f;
    register long r12 __asm__("r12") = n;
    long failed;
    __asm__ volatile("svc #0x80\n\tmov %0, #0\n\tmovcs %0, #1"
                     : "=r"(failed), "+r"(r0), "+r"(r1)
                     : "r"(r2), "r"(r3), "r"(r4), "r"(r5), "r"(r12) : "cc", "memory");
    if (failed) { err = (int)r0; return -1; }
    err = 0;
    return (i64)(((u64)(u32)r1 << 32) | (u32)r0);
}
#define S(n, a, b, c, d, e, f) ((int)sys6(n, (long)(a), (long)(b), (long)(c), (long)(d), (long)(e), (long)(f)))
#define S1(n, a) S(n, a, 0, 0, 0, 0, 0)
#define S2(n, a, b) S(n, a, b, 0, 0, 0, 0)
#define S3(n, a, b, c) S(n, a, b, c, 0, 0, 0)

#define O_RDONLY 0
#define O_WRONLY 1
#define O_RDWR 2
#define O_NONBLOCK 4
#define O_APPEND 8
#define O_SHLOCK 0x10
#define O_EXLOCK 0x20
#define O_SYNC 0x80
#define O_NOFOLLOW 0x100
#define O_CREAT 0x200
#define O_TRUNC 0x400
#define O_EXCL 0x800
#define O_EVTONLY 0x8000
#define O_DIRECTORY 0x100000
#define O_SYMLINK 0x200000
#define O_DSYNC 0x400000
#define O_CLOEXEC 0x1000000
#define FL_MASK (3 | O_NONBLOCK | O_APPEND | O_SYNC | O_DSYNC)

static int op(const char* p, int flags) { return S3(5, p, flags, 0644); }
static int cl(int fd) { return S1(6, fd); }
static int rd(int fd, void* b, int n) { return S3(3, fd, b, n); }
static int wr(int fd, const void* b, int n) { return S3(4, fd, b, n); }
static int fc(int fd, int cmd, long a) { return S3(92, fd, cmd, a); }
static i64 sk(int fd, i64 off, int whence) { return sys6(199, fd, (long)(u32)off, (long)(off >> 32), whence, 0, 0); }
// 0 if the call succeeded, else its errno
static int e(int r) { return r < 0 ? err : 0; }
static void opened(const char* what, int fd) {
    printf("%s: %d\n", what, e(fd));
    if (fd >= 0) cl(fd);
}
static void put(const char* p, const char* text) {
    int fd = op(p, O_WRONLY | O_CREAT | O_TRUNC);
    wr(fd, text, (int)strlen(text));
    cl(fd);
}
static const char* slurp(const char* p) {
    static char b[128];
    memset(b, 0, sizeof b);
    int fd = op(p, O_RDONLY);
    if (fd < 0) return "<no file>";
    rd(fd, b, sizeof b - 1);
    cl(fd);
    return b;
}
static const char* tail(const char* s, const char* end) {   // does s end with `end`
    unsigned long n = strlen(s), m = strlen(end);
    return n >= m && !strcmp(s + n - m, end) ? "yes" : "no";
}

struct ts { int sec, nsec; };
struct st32 {   // struct stat, 96 bytes
    int dev; u32 ino; u16 mode, nlink; u32 uid, gid; int rdev;
    struct ts at, mt, ct;
    i64 size, blocks; int blksize; u32 flags, gen; int spare; i64 q[2];
} __attribute__((packed, aligned(4)));
struct st64 {   // struct stat64, 108 bytes
    int dev; u16 mode, nlink; u64 ino; u32 uid, gid; int rdev;
    struct ts at, mt, ct, bt;
    i64 size, blocks; int blksize; u32 flags, gen; int spare; i64 q[2];
} __attribute__((packed, aligned(4)));
struct statfs64 {
    u32 bsize; int iosize; u64 blocks, bfree, bavail, files, ffree; int fsid[2];
    u32 owner, type, flags, subtype; char fstypename[16], mntonname[1024], mntfromname[1024]; u32 reserved[8];
};
struct flk { i64 start, len; int pid; short type, whence; } __attribute__((packed, aligned(4)));

static int before(struct ts a, struct ts b) { return a.sec < b.sec || (a.sec == b.sec && a.nsec <= b.nsec); }

static void show_stat(const char* what, const char* p, int follow) {
    struct st64 s;
    memset(&s, 0, sizeof s);
    int r = S2(follow ? 338 : 340, p, &s);
    if (r < 0) { printf("%s: errno %d\n", what, err); return; }
    int reg = (s.mode & 0170000) == 0100000;
    printf("%s: mode %o uid %u gid %u gen %u", what, s.mode, s.uid, s.gid, s.gen);
    if (reg) printf(" nlink %u size %lld flags %x", s.nlink, s.size, s.flags);
    printf("\n");
}

static void open_flags(void) {
    printf("-- open\n");
    opened("create excl", op("f", O_WRONLY | O_CREAT | O_EXCL));
    opened("create excl again", op("f", O_WRONLY | O_CREAT | O_EXCL));
    S2(57, "f", "ln");
    opened("excl on symlink", op("ln", O_WRONLY | O_CREAT | O_EXCL));
    S2(57, "nowhere", "dangling");
    opened("nofollow symlink", op("ln", O_NOFOLLOW));
    opened("symlink flag", op("ln", O_SYMLINK));
    opened("missing", op("none", O_RDONLY));
    opened("directory on file", op("f", O_DIRECTORY));
    S2(136, "d", 0755);
    opened("directory on dir", op("d", O_DIRECTORY));
    opened("write a directory", op("d", O_WRONLY));
    opened("rdwr a directory", op("d", O_RDWR));
    opened("truncate a directory", op("d", O_TRUNC));
    opened("creat rdonly on dir", op("d", O_CREAT));
    opened("event only", op("f", O_EVTONLY));
    int fd = op("f", O_RDWR | O_CLOEXEC);
    printf("cloexec: getfd %d\n", fc(fd, 1, 0));
    cl(fd);
    static const int modes[] = {O_RDONLY, O_WRONLY, O_RDWR | O_APPEND, O_RDONLY | O_NONBLOCK, O_WRONLY | O_SYNC, O_WRONLY | O_DSYNC};
    for (int i = 0; i < 6; i++) {
        fd = op("f", modes[i]);
        printf("open 0x%x: getfl 0x%x\n", modes[i], fc(fd, 3, 0) & FL_MASK);
        cl(fd);
    }
    put("lk", "hello");
    int ex = op("lk", O_RDWR | O_EXLOCK);
    printf("exlock: %d\n", e(ex));
    opened("second exlock", op("lk", O_EXLOCK | O_NONBLOCK));
    opened("shlock against exlock", op("lk", O_SHLOCK | O_NONBLOCK));
    opened("trunc against exlock", op("lk", O_WRONLY | O_TRUNC | O_EXLOCK | O_NONBLOCK));
    printf("content after refused trunc: %s\n", slurp("lk"));
    cl(ex);
    int sh = op("lk", O_SHLOCK);
    opened("second shlock", op("lk", O_SHLOCK | O_NONBLOCK));
    opened("exlock against shlock", op("lk", O_EXLOCK | O_NONBLOCK));
    cl(sh);
}

static void fcntls(void) {
    printf("-- fcntl\n");
    put("c", "0123456789");
    int fd = op("c", O_RDWR);
    int d = fc(fd, 0, 40);   // F_DUPFD
    printf("dupfd >= 40: %d getfd %d\n", d >= 40, fc(d, 1, 0));
    int d2 = fc(fd, 67, 50);   // F_DUPFD_CLOEXEC
    printf("dupfd_cloexec >= 50: %d getfd %d\n", d2 >= 50, fc(d2, 1, 0));
    fc(d, 2, 1);
    printf("setfd: %d other %d\n", fc(d, 1, 0), fc(fd, 1, 0));
    printf("setfl: %d\n", e(fc(fd, 4, O_APPEND | O_NONBLOCK)));
    printf("getfl via dup: 0x%x\n", fc(d, 3, 0) & FL_MASK);
    fc(fd, 4, 0);
    printf("cleared: 0x%x\n", fc(d, 3, 0) & FL_MASK);
    static char path[1024];
    printf("getpath: %d ends %s\n", e(fc(fd, 50, (long)path)), tail(path, "/filetest/c"));
    printf("nocache %d rdahead %d fullfsync %d rdadvise %d\n", e(fc(fd, 48, 1)), e(fc(fd, 45, 1)), e(fc(fd, 51, 0)), e(fc(fd, 44, (long)path)));
    struct { u32 flags; int posmode; i64 offset, length, got; } __attribute__((packed, aligned(4))) pre = {0, 3, 0, 4096, 0};
    int r = fc(fd, 42, (long)&pre);
    printf("preallocate: %d got %d\n", e(r), pre.got >= 4096);
    struct st64 s;
    S2(339, fd, &s);
    printf("size after preallocate: %lld\n", s.size);
    i64 sz = 4;
    printf("setsize: %d\n", e(fc(fd, 43, (long)&sz)));
    printf("content: %s\n", slurp("c"));
    int ro = op("c", O_RDONLY);
    printf("preallocate rdonly: %d\n", e(fc(ro, 42, (long)&pre)));
    cl(ro);
    cl(fd);
    cl(d);
    cl(d2);
}

static void locks(void) {
    printf("-- locks\n");
    put("l", "0123456789");
    int fd = op("l", O_RDWR);
    struct flk f = {0, 4, 0, 3 /* F_WRLCK */, 0};
    printf("setlk write: %d\n", e(fc(fd, 8, (long)&f)));
    printf("flock ex nb: %d\n", e(S2(131, fd, 2 | 4)));
    int d = S1(41, fd);
    int other = op("l", O_RDWR);
    printf("flock from another open: %d\n", e(S2(131, other, 2 | 4)));
    fflush(0);
    int pid = fork();
    if (pid == 0) {
        struct flk q = {0, 0, 0, 3, 0};
        int r = fc(fd, 7, (long)&q);   // record locks are not inherited: the child sees the parent's
        printf("child getlk: %d type %d start %lld len %lld held by another %d\n", e(r), q.type, q.start, q.len, q.pid != 0);
        struct flk w = {2, 2, 0, 3, 0};
        printf("child setlk overlap: %d\n", e(fc(fd, 8, (long)&w)));
        w.start = 6;
        printf("child setlk elsewhere: %d\n", e(fc(fd, 8, (long)&w)));
        printf("child flock on new open: %d\n", e(S2(131, other, 1 | 4)));
        fflush(0);
        _exit(0);
    }
    int status = -1;
    S(7, pid, &status, 0, 0, 0, 0);
    printf("child status %d\n", status);
    printf("unlock through dup: %d\n", e(S2(131, d, 8)));
    printf("flock after unlock: %d\n", e(S2(131, other, 2 | 4)));
    S2(131, other, 8);
    cl(d);
    cl(other);
    struct flk o = {0, 4, 0, 1 /* F_RDLCK */, 0};
    printf("ofd setlk: %d\n", e(fc(fd, 90, (long)&o)));
    printf("ofd getlk: %d type %d\n", e(fc(fd, 92, (long)&o)), o.type);
    cl(fd);
}

static void offsets(void) {
    printf("-- seek, append, unlink\n");
    put("h", "0123456789");
    int fd = op("h", O_RDWR);
    printf("end %lld cur %lld set %lld\n", sk(fd, 0, 2), sk(fd, -4, 1), sk(fd, 2, 0));
    S3(201, fd, 1 << 20, 0);   // ftruncate: a hole after the data
    i64 data = sk(fd, 0, 4), hole = sk(fd, 0, 3);
    printf("data(0) %lld hole(0) in file %d\n", data, hole > 0 && hole <= (1 << 20));
    i64 past = sk(fd, 2 << 20, 4);
    printf("data past end: %d\n", past < 0 ? err : 0);
    printf("ftruncate shrink: %d size %lld\n", e(S3(201, fd, 6, 0)), sk(fd, 0, 2));
    cl(fd);
    printf("truncate: %d content %s\n", e(S3(200, "h", 3, 0)), slurp("h"));
    fd = op("h", O_WRONLY | O_APPEND);
    printf("pwrite on append fd: %d\n", S(154, fd, "Z", 1, 0, 0, 0));
    wr(fd, "A", 1);
    printf("content %s\n", slurp("h"));
    int ro = op("h", O_RDONLY);
    printf("ftruncate rdonly: %d\n", e(S3(201, ro, 1, 0)));
    char b[8] = {0};
    printf("pread: %d %s\n", S(153, ro, b, 2, 1, 0, 0), b);
    cl(ro);
    cl(fd);
    put("u", "gone");
    fd = op("u", O_RDWR);
    printf("unlink open file: %d\n", e(S1(10, "u")));
    struct st64 s;
    S2(339, fd, &s);
    memset(b, 0, sizeof b);
    printf("after unlink: nlink %u size %lld read %d %s\n", s.nlink, s.size, rd(fd, b, 4), b);
    static char path[1024];
    printf("getpath after unlink: %d ends %s\n", e(fc(fd, 50, (long)path)), tail(path, "/filetest/u"));
    cl(fd);
    printf("fsync %d sync %d\n", e(S1(95, 1)), e(S1(36, 0)));
}

static void stats(void) {
    printf("-- stat\n");
    put("s", "abcdef");
    show_stat("stat64", "s", 1);
    show_stat("lstat64 link", "ln", 0);
    show_stat("stat64 dir", "d", 1);
    show_stat("stat64 missing", "none", 1);
    show_stat("lstat64 dangling", "dangling", 0);
    show_stat("stat64 dangling", "dangling", 1);
    struct st32 o;
    memset(&o, 0, sizeof o);
    int r = S2(188, "s", &o);
    printf("stat: %d mode %o size %lld nlink %u gen %u\n", e(r), o.mode, o.size, o.nlink, o.gen);
    r = S2(190, "ln", &o);
    printf("lstat link: %d type %o size %lld\n", e(r), o.mode & 0170000, o.size);
    int fd = op("/dev/null", O_RDONLY);
    r = S2(189, fd, &o);
    printf("fstat null: %d type %o\n", e(r), o.mode & 0170000);
    cl(fd);
    struct st64 a;
    S2(338, "s", &a);
    printf("birth not after mtime %d, birth not after ctime %d\n", before(a.bt, a.mt), before(a.bt, a.ct));
    int tv[4] = {1000000, 123456, 2000000, 654321};
    printf("utimes: %d\n", e(S2(138, "s", tv)));
    S2(338, "s", &a);
    printf("atime %d.%09d mtime %d.%09d birth %d.%09d ctime moved on %d\n", a.at.sec, a.at.nsec, a.mt.sec, a.mt.nsec,
           a.bt.sec, a.bt.nsec, a.ct.sec > 3000000);
    fd = op("s", O_RDONLY);
    int tv2[4] = {3000000, 1, 4000000, 2};
    printf("futimes: %d\n", e(S2(139, fd, tv2)));
    S2(339, fd, &a);
    printf("atime %d.%09d mtime %d.%09d birth %d.%09d\n", a.at.sec, a.at.nsec, a.mt.sec, a.mt.nsec, a.bt.sec, a.bt.nsec);
    printf("utimes now: %d\n", e(S2(138, "s", 0)));
    S2(339, fd, &a);
    printf("mtime is current %d\n", a.mt.sec > 1700000000);
    cl(fd);
    printf("chflags: %d\n", e(S2(34, "s", 0x8001)));
    S2(338, "s", &a);
    printf("flags after chflags %x\n", a.flags & 0x8001);
    u32 al[6] = {5, 0x40000, 0, 0, 0, 0};   // ATTR_CMN_FLAGS
    u32 fl = 0x8001;
    printf("setattrlist flags: %d\n", e(S(221, "s", al, &fl, 4, 0, 0)));
    S2(338, "s", &a);
    printf("flags %x\n", a.flags & 0x8001);
    fl = 0;
    S(221, "s", al, &fl, 4, 0, 0);
    S2(338, "s", &a);
    printf("flags cleared %x\n", a.flags & 0x8001);
    printf("access f %d r %d w %d x %d missing %d\n", e(S2(33, "s", 0)), e(S2(33, "s", 4)), e(S2(33, "s", 2)), e(S2(33, "s", 1)), e(S2(33, "none", 0)));
    S2(15, "s", 0755);
    printf("access x after chmod %d\n", e(S2(33, "s", 1)));
}

static void statfses(void) {
    printf("-- statfs\n");
    static struct statfs64 m[4];
    static const char* const paths[] = {"/", "/System", "/private/var/tmp", "."};
    for (int i = 0; i < 4; i++) {
        memset(m, 0, sizeof m[0]);
        int r = S2(345, paths[i], &m[0]);
        printf("statfs %s: %d type %s on %s from %s flags %x fsid1 %d bsize>=512 %d blocks %d free<=blocks %d\n", paths[i], e(r),
               m[0].fstypename, m[0].mntonname, m[0].mntfromname, m[0].flags, m[0].fsid[1], m[0].bsize >= 512, m[0].blocks > 0,
               m[0].bfree <= m[0].blocks);
    }
    int fd = op("s", O_RDONLY);
    int r = S2(346, fd, &m[0]);
    printf("fstatfs: %d on %s\n", e(r), m[0].mntonname);
    cl(fd);
    printf("getfsstat count: %d\n", S3(347, 0, 0, 2));
    int n = S3(347, m, sizeof m, 2);
    for (int i = 0; i < n; i++) printf("mount %s from %s\n", m[i].mntonname, m[i].mntfromname);
}

struct names { int n; char name[16][40]; u8 type[16]; };
static void add(struct names* l, const char* name, int type) {
    int i = l->n++;
    while (i > 0 && strcmp(l->name[i - 1], name) > 0) {
        memcpy(l->name[i], l->name[i - 1], 40);
        l->type[i] = l->type[i - 1];
        i--;
    }
    memcpy(l->name[i], name, strlen(name) + 1);
    l->type[i] = (u8)type;
}
// One getdirentries64 call's entries, in order, as "name name ..." into `out`; returns bytes.
static int read64(int fd, int cap, struct names* l, char* first) {
    static u8 buf[2048];
    u64 pos = 0;
    int n = S(344, fd, buf, cap, &pos, 0, 0);
    for (int off = 0; off < n;) {
        const u8* d = buf + off;
        u16 reclen = (u16)(d[16] | d[17] << 8);
        if (first && !*first) memcpy(first, d + 21, strlen((const char*)d + 21) + 1);
        add(l, (const char*)d + 21, d[20]);
        off += reclen;
    }
    return n;
}
static void listing(void) {
    printf("-- directories\n");
    S2(136, "dir", 0755);
    put("dir/b", "b");
    put("dir/a", "a");
    put("dir/C", "c");
    S2(136, "dir/e", 0755);
    S2(57, "a", "dir/z");
    S2(132, "dir/p", 0644);
    static struct names l;
    memset(&l, 0, sizeof l);
    int fd = op("dir", O_RDONLY);
    while (read64(fd, 2048, &l, 0) > 0) {}
    for (int i = 0; i < l.n; i++) printf("entry %s type %d\n", l.name[i], l.type[i]);
    printf("rewind: %lld\n", sk(fd, 0, 0));
    static struct names one, again, third;
    static char f1[40], f2[40];
    memset(&one, 0, sizeof one);
    read64(fd, 40, &one, f1);   // room for one record
    i64 mark = sk(fd, 0, 1);
    memset(&again, 0, sizeof again);
    read64(fd, 40, &again, f2);
    printf("small buffer: %d then %d entries, position %lld\n", one.n, again.n, mark);
    sk(fd, mark, 0);
    static char f3[40];
    memset(&third, 0, sizeof third);
    read64(fd, 40, &third, f3);
    printf("seek back gives the same entry %d\n", !strcmp(f2, f3));
    sk(fd, 0, 0);
    static u8 buf[2048];
    long base = 0;
    int n = S(196, fd, buf, sizeof buf, &base, 0, 0);
    int count = 0;
    for (int off = 0; off < n; off += buf[off + 4] | buf[off + 5] << 8) count++;
    printf("getdirentries: %d entries base %ld\n", count, base);
    cl(fd);
    fd = op("dir/a", O_RDONLY);
    printf("getdirentries64 on a file: %d\n", e(S(344, fd, buf, sizeof buf, 0, 0, 0)));
    cl(fd);
}

static void attrs(void) {
    printf("-- getattrlist\n");
    int tv[4] = {1000000, 0, 2000000, 0};
    S2(138, "dir/a", tv);
    u32 al[6] = {5, 0x1 | 0x8 | 0x200 | 0x400 | 0x1000, 0, 0x2, 0, 0};   // name objtype crtime modtime acctime, ENTRYCOUNT
    static u8 buf[512];
    int r = S(220, "dir", al, buf, sizeof buf, 0, 0);
    u32 w[16];
    memcpy(w, buf, sizeof w);
    // {length, name ref (2), objtype, crtime (2), modtime (2), acctime (2), entrycount}
    printf("dir: %d name %s type %u entries %u\n", e(r), (const char*)buf + 4 + w[1], w[3], w[10]);
    al[3] = 0;
    al[4] = 0x2;   // TOTALSIZE
    r = S(220, "dir/a", al, buf, sizeof buf, 0, 0);
    memcpy(w, buf, sizeof w);
    u64 size;
    memcpy(&size, buf + 40, 8);
    printf("file: %d name %s type %u crtime %u modtime %u acctime %u size %llu\n", e(r), (const char*)buf + 4 + w[1], w[3],
           w[4], w[6], w[8], size);
    int fd = op("dir/a", O_RDONLY);
    r = S(228, fd, al, buf, sizeof buf, 0, 0);
    printf("fgetattrlist: %d name %s\n", e(r), (const char*)buf + 4 + w[1]);
    cl(fd);
    printf("pathconf link %d name %d path %d case %d\n", S2(191, "s", 1), S2(191, "s", 4), S2(191, "s", 5), S2(191, "s", 11));
}

struct aiocb { int fd; i64 off; const void* buf; u32 n; int prio; int sig[5]; int opcode; } __attribute__((packed, aligned(4)));
static void aio(void) {
    printf("-- aio\n");
    put("aio", "0123456789");
    int fd = op("aio", O_RDWR);
    static char b[8];
    static struct aiocb w = {0}, r = {0};
    w.fd = fd; w.off = 2; w.buf = "XY"; w.n = 2;
    printf("aio_write: %d\n", e(S1(319, &w)));
    printf("aio_error %d return %d\n", S1(317, &w), S1(314, &w));
    r.fd = fd; r.off = 1; r.buf = b; r.n = 4;
    printf("aio_read: %d\n", e(S1(318, &r)));
    printf("aio_error %d return %d data %s\n", S1(317, &r), S1(314, &r), b);
    cl(fd);
    r.fd = op("aio", O_WRONLY);
    printf("aio_read on write-only: %d\n", e(S1(318, &r)));
    printf("aio_error %d return %d\n", S1(317, &r), S1(314, &r));
    cl(r.fd);
    printf("aio_error unknown: %d\n", e(S1(317, &r)));
}

int main(void) {
    S1(60, 022);   // umask
    if (S2(136, "/tmp/filetest", 0755) < 0 || S1(12, "/tmp/filetest") < 0) {
        printf("filetest: cannot set up /tmp/filetest (errno %d)\n", err);
        return 1;
    }
    open_flags();
    fcntls();
    locks();
    offsets();
    stats();
    statfses();
    listing();
    attrs();
    aio();
    printf("filetest: done\n");
    return 0;
}
