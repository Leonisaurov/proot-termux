/* termux-exec-ns.c — single-process unprivileged namespace launcher for the
 * Termux Runtime compatibility layer.
 *
 * Performs, in ONE process (avoiding cap loss across execve):
 *   1. unshare(CLONE_NEWUSER | CLONE_NEWNS)
 *   2. write uid_map/gid_map (guest app-uid 10001 <-> host real uid, or
 *      guest root 0 with --root-id)
 *   3. make-rprivate propagation, rbind host/proc/sys/dev, resolv.conf/hosts
 *   4. chroot into the Termux rootfs (so PT_INTERP=/system/bin/linker64 exists)
 *   5. setresuid/setresgid to the Termux app uid (skipped with --root-id)
 *   6. execvp the guest command
 *
 * On restricted hosts (e.g. sandboxes whose seccomp blocks uid_map writes)
 * exits 125 with a machine-readable reason on stderr; the `termux` CLI then
 * falls back to the util-linux `unshare --map-root-user` path.
 *
 * Usage: termux-exec-ns <rootfs> [--no-host-bind] [--root-id] -- <cmd> [args...]
 */
#define _GNU_SOURCE
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <linux/landlock.h>

#include "termux-seccomp-load.h"

#ifndef LANDLOCK_ACCESS_FS_REFER
#define LANDLOCK_ACCESS_FS_REFER (1ULL << 13)
#endif
#ifndef LANDLOCK_ACCESS_FS_TRUNCATE
#define LANDLOCK_ACCESS_FS_TRUNCATE (1ULL << 14)
#endif
#ifndef __NR_landlock_create_ruleset
#define __NR_landlock_create_ruleset 444
#endif
#ifndef __NR_landlock_add_rule
#define __NR_landlock_add_rule 445
#endif
#ifndef __NR_landlock_restrict_self
#define __NR_landlock_restrict_self 446
#endif

static int ll_add_rule(int ruleset_fd, const char *path, __u64 rights, int required) {
    struct stat st;
    if (stat(path, &st) != 0) {
        if (required) {
            fprintf(stderr, "termux-exec-ns: landlock path '%s': %s\n", path, strerror(errno));
            return -1;
        }
        return 0;
    }
    int fd = open(path, O_PATH | O_CLOEXEC);
    if (fd < 0) {
        if (required) {
            fprintf(stderr, "termux-exec-ns: landlock open '%s': %s\n", path, strerror(errno));
            return -1;
        }
        return 0;
    }
    struct landlock_path_beneath_attr attr;
    memset(&attr, 0, sizeof attr);
    attr.parent_fd = fd;
    __u64 allowed = rights;
    if (!S_ISDIR(st.st_mode)) {
        allowed &= LANDLOCK_ACCESS_FS_WRITE_FILE | LANDLOCK_ACCESS_FS_TRUNCATE;
        if (!S_ISREG(st.st_mode))
            allowed &= LANDLOCK_ACCESS_FS_WRITE_FILE;
    }
    attr.allowed_access = allowed;
    int rc = (int)syscall(__NR_landlock_add_rule, ruleset_fd, LANDLOCK_RULE_PATH_BENEATH, &attr, 0);
    if (rc != 0) {
        fprintf(stderr, "termux-exec-ns: landlock add '%s': %s\n", path, strerror(errno));
        close(fd);
        return -1;
    }
    close(fd);
    return 0;
}

static int ll_enable_write_confinement(const char *storage_dir, int storage_ro) {
    int abi = (int)syscall(__NR_landlock_create_ruleset, NULL, 0, LANDLOCK_CREATE_RULESET_VERSION);
    if (abi < 1) {
        fprintf(stderr, "termux-exec-ns: landlock unavailable: %s\n", strerror(errno));
        return -1;
    }
    __u64 rights = LANDLOCK_ACCESS_FS_WRITE_FILE |
                   LANDLOCK_ACCESS_FS_REMOVE_DIR |
                   LANDLOCK_ACCESS_FS_REMOVE_FILE |
                   LANDLOCK_ACCESS_FS_MAKE_CHAR |
                   LANDLOCK_ACCESS_FS_MAKE_DIR |
                   LANDLOCK_ACCESS_FS_MAKE_REG |
                   LANDLOCK_ACCESS_FS_MAKE_SOCK |
                   LANDLOCK_ACCESS_FS_MAKE_FIFO |
                   LANDLOCK_ACCESS_FS_MAKE_BLOCK |
                   LANDLOCK_ACCESS_FS_MAKE_SYM;
    if (abi >= 2) rights |= LANDLOCK_ACCESS_FS_REFER;
    if (abi >= 3) rights |= LANDLOCK_ACCESS_FS_TRUNCATE;
    struct landlock_ruleset_attr attr;
    memset(&attr, 0, sizeof attr);
    attr.handled_access_fs = rights;
    int ruleset_fd = (int)syscall(__NR_landlock_create_ruleset, &attr, sizeof attr, 0);
    if (ruleset_fd < 0) {
        fprintf(stderr, "termux-exec-ns: landlock create ruleset: %s\n", strerror(errno));
        return -1;
    }
    if (ll_add_rule(ruleset_fd, "/", rights, 1) != 0) { close(ruleset_fd); return -1; }
    if (storage_dir != NULL && !storage_ro) {
        ll_add_rule(ruleset_fd, "/storage/emulated/0", rights, 0);
        ll_add_rule(ruleset_fd, "/storage/self/primary", rights, 0);
        ll_add_rule(ruleset_fd, "/sdcard", rights, 0);
    }
    static const char *const devices[] = {
        "/dev/null", "/dev/zero", "/dev/full", "/dev/random", "/dev/urandom", "/dev/tty"
    };
    for (size_t d = 0; d < sizeof devices / sizeof devices[0]; d++)
        ll_add_rule(ruleset_fd, devices[d], rights, 0);
    ll_add_rule(ruleset_fd, "/dev/pts", rights, 0);
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
        fprintf(stderr, "termux-exec-ns: landlock no_new_privs: %s\n", strerror(errno));
        close(ruleset_fd);
        return -1;
    }
    if (syscall(__NR_landlock_restrict_self, ruleset_fd, 0) != 0) {
        fprintf(stderr, "termux-exec-ns: landlock restrict_self: %s\n", strerror(errno));
        close(ruleset_fd);
        return -1;
    }
    close(ruleset_fd);
    return 0;
}

#define APP_UID 10001
#define APP_GID 10001

extern char **environ;

static void die(const char *reason, const char *detail) {
    int err = errno;
    if (detail)
        fprintf(stderr, "termux-exec-ns: BLOCKED: %s (%s: %s)\n", reason, detail, strerror(err));
    else
        fprintf(stderr, "termux-exec-ns: BLOCKED: %s (%s)\n", reason, strerror(err));
    exit(125);
}

static void write_file(const char *path, const char *content) {
    int fd = open(path, O_WRONLY);
    if (fd < 0) die("map-write-failed", path);
    ssize_t n = write(fd, content, strlen(content));
    if (n < 0) { close(fd); die("map-write-failed", path); }
    close(fd);
}

static void xmount(const char *src, const char *tgt, const char *fst, unsigned long flags, const void *data) {
    if (mount(src, tgt, fst, flags, data) != 0) die("mount-failed", tgt);
}

static void rmkdir(const char *p) { mkdir(p, 0755); } /* best-effort */

/* mkdir -p, best-effort. */
static void rmkdir_p(const char *p) {
    char buf[4096];
    size_t len = strlen(p);
    if (len == 0 || len >= sizeof buf)
        return;
    memcpy(buf, p, len + 1);
    for (char *s = buf + 1; *s; s++) {
        if (*s == '/') {
            *s = '\0';
            mkdir(buf, 0755);
            *s = '/';
        }
    }
    mkdir(buf, 0755);
}

int main(int argc, char **argv) {
    if (argc < 4) {
        fprintf(stderr, "usage: termux-exec-ns <rootfs> [--no-host-bind] [--root-id]"
                        " [--storage-dir DIR [--storage-read-only]] [--apt-cache DIR] -- <cmd> [args...]\n");
        return 2;
    }
    const char *rootfs = argv[1];
    const char *storage_dir = NULL;
    const char *apt_cache = NULL;
    const char *seccomp_profile = NULL;
    const char *bind_specs[32];
    int bind_count = 0;
    int i = 2, host_bind = 1, root_id = 0, storage_ro = 0, pid_ns = 0;
    int minimal_devices = 0, host_sys = 1, landlock_write = 0;
    while (i < argc && argv[i][0] == '-' && strcmp(argv[i], "--") != 0) {
        if (strcmp(argv[i], "--no-host-bind") == 0) host_bind = 0;
        else if (strcmp(argv[i], "--root-id") == 0) root_id = 1;
        else if (strcmp(argv[i], "--storage-read-only") == 0) storage_ro = 1;
        else if (strcmp(argv[i], "--storage-dir") == 0 && i + 1 < argc) storage_dir = argv[++i];
        else if (strcmp(argv[i], "--apt-cache") == 0 && i + 1 < argc) apt_cache = argv[++i];
        else if (strcmp(argv[i], "--pid-ns") == 0) pid_ns = 1;
        else if (strcmp(argv[i], "--minimal-devices") == 0) minimal_devices = 1;
        else if (strcmp(argv[i], "--no-host-sys") == 0) host_sys = 0;
        else if (strcmp(argv[i], "--landlock-write") == 0) landlock_write = 1;
        else if (strcmp(argv[i], "--seccomp-profile") == 0 && i + 1 < argc) seccomp_profile = argv[++i];
        else if (strcmp(argv[i], "--bind") == 0 && i + 1 < argc) {
            if (bind_count >= (int)(sizeof bind_specs / sizeof bind_specs[0]))
                die("bad-args", "too many --bind entries");
            bind_specs[bind_count++] = argv[++i];
        } else die("bad-args", argv[i]);
        i++;
    }
    if (i >= argc || strcmp(argv[i], "--") != 0) die("bad-args", "missing -- separator");
    i++;
    int cmdidx = i;
    if (i >= argc) die("bad-args", "no command");

    /* Read and validate the seccomp policy before entering the chroot; the
     * filter itself is installed immediately before execve. */
    struct tr_seccomp_profile seccomp;
    memset(&seccomp, 0, sizeof seccomp);
    if (seccomp_profile != NULL) {
        int serr = tr_seccomp_read_profile(seccomp_profile, &seccomp);
        if (serr != 0) {
            errno = -serr;
            die("seccomp-profile-invalid", seccomp_profile);
        }
        uint32_t current = tr_seccomp_current_arch();
        if (seccomp.arch_primary != current && seccomp.arch_secondary != current) {
            errno = EINVAL;
            die("seccomp-profile-architecture-mismatch", seccomp_profile);
        }
    }

    uid_t host_uid = getuid();
    gid_t host_gid = getgid();

    if (unshare(CLONE_NEWUSER | CLONE_NEWNS | (pid_ns ? CLONE_NEWPID : 0)) != 0)
        die("unshare-failed", "user/mount namespaces unavailable");

    char map[128];
    /* single-line creator rule: guest uid <-> host real uid. The host ids
     * must be read before unshare: inside the new namespace they are
     * unmapped and getuid() reports nobody (65534). */
    int guest_uid = root_id ? 0 : APP_UID;
    int guest_gid = root_id ? 0 : APP_GID;
    snprintf(map, sizeof map, "%d %ld 1\n", guest_uid, (long)host_uid);
    write_file("/proc/self/uid_map", map);
    write_file("/proc/self/setgroups", "deny\n");
    snprintf(map, sizeof map, "%d %ld 1\n", guest_gid, (long)host_gid);
    write_file("/proc/self/gid_map", map);

    if (pid_ns) {
        /* CLONE_NEWPID only takes effect for children: fork so the guest is
         * PID 1 in the namespace (32-bit Bionic rejects PIDs > 65535). */
        pid_t child = fork();
        if (child < 0) die("fork-failed", NULL);
        if (child > 0) {
            int status;
            while (waitpid(child, &status, 0) < 0) {
                if (errno == EINTR) continue;
                die("waitpid-failed", NULL);
            }
            if (WIFEXITED(status)) return WEXITSTATUS(status);
            if (WIFSIGNALED(status)) {
                int sig = WTERMSIG(status);
                signal(sig, SIG_DFL);
                raise(sig);
                return 128 + sig;
            }
            return 1;
        }
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        if (getppid() == 1) _exit(1);
    }

    if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0) die("mount-failed", "private propagation");

    char path[4096];
    if (host_bind) {
        char cwd[3072];
        if (!getcwd(cwd, sizeof cwd)) die("cwd", NULL);
        snprintf(path, sizeof path, "%s/host", rootfs);
        rmkdir(path);
        xmount(cwd, path, NULL, MS_BIND | MS_REC, NULL);
    }
    snprintf(path, sizeof path, "%s/proc", rootfs); rmkdir(path);
    if (pid_ns)
        xmount("proc", path, "proc", 0, NULL);
    else
        xmount("/proc", path, NULL, MS_BIND | MS_REC, NULL);
    if (host_sys) {
        snprintf(path, sizeof path, "%s/sys", rootfs); rmkdir(path);
        xmount("/sys", path, NULL, MS_BIND | MS_REC, NULL);
    }
    if (minimal_devices) {
        static const char *const devices[] = {
            "null", "zero", "full", "random", "urandom", "tty"
        };
        snprintf(path, sizeof path, "%s/dev", rootfs);
        rmkdir_p(path);
        for (size_t d = 0; d < sizeof devices / sizeof devices[0]; d++) {
            char src[64], tgt[4096];
            snprintf(src, sizeof src, "/dev/%s", devices[d]);
            snprintf(tgt, sizeof tgt, "%s/dev/%s", rootfs, devices[d]);
            int fd = open(tgt, O_WRONLY | O_CREAT, 0666);
            if (fd >= 0) close(fd);
            if (access(src, F_OK) == 0 && access(tgt, F_OK) == 0)
                mount(src, tgt, NULL, MS_BIND, NULL); /* best-effort */
        }
        snprintf(path, sizeof path, "%s/dev/pts", rootfs);
        rmkdir_p(path);
        if (access("/dev/pts", F_OK) == 0)
            xmount("/dev/pts", path, NULL, MS_BIND | MS_REC, NULL);
    } else {
        snprintf(path, sizeof path, "%s/dev", rootfs); rmkdir(path);
        xmount("/dev", path, NULL, MS_BIND | MS_REC, NULL);
    }
    for (int b = 0; b < bind_count; b++) {
        char spec[4096];
        snprintf(spec, sizeof spec, "%s", bind_specs[b]);
        char *src = spec;
        char *guest = strchr(spec, ':');
        if (guest == NULL) die("bad-args", "bind expects SRC:GUEST[:ro]");
        *guest++ = '\0';
        int ro = 0;
        char *mode = strchr(guest, ':');
        if (mode != NULL) {
            *mode++ = '\0';
            if (strcmp(mode, "ro") == 0) ro = 1;
            else if (strcmp(mode, "rw") != 0) die("bad-args", "bind mode must be ro or rw");
        }
        if (guest[0] != '/') die("bad-args", "bind guest path must be absolute");
        char tgt[4096], parent[4096];
        snprintf(tgt, sizeof tgt, "%s%s", rootfs, guest);
        snprintf(parent, sizeof parent, "%s", tgt);
        char *slash = strrchr(parent, '/');
        if (slash != NULL && slash != parent) {
            *slash = '\0';
            rmkdir_p(parent);
        }
        struct stat sb;
        if (stat(src, &sb) != 0) die("bind-source", src);
        if (S_ISDIR(sb.st_mode)) rmkdir_p(tgt);
        else { int fd = open(tgt, O_WRONLY | O_CREAT, 0644); if (fd >= 0) close(fd); }
        xmount(src, tgt, NULL, MS_BIND | (S_ISDIR(sb.st_mode) ? MS_REC : 0), NULL);
        if (ro)
            xmount(NULL, tgt, NULL, MS_BIND | MS_REMOUNT | MS_RDONLY, NULL);
    }
    if (apt_cache != NULL) {
        snprintf(path, sizeof path, "%s/data/com.termux/cache/apt/archives", rootfs);
        rmkdir_p(path);
        xmount(apt_cache, path, NULL, MS_BIND, NULL);
    }
    if (storage_dir != NULL) {
        static const char *const storage[] = {
            "storage/emulated/0", "storage/self/primary", "sdcard"
        };
        for (size_t s = 0; s < sizeof storage / sizeof storage[0]; s++) {
            snprintf(path, sizeof path, "%s/%s", rootfs, storage[s]);
            rmkdir_p(path);
            xmount(storage_dir, path, NULL, MS_BIND, NULL);
            if (storage_ro)
                xmount(NULL, path, NULL, MS_BIND | MS_REMOUNT | MS_RDONLY |
                       MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL);
        }
    }
    snprintf(path, sizeof path, "%s/etc", rootfs); rmkdir(path);
    snprintf(path, sizeof path, "%s/etc/resolv.conf", rootfs);
    { int fd = open(path, O_WRONLY | O_CREAT, 0644); if (fd >= 0) close(fd); }
    xmount("/etc/resolv.conf", path, NULL, MS_BIND, NULL);
    snprintf(path, sizeof path, "%s/etc/hosts", rootfs);
    { int fd = open(path, O_WRONLY | O_CREAT, 0644); if (fd >= 0) close(fd); }
    mount("/etc/hosts", path, NULL, MS_BIND, NULL); /* non-fatal */

    if (chroot(rootfs) != 0) die("chroot-failed", rootfs);
    if (chdir("/") != 0) die("chdir-failed", NULL);

    if (!root_id) {
        /* drop to the Termux app uid */
        if (setresgid(APP_GID, APP_GID, APP_GID) != 0) die("setresgid-failed", NULL);
        if (setresuid(APP_UID, APP_UID, APP_UID) != 0) die("setresuid-failed", NULL);
    }

    if (landlock_write) {
        if (ll_enable_write_confinement(storage_dir, storage_ro) != 0) {
            errno = EPERM;
            die("landlock-failed", "write confinement");
        }
    }
    if (seccomp_profile != NULL) {
        int serr = tr_seccomp_install(&seccomp);
        tr_seccomp_free_profile(&seccomp);
        if (serr != 0) {
            errno = -serr;
            die("seccomp-install-failed", seccomp_profile);
        }
    }
    execvpe(argv[cmdidx], &argv[cmdidx], environ);
    die("execve-failed", argv[cmdidx]);
    return 125;
}
