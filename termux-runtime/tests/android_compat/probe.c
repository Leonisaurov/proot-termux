/* probe.c — freestanding raw-syscall probe for differential Android
 * compatibility tests. No libc, no loader: works as a static host ELF and can
 * be copied into a Termux rootfs as a guest executable.
 *
 * Build: cc -nostdlib -static -fno-stack-protector -O2 -o probe probe.c
 * Usage: probe <case> [workdir]
 * Prints one line: RESULT name=<case> rc=<int> errno=<int> [extra...]
 * If the process is killed by a signal (e.g. SIGSYS=31), the runner records
 * that instead; if the syscall is filtered with RET_ERRNO the probe survives
 * and reports rc=-1 errno=<n>.
 */
#include <stdint.h>
#include <stddef.h>

#if defined(__x86_64__)
#define NR_openat2 437
#define NR_fchmodat2 452
#define NR_clone3 435
#define NR_close_range 436
#define NR_open_tree 428
#define NR_move_mount 429
#define NR_landlock_create_ruleset 444
#define NR_landlock_add_rule 445
#define NR_landlock_restrict_self 446
#define NR_epoll_pwait2 441
#define NR_io_uring_setup 425
#define NR_rseq 334
#define NR_futex_waitv 449
#define NR_statx 332
#define NR_memfd_create 319
#define NR_copy_file_range 326
#define NR_membarrier 324
#define NR_capget 125
#define NR_renameat2 316
#define NR_pidfd_open 434
#define NR_openat 257
#define NR_linkat 265
#define NR_symlinkat 266
#define NR_unlinkat 263
#define NR_close 3
#define NR_write 1
#define NR_exit_group 231
#define NR_getpid 39
#define NR_chdir 80
#define NR_bpf 321
#define NR_perf_event_open 298
#define NR_open_by_handle_at 304
#define NR_swapon 167
#define NR_newfstatat 262
#define NR_clock_gettime 228
#elif defined(__aarch64__)
#define NR_openat2 437
#define NR_fchmodat2 452
#define NR_clone3 435
#define NR_close_range 436
#define NR_open_tree 428
#define NR_move_mount 429
#define NR_landlock_create_ruleset 444
#define NR_landlock_add_rule 445
#define NR_landlock_restrict_self 446
#define NR_epoll_pwait2 441
#define NR_io_uring_setup 425
#define NR_rseq 293
#define NR_futex_waitv 449
#define NR_statx 291
#define NR_memfd_create 279
#define NR_copy_file_range 285
#define NR_membarrier 283
#define NR_capget 126
#define NR_renameat2 276
#define NR_pidfd_open 434
#define NR_openat 56
#define NR_linkat 37
#define NR_symlinkat 36
#define NR_unlinkat 35
#define NR_close 57
#define NR_write 64
#define NR_exit_group 94
#define NR_getpid 172
#define NR_chdir 49
#define NR_bpf 280
#define NR_perf_event_open 241
#define NR_open_by_handle_at 264
#define NR_swapon 224
#define NR_newfstatat 79
#define NR_clock_gettime 113
#else
#error "probe.c supports x86_64 and aarch64"
#endif

static long sys6(long nr, long a1, long a2, long a3, long a4, long a5, long a6) {
    long ret;
#if defined(__x86_64__)
    register long r10 __asm__("r10") = a4;
    register long r8 __asm__("r8") = a5;
    register long r9 __asm__("r9") = a6;
    __asm__ volatile("syscall"
                     : "=a"(ret)
                     : "a"(nr), "D"(a1), "S"(a2), "d"(a3), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
#elif defined(__aarch64__)
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0") = a1;
    register long x1 __asm__("x1") = a2;
    register long x2 __asm__("x2") = a3;
    register long x3 __asm__("x3") = a4;
    register long x4 __asm__("x4") = a5;
    register long x5 __asm__("x5") = a6;
    __asm__ volatile("svc #0"
                     : "+r"(x0)
                     : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5)
                     : "memory");
    ret = x0;
#endif
    return ret;
}

static long sys0(long nr) { return sys6(nr, 0, 0, 0, 0, 0, 0); }
static long sys1(long nr, long a1) { return sys6(nr, a1, 0, 0, 0, 0, 0); }
static long sys2(long nr, long a1, long a2) { return sys6(nr, a1, a2, 0, 0, 0, 0); }
static long sys3(long nr, long a1, long a2, long a3) { return sys6(nr, a1, a2, a3, 0, 0, 0); }
static long sys4(long nr, long a1, long a2, long a3, long a4) { return sys6(nr, a1, a2, a3, a4, 0, 0); }
static long sys5(long nr, long a1, long a2, long a3, long a4, long a5) { return sys6(nr, a1, a2, a3, a4, a5, 0); }

static size_t slen(const char *s) {
    size_t n = 0;
    while (s[n]) n++;
    return n;
}

static int seq(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static void out(const char *s) {
    (void)sys3(NR_write, 1, (long)s, (long)slen(s));
}

static void out_num(long v) {
    char buf[32];
    int i = 0;
    if (v < 0) { out("-"); v = -v; }
    if (v == 0) { out("0"); return; }
    while (v > 0 && i < (int)sizeof buf) { buf[i++] = (char)('0' + (v % 10)); v /= 10; }
    while (i > 0) {
        char c = buf[--i];
        (void)sys3(NR_write, 1, (long)&c, 1);
    }
}

static long long now_ns(void) {
    long long ts[2] = {0, 0};
    (void)sys2(NR_clock_gettime, 1 /*CLOCK_MONOTONIC*/, (long)ts);
    return ts[0] * 1000000000LL + ts[1];
}

static void report_bench(const char *name, long ops, long long elapsed_ns) {
    out("BENCH name=");
    out(name);
    out(" ops=");
    out_num(ops);
    out(" ns_per_op=");
    out_num((long)(elapsed_ns / (ops > 0 ? ops : 1)));
    out("\n");
}

static void report(const char *name, long raw, const char *extra) {
    out("RESULT name=");
    out(name);
    if (raw < 0 && raw > -4096) {
        out(" rc=-1 errno=");
        out_num(-raw);
    } else {
        out(" rc=");
        out_num(raw);
        out(" errno=0");
    }
    if (extra) { out(" "); out(extra); }
    out("\n");
}

static long xopen(const char *path, int flags, int mode) {
    return sys4(NR_openat, -100, (long)path, flags, mode);
}

/* Keep buffers globally allocated so freestanding code has no memset. */
static unsigned char zbuf[512];

static const char *copy_name(char *buf, const char *name) {
    size_t n = 0;
    while (name[n] && n < 255) { buf[n] = name[n]; n++; }
    buf[n] = '\0';
    return buf;
}

static void case_hardlink(void) {
    static char abuf[256], bbuf[256];
    const char *a = copy_name(abuf, "tr-probe-a");
    const char *b = copy_name(bbuf, "tr-probe-b");
    long fd = xopen(a, 1 | 0100 | 01000, 0600);
    if (fd < 0) { report("hardlink", fd, "stage=open"); return; }
    (void)sys3(NR_write, fd, (long)"x", 1);
    (void)sys1(NR_close, fd);
    long raw = sys5(NR_linkat, -100, (long)a, -100, (long)b, 0);
    (void)sys3(NR_unlinkat, -100, (long)b, 0);
    (void)sys3(NR_unlinkat, -100, (long)a, 0);
    report("hardlink", raw, NULL);
}

static void case_symlink(void) {
    long fd = xopen("tr-probe-target", 1 | 0100 | 01000, 0600);
    if (fd >= 0) { (void)sys1(NR_close, fd); }
    long raw = sys3(NR_symlinkat, (long)"tr-probe-target", -100, (long)"tr-probe-link");
    (void)sys3(NR_unlinkat, -100, (long)"tr-probe-link", 0);
    (void)sys3(NR_unlinkat, -100, (long)"tr-probe-target", 0);
    report("symlink", raw, NULL);
}

static void case_m11(int patched) {
    long fd = xopen("tr-probe-m11", 1 | 0100 | 01000, 0600);
    if (fd < 0) { report(patched ? "m11_rev2" : "m11_rev1", fd, "stage=open"); return; }
    (void)sys1(NR_close, fd);
    if (patched) {
        long raw = xopen("tr-probe-m11", 0, 0);
        if (raw >= 0) (void)sys1(NR_close, raw);
        (void)sys3(NR_unlinkat, -100, (long)"tr-probe-m11", 0);
        report("m11_rev2", raw, "fallback=portable");
        return;
    }
    /* Unpatched Nix 2.36 pattern: try openat2 expecting ENOSYS fallback. */
    unsigned char how[24];
    for (int i = 0; i < 24; i++) how[i] = 0;
    ((uint64_t *)how)[0] = 0;      /* O_RDONLY */
    ((uint64_t *)how)[1] = 0;      /* mode */
    ((uint64_t *)how)[2] = 0x08;   /* RESOLVE_BENEATH */
    long raw = sys4(NR_openat2, -100, (long)"tr-probe-m11", (long)how, 24);
    if (raw >= 0) {
        (void)sys1(NR_close, raw);
        report("m11_rev1", raw, "fallback=none");
    } else if (raw == -38 /* ENOSYS */) {
        long fb = xopen("tr-probe-m11", 0, 0);
        if (fb >= 0) (void)sys1(NR_close, fb);
        report("m11_rev1", fb, "fallback=enosys");
    } else {
        report("m11_rev1", raw, "fallback=error");
    }
    (void)sys3(NR_unlinkat, -100, (long)"tr-probe-m11", 0);
}

static void run_case(const char *name) {
    long r;
    if (seq(name, "openat2")) {
        unsigned char how[24];
        for (int i = 0; i < 24; i++) how[i] = 0;
        r = sys4(NR_openat2, -100, (long)"/nonexistent-m11-probe", (long)how, 24);
    } else if (seq(name, "fchmodat2")) {
        r = sys4(NR_fchmodat2, -100, (long)"/nonexistent-m11-probe", 0644, 0);
    } else if (seq(name, "clone3")) {
        r = sys2(NR_clone3, (long)zbuf, 0);
    } else if (seq(name, "close_range")) {
        r = sys3(NR_close_range, 3, 3, 0);
    } else if (seq(name, "open_tree")) {
        r = sys3(NR_open_tree, -100, (long)"/nonexistent-m11-probe", 0);
    } else if (seq(name, "move_mount")) {
        r = sys5(NR_move_mount, -100, (long)"/nonexistent-m11-probe",
                 -100, (long)"/nonexistent-m11-probe2", 0);
    } else if (seq(name, "landlock_create_ruleset")) {
        r = sys3(NR_landlock_create_ruleset, 0, 0, 1);
    } else if (seq(name, "landlock_add_rule")) {
        r = sys4(NR_landlock_add_rule, -1, 1, 0, 0);
    } else if (seq(name, "landlock_restrict_self")) {
        r = sys2(NR_landlock_restrict_self, -1, 0);
    } else if (seq(name, "epoll_pwait2")) {
        r = sys6(NR_epoll_pwait2, -1, (long)zbuf, 0, 0, 0, 0);
    } else if (seq(name, "io_uring_setup")) {
        r = sys2(NR_io_uring_setup, 1, (long)zbuf);
    } else if (seq(name, "rseq")) {
        r = sys4(NR_rseq, 0, 0, 0, 0);
    } else if (seq(name, "futex_waitv")) {
        r = sys5(NR_futex_waitv, 0, 0, 0, 0, 0);
    } else if (seq(name, "statx")) {
        r = sys5(NR_statx, -100, (long)"/", 0, 0x7ff, (long)zbuf);
    } else if (seq(name, "memfd_create")) {
        r = sys2(NR_memfd_create, (long)"m11-probe", 0);
        if (r >= 0) (void)sys1(NR_close, r);
    } else if (seq(name, "copy_file_range")) {
        r = sys6(NR_copy_file_range, -1, 0, -1, 0, 0, 0);
    } else if (seq(name, "membarrier")) {
        r = sys2(NR_membarrier, 0, 0);
    } else if (seq(name, "capget")) {
        r = sys2(NR_capget, (long)zbuf, (long)(zbuf + 64));
    } else if (seq(name, "renameat2")) {
        r = sys5(NR_renameat2, -100, (long)"/nonexistent-m11-probe",
                 -100, (long)"/nonexistent-m11-probe2", 0);
    } else if (seq(name, "pidfd_open")) {
        long pid = sys0(NR_getpid);
        r = sys2(NR_pidfd_open, pid, 0);
        if (r >= 0) (void)sys1(NR_close, r);
    } else if (seq(name, "bench_stat")) {
        const long ops = 20000;
        for (long i = 0; i < 200; i++)
            (void)sys4(NR_newfstatat, -100, (long)".", (long)zbuf, 0);
        long long t0 = now_ns();
        for (long i = 0; i < ops; i++)
            (void)sys4(NR_newfstatat, -100, (long)".", (long)zbuf, 0);
        long long t1 = now_ns();
        report_bench("stat", ops, t1 - t0);
        return;
    } else if (seq(name, "bench_open")) {
        const long ops = 5000;
        for (long i = 0; i < 100; i++) {
            long fd = sys4(NR_openat, -100, (long)".", 0x20000 /*O_DIRECTORY*/ | 0x80000 /*O_CLOEXEC*/, 0);
            if (fd >= 0) (void)sys1(NR_close, fd);
        }
        long long t0 = now_ns();
        for (long i = 0; i < ops; i++) {
            long fd = sys4(NR_openat, -100, (long)".", 0x20000 | 0x80000, 0);
            if (fd >= 0) (void)sys1(NR_close, fd);
        }
        long long t1 = now_ns();
        report_bench("open+close", ops, t1 - t0);
        return;
    } else if (seq(name, "bench_getpid")) {
        const long ops = 50000;
        for (long i = 0; i < 500; i++) (void)sys0(NR_getpid);
        long long t0 = now_ns();
        for (long i = 0; i < ops; i++) (void)sys0(NR_getpid);
        long long t1 = now_ns();
        report_bench("getpid", ops, t1 - t0);
        return;
    } else if (seq(name, "bpf")) {
        r = sys3(NR_bpf, 0, (long)zbuf, 0);
    } else if (seq(name, "perf_event_open")) {
        r = sys5(NR_perf_event_open, (long)zbuf, 0, -1, -1, 0);
    } else if (seq(name, "open_by_handle_at")) {
        r = sys3(NR_open_by_handle_at, -1, (long)zbuf, 0);
    } else if (seq(name, "swapon")) {
        r = sys2(NR_swapon, 0, 0);
    } else if (seq(name, "hardlink")) {
        case_hardlink();
        return;
    } else if (seq(name, "symlink")) {
        case_symlink();
        return;
    } else if (seq(name, "m11_rev1")) {
        case_m11(0);
        return;
    } else if (seq(name, "m11_rev2")) {
        case_m11(1);
        return;
    } else {
        out("ERROR unknown case ");
        out(name);
        out("\n");
        sys1(NR_exit_group, 2);
    }
    report(name, r, NULL);
}

void c_start(long *sp) {
    long argc = sp[0];
    char **argv = (char **)(sp + 1);
    if (argc < 2) {
        out("usage: probe <case> [workdir]\n");
        sys1(NR_exit_group, 2);
    }
    if (argc >= 3 && argv[2][0] != '\0') {
        long cr = sys1(NR_chdir, (long)argv[2]);
        if (cr < 0) {
            report("chdir", cr, "workdir");
            sys1(NR_exit_group, 2);
        }
    }
    run_case(argv[1]);
    sys1(NR_exit_group, 0);
}

#if defined(__x86_64__)
__attribute__((naked, used)) void _start(void) {
    __asm__ volatile(
        "mov %rsp, %rdi\n"
        "and $-16, %rsp\n"
        "call c_start\n"
        "hlt\n");
}
#elif defined(__aarch64__)
/* GCC does not implement __attribute__((naked)) on AArch64; define the
 * entry point in a top-level asm block so the compiler never inserts a
 * prologue before reading the original stack pointer (argc/argv). */
__asm__(
    ".text\n"
    ".global _start\n"
    ".type _start, %function\n"
    "_start:\n"
    "  mov x0, sp\n"
    "  bl c_start\n"
    "  brk #0\n"
    ".size _start, .-_start\n");
#endif
