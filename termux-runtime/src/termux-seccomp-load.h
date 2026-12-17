/* termux-seccomp-load.h — load and install a precompiled seccomp policy pack.
 *
 * Binary format (little-endian, produced by scripts/build-seccomp-policy-pack.py):
 *   0  char magic[4] = "TRBP"
 *   4  u16 version = 1
 *   6  u16 flags
 *   8  u32 arch_primary (AUDIT_ARCH_*)
 *  12  u32 arch_secondary (0 if none)
 *  16  u32 insn_count (<= BPF_MAXINSNS)
 *  20  u32 reserved
 *  24  u32 reserved
 *  28  u32 reserved
 *  32  struct sock_filter insns[insn_count]  (8 bytes each)
 *
 * No policy is compiled at runtime and no filters are weakened.
 */
#ifndef TERMUX_SECCOMP_LOAD_H
#define TERMUX_SECCOMP_LOAD_H

#include <errno.h>
#include <fcntl.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <unistd.h>

#define TR_SECCOMP_HEADER_SIZE 32u
#define TR_SECCOMP_MAX_INSNS 4096u

struct tr_seccomp_profile {
    uint16_t version;
    uint16_t flags;
    uint32_t arch_primary;
    uint32_t arch_secondary;
    uint32_t insn_count;
    struct sock_filter *insns;
};

static inline uint32_t tr_seccomp_current_arch(void) {
#if defined(__x86_64__)
    return AUDIT_ARCH_X86_64;
#elif defined(__i386__)
    return AUDIT_ARCH_I386;
#elif defined(__aarch64__)
    return AUDIT_ARCH_AARCH64;
#elif defined(__arm__)
    return AUDIT_ARCH_ARM;
#else
    return 0;
#endif
}

static inline const char *tr_audit_arch_name(uint32_t arch) {
    switch (arch) {
    case AUDIT_ARCH_X86_64: return "x86_64";
    case AUDIT_ARCH_I386: return "i686";
    case AUDIT_ARCH_AARCH64: return "aarch64";
    case AUDIT_ARCH_ARM: return "arm";
    default: return "unknown";
    }
}

/* Returns 0 on success, -errno on failure. Caller frees profile->insns. */
static inline int tr_seccomp_read_profile(const char *path, struct tr_seccomp_profile *out) {
    memset(out, 0, sizeof(*out));
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -errno;
    struct stat st;
    if (fstat(fd, &st) != 0) {
        int saved = errno;
        close(fd);
        return -saved;
    }
    if (st.st_size < (off_t)TR_SECCOMP_HEADER_SIZE ||
        (uint64_t)st.st_size > TR_SECCOMP_HEADER_SIZE + (uint64_t)TR_SECCOMP_MAX_INSNS * 8u) {
        close(fd);
        return -EINVAL;
    }
    unsigned char header[TR_SECCOMP_HEADER_SIZE];
    ssize_t n = read(fd, header, sizeof header);
    if (n != (ssize_t)sizeof header) {
        int saved = errno ? errno : EIO;
        close(fd);
        return -saved;
    }
    if (memcmp(header, "TRBP", 4) != 0) {
        close(fd);
        return -EINVAL;
    }
    uint16_t version, flags;
    uint32_t arch_primary, arch_secondary, insn_count;
    memcpy(&version, header + 4, 2);
    memcpy(&flags, header + 6, 2);
    memcpy(&arch_primary, header + 8, 4);
    memcpy(&arch_secondary, header + 12, 4);
    memcpy(&insn_count, header + 16, 4);
    if (version != 1 || insn_count == 0 || insn_count > TR_SECCOMP_MAX_INSNS) {
        close(fd);
        return -EINVAL;
    }
    uint64_t expected = TR_SECCOMP_HEADER_SIZE + (uint64_t)insn_count * 8u;
    if ((uint64_t)st.st_size != expected) {
        close(fd);
        return -EINVAL;
    }
    struct sock_filter *insns = malloc((size_t)insn_count * sizeof(*insns));
    if (!insns) {
        close(fd);
        return -ENOMEM;
    }
    size_t bytes = (size_t)insn_count * 8u;
    size_t got = 0;
    while (got < bytes) {
        ssize_t r = read(fd, (unsigned char *)insns + got, bytes - got);
        if (r <= 0) {
            int saved = errno ? errno : EIO;
            free(insns);
            close(fd);
            return -saved;
        }
        got += (size_t)r;
    }
    close(fd);
    out->version = version;
    out->flags = flags;
    out->arch_primary = arch_primary;
    out->arch_secondary = arch_secondary;
    out->insn_count = insn_count;
    out->insns = insns;
    return 0;
}

static inline void tr_seccomp_free_profile(struct tr_seccomp_profile *profile) {
    free(profile->insns);
    profile->insns = NULL;
}

/* Install an already loaded profile on the calling thread. Never returns on
 * success for the caller's purposes only insofar as the filter stays active
 * for this process and all descendants. Returns 0 or -errno. */
static inline int tr_seccomp_install(const struct tr_seccomp_profile *profile) {
    uint32_t current = tr_seccomp_current_arch();
    if (current == 0)
        return -ENOSYS;
    if (profile->arch_primary != current && profile->arch_secondary != current)
        return -EINVAL; /* never apply a foreign-architecture profile */
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0)
        return -errno;
    struct sock_fprog prog;
    prog.len = (unsigned short)profile->insn_count;
    prog.filter = (struct sock_filter *)profile->insns;
    if (prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog) != 0)
        return -errno;
    return 0;
}

#endif
