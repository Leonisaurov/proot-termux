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
#include <sys/types.h>
#include <sys/wait.h>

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
    int i = 2, host_bind = 1, root_id = 0, storage_ro = 0, pid_ns = 0;
    while (i < argc && argv[i][0] == '-' && strcmp(argv[i], "--") != 0) {
        if (strcmp(argv[i], "--no-host-bind") == 0) host_bind = 0;
        else if (strcmp(argv[i], "--root-id") == 0) root_id = 1;
        else if (strcmp(argv[i], "--storage-read-only") == 0) storage_ro = 1;
        else if (strcmp(argv[i], "--storage-dir") == 0 && i + 1 < argc) storage_dir = argv[++i];
        else if (strcmp(argv[i], "--apt-cache") == 0 && i + 1 < argc) apt_cache = argv[++i];
        else if (strcmp(argv[i], "--pid-ns") == 0) pid_ns = 1;
        else die("bad-args", argv[i]);
        i++;
    }
    if (i >= argc || strcmp(argv[i], "--") != 0) die("bad-args", "missing -- separator");
    i++;
    int cmdidx = i;
    if (i >= argc) die("bad-args", "no command");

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
    snprintf(path, sizeof path, "%s/sys", rootfs); rmkdir(path);
    xmount("/sys", path, NULL, MS_BIND | MS_REC, NULL);
    snprintf(path, sizeof path, "%s/dev", rootfs); rmkdir(path);
    xmount("/dev", path, NULL, MS_BIND | MS_REC, NULL);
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
                xmount(NULL, path, NULL, MS_BIND | MS_REMOUNT | MS_RDONLY, NULL);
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

    execvpe(argv[cmdidx], &argv[cmdidx], environ);
    die("execve-failed", argv[cmdidx]);
    return 125;
}
