/* termux-context — CLI for precomputed SELinux context resolution and
 * simulated restorecon over the TRCX/1 table.
 *
 * Classification is always "simulated": it evaluates AOSP-derived label
 * tables in userspace and records relabel intent in a private state file. It
 * never reads or writes host security.selinux xattrs and never enforces
 * kernel SELinux policy.
 */
#define _GNU_SOURCE
#include "termux-context-core.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CLASSIFICATION "simulated"
#define ENGINE "context-table"

static void json_str(const char *s) {
    const unsigned char *p = (const unsigned char *)(s ? s : "");
    putchar('"');
    for (; *p; p++) {
        switch (*p) {
        case '"': fputs("\\\"", stdout); break;
        case '\\': fputs("\\\\", stdout); break;
        case '\n': fputs("\\n", stdout); break;
        case '\r': fputs("\\r", stdout); break;
        case '\t': fputs("\\t", stdout); break;
        default:
            if (*p < 0x20) printf("\\u%04x", *p);
            else putchar(*p);
        }
    }
    putchar('"');
}

static void error_json(const char *msg) {
    printf("{\"classification\":\"" CLASSIFICATION "\",\"engine\":\"" ENGINE
           "\",\"error\":");
    json_str(msg);
    printf("}\n");
}

struct state_entry {
    char *path;
    char *ctx;
};

struct state {
    struct state_entry *e;
    size_t n, cap;
};

static void state_free(struct state *s) {
    size_t i;
    for (i = 0; i < s->n; i++) {
        free(s->e[i].path);
        free(s->e[i].ctx);
    }
    free(s->e);
    s->e = NULL;
    s->n = s->cap = 0;
}

static char *xstrdup(const char *s) {
    size_t n = strlen(s) + 1;
    char *p = (char *)malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

static int state_load(const char *path, struct state *s) {
    FILE *f = fopen(path, "r");
    char line[8192];
    memset(s, 0, sizeof(*s));
    if (!f) return errno == ENOENT ? 0 : -1;
    while (fgets(line, sizeof(line), f)) {
        char *tab;
        size_t n = strlen(line);
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = '\0';
        if (!line[0]) continue;
        tab = strchr(line, '\t');
        if (!tab) continue;
        *tab++ = '\0';
        if (s->n == s->cap) {
            size_t nc = s->cap ? s->cap * 2 : 64;
            struct state_entry *ne = (struct state_entry *)realloc(s->e, nc * sizeof(*ne));
            if (!ne) { fclose(f); return -1; }
            s->e = ne;
            s->cap = nc;
        }
        s->e[s->n].path = xstrdup(line);
        s->e[s->n].ctx = xstrdup(tab);
        if (!s->e[s->n].path || !s->e[s->n].ctx) { fclose(f); return -1; }
        s->n++;
    }
    fclose(f);
    return 0;
}

static const char *state_get(const struct state *s, const char *path) {
    size_t i;
    for (i = 0; i < s->n; i++)
        if (strcmp(s->e[i].path, path) == 0) return s->e[i].ctx;
    return NULL;
}

static int state_put(struct state *s, const char *path, const char *ctx) {
    size_t i;
    for (i = 0; i < s->n; i++) {
        if (strcmp(s->e[i].path, path) == 0) {
            char *nc = xstrdup(ctx);
            if (!nc) return -1;
            free(s->e[i].ctx);
            s->e[i].ctx = nc;
            return 0;
        }
    }
    if (s->n == s->cap) {
        size_t nc = s->cap ? s->cap * 2 : 64;
        struct state_entry *ne = (struct state_entry *)realloc(s->e, nc * sizeof(*ne));
        if (!ne) return -1;
        s->e = ne;
        s->cap = nc;
    }
    s->e[s->n].path = xstrdup(path);
    s->e[s->n].ctx = xstrdup(ctx);
    if (!s->e[s->n].path || !s->e[s->n].ctx) return -1;
    s->n++;
    return 0;
}

static int state_write(const char *path, const struct state *s) {
    char tmp[4096];
    FILE *f;
    size_t i;
    int fd;
    snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", path, (long)getpid());
    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return -1;
    f = fdopen(fd, "w");
    if (!f) { close(fd); unlink(tmp); return -1; }
    for (i = 0; i < s->n; i++)
        fprintf(f, "%s\t%s\n", s->e[i].path, s->e[i].ctx);
    if (fclose(f) != 0) { unlink(tmp); return -1; }
    if (rename(tmp, path) != 0) { unlink(tmp); return -1; }
    return 0;
}

struct rc_opts {
    struct trcx_table *t;
    struct state *state;
    int dry_run, verbose;
    uid_t uid;
    const char *seinfo;
    const char *pkg;
    unsigned long scanned, matched, unmatched, would_relabel, unchanged, errors;
};

static int restorecon_path(struct rc_opts *o, const char *host, const char *guest) {
    struct stat st;
    char *ctx = NULL;
    const char *old;
    unsigned mode;
    if (lstat(host, &st) != 0) { o->errors++; return -1; }
    o->scanned++;
    mode = (unsigned)st.st_mode & 0170000u;
    if (trcx_context_file(o->t, guest, mode, o->uid, o->seinfo, o->pkg, &ctx) != 0) {
        o->unmatched++;
        return 0;
    }
    o->matched++;
    old = state_get(o->state, guest);
    if (old && strcmp(old, ctx) == 0) {
        o->unchanged++;
    } else {
        o->would_relabel++;
        if (o->verbose) {
            printf("Relabeling %s from %s to %s\n", guest,
                   old ? old : "<unlabeled>", ctx);
        }
        if (!o->dry_run && state_put(o->state, guest, ctx) != 0) {
            o->errors++;
            free(ctx);
            return -1;
        }
    }
    free(ctx);
    return 0;
}

static int restorecon_walk(struct rc_opts *o, const char *host, const char *guest) {
    struct stat st;
    DIR *d;
    struct dirent *de;
    if (restorecon_path(o, host, guest) != 0)
        return -1;
    if (lstat(host, &st) != 0 || !S_ISDIR(st.st_mode))
        return 0;
    d = opendir(host);
    if (!d) { o->errors++; return -1; }
    while ((de = readdir(d)) != NULL) {
        char hchild[4096], gchild[4096];
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
            continue;
        if (snprintf(hchild, sizeof(hchild), "%s/%s", host, de->d_name) >= (int)sizeof(hchild))
            continue;
        if (strcmp(guest, "/") == 0)
            snprintf(gchild, sizeof(gchild), "/%s", de->d_name);
        else
            snprintf(gchild, sizeof(gchild), "%s/%s", guest, de->d_name);
        restorecon_walk(o, hchild, gchild);
    }
    closedir(d);
    return 0;
}

static void usage(void) {
    fprintf(stderr,
        "usage: termux-context info --contexts FILE\n"
        "       termux-context file --contexts FILE --path PATH [--mode file|dir|symlink|...]\n"
        "             [--uid UID] [--package PKG] [--seinfo STR]\n"
        "       termux-context seapp --contexts FILE --kind domain|type --uid UID\n"
        "             [--package PKG] [--seinfo STR]\n"
        "       termux-context restorecon --contexts FILE --root DIR --state FILE\n"
        "             [--dry-run] [--verbose] [--uid UID] [--package PKG] [--seinfo STR]\n"
        "       termux-context selabel --file FILE --path PATH [--mode file|dir|...]\n");
}

int main(int argc, char **argv) {
    const char *cmd;
    const char *contexts = NULL, *path = NULL, *mode_s = "file";
    const char *kind_s = NULL, *seinfo = "default:targetSdkVersion=28";
    const char *pkg = "com.termux", *root = NULL, *state_path = NULL;
    const char *fc_file = NULL;
    const char *uid_s = "10001";
    int dry_run = 0, verbose = 0;
    int i;
    struct trcx_table *t;
    char err[512];

    if (argc < 2) { usage(); return 2; }
    cmd = argv[1];
    for (i = 2; i < argc; i++) {
        const char *a = argv[i];
        const char *v = (i + 1 < argc) ? argv[i + 1] : NULL;
        if (strcmp(a, "--contexts") == 0 && v) { contexts = v; i++; }
        else if (strcmp(a, "--path") == 0 && v) { path = v; i++; }
        else if (strcmp(a, "--mode") == 0 && v) { mode_s = v; i++; }
        else if (strcmp(a, "--kind") == 0 && v) { kind_s = v; i++; }
        else if (strcmp(a, "--uid") == 0 && v) { uid_s = v; i++; }
        else if (strcmp(a, "--seinfo") == 0 && v) { seinfo = v; i++; }
        else if (strcmp(a, "--package") == 0 && v) { pkg = v; i++; }
        else if (strcmp(a, "--root") == 0 && v) { root = v; i++; }
        else if (strcmp(a, "--state") == 0 && v) { state_path = v; i++; }
        else if (strcmp(a, "--file") == 0 && v) { fc_file = v; i++; }
        else if (strcmp(a, "--dry-run") == 0) dry_run = 1;
        else if (strcmp(a, "--verbose") == 0) verbose = 1;
        else { usage(); return 2; }
    }
    if (strcmp(cmd, "selabel") == 0) {
        struct trcx_textset *ts;
        char *ctx = NULL;
        unsigned mode;
        if (!fc_file || !path) { error_json("--file and --path are required"); return 2; }
        if (trcx_mode_from_type(mode_s, &mode) != 0) { error_json("invalid --mode"); return 2; }
        ts = trcx_textset_open(fc_file, err, sizeof(err));
        if (!ts) {
            printf("{\"classification\":\"" CLASSIFICATION "\",\"engine\":\"" ENGINE
                   "\",\"error\":");
            json_str(err);
            printf(",\"errno\":%d}\n", errno);
            return 2;
        }
        if (trcx_textset_lookup(ts, path, mode, &ctx) != 0) {
            printf("{\"classification\":\"" CLASSIFICATION "\",\"engine\":\"" ENGINE
                   "\",\"path\":");
            json_str(path);
            printf(",\"context\":null,\"errno\":%d}\n", errno);
            trcx_textset_close(ts);
            return 1;
        }
        printf("{\"classification\":\"" CLASSIFICATION "\",\"engine\":\"" ENGINE
               "\",\"path\":");
        json_str(path);
        printf(",\"context\":");
        json_str(ctx);
        printf("}\n");
        free(ctx);
        trcx_textset_close(ts);
        return 0;
    }
    if (!contexts) { error_json("--contexts FILE is required"); return 2; }
    t = trcx_open(contexts, err, sizeof(err));
    if (!t) { error_json(err); return 2; }

    if (strcmp(cmd, "info") == 0) {
        struct trcx_stats st;
        trcx_get_stats(t, &st);
        printf("{\"classification\":\"" CLASSIFICATION "\",\"engine\":\"" ENGINE
               "\",\"format\":\"TRCX/1\",\"file_contexts_entries\":%u,"
               "\"seapp_entries\":%u,\"type_names\":%u,\"strings_bytes\":%u,"
               "\"policy_sha256\":\"%s\"}\n",
               st.fc_count, st.seapp_count, st.type_count, st.strings_size,
               st.policy_sha256);
        trcx_close(t);
        return 0;
    }
    if (strcmp(cmd, "file") == 0) {
        unsigned mode;
        char *ctx = NULL;
        uid_t uid = (uid_t)strtoul(uid_s, NULL, 10);
        if (!path) { error_json("--path is required"); trcx_close(t); return 2; }
        if (trcx_mode_from_type(mode_s, &mode) != 0) {
            error_json("invalid --mode (file|dir|symlink|char|block|fifo|socket)");
            trcx_close(t);
            return 2;
        }
        if (trcx_context_file(t, path, mode, uid, seinfo, pkg, &ctx) != 0) {
            printf("{\"classification\":\"" CLASSIFICATION "\",\"engine\":\"" ENGINE
                   "\",\"path\":");
            json_str(path);
            printf(",\"context\":null,\"errno\":%d,\"reason\":", errno);
            json_str(strerror(errno));
            printf("}\n");
            trcx_close(t);
            return 1;
        }
        printf("{\"classification\":\"" CLASSIFICATION "\",\"engine\":\"" ENGINE
               "\",\"path\":");
        json_str(path);
        printf(",\"context\":");
        json_str(ctx);
        printf("}\n");
        free(ctx);
        trcx_close(t);
        return 0;
    }
    if (strcmp(cmd, "seapp") == 0) {
        char *ctx = NULL;
        uid_t uid = (uid_t)strtoul(uid_s, NULL, 10);
        int kind;
        if (!kind_s) { error_json("--kind domain|type is required"); trcx_close(t); return 2; }
        if (strcmp(kind_s, "domain") == 0) kind = TRCX_SEAPP_KIND_DOMAIN;
        else if (strcmp(kind_s, "type") == 0) kind = TRCX_SEAPP_KIND_TYPE;
        else { error_json("--kind must be domain or type"); trcx_close(t); return 2; }
        if (trcx_resolve_seapp(t, kind, uid, seinfo, pkg, &ctx) != 0) {
            printf("{\"classification\":\"" CLASSIFICATION "\",\"engine\":\"" ENGINE
                   "\",\"kind\":\"%s\",\"context\":null,\"errno\":%d}\n",
                   kind_s, errno);
            trcx_close(t);
            return 1;
        }
        printf("{\"classification\":\"" CLASSIFICATION "\",\"engine\":\"" ENGINE
               "\",\"kind\":\"%s\",\"uid\":%u,\"context\":",
               kind_s, (unsigned)uid);
        json_str(ctx);
        printf("}\n");
        free(ctx);
        trcx_close(t);
        return 0;
    }
    if (strcmp(cmd, "restorecon") == 0) {
        struct state st;
        struct rc_opts o;
        int rc = 0;
        if (!root || !state_path) {
            error_json("--root DIR and --state FILE are required");
            trcx_close(t);
            return 2;
        }
        if (state_load(state_path, &st) != 0) {
            error_json("cannot read state file");
            trcx_close(t);
            return 2;
        }
        memset(&o, 0, sizeof(o));
        o.t = t; o.state = &st; o.dry_run = dry_run; o.verbose = verbose;
        o.uid = (uid_t)strtoul(uid_s, NULL, 10);
        o.seinfo = seinfo; o.pkg = pkg;
        restorecon_walk(&o, root, "/");
        if (!dry_run && o.errors == 0 && state_write(state_path, &st) != 0)
            o.errors++;
        printf("{\"classification\":\"" CLASSIFICATION "\",\"engine\":\"" ENGINE
               "\",\"root\":");
        json_str(root);
        printf(",\"state\":");
        json_str(state_path);
        printf(",\"dry_run\":%s,\"scanned\":%lu,\"matched\":%lu,\"unmatched\":%lu,"
               "\"would_relabel\":%lu,\"unchanged\":%lu,\"errors\":%lu,"
               "\"relabeled\":%lu}\n",
               dry_run ? "true" : "false", o.scanned, o.matched, o.unmatched,
               o.would_relabel, o.unchanged, o.errors,
               dry_run ? 0UL : o.would_relabel);
        state_free(&st);
        trcx_close(t);
        return o.errors ? 1 : rc;
    }
    error_json("unknown subcommand");
    trcx_close(t);
    return 2;
}
