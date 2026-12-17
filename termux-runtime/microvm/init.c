/* microvm/init.c — minimal static init for the Termux Runtime microVM image
 * (x86_64 QEMU, independent Linux kernel, real SELinux enforcing).
 *
 * Boot model (no permissive window after policy load):
 *   - Kernel boots with `selinux=1 enforcing=1`; /init runs in the kernel
 *     domain while SELinux is uninitialized. It only mounts the block-backed
 *     ext4 rootfs/control/data images (no LSM mount options), mounts
 *     proc/sysfs/selinuxfs/devtmpfs, and loads the AOSP policy from /policy.
 *   - Loading the policy switches the kernel to enforcing immediately. The
 *     kernel-domain bootstrap relabels its own rootfs file to init_exec and
 *     execs it, triggering the policy's kernel->init transition. No
 *     setenforce(0) or post-load permission-checked setup happens in the
 *     bootstrap.
 *   - The init-domain process opens its console_device node, forks, and the
 *     child (still in the init domain, which the policy grants chroot and
 *     setuid/setgid) chroots into the read-only ext4 rootfs, drops to uid/gid
 *     10001, and execs /run/trvm-zygote-exec labeled zygote_exec. The policy
 *     transitions init->zygote on that exec.
 *   - The zygote child verifies its context and dyntransitions to
 *     u:r:untrusted_app_27:s0:c1,c256,c512,c768 (policy-allowed dyntransition).
 *     The guest command is forked and execs under that domain, with the
 *     selected TRBP seccomp profile installed immediately before execve.
 *   - Rootfs labels are per-inode security.selinux xattrs in the ext4 image
 *     (built by build-rootfs-image.py from AOSP TRCX/1 contexts); writable
 *     home/tmp are an ephemeral ext4 data image. There is no cross-domain pipe
 *     handshake and no user namespace in the guest.
 *
 * Modes via kernel cmdline `termux.mode=exec` (default smoke):
 *   exec:  control ext4 image /dev/vdb mounted at /home with precreated
 *          shell_data_file files; data ext4 image /dev/vdc bind-mounted over
 *          home/tmp/usr-tmp; arbitrary argv/env/cwd + stdin/stdout/stderr.
 *   smoke: tiny writable rootfs fixture verifies the enforcing domain chain
 *          (read app_data_file, hardlink denied EACCES, create file).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

#include "../src/termux-seccomp-load.h"

#define INIT_CONTEXT   "u:r:init:s0"
#define ZYGOTE_CONTEXT "u:r:zygote:s0"
#define APP_CONTEXT    "u:r:untrusted_app_27:s0:c1,c256,c512,c768"
#define INIT_EXEC_CONTEXT "u:object_r:init_exec:s0"
#define ZYGOTE_EXEC_CONTEXT "u:object_r:zygote_exec:s0"

#define REQUEST_PATH "/home/trvm-request"
#define STDIN_PATH   "/home/trvm-stdin"
#define STDOUT_PATH  "/home/trvm-stdout"
#define STDERR_PATH  "/home/trvm-stderr"
#define RESULT_PATH  "/home/trvm-result"

#define ROOTFS_DIR "/rootfs"
#define ZYGOTE_EXEC "/run/trvm-zygote-exec"
#define CONSOLE_HOST_PATH ROOTFS_DIR "/dev/console"

#define APP_UID 10001

/* Result bits encoded in the child exit status for smoke mode. */
#define RES_OK_FLAG 0x40
#define RES_READ_OK 0x01
#define RES_CREATE_OK 0x02
#define RES_LINK_EACCES 0x04
#define RES_CHAIN_OK 0x08
#define RES_ENFORCE_OK 0x10
#define RES_SUCCESS (RES_OK_FLAG | RES_READ_OK | RES_CREATE_OK | \
                     RES_LINK_EACCES | RES_CHAIN_OK | RES_ENFORCE_OK)

static int logfd = 1;

static void logmsg(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0) {
        if (n > (int)sizeof(buf)) n = (int)sizeof(buf);
        ssize_t ignored = write(logfd, buf, (size_t)n);
        (void)ignored;
    }
}

static int write_all_fd(int fd, const void *data, size_t len) {
    const char *p = data;
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static int write_file_str_nul(const char *path, const char *s, int nul) {
    int fd = open(path, O_WRONLY);
    if (fd < 0) return -1;
    int rc = write_all_fd(fd, s, strlen(s) + (nul ? 1 : 0));
    int saved = errno;
    close(fd);
    errno = saved;
    return rc;
}

static int read_file_str(const char *path, char *buf, size_t size) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    ssize_t n = read(fd, buf, size - 1);
    int saved = errno;
    close(fd);
    if (n < 0) { errno = saved; return -1; }
    buf[n] = '\0';
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\0')) buf[--n] = '\0';
    return 0;
}

static unsigned char *read_file_alloc(const char *path, size_t *outlen) {
    int fd = open(path, O_RDONLY);
    struct stat st;
    unsigned char *buf;
    size_t got = 0;
    if (fd < 0) return NULL;
    if (fstat(fd, &st) < 0 || st.st_size < 0 || st.st_size > 4 * 1024 * 1024) {
        close(fd);
        errno = EINVAL;
        return NULL;
    }
    *outlen = (size_t)st.st_size;
    buf = (unsigned char *)malloc(*outlen + 1);
    if (!buf) { close(fd); errno = ENOMEM; return NULL; }
    while (got < *outlen) {
        ssize_t n = read(fd, buf + got, *outlen - got);
        if (n <= 0) { int e = n < 0 ? errno : EIO; free(buf); close(fd); errno = e; return NULL; }
        got += (size_t)n;
    }
    buf[*outlen] = 0;
    close(fd);
    return buf;
}

static int label_file(const char *path, const char *ctx) {
    if (setxattr(path, "security.selinux", ctx, strlen(ctx) + 1, 0) < 0)
        return -1;
    return 0;
}

static int load_policy_file(const char *path) {
    int in = open(path, O_RDONLY);
    off_t size;
    char *buf;
    size_t got = 0;
    int out;
    ssize_t w;
    int saved;
    if (in < 0) return -1;
    size = lseek(in, 0, SEEK_END);
    if (size <= 0 || size > 8 * 1024 * 1024) { close(in); errno = EINVAL; return -1; }
    if (lseek(in, 0, SEEK_SET) < 0) { close(in); return -1; }
    buf = malloc((size_t)size);
    if (!buf) { close(in); errno = ENOMEM; return -1; }
    while (got < (size_t)size) {
        ssize_t n = read(in, buf + got, (size_t)size - got);
        if (n <= 0) { int e = n < 0 ? errno : EIO; free(buf); close(in); errno = e; return -1; }
        got += (size_t)n;
    }
    close(in);
    /* selinuxfs/load parses the policy in a single write; chunked writes are
     * interpreted as separate/truncated policies ("ebitmap: truncated map"). */
    out = open("/selinux/load", O_WRONLY);
    if (out < 0) { int e = errno; free(buf); errno = e; return -1; }
    w = write(out, buf, (size_t)size);
    saved = errno;
    free(buf);
    close(out);
    if (w != (ssize_t)size) {
        if (w >= 0) saved = EIO;
        errno = saved;
        return -1;
    }
    return 0;
}

static void get_context(char *buf, size_t n) {
    if (read_file_str("/proc/self/attr/current", buf, n) < 0)
        snprintf(buf, n, "<error:%d>", errno);
}

static int read_enforce(char *buf, size_t n) {
    if (read_file_str("/selinux/enforce", buf, n) != 0) {
        snprintf(buf, n, "error");
        return -1;
    }
    return 0;
}

static void die_msg(const char *what) {
    /* May be called while SELinux is uninitialized (bootstrap) or after
     * policy load; keep the process alive for the runner timeout/kill. */
    dprintf(2, "MICROVM_ERROR stage=init what=%s errno=%d\n", what, errno);
    for (;;) pause();
}

static int cmdline_has(const char *needle) {
    char buf[2048];
    if (read_file_str("/proc/cmdline", buf, sizeof(buf)) < 0)
        return 0;
    return strstr(buf, needle) != NULL;
}

static void cmdline_value(const char *key, char *out, size_t n) {
    char buf[2048];
    char *p, *end;
    size_t len, i;
    if (n) out[0] = '\0';
    if (read_file_str("/proc/cmdline", buf, sizeof(buf)) < 0)
        return;
    p = strstr(buf, key);
    if (!p)
        return;
    p += strlen(key);
    end = p;
    while (*end && *end != ' ' && *end != '\n' && *end != '\r') end++;
    len = (size_t)(end - p);
    if (len >= n) len = n - 1;
    for (i = 0; i < len; i++) {
        char c = p[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_')) {
            len = i;
            break;
        }
    }
    if (len > 0) {
        memcpy(out, p, len);
        out[len] = '\0';
    }
}

/* ------------------------------------------------------------------ */
/* Exec mode result/request helpers                                    */
/* ------------------------------------------------------------------ */

static uint32_t rd32le(const unsigned char *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

struct request {
    int argc;
    char **argv;
    int envc;
    char **envp;
    char *cwd;
};

static void request_free(struct request *r) {
    int i;
    if (r->argv) {
        for (i = 0; i < r->argc; i++) free(r->argv[i]);
        free(r->argv);
    }
    if (r->envp) {
        for (i = 0; i < r->envc; i++) free(r->envp[i]);
        free(r->envp);
    }
    free(r->cwd);
    memset(r, 0, sizeof(*r));
}

static int parse_request(const unsigned char *buf, size_t len, struct request *r) {
    size_t off = 8;
    uint32_t argc, envc, i;
    memset(r, 0, sizeof(*r));
    if (len < 16 || memcmp(buf, "TRREQ1\0\0", 8) != 0) { errno = EINVAL; return -1; }
    argc = rd32le(buf + 8);
    envc = rd32le(buf + 12);
    off = 16;
    if (argc == 0 || argc > 4096 || envc > 4096) { errno = EINVAL; return -1; }
    r->argv = (char **)calloc((size_t)argc + 1, sizeof(char *));
    r->envp = (char **)calloc((size_t)envc + 1, sizeof(char *));
    if (!r->argv || !r->envp) goto oom;
    r->argc = (int)argc;
    r->envc = (int)envc;
    for (i = 0; i < argc; i++) {
        uint32_t slen;
        if (off + 4 > len) { errno = EINVAL; goto fail; }
        slen = rd32le(buf + off); off += 4;
        if (slen == 0 || off + slen > len) { errno = EINVAL; goto fail; }
        r->argv[i] = (char *)malloc(slen + 1);
        if (!r->argv[i]) goto oom;
        memcpy(r->argv[i], buf + off, slen);
        r->argv[i][slen] = '\0';
        off += slen;
    }
    for (i = 0; i < envc; i++) {
        uint32_t slen;
        if (off + 4 > len) { errno = EINVAL; goto fail; }
        slen = rd32le(buf + off); off += 4;
        if (off + slen > len) { errno = EINVAL; goto fail; }
        r->envp[i] = (char *)malloc(slen + 1);
        if (!r->envp[i]) goto oom;
        memcpy(r->envp[i], buf + off, slen);
        r->envp[i][slen] = '\0';
        off += slen;
    }
    {
        uint32_t clen;
        if (off + 4 > len) { errno = EINVAL; goto fail; }
        clen = rd32le(buf + off); off += 4;
        if (off + clen > len) { errno = EINVAL; goto fail; }
        r->cwd = (char *)malloc(clen + 1);
        if (!r->cwd) goto oom;
        memcpy(r->cwd, buf + off, clen);
        r->cwd[clen] = '\0';
        off += clen;
    }
    if (off != len) { errno = EINVAL; goto fail; }
    return 0;
oom:
    errno = ENOMEM;
fail:
    request_free(r);
    return -1;
}

static void write_result(int exit_code, int sig, const char *ctx, int err) {
    char buf[1024];
    int n = snprintf(buf, sizeof(buf),
                     "exit=%d\nsignal=%d\nerrno=%d\ncontext=%s\ndone=1\n",
                     exit_code, sig, err, ctx ? ctx : "");
    if (n < 0) return;
    if ((size_t)n >= sizeof(buf)) n = (int)sizeof(buf) - 1;
    int fd = open(RESULT_PATH, O_WRONLY);
    if (fd >= 0) {
        (void)write_all_fd(fd, buf, (size_t)n);
        close(fd);
    }
}

/* Resolve argv[0] with the request's PATH before the seccomp filter is
 * installed. Falls back to argv[0] itself (execve will report ENOENT). */
static void resolve_exec_path(char **argv, char **envp, char *out, size_t outlen) {
    const char *path = NULL;
    int i;
    if (strchr(argv[0], '/') || !outlen) {
        if (outlen) snprintf(out, outlen, "%s", argv[0]);
        return;
    }
    for (i = 0; envp && envp[i]; i++) {
        if (strncmp(envp[i], "PATH=", 5) == 0) { path = envp[i] + 5; break; }
    }
    if (path) {
        const char *p = path;
        while (*p) {
            const char *end = strchr(p, ':');
            size_t dlen = end ? (size_t)(end - p) : strlen(p);
            char cand[4096];
            if (dlen == 0) {
                snprintf(cand, sizeof(cand), "./%s", argv[0]);
            } else if (dlen + 1 + strlen(argv[0]) + 1 < sizeof(cand)) {
                memcpy(cand, p, dlen);
                cand[dlen] = '/';
                strcpy(cand + dlen + 1, argv[0]);
            } else {
                cand[0] = '\0';
            }
            if (cand[0] && access(cand, X_OK) == 0) {
                snprintf(out, outlen, "%s", cand);
                return;
            }
            if (!end) break;
            p = end + 1;
        }
    }
    snprintf(out, outlen, "%s", argv[0]);
}

/* ------------------------------------------------------------------ */
/* Smoke-stage child (runs in the zygote then untrusted_app domain)     */
/* ------------------------------------------------------------------ */

static void stage3_smoke(void) {
    char ctx[256];
    int code;

    (void)prctl(PR_SET_DUMPABLE, 1, 0, 0, 0);
    get_context(ctx, sizeof(ctx));
    if (strncmp(ctx, "u:r:zygote:", 11) != 0)
        _exit(2);
    if (write_file_str_nul("/proc/self/attr/current", APP_CONTEXT, 1) < 0)
        _exit(3);
    get_context(ctx, sizeof(ctx));
    if (strncmp(ctx, "u:r:untrusted_app_27:", strlen("u:r:untrusted_app_27:")) != 0)
        _exit(4);

    code = RES_OK_FLAG | RES_CHAIN_OK | RES_ENFORCE_OK;
    {
        int fd = open("/tmp/app/file", O_RDONLY);
        char byte = 0;
        if (fd >= 0) {
            if (read(fd, &byte, 1) == 1 && byte == 'X') code |= RES_READ_OK;
            close(fd);
        }
    }
    {
        int link_ret = link("/tmp/app/file", "/tmp/app/link");
        if (link_ret < 0 && errno == EACCES) code |= RES_LINK_EACCES;
    }
    {
        int cfd = open("/tmp/app/new", O_WRONLY | O_CREAT, 0600);
        if (cfd >= 0) { code |= RES_CREATE_OK; close(cfd); }
    }
    _exit(code);
}

/* ------------------------------------------------------------------ */
/* Exec-stage child (runs in the zygote then untrusted_app domain)     */
/* ------------------------------------------------------------------ */

static void stage3_exec(const char *profile_id) {
    char ctx[256];
    struct request req;
    struct tr_seccomp_profile profile;
    int profile_active = 0;
    unsigned char *reqbuf = NULL;
    size_t reqlen = 0;
    int status = 0;
    pid_t pid;
    int saved_errno;

    ctx[0] = '\0';
    memset(&profile, 0, sizeof(profile));
    (void)prctl(PR_SET_DUMPABLE, 1, 0, 0, 0);
    get_context(ctx, sizeof(ctx));
    if (strncmp(ctx, "u:r:zygote:", 11) != 0) {
        write_result(127, 0, ctx, EACCES);
        _exit(2);
    }
    if (write_file_str_nul("/proc/self/attr/current", APP_CONTEXT, 1) < 0) {
        saved_errno = errno;
        write_result(127, 0, ctx, saved_errno);
        _exit(3);
    }
    get_context(ctx, sizeof(ctx));
    if (strncmp(ctx, "u:r:untrusted_app_27:", strlen("u:r:untrusted_app_27:")) != 0) {
        write_result(127, 0, ctx, EACCES);
        _exit(4);
    }

    if (profile_id && profile_id[0] && strcmp(profile_id, "off") != 0) {
        char ppath[512];
        int rc;
        rc = snprintf(ppath, sizeof(ppath), "/seccomp/%s.bpf", profile_id);
        if (rc < 0 || (size_t)rc >= sizeof(ppath)) {
            write_result(127, 0, ctx, ENAMETOOLONG);
            _exit(5);
        }
        rc = tr_seccomp_read_profile(ppath, &profile);
        if (rc != 0) {
            write_result(127, 0, ctx, rc < 0 ? -rc : EINVAL);
            _exit(5);
        }
        profile_active = 1;
    }

    reqbuf = read_file_alloc(REQUEST_PATH, &reqlen);
    if (!reqbuf || parse_request(reqbuf, reqlen, &req) != 0) {
        saved_errno = errno;
        free(reqbuf);
        if (profile_active) tr_seccomp_free_profile(&profile);
        write_result(127, 0, ctx, saved_errno);
        _exit(6);
    }
    free(reqbuf);

    {
        int fd;
        fd = open(STDIN_PATH, O_RDONLY);
        if (fd < 0 || dup2(fd, 0) < 0) {
            saved_errno = errno;
            request_free(&req);
            if (profile_active) tr_seccomp_free_profile(&profile);
            write_result(127, 0, ctx, saved_errno);
            _exit(7);
        }
        if (fd > 2) close(fd);
        fd = open(STDOUT_PATH, O_WRONLY);
        if (fd < 0 || dup2(fd, 1) < 0) {
            saved_errno = errno;
            request_free(&req);
            if (profile_active) tr_seccomp_free_profile(&profile);
            write_result(127, 0, ctx, saved_errno);
            _exit(7);
        }
        if (fd > 2) close(fd);
        fd = open(STDERR_PATH, O_WRONLY);
        if (fd < 0 || dup2(fd, 2) < 0) {
            saved_errno = errno;
            request_free(&req);
            if (profile_active) tr_seccomp_free_profile(&profile);
            write_result(127, 0, ctx, saved_errno);
            _exit(7);
        }
        if (fd > 2) close(fd);
    }

    pid = fork();
    if (pid < 0) {
        saved_errno = errno;
        request_free(&req);
        if (profile_active) tr_seccomp_free_profile(&profile);
        write_result(127, 0, ctx, saved_errno);
        _exit(8);
    }
    if (pid == 0) {
        char resolved[4096];
        if (req.cwd && req.cwd[0]) {
            if (chdir(req.cwd) != 0) {
                dprintf(2, "microvm-init: chdir '%s': %s\n", req.cwd, strerror(errno));
                _exit(126);
            }
        }
        resolve_exec_path(req.argv, req.envp, resolved, sizeof(resolved));
        if (profile_active) {
            int rc = tr_seccomp_install(&profile);
            if (rc != 0) {
                dprintf(2, "microvm-init: seccomp install failed: %s\n", strerror(-rc));
                _exit(126);
            }
        }
        execve(resolved, req.argv, req.envp);
        dprintf(2, "microvm-init: exec '%s': %s\n", resolved, strerror(errno));
        _exit(errno == ENOENT ? 127 : 126);
    }
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) { status = 0; break; }
    }
    {
        int exit_code = -1;
        int sig = 0;
        if (WIFEXITED(status)) exit_code = WEXITSTATUS(status);
        else if (WIFSIGNALED(status)) { sig = WTERMSIG(status); exit_code = -1; }
        write_result(exit_code, sig, ctx, 0);
    }
    request_free(&req);
    if (profile_active) tr_seccomp_free_profile(&profile);
    _exit(0);
}

/* ------------------------------------------------------------------ */
/* Init-domain parent and bootstrap                                    */
/* ------------------------------------------------------------------ */

static int mount_retry(const char *src, const char *tgt, const char *fst,
                       unsigned long flags, const void *data) {
    int i;
    for (i = 0; i < 100; i++) {
        if (mount(src, tgt, fst, flags, data) == 0)
            return 0;
        if (errno != ENODEV && errno != ENOENT && errno != EAGAIN && errno != EBUSY)
            return -1;
        usleep(20000);
    }
    return -1;
}

static void mount_or_die(const char *src, const char *tgt, const char *fst,
                         unsigned long flags, const void *data, const char *what) {
    if (mount_retry(src, tgt, fst, flags, data) < 0)
        die_msg(what);
}

/* Identify ext4 images by their volume label instead of relying on the
 * virtio-mmio / PCI probe order, which differs between x86_64 and aarch64. */
static int read_ext4_label(const char *dev, char *out, size_t outlen) {
    unsigned char sb[2048];
    int fd = open(dev, O_RDONLY | O_CLOEXEC);
    ssize_t n;
    size_t i;
    if (fd < 0) return -1;
    n = pread(fd, sb, sizeof(sb), 0);
    close(fd);
    if (n != (ssize_t)sizeof(sb)) return -1;
    /* ext4 superblock at byte 1024: s_magic 0xEF53 at +56, s_volume_name at +120. */
    if (sb[1024 + 56] != 0x53 || sb[1024 + 57] != 0xEF) return -1;
    if (out && outlen) {
        for (i = 0; i < 16 && i + 1 < outlen; i++) {
            char c = (char)sb[1024 + 120 + i];
            if (c == '\0') break;
            out[i] = c;
        }
        out[i] = '\0';
    }
    return 0;
}

static void mount_image_by_label(const char *label, const char *target,
                                 unsigned long flags, const char *what) {
    char path[64], found[32];
    int attempt;
    char letter;
    for (attempt = 0; attempt < 100; attempt++) {
        for (letter = 'a'; letter <= 'z'; letter++) {
            snprintf(path, sizeof(path), "/dev/vd%c", letter);
            if (read_ext4_label(path, found, sizeof(found)) == 0 &&
                strcmp(found, label) == 0) {
                if (mount(path, target, "ext4", flags, NULL) == 0)
                    return;
                die_msg(what);
            }
        }
        usleep(20000);
    }
    errno = ENOENT;
    die_msg(what);
}

static void stage2_parent(int exec_mode, const char *profile_id) {
    char ctx[256];
    char enf[32] = {0};
    pid_t pid;
    int status = 0;
    pid_t waited;
    int console_fd;

    console_fd = open(CONSOLE_HOST_PATH, O_RDWR);
    if (console_fd < 0)
        for (;;) pause();
    dup2(console_fd, 0);
    dup2(console_fd, 1);
    dup2(console_fd, 2);
    if (console_fd > 2) close(console_fd);
    logfd = 1;

    get_context(ctx, sizeof(ctx));
    logmsg("MICROVM_STAGE2 context=%s\n", ctx);
    if (read_enforce(enf, sizeof(enf)) == 0)
        logmsg("MICROVM_ENFORCE_BOOT value=%s\n", enf);

    pid = fork();
    if (pid < 0) die_msg("fork");
    if (pid == 0) {
        if (chroot(ROOTFS_DIR) != 0 || chdir("/") != 0)
            _exit(20);
        if (setresgid(APP_UID, APP_UID, APP_UID) != 0 ||
            setresuid(APP_UID, APP_UID, APP_UID) != 0)
            _exit(21);
        (void)prctl(PR_SET_DUMPABLE, 1, 0, 0, 0);
        if (exec_mode)
            execl(ZYGOTE_EXEC, "zygote_exec", "--stage3-exec",
                  (profile_id && profile_id[0]) ? profile_id : "off",
                  (char *)NULL);
        else
            execl(ZYGOTE_EXEC, "zygote_exec", "--stage3", (char *)NULL);
        _exit(22);
    }
    do {
        waited = waitpid(pid, &status, 0);
    } while (waited < 0 && errno == EINTR);
    sync(); /* flush control/result writes before the runner sees done */
    if (read_enforce(enf, sizeof(enf)) < 0)
        snprintf(enf, sizeof(enf), "error");
    logmsg("MICROVM_ENFORCE value=%s\n", enf);
    {
        int exit_code = (waited == pid && WIFEXITED(status)) ? WEXITSTATUS(status) : -1;
        if (exec_mode) {
            logmsg("MICROVM_COMMAND_DONE child_exit=%d enforce=%s\n", exit_code, enf);
        } else {
            int ok = (exit_code == RES_SUCCESS && strcmp(enf, "1") == 0) ? 1 : 0;
            if (exit_code >= 0 && (exit_code & RES_CHAIN_OK))
                logmsg("MICROVM_APP_CONTEXT context=%s\n", APP_CONTEXT);
            logmsg("MICROVM_RESULT child_exit=%d expected=%d enforce=%s ok=%d\n",
                   exit_code, RES_SUCCESS, enf, ok);
        }
    }
    for (;;) pause();
}

static void stage1_bootstrap(void) {
    char profile[64];
    int exec_mode;

    /* Pre-policy mounts (no SELinux LSM options; SELinux not initialized).
     * These are the only operations performed while policy is not loaded. */
    mkdir("/proc", 0755);
    mkdir("/sys", 0755);
    mkdir("/selinux", 0755);
    mkdir("/dev", 0755);
    mkdir("/rootfs", 0755);
    mount_or_die("proc", "/proc", "proc", 0, NULL, "mount_proc");
    mount_or_die("sysfs", "/sys", "sysfs", 0, NULL, "mount_sys");
    mount_or_die("selinuxfs", "/selinux", "selinuxfs", 0, NULL, "mount_selinuxfs");
    mount_or_die("devtmpfs", "/dev", "devtmpfs", 0, "mode=0755", "mount_devtmpfs");

    profile[0] = '\0';
    exec_mode = cmdline_has("termux.mode=exec");
    cmdline_value("termux.seccomp=", profile, sizeof(profile));
    if (!profile[0])
        snprintf(profile, sizeof(profile), "off");

    mount_image_by_label("trvm-rootfs", ROOTFS_DIR,
                         exec_mode ? MS_RDONLY : 0, "mount_rootfs_ext4");
    mount_or_die("proc", ROOTFS_DIR "/proc", "proc", 0, NULL, "mount_rootfs_proc");

    if (exec_mode) {
        mount_image_by_label("trvm-ctl", ROOTFS_DIR "/home",
                             MS_SYNCHRONOUS, "mount_ctl_ext4");
        mount_image_by_label("trvm-data", ROOTFS_DIR "/.microvm-data", 0,
                             "mount_data_ext4");
        if (mount(ROOTFS_DIR "/.microvm-data/home",
                  ROOTFS_DIR "/data/com.termux/files/home", NULL, MS_BIND, NULL) < 0)
            die_msg("bind_home");
        if (mount(ROOTFS_DIR "/.microvm-data/tmp", ROOTFS_DIR "/tmp", NULL, MS_BIND, NULL) < 0)
            die_msg("bind_tmp");
        if (mount(ROOTFS_DIR "/.microvm-data/usr_tmp",
                  ROOTFS_DIR "/data/com.termux/files/usr/tmp", NULL, MS_BIND, NULL) < 0)
            die_msg("bind_usr_tmp");
    }

    /* The runner boots with selinux=1 enforcing=1; loading the policy flips
     * the kernel to enforcing immediately. From here on every permission
     * check uses the loaded AOSP policy. */
    if (load_policy_file("/policy") < 0)
        die_msg("policy_load");

    /* kernel.te allows relabeling the rootfs /init file to init_exec, which
     * triggers domain_auto_trans(kernel, init_exec, init) on the exec. */
    if (label_file("/init", INIT_EXEC_CONTEXT) < 0)
        die_msg("label_init_exec");
    execl("/init", "init", "--stage2", exec_mode ? "exec" : "smoke",
          profile, (char *)NULL);
    /* exec failed: keep init alive for the runner timeout */
    for (;;) pause();
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "--stage2") == 0) {
        int exec_mode = (argc > 2 && strcmp(argv[2], "exec") == 0);
        const char *profile = (argc > 3) ? argv[3] : "off";
        stage2_parent(exec_mode, profile);
        return 0;
    }
    if (argc > 1 && strcmp(argv[1], "--stage3") == 0) {
        stage3_smoke();
        return 0;
    }
    if (argc > 1 && strcmp(argv[1], "--stage3-exec") == 0) {
        stage3_exec(argc > 2 ? argv[2] : "off");
        return 0;
    }
    stage1_bootstrap();
    return 0;
}
