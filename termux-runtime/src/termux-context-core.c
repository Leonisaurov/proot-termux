/* termux-context-core.c — TRCX/1 table reader and AOSP-compatible context
 * resolution (file_contexts, seapp_contexts, app-data override).
 *
 * This is deliberately self-contained and dependency-free (libc + POSIX
 * regex) so both the host CLI and the Bionic preload shim can link it. It is
 * a simulation of label resolution, not kernel SELinux enforcement.
 */
#define _GNU_SOURCE
#include "termux-context-core.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <regex.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define TRCX_KIND_MASK 7u
#define TRCX_FLAG_MODE 8u

struct trcx_table {
    unsigned char *base;
    size_t len;
    int mapped;
    uint32_t fc_count, seapp_count, type_count;
    uint32_t fc_off, seapp_off, type_off, strings_off, strings_size;
    char sha[65];
    /* Lazy regex cache, one slot per file_contexts entry. */
    struct trcx_re *rex;
    unsigned char *rex_state; /* 0=uncompiled 1=ok 2=failed */
    /* Eager stem index (indices in table order, lookup merges descending). */
    struct trcx_group *groups;
    uint32_t group_count;
    uint32_t *nostem;
    uint32_t nostem_count, nostem_cap;
};

struct trcx_group {
    const char *stem;
    uint32_t *indices;
    uint32_t count, cap;
};

struct trcx_re {
    regex_t regex;
};

static uint32_t rd32(const unsigned char *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void hex_digest(const unsigned char *d, size_t n, char out[65]) {
    static const char hx[] = "0123456789abcdef";
    size_t i;
    for (i = 0; i < n; i++) {
        out[i * 2] = hx[d[i] >> 4];
        out[i * 2 + 1] = hx[d[i] & 15];
    }
    out[n * 2] = '\0';
}

static int range_ok_raw(const unsigned char *base, size_t len, uint32_t off, uint32_t sz) {
    (void)base;
    return (size_t)off <= len && (size_t)sz <= len - (size_t)off;
}

static int range_ok(const struct trcx_table *t, uint32_t off, uint32_t sz) {
    return range_ok_raw(t->base, t->len, off, sz);
}

static int group_append(struct trcx_group *g, uint32_t idx) {
    if (g->count == g->cap) {
        uint32_t nc = g->cap ? g->cap * 2 : 16;
        uint32_t *ni = (uint32_t *)realloc(g->indices, (size_t)nc * sizeof(uint32_t));
        if (!ni) return -1;
        g->indices = ni;
        g->cap = nc;
    }
    g->indices[g->count++] = idx;
    return 0;
}

static int build_stem_index(struct trcx_table *t) {
    uint32_t i;
    for (i = 0; i < t->fc_count; i++) {
        const unsigned char *e = t->base + t->fc_off + (size_t)i * TRCX_FC_ENTRY_SIZE;
        const char *stem = (const char *)(t->base + rd32(e + 20));
        if (!stem[0]) {
            if (t->nostem_count == t->nostem_cap) {
                uint32_t nc = t->nostem_cap ? t->nostem_cap * 2 : 8;
                uint32_t *ni = (uint32_t *)realloc(t->nostem, (size_t)nc * sizeof(uint32_t));
                if (!ni) return -1;
                t->nostem = ni;
                t->nostem_cap = nc;
            }
            t->nostem[t->nostem_count++] = i;
            continue;
        }
        {
            uint32_t g;
            struct trcx_group *grp = NULL;
            for (g = 0; g < t->group_count; g++) {
                if (strcmp(t->groups[g].stem, stem) == 0) { grp = &t->groups[g]; break; }
            }
            if (!grp) {
                struct trcx_group *ng = (struct trcx_group *)realloc(
                    t->groups, (size_t)(t->group_count + 1) * sizeof(*ng));
                if (!ng) return -1;
                t->groups = ng;
                grp = &t->groups[t->group_count++];
                memset(grp, 0, sizeof(*grp));
                grp->stem = stem;
            }
            if (group_append(grp, i) != 0) return -1;
        }
    }
    return 0;
}

struct trcx_table *trcx_open(const char *path, char *err, size_t errlen) {
    int fd;
    struct stat st;
    void *map;
    struct trcx_table *t;
    uint32_t version, header_size, flags;

    if (err && errlen) err[0] = '\0';
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (err) snprintf(err, errlen, "cannot open %s: %s", path, strerror(errno));
        return NULL;
    }
    if (fstat(fd, &st) < 0 || st.st_size < TRCX_HEADER_SIZE) {
        if (err) snprintf(err, errlen, "context table %s: invalid size", path);
        close(fd);
        errno = EINVAL;
        return NULL;
    }
    map = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map == MAP_FAILED) {
        if (err) snprintf(err, errlen, "cannot mmap %s: %s", path, strerror(errno));
        return NULL;
    }
    t = (struct trcx_table *)calloc(1, sizeof(*t));
    if (!t) {
        munmap(map, (size_t)st.st_size);
        return NULL;
    }
    t->base = (unsigned char *)map;
    t->len = (size_t)st.st_size;
    t->mapped = 1;
    if (memcmp(t->base, TRCX_MAGIC, 4) != 0) {
        if (err) snprintf(err, errlen, "context table %s: bad magic", path);
        goto bad;
    }
    version = rd32(t->base + 4);
    header_size = rd32(t->base + 8);
    flags = rd32(t->base + 12);
    if (version != TRCX_VERSION || header_size < TRCX_HEADER_SIZE || flags != 0) {
        if (err) snprintf(err, errlen, "context table %s: unsupported version %u", path, version);
        goto bad;
    }
    t->fc_count = rd32(t->base + 16);
    t->seapp_count = rd32(t->base + 20);
    t->type_count = rd32(t->base + 24);
    t->fc_off = rd32(t->base + 32);
    t->seapp_off = rd32(t->base + 36);
    t->type_off = rd32(t->base + 40);
    t->strings_off = rd32(t->base + 44);
    t->strings_size = rd32(t->base + 48);
    if (!range_ok(t, t->fc_off, t->fc_count * TRCX_FC_ENTRY_SIZE) ||
        !range_ok(t, t->seapp_off, t->seapp_count * TRCX_SEAPP_ENTRY_SIZE) ||
        !range_ok(t, t->type_off, t->type_count * 4) ||
        !range_ok(t, t->strings_off, t->strings_size) ||
        t->strings_size == 0 || t->base[t->strings_off + t->strings_size - 1] != '\0') {
        if (err) snprintf(err, errlen, "context table %s: corrupt section bounds", path);
        goto bad;
    }
    hex_digest(t->base + 56, 32, t->sha);
    if (build_stem_index(t) != 0) {
        if (err) snprintf(err, errlen, "context table %s: out of memory building index", path);
        goto bad;
    }
    return t;

bad:
    trcx_close(t);
    errno = EINVAL;
    return NULL;
}

void trcx_close(struct trcx_table *t) {
    uint32_t i;
    if (!t) return;
    if (t->rex && t->rex_state) {
        for (i = 0; i < t->fc_count; i++) {
            if (t->rex_state[i] == 1)
                regfree(&t->rex[i].regex);
        }
    }
    free(t->rex);
    free(t->rex_state);
    if (t->groups) {
        uint32_t g;
        for (g = 0; g < t->group_count; g++) free(t->groups[g].indices);
        free(t->groups);
    }
    free(t->nostem);
    if (t->mapped && t->base)
        munmap(t->base, t->len);
    free(t);
}

static const char *str_at(const struct trcx_table *t, uint32_t off) {
    if (off >= t->len) return "";
    return (const char *)(t->base + off);
}

static const unsigned char *fc_entry(const struct trcx_table *t, uint32_t i) {
    return t->base + t->fc_off + (size_t)i * TRCX_FC_ENTRY_SIZE;
}

static const unsigned char *seapp_entry(const struct trcx_table *t, uint32_t i) {
    return t->base + t->seapp_off + (size_t)i * TRCX_SEAPP_ENTRY_SIZE;
}

static int type_exists(const struct trcx_table *t, const char *name) {
    uint32_t lo = 0, hi = t->type_count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        const char *s = str_at(t, rd32(t->base + t->type_off + (size_t)mid * 4));
        int c = strcmp(name, s);
        if (c == 0) return 1;
        if (c < 0) hi = mid; else lo = mid + 1;
    }
    return 0;
}

void trcx_get_stats(const struct trcx_table *t, struct trcx_stats *out) {
    if (!t || !out) return;
    out->fc_count = t->fc_count;
    out->seapp_count = t->seapp_count;
    out->type_count = t->type_count;
    out->header_size = TRCX_HEADER_SIZE;
    out->strings_size = t->strings_size;
    memcpy(out->policy_sha256, t->sha, 65);
}

void trcx_normalize_path(const char *path, char *dst, size_t dstlen) {
    size_t i = 0, j = 0;
    if (!dstlen) return;
    if (!path) { dst[0] = '\0'; return; }
    /* Collapse duplicate slashes like libselinux lookup_all(). */
    while (path[i] && j + 1 < dstlen) {
        if (path[i] == '/' && i > 0 && path[i - 1] == '/') {
            i++;
            continue;
        }
        dst[j++] = path[i++];
    }
    while (j > 1 && dst[j - 1] == '/')
        j--;
    dst[j] = '\0';
}

static int spec_mode_matches(uint32_t spec_mode, unsigned int mode) {
    unsigned int want = mode & 0170000u;
    if (!spec_mode || !want) return 1;
    return spec_mode == want;
}


static int regex_literal_prefix_ok(const char *pattern, uint32_t plen,
                                   const char *path) {
    size_t pi = 0, si = 0;
    while (pi < plen) {
        char ch;
        if (pattern[pi] == '\\' && pi + 1 < plen) {
            ch = pattern[pi + 1];
            pi += 2;
        } else {
            ch = pattern[pi++];
        }
        if (path[si] != ch)
            return 0;
        si++;
    }
    return 1;
}

static int compile_regex_at(struct trcx_table *t, uint32_t i, const char *pattern,
                            regex_t **out_re) {
    size_t n = strlen(pattern);
    char *anchored = (char *)malloc(n + 3);
    int rc;
    if (!anchored) return -1;
    anchored[0] = '^';
    memcpy(anchored + 1, pattern, n);
    anchored[n + 1] = '$';
    anchored[n + 2] = '\0';
    if (!t->rex) {
        t->rex = (struct trcx_re *)calloc(t->fc_count ? t->fc_count : 1,
                                          sizeof(struct trcx_re));
        t->rex_state = (unsigned char *)calloc(t->fc_count ? t->fc_count : 1, 1);
        if (!t->rex || !t->rex_state) {
            free(anchored);
            errno = ENOMEM;
            return -1;
        }
    }
    if (t->rex_state[i] == 0) {
        rc = regcomp(&t->rex[i].regex, anchored, REG_EXTENDED | REG_NOSUB);
        t->rex_state[i] = (rc == 0) ? 1 : 2;
    }
    free(anchored);
    if (t->rex_state[i] != 1) {
        errno = EINVAL;
        return -1;
    }
    *out_re = &t->rex[i].regex;
    return 0;
}

/* Core lookup over an explicit spec callback; shared by TRCX table and text
 * file loader. Returns 1 matched (ctx out), 0 no match, -1 error. */
static int match_spec(uint32_t kind, const char *pattern, uint32_t spec_mode,
                      const char *spec_stem, unsigned int mode,
                      const char *path, const char *file_stem,
                      regex_t *compiled, int *regex_error) {
    *regex_error = 0;
    if (!spec_mode_matches(spec_mode, mode))
        return 0;
    if (spec_stem && spec_stem[0] && (!file_stem || strcmp(spec_stem, file_stem) != 0))
        return 0;
    switch (kind) {
    case TRCX_KIND_EXACT:
        return strcmp(path, pattern) == 0;
    case TRCX_KIND_PREFIX: {
        size_t blen = strlen(pattern);
        if (strncmp(path, pattern, blen) != 0) return 0;
        return path[blen] == '\0' || path[blen] == '/';
    }
    case TRCX_KIND_PREFIX_ANY: {
        size_t blen = strlen(pattern);
        return strncmp(path, pattern, blen) == 0;
    }
    case TRCX_KIND_REGEX:
        if (!compiled) {
            *regex_error = 1;
            return -1;
        }
        {
            int rc = regexec(compiled, path, 0, NULL, 0);
            if (rc == 0) return 1;
            if (rc == REG_NOMATCH) return 0;
            *regex_error = 1;
            return -1;
        }
    default:
        return 0;
    }
}

int trcx_lookup_file(struct trcx_table *t, const char *path, unsigned int mode,
                     char **out) {
    char cleaned[4096];
    char stem_buf[4096];
    char *file_stem = NULL;
    const char *p, *slash;
    uint32_t i;

    if (!t || !path || !out) { errno = EINVAL; return -1; }
    *out = NULL;
    if (!path[0]) { errno = EINVAL; return -1; }
    trcx_normalize_path(path, cleaned, sizeof(cleaned));
    if (!cleaned[0]) { errno = EINVAL; return -1; }
    /* libselinux stem: text up to the second slash of the key. We need a
     * mutable copy for strcmp only; use a small stack buffer. */
    slash = strchr(cleaned + 1, '/');
    if (slash) {
        size_t slen = (size_t)(slash - cleaned);
        if (slen < sizeof(stem_buf)) {
            memcpy(stem_buf, cleaned, slen);
            stem_buf[slen] = '\0';
            file_stem = stem_buf;
        }
    }
    p = cleaned;
    {
        const struct trcx_group *grp = NULL;
        uint32_t gi = 0, ni = t->nostem_count;
        if (file_stem) {
            for (i = 0; i < t->group_count; i++) {
                if (strcmp(t->groups[i].stem, file_stem) == 0) {
                    grp = &t->groups[i];
                    gi = grp->count;
                    break;
                }
            }
        }
        while (gi > 0 || ni > 0) {
            uint32_t idx;
            if (gi > 0 && (ni == 0 || grp->indices[gi - 1] > t->nostem[ni - 1]))
                idx = grp->indices[--gi];
            else
                idx = t->nostem[--ni];
            const unsigned char *e = fc_entry(t, idx);
        uint32_t poff = rd32(e + 0);
        uint32_t coff = rd32(e + 4);
        uint32_t spec_mode = rd32(e + 8);
        uint32_t flags = rd32(e + 12);
        uint32_t prefix_len = rd32(e + 16);
        uint32_t stemoff = rd32(e + 20);
        uint32_t kind = flags & TRCX_KIND_MASK;
        const char *pattern = str_at(t, poff);
        const char *spec_stem = str_at(t, stemoff);
        const char *ctx = str_at(t, coff);
        regex_t *re = NULL;
        int rerr = 0;
        int m;

        if (kind == TRCX_KIND_REGEX) {
            /* Cheap prefilters before lazy regex compilation. */
            if (!spec_mode_matches(spec_mode, mode)) continue;
            if (spec_stem[0] && (!file_stem || strcmp(spec_stem, file_stem) != 0)) continue;
            if (prefix_len && !regex_literal_prefix_ok(pattern, prefix_len, p)) continue;
            if (compile_regex_at(t, idx, pattern, &re) != 0)
                return -1;
        }
        m = match_spec(kind, pattern, spec_mode, spec_stem, mode, p,
                       file_stem, re, &rerr);
        if (rerr) { errno = EINVAL; return -1; }
        if (m == 1) {
            if (strcmp(ctx, "<<none>>") == 0) { errno = ENOENT; return -1; }
            *out = strdup(ctx);
            if (!*out) { errno = ENOMEM; return -1; }
            return 0;
        }
        }
    }
    errno = ENOENT;
    return -1;
}

int trcx_is_app_data_path(const char *path) {
    if (!path) return 0;
    if (strncmp(path, "/data/data/", 11) == 0) return 1;
    if (strncmp(path, "/data/user/", 11) == 0) return 1;
    if (strncmp(path, "/data/user_de/", 14) == 0) return 1;
    if (strncmp(path, "/data/misc_ce/", 14) == 0) return 1;
    if (strncmp(path, "/data/misc_de/", 14) == 0) return 1;
    return 0;
}

int trcx_extract_app_pkg(const char *path, char *buf, size_t buflen) {
    const char *rest = NULL;
    if (!path || !buf || buflen == 0) return -1;
    if (strncmp(path, "/data/data/", 11) == 0) {
        rest = path + 11;
    } else if (strncmp(path, "/data/user/", 11) == 0 ||
               strncmp(path, "/data/user_de/", 14) == 0) {
        rest = strchr(path + (path[9] == '_' ? 14 : 11), '/');
        if (!rest) return -1;
        rest++;
    } else if (strncmp(path, "/data/misc_ce/", 14) == 0 ||
               strncmp(path, "/data/misc_de/", 14) == 0) {
        const char *p = path + 14;
        while (isdigit((unsigned char)*p)) p++;
        if (*p != '/') return -1;
        p++;
        if (strncmp(p, "sdksandbox/", 11) != 0) return -1;
        rest = p + 11;
    } else {
        return -1;
    }
    {
        const char *end = strchr(rest, '/');
        size_t n = end ? (size_t)(end - rest) : strlen(rest);
        if (n == 0 || n >= buflen) return -1;
        memcpy(buf, rest, n);
        buf[n] = '\0';
        return 0;
    }
}

static const char *pw_name_for_uid(uid_t uid) {
    switch (uid) {
    case 0: return "root";
    case 1000: return "system";
    case 1001: return "radio";
    case 1002: return "bluetooth";
    case 1027: return "nfc";
    case 1037: return "shared_relro";
    case 1053: return "webview_zygote";
    case 1068: return "secure_element";
    case 1073: return "network_stack";
    case 2000: return "shell";
    default: return NULL;
    }
}

static int parse_seinfo(const char *seinfo, char *base, size_t baselen,
                        int *target_sdk, int *is_priv, int *is_eph,
                        int *from_runas) {
    const char *colon = seinfo ? strchr(seinfo, ':') : NULL;
    const char *ts;
    size_t n = colon ? (size_t)(colon - seinfo) : (seinfo ? strlen(seinfo) : 0);
    if (base && baselen) {
        if (n >= baselen) return -1;
        if (seinfo) memcpy(base, seinfo, n);
        base[n] = '\0';
    }
    *target_sdk = 0;
    *is_priv = 0;
    *is_eph = 0;
    *from_runas = 0;
    if (!seinfo) return 0;
    *is_priv = strstr(seinfo, ":privapp") != NULL;
    *is_eph = strstr(seinfo, ":ephemeralapp") != NULL;
    *from_runas = strstr(seinfo, ":fromRunAs") != NULL;
    ts = strstr(seinfo, ":targetSdkVersion=");
    if (ts) {
        char *end = NULL;
        long v;
        ts += strlen(":targetSdkVersion=");
        v = strtol(ts, &end, 10);
        if (end == ts || (*end != '\0' && *end != ':') || v < 0 || v > 0x7fffffffL)
            return -1;
        *target_sdk = (int)v;
    }
    return 0;
}

static int build_context(const char *type, const char *role, const char *level,
                         char **out) {
    size_t n = strlen(type) + strlen(level) + strlen(role) + 8;
    char *buf = (char *)malloc(n);
    if (!buf) { errno = ENOMEM; return -1; }
    snprintf(buf, n, "u:%s:%s:%s", role, type, level);
    *out = buf;
    return 0;
}

int trcx_resolve_seapp(struct trcx_table *t, int kind, uid_t uid,
                       const char *seinfo, const char *pkgname, char **out) {
    char base[256];
    int target_sdk, is_priv, is_eph, from_runas;
    uid_t userid, appid;
    const char *username;
    uint32_t i;

    if (!t || !out) { errno = EINVAL; return -1; }
    *out = NULL;
    if (kind != TRCX_SEAPP_KIND_DOMAIN && kind != TRCX_SEAPP_KIND_TYPE) {
        errno = EINVAL;
        return -1;
    }
    if (parse_seinfo(seinfo, base, sizeof(base), &target_sdk, &is_priv,
                     &is_eph, &from_runas) < 0) {
        errno = EINVAL;
        return -1;
    }
    userid = uid / 100000;
    appid = uid % 100000;
    if (appid < 10000) {
        username = pw_name_for_uid(appid);
        if (!username) { errno = ENOENT; return -1; }
    } else if (appid < 20000) {
        username = "_app";
        appid -= 10000;
    } else if (appid < 90000) {
        username = "_sdksandbox";
        appid -= 20000;
    } else {
        username = "_isolated";
        appid -= 90000;
    }
    if (appid >= 65536 || userid >= 65536) {
        errno = EINVAL;
        return -1;
    }
    for (i = 0; i < t->seapp_count; i++) {
        const unsigned char *e = seapp_entry(t, i);
        uint32_t flags = rd32(e + 0);
        int32_t min_sdk = (int32_t)rd32(e + 4);
        const char *user = str_at(t, rd32(e + 8));
        const char *sinfo = str_at(t, rd32(e + 12));
        const char *name = str_at(t, rd32(e + 16));
        const char *domain = str_at(t, rd32(e + 20));
        const char *type = str_at(t, rd32(e + 24));
        const char *level = str_at(t, rd32(e + 28));
        uint32_t level_from = rd32(e + 32);
        char computed[255];
        const char *use_level = level;

        if ((flags & TRCX_SEAPP_SYSTEM_SERVER) != 0) continue;
        if ((flags & TRCX_SEAPP_EPHEMERAL_SET) &&
            (((flags & TRCX_SEAPP_EPHEMERAL) != 0) != (is_eph != 0))) continue;
        if (flags & TRCX_SEAPP_USER_SET) {
            if (flags & TRCX_SEAPP_USER_PREFIX) {
                if (strncasecmp(username, user, strlen(user)) != 0) continue;
            } else if (strcasecmp(username, user) != 0) continue;
        }
        if (flags & TRCX_SEAPP_SEINFO_SET) {
            if (strcasecmp(base, sinfo) != 0) continue;
        }
        if (flags & TRCX_SEAPP_NAME_SET) {
            if (!pkgname) continue;
            if (flags & TRCX_SEAPP_NAME_PREFIX) {
                if (strncasecmp(pkgname, name, strlen(name)) != 0) continue;
            } else if (strcasecmp(pkgname, name) != 0) continue;
        }
        if ((flags & TRCX_SEAPP_PRIV_SET) &&
            (((flags & TRCX_SEAPP_PRIV) != 0) != (is_priv != 0))) continue;
        /* These Android 14 selectors are only true for special process kinds
         * not modeled by the generic app resolver; never match them. */
        if ((flags & TRCX_SEAPP_ISO_COMPUTE_SET) ||
            (flags & TRCX_SEAPP_SDK_NEXT_SET)) continue;
        if (min_sdk > target_sdk) continue;
        if (((flags & TRCX_SEAPP_FROM_RUNAS) != 0) != (from_runas != 0)) continue;
        if (kind == TRCX_SEAPP_KIND_TYPE && !type[0]) continue;
        if (kind == TRCX_SEAPP_KIND_DOMAIN && !domain[0]) continue;

        if (level_from == 1) {
            snprintf(computed, sizeof(computed), "s0:c%u,c%u",
                     (unsigned)(appid & 0xff),
                     (unsigned)(256 + ((appid >> 8) & 0xff)));
            use_level = computed;
        } else if (level_from == 2) {
            snprintf(computed, sizeof(computed), "s0:c%u,c%u",
                     (unsigned)(512 + (userid & 0xff)),
                     (unsigned)(768 + ((userid >> 8) & 0xff)));
            use_level = computed;
        } else if (level_from == 3) {
            snprintf(computed, sizeof(computed), "s0:c%u,c%u,c%u,c%u",
                     (unsigned)(appid & 0xff),
                     (unsigned)(256 + ((appid >> 8) & 0xff)),
                     (unsigned)(512 + (userid & 0xff)),
                     (unsigned)(768 + ((userid >> 8) & 0xff)));
            use_level = computed;
        } else if (level_from == 0 && !use_level[0]) {
            use_level = "s0";
        }
        if (kind == TRCX_SEAPP_KIND_TYPE)
            return build_context(type, "object_r", use_level, out);
        return build_context(domain, "r", use_level, out);
    }
    errno = ENOENT;
    return -1;
}

int trcx_context_file(struct trcx_table *t, const char *path, unsigned int mode,
                      uid_t uid, const char *seinfo, const char *pkgname,
                      char **out) {
    (void)pkgname;
    char cleaned[4096];
    char pkg[256];
    char *ctx = NULL;
    char *override = NULL;
    if (!t || !path || !out) { errno = EINVAL; return -1; }
    *out = NULL;
    trcx_normalize_path(path, cleaned, sizeof(cleaned));
    if (trcx_lookup_file(t, cleaned, mode, &ctx) != 0)
        return -1;
    if (trcx_is_app_data_path(cleaned)) {
        if (trcx_extract_app_pkg(cleaned, pkg, sizeof(pkg)) == 0) {
            if (trcx_resolve_seapp(t, TRCX_SEAPP_KIND_TYPE, uid, seinfo,
                                   pkg, &override) == 0) {
                free(ctx);
                *out = override;
                return 0;
            }
        }
    }
    *out = ctx;
    return 0;
}

static int validate_level(const char *level) {
    const char *p = level;
    if (!p || *p != 's' || !isdigit((unsigned char)p[1])) return -1;
    p++;
    while (isdigit((unsigned char)*p)) p++;
    if (*p == '-') {
        p++;
        if (*p != 's' || !isdigit((unsigned char)p[1])) return -1;
        p++;
        while (isdigit((unsigned char)*p)) p++;
    }
    if (*p == ':') {
        p++;
        for (;;) {
            if (*p != 'c') return -1;
            p++;
            if (!isdigit((unsigned char)*p)) return -1;
            while (isdigit((unsigned char)*p)) p++;
            if (*p == '.') {
                p++;
                if (*p != 'c') return -1;
                p++;
                if (!isdigit((unsigned char)*p)) return -1;
                while (isdigit((unsigned char)*p)) p++;
            }
            if (*p == ',') { p++; continue; }
            break;
        }
    }
    return *p == '\0' ? 0 : -1;
}

int trcx_validate_context(struct trcx_table *t, const char *ctx) {
    char buf[512];
    char *user, *role, *type, *level;
    if (!t || !ctx || strlen(ctx) >= sizeof(buf)) { errno = EINVAL; return -1; }
    strcpy(buf, ctx);
    user = buf;
    role = strchr(user, ':');
    if (!role) { errno = EINVAL; return -1; }
    *role++ = '\0';
    type = strchr(role, ':');
    if (!type) { errno = EINVAL; return -1; }
    *type++ = '\0';
    level = strchr(type, ':');
    if (!level) { errno = EINVAL; return -1; }
    *level++ = '\0';
    if (!user[0] || !role[0] || !type[0] || !level[0]) {
        errno = EINVAL;
        return -1;
    }
    if (!type_exists(t, type) || validate_level(level) < 0) {
        errno = EINVAL;
        return -1;
    }
    return 0;
}

int trcx_mode_from_type(const char *s, unsigned int *out) {
    if (!s || !out) return -1;
    if (strcmp(s, "file") == 0 || strcmp(s, "--") == 0) *out = 0100000;
    else if (strcmp(s, "dir") == 0 || strcmp(s, "-d") == 0) *out = 0040000;
    else if (strcmp(s, "symlink") == 0 || strcmp(s, "-l") == 0) *out = 0120000;
    else if (strcmp(s, "char") == 0 || strcmp(s, "-c") == 0) *out = 0020000;
    else if (strcmp(s, "block") == 0 || strcmp(s, "-b") == 0) *out = 0060000;
    else if (strcmp(s, "fifo") == 0 || strcmp(s, "-p") == 0) *out = 0010000;
    else if (strcmp(s, "socket") == 0 || strcmp(s, "-s") == 0) *out = 0140000;
    else return -1;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Plain text file_contexts loader for explicit selabel handles        */
/* ------------------------------------------------------------------ */

struct tspec {
    uint32_t kind;
    uint32_t mode;
    char *pattern;
    char *ctx;
    char *stem;
    regex_t regex;
    int regex_state; /* 0 pending, 1 ok, 2 failed */
};

struct trcx_textset {
    struct tspec *specs;
    size_t count, cap;
};

static int spec_has_meta_text(const char *p) {
    while (*p) {
        switch (*p) {
        case '.': case '^': case '$': case '?': case '*':
        case '+': case '|': case '[': case '(': case '{':
            return 1;
        case '\\':
            if (p[1]) p++;
            break;
        default:
            break;
        }
        p++;
    }
    return 0;
}

static char *unescape_text(const char *p) {
    size_t n = strlen(p);
    char *out = (char *)malloc(n + 1);
    char *d = out;
    if (!out) return NULL;
    while (*p) {
        if (*p == '\\' && p[1]) { *d++ = p[1]; p += 2; }
        else *d++ = *p++;
    }
    *d = '\0';
    return out;
}

/* Translate the PCRE shorthands used by AOSP file_contexts to POSIX ERE. */
static char *translate_ere_text(const char *p) {
    size_t cap = strlen(p) * 8 + 1, n = 0;
    char *out = (char *)malloc(cap);
    if (!out) return NULL;
    while (*p) {
        if (p[0] == '\\' && p[1] == 'd') {
            memcpy(out + n, "[0-9]", 5); n += 5; p += 2;
        } else if (p[0] == '\\' && p[1] == 's') {
            memcpy(out + n, "[[:space:]]", 11); n += 11; p += 2;
        } else if (p[0] == '\\' && p[1]) {
            out[n++] = *p++; out[n++] = *p++;
        } else {
            out[n++] = *p++;
        }
    }
    out[n] = '\0';
    return out;
}

static char *stem_from_spec_text(const char *p) {
    const char *slash = strchr(p + 1, '/');
    const char *q;
    char *st;
    if (!slash) return strdup("");
    for (q = p; q < slash; q++) {
        if (strchr(".^$?*+|[({", *q))
            return strdup("");
    }
    st = (char *)malloc((size_t)(slash - p) + 1);
    if (!st) return NULL;
    memcpy(st, p, (size_t)(slash - p));
    st[slash - p] = '\0';
    return st;
}

static int text_spec_type(const char *s, uint32_t *mode) {
    if (strcmp(s, "--") == 0) *mode = 0100000;
    else if (strcmp(s, "-d") == 0) *mode = 0040000;
    else if (strcmp(s, "-l") == 0) *mode = 0120000;
    else if (strcmp(s, "-c") == 0) *mode = 0020000;
    else if (strcmp(s, "-b") == 0) *mode = 0060000;
    else if (strcmp(s, "-p") == 0) *mode = 0010000;
    else if (strcmp(s, "-s") == 0) *mode = 0140000;
    else return -1;
    return 0;
}

static void textset_close_internal(struct trcx_textset *ts) {
    size_t i;
    if (!ts) return;
    for (i = 0; i < ts->count; i++) {
        if (ts->specs[i].regex_state == 1)
            regfree(&ts->specs[i].regex);
        free(ts->specs[i].pattern);
        free(ts->specs[i].ctx);
        free(ts->specs[i].stem);
    }
    free(ts->specs);
    free(ts);
}

void trcx_textset_close(struct trcx_textset *ts) { textset_close_internal(ts); }

struct trcx_textset *trcx_textset_open(const char *path, char *err, size_t errlen) {
    FILE *f;
    char line[8192];
    struct trcx_textset *ts;
    size_t i, n_meta = 0, n_exact = 0;

    if (err && errlen) err[0] = '\0';
    f = fopen(path, "r");
    if (!f) {
        if (err) snprintf(err, errlen, "%s: %s", path, strerror(errno));
        return NULL;
    }
    ts = (struct trcx_textset *)calloc(1, sizeof(*ts));
    if (!ts) { fclose(f); errno = ENOMEM; return NULL; }
    while (fgets(line, sizeof(line), f)) {
        char *p = line, *hash, *tok1, *tok2, *tok3, *save = NULL;
        struct tspec sp;
        memset(&sp, 0, sizeof(sp));
        hash = strchr(line, '#');
        if (hash) *hash = '\0';
        while (isspace((unsigned char)*p)) p++;
        if (!*p) continue;
        tok1 = strtok_r(p, " \t\r\n", &save);
        if (!tok1) continue;
        tok2 = strtok_r(NULL, " \t\r\n", &save);
        if (!tok2) {
            if (err) snprintf(err, errlen, "%s: line missing fields", path);
            goto bad;
        }
        tok3 = strtok_r(NULL, " \t\r\n", &save);
        if (tok3) {
            if (text_spec_type(tok2, &sp.mode) < 0) {
                if (err) snprintf(err, errlen, "%s: invalid file type %s", path, tok2);
                goto bad;
            }
            sp.ctx = strdup(tok3);
        } else {
            sp.mode = 0;
            sp.ctx = strdup(tok2);
        }
        if (!sp.ctx) goto bad;
        if (!spec_has_meta_text(tok1)) {
            sp.kind = TRCX_KIND_EXACT;
            sp.pattern = unescape_text(tok1);
        } else {
            size_t n = strlen(tok1);
            int is_prefix = 0;
            if (n > 6 && strcmp(tok1 + n - 6, "(/.*)?") == 0) {
                char *base = (char *)malloc(n - 5);
                if (!base) goto bad;
                memcpy(base, tok1, n - 6);
                base[n - 6] = '\0';
                if (!spec_has_meta_text(base)) {
                    is_prefix = 1;
                    sp.kind = TRCX_KIND_PREFIX;
                    sp.pattern = unescape_text(base);
                }
                free(base);
            }
            if (!is_prefix && n > 5 && strcmp(tok1 + n - 5, "(.*)?") == 0) {
                char *base = (char *)malloc(n - 4);
                if (!base) goto bad;
                memcpy(base, tok1, n - 5);
                base[n - 5] = '\0';
                if (!spec_has_meta_text(base)) {
                    is_prefix = 1;
                    sp.kind = TRCX_KIND_PREFIX_ANY;
                    sp.pattern = unescape_text(base);
                }
                free(base);
            }
            if (!is_prefix) {
                sp.kind = TRCX_KIND_REGEX;
                sp.pattern = translate_ere_text(tok1);
            }
        }
        if (!sp.pattern || !sp.ctx) goto bad;
        sp.stem = stem_from_spec_text(tok1);
        if (!sp.stem) goto bad;
        if (ts->count == ts->cap) {
            size_t nc = ts->cap ? ts->cap * 2 : 64;
            struct tspec *ns = (struct tspec *)realloc(ts->specs, nc * sizeof(*ns));
            if (!ns) goto bad;
            ts->specs = ns;
            ts->cap = nc;
        }
        ts->specs[ts->count++] = sp;
        if (sp.kind == TRCX_KIND_EXACT) n_exact++; else n_meta++;
    }
    fclose(f);
    /* libselinux sort_specs(): meta specs first (file order), exact specs
     * after (file order). */
    if (ts->count > 1) {
        struct tspec *sorted = (struct tspec *)calloc(ts->count, sizeof(*sorted));
        size_t mi = 0, ei = n_meta;
        if (!sorted) goto bad2;
        for (i = 0; i < ts->count; i++) {
            if (ts->specs[i].kind == TRCX_KIND_EXACT)
                sorted[ei++] = ts->specs[i];
            else
                sorted[mi++] = ts->specs[i];
        }
        free(ts->specs);
        ts->specs = sorted;
    }
    (void)n_exact;
    return ts;

bad:
    textset_close_internal(ts);
    fclose(f);
    errno = EINVAL;
    return NULL;
bad2:
    textset_close_internal(ts);
    errno = ENOMEM;
    return NULL;
}

int trcx_textset_lookup(struct trcx_textset *ts, const char *path,
                        unsigned int mode, char **out) {
    char cleaned[4096];
    char stem_buf[4096];
    const char *file_stem = NULL;
    const char *slash;
    size_t i;
    if (!ts || !path || !out) { errno = EINVAL; return -1; }
    *out = NULL;
    if (!path[0]) { errno = EINVAL; return -1; }
    trcx_normalize_path(path, cleaned, sizeof(cleaned));
    slash = strchr(cleaned + 1, '/');
    if (slash) {
        size_t n = (size_t)(slash - cleaned);
        if (n >= sizeof(stem_buf)) { errno = ENAMETOOLONG; return -1; }
        memcpy(stem_buf, cleaned, n);
        stem_buf[n] = '\0';
        file_stem = stem_buf;
    }
    for (i = ts->count; i > 0; i--) {
        struct tspec *sp = &ts->specs[i - 1];
        regex_t *re = NULL;
        int rerr = 0;
        int m;
        if (sp->kind == TRCX_KIND_REGEX) {
            if (sp->regex_state == 0) {
                size_t n = strlen(sp->pattern);
                char *anchored = (char *)malloc(n + 3);
                int rc;
                if (!anchored) { errno = ENOMEM; return -1; }
                anchored[0] = '^';
                memcpy(anchored + 1, sp->pattern, n);
                anchored[n + 1] = '$';
                anchored[n + 2] = '\0';
                rc = regcomp(&sp->regex, anchored, REG_EXTENDED | REG_NOSUB);
                free(anchored);
                sp->regex_state = (rc == 0) ? 1 : 2;
            }
            if (sp->regex_state != 1) { errno = EINVAL; return -1; }
            re = &sp->regex;
        }
        m = match_spec(sp->kind, sp->pattern, sp->mode,
                       sp->stem && sp->stem[0] ? sp->stem : NULL,
                       mode, cleaned, file_stem, re, &rerr);
        if (rerr) { errno = EINVAL; return -1; }
        if (m == 1) {
            if (strcmp(sp->ctx, "<<none>>") == 0) { errno = ENOENT; return -1; }
            *out = strdup(sp->ctx);
            return *out ? 0 : -1;
        }
    }
    errno = ENOENT;
    return -1;
}

int trcx_textset_partial_match(struct trcx_textset *ts, const char *key) {
    /* Conservative approximation used by restorecon optimization: true if any
     * literal/prefix/regex could match a path extending key. */
    size_t i;
    if (!ts || !key) return 0;
    for (i = 0; i < ts->count; i++) {
        struct tspec *sp = &ts->specs[i];
        if (sp->kind == TRCX_KIND_EXACT) {
            if (strncmp(sp->pattern, key, strlen(key)) == 0) return 1;
        } else if (sp->kind == TRCX_KIND_PREFIX || sp->kind == TRCX_KIND_PREFIX_ANY) {
            size_t n = strlen(key);
            if (strncmp(sp->pattern, key, n) == 0 ||
                (strlen(sp->pattern) < n && strncmp(key, sp->pattern, strlen(sp->pattern)) == 0))
                return 1;
        } else {
            /* Regex: check its literal prefix up to a meta char / whole
             * pattern as a cheap possibility test. */
            size_t n = strlen(key), j = 0;
            while (sp->pattern[j] && j < n &&
                   !strchr(".^$?*+|[({", sp->pattern[j]))
                j++;
            if (j == 0) return 1;
            if (strncmp(sp->pattern, key, j) == 0) return 1;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* TRDC/1 precomputed decision table                                   */
/* ------------------------------------------------------------------ */

struct trdc_table {
    unsigned char *base;
    size_t len;
    int mapped;
    uint32_t domain_count, type_count, class_count, entry_count, perm_count;
    uint32_t domains_off, types_off, classes_off, perms_off, entries_off;
    uint32_t strings_off, strings_size;
    char sha[65];
};

struct trdc_table *trdc_open(const char *path, char *err, size_t errlen) {
    int fd;
    struct stat st;
    void *map;
    struct trdc_table *t;
    uint32_t version, hsize;

    if (err && errlen) err[0] = '\0';
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (err) snprintf(err, errlen, "cannot open %s: %s", path, strerror(errno));
        return NULL;
    }
    if (fstat(fd, &st) < 0 || st.st_size < 104) {
        if (err) snprintf(err, errlen, "decision table %s: invalid size", path);
        close(fd);
        errno = EINVAL;
        return NULL;
    }
    map = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map == MAP_FAILED) {
        if (err) snprintf(err, errlen, "cannot mmap %s: %s", path, strerror(errno));
        return NULL;
    }
    t = (struct trdc_table *)calloc(1, sizeof(*t));
    if (!t) { munmap(map, (size_t)st.st_size); return NULL; }
    t->base = (unsigned char *)map;
    t->len = (size_t)st.st_size;
    t->mapped = 1;
    if (memcmp(t->base, "TRDC", 4) != 0) {
        if (err) snprintf(err, errlen, "decision table %s: bad magic", path);
        goto bad;
    }
    version = rd32(t->base + 4);
    hsize = rd32(t->base + 8);
    if (version != 1 || hsize != 104) {
        if (err) snprintf(err, errlen, "decision table %s: unsupported version %u", path, version);
        goto bad;
    }
    t->domain_count = rd32(t->base + 12);
    t->type_count = rd32(t->base + 16);
    t->class_count = rd32(t->base + 20);
    t->entry_count = rd32(t->base + 24);
    t->perm_count = rd32(t->base + 28);
    t->domains_off = rd32(t->base + 32);
    t->types_off = rd32(t->base + 36);
    t->classes_off = rd32(t->base + 40);
    t->perms_off = rd32(t->base + 44);
    t->entries_off = rd32(t->base + 48);
    t->strings_off = rd32(t->base + 52);
    t->strings_size = rd32(t->base + 56);
    if (t->entry_count != t->domain_count * t->type_count * t->class_count ||
        !range_ok_raw(t->base, t->len, t->domains_off, t->domain_count * 4) ||
        !range_ok_raw(t->base, t->len, t->types_off, t->type_count * 8) ||
        !range_ok_raw(t->base, t->len, t->classes_off, t->class_count * 12) ||
        !range_ok_raw(t->base, t->len, t->perms_off, t->perm_count * 8) ||
        !range_ok_raw(t->base, t->len, t->entries_off, t->entry_count * 4) ||
        !range_ok_raw(t->base, t->len, t->strings_off, t->strings_size) ||
        t->strings_size == 0 || t->base[t->strings_off + t->strings_size - 1] != '\0') {
        if (err) snprintf(err, errlen, "decision table %s: corrupt section bounds", path);
        goto bad;
    }
    hex_digest(t->base + 64, 32, t->sha);
    return t;
bad:
    trdc_close(t);
    errno = EINVAL;
    return NULL;
}

void trdc_close(struct trdc_table *t) {
    if (!t) return;
    if (t->mapped && t->base) munmap(t->base, t->len);
    free(t);
}

void trdc_get_stats(const struct trdc_table *t, struct trdc_stats *out) {
    if (!t || !out) return;
    out->domains = t->domain_count;
    out->types = t->type_count;
    out->classes = t->class_count;
    out->entries = t->entry_count;
    out->perms = t->perm_count;
    memcpy(out->policy_sha256, t->sha, 65);
}

static const char *trdc_str(const struct trdc_table *t, uint32_t off) {
    if (off >= t->len) return "";
    return (const char *)(t->base + off);
}

/* Split "u:role:type[:level]" -> type and level substrings (in-place copy). */
static int split_context(const char *ctx, char *type, size_t typelen,
                         char *level, size_t levellen) {
    const char *p = ctx;
    int field = 0;
    const char *tstart = NULL, *lstart = NULL;
    size_t tlen = 0, llen = 0;
    if (!ctx) return -1;
    while (*p) {
        if (*p == ':') {
            if (field == 1) {
                tstart = p + 1;
            } else if (field == 2) {
                tlen = (size_t)(p - tstart);
                lstart = p + 1;
            }
            field++;
        }
        p++;
    }
    if (field < 3 || !tstart || !lstart) return -1;
    llen = (size_t)(p - lstart);
    if (tlen == 0 || tlen >= typelen || llen == 0 || llen >= levellen) return -1;
    memcpy(type, tstart, tlen);
    type[tlen] = '\0';
    memcpy(level, lstart, llen);
    level[llen] = '\0';
    return 0;
}

int trdc_decide(struct trdc_table *t, const char *scon, const char *tcon,
                const char *klass, const char *perm) {
    char stype[256], slevel[256], ttype[256], tlevel[256];
    uint32_t dom_idx, type_idx, class_idx, perm_idx, i;
    uint32_t perm_start = 0, perm_count = 0, type_flags = 0, mask;
    int found;

    if (!t || !scon || !tcon || !klass || !perm) {
        errno = EINVAL;
        return -1;
    }
    if (split_context(scon, stype, sizeof(stype), slevel, sizeof(slevel)) != 0 ||
        split_context(tcon, ttype, sizeof(ttype), tlevel, sizeof(tlevel)) != 0) {
        errno = EINVAL;
        return -1;
    }
    found = 0;
    dom_idx = 0;
    for (i = 0; i < t->domain_count; i++) {
        const char *d = trdc_str(t, rd32(t->base + t->domains_off + (size_t)i * 4));
        if (strcmp(d, stype) == 0) { dom_idx = i; found = 1; break; }
    }
    if (!found) { errno = EOPNOTSUPP; return -1; }
    /* target types sorted by name */
    {
        uint32_t lo = 0, hi = t->type_count;
        found = 0;
        type_idx = 0;
        while (lo < hi) {
            uint32_t mid = lo + (hi - lo) / 2;
            const unsigned char *te = t->base + t->types_off + (size_t)mid * 8;
            const char *tn = trdc_str(t, rd32(te));
            int c = strcmp(ttype, tn);
            if (c == 0) {
                type_idx = mid;
                type_flags = rd32(te + 4);
                found = 1;
                break;
            }
            if (c < 0) hi = mid; else lo = mid + 1;
        }
    }
    if (!found) { errno = EOPNOTSUPP; return -1; }
    if ((type_flags & 1u) && strcmp(slevel, tlevel) != 0) {
        errno = EOPNOTSUPP;
        return -1;
    }
    found = 0;
    class_idx = 0;
    for (i = 0; i < t->class_count; i++) {
        const unsigned char *ce = t->base + t->classes_off + (size_t)i * 12;
        const char *cn = trdc_str(t, rd32(ce));
        if (strcmp(cn, klass) == 0) {
            class_idx = i;
            perm_start = rd32(ce + 4);
            perm_count = rd32(ce + 8);
            found = 1;
            break;
        }
    }
    if (!found) { errno = EOPNOTSUPP; return -1; }
    found = 0;
    perm_idx = 0;
    for (i = 0; i < perm_count; i++) {
        const unsigned char *pe = t->base + t->perms_off +
                                  (size_t)(perm_start + i) * 8;
        const char *pn = trdc_str(t, rd32(pe));
        if (strcmp(pn, perm) == 0) {
            perm_idx = rd32(pe + 4);
            found = 1;
            break;
        }
    }
    if (!found) { errno = EOPNOTSUPP; return -1; }
    mask = rd32(t->base + t->entries_off +
                (size_t)((dom_idx * t->type_count + type_idx) * t->class_count + class_idx) * 4);
    return (perm_idx < 32 && (mask & (1u << perm_idx))) ? 1 : 0;
}
