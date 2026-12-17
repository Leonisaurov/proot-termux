/*
 * termux-selinux: userspace SELinux policy evaluator for Termux Runtime.
 *
 * This is a *simulation* helper: it reads a compiled binary SELinux policy
 * (kernel policy format) with libsepol and answers access-vector and context
 * questions in userspace. It never touches the host kernel policy, never
 * changes enforcing state, and does not implement SELinux enforcement.
 *
 * Linked only against libsepol (no libselinux).
 */
#define _GNU_SOURCE

#include <errno.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <sepol/policydb.h>
#include <sepol/policydb/policydb.h>
#include <sepol/policydb/services.h>
#include <sepol/policydb/sidtab.h>
#include <sepol/policydb/util.h>

#define CLASSIFICATION "simulated"
#define ENGINE "libsepol"

/* ------------------------------------------------------------------ */
/* SHA-256 (self-contained, so the tool has no external hash command)  */
/* ------------------------------------------------------------------ */

typedef struct {
    uint32_t state[8];
    uint64_t bitlen;
    unsigned char buf[64];
    size_t buflen;
} sha256_ctx;

static const uint32_t sha256_k[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
    0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
    0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
    0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

static inline uint32_t rotr32(uint32_t x, unsigned int n)
{
    return (x >> n) | (x << (32 - n));
}

static void sha256_transform(sha256_ctx *ctx, const unsigned char block[64])
{
    uint32_t w[64];
    uint32_t a, b, c, d, e, f, g, h;
    int i;

    for (i = 0; i < 16; i++) {
        w[i] = ((uint32_t)block[i * 4] << 24) |
               ((uint32_t)block[i * 4 + 1] << 16) |
               ((uint32_t)block[i * 4 + 2] << 8) |
               ((uint32_t)block[i * 4 + 3]);
    }
    for (i = 16; i < 64; i++) {
        uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^
                      (w[i - 15] >> 3);
        uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^
                      (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    a = ctx->state[0];
    b = ctx->state[1];
    c = ctx->state[2];
    d = ctx->state[3];
    e = ctx->state[4];
    f = ctx->state[5];
    g = ctx->state[6];
    h = ctx->state[7];

    for (i = 0; i < 64; i++) {
        uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + sha256_k[i] + w[i];
        uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + maj;

        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }

    ctx->state[0] += a;
    ctx->state[1] += b;
    ctx->state[2] += c;
    ctx->state[3] += d;
    ctx->state[4] += e;
    ctx->state[5] += f;
    ctx->state[6] += g;
    ctx->state[7] += h;
}

static void sha256_init(sha256_ctx *ctx)
{
    ctx->state[0] = 0x6a09e667u;
    ctx->state[1] = 0xbb67ae85u;
    ctx->state[2] = 0x3c6ef372u;
    ctx->state[3] = 0xa54ff53au;
    ctx->state[4] = 0x510e527fu;
    ctx->state[5] = 0x9b05688cu;
    ctx->state[6] = 0x1f83d9abu;
    ctx->state[7] = 0x5be0cd19u;
    ctx->bitlen = 0;
    ctx->buflen = 0;
}

static void sha256_update(sha256_ctx *ctx, const unsigned char *data,
                          size_t len)
{
    size_t i;

    for (i = 0; i < len; i++) {
        ctx->buf[ctx->buflen++] = data[i];
        if (ctx->buflen == 64) {
            sha256_transform(ctx, ctx->buf);
            ctx->bitlen += 512;
            ctx->buflen = 0;
        }
    }
}

static void sha256_final(sha256_ctx *ctx, unsigned char out[32])
{
    size_t i = ctx->buflen;

    ctx->bitlen += (uint64_t)ctx->buflen * 8;
    ctx->buf[i++] = 0x80;
    if (i > 56) {
        while (i < 64)
            ctx->buf[i++] = 0;
        sha256_transform(ctx, ctx->buf);
        i = 0;
    }
    while (i < 56)
        ctx->buf[i++] = 0;
    for (int j = 7; j >= 0; j--) {
        ctx->buf[56 + (7 - j)] = (unsigned char)(ctx->bitlen >> (j * 8));
    }
    sha256_transform(ctx, ctx->buf);

    for (i = 0; i < 8; i++) {
        out[i * 4] = (unsigned char)(ctx->state[i] >> 24);
        out[i * 4 + 1] = (unsigned char)(ctx->state[i] >> 16);
        out[i * 4 + 2] = (unsigned char)(ctx->state[i] >> 8);
        out[i * 4 + 3] = (unsigned char)(ctx->state[i]);
    }
}

static void sha256_hex(const unsigned char *data, size_t len, char out[65])
{
    static const char hex[] = "0123456789abcdef";
    sha256_ctx ctx;
    unsigned char digest[32];
    size_t i;

    sha256_init(&ctx);
    sha256_update(&ctx, data, len);
    sha256_final(&ctx, digest);
    for (i = 0; i < 32; i++) {
        out[i * 2] = hex[digest[i] >> 4];
        out[i * 2 + 1] = hex[digest[i] & 0x0f];
    }
    out[64] = '\0';
}

/* ------------------------------------------------------------------ */
/* JSON helpers                                                        */
/* ------------------------------------------------------------------ */

static void json_string(FILE *out, const char *s)
{
    const unsigned char *p = (const unsigned char *)s;

    fputc('"', out);
    if (s) {
        for (; *p; p++) {
            switch (*p) {
            case '"':
                fputs("\\\"", out);
                break;
            case '\\':
                fputs("\\\\", out);
                break;
            case '\b':
                fputs("\\b", out);
                break;
            case '\f':
                fputs("\\f", out);
                break;
            case '\n':
                fputs("\\n", out);
                break;
            case '\r':
                fputs("\\r", out);
                break;
            case '\t':
                fputs("\\t", out);
                break;
            default:
                if (*p < 0x20)
                    fprintf(out, "\\u%04x", *p);
                else
                    fputc(*p, out);
            }
        }
    }
    fputc('"', out);
}

static void error_json(const char *msg)
{
    printf("{\"classification\":\"" CLASSIFICATION
           "\",\"engine\":\"" ENGINE "\",\"error\":");
    json_string(stdout, msg);
    printf("}\n");
}

/* ------------------------------------------------------------------ */
/* Policy loading                                                      */
/* ------------------------------------------------------------------ */

typedef struct {
    policydb_t db;
    sidtab_t sidtab;
    unsigned char *buf;
    size_t len;
    int policydb_ready;
    int sidtab_ready;
    char sha256[65];
} policy_t;

static void policy_free(policy_t *pol)
{
    if (pol->sidtab_ready)
        sepol_sidtab_destroy(&pol->sidtab);
    if (pol->policydb_ready)
        policydb_destroy(&pol->db);
    free(pol->buf);
    memset(pol, 0, sizeof(*pol));
}

static int read_whole_file(const char *path, unsigned char **out, size_t *outlen,
                           char *err, size_t errlen)
{
    FILE *f;
    unsigned char *buf = NULL;
    size_t cap = 0, len = 0;

    f = fopen(path, "rb");
    if (!f) {
        snprintf(err, errlen, "cannot open policy '%s': %s", path,
                 strerror(errno));
        return -1;
    }
    for (;;) {
        size_t n;
        if (len == cap) {
            size_t newcap = cap ? cap * 2 : 65536;
            unsigned char *nbuf = realloc(buf, newcap);
            if (!nbuf) {
                snprintf(err, errlen, "out of memory reading '%s'", path);
                free(buf);
                fclose(f);
                return -1;
            }
            buf = nbuf;
            cap = newcap;
        }
        n = fread(buf + len, 1, cap - len, f);
        len += n;
        if (n == 0) {
            if (ferror(f)) {
                snprintf(err, errlen, "read error on '%s': %s", path,
                         strerror(errno));
                free(buf);
                fclose(f);
                return -1;
            }
            break;
        }
    }
    fclose(f);
    if (len == 0) {
        snprintf(err, errlen, "policy '%s' is empty", path);
        free(buf);
        return -1;
    }
    *out = buf;
    *outlen = len;
    return 0;
}

static int load_policy(const char *path, policy_t *pol, char *err,
                       size_t errlen)
{
    policy_file_t pf;

    memset(pol, 0, sizeof(*pol));
    if (read_whole_file(path, &pol->buf, &pol->len, err, errlen) < 0)
        return -1;
    sha256_hex(pol->buf, pol->len, pol->sha256);

    if (policydb_init(&pol->db)) {
        snprintf(err, errlen, "policydb_init failed");
        policy_free(pol);
        return -1;
    }
    pol->policydb_ready = 1;

    policy_file_init(&pf);
    pf.type = PF_USE_MEMORY;
    pf.data = (char *)pol->buf;
    pf.len = pol->len;
    pf.size = pol->len;

    if (policydb_read(&pol->db, &pf, 0) != 0) {
        snprintf(err, errlen,
                 "failed to parse binary policy '%s' (not a valid kernel policy?)",
                 path);
        policy_free(pol);
        return -1;
    }
    if (pol->db.policy_type != POLICY_KERN) {
        snprintf(err, errlen,
                 "policy '%s' is not a kernel policy (policy_type=%u)", path,
                 pol->db.policy_type);
        policy_free(pol);
        return -1;
    }

    sepol_set_policydb(&pol->db);
    if (sepol_sidtab_init(&pol->sidtab)) {
        snprintf(err, errlen, "sidtab init failed");
        policy_free(pol);
        return -1;
    }
    pol->sidtab_ready = 1;
    sepol_set_sidtab(&pol->sidtab);
    return 0;
}

static int context_to_sid(const policy_t *pol, const char *context,
                          sepol_security_id_t *sid)
{
    (void)pol;
    if (!context || !*context)
        return -1;
    if (sepol_context_to_sid(context, strlen(context), sid) < 0)
        return -1;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Option parsing                                                      */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *policy;
    const char *source;
    const char *target;
    const char *klass;
    const char *context;
    const char **perms;
    size_t nperms;
    size_t perms_cap;
} opts_t;

static int add_perm(opts_t *o, const char *perm)
{
    if (o->nperms == o->perms_cap) {
        size_t cap = o->perms_cap ? o->perms_cap * 2 : 8;
        const char **tmp = realloc(o->perms, cap * sizeof(*tmp));
        if (!tmp)
            return -1;
        o->perms = tmp;
        o->perms_cap = cap;
    }
    o->perms[o->nperms++] = perm;
    return 0;
}

static int parse_args(int argc, char **argv, opts_t *o)
{
    int i;

    memset(o, 0, sizeof(*o));
    for (i = 2; i < argc; i++) {
        const char *arg = argv[i];
        if (strcmp(arg, "--policy") == 0) {
            if (++i >= argc)
                goto missing;
            o->policy = argv[i];
        } else if (strncmp(arg, "--policy=", 9) == 0) {
            o->policy = arg + 9;
        } else if (strcmp(arg, "--source") == 0) {
            if (++i >= argc)
                goto missing;
            o->source = argv[i];
        } else if (strncmp(arg, "--source=", 9) == 0) {
            o->source = arg + 9;
        } else if (strcmp(arg, "--target") == 0) {
            if (++i >= argc)
                goto missing;
            o->target = argv[i];
        } else if (strncmp(arg, "--target=", 9) == 0) {
            o->target = arg + 9;
        } else if (strcmp(arg, "--class") == 0) {
            if (++i >= argc)
                goto missing;
            o->klass = argv[i];
        } else if (strncmp(arg, "--class=", 8) == 0) {
            o->klass = arg + 8;
        } else if (strcmp(arg, "--context") == 0) {
            if (++i >= argc)
                goto missing;
            o->context = argv[i];
        } else if (strncmp(arg, "--context=", 10) == 0) {
            o->context = arg + 10;
        } else if (strcmp(arg, "--perm") == 0) {
            if (++i >= argc)
                goto missing;
            if (add_perm(o, argv[i]) < 0)
                return -1;
        } else if (strncmp(arg, "--perm=", 7) == 0) {
            if (add_perm(o, arg + 7) < 0)
                return -1;
        } else {
            fprintf(stderr, "unknown argument: %s\n", arg);
            return -1;
        }
    }
    return 0;

missing:
    fprintf(stderr, "missing argument for %s\n", argv[i]);
    return -1;
}

/* ------------------------------------------------------------------ */
/* Commands                                                            */
/* ------------------------------------------------------------------ */

static int cmd_info(const opts_t *o)
{
    policy_t pol;
    char err[512];

    if (!o->policy) {
        fprintf(stderr, "info requires --policy FILE\n");
        return 2;
    }
    if (load_policy(o->policy, &pol, err, sizeof(err)) < 0) {
        error_json(err);
        fprintf(stderr, "termux-selinux: %s\n", err);
        return 2;
    }

    printf("{\"classification\":\"" CLASSIFICATION "\",\"engine\":\"" ENGINE
           "\",\"policy_sha256\":");
    json_string(stdout, pol.sha256);
    printf(",\"version\":%u,\"mls\":%s,\"counts\":{\"types\":%u,"
           "\"classes\":%u,\"roles\":%u,\"users\":%u,\"bools\":%u}}\n",
           pol.db.policyvers, pol.db.mls ? "true" : "false",
           pol.db.p_types.nprim, pol.db.p_classes.nprim,
           pol.db.p_roles.nprim, pol.db.p_users.nprim,
           pol.db.p_bools.nprim);

    policy_free(&pol);
    return 0;
}

static int cmd_validate_context(const opts_t *o)
{
    policy_t pol;
    char err[512];
    sepol_security_id_t sid;
    int valid;

    if (!o->policy || !o->context) {
        fprintf(stderr, "validate-context requires --policy FILE --context C\n");
        return 2;
    }
    if (load_policy(o->policy, &pol, err, sizeof(err)) < 0) {
        error_json(err);
        fprintf(stderr, "termux-selinux: %s\n", err);
        return 2;
    }

    valid = context_to_sid(&pol, o->context, &sid) == 0;
    printf("{\"classification\":\"" CLASSIFICATION "\",\"engine\":\"" ENGINE
           "\",\"policy_sha256\":");
    json_string(stdout, pol.sha256);
    printf(",\"context\":");
    json_string(stdout, o->context);
    printf(",\"valid\":%s", valid ? "true" : "false");
    if (!valid)
        printf(",\"error\":\"invalid security context\"");
    printf("}\n");

    policy_free(&pol);
    return valid ? 0 : 1;
}

static void print_reason_flags(unsigned int reason)
{
    int first = 1;
    fputc('[', stdout);
    if (reason & SEPOL_COMPUTEAV_TE) {
        fputs("\"te\"", stdout);
        first = 0;
    }
    if (reason & SEPOL_COMPUTEAV_CONS) {
        if (!first)
            fputc(',', stdout);
        fputs("\"constraint\"", stdout);
        first = 0;
    }
    if (reason & SEPOL_COMPUTEAV_RBAC) {
        if (!first)
            fputc(',', stdout);
        fputs("\"rbac\"", stdout);
        first = 0;
    }
    if (reason & SEPOL_COMPUTEAV_BOUNDS) {
        if (!first)
            fputc(',', stdout);
        fputs("\"bounds\"", stdout);
        first = 0;
    }
    fputc(']', stdout);
}

static int cmd_eval(const opts_t *o)
{
    policy_t pol;
    char err[512];
    sepol_security_id_t ssid, tsid;
    sepol_security_class_t tclass;
    sepol_access_vector_t *bits = NULL;
    sepol_access_vector_t requested = 0;
    struct sepol_av_decision avd;
    unsigned int reason = 0;
    int allowed_all = 1;
    size_t i;
    int rc = 2;

    if (!o->policy || !o->source || !o->target || !o->klass ||
        o->nperms == 0) {
        fprintf(stderr,
                "eval requires --policy FILE --source C --target C "
                "--class CLASS --perm PERM [--perm PERM ...]\n");
        return 2;
    }
    if (load_policy(o->policy, &pol, err, sizeof(err)) < 0) {
        error_json(err);
        fprintf(stderr, "termux-selinux: %s\n", err);
        return 2;
    }
    if (context_to_sid(&pol, o->source, &ssid) < 0) {
        snprintf(err, sizeof(err), "invalid source context");
        goto fail;
    }
    if (context_to_sid(&pol, o->target, &tsid) < 0) {
        snprintf(err, sizeof(err), "invalid target context");
        goto fail;
    }
    if (sepol_string_to_security_class(o->klass, &tclass) < 0) {
        snprintf(err, sizeof(err), "unknown class '%s'", o->klass);
        goto fail;
    }
    bits = calloc(o->nperms, sizeof(*bits));
    if (!bits) {
        snprintf(err, sizeof(err), "out of memory");
        goto fail;
    }
    for (i = 0; i < o->nperms; i++) {
        if (sepol_string_to_av_perm(tclass, o->perms[i], &bits[i]) < 0) {
            snprintf(err, sizeof(err), "unknown permission '%s' for class '%s'",
                     o->perms[i], o->klass);
            goto fail;
        }
        requested |= bits[i];
    }

    memset(&avd, 0, sizeof(avd));
    if (sepol_compute_av_reason(ssid, tsid, tclass, requested, &avd,
                                &reason) < 0) {
        snprintf(err, sizeof(err), "access vector computation failed");
        goto fail;
    }

    for (i = 0; i < o->nperms; i++) {
        if ((avd.allowed & bits[i]) == 0)
            allowed_all = 0;
    }

    printf("{\"classification\":\"" CLASSIFICATION "\",\"engine\":\"" ENGINE
           "\",\"policy_sha256\":");
    json_string(stdout, pol.sha256);
    printf(",\"source\":");
    json_string(stdout, o->source);
    printf(",\"target\":");
    json_string(stdout, o->target);
    printf(",\"class\":");
    json_string(stdout, o->klass);
    printf(",\"perms\":[");
    for (i = 0; i < o->nperms; i++) {
        if (i)
            fputc(',', stdout);
        fputs("{\"name\":", stdout);
        json_string(stdout, o->perms[i]);
        printf(",\"allowed\":%s}",
               (avd.allowed & bits[i]) ? "true" : "false");
    }
    printf("],\"allowed\":%s,\"denied_perms\":[",
           allowed_all ? "true" : "false");
    {
        int first = 1;
        for (i = 0; i < o->nperms; i++) {
            if (avd.allowed & bits[i])
                continue;
            if (!first)
                fputc(',', stdout);
            json_string(stdout, o->perms[i]);
            first = 0;
        }
    }
    printf("],\"deny_reason\":");
    print_reason_flags(reason);
    printf("}\n");

    rc = allowed_all ? 0 : 1;
    goto out;

fail:
    error_json(err);
    fprintf(stderr, "termux-selinux: %s\n", err);
    rc = 2;

out:
    free(bits);
    policy_free(&pol);
    return rc;
}

struct perm_entry {
    uint32_t bit;
    char *name;
};

struct perm_list {
    struct perm_entry *items;
    size_t count;
    size_t cap;
    sepol_access_vector_t allowed_mask;
    int oom;
};

static int perm_collect_cb(hashtab_key_t key, hashtab_datum_t datum,
                           void *args)
{
    struct perm_list *pl = args;
    perm_datum_t *pd = datum;
    uint32_t bit;

    if (!pd || !pd->s.value)
        return 0;
    bit = UINT32_C(1) << (pd->s.value - 1);
    if (!(pl->allowed_mask & bit))
        return 0;
    if (pl->count == pl->cap) {
        size_t newcap = pl->cap ? pl->cap * 2 : 16;
        struct perm_entry *tmp =
            realloc(pl->items, newcap * sizeof(*pl->items));
        if (!tmp) {
            pl->oom = 1;
            return -1;
        }
        pl->items = tmp;
        pl->cap = newcap;
    }
    pl->items[pl->count].bit = bit;
    pl->items[pl->count].name = strdup(key);
    if (!pl->items[pl->count].name) {
        pl->oom = 1;
        return -1;
    }
    pl->count++;
    return 0;
}

static int perm_entry_cmp(const void *a, const void *b)
{
    const struct perm_entry *ea = a;
    const struct perm_entry *eb = b;

    if (ea->bit < eb->bit)
        return -1;
    if (ea->bit > eb->bit)
        return 1;
    return strcmp(ea->name, eb->name);
}

static int cmd_transition(const opts_t *o)
{
    policy_t pol;
    char err[512];
    sepol_security_id_t ssid, tsid, out_sid;
    sepol_security_class_t tclass;
    sepol_security_context_t scontext = NULL;
    size_t scontext_len = 0;
    int rc = 2;

    if (!o->policy || !o->source || !o->target || !o->klass) {
        fprintf(stderr,
                "transition requires --policy FILE --source C --target C "
                "--class CLASS\n");
        return 2;
    }
    if (load_policy(o->policy, &pol, err, sizeof(err)) < 0) {
        error_json(err);
        fprintf(stderr, "termux-selinux: %s\n", err);
        return 2;
    }
    if (context_to_sid(&pol, o->source, &ssid) < 0) {
        snprintf(err, sizeof(err), "invalid source context");
        goto fail;
    }
    if (context_to_sid(&pol, o->target, &tsid) < 0) {
        snprintf(err, sizeof(err), "invalid target context");
        goto fail;
    }
    if (sepol_string_to_security_class(o->klass, &tclass) < 0) {
        snprintf(err, sizeof(err), "unknown class '%s'", o->klass);
        goto fail;
    }
    if (sepol_transition_sid(ssid, tsid, tclass, &out_sid) < 0) {
        snprintf(err, sizeof(err), "transition computation failed");
        goto fail;
    }
    if (sepol_sid_to_context(out_sid, &scontext, &scontext_len) < 0) {
        snprintf(err, sizeof(err), "cannot render resulting context");
        goto fail;
    }

    printf("{\"classification\":\"" CLASSIFICATION "\",\"engine\":\"" ENGINE
           "\",\"policy_sha256\":");
    json_string(stdout, pol.sha256);
    printf(",\"source\":");
    json_string(stdout, o->source);
    printf(",\"target\":");
    json_string(stdout, o->target);
    printf(",\"class\":");
    json_string(stdout, o->klass);
    printf(",\"result_context\":");
    json_string(stdout, scontext ? scontext : "");
    printf("}\n");
    rc = 0;
    goto out;

fail:
    error_json(err);
    fprintf(stderr, "termux-selinux: %s\n", err);
    rc = 2;

out:
    free(scontext);
    policy_free(&pol);
    return rc;
}

static int cmd_allowed(const opts_t *o)
{
    policy_t pol;
    char err[512];
    sepol_security_id_t ssid, tsid;
    sepol_security_class_t tclass;
    struct sepol_av_decision avd;
    unsigned int reason = 0;
    struct perm_list pl;
    class_datum_t *cladatum;
    size_t i;
    int rc = 2;

    if (!o->policy || !o->source || !o->target || !o->klass) {
        fprintf(stderr,
                "allowed requires --policy FILE --source C --target C "
                "--class CLASS\n");
        return 2;
    }
    if (load_policy(o->policy, &pol, err, sizeof(err)) < 0) {
        error_json(err);
        fprintf(stderr, "termux-selinux: %s\n", err);
        return 2;
    }
    if (context_to_sid(&pol, o->source, &ssid) < 0) {
        snprintf(err, sizeof(err), "invalid source context");
        goto fail;
    }
    if (context_to_sid(&pol, o->target, &tsid) < 0) {
        snprintf(err, sizeof(err), "invalid target context");
        goto fail;
    }
    if (sepol_string_to_security_class(o->klass, &tclass) < 0) {
        snprintf(err, sizeof(err), "unknown class '%s'", o->klass);
        goto fail;
    }
    memset(&avd, 0, sizeof(avd));
    if (sepol_compute_av_reason(ssid, tsid, tclass, 0, &avd, &reason) < 0) {
        snprintf(err, sizeof(err), "access vector computation failed");
        goto fail;
    }

    memset(&pl, 0, sizeof(pl));
    pl.allowed_mask = avd.allowed;
    cladatum = pol.db.class_val_to_struct[tclass - 1];
    if (cladatum) {
        hashtab_map(cladatum->permissions.table, perm_collect_cb, &pl);
        if (cladatum->comdatum)
            hashtab_map(cladatum->comdatum->permissions.table,
                        perm_collect_cb, &pl);
    }
    if (pl.oom) {
        snprintf(err, sizeof(err), "out of memory");
        for (i = 0; i < pl.count; i++)
            free(pl.items[i].name);
        free(pl.items);
        goto fail;
    }
    qsort(pl.items, pl.count, sizeof(*pl.items), perm_entry_cmp);

    printf("{\"classification\":\"" CLASSIFICATION "\",\"engine\":\"" ENGINE
           "\",\"policy_sha256\":");
    json_string(stdout, pol.sha256);
    printf(",\"source\":");
    json_string(stdout, o->source);
    printf(",\"target\":");
    json_string(stdout, o->target);
    printf(",\"class\":");
    json_string(stdout, o->klass);
    printf(",\"allowed_perms\":[");
    for (i = 0; i < pl.count; i++) {
        if (i)
            fputc(',', stdout);
        json_string(stdout, pl.items[i].name);
    }
    printf("],\"allowed_mask\":%" PRIu32 "}\n", avd.allowed);

    for (i = 0; i < pl.count; i++)
        free(pl.items[i].name);
    free(pl.items);
    rc = 0;
    goto out;

fail:
    error_json(err);
    fprintf(stderr, "termux-selinux: %s\n", err);
    rc = 2;

out:
    policy_free(&pol);
    return rc;
}


static int cmd_class_perms(const opts_t *o)
{
    policy_t pol;
    char err[512];
    sepol_security_class_t tclass;
    struct perm_list pl;
    class_datum_t *cladatum;
    size_t i;
    int rc = 2;

    if (!o->policy || !o->klass) {
        fprintf(stderr, "class-perms requires --policy FILE --class CLASS\n");
        return 2;
    }
    if (load_policy(o->policy, &pol, err, sizeof(err)) < 0) {
        error_json(err);
        fprintf(stderr, "termux-selinux: %s\n", err);
        return 2;
    }
    if (sepol_string_to_security_class(o->klass, &tclass) < 0) {
        snprintf(err, sizeof(err), "unknown class '%s'", o->klass);
        goto fail;
    }
    memset(&pl, 0, sizeof(pl));
    pl.allowed_mask = ~(sepol_access_vector_t)0;
    cladatum = pol.db.class_val_to_struct[tclass - 1];
    if (cladatum) {
        hashtab_map(cladatum->permissions.table, perm_collect_cb, &pl);
        if (cladatum->comdatum)
            hashtab_map(cladatum->comdatum->permissions.table,
                        perm_collect_cb, &pl);
    }
    if (pl.oom) {
        snprintf(err, sizeof(err), "out of memory");
        for (i = 0; i < pl.count; i++)
            free(pl.items[i].name);
        free(pl.items);
        goto fail;
    }
    qsort(pl.items, pl.count, sizeof(*pl.items), perm_entry_cmp);
    printf("{\"classification\":\"" CLASSIFICATION "\",\"engine\":\"" ENGINE
           "\",\"policy_sha256\":");
    json_string(stdout, pol.sha256);
    printf(",\"class\":");
    json_string(stdout, o->klass);
    printf(",\"perms\":[");
    for (i = 0; i < pl.count; i++) {
        if (i)
            fputc(',', stdout);
        printf("{\"name\":");
        json_string(stdout, pl.items[i].name);
        printf(",\"bit\":%u}",
               pl.items[i].bit ? (unsigned)(31 - __builtin_clz(pl.items[i].bit)) : 0);
    }
    printf("]}\n");
    for (i = 0; i < pl.count; i++)
        free(pl.items[i].name);
    free(pl.items);
    rc = 0;
    goto out;
fail:
    error_json(err);
    fprintf(stderr, "termux-selinux: %s\n", err);
    rc = 2;
out:
    policy_free(&pol);
    return rc;
}

static int cmd_batch(const opts_t *o)
{
    policy_t pol;
    char err[512];
    char *line = NULL;
    size_t cap = 0;
    ssize_t n;
    char *tab1, *tab2;

    if (!o->policy) {
        fprintf(stderr, "batch requires --policy FILE\n");
        return 2;
    }
    if (load_policy(o->policy, &pol, err, sizeof(err)) < 0) {
        error_json(err);
        fprintf(stderr, "termux-selinux: %s\n", err);
        return 2;
    }
    while ((n = getline(&line, &cap, stdin)) > 0) {
        sepol_security_id_t ssid, tsid;
        sepol_security_class_t tclass;
        struct sepol_av_decision avd;
        unsigned int reason = 0;
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r'))
            line[--n] = '\0';
        if (n == 0)
            continue;
        tab1 = strchr(line, '\t');
        if (!tab1) { printf("ERR missing fields\n"); continue; }
        *tab1++ = '\0';
        tab2 = strchr(tab1, '\t');
        if (!tab2) { printf("ERR missing class\n"); continue; }
        *tab2++ = '\0';
        if (context_to_sid(&pol, line, &ssid) < 0) {
            printf("ERR invalid source context\n");
            continue;
        }
        if (context_to_sid(&pol, tab1, &tsid) < 0) {
            printf("ERR invalid target context\n");
            continue;
        }
        if (sepol_string_to_security_class(tab2, &tclass) < 0) {
            printf("ERR unknown class\n");
            continue;
        }
        memset(&avd, 0, sizeof(avd));
        if (sepol_compute_av_reason(ssid, tsid, tclass, 0, &avd, &reason) < 0) {
            printf("ERR compute failed\n");
            continue;
        }
        printf("OK %" PRIx32 "\n", (uint32_t)avd.allowed);
    }
    free(line);
    policy_free(&pol);
    return 0;
}

static void usage(FILE *out, const char *prog)
{
    fprintf(out,
            "usage:\n"
            "  %s info --policy FILE\n"
            "  %s eval --policy FILE --source CONTEXT --target CONTEXT "
            "--class CLASS --perm PERM [--perm PERM ...]\n"
            "  %s validate-context --policy FILE --context CONTEXT\n"
            "  %s allowed --policy FILE --source CONTEXT --target CONTEXT "
            "--class CLASS\n"
            "  %s transition --policy FILE --source CONTEXT --target CONTEXT "
            "--class CLASS\n"
            "  %s class-perms --policy FILE --class CLASS\n"
            "  %s batch --policy FILE  (stdin: source<TAB>target<TAB>class -> OK <mask>)\n"
            "\n"
            "Simulation only: evaluates a compiled SELinux binary policy in\n"
            "userspace with libsepol. It never loads/enforces policy in the\n"
            "kernel. JSON goes to stdout; exit codes: 0 allowed/valid,\n"
            "1 denied/invalid, 2 error.\n",
            prog, prog, prog, prog, prog, prog, prog);
}

int main(int argc, char **argv)
{
    opts_t opts;
    const char *cmd;
    int rc;

    if (argc < 2) {
        usage(stderr, argv[0]);
        return 2;
    }
    cmd = argv[1];
    if (strcmp(cmd, "-h") == 0 || strcmp(cmd, "--help") == 0 ||
        strcmp(cmd, "help") == 0) {
        usage(stdout, argv[0]);
        return 0;
    }
    if (parse_args(argc, argv, &opts) < 0) {
        usage(stderr, argv[0]);
        free(opts.perms);
        return 2;
    }

    if (strcmp(cmd, "info") == 0) {
        rc = cmd_info(&opts);
    } else if (strcmp(cmd, "eval") == 0) {
        rc = cmd_eval(&opts);
    } else if (strcmp(cmd, "validate-context") == 0) {
        rc = cmd_validate_context(&opts);
    } else if (strcmp(cmd, "allowed") == 0) {
        rc = cmd_allowed(&opts);
    } else if (strcmp(cmd, "transition") == 0) {
        rc = cmd_transition(&opts);
    } else if (strcmp(cmd, "class-perms") == 0) {
        rc = cmd_class_perms(&opts);
    } else if (strcmp(cmd, "batch") == 0) {
        rc = cmd_batch(&opts);
    } else {
        fprintf(stderr, "unknown command: %s\n", cmd);
        usage(stderr, argv[0]);
        rc = 2;
    }
    free(opts.perms);
    return rc;
}
