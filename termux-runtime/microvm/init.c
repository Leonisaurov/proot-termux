/* microvm/init.c — minimal static init for the Termux Runtime microVM smoke
 * image (x86_64 QEMU, independent Linux kernel, real SELinux enforcing).
 *
 * Boot flow (bootstrap is permissive only while loading/labeling setup):
 *   1. kernel domain, permissive: mount proc/sys/tmpfs/selinuxfs, load the
 *      AOSP policy pack, label init_exec/zygote_exec/app_data_file on tmpfs.
 *   2. exec /tmp/init_exec with exec context u:r:init:s0 -> init domain.
 *   3. init forks; child execs /tmp/zygote_exec -> zygote domain via AOSP
 *      domain_trans(init, zygote_exec, zygote).
 *   4. zygote dyntransitions (setcon) to u:r:untrusted_app_27:s0:c512,c768.
 *   5. set enforcing=1 and verify real kernel SELinux decisions:
 *      - read app_data_file succeeds
 *      - link(app_data_file) fails with EACCES
 *      - create in app_data_file dir succeeds
 *      Result is sent through a pipe to the parent in init domain, which owns
 *      console_device write and prints the MICROVM_RESULT marker.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

#define INIT_CONTEXT   "u:r:init:s0"
#define ZYGOTE_CONTEXT "u:r:zygote:s0"
#define APP_CONTEXT    "u:r:untrusted_app_27:s0:c512,c768"
#define APP_DATA_CONTEXT "u:object_r:app_data_file:s0:c512,c768"
#define INIT_EXEC_CONTEXT   "u:object_r:init_exec:s0"
#define ZYGOTE_EXEC_CONTEXT "u:object_r:zygote_exec:s0"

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

/* Result bits encoded in the child exit status (parents in init domain are
 * allowed console write / sigchld, while untrusted_app_27 is not allowed to
 * write console_device:chr_file under AOSP policy). */
#define RES_OK_FLAG 0x40
#define RES_READ_OK 0x01
#define RES_CREATE_OK 0x02
#define RES_LINK_EACCES 0x04
#define RES_CHAIN_OK 0x08
#define RES_ENFORCE_OK 0x10
#define RES_SUCCESS (RES_OK_FLAG | RES_READ_OK | RES_CREATE_OK | \
                     RES_LINK_EACCES | RES_CHAIN_OK | RES_ENFORCE_OK)

static void stage3_child(void) {
    char ctx[256];
    get_context(ctx, sizeof(ctx));
    if (strncmp(ctx, "u:r:zygote:", 11) != 0) {
        /* Still permissive: best-effort log before failing. */
        logmsg("MICROVM_CHAIN_BAD initial_ctx=%s\n", ctx);
        _exit(2);
    }
    if (write_file_str_nul("/proc/self/attr/current", APP_CONTEXT, 1) < 0)
        _exit(3);
    get_context(ctx, sizeof(ctx));
    if (strncmp(ctx, "u:r:untrusted_app_27:", strlen("u:r:untrusted_app_27:")) != 0)
        _exit(4);
    /* Still permissive: console writes are allowed for this diagnostic only;
     * enforcement is enabled immediately afterwards for the real tests. */
    logmsg("MICROVM_APP_CONTEXT context=%s\n", ctx);
    /* Writing switches the whole kernel to enforcing; reading selinuxfs is
     * intentionally denied to untrusted_app_27 after this point (the parent
     * init domain verifies the enforce value and logs it). */
    if (write_file_str_nul("/selinux/enforce", "1", 0) < 0)
        _exit(5);

    int code = RES_OK_FLAG | RES_CHAIN_OK | RES_ENFORCE_OK;
    /* Tests run under real kernel SELinux enforcing in untrusted_app_27. */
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
    if (mount("proc", "/proc", "proc", 0, NULL) < 0) die_msg("mount_proc");
    if (mount("sysfs", "/sys", "sysfs", 0, NULL) < 0) die_msg("mount_sys");
    if (mount("tmpfs", "/tmp", "tmpfs", 0, "mode=1777,size=32m") < 0) die_msg("mount_tmp");
    /* Mount selinuxfs on a plain rootfs directory: sysfs does not allow
     * creating /sys/fs/selinux before the mount. */
    if (mount("selinuxfs", "/selinux", "selinuxfs", 0, NULL) < 0) die_msg("mount_selinuxfs");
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
        stage2_parent();
        return 0;
    }
    if (argc > 1 && strcmp(argv[1], "--stage3") == 0) {
        stage3_child();
        return 0;
    }
    stage1_bootstrap();
    return 0;
}
