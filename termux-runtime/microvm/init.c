/* microvm/init.c — minimal static init for the Termux Runtime microVM image
 * (x86_64 QEMU, independent Linux kernel, real SELinux enforcing).
 *
 * Two modes selected by kernel cmdline `termux.mode=exec`:
 *
 * 1. Smoke mode (default): existing minimal verification image.
 * 2. Exec mode: mounts the host Termux rootfs via virtio-9p and a private
 *    control directory, switches through kernel -> init -> zygote ->
 *    untrusted_app_27, enables SELinux enforcing, then runs one arbitrary
 *    command with argv/env/cwd/stdin/stdout/stderr and reports exit status
 *    through the control directory (shell_data_file, shared with the init
 *    domain for verifying enforcing state).
 *
 * Boot flow (bootstrap is permissive only while loading/labeling setup):
 *   1. kernel domain, permissive: mount proc/sys/tmpfs/selinuxfs, load the
 *      AOSP policy pack, label init_exec/zygote_exec/app_data_file on tmpfs.
 *   2. exec /init_exec --stage2 with context u:r:init:s0 -> init domain.
 *   3. init mounts shares/devices/tmpfs/selinuxfs inside the chroot, forks;
 *      child drops to app uid 10001 and execs zygote_exec -> zygote domain.
 *   4. zygote dyntransitions (setcon) to u:r:untrusted_app_27:s0:c1,c256,c512,c768,
 *      writes enforcing=1, and executes the command.
 *   5. parent init waits, reads selinuxfs/enforce and logs MICROVM_ENFORCE.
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

#define INIT_CONTEXT   "u:r:init:s0"
#define ZYGOTE_CONTEXT "u:r:zygote:s0"
#define APP_CONTEXT    "u:r:untrusted_app_27:s0:c1,c256,c512,c768"
#define APP_DATA_CONTEXT "u:object_r:app_data_file:s0:c1,c256,c512,c768"
#define INIT_EXEC_CONTEXT   "u:object_r:init_exec:s0"
#define ZYGOTE_EXEC_CONTEXT "u:object_r:zygote_exec:s0"

#define REQUEST_PATH "/home/trvm-request"
#define STDIN_PATH   "/home/trvm-stdin"
#define STDOUT_PATH  "/home/trvm-stdout"
#define STDERR_PATH  "/home/trvm-stderr"
#define RESULT_PATH  "/home/trvm-result"

#define ROOTFS_DIR "/rootfs"
#define CTL_MOUNT_OPTS "trans=virtio,version=9p2000.L,access=any,msize=262144,fscontext=\"u:object_r:rootfs:s0\",context=\"u:object_r:shell_data_file:s0\""
#define ROOTFS_MOUNT_OPTS "trans=virtio,version=9p2000.L,access=any,msize=262144,ro,fscontext=\"u:object_r:rootfs:s0\",context=\"u:object_r:app_data_file:s0:c1,c256,c512,c768\""
#define TMPFS_OPTS "mode=1777,fscontext=\"u:object_r:tmpfs:s0\",context=\"u:object_r:app_data_file:s0:c1,c256,c512,c768\""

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

static int write_file(const char *path, const void *data, size_t len) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return -1;
    int rc = write_all_fd(fd, data, len);
    int saved = errno;
    close(fd);
    errno = saved;
    return rc;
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

static int write_map_file(const char *path, const char *content) {
    int fd = open(path, O_WRONLY);
    if (fd < 0) return -1;
    int rc = write_all_fd(fd, content, strlen(content));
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

static int copy_self(const char *src, const char *dst) {
    int in = open(src, O_RDONLY);
    if (in < 0) return -1;
    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    if (out < 0) { int e = errno; close(in); errno = e; return -1; }
    char buf[8192];
    int rc = 0;
    for (;;) {
        ssize_t n = read(in, buf, sizeof(buf));
        if (n == 0) break;
        if (n < 0) { if (errno == EINTR) continue; rc = -1; break; }
        if (write_all_fd(out, buf, (size_t)n) < 0) { rc = -1; break; }
    }
    int saved = errno;
    close(in); close(out);
    if (rc == 0) chmod(dst, 0755);
    errno = saved;
    return rc;
}

static int label_file(const char *path, const char *ctx) {
    /* SELinux setxattr accepts the context string; include the trailing NUL
     * as libselinux does. */
    if (setxattr(path, "security.selinux", ctx, strlen(ctx) + 1, 0) < 0)
        return -1;
    return 0;
}

static int load_policy_file(const char *path) {
    int in = open(path, O_RDONLY);
    if (in < 0) return -1;
    off_t size = lseek(in, 0, SEEK_END);
    if (size <= 0 || size > 8 * 1024 * 1024) { close(in); errno = EINVAL; return -1; }
    if (lseek(in, 0, SEEK_SET) < 0) { close(in); return -1; }
    char *buf = malloc((size_t)size);
    if (!buf) { close(in); errno = ENOMEM; return -1; }
    size_t got = 0;
    while (got < (size_t)size) {
        ssize_t n = read(in, buf + got, (size_t)size - got);
        if (n <= 0) { int e = n < 0 ? errno : EIO; free(buf); close(in); errno = e; return -1; }
        got += (size_t)n;
    }
    close(in);
    /* selinuxfs/load parses the policy in a single write; chunked writes are
     * interpreted as separate/truncated policies ("ebitmap: truncated map"). */
    int out = open("/selinux/load", O_WRONLY);
    if (out < 0) { int e = errno; free(buf); errno = e; return -1; }
    ssize_t w = write(out, buf, (size_t)size);
    int saved = errno;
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

static void die_msg(const char *what) {
    logmsg("MICROVM_ERROR stage=%s what=%s errno=%d\n", "init", what, errno);
    for (;;) pause();
}

static int cmdline_has(const char *needle) {
    char buf[2048];
    if (read_file_str("/proc/cmdline", buf, sizeof(buf)) < 0)
        return 0;
    return strstr(buf, needle) != NULL;
}

static unsigned long cmdline_ulong(const char *key, unsigned long dflt) {
    char buf[2048];
    char *p;
    if (read_file_str("/proc/cmdline", buf, sizeof(buf)) < 0)
        return dflt;
    p = strstr(buf, key);
    if (!p)
        return dflt;
    p += strlen(key);
    if (*p < '0' || *p > '9')
        return dflt;
    return strtoul(p, NULL, 10);
}

static int exec_mode_requested(void) {
    return cmdline_has("termux.mode=exec");
}

/* Result bits encoded in the child exit status for smoke mode. */
#define RES_OK_FLAG 0x40
#define RES_READ_OK 0x01
#define RES_CREATE_OK 0x02
#define RES_LINK_EACCES 0x04
#define RES_CHAIN_OK 0x08
#define RES_ENFORCE_OK 0x10
#define RES_SUCCESS (RES_OK_FLAG | RES_READ_OK | RES_CREATE_OK | \
                     RES_LINK_EACCES | RES_CHAIN_OK | RES_ENFORCE_OK)

/* ------------------------------------------------------------------ */
/* Exec mode helpers                                                   */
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

static void exec_with_env_path(char **argv, char **envp) {
    const char *path = NULL;
    int i;
    if (strchr(argv[0], '/')) {
        execve(argv[0], argv, envp);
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
                execve(cand, argv, envp);
                if (errno != ENOENT && errno != ENOTDIR)
                    return;
            }
            if (!end) break;
            p = end + 1;
        }
    }
    execve(argv[0], argv, envp);
}

static int wait_child_reading(pid_t pid, int fd) {
    char path[64];
    char buf[512];
    int i;
    snprintf(path, sizeof(path), "/proc/%d/syscall", (int)pid);
    for (i = 0; i < 5000; i++) {
        if (read_file_str(path, buf, sizeof(buf)) == 0) {
            long nr = -1;
            unsigned long arg0 = 0;
            /* /proc/<pid>/syscall prints args in hex (e.g. "0 0xb ..."). */
            if (sscanf(buf, "%ld %lx", &nr, &arg0) == 2 &&
                nr == (long)SYS_read && arg0 == (unsigned long)fd)
                return 0;
        }
        usleep(1000);
    }
    errno = ETIMEDOUT;
    return -1;
}

static void stage3_exec(const char *host_uid_arg, const char *host_gid_arg) {
    char ctx[256];
    char mapbuf[128];
    unsigned long host_uid, host_gid;
    char ack;
    struct request req;
    unsigned char *reqbuf = NULL;
    size_t reqlen = 0;
    int status = 0;
    pid_t pid;

    /* Match Android's zygote child: drop to the app UID in the zygote domain,
     * then dyntransition into the app domain. The 9p rootfs files are owned by
     * the host QEMU user, so map guest uid 10001 to that host uid through an
     * unprivileged user namespace: getuid() reports the Android app uid 10001
     * while DAC owner checks still match the rootfs files. Enforcing is enabled
     * by the init-domain parent after this child reports the verified context
     * (the app UID cannot write selinuxfs/enforce itself). Do not access /proc
     * before dropping uid: proc inode ownership is cached on first lookup. */
    ctx[0] = '\0';
    errno = 0;
    host_uid = strtoul(host_uid_arg ? host_uid_arg : "", NULL, 10);
    host_gid = strtoul(host_gid_arg ? host_gid_arg : "", NULL, 10);
    if (errno != 0 || host_uid == 0 || host_gid == 0 ||
        setresgid((gid_t)host_gid, (gid_t)host_gid, (gid_t)host_gid) != 0 ||
        setresuid((uid_t)host_uid, (uid_t)host_uid, (uid_t)host_uid) != 0) {
        logmsg("MICROVM_STAGE3_ERR step=setuid errno=%d host_uid=%lu host_gid=%lu\n", errno, host_uid, host_gid);
        write_result(127, 0, ctx, errno ? errno : EINVAL);
        _exit(3);
    }
    /* setresuid from root clears the dumpable flag, which makes procfs inode
     * ownership root instead of the mapped app/host uid and blocks uid_map
     * writes; restore it before touching proc. */
    if (prctl(PR_SET_DUMPABLE, 1, 0, 0, 0) != 0) {
        logmsg("MICROVM_STAGE3_ERR step=dumpable errno=%d\n", errno);
        write_result(127, 0, ctx, errno);
        _exit(3);
    }
    if (unshare(CLONE_NEWUSER) != 0) {
        logmsg("MICROVM_STAGE3_ERR step=unshare errno=%d\n", errno);
        write_result(127, 0, ctx, errno);
        _exit(3);
    }
    if (write_map_file("/proc/self/setgroups", "deny\n") != 0) {
        logmsg("MICROVM_STAGE3_ERR step=setgroups errno=%d\n", errno);
        write_result(127, 0, ctx, errno);
        _exit(3);
    }
    snprintf(mapbuf, sizeof(mapbuf), "10001 %lu 1\n", host_uid);
    if (write_map_file("/proc/self/uid_map", mapbuf) != 0) {
        logmsg("MICROVM_STAGE3_ERR step=uid_map errno=%d\n", errno);
        write_result(127, 0, ctx, errno);
        _exit(3);
    }
    snprintf(mapbuf, sizeof(mapbuf), "10001 %lu 1\n", host_gid);
    if (write_map_file("/proc/self/gid_map", mapbuf) != 0) {
        logmsg("MICROVM_STAGE3_ERR step=gid_map errno=%d\n", errno);
        write_result(127, 0, ctx, errno);
        _exit(3);
    }
    if (getuid() != 10001 || getgid() != 10001) {
        logmsg("MICROVM_STAGE3_ERR step=getuid uid=%d gid=%d\n", getuid(), getgid());
        write_result(127, 0, ctx, EINVAL);
        _exit(3);
    }
    /* User namespaces cannot be created after chroot (create_user_ns checks
     * current_chrooted()), so create the namespace first and chroot here. */
    if (chroot(ROOTFS_DIR) != 0 || chdir("/") != 0) {
        logmsg("MICROVM_STAGE3_ERR step=chroot errno=%d\n", errno);
        write_result(127, 0, ctx, errno);
        _exit(3);
    }
    get_context(ctx, sizeof(ctx));
    if (strncmp(ctx, "u:r:zygote:", 11) != 0) {
        logmsg("MICROVM_CHAIN_BAD initial_ctx=%s\n", ctx);
        write_result(127, 0, ctx, EACCES);
        _exit(2);
    }
    if (write_file_str_nul("/proc/self/attr/current", APP_CONTEXT, 1) < 0) {
        logmsg("MICROVM_STAGE3_ERR step=setcon errno=%d\n", errno);
        write_result(127, 0, ctx, errno);
        _exit(3);
    }
    get_context(ctx, sizeof(ctx));
    if (strncmp(ctx, "u:r:untrusted_app_27:", strlen("u:r:untrusted_app_27:")) != 0) {
        logmsg("MICROVM_STAGE3_ERR step=context ctx=%s\n", ctx);
        write_result(127, 0, ctx, EACCES);
        _exit(4);
    }
    logmsg("MICROVM_APP_CONTEXT context=%s\n", ctx);
    /* Signal the parent init-domain process that the app context is active,
     * then wait for it to switch the kernel to enforcing (fd 10 ready, fd 11
     * go; no CLOEXEC so they survive exec). The pipes are labeled with the
     * creating init domain (pipefs fs_use_task), so this read's SELinux
     * file_permission check must run while the kernel is still permissive:
     * the parent waits until we are already blocked in read() before enabling
     * enforcing (see stage2_exec_parent). */
    if (write_all_fd(10, "R", 1) != 0 || read(11, &ack, 1) != 1) {
        write_result(127, 0, ctx, errno);
        _exit(5);
    }
    close(10);
    close(11);

    reqbuf = read_file_alloc(REQUEST_PATH, &reqlen);
    if (!reqbuf || parse_request(reqbuf, reqlen, &req) != 0) {
        int e = errno;
        free(reqbuf);
        write_result(127, 0, ctx, e);
        _exit(6);
    }
    free(reqbuf);

    {
        int fd;
        fd = open(STDIN_PATH, O_RDONLY);
        if (fd < 0 || dup2(fd, 0) < 0) {
            int e = errno;
            request_free(&req);
            write_result(127, 0, ctx, e);
            _exit(7);
        }
        if (fd > 2) close(fd);
        fd = open(STDOUT_PATH, O_WRONLY);
        if (fd < 0 || dup2(fd, 1) < 0) {
            int e = errno;
            request_free(&req);
            write_result(127, 0, ctx, e);
            _exit(7);
        }
        if (fd > 2) close(fd);
        fd = open(STDERR_PATH, O_WRONLY);
        if (fd < 0 || dup2(fd, 2) < 0) {
            int e = errno;
            request_free(&req);
            write_result(127, 0, ctx, e);
            _exit(7);
        }
        if (fd > 2) close(fd);
    }

    pid = fork();
    if (pid < 0) {
        int e = errno;
        dprintf(2, "microvm-init: fork failed: %s\n", strerror(e));
        request_free(&req);
        write_result(127, 0, ctx, e);
        _exit(8);
    }
    if (pid == 0) {
        if (req.cwd && req.cwd[0]) {
            if (chdir(req.cwd) != 0) {
                dprintf(2, "microvm-init: chdir '%s': %s\n", req.cwd, strerror(errno));
                _exit(126);
            }
        }
        exec_with_env_path(req.argv, req.envp);
        dprintf(2, "microvm-init: exec '%s': %s\n", req.argv[0], strerror(errno));
        _exit(127);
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
    _exit(0);
}

static void mount_or_die(const char *src, const char *tgt, const char *fst,
                         unsigned long flags, const void *data, const char *what) {
    if (mount(src, tgt, fst, flags, data) < 0)
        die_msg(what);
}

static int ensure_dev_node(const char *path, mode_t mode, unsigned maj, unsigned min) {
    struct stat st;
    if (lstat(path, &st) == 0)
        return 0;
    if (mknod(path, S_IFCHR | mode, makedev(maj, min)) != 0)
        return -1;
    chmod(path, mode);
    return 0;
}

static void setup_exec_rootfs(void) {
    if (mkdir(ROOTFS_DIR, 0755) < 0 && errno != EEXIST) die_msg("mkdir_rootfs");
    mount_or_die("rootfs", ROOTFS_DIR, "9p", 0, ROOTFS_MOUNT_OPTS, "mount_rootfs_9p");
    /* Device nodes with real AOSP type labels (devtmpfs has no genfscon). */
    mount_or_die("devtmpfs", ROOTFS_DIR "/dev", "devtmpfs", 0, "mode=0755", "mount_devtmpfs");
    ensure_dev_node(ROOTFS_DIR "/dev/null", 0666, 1, 3);
    ensure_dev_node(ROOTFS_DIR "/dev/zero", 0666, 1, 5);
    ensure_dev_node(ROOTFS_DIR "/dev/random", 0666, 1, 8);
    ensure_dev_node(ROOTFS_DIR "/dev/urandom", 0666, 1, 9);
    ensure_dev_node(ROOTFS_DIR "/dev/tty", 0666, 5, 0);
    label_file(ROOTFS_DIR "/dev/null", "u:object_r:null_device:s0");
    label_file(ROOTFS_DIR "/dev/zero", "u:object_r:zero_device:s0");
    label_file(ROOTFS_DIR "/dev/random", "u:object_r:random_device:s0");
    label_file(ROOTFS_DIR "/dev/urandom", "u:object_r:random_device:s0");
    label_file(ROOTFS_DIR "/dev/tty", "u:object_r:null_device:s0");
    /* Writable app-data tmpfs over existing rootfs directories; the rootfs
     * itself stays read-only so no host path is mutated by the guest. */
    mount_or_die("tmpfs", ROOTFS_DIR "/tmp", "tmpfs", 0, TMPFS_OPTS, "mount_tmp");
    mount_or_die("tmpfs", ROOTFS_DIR "/data/data/com.termux/files/home", "tmpfs", 0,
                 TMPFS_OPTS, "mount_home");
    mount_or_die("tmpfs", ROOTFS_DIR "/data/data/com.termux/files/usr/tmp", "tmpfs", 0,
                 TMPFS_OPTS, "mount_usr_tmp");
    mount_or_die("proc", ROOTFS_DIR "/proc", "proc", 0, NULL, "mount_rootfs_proc");
    /* Control share: pre-created regular files exchanged with the host. */
    mount_or_die("ctl", ROOTFS_DIR "/home", "9p", 0, CTL_MOUNT_OPTS, "mount_ctl_9p");
}

static void stage2_exec_parent(void) {
    char ctx[256];
    char enf[16] = {0};
    pid_t pid;
    int status = 0;
    pid_t waited;

    get_context(ctx, sizeof(ctx));
    logmsg("MICROVM_STAGE2 context=%s\n", ctx);
    /* Keep the selinuxfs enforce file open across chroot; the init-domain
     * parent switches enforcing after the app child reports its context. */
    int enforce_fd = open("/selinux/enforce", O_RDWR);
    if (enforce_fd < 0) die_msg("open_enforce");
    char host_uid_arg[32], host_gid_arg[32];
    snprintf(host_uid_arg, sizeof(host_uid_arg), "%lu", cmdline_ulong("termux.hostuid=", 0));
    snprintf(host_gid_arg, sizeof(host_gid_arg), "%lu", cmdline_ulong("termux.hostgid=", 0));
    setup_exec_rootfs();

    int ready_pipe[2], go_pipe[2];
    if (pipe(ready_pipe) != 0 || pipe(go_pipe) != 0) die_msg("pipe");
    pid = fork();
    if (pid < 0) die_msg("fork");
    if (pid == 0) {
        close(ready_pipe[0]);
        close(go_pipe[1]);
        if (dup2(ready_pipe[1], 10) < 0 || dup2(go_pipe[0], 11) < 0) _exit(20);
        if (ready_pipe[1] != 10 && ready_pipe[1] != 11) close(ready_pipe[1]);
        if (go_pipe[0] != 10 && go_pipe[0] != 11) close(go_pipe[0]);
        execl("/tmp/zygote_exec", "zygote_exec", "--stage3-exec",
              host_uid_arg, host_gid_arg, (char *)NULL);
        _exit(7);
    }
    close(ready_pipe[1]);
    close(go_pipe[0]);
    {
        char rbuf;
        ssize_t rn;
        do { rn = read(ready_pipe[0], &rbuf, 1); } while (rn < 0 && errno == EINTR);
        if (rn == 1) {
            /* Wait until the child is blocked in read(go_pipe[0]) so its
             * SELinux check for that inherited pipe happens while permissive;
             * a read called after enforcing=1 would be denied (init-labeled
             * fifo). /proc/<pid>/syscall reports SYS_read on fd 11 only once
             * the child is actually blocked in it (concurrent TCG scheduling
             * in CI otherwise let the parent win the race). */
            if (wait_child_reading(pid, 11) != 0)
                logmsg("MICROVM_ERROR stage=init what=child_reading errno=%d\n", errno);
            if (lseek(enforce_fd, 0, SEEK_SET) < 0 || write(enforce_fd, "1", 1) != 1)
                logmsg("MICROVM_ERROR stage=init what=enforce_write errno=%d\n", errno);
            else if (write_all_fd(go_pipe[1], "G", 1) != 0)
                logmsg("MICROVM_ERROR stage=init what=enforce_ack errno=%d\n", errno);
        } else {
            logmsg("MICROVM_ERROR stage=init what=ready_read errno=%d\n", errno);
        }
    }
    close(ready_pipe[0]);
    close(go_pipe[1]);
    do {
        waited = waitpid(pid, &status, 0);
    } while (waited < 0 && errno == EINTR);
    if (lseek(enforce_fd, 0, SEEK_SET) < 0) {
        logmsg("MICROVM_ERROR stage=init what=enforce_seek errno=%d\n", errno);
        snprintf(enf, sizeof(enf), "error");
    } else {
        ssize_t en = read(enforce_fd, enf, sizeof(enf) - 1);
        if (en < 0) {
            logmsg("MICROVM_ERROR stage=init what=enforce_read errno=%d\n", errno);
            snprintf(enf, sizeof(enf), "error");
        } else {
            enf[en] = '\0';
            while (en > 0 && (enf[en - 1] == '\n' || enf[en - 1] == '\r')) enf[--en] = '\0';
        }
    }
    close(enforce_fd);
    logmsg("MICROVM_ENFORCE value=%s\n", enf);
    logmsg("MICROVM_COMMAND_DONE child_exit=%d enforce=%s\n",
           (waited == pid && WIFEXITED(status)) ? WEXITSTATUS(status) : -1, enf);
    for (;;) pause();
}

/* ------------------------------------------------------------------ */
/* Smoke mode (existing verification image)                            */
/* ------------------------------------------------------------------ */

static void stage3_child(void) {
    char ctx[256];
    get_context(ctx, sizeof(ctx));
    if (strncmp(ctx, "u:r:zygote:", 11) != 0) {
        logmsg("MICROVM_CHAIN_BAD initial_ctx=%s\n", ctx);
        _exit(2);
    }
    if (write_file_str_nul("/proc/self/attr/current", APP_CONTEXT, 1) < 0)
        _exit(3);
    get_context(ctx, sizeof(ctx));
    if (strncmp(ctx, "u:r:untrusted_app_27:", strlen("u:r:untrusted_app_27:")) != 0)
        _exit(4);
    logmsg("MICROVM_APP_CONTEXT context=%s\n", ctx);
    if (write_file_str_nul("/selinux/enforce", "1", 0) < 0)
        _exit(5);

    int code = RES_OK_FLAG | RES_CHAIN_OK | RES_ENFORCE_OK;
    int fd = open("/tmp/app/file", O_RDONLY);
    char byte = 0;
    if (fd >= 0) {
        if (read(fd, &byte, 1) == 1 && byte == 'X') code |= RES_READ_OK;
        close(fd);
    }
    int link_ret = link("/tmp/app/file", "/tmp/app/link");
    if (link_ret < 0 && errno == EACCES) code |= RES_LINK_EACCES;

    int cfd = open("/tmp/app/new", O_WRONLY | O_CREAT, 0600);
    if (cfd >= 0) { code |= RES_CREATE_OK; close(cfd); }
    _exit(code);
}

static void stage2_parent(void) {
    char ctx[256];
    get_context(ctx, sizeof(ctx));
    logmsg("MICROVM_STAGE2 context=%s\n", ctx);
    pid_t pid = fork();
    if (pid < 0) die_msg("fork");
    if (pid == 0) {
        execl("/tmp/zygote_exec", "zygote_exec", "--stage3", (char *)NULL);
        _exit(7);
    }
    int status = 0;
    pid_t waited;
    do {
        waited = waitpid(pid, &status, 0);
    } while (waited < 0 && errno == EINTR);
    int exit_code = -1;
    if (waited == pid && WIFEXITED(status))
        exit_code = WEXITSTATUS(status);
    char enf[16] = {0};
    if (read_file_str("/selinux/enforce", enf, sizeof(enf)) < 0)
        snprintf(enf, sizeof(enf), "error");
    logmsg("MICROVM_ENFORCE value=%s\n", enf);
    logmsg("MICROVM_RESULT child_exit=%d expected=%d enforce=%s ok=%d\n",
           exit_code, RES_SUCCESS, enf,
           (exit_code == RES_SUCCESS && strcmp(enf, "1") == 0) ? 1 : 0);
    for (;;) pause();
}

static void stage1_bootstrap(void) {
    mkdir("/proc", 0755);
    mkdir("/sys", 0755);
    mkdir("/tmp", 0777);
    mkdir("/selinux", 0755);
    mount_or_die("proc", "/proc", "proc", 0, NULL, "mount_proc");
    mount_or_die("sysfs", "/sys", "sysfs", 0, NULL, "mount_sys");
    mount_or_die("tmpfs", "/tmp", "tmpfs", 0, "mode=1777,size=32m", "mount_tmp");
    mount_or_die("selinuxfs", "/selinux", "selinuxfs", 0, NULL, "mount_selinuxfs");
    logmsg("MICROVM_STAGE1 loaded=0\n");

    if (load_policy_file("/policy") < 0) die_msg("policy_load");
    if (write_file_str_nul("/selinux/enforce", "0", 0) < 0) die_msg("enforce_zero");

    if (copy_self("/proc/self/exe", "/tmp/init_exec") < 0) die_msg("copy_init_exec");
    if (label_file("/tmp/init_exec", INIT_EXEC_CONTEXT) < 0) die_msg("label_init_exec");
    if (copy_self("/proc/self/exe", "/tmp/zygote_exec") < 0) die_msg("copy_zygote_exec");
    if (label_file("/tmp/zygote_exec", ZYGOTE_EXEC_CONTEXT) < 0) die_msg("label_zygote_exec");

    if (mkdir("/tmp/app", 0777) < 0 && errno != EEXIST) die_msg("mkdir_app");
    if (label_file("/tmp/app", APP_DATA_CONTEXT) < 0) die_msg("label_app_dir");
    if (write_file("/tmp/app/file", "X", 1) < 0) die_msg("write_app_file");
    if (chmod("/tmp/app/file", 0666) < 0) die_msg("chmod_app_file");
    if (label_file("/tmp/app/file", APP_DATA_CONTEXT) < 0) die_msg("label_app_file");

    if (write_file_str_nul("/proc/self/attr/exec", INIT_CONTEXT, 1) < 0)
        die_msg("setexec_init");
    execl("/tmp/init_exec", "init_exec", "--stage2", (char *)NULL);
    die_msg("exec_init");
}

int main(int argc, char **argv) {
    int cfd = open("/dev/console", O_RDWR);
    if (cfd >= 0) {
        dup2(cfd, 0); dup2(cfd, 1); dup2(cfd, 2);
        if (cfd > 2) close(cfd);
    }
    logfd = 1;
    if (argc > 1 && strcmp(argv[1], "--stage2") == 0) {
        if (exec_mode_requested())
            stage2_exec_parent();
        else
            stage2_parent();
        return 0;
    }
    if (argc > 1 && strcmp(argv[1], "--stage3") == 0) {
        stage3_child();
        return 0;
    }
    if (argc > 1 && strcmp(argv[1], "--stage3-exec") == 0) {
        stage3_exec(argc > 2 ? argv[2] : NULL, argc > 3 ? argv[3] : NULL);
        return 0;
    }
    stage1_bootstrap();
    return 0;
}
