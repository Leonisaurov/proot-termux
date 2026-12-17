/* selinux-shim.c — opt-in simulated libselinux/libandroid-selinux preload for
 * the Termux Runtime fast backend (--profile android --selinux simulated).
 *
 * It answers common libselinux interfaces (label/context queries, selabel_FILE,
 * matchpathcon, security_check_context, is_selinux_enabled, getenforce) from
 * the precomputed AOSP TRCX/1 table. All responses are a userspace simulation:
 * no host or guest kernel SELinux state is read or modified, and no
 * security.selinux xattr is written. Relabel operations update a private
 * state file (TERMUX_SELINUX_STATE) only.
 *
 * This library is compiled for Bionic (Android ABI) so it can be preloaded
 * into Termux binaries that link libandroid-selinux.so.
 */
#include "termux-context-core.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#define SELABEL_CTX_FILE 0
#define SELABEL_OPT_PATH 3

struct selinux_opt {
    int type;
    const char *value;
};

struct selabel_handle {
    int custom;
    struct trcx_textset *ts;
};

static struct trcx_table *g_table;
static struct trdc_table *g_decisions;
static int g_init_done;
static int g_enabled;
static char g_current_ctx[512];
static char g_state_path[2048];
static uid_t g_uid = TRCX_APP_UID_DEFAULT;
static char g_seinfo[256] = "default:targetSdkVersion=28";
static char g_pkg[256] = "com.termux";
/* Physical Android apps cannot read selinuxfs (security_getenforce() returns
 * -1 with errno unchanged), so the default matches the device; tests or
 * callers that need the simulated enforcing flag can set
 * TERMUX_SELINUX_ENFORCE=1. */
static int g_enforce = -1;

struct ov_entry {
    char *path;
    char *ctx;
};
static struct ov_entry *g_ov;
static size_t g_ov_n, g_ov_cap;
static int g_ov_loaded;

static void ov_clear(void) {
    size_t i;
    for (i = 0; i < g_ov_n; i++) {
        free(g_ov[i].path);
        free(g_ov[i].ctx);
    }
    free(g_ov);
    g_ov = NULL;
    g_ov_n = g_ov_cap = 0;
    g_ov_loaded = 0;
}

static char *dupstr(const char *s) {
    size_t n = strlen(s) + 1;
    char *p = (char *)malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

static void ov_put(const char *path, const char *ctx) {
    size_t i;
    for (i = 0; i < g_ov_n; i++) {
        if (strcmp(g_ov[i].path, path) == 0) {
            char *nc = dupstr(ctx);
            if (nc) { free(g_ov[i].ctx); g_ov[i].ctx = nc; }
            return;
        }
    }
    if (g_ov_n == g_ov_cap) {
        size_t nc = g_ov_cap ? g_ov_cap * 2 : 32;
        struct ov_entry *ne = (struct ov_entry *)realloc(g_ov, nc * sizeof(*ne));
        if (!ne) return;
        g_ov = ne;
        g_ov_cap = nc;
    }
    g_ov[g_ov_n].path = dupstr(path);
    g_ov[g_ov_n].ctx = dupstr(ctx);
    if (!g_ov[g_ov_n].path || !g_ov[g_ov_n].ctx) return;
    g_ov_n++;
}

static const char *ov_get(const char *path) {
    size_t i;
    for (i = 0; i < g_ov_n; i++)
        if (strcmp(g_ov[i].path, path) == 0) return g_ov[i].ctx;
    return NULL;
}

static void ov_load(void) {
    FILE *f;
    char line[8192];
    if (g_ov_loaded) return;
    g_ov_loaded = 1;
    if (!g_state_path[0]) return;
    f = fopen(g_state_path, "r");
    if (!f) return;
    while (fgets(line, sizeof(line), f)) {
        char *tab;
        size_t n = strlen(line);
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = '\0';
        tab = strchr(line, '\t');
        if (!tab) continue;
        *tab++ = '\0';
        ov_put(line, tab);
    }
    fclose(f);
}

static int ov_save(void) {
    char tmp[2100];
    FILE *f;
    size_t i;
    int fd;
    if (!g_state_path[0]) return 0;
    snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", g_state_path, (long)getpid());
    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return -1;
    f = fdopen(fd, "w");
    if (!f) { close(fd); unlink(tmp); return -1; }
    for (i = 0; i < g_ov_n; i++)
        fprintf(f, "%s\t%s\n", g_ov[i].path, g_ov[i].ctx);
    if (fclose(f) != 0) { unlink(tmp); return -1; }
    if (rename(tmp, g_state_path) != 0) { unlink(tmp); return -1; }
    return 0;
}

static void init_once(void) {
    const char *mode, *path, *v;
    char err[256];
    if (g_init_done) return;
    g_init_done = 1;
    mode = getenv("TERMUX_SELINUX_MODE");
    if (!mode || strcmp(mode, "simulated") != 0)
        return;
    path = getenv("TERMUX_SELINUX_CONTEXTS");
    if (!path) return;
    g_table = trcx_open(path, err, sizeof(err));
    if (!g_table) return;
    v = getenv("TERMUX_SELINUX_APP_UID");
    if (v && *v) g_uid = (uid_t)strtoul(v, NULL, 10);
    v = getenv("TERMUX_SELINUX_SEINFO");
    if (v && *v) snprintf(g_seinfo, sizeof(g_seinfo), "%s", v);
    v = getenv("TERMUX_SELINUX_PACKAGE");
    if (v && *v) snprintf(g_pkg, sizeof(g_pkg), "%s", v);
    v = getenv("TERMUX_SELINUX_ENFORCE");
    if (v && *v) g_enforce = (atoi(v) != 0);
    v = getenv("TERMUX_SELINUX_STATE");
    if (v && *v) snprintf(g_state_path, sizeof(g_state_path), "%s", v);
    v = getenv("TERMUX_SELINUX_DECISIONS");
    if (v && *v) {
        char derr[256];
        g_decisions = trdc_open(v, derr, sizeof(derr));
    }
    v = getenv("TERMUX_SELINUX_CONTEXT");
    if (v && *v) {
        snprintf(g_current_ctx, sizeof(g_current_ctx), "%s", v);
    } else {
        char *ctx = NULL;
        if (trcx_resolve_seapp(g_table, TRCX_SEAPP_KIND_DOMAIN, g_uid,
                               g_seinfo, g_pkg, &ctx) == 0 && ctx) {
            snprintf(g_current_ctx, sizeof(g_current_ctx), "%s", ctx);
            free(ctx);
        }
    }
    g_enabled = 1;
    ov_load();
}

static const char *current_context(void) {
    init_once();
    if (!g_enabled) return NULL;
    if (!g_current_ctx[0]) return NULL;
    return g_current_ctx;
}

static int file_label(const char *path, unsigned mode, char **out) {
    const char *over;
    init_once();
    *out = NULL;
    if (!g_enabled || !path) { errno = ENOENT; return -1; }
    ov_load();
    over = ov_get(path);
    if (over) {
        *out = dupstr(over);
        if (!*out) { errno = ENOMEM; return -1; }
        return 0;
    }
    if (trcx_context_file(g_table, path, mode, g_uid, g_seinfo, g_pkg, out) != 0)
        return -1;
    return 0;
}

int is_selinux_enabled(void) {
    init_once();
    return g_enabled ? 1 : 0;
}

/* Observed on a physical Android 13 Termux app process: libandroid-selinux
 * reports is_selinux_enabled()=1 but is_selinux_mls_enabled()=0 because the
 * app cannot read /sys/fs/selinux/mls; MCS categories still appear in label
 * contexts. Return 0 to match the device-visible interface. */
int is_selinux_mls_enabled(void) { return 0; }

int security_getenforce(void) {
    init_once();
    if (!g_enabled) return 0;
    return g_enforce;
}

int getcon_raw(char **con) {
    const char *ctx;
    if (!con) { errno = EINVAL; return -1; }
    *con = NULL;
    ctx = current_context();
    if (!ctx) { errno = ENOENT; return -1; }
    *con = dupstr(ctx);
    return *con ? 0 : -1;
}

int getcon(char **con) { return getcon_raw(con); }

int getpidcon_raw(pid_t pid, char **con) {
    if (!con) { errno = EINVAL; return -1; }
    *con = NULL;
    init_once();
    if (!g_enabled) { errno = ENOENT; return -1; }
    if (pid == getpid()) return getcon_raw(con);
    errno = ENOENT;
    return -1;
}

int getpidcon(pid_t pid, char **con) { return getpidcon_raw(pid, con); }

int lgetfilecon_raw(const char *path, char **con) {
    struct stat st;
    unsigned mode = 0;
    if (!con) { errno = EINVAL; return -1; }
    *con = NULL;
    if (!path) { errno = EINVAL; return -1; }
    if (lstat(path, &st) != 0)
        return -1;
    mode = (unsigned)st.st_mode & 0170000u;
    if (file_label(path, mode, con) != 0)
        return -1;
    return (int)strlen(*con) + 1;
}

int lgetfilecon(const char *path, char **con) { return lgetfilecon_raw(path, con); }

int getfilecon_raw(const char *path, char **con) {
    struct stat st;
    unsigned mode = 0;
    if (!con) { errno = EINVAL; return -1; }
    *con = NULL;
    if (!path) { errno = EINVAL; return -1; }
    if (stat(path, &st) != 0)
        return -1;
    mode = (unsigned)st.st_mode & 0170000u;
    if (file_label(path, mode, con) != 0)
        return -1;
    return (int)strlen(*con) + 1;
}

int getfilecon(const char *path, char **con) { return getfilecon_raw(path, con); }

int fgetfilecon_raw(int fd, char **con) {
    char link[64], path[4096];
    ssize_t n;
    if (!con) { errno = EINVAL; return -1; }
    *con = NULL;
    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    n = readlink(link, path, sizeof(path) - 1);
    if (n < 0) return -1;
    path[n] = '\0';
    return getfilecon_raw(path, con);
}

int fgetfilecon(int fd, char **con) { return fgetfilecon_raw(fd, con); }

int setfilecon_raw(const char *path, const char *con) {
    init_once();
    if (!g_enabled) { errno = ENOENT; return -1; }
    if (!path || !con || trcx_validate_context(g_table, con) != 0) {
        errno = EINVAL;
        return -1;
    }
    ov_load();
    ov_put(path, con);
    return ov_save();
}

int setfilecon(const char *path, const char *con) { return setfilecon_raw(path, con); }
int lsetfilecon_raw(const char *path, const char *con) { return setfilecon_raw(path, con); }
int lsetfilecon(const char *path, const char *con) { return setfilecon_raw(path, con); }

int fsetfilecon_raw(int fd, const char *con) {
    char link[64], path[4096];
    ssize_t n;
    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    n = readlink(link, path, sizeof(path) - 1);
    if (n < 0) return -1;
    path[n] = '\0';
    return setfilecon_raw(path, con);
}

int fsetfilecon(int fd, const char *con) { return fsetfilecon_raw(fd, con); }

void freecon(char *con) { free(con); }

void freeconary(char **con) {
    char **p;
    if (!con) return;
    for (p = con; *p; p++) free(*p);
    free(con);
}

int security_check_context_raw(const char *con) {
    init_once();
    if (!g_enabled) { errno = ENOENT; return -1; }
    if (trcx_validate_context(g_table, con) != 0) {
        errno = EINVAL;
        return -1;
    }
    return 0;
}

int security_check_context(const char *con) { return security_check_context_raw(con); }

int security_reject_unknown(void) { return 1; }
int security_deny_unknown(void) { return 1; }

int setcon_raw(const char *con) {
    init_once();
    if (!g_enabled) { errno = ENOENT; return -1; }
    if (!con || trcx_validate_context(g_table, con) != 0) {
        errno = EINVAL;
        return -1;
    }
    snprintf(g_current_ctx, sizeof(g_current_ctx), "%s", con);
    return 0;
}

int setcon(const char *con) { return setcon_raw(con); }

int selinux_raw_to_trans_context(const char *raw, char **trans) {
    if (!raw || !trans) { errno = EINVAL; return -1; }
    *trans = dupstr(raw);
    return *trans ? 0 : -1;
}

int selinux_trans_to_raw_context(const char *trans, char **raw) {
    if (!trans || !raw) { errno = EINVAL; return -1; }
    *raw = dupstr(trans);
    return *raw ? 0 : -1;
}

/* ---------------- selabel / matchpathcon ---------------- */

struct selabel_handle *selabel_open(unsigned int backend,
                                    const struct selinux_opt *opts,
                                    unsigned nopts) {
    const char *path = NULL;
    unsigned i;
    struct selabel_handle *h;
    char err[256];

    if (backend != SELABEL_CTX_FILE) {
        errno = ENOTSUP;
        return NULL;
    }
    for (i = 0; i < nopts; i++) {
        if (opts[i].type == SELABEL_OPT_PATH)
            path = opts[i].value;
    }
    h = (struct selabel_handle *)calloc(1, sizeof(*h));
    if (!h) return NULL;
    if (path) {
        h->ts = trcx_textset_open(path, err, sizeof(err));
        if (!h->ts) {
            /* fopen errors keep ENOENT; parse errors are EINVAL */
            if (errno == 0) errno = EINVAL;
            free(h);
            return NULL;
        }
        h->custom = 1;
        return h;
    }
    init_once();
    if (!g_enabled) {
        free(h);
        errno = ENOENT;
        return NULL;
    }
    return h;
}

void selabel_close(struct selabel_handle *h) {
    if (!h) return;
    if (h->ts) trcx_textset_close(h->ts);
    free(h);
}

static int selabel_do_lookup(struct selabel_handle *h, char **con,
                             const char *key, int type) {
    unsigned mode = (unsigned)type;
    if (!h || !con || !key) { errno = EINVAL; return -1; }
    *con = NULL;
    if (h->custom)
        return trcx_textset_lookup(h->ts, key, mode, con);
    init_once();
    if (!g_enabled) { errno = ENOENT; return -1; }
    return trcx_context_file(g_table, key, mode, g_uid, g_seinfo, g_pkg, con);
}

int selabel_lookup(struct selabel_handle *h, char **con,
                   const char *key, int type) {
    return selabel_do_lookup(h, con, key, type);
}

int selabel_lookup_raw(struct selabel_handle *h, char **con,
                       const char *key, int type) {
    return selabel_do_lookup(h, con, key, type);
}

int selabel_lookup_best_match(struct selabel_handle *h, char **con,
                              const char *key, const char **aliases, int type) {
    int rc = selabel_do_lookup(h, con, key, type);
    int i;
    if (rc == 0 || !aliases) return rc;
    for (i = 0; aliases[i]; i++) {
        rc = selabel_do_lookup(h, con, aliases[i], type);
        if (rc == 0) return 0;
    }
    return rc;
}

int selabel_lookup_best_match_raw(struct selabel_handle *h, char **con,
                                  const char *key, const char **aliases, int type) {
    return selabel_lookup_best_match(h, con, key, aliases, type);
}

int selabel_partial_match(struct selabel_handle *h, const char *key) {
    if (!h || !key) return 0;
    if (h->custom) return trcx_textset_partial_match(h->ts, key);
    /* Conservative: a table-based lookup always may match descendants; report
     * true only when the exact path/prefix is present is not exposed by the
     * core, so use partial match on a generated text set is unavailable.
     * Returning true matches libselinux's safe fallback for unknown backends. */
    return 1;
}

void selabel_stats(struct selabel_handle *h) { (void)h; }

/* matchpathcon uses thread-local handle state like libselinux. */
static __thread struct selabel_handle *tls_mpc;
static __thread int tls_mpc_custom;

int matchpathcon_init(const char *path) {
    char err[256];
    if (tls_mpc) {
        selabel_close(tls_mpc);
        tls_mpc = NULL;
    }
    if (path) {
        tls_mpc = (struct selabel_handle *)calloc(1, sizeof(*tls_mpc));
        if (!tls_mpc) return -1;
        tls_mpc->ts = trcx_textset_open(path, err, sizeof(err));
        if (!tls_mpc->ts) { free(tls_mpc); tls_mpc = NULL; return -1; }
        tls_mpc->custom = 1;
        tls_mpc_custom = 1;
        return 0;
    }
    init_once();
    if (!g_enabled) { errno = ENOENT; return -1; }
    tls_mpc_custom = 0;
    return 0;
}

int matchpathcon_init_prefix(const char *path, const char *prefix) {
    (void)prefix;
    return matchpathcon_init(path);
}

void matchpathcon_fini(void) {
    if (tls_mpc) {
        selabel_close(tls_mpc);
        tls_mpc = NULL;
    }
    tls_mpc_custom = 0;
}

int matchpathcon(const char *path, mode_t mode, char **con) {
    if (!path || !con) { errno = EINVAL; return -1; }
    *con = NULL;
    if (!tls_mpc && !tls_mpc_custom) {
        if (matchpathcon_init(NULL) != 0) return -1;
    }
    if (tls_mpc_custom)
        return trcx_textset_lookup(tls_mpc->ts, path, (unsigned)mode, con);
    init_once();
    if (!g_enabled) { errno = ENOENT; return -1; }
    return trcx_context_file(g_table, path, (unsigned)mode, g_uid, g_seinfo,
                             g_pkg, con);
}

int matchpathcon_index(const char *name, mode_t mode, char **con) {
    return matchpathcon(name, mode, con);
}

void set_matchpathcon_flags(unsigned int flags) { (void)flags; }
void set_matchpathcon_printf(void *f) { (void)f; }
void set_matchpathcon_invalidcon(void *f) { (void)f; }
void set_matchpathcon_canoncon(void *f) { (void)f; }
void matchpathcon_filespec_add(void *ino, int specind, const char *file) {
    (void)ino; (void)specind; (void)file;
}
void matchpathcon_filespec_destroy(void) {}
void matchpathcon_filespec_eval(void) {}
void matchpathcon_checkmatches(char *str) { (void)str; }

/* ---------------- Android platform helpers ---------------- */

struct selabel_handle *selinux_android_file_context_handle(void) {
    return selabel_open(SELABEL_CTX_FILE, NULL, 0);
}

void selinux_android_set_sehandle(const struct selabel_handle *h) { (void)h; }

int selinux_android_setcon(const char *con) { return setcon(con); }

int selinux_android_setcontext(uid_t uid, int isSystemServer,
                               const char *seinfo, const char *name) {
    char *ctx = NULL;
    init_once();
    if (!g_enabled) return -1;
    if (trcx_resolve_seapp(g_table, TRCX_SEAPP_KIND_DOMAIN, uid,
                           seinfo ? seinfo : g_seinfo,
                           name ? name : g_pkg, &ctx) != 0) {
        errno = EINVAL;
        return -1;
    }
    snprintf(g_current_ctx, sizeof(g_current_ctx), "%s", ctx);
    free(ctx);
    return 0;
}

int selinux_android_context_with_level(const char *context, char **newContext,
                                       uid_t userid, uid_t appid) {
    char extra[128];
    const char *last;
    size_t prefix;
    char *out;
    if (!newContext) { errno = EINVAL; return -1; }
    *newContext = NULL;
    if (!context) { errno = EINVAL; return -1; }
    if (userid == (uid_t)-1 && appid == (uid_t)-1) {
        *newContext = dupstr(context);
        return *newContext ? 0 : -1;
    }
    if (userid != (uid_t)-1 && appid != (uid_t)-1)
        snprintf(extra, sizeof(extra), "s0:c%u,c%u,c%u,c%u",
                 (unsigned)(appid & 0xff), (unsigned)(256 + ((appid >> 8) & 0xff)),
                 (unsigned)(512 + (userid & 0xff)), (unsigned)(768 + ((userid >> 8) & 0xff)));
    else if (appid != (uid_t)-1)
        snprintf(extra, sizeof(extra), "s0:c%u,c%u",
                 (unsigned)(appid & 0xff), (unsigned)(256 + ((appid >> 8) & 0xff)));
    else
        snprintf(extra, sizeof(extra), "s0:c%u,c%u",
                 (unsigned)(512 + (userid & 0xff)), (unsigned)(768 + ((userid >> 8) & 0xff)));
    last = NULL;
    {
        const char *p = context;
        int colons = 0;
        while (*p) {
            if (*p == ':' && ++colons == 3) { last = p; break; }
            p++;
        }
    }
    if (!last) { errno = EINVAL; return -1; }
    prefix = (size_t)(last - context);
    out = (char *)malloc(prefix + 1 + strlen(extra) + 1);
    if (!out) { errno = ENOMEM; return -1; }
    memcpy(out, context, prefix);
    out[prefix] = ':';
    strcpy(out + prefix + 1, extra);
    *newContext = out;
    return 0;
}

/* Simulated restorecon: compute the contextual label and record it in the
 * private overlay state (never an xattr). */
static int restore_path(const char *path, int recurse, int nochg) {
    struct stat st;
    char *ctx = NULL;
    const char *old;
    int rc = 0;
    if (lstat(path, &st) != 0) return -1;
    if (trcx_context_file(g_table, path, (unsigned)st.st_mode & 0170000u,
                          g_uid, g_seinfo, g_pkg, &ctx) == 0) {
        old = ov_get(path);
        if (!old || strcmp(old, ctx) != 0) {
            if (!nochg) {
                ov_put(path, ctx);
                if (ov_save() != 0) rc = -1;
            }
        }
        free(ctx);
    }
    if (S_ISDIR(st.st_mode) && recurse) {
        DIR *d = opendir(path);
        struct dirent *de;
        if (!d) return -1;
        while ((de = readdir(d)) != NULL) {
            char child[4096];
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
                continue;
            if (snprintf(child, sizeof(child), "%s/%s", path, de->d_name) >= (int)sizeof(child))
                continue;
            if (restore_path(child, recurse, nochg) != 0) rc = -1;
        }
        closedir(d);
    }
    return rc;
}

int selinux_android_restorecon(const char *file, unsigned int flags) {
    init_once();
    if (!g_enabled) { errno = ENOENT; return -1; }
    ov_load();
    return restore_path(file, (flags & 4) != 0, (flags & 1) != 0);
}

int selinux_android_restorecon_pkgdir(const char *pkgdir, const char *seinfo,
                                      uid_t uid, unsigned int flags) {
    char saved[256], saved_ctx[512];
    int rc;
    init_once();
    if (!g_enabled) { errno = ENOENT; return -1; }
    snprintf(saved, sizeof(saved), "%s", g_seinfo);
    snprintf(saved_ctx, sizeof(saved_ctx), "%s", g_current_ctx);
    if (seinfo) snprintf(g_seinfo, sizeof(g_seinfo), "%s", seinfo);
    g_uid = uid;
    rc = selinux_android_restorecon(pkgdir, flags);
    snprintf(g_seinfo, sizeof(g_seinfo), "%s", saved);
    snprintf(g_current_ctx, sizeof(g_current_ctx), "%s", saved_ctx);
    return rc;
}

int selinux_check_access(const char *scon, const char *tcon, const char *tclass,
                         const char *perm, void *auditdata) {
    int r;
    (void)auditdata;
    init_once();
    if (!g_enabled || !g_decisions) {
        errno = EOPNOTSUPP;
        return -1;
    }
    r = trdc_decide(g_decisions, scon, tcon, tclass, perm);
    if (r == 1)
        return 0;
    if (r == 0) {
        errno = EACCES;
        return -1;
    }
    /* Unlisted domain/type/class/perm or MLS level mismatch: never report a
     * false allow; the caller can fall back to `termux policy eval` (libsepol)
     * or the microVM. */
    errno = EOPNOTSUPP;
    return -1;
}
