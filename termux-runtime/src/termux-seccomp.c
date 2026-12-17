/* termux-seccomp.c — standalone applier for precompiled Android seccomp policy
 * packs. Also used by the differential test suite on host programs.
 *
 * Usage:
 *   termux-seccomp --probe
 *   termux-seccomp --describe PROFILE
 *   termux-seccomp --profile PROFILE [--check] -- COMMAND [ARGS...]
 *
 * The filter is installed only in this process (and its children after exec).
 * On failure it exits 126 without installing a partial filter.
 */
#include "termux-seccomp-load.h"
#include <sys/wait.h>

static void usage(void) {
    fprintf(stderr,
            "usage: termux-seccomp --probe\n"
            "       termux-seccomp --describe PROFILE\n"
            "       termux-seccomp --profile PROFILE [--check] -- COMMAND [ARGS...]\n");
}

int main(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "--probe") == 0) {
        struct tr_seccomp_profile p;
        /* Probe support by loading a minimal ALLOW filter on a child so this
         * process is not permanently filtered. */
        pid_t pid = fork();
        if (pid < 0) {
            fprintf(stderr, "termux-seccomp: fork: %s\n", strerror(errno));
            return 1;
        }
        if (pid == 0) {
            struct sock_filter allow = BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW);
            (void)p;
            if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0)
                _exit(2);
            struct sock_fprog prog = {.len = 1, .filter = &allow};
            if (prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog) != 0)
                _exit(3);
            _exit(0);
        }
        int status = 0;
        if (waitpid(pid, &status, 0) < 0)
            return 1;
        if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
            printf("seccomp-filter: yes\n");
            return 0;
        }
        printf("seccomp-filter: no\n");
        return 1;
    }

    if (argc == 3 && strcmp(argv[1], "--describe") == 0) {
        struct tr_seccomp_profile p;
        int rc = tr_seccomp_read_profile(argv[2], &p);
        if (rc != 0) {
            fprintf(stderr, "termux-seccomp: cannot read profile '%s': %s\n",
                    argv[2], strerror(-rc));
            return 2;
        }
        printf("{\"format\":\"TRBP\",\"version\":%u,\"arch_primary\":\"%s\","
               "\"arch_secondary\":\"%s\",\"insn_count\":%u}\n",
               p.version, tr_audit_arch_name(p.arch_primary),
               p.arch_secondary ? tr_audit_arch_name(p.arch_secondary) : "",
               p.insn_count);
        tr_seccomp_free_profile(&p);
        return 0;
    }

    const char *profile_path = NULL;
    int check_only = 0;
    int i = 1;
    while (i < argc) {
        if (strcmp(argv[i], "--profile") == 0 && i + 1 < argc) {
            profile_path = argv[++i];
            i++;
        } else if (strcmp(argv[i], "--check") == 0) {
            check_only = 1;
            i++;
        } else if (strcmp(argv[i], "--") == 0) {
            i++;
            break;
        } else {
            usage();
            return 2;
        }
    }
    if (!profile_path) {
        usage();
        return 2;
    }
    struct tr_seccomp_profile p;
    int rc = tr_seccomp_read_profile(profile_path, &p);
    if (rc != 0) {
        fprintf(stderr, "termux-seccomp: cannot read profile '%s': %s\n",
                profile_path, strerror(-rc));
        return 2;
    }
    uint32_t current = tr_seccomp_current_arch();
    if (p.arch_primary != current && p.arch_secondary != current) {
        fprintf(stderr, "termux-seccomp: profile architecture %s does not match host %s\n",
                tr_audit_arch_name(p.arch_primary), tr_audit_arch_name(current));
        tr_seccomp_free_profile(&p);
        return 126;
    }
    if (check_only) {
        tr_seccomp_free_profile(&p);
        return 0;
    }
    if (i >= argc) {
        usage();
        tr_seccomp_free_profile(&p);
        return 2;
    }
    rc = tr_seccomp_install(&p);
    if (rc != 0) {
        fprintf(stderr, "termux-seccomp: cannot install profile: %s\n", strerror(-rc));
        tr_seccomp_free_profile(&p);
        return 126;
    }
    tr_seccomp_free_profile(&p);
    execvp(argv[i], &argv[i]);
    fprintf(stderr, "termux-seccomp: exec '%s': %s\n", argv[i], strerror(errno));
    return errno == ENOENT ? 127 : 126;
}
