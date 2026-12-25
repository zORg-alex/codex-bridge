/*
 * codex-chats: read local Codex chat transcripts in memory and print the
 * conversation (user / assistant / optional commentary) to stdout.
 *
 * - Reads %CODEX_HOME% or %USERPROFILE%\.codex (override with --home DIR, repeatable,
 *   or a folder list in CODEX_CHATS_HOMES), merging chats found in several folders.
 * - Handles plain .jsonl and zstd-compressed .jsonl.zst session files.
 * - Joins every segment of a chat (rollout-<ts>-<chatId>[_<segmentId>].jsonl[.zst])
 *   in chronological order, de-duplicating copies of the same segment.
 * - Streams and decompresses in RAM; never writes any file.
 *
 * Build: ./build.sh (native) or ./build.sh windows (MinGW cross). See README.md.
 */
#define _FILE_OFFSET_BITS 64
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <sys/stat.h>
#ifndef _MSC_VER
#include <dirent.h>
#endif
#include "zstd.h"

#ifdef _WIN32
#include <io.h>
#include <fcntl.h>
#include <windows.h>
#include <shellapi.h>
#define SEP '\\'
#ifdef _MSC_VER /* MSVC has no dirent.h: minimal opendir/readdir over FindFirstFileA */
#ifndef S_ISDIR
#define S_ISDIR(m) (((m) & _S_IFMT) == _S_IFDIR)
#endif
struct dirent { char d_name[MAX_PATH]; };
typedef struct { HANDLE h; WIN32_FIND_DATAA fd; int first; struct dirent e; } DIR;
static DIR *opendir(const char *path) {
    char pat[MAX_PATH + 4]; snprintf(pat, sizeof pat, "%s\\*", path);
    DIR *d = calloc(1, sizeof *d);
    if (!d) return NULL;
    d->h = FindFirstFileA(pat, &d->fd);
    if (d->h == INVALID_HANDLE_VALUE) { free(d); return NULL; }
    d->first = 1; return d;
}
static struct dirent *readdir(DIR *d) {
    if (!d->first && !FindNextFileA(d->h, &d->fd)) return NULL;
    d->first = 0;
    strncpy(d->e.d_name, d->fd.cFileName, MAX_PATH - 1);
    return &d->e;
}
static int closedir(DIR *d) { FindClose(d->h); free(d); return 0; }
#endif
#else
#include <unistd.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#define SEP '/'
#endif
#include <time.h>

#define CODEX_CHATS_VERSION "1.3.1"
#define MAX_HOMES 16

/* ---------- small helpers ---------- */

static void *xmalloc(size_t n) { void *p = malloc(n ? n : 1); if (!p) { fprintf(stderr, "out of memory\n"); exit(3); } return p; }
static void *xrealloc(void *p, size_t n) { p = realloc(p, n ? n : 1); if (!p) { fprintf(stderr, "out of memory\n"); exit(3); } return p; }
static char *xstrdup(const char *s) { size_t n = strlen(s); char *d = xmalloc(n + 1); memcpy(d, s, n + 1); return d; }
static char *xstrndup(const char *s, size_t n) { char *d = xmalloc(n + 1); memcpy(d, s, n); d[n] = 0; return d; }

typedef struct { char *p; size_t n, cap; } Buf;
static void buf_add(Buf *b, const char *s, size_t n) {
    if (b->n + n + 1 > b->cap) { b->cap = (b->n + n + 1) * 2; b->p = xrealloc(b->p, b->cap); }
    memcpy(b->p + b->n, s, n); b->n += n; b->p[b->n] = 0;
}
static void buf_adds(Buf *b, const char *s) { buf_add(b, s, strlen(s)); }

static const char *memfind(const char *h, size_t hn, const char *needle) {
    size_t nn = strlen(needle);
    if (nn == 0 || hn < nn) return NULL;
    const char *end = h + hn - nn;
    for (const char *p = h; p <= end; p++) {
        p = memchr(p, needle[0], (size_t)(end - p) + 1);
        if (!p) return NULL;
        if (memcmp(p, needle, nn) == 0) return p;
    }
    return NULL;
}

static int ci_contains(const char *h, const char *needle) {
    size_t nn = strlen(needle);
    if (!nn) return 1;
    for (; *h; h++) {
        size_t i = 0;
        while (i < nn && h[i] && tolower((unsigned char)h[i]) == tolower((unsigned char)needle[i])) i++;
        if (i == nn) return 1;
    }
    return 0;
}

/* ---------- minimal JSON DOM (one line at a time) ---------- */

enum { J_NULL, J_BOOL, J_NUM, J_STR, J_ARR, J_OBJ };
typedef struct J J;
struct J { int t; char *s; size_t len; J **kids; char **keys; size_t n; };

typedef struct { const char *p, *e; int err; } JP;

static void jfree(J *j) {
    if (!j) return;
    for (size_t i = 0; i < j->n; i++) { jfree(j->kids[i]); if (j->keys) free(j->keys[i]); }
    free(j->kids); free(j->keys); free(j->s); free(j);
}
static void jws(JP *p) { while (p->p < p->e && (*p->p == ' ' || *p->p == '\t' || *p->p == '\r' || *p->p == '\n')) p->p++; }
static J *jnew(int t) { J *j = xmalloc(sizeof *j); memset(j, 0, sizeof *j); j->t = t; return j; }

static void utf8_put(Buf *b, unsigned cp) {
    char c[4]; size_t n;
    if (cp < 0x80) { c[0] = (char)cp; n = 1; }
    else if (cp < 0x800) { c[0] = (char)(0xC0 | cp >> 6); c[1] = (char)(0x80 | (cp & 63)); n = 2; }
    else if (cp < 0x10000) { c[0] = (char)(0xE0 | cp >> 12); c[1] = (char)(0x80 | ((cp >> 6) & 63)); c[2] = (char)(0x80 | (cp & 63)); n = 3; }
    else { c[0] = (char)(0xF0 | cp >> 18); c[1] = (char)(0x80 | ((cp >> 12) & 63)); c[2] = (char)(0x80 | ((cp >> 6) & 63)); c[3] = (char)(0x80 | (cp & 63)); n = 4; }
    buf_add(b, c, n);
}
static int hex4(const char *s, unsigned *out) {
    unsigned v = 0;
    for (int i = 0; i < 4; i++) {
        char c = s[i]; v <<= 4;
        if (c >= '0' && c <= '9') v |= (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f') v |= (unsigned)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v |= (unsigned)(c - 'A' + 10);
        else return 0;
    }
    *out = v; return 1;
}
static char *jstr(JP *p, size_t *len) {
    Buf b = {0};
    p->p++; /* opening quote */
    while (p->p < p->e) {
        const char *start = p->p;
        while (p->p < p->e && *p->p != '"' && *p->p != '\\') p->p++;
        if (p->p > start) buf_add(&b, start, (size_t)(p->p - start));
        if (p->p >= p->e) break;
        if (*p->p == '"') { p->p++; if (!b.p) buf_add(&b, "", 0); *len = b.n; return b.p; }
        p->p++;
        if (p->p >= p->e) break;
        char c = *p->p++;
        switch (c) {
        case 'n': buf_add(&b, "\n", 1); break;
        case 't': buf_add(&b, "\t", 1); break;
        case 'r': buf_add(&b, "\r", 1); break;
        case 'b': buf_add(&b, "\b", 1); break;
        case 'f': buf_add(&b, "\f", 1); break;
        case 'u': {
            unsigned cp;
            if (p->e - p->p < 4 || !hex4(p->p, &cp)) { p->err = 1; free(b.p); return NULL; }
            p->p += 4;
            if (cp >= 0xD800 && cp < 0xDC00 && p->e - p->p >= 6 && p->p[0] == '\\' && p->p[1] == 'u') {
                unsigned lo;
                if (hex4(p->p + 2, &lo) && lo >= 0xDC00 && lo < 0xE000) { cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00); p->p += 6; }
                else cp = 0xFFFD;
            } else if (cp >= 0xD800 && cp < 0xE000) cp = 0xFFFD;
            utf8_put(&b, cp);
            break;
        }
        default: buf_add(&b, &c, 1);
        }
    }
    p->err = 1; free(b.p); return NULL;
}
static J *jval(JP *p, int depth) {
    jws(p);
    if (p->p >= p->e || depth > 200) { p->err = 1; return NULL; }
    char c = *p->p;
    if (c == '"') { J *j = jnew(J_STR); j->s = jstr(p, &j->len); if (p->err) { jfree(j); return NULL; } return j; }
    if (c == '{' || c == '[') {
        int obj = c == '{';
        J *j = jnew(obj ? J_OBJ : J_ARR); size_t cap = 0;
        p->p++; jws(p);
        if (p->p < p->e && *p->p == (obj ? '}' : ']')) { p->p++; return j; }
        for (;;) {
            char *key = NULL;
            if (obj) {
                jws(p);
                size_t kl;
                if (p->p >= p->e || *p->p != '"' || !(key = jstr(p, &kl))) { p->err = 1; jfree(j); return NULL; }
                jws(p);
                if (p->p >= p->e || *p->p != ':') { free(key); p->err = 1; jfree(j); return NULL; }
                p->p++;
            }
            J *v = jval(p, depth + 1);
            if (!v) { free(key); jfree(j); return NULL; }
            if (j->n == cap) {
                cap = cap ? cap * 2 : 8;
                j->kids = xrealloc(j->kids, cap * sizeof(J *));
                if (obj) j->keys = xrealloc(j->keys, cap * sizeof(char *));
            }
            j->kids[j->n] = v; if (obj) j->keys[j->n] = key; j->n++;
            jws(p);
            if (p->p < p->e && *p->p == ',') { p->p++; continue; }
            if (p->p < p->e && *p->p == (obj ? '}' : ']')) { p->p++; return j; }
            p->err = 1; jfree(j); return NULL;
        }
    }
    /* number / true / false / null: keep raw token */
    const char *s = p->p;
    while (p->p < p->e && !strchr(",]} \t\r\n", *p->p)) p->p++;
    if (p->p == s) { p->err = 1; return NULL; }
    J *j = jnew(c == 't' || c == 'f' ? J_BOOL : c == 'n' ? J_NULL : J_NUM);
    j->s = xstrndup(s, (size_t)(p->p - s)); j->len = (size_t)(p->p - s);
    return j;
}
static J *jparse(const char *s, size_t n) { JP p = { s, s + n, 0 }; J *j = jval(&p, 0); return p.err ? (jfree(j), NULL) : j; }
static J *jget(J *o, const char *k) {
    if (!o || o->t != J_OBJ) return NULL;
    for (size_t i = 0; i < o->n; i++) if (strcmp(o->keys[i], k) == 0) return o->kids[i];
    return NULL;
}
static const char *jgets(J *o, const char *k) { J *v = jget(o, k); return v && v->t == J_STR ? v->s : NULL; }

/* ---------- line reader over plain or zstd file ---------- */

typedef int (*LineFn)(const char *line, size_t n, void *ctx); /* return nonzero to stop */

static int interesting(const char *l, size_t n) {
    /* Cheap pre-filter so huge tool-output lines are never JSON-parsed. */
    /* Codex writes {"timestamp":...,"type":"event_msg",...}: the type sits near the start. */
    if (!memfind(l, n < 256 ? n : 256, "\"event_msg\"")) return 0;
    return memfind(l, n, "\"UserMessage\"") || memfind(l, n, "\"AgentMessage\"") ||
           memfind(l, n, "\"user_message\"") || memfind(l, n, "\"agent_message\"");
}

static int feed(Buf *line, const char *data, size_t n, LineFn fn, void *ctx) {
    while (n) {
        const char *nl = memchr(data, '\n', n);
        size_t take = nl ? (size_t)(nl - data) : n;
        buf_add(line, data, take);
        if (!nl) return 0;
        if (line->n && fn(line->p, line->n, ctx)) return 1;
        line->n = 0;
        data += take + 1; n -= take + 1;
    }
    return 0;
}

static int read_lines(const char *path, LineFn fn, void *ctx) {
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "cannot open %s\n", path); return -1; }
    size_t pl = strlen(path);
    int zst = pl > 4 && strcmp(path + pl - 4, ".zst") == 0;
    Buf line = {0};
    size_t inCap = zst ? ZSTD_DStreamInSize() : (1 << 20), outCap = ZSTD_DStreamOutSize();
    char *in = xmalloc(inCap), *out = zst ? xmalloc(outCap) : NULL;
    int stop = 0, rc = 0;
    if (!zst) {
        size_t r;
        while (!stop && (r = fread(in, 1, inCap, f)) > 0) stop = feed(&line, in, r, fn, ctx);
    } else {
        ZSTD_DCtx *d = ZSTD_createDCtx();
        size_t r;
        while (!stop && (r = fread(in, 1, inCap, f)) > 0) {
            ZSTD_inBuffer ib = { in, r, 0 };
            while (!stop && ib.pos < ib.size) {
                ZSTD_outBuffer ob = { out, outCap, 0 };
                size_t z = ZSTD_decompressStream(d, &ob, &ib);
                if (ZSTD_isError(z)) { fprintf(stderr, "zstd error in %s: %s\n", path, ZSTD_getErrorName(z)); stop = 1; rc = -1; break; }
                stop = feed(&line, out, ob.pos, fn, ctx);
            }
        }
        /* flush remaining output */
        for (;;) {
            if (stop) break;
            ZSTD_inBuffer ib = { in, 0, 0 };
            ZSTD_outBuffer ob = { out, outCap, 0 };
            size_t z = ZSTD_decompressStream(d, &ob, &ib);
            if (ZSTD_isError(z) || ob.pos == 0) break;
            stop = feed(&line, out, ob.pos, fn, ctx);
        }
        ZSTD_freeDCtx(d);
    }
    if (!stop && line.n) fn(line.p, line.n, ctx);
    free(line.p); free(in); free(out); fclose(f);
    return rc;
}

/* ---------- session discovery ---------- */

typedef struct { char *path, *name; long long size; int home; } Seg;
typedef struct { char id[37]; char *title, *updated, *cwd; Seg *segs; size_t nseg, capseg; long long bytes; unsigned homes; int title_home; } Chat;
typedef struct { Chat *v; size_t n, cap; } Chats;
typedef struct { char **v; size_t n, cap; } Strs;

static void strs_add(Strs *s, char *x) { if (s->n == s->cap) { s->cap = s->cap ? s->cap * 2 : 64; s->v = xrealloc(s->v, s->cap * sizeof(char *)); } s->v[s->n++] = x; }

static int is_uuid_at(const char *s) {
    static const int dash[] = { 8, 13, 18, 23 };
    for (int i = 0; i < 36; i++) {
        int d = 0; for (int k = 0; k < 4; k++) if (dash[k] == i) d = 1;
        if (d ? s[i] != '-' : !isxdigit((unsigned char)s[i])) return 0;
    }
    return 1;
}

/* rollout-YYYY-MM-DDTHH-MM-SS-<uuid>[_<uuid>].jsonl[.zst] -> chat uuid */
static int chat_id_from_name(const char *name, char id[37]) {
    size_t n = strlen(name);
    if (strncmp(name, "rollout-", 8) != 0 || n < 8 + 20 + 36 + 6) return 0;
    if (!(n > 6 && strcmp(name + n - 6, ".jsonl") == 0) && !(n > 10 && strcmp(name + n - 10, ".jsonl.zst") == 0)) return 0;
    const char *u = name + 28;
    if (!is_uuid_at(u)) return 0;
    memcpy(id, u, 36); id[36] = 0;
    return 1;
}

static void walk(const char *dir, Strs *out, int depth) {
    if (depth > 6) return;
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        size_t L = strlen(dir) + strlen(e->d_name) + 2;
        char *p = xmalloc(L);
        snprintf(p, L, "%s%c%s", dir, SEP, e->d_name);
        struct stat st;
        if (stat(p, &st) != 0) { free(p); continue; }
        if (S_ISDIR(st.st_mode)) { walk(p, out, depth + 1); free(p); }
        else if (strncmp(e->d_name, "rollout-", 8) == 0) strs_add(out, p);
        else free(p);
    }
    closedir(d);
}

static const char *base(const char *p) { const char *b = p; for (; *p; p++) if (*p == '/' || *p == '\\') b = p + 1; return b; }

typedef struct { char *path; int home; } FEnt;

/* sort key: name without .zst; uncompressed first for equal names, then earlier --home first */
static int seg_cmp(const void *a, const void *b) {
    const FEnt *fa = a, *fb = b;
    const char *x = base(fa->path), *y = base(fb->path);
    size_t xl = strlen(x), yl = strlen(y);
    int xz = xl > 4 && !strcmp(x + xl - 4, ".zst"), yz = yl > 4 && !strcmp(y + yl - 4, ".zst");
    size_t xk = xl - (xz ? 4 : 0), yk = yl - (yz ? 4 : 0);
    size_t m = xk < yk ? xk : yk;
    int c = memcmp(x, y, m);
    if (c) return c;
    if (xk != yk) return xk < yk ? -1 : 1;
    if (xz != yz) return xz - yz;
    return fa->home - fb->home;
}

static void free_chats(Chats *cs) {
    for (size_t i = 0; i < cs->n; i++) {
        Chat *c = &cs->v[i];
        free(c->title); free(c->updated); free(c->cwd);
        for (size_t s = 0; s < c->nseg; s++) free(c->segs[s].path); /* name points into path */
        free(c->segs);
    }
    free(cs->v); memset(cs, 0, sizeof *cs);
}
static Chat *find_chat(Chats *cs, const char *id) {
    for (size_t i = 0; i < cs->n; i++) if (!strcmp(cs->v[i].id, id)) return &cs->v[i];
    return NULL;
}

typedef struct { Chats *cs; int home; } IdxCtx;
/* Within one index the last row wins. Across folders, a row only replaces a title
   from an earlier folder when its updated_at is not older. */
static int index_line(const char *l, size_t n, void *vctx) {
    IdxCtx *c = vctx;
    J *j = jparse(l, n);
    if (!j) return 0;
    const char *id = jgets(j, "id"), *t = jgets(j, "thread_name"), *u = jgets(j, "updated_at");
    if (id && strlen(id) == 36) {
        Chat *ch = find_chat(c->cs, id);
        if (ch && (!ch->updated || ch->title_home == c->home || (u && strcmp(u, ch->updated) >= 0))) {
            if (t && *t) { free(ch->title); ch->title = xstrdup(t); ch->title_home = c->home; }
            if (u) { free(ch->updated); ch->updated = xstrdup(u); }
        }
    }
    jfree(j);
    return 0;
}

static void load_chats(const char *const *homes, int nh, Chats *cs) {
    FEnt *files = NULL; size_t nf = 0;
    for (int h = 0; h < nh; h++) {
        Strs found = {0};
        const char *subs[] = { "sessions", "archived_sessions" };
        for (int i = 0; i < 2; i++) {
            size_t L = strlen(homes[h]) + 32; char *d = xmalloc(L);
            snprintf(d, L, "%s%c%s", homes[h], SEP, subs[i]);
            walk(d, &found, 0); free(d);
        }
        if (!found.n && nh > 1) fprintf(stderr, "warning: no Codex session files found under %s\n", homes[h]);
        files = xrealloc(files, (nf + found.n) * sizeof(FEnt));
        for (size_t i = 0; i < found.n; i++) { files[nf].path = found.v[i]; files[nf].home = h; nf++; }
        free(found.v);
    }
    if (!nf) {
        if (nh == 1) fprintf(stderr, "No Codex session files found under %s\n", homes[0]);
        else fprintf(stderr, "No Codex session files found under any of the %d folders\n", nh);
        exit(2);
    }
    qsort(files, nf, sizeof(FEnt), seg_cmp);
    const char *prev = NULL; size_t prevk = 0;
    for (size_t i = 0; i < nf; i++) {
        const char *nm = base(files[i].path);
        size_t nl = strlen(nm), k = nl - ((nl > 4 && !strcmp(nm + nl - 4, ".zst")) ? 4 : 0);
        char id[37];
        if (prev && prevk == k && !memcmp(prev, nm, k)) { free(files[i].path); continue; } /* duplicate copy */
        if (!chat_id_from_name(nm, id)) { free(files[i].path); continue; }
        prev = nm; prevk = k;
        Chat *ch = find_chat(cs, id);
        if (!ch) {
            if (cs->n == cs->cap) { cs->cap = cs->cap ? cs->cap * 2 : 64; cs->v = xrealloc(cs->v, cs->cap * sizeof(Chat)); }
            ch = &cs->v[cs->n++]; memset(ch, 0, sizeof *ch); memcpy(ch->id, id, 37); ch->title_home = -1;
        }
        struct stat st; long long sz = stat(files[i].path, &st) == 0 ? (long long)st.st_size : 0;
        if (ch->nseg == ch->capseg) { ch->capseg = ch->capseg ? ch->capseg * 2 : 4; ch->segs = xrealloc(ch->segs, ch->capseg * sizeof(Seg)); }
        Seg *s = &ch->segs[ch->nseg++];
        s->path = files[i].path; s->name = (char *)nm; s->size = sz; s->home = files[i].home;
        ch->bytes += sz;
        ch->homes |= 1u << files[i].home;
    }
    free(files);
    for (int h = 0; h < nh; h++) {
        size_t L = strlen(homes[h]) + 32; char *idx = xmalloc(L);
        snprintf(idx, L, "%s%csession_index.jsonl", homes[h], SEP);
        FILE *f = fopen(idx, "rb");
        if (f) { fclose(f); IdxCtx c = { cs, h }; read_lines(idx, index_line, &c); }
        free(idx);
    }
    for (size_t i = 0; i < cs->n; i++) if (!cs->v[i].title) cs->v[i].title = xstrdup("Untitled");
}

/* "1", "2", "1+2": which --home folders hold a chat's segments (1-based). */
static const char *homes_label(unsigned mask) {
    static char b[64];
    size_t n = 0; b[0] = 0;
    for (int h = 0; h < MAX_HOMES; h++)
        if (mask & (1u << h)) n += (size_t)snprintf(b + n, sizeof b - n, "%s%d", n ? "+" : "", h + 1);
    return b;
}

/* Working directory recorded in the chat's last segment header (session_meta). */
static int meta_line(const char *l, size_t n, void *vctx) {
    char **out = vctx;
    J *j = jparse(l, n);
    if (j) {
        const char *t = jgets(j, "type");
        if (t && !strcmp(t, "session_meta")) { const char *c = jgets(jget(j, "payload"), "cwd"); if (c) *out = xstrdup(c); }
        jfree(j);
    }
    return 1; /* first line only */
}
static const char *chat_cwd(Chat *c) {
    if (!c->cwd) {
        if (c->nseg) read_lines(c->segs[c->nseg - 1].path, meta_line, &c->cwd);
        if (!c->cwd) c->cwd = xstrdup("");
    }
    return c->cwd;
}
static const char *last_component(const char *p) {
    static char b[128];
    size_t n = strlen(p);
    while (n && (p[n - 1] == '\\' || p[n - 1] == '/')) n--;
    size_t s = n;
    while (s && p[s - 1] != '\\' && p[s - 1] != '/') s--;
    size_t k = n - s < sizeof b - 1 ? n - s : sizeof b - 1;
    memcpy(b, p + s, k); b[k] = 0;
    return b;
}

static const char *last_seg_name(const Chat *c) { return c->nseg ? c->segs[c->nseg - 1].name : ""; }
static int chat_recent_cmp(const void *a, const void *b) {
    /* newest activity first: compare segment start time embedded in last segment name */
    return strcmp(last_seg_name((const Chat *)b) + 8, last_seg_name((const Chat *)a) + 8);
}

/* ---------- message extraction ---------- */

enum { R_USER, R_ASSIST, R_COMMENT };
static const char *role_name[] = { "User", "Assistant", "Commentary" };
typedef struct { int role; char ts[20]; char *text; int turn; } Msg;
typedef struct { Msg *v; size_t n, cap; } Msgs;
static void msgs_add(Msgs *m, int role, const char *ts, char *text) {
    if (m->n == m->cap) { m->cap = m->cap ? m->cap * 2 : 128; m->v = xrealloc(m->v, m->cap * sizeof(Msg)); }
    Msg *x = &m->v[m->n++]; x->role = role; x->text = text; x->turn = 0;
    x->ts[0] = 0;
    if (ts) { /* 2026-11-17T10:58:29.123Z -> 2026-11-17 10:58Z */
        size_t n = strlen(ts) < 16 ? strlen(ts) : 16;
        memcpy(x->ts, ts, n); x->ts[n] = 0;
        if (n > 10 && x->ts[10] == 'T') x->ts[10] = ' ';
        if (n == 16) { x->ts[16] = 'Z'; x->ts[17] = 0; }
    }
}

typedef struct { Msgs done, legacy; Strs *seen; } SegCtx;

static int seen_check(Strs *s, const char *id) {
    for (size_t i = s->n; i-- > 0;) if (!strcmp(s->v[i], id)) return 1;
    strs_add(s, xstrdup(id)); return 0;
}

static char *clean(const char *s) {
    /* normalise newlines, strip terminal control chars */
    size_t n = strlen(s); char *o = xmalloc(n + 1), *q = o;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '\r') { *q++ = '\n'; if (i + 1 < n && s[i + 1] == '\n') i++; continue; }
        if ((c < 0x20 && c != '\n' && c != '\t') || c == 0x7f) { *q++ = '?'; continue; }
        *q++ = (char)c;
    }
    *q = 0; return o;
}

static int seg_line(const char *l, size_t n, void *vctx) {
    SegCtx *c = vctx;
    if (!interesting(l, n)) return 0;
    J *j = jparse(l, n);
    if (!j) return 0;
    J *p = jget(j, "payload");
    const char *type = jgets(j, "type"), *ts = jgets(j, "timestamp");
    if (!type || strcmp(type, "event_msg") || !p || p->t != J_OBJ) { jfree(j); return 0; }
    const char *pt = jgets(p, "type");
    if (pt && (!strcmp(pt, "user_message") || !strcmp(pt, "agent_message"))) {
        const char *m = jgets(p, "message");
        if (m) msgs_add(&c->legacy, !strcmp(pt, "user_message") ? R_USER : R_ASSIST, ts, clean(m));
    } else if (pt && !strcmp(pt, "item_completed")) {
        J *it = jget(p, "item");
        const char *itype = jgets(it, "type");
        int role = itype && !strcmp(itype, "UserMessage") ? R_USER : itype && !strcmp(itype, "AgentMessage") ? R_ASSIST : -1;
        const char *iid = jgets(it, "id");
        if (role >= 0 && !(iid && seen_check(c->seen, iid))) {
            J *ct = jget(it, "content");
            Buf b = {0};
            if (ct && ct->t == J_STR) buf_add(&b, ct->s, ct->len);
            else if (ct && ct->t == J_ARR)
                for (size_t i = 0; i < ct->n; i++) {
                    if (i) buf_adds(&b, "\n");
                    const char *tx = jgets(ct->kids[i], "text");
                    buf_adds(&b, tx ? tx : "[non-text content]");
                }
            int blank = 1;
            for (size_t i = 0; i < b.n; i++) if (!isspace((unsigned char)b.p[i])) { blank = 0; break; }
            if (!blank || role == R_USER) {
                const char *ph = jgets(it, "phase");
                if (role == R_ASSIST && ph && !strcmp(ph, "commentary")) role = R_COMMENT;
                msgs_add(&c->done, role, ts, clean(blank ? "[no text]" : b.p));
            }
            free(b.p);
        }
    }
    jfree(j);
    return 0;
}

static void load_messages(Chat *ch, Msgs *all) {
    Strs seen = {0};
    for (size_t s = 0; s < ch->nseg; s++) {
        SegCtx c = { {0}, {0}, &seen };
        read_lines(ch->segs[s].path, seg_line, &c);
        Msgs *use = c.done.n ? &c.done : &c.legacy, *drop = c.done.n ? &c.legacy : &c.done;
        for (size_t i = 0; i < use->n; i++) {
            if (all->n == all->cap) { all->cap = all->cap ? all->cap * 2 : 256; all->v = xrealloc(all->v, all->cap * sizeof(Msg)); }
            all->v[all->n++] = use->v[i];
        }
        for (size_t i = 0; i < drop->n; i++) free(drop->v[i].text);
        free(c.done.v); free(c.legacy.v);
    }
    int turn = 0;
    for (size_t i = 0; i < all->n; i++) { if (all->v[i].role == R_USER) turn++; all->v[i].turn = turn; }
    for (size_t i = 0; i < seen.n; i++) free(seen.v[i]);
    free(seen.v);
}

/* ---------- handoff: send a task to an existing chat via `codex exec resume` ---------- */

typedef struct {
    const char *task, *from, *callback, *codex, *model, *via, *wake;
    const char *if_busy;
    int read_only, verbose, dry_run, detach, no_wait, timeout_min;
} Handoff;

static char *handoff_prompt(const Handoff *h, const char *tag) {
    Buf b = {0};
    buf_adds(&b, "Handoff "); buf_adds(&b, tag);
    if (h->from) { buf_adds(&b, " from "); buf_adds(&b, h->from); }
    buf_adds(&b, " (sent with `codex-chats handoff`; the sender waits for your final message and cannot answer questions "
                 "mid-task: make reasonable choices and note them).\n\n");
    buf_adds(&b, h->task);
    buf_adds(&b, "\n\nWhen done, end with a short report: what you changed (files, commits), how you verified it, and what is still open.");
    return b.p;
}

static char *read_all_stdin(void) {
    Buf b = {0}; char tmp[65536]; size_t n;
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
#endif
    while ((n = fread(tmp, 1, sizeof tmp, stdin)) > 0) buf_add(&b, tmp, n);
    if (!b.p) buf_add(&b, "", 0);
    return b.p;
}

static void run_callback(const Handoff *h, const Chat *c, const char *folder, int code, const char *report) {
    if (!h->callback) return;
    char num[16]; snprintf(num, sizeof num, "%d", code);
#ifdef _WIN32
    SetEnvironmentVariableA("CODEX_HANDOFF_CHAT", c->id);
    SetEnvironmentVariableA("CODEX_HANDOFF_TITLE", c->title);
    SetEnvironmentVariableA("CODEX_HANDOFF_FOLDER", folder);
    SetEnvironmentVariableA("CODEX_HANDOFF_EXIT", num);
    _putenv_s("CODEX_HANDOFF_CHAT", c->id); _putenv_s("CODEX_HANDOFF_TITLE", c->title);
    _putenv_s("CODEX_HANDOFF_FOLDER", folder); _putenv_s("CODEX_HANDOFF_EXIT", num);
    FILE *p = _popen(h->callback, "wb");
#else
    setenv("CODEX_HANDOFF_CHAT", c->id, 1); setenv("CODEX_HANDOFF_TITLE", c->title, 1);
    setenv("CODEX_HANDOFF_FOLDER", folder, 1); setenv("CODEX_HANDOFF_EXIT", num, 1);
    FILE *p = popen(h->callback, "w");
#endif
    if (!p) { fprintf(stderr, "could not run callback: %s\n", h->callback); return; }
    fputs(report, p);
#ifdef _WIN32
    int rc = _pclose(p);
#else
    int rc = pclose(p);
#endif
    if (rc) fprintf(stderr, "callback exited with %d\n", rc);
}

#ifdef _WIN32
static wchar_t *to_w(const char *s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    wchar_t *w = xmalloc((size_t)n * sizeof(wchar_t));
    MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
    return w;
}
static char *from_w(const wchar_t *w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    char *s = xmalloc((size_t)n);
    WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, NULL, NULL);
    return s;
}
/* Append one argument quoted for CommandLineToArgvW / the MSVC runtime. */
static void quote_arg(Buf *b, const char *a) {
    if (*a && !strpbrk(a, " \t\n\v\"")) { buf_adds(b, a); return; }
    buf_adds(b, "\"");
    for (const char *p = a;; p++) {
        size_t bs = 0;
        while (*p == '\\') { bs++; p++; }
        if (!*p) { for (size_t i = 0; i < bs * 2; i++) buf_adds(b, "\\"); break; }
        if (*p == '"') { for (size_t i = 0; i < bs * 2 + 1; i++) buf_adds(b, "\\"); }
        else for (size_t i = 0; i < bs; i++) buf_adds(b, "\\");
        buf_add(b, p, 1);
    }
    buf_adds(b, "\"");
}
#endif

/* Locate the Codex CLI: --codex, $CODEX_EXE, PATH, then the desktop app's bundled copy. */
static char *find_codex(const char *opt) {
    if (opt) return xstrdup(opt);
    const char *e = getenv("CODEX_EXE");
    if (e && *e) return xstrdup(e);
#ifdef _WIN32
    wchar_t found[MAX_PATH];
    if (SearchPathW(NULL, L"codex.exe", NULL, MAX_PATH, found, NULL)) return from_w(found);
    const char *la = getenv("LOCALAPPDATA");
    if (la) {
        char dir[1024]; snprintf(dir, sizeof dir, "%s\\OpenAI\\Codex\\bin", la);
        DIR *d = opendir(dir); struct dirent *de; char *best = NULL; time_t bt = 0;
        while (d && (de = readdir(d))) {
            if (de->d_name[0] == '.') continue;
            char p[1400]; struct stat st;
            snprintf(p, sizeof p, "%s\\%s\\codex.exe", dir, de->d_name);
            if (!stat(p, &st) && (!best || st.st_mtime > bt)) { free(best); best = xstrdup(p); bt = st.st_mtime; }
        }
        if (d) closedir(d);
        if (best) return best;
    }
    return NULL;
#else
    const char *path = getenv("PATH");
    if (path) {
        char *cp = xstrdup(path), *save = NULL;
        for (char *t = strtok_r(cp, ":", &save); t; t = strtok_r(NULL, ":", &save)) {
            char p[4096]; snprintf(p, sizeof p, "%s/codex", t);
            if (!access(p, X_OK)) { free(cp); return xstrdup(p); }
        }
        free(cp);
    }
    return NULL;
#endif
}

static void handoff_args(const Handoff *h, const Chat *c, Strs *a, const char *exe) {
    strs_add(a, (char *)exe);
    strs_add(a, "exec"); strs_add(a, "resume"); strs_add(a, "--skip-git-repo-check");
    strs_add(a, "-c"); strs_add(a, h->read_only ? "sandbox_mode=\"read-only\"" : "sandbox_mode=\"workspace-write\"");
    if (h->model) { strs_add(a, "-m"); strs_add(a, (char *)h->model); }
    strs_add(a, (char *)c->id); strs_add(a, "-");
}

#ifdef _WIN32
typedef struct { HANDLE h; Buf *b; int echo; } Drain;
static DWORD WINAPI drain_thread(LPVOID v) {
    Drain *d = v; char tmp[8192]; DWORD n;
    while (ReadFile(d->h, tmp, sizeof tmp, &n, NULL) && n) {
        buf_add(d->b, tmp, n);
        if (d->echo) { fwrite(tmp, 1, n, stderr); fflush(stderr); }
    }
    return 0;
}
/* Run codex with prompt on stdin; capture stdout (final message) and stderr (progress). */
static int spawn_codex(Strs *args, const char *folder, const char *prompt, Buf *outb, Buf *errb, int verbose) {
    SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
    HANDLE inR, inW, outR, outW, errR, errW;
    if (!CreatePipe(&inR, &inW, &sa, 0) || !CreatePipe(&outR, &outW, &sa, 0) || !CreatePipe(&errR, &errW, &sa, 0)) return -1;
    SetHandleInformation(inW, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(outR, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(errR, HANDLE_FLAG_INHERIT, 0);
    Buf cl = {0};
    for (size_t i = 0; i < args->n; i++) { if (i) buf_adds(&cl, " "); quote_arg(&cl, args->v[i]); }
    wchar_t *wcl = to_w(cl.p), *wdir = to_w(folder);
    STARTUPINFOW si; memset(&si, 0, sizeof si); si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES; si.hStdInput = inR; si.hStdOutput = outW; si.hStdError = errW;
    PROCESS_INFORMATION pi;
    BOOL ok = CreateProcessW(NULL, wcl, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, wdir, &si, &pi);
    CloseHandle(inR); CloseHandle(outW); CloseHandle(errW);
    free(wcl); free(wdir); free(cl.p);
    if (!ok) { CloseHandle(inW); CloseHandle(outR); CloseHandle(errR); return -1; }
    Drain dout = { outR, outb, 0 }, derr = { errR, errb, verbose };
    HANDLE t1 = CreateThread(NULL, 0, drain_thread, &dout, 0, NULL), t2 = CreateThread(NULL, 0, drain_thread, &derr, 0, NULL);
    DWORD w; size_t len = strlen(prompt), off = 0;
    while (off < len && WriteFile(inW, prompt + off, (DWORD)(len - off > 65536 ? 65536 : len - off), &w, NULL)) off += w;
    CloseHandle(inW);
    WaitForSingleObject(pi.hProcess, INFINITE);
    WaitForSingleObject(t1, INFINITE); WaitForSingleObject(t2, INFINITE);
    DWORD code = 1; GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread); CloseHandle(t1); CloseHandle(t2); CloseHandle(outR); CloseHandle(errR);
    return (int)code;
}
/* Re-launch this same command without --detach as a background process that outlives the caller. */
static int detach_self(int argc, char **argv, const char *task_from_stdin) {
    wchar_t self[MAX_PATH]; GetModuleFileNameW(NULL, self, MAX_PATH);
    char *selfu = from_w(self);
    Buf cl = {0}; quote_arg(&cl, selfu);
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--detach")) continue;
        buf_adds(&cl, " ");
        quote_arg(&cl, task_from_stdin && !strcmp(argv[i], "-") ? task_from_stdin : argv[i]);
    }
    wchar_t *wcl = to_w(cl.p);
    STARTUPINFOW si; memset(&si, 0, sizeof si); si.cb = sizeof si;
    PROCESS_INFORMATION pi;
    BOOL ok = CreateProcessW(self, wcl, NULL, NULL, FALSE, DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP | CREATE_NO_WINDOW | CREATE_BREAKAWAY_FROM_JOB, NULL, NULL, &si, &pi);
    if (!ok) ok = CreateProcessW(self, wcl, NULL, NULL, FALSE, DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP | CREATE_NO_WINDOW, NULL, NULL, &si, &pi);
    free(wcl); free(cl.p); free(selfu);
    if (!ok) { fprintf(stderr, "could not start detached handoff (error %lu)\n", GetLastError()); return 1; }
    printf("handoff started in background (pid %lu); the report goes to --callback when Codex finishes\n", pi.dwProcessId);
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    return 0;
}
#else
static int spawn_codex(Strs *args, const char *folder, const char *prompt, Buf *outb, Buf *errb, int verbose) {
    int in[2], o[2], e[2];
    if (pipe(in) || pipe(o) || pipe(e)) return -1;
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (!pid) {
        dup2(in[0], 0); dup2(o[1], 1); dup2(e[1], 2);
        close(in[0]); close(in[1]); close(o[0]); close(o[1]); close(e[0]); close(e[1]);
        if (chdir(folder)) { perror("chdir"); _exit(127); }
        char **av = xmalloc((args->n + 1) * sizeof(char *));
        for (size_t i = 0; i < args->n; i++) av[i] = args->v[i];
        av[args->n] = NULL;
        execv(av[0], av); perror("exec"); _exit(127);
    }
    close(in[0]); close(o[1]); close(e[1]);
    signal(SIGPIPE, SIG_IGN);
    size_t len = strlen(prompt), off = 0;
    while (off < len) { ssize_t w = write(in[1], prompt + off, len - off); if (w <= 0) break; off += (size_t)w; }
    close(in[1]);
    struct pollfd pf[2] = { { o[0], POLLIN, 0 }, { e[0], POLLIN, 0 } };
    int open_n = 2; char tmp[8192];
    while (open_n) {
        if (poll(pf, 2, -1) < 0) break;
        for (int k = 0; k < 2; k++) if (pf[k].fd >= 0 && pf[k].revents) {
            ssize_t n = read(pf[k].fd, tmp, sizeof tmp);
            if (n <= 0) { close(pf[k].fd); pf[k].fd = -1; open_n--; continue; }
            buf_add(k ? errb : outb, tmp, (size_t)n);
            if (k && verbose) fwrite(tmp, 1, (size_t)n, stderr);
        }
    }
    int st = 0; waitpid(pid, &st, 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : 1;
}
static int detach_self(int argc, char **argv, const char *task_from_stdin) {
    (void)argc; (void)argv; (void)task_from_stdin;
    pid_t pid = fork();
    if (pid < 0) return 1;
    if (pid) { printf("handoff started in background (pid %d); the report goes to --callback when Codex finishes\n", (int)pid); exit(0); }
    setsid();
    if (!freopen("/dev/null", "w", stdout) || !freopen("/dev/null", "w", stderr)) _exit(1);
    return -1; /* child: continue */
}
#endif

/* Scan a chat's session files: is a turn running, and which turn did our tagged message land in?
   A message queued while a turn runs may be steered into that turn, so we follow the turn_id of
   our own UserMessage (found by its handoff tag), not "the next queued turn". */
typedef struct {
    const char *tag;                 /* unique text in our message, or NULL */
    char turn[64]; int state;        /* our turn: 0 not seen, 1 running, 2 done, 3 aborted */
    char *report;
    char open_turn[64]; int busy;    /* last task_started without its task_complete */
} Watch;
static int watch_line(const char *l, size_t n, void *v) {
    Watch *w = v;
    size_t hn = n < 400 ? n : 400;
    if (!memfind(l, hn, "\"event_msg\"")) return 0;
    int st = memfind(l, hn, "\"task_started\"") != NULL, cp = memfind(l, hn, "\"task_complete\"") != NULL;
    int ab = memfind(l, hn, "\"turn_aborted\"") != NULL || memfind(l, hn, "\"task_aborted\"") != NULL;
    int mine = w->tag && w->state == 0 && memfind(l, n, "\"UserMessage\"") && memfind(l, n, w->tag);
    if (!st && !cp && !ab && !mine) return 0;
    J *j = jparse(l, n);
    if (!j) return 0;
    J *p = jget(j, "payload");
    const char *tid = jgets(p, "turn_id");
    if (tid) {
        if (mine) { snprintf(w->turn, sizeof w->turn, "%s", tid); w->state = 1; }
        else if (st) { snprintf(w->open_turn, sizeof w->open_turn, "%s", tid); w->busy = 1; }
        else if (cp || ab) {
            if (!strcmp(tid, w->open_turn)) w->busy = 0;
            if (w->state == 1 && !strcmp(tid, w->turn)) {
                const char *m = jgets(p, "last_agent_message"), *em = jgets(jget(p, "error"), "message");
                J *er = jget(p, "error");
                int failed = er && er->t == J_OBJ; /* e.g. model_not_found, usage limit: the turn "completes" with an error */
                w->state = cp && !failed ? 2 : 3;
                if (failed) {
                    Buf b = {0};
                    buf_adds(&b, "Codex could not run the task: "); buf_adds(&b, em ? em : "unknown error");
                    if (m && *m) { buf_adds(&b, "\n\nLast message before the error:\n"); buf_adds(&b, m); }
                    w->report = b.p;
                } else w->report = xstrdup(m && *m ? m : cp ? "(Codex finished the turn without a final message)" : "(the turn was aborted)");
            }
        }
    }
    jfree(j);
    return w->state >= 2;
}
static void scan_chat(Chat *c, Watch *w) {
    const char *tag = w->tag;
    free(w->report); memset(w, 0, sizeof *w); w->tag = tag;
    for (size_t s = 0; s < c->nseg && w->state < 2; s++) read_lines(c->segs[s].path, watch_line, w);
}
/* Codex unpacks an old chat (.jsonl.zst -> .jsonl) when it reopens it, so a known path can vanish. */
static int segs_missing(const Chat *c) {
    struct stat st;
    for (size_t s = 0; s < c->nseg; s++) if (stat(c->segs[s].path, &st)) return 1;
    return 0;
}
static void sleep_ms(int ms) {
#ifdef _WIN32
    Sleep((DWORD)ms);
#else
    usleep((useconds_t)ms * 1000);
#endif
}

static int do_handoff(Handoff *h, Chat *c, const char *const *homes, int nh, int argc, char **argv) {
    int from_stdin = !strcmp(h->task, "-");
    if (from_stdin) h->task = read_all_stdin();
    if (!*h->task) { fprintf(stderr, "handoff task is empty\n"); return 2; }
    if (h->detach && !h->callback) { fprintf(stderr, "--detach needs --callback (otherwise the report is lost)\n"); return 2; }
    int via_app = !h->via || !strcmp(h->via, "app");
#ifdef _WIN32
    const char *wake = h->wake ? h->wake : "link";
#else
    const char *wake = h->wake ? h->wake : "resume";
#endif
    if (strcmp(wake, "link") && strcmp(wake, "resume") && strcmp(wake, "none")) { fprintf(stderr, "--wake must be link, resume or none\n"); return 2; }
    if (!via_app && strcmp(h->via, "exec")) { fprintf(stderr, "--via must be app or exec\n"); return 2; }
    if (via_app && (h->read_only || h->model)) fprintf(stderr, "note: --read-only/--model apply only to --via exec; a queued message uses the chat's own settings\n");
    const char *folder = chat_cwd(c);
    char *exe = find_codex(h->codex);
    char tag[40];
    if (h->dry_run) snprintf(tag, sizeof tag, "[hid-dryrun]");
    else {
#ifdef _WIN32
        unsigned pid = (unsigned)GetCurrentProcessId();
#else
        unsigned pid = (unsigned)getpid();
#endif
        snprintf(tag, sizeof tag, "[hid-%08lx%04x]", (unsigned long)time(NULL), pid & 0xffff);
    }
    char *prompt = handoff_prompt(h, tag);
    const char *if_busy = h->if_busy ? h->if_busy : "wait";
    if (strcmp(if_busy, "wait") && strcmp(if_busy, "queue") && strcmp(if_busy, "fail")) { fprintf(stderr, "--if-busy must be wait, queue or fail\n"); return 2; }
    Strs args = {0};
    if (via_app) {
        strs_add(&args, exe ? exe : "codex");
        strs_add(&args, "queue"); strs_add(&args, "--thread"); strs_add(&args, c->id);
        strs_add(&args, "--message"); strs_add(&args, prompt);
        if (!strcmp(wake, "resume")) strs_add(&args, "--resume"); /* resume on the local app-server daemon */
    } else handoff_args(h, c, &args, exe ? exe : "codex");
    if (h->dry_run) {
        printf("chat:     %s\ntitle:    %s\nfolder:   %s\nvia:      %s\ncodex:    %s\nargs:    ", c->id, c->title, folder,
               via_app ? "app (codex queue + wake link)" : "exec (codex exec resume)", exe ? exe : "(not found)");
        for (size_t i = 1; i < args.n; i++) printf(" %s", args.v[i] == prompt ? "<prompt>" : args.v[i]);
        if (via_app) printf("\nwake:     %s\nif busy:  %s", wake, if_busy);
        printf("\nwait:     %s\ncallback: %s\ndetach:   %s\n--- prompt ---\n%s\n", h->no_wait ? "no" : "yes",
               h->callback ? h->callback : "(none)", h->detach ? "yes" : "no", prompt);
        return 0;
    }
    if (!exe) { fprintf(stderr, "Codex CLI not found. Install Codex, or pass --codex PATH / set CODEX_EXE.\n"); return 1; }
    struct stat st;
    if (!*folder || stat(folder, &st) || !S_ISDIR(st.st_mode)) {
        fprintf(stderr, "chat %s has no usable working folder (%s)\n", c->id, *folder ? folder : "none recorded"); return 1;
    }
    if (h->detach) {
        int r = detach_self(argc, argv, from_stdin ? h->task : NULL);
        if (r >= 0) return r;
    }
    if (via_app) {
        Watch w; memset(&w, 0, sizeof w); w.tag = tag;
        double waited = 0, limit = (h->timeout_min > 0 ? h->timeout_min : 120) * 60.0;
        Chats cs2 = {0}; Chat *c2 = c; int polls = 0;
        /* A message queued during a running turn is steered into it and derails that work: wait for idle. */
        scan_chat(c2, &w);
        if (w.busy && strcmp(if_busy, "queue")) {
            if (!strcmp(if_busy, "fail")) { fprintf(stderr, "\"%s\" has a turn running; not sending (--if-busy fail)\n", c->title); return 1; }
            fprintf(stderr, "\"%s\" has a turn running; waiting for it to finish before queueing ...\n", c->title);
            while (w.busy && waited < limit) {
                sleep_ms(3000); waited += 3;
                if (++polls % 20 == 0 || segs_missing(c2)) { free_chats(&cs2); load_chats(homes, nh, &cs2); c2 = find_chat(&cs2, c->id); if (!c2) c2 = c; }
                scan_chat(c2, &w);
            }
            if (w.busy) {
                const char *m = "Timed out waiting for the chat's running turn to finish; nothing was sent.";
                puts(m); run_callback(h, c, folder, 1, m); return 1;
            }
            sleep_ms(2000); /* let the user's follow-up, if any, land first */
        }
        Buf ob = {0}, eb = {0};
        int code = spawn_codex(&args, folder, "", &ob, &eb, h->verbose);
        if (code != 0) {
            fprintf(stderr, "codex queue failed (exit %d)\n", code);
            if (ob.p) fwrite(ob.p, 1, ob.n, stderr);
            if (eb.p) fwrite(eb.p, 1, eb.n, stderr);
            return 1;
        }
#ifdef _WIN32
        if (!strcmp(wake, "link")) { char link[128]; snprintf(link, sizeof link, "codex://threads/wake/%s", c->id);
          wchar_t *wl = to_w(link);
          if ((INT_PTR)ShellExecuteW(NULL, L"open", wl, NULL, NULL, SW_SHOWNOACTIVATE) <= 32)
              fprintf(stderr, "warning: could not open %s; the message stays queued until the chat is opened in the Codex app\n", link);
          free(wl); }
#else
        if (!strcmp(wake, "link")) fprintf(stderr, "note: --wake link works only on Windows; use resume, or open the chat in the Codex app\n");
#endif
        fprintf(stderr, "queued for \"%s\"; the Codex app runs it in that chat\n", c->title);
        if (h->no_wait) { puts("queued"); return 0; }
        int announced = 0;
        for (;;) {
            if (++polls % 20 == 0 || segs_missing(c2)) { /* new segment files about once a minute, moved ones at once */
                free_chats(&cs2); load_chats(homes, nh, &cs2);
                c2 = find_chat(&cs2, c->id); if (!c2) c2 = c;
            }
            scan_chat(c2, &w);
            if (w.state == 1 && !announced) { fprintf(stderr, "Codex picked up the message (turn %s) ...\n", w.turn); announced = 1; }
            if (w.state >= 2 || waited >= limit) break;
            sleep_ms(3000); waited += 3;
        }
        int ok = w.state == 2;
        Buf report = {0};
        if (w.state >= 2) buf_adds(&report, w.report);
        else {
            char m[256];
            snprintf(m, sizeof m, "Timed out after %.0f min: %s. It may still run in the Codex app; check with `codex-chats read %s`.",
                     limit / 60, w.state ? "the turn started but has not finished" : "the queued message was not picked up", c->id);
            buf_adds(&report, m);
        }
        fwrite(report.p, 1, report.n, stdout);
        if (report.n && report.p[report.n - 1] != '\n') putchar('\n');
        fflush(stdout);
        run_callback(h, c, folder, ok ? 0 : 1, report.p);
        return ok ? 0 : 1;
    }
    fprintf(stderr, "handing off to \"%s\" in %s ...\n", c->title, folder);
    Buf ob = {0}, eb = {0};
    int code = spawn_codex(&args, folder, prompt, &ob, &eb, h->verbose);
    if (code < 0) { fprintf(stderr, "could not start %s\n", exe); return 1; }
    if (!ob.p) buf_add(&ob, "", 0);
    if (!eb.p) buf_add(&eb, "", 0);
    Buf report = {0};
    if (code == 0 && ob.n) buf_add(&report, ob.p, ob.n);
    else {
        char hdr[64]; snprintf(hdr, sizeof hdr, "Codex exited with %d.\n", code);
        buf_adds(&report, hdr);
        if (ob.n) { buf_adds(&report, ob.p); buf_adds(&report, "\n"); }
        size_t keep = eb.n > 4000 ? 4000 : eb.n, s = eb.n - keep;
        while (s < eb.n && ((unsigned char)eb.p[s] & 0xC0) == 0x80) s++;
        if (keep) { buf_adds(&report, "--- end of Codex log ---\n"); buf_add(&report, eb.p + s, eb.n - s); }
        if (memfind(eb.p, eb.n, "already has an active writer"))
            buf_adds(&report, "\nHint: the Codex app has this chat loaded and owns it. Close the chat in the Codex app "
                              "(or quit the app), then send the handoff again.\n");
    }
    if (!report.p) buf_add(&report, "", 0);
    fwrite(report.p, 1, report.n, stdout);
    if (report.n && report.p[report.n - 1] != '\n') putchar('\n');
    fflush(stdout);
    run_callback(h, c, folder, code, report.p);
    return code ? 1 : 0;
}

/* ---------- output ---------- */

static void out(const char *s, size_t n) { fwrite(s, 1, n, stdout); }

static void human_size(long long b, char *o, size_t n) {
    if (b >= 1 << 20) snprintf(o, n, "%.1fM", (double)b / (1 << 20));
    else snprintf(o, n, "%lldK", (b + 1023) / 1024);
}

static void usage(void) {
    fputs(
"codex-chats - read local Codex chats in memory (no files written)\n"
"\n"
"usage: codex-chats [--home DIR]... <command> [options]\n"
"  list  [--search TEXT] [--project TEXT] [--all]\n"
"                                          chats, newest first (Guardian reviews hidden unless --all);\n"
"                                          --project matches the chat's recorded working folder\n"
"  files <chatId>                          segment files of a chat\n"
"  read  <chatId> [--users] [--commentary] [--turns A-B] [--offset N] [--max N]\n"
"                                          print conversation as markdown (default --max 60000 chars;\n"
"                                          next offset is printed to stderr)\n"
"  stats <chatId>                          folder, turns, messages and characters by role\n"
"  grep  <text> [--id chatId] [--project TEXT] [--users] [--commentary] [--all] [--limit N]\n"
"                                          case-insensitive search in messages; prints chat/turn/snippet\n"
"  handoff <chatId> <task|-> [--via app|exec] [--no-wait] [--timeout MIN] [--callback CMD] [--detach]\n"
"          [--from NAME] [--read-only] [--model M] [--codex PATH] [--verbose] [--dry-run]\n"
"                                          send a task to that existing chat, wait, print Codex's final\n"
"                                          report. '-' reads the task from stdin.\n"
"                                          --via app (default): `codex queue` + codex://threads/wake link; the\n"
"                                          Codex app runs it in the chat, even while the chat is open there.\n"
"                                          If a turn is running, waits for it first (--if-busy wait|queue|fail;\n"
"                                          a message queued mid-turn is steered into that turn). Follows the\n"
"                                          turn its tagged message lands in (--timeout, default 120 min).\n"
"                                          --wake link|resume|none: how the app is told (default: link on\n"
"                                          Windows, `codex queue --resume` elsewhere; none = when next opened).\n"
"                                          --via exec: `codex exec resume` in the chat's folder (fails while\n"
"                                          the app has the chat loaded); --read-only and --model apply here.\n"
"                                          --callback CMD: shell command run afterwards with the report on\n"
"                                          stdin and CODEX_HANDOFF_CHAT/_TITLE/_FOLDER/_EXIT set.\n"
"                                          --detach: return at once, run in background (needs --callback).\n"
"\n"
"  --version\n"
"\n"
"--home may be repeated to merge chats from several Codex folders (e.g. a Windows\n"
"drive mounted on Linux). Without --home: the folders listed in CODEX_CHATS_HOMES\n"
"(separated by ';', or also ':' outside Windows), else %CODEX_HOME% or\n"
"%USERPROFILE%\\.codex (Linux/macOS: $CODEX_HOME or ~/.codex).\n"
"With several folders, list shows a 'home' column (1 = first folder) and the\n"
"first folder wins when the same session file exists in more than one.\n"
"Reading never writes files. handoff runs Codex, which adds the new turn to the chat's own session file.\n", stderr);
}

static int parse_range(const char *s, int *a, int *b) {
    char *e; long x = strtol(s, &e, 10);
    if (e == s) return 0;
    if (*e == 0) { *a = *b = (int)x; return 1; }
    if (*e != '-') return 0;
    long y = strtol(e + 1, &e, 10);
    if (*e) return 0;
    *a = (int)x; *b = (int)y; return 1;
}

int main(int argc, char **argv) {
#ifdef _WIN32
    _setmode(_fileno(stdout), _O_BINARY);
    SetConsoleOutputCP(CP_UTF8);
    { /* use the real (UTF-16) command line so non-ASCII task text survives */
        int wn = 0; wchar_t **wv = CommandLineToArgvW(GetCommandLineW(), &wn);
        if (wv && wn == argc) { argv = xmalloc(((size_t)wn + 1) * sizeof(char *)); for (int i = 0; i < wn; i++) argv[i] = from_w(wv[i]); argv[wn] = NULL; }
    }
#endif
    Handoff ho; memset(&ho, 0, sizeof ho);
    const char *arg2 = NULL;
    const char *homes[MAX_HOMES]; int nh = 0;
    const char *cmd = NULL, *arg = NULL, *search = NULL, *idopt = NULL, *project = NULL;
    int all = 0, users = 0, commentary = 0, ta = 0, tb = 0, has_turns = 0, limit = 50;
    long long offset = 0, maxc = 60000;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--home") && i + 1 < argc) {
            if (nh == MAX_HOMES) { fprintf(stderr, "at most %d --home folders\n", MAX_HOMES); return 2; }
            homes[nh++] = argv[++i];
        }
        else if (!strcmp(a, "--search") && i + 1 < argc) search = argv[++i];
        else if (!strcmp(a, "--id") && i + 1 < argc) idopt = argv[++i];
        else if (!strcmp(a, "--project") && i + 1 < argc) project = argv[++i];
        else if (!strcmp(a, "--version")) { puts("codex-chats " CODEX_CHATS_VERSION); return 0; }
        else if (!strcmp(a, "--all")) all = 1;
        else if (!strcmp(a, "--users")) users = 1;
        else if (!strcmp(a, "--commentary")) commentary = 1;
        else if (!strcmp(a, "--turns") && i + 1 < argc) { if (!parse_range(argv[++i], &ta, &tb)) { usage(); return 2; } has_turns = 1; }
        else if (!strcmp(a, "--turn") && i + 1 < argc) { if (!parse_range(argv[++i], &ta, &tb)) { usage(); return 2; } has_turns = 1; }
        else if (!strcmp(a, "--offset") && i + 1 < argc) offset = atoll(argv[++i]);
        else if (!strcmp(a, "--max") && i + 1 < argc) maxc = atoll(argv[++i]);
        else if (!strcmp(a, "--limit") && i + 1 < argc) limit = atoi(argv[++i]);
        else if (!strcmp(a, "--callback") && i + 1 < argc) ho.callback = argv[++i];
        else if (!strcmp(a, "--from") && i + 1 < argc) ho.from = argv[++i];
        else if (!strcmp(a, "--codex") && i + 1 < argc) ho.codex = argv[++i];
        else if (!strcmp(a, "--model") && i + 1 < argc) ho.model = argv[++i];
        else if (!strcmp(a, "--read-only")) ho.read_only = 1;
        else if (!strcmp(a, "--verbose")) ho.verbose = 1;
        else if (!strcmp(a, "--dry-run")) ho.dry_run = 1;
        else if (!strcmp(a, "--detach")) ho.detach = 1;
        else if (!strcmp(a, "--no-wait")) ho.no_wait = 1;
        else if (!strcmp(a, "--wake") && i + 1 < argc) ho.wake = argv[++i];
        else if (!strcmp(a, "--if-busy") && i + 1 < argc) ho.if_busy = argv[++i];
        else if (!strcmp(a, "--via") && i + 1 < argc) ho.via = argv[++i];
        else if (!strcmp(a, "--timeout") && i + 1 < argc) ho.timeout_min = atoi(argv[++i]);
        else if (!strcmp(a, "-h") || !strcmp(a, "--help")) { usage(); return 0; }
        else if (a[0] == '-' && a[1] == '-') { fprintf(stderr, "unknown option %s\n", a); usage(); return 2; }
        else if (!cmd) cmd = a;
        else if (!arg) arg = a;
        else if (!arg2) arg2 = a;
        else { usage(); return 2; }
    }
    if (!cmd) { usage(); return 2; }

    char homebuf[4096];
    const char *hl = getenv("CODEX_CHATS_HOMES");
    if (!nh && hl && *hl) {
#ifdef _WIN32
        const char *seps = ";";
#else
        const char *seps = ";:";
#endif
        char *list = xstrdup(hl);
        for (char *t = strtok(list, seps); t; t = strtok(NULL, seps)) {
            if (!*t) continue;
            if (nh == MAX_HOMES) { fprintf(stderr, "at most %d folders in CODEX_CHATS_HOMES\n", MAX_HOMES); return 2; }
            homes[nh++] = t; /* list stays allocated for the life of the process */
        }
    }
    if (!nh) {
        const char *ch = getenv("CODEX_HOME");
        if (ch && *ch) homes[nh++] = ch;
        else {
            const char *up = getenv("USERPROFILE");
            if (!up || !*up) up = getenv("HOME");
            if (!up) { fprintf(stderr, "Set --home\n"); return 2; }
            snprintf(homebuf, sizeof homebuf, "%s%c.codex", up, SEP);
            homes[nh++] = homebuf;
        }
    }

    Chats cs = {0};
    load_chats(homes, nh, &cs);
    qsort(cs.v, cs.n, sizeof(Chat), chat_recent_cmp);

    if (!strcmp(cmd, "list")) {
        if (nh > 1) {
            for (int h = 0; h < nh; h++) printf("# home %d: %s\n", h + 1, homes[h]);
            printf("%-36s  %-16s  %4s  %-5s  %7s  %-20s  %s\n", "id", "last segment", "segs", "home", "size", "project", "title");
        } else
            printf("%-36s  %-16s  %4s  %7s  %-20s  %s\n", "id", "last segment", "segs", "size", "project", "title");
        for (size_t i = 0; i < cs.n; i++) {
            Chat *c = &cs.v[i];
            if (!all && !strcmp(c->title, "Guardian review")) continue;
            if (search && !ci_contains(c->title, search)) continue;
            if (project && !ci_contains(chat_cwd(c), project)) continue;
            char sz[32], when[17] = {0};
            human_size(c->bytes, sz, sizeof sz);
            const char *ln = last_seg_name(c);
            if (strlen(ln) >= 24) { memcpy(when, ln + 8, 16); when[10] = ' '; when[13] = ':'; }
            if (nh > 1)
                printf("%-36s  %-16s  %4zu  %-5s  %7s  %-20.20s  %s\n", c->id, when, c->nseg, homes_label(c->homes), sz, last_component(chat_cwd(c)), c->title);
            else
                printf("%-36s  %-16s  %4zu  %7s  %-20.20s  %s\n", c->id, when, c->nseg, sz, last_component(chat_cwd(c)), c->title);
        }
        return 0;
    }

    if (!strcmp(cmd, "grep")) {
        if (!arg) { usage(); return 2; }
        int hits = 0;
        for (size_t i = 0; i < cs.n && hits < limit; i++) {
            Chat *c = &cs.v[i];
            if (idopt ? strcmp(c->id, idopt) != 0 : (!all && !strcmp(c->title, "Guardian review"))) continue;
            if (project && !idopt && !ci_contains(chat_cwd(c), project)) continue;
            Msgs m = {0};
            load_messages(c, &m);
            for (size_t k = 0; k < m.n && hits < limit; k++) {
                Msg *x = &m.v[k];
                if (x->role == R_COMMENT && !commentary) continue;
                if (users && x->role != R_USER) continue;
                /* find first match position */
                size_t nl = strlen(arg), tl = strlen(x->text), pos = (size_t)-1;
                for (size_t q = 0; q + nl <= tl; q++) {
                    size_t r = 0;
                    while (r < nl && tolower((unsigned char)x->text[q + r]) == tolower((unsigned char)arg[r])) r++;
                    if (r == nl) { pos = q; break; }
                }
                if (pos == (size_t)-1) continue;
                size_t s = pos > 120 ? pos - 120 : 0, e = pos + nl + 160 < tl ? pos + nl + 160 : tl;
                while (s > 0 && ((unsigned char)x->text[s] & 0xC0) == 0x80) s--;
                while (e < tl && ((unsigned char)x->text[e] & 0xC0) == 0x80) e++;
                printf("%s  T%d  %-10s %s  [%s]\n  ", c->id, x->turn, role_name[x->role], x->ts, c->title);
                for (size_t q = s; q < e; q++) putchar(x->text[q] == '\n' ? ' ' : x->text[q]);
                printf("\n");
                hits++;
            }
            for (size_t k = 0; k < m.n; k++) free(m.v[k].text);
            free(m.v);
        }
        if (hits >= limit) fprintf(stderr, "Stopped at --limit %d hits\n", limit);
        return 0;
    }

    if (!arg) { usage(); return 2; }
    Chat *c = find_chat(&cs, arg);
    if (!c) { fprintf(stderr, "Chat %s not found. Use: codex-chats list\n", arg); return 1; }

    if (!strcmp(cmd, "files")) {
        for (size_t s = 0; s < c->nseg; s++) {
            char sz[32]; human_size(c->segs[s].size, sz, sizeof sz);
            printf("%7s  %s\n", sz, c->segs[s].path);
        }
        return 0;
    }

    if (!strcmp(cmd, "handoff")) {
        if (!arg2) { usage(); return 2; }
        ho.task = arg2;
        return do_handoff(&ho, c, homes, nh, argc, argv);
    }

    Msgs m = {0};
    load_messages(c, &m);

    if (!strcmp(cmd, "stats")) {
        size_t cnt[3] = {0}, chars[3] = {0};
        int turns = 0;
        for (size_t i = 0; i < m.n; i++) { cnt[m.v[i].role]++; chars[m.v[i].role] += strlen(m.v[i].text); if (m.v[i].turn > turns) turns = m.v[i].turn; }
        printf("chat:     %s\ntitle:    %s\nfolder:   %s\nsegments: %zu (%lld bytes on disk)\nturns:    %d\n", c->id, c->title, chat_cwd(c), c->nseg, c->bytes, turns);
        if (nh > 1) printf("homes:    %s\n", homes_label(c->homes));
        for (int r = 0; r < 3; r++) printf("%-10s %6zu messages %9zu chars\n", role_name[r], cnt[r], chars[r]);
        if (m.n) printf("first:    %s\nlast:     %s\n", m.v[0].ts, m.v[m.n - 1].ts);
        return 0;
    }

    if (!strcmp(cmd, "read")) {
        Buf b = {0};
        buf_adds(&b, "# "); buf_adds(&b, c->title); buf_adds(&b, "\n\n");
        for (size_t i = 0; i < m.n; i++) {
            Msg *x = &m.v[i];
            if (x->role == R_COMMENT && !commentary) continue;
            if (users && x->role != R_USER) continue;
            if (has_turns && (x->turn < ta || x->turn > tb)) continue;
            char hdr[96];
            snprintf(hdr, sizeof hdr, "## T%d %s · %s\n\n", x->turn, role_name[x->role], x->ts);
            buf_adds(&b, hdr); buf_adds(&b, x->text); buf_adds(&b, "\n\n");
        }
        if (!b.p) buf_add(&b, "", 0);
        long long total = (long long)b.n;
        if (offset > total) { fprintf(stderr, "offset %lld beyond end (%lld chars)\n", offset, total); return 1; }
        long long end = maxc > 0 && offset + maxc < total ? offset + maxc : total;
        /* don't cut inside a UTF-8 sequence */
        while (end < total && ((unsigned char)b.p[end] & 0xC0) == 0x80) end++;
        out(b.p + offset, (size_t)(end - offset));
        if (end < total) fprintf(stderr, "\n[truncated: %lld of %lld chars shown; continue with --offset %lld]\n", end - offset, total, end);
        return 0;
    }

    usage();
    return 2;
}
