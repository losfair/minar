/* minar: a minimal agent runtime driving claude / codex / agy as one resident
 * child per context window. C11 + POSIX + jansson + libedit.
 * cc -std=c11 -O2 -Wall -Wextra -o minar minar.c -ljansson -ledit */
#define _XOPEN_SOURCE 700
#include <dirent.h>
#include <editline/readline.h>
#include <errno.h>
#include <jansson.h>
#include <locale.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define OUT_MAX 32768      /* tool.out kept as head 16 KB + tail 16 KB */
#define SLOTS 32           /* claude: pending parallel tool_use */
#define DIGEST_SOFT 8192
#define DIGEST_HARD 16384
#define PROJECT_SOFT 24576
#define WIN_FALLBACK 200000

/* ---------- 1. buffers, line reader, UTF-8, clipping ---------- */

typedef struct { char *p; size_t n, cap; } Buf;

static void buf_grow(Buf *b, size_t n) {
    if (b->n + n + 1 > b->cap) { b->cap = (b->n + n + 1) * 2; b->p = realloc(b->p, b->cap); }
}
static void buf_add(Buf *b, const char *s, size_t n) {
    buf_grow(b, n);
    memcpy(b->p + b->n, s, n);
    b->p[b->n += n] = 0;
}
static void buf_fmt(Buf *b, const char *fmt, ...) {
    va_list ap;
    for (size_t want = 256;;) {
        buf_grow(b, want);
        va_start(ap, fmt);
        size_t n = vsnprintf(b->p + b->n, b->cap - b->n, fmt, ap);
        va_end(ap);
        if (n < b->cap - b->n) { b->n += n; return; }
        want = n;
    }
}
static char *cat(const char *a, const char *b) { Buf r = {0}; buf_fmt(&r, "%s%s", a, b); return r.p; }

/* O(n) raw-fd line reader shared by child stdout, mid-turn stdin, and piped REPL. */
typedef struct { int fd; char *b; size_t len, off, scan, cap; } Rd;

static int rd_pop(Rd *r, char **out) {
    if (r->scan < r->off) r->scan = r->off;
    char *nl = r->len > r->scan ? memchr(r->b + r->scan, '\n', r->len - r->scan) : NULL;
    if (!nl) { r->scan = r->len; return 0; }
    *nl = 0;
    *out = r->b + r->off;
    r->off = r->scan = (size_t)(nl + 1 - r->b);
    return 1;
}
static int rd_feed(Rd *r) {
    if (r->off) {
        memmove(r->b, r->b + r->off, r->len - r->off);
        r->len -= r->off;
        r->scan = r->scan > r->off ? r->scan - r->off : 0;
        r->off = 0;
    }
    if (r->cap - r->len < 4096) { r->cap = r->cap * 2 + 65536; r->b = realloc(r->b, r->cap); }
    ssize_t k = read(r->fd, r->b + r->len, r->cap - r->len - 1);
    if (k < 0 && errno == EINTR) return -1;
    if (k > 0) { r->len += (size_t)k; return 1; }
    return 0;
}
static int rd_tail(Rd *r, char **out) {
    if (r->len <= r->off) return 0;
    r->b[r->len] = 0;
    *out = r->b + r->off;
    r->off = r->scan = r->len;
    return 1;
}
static int rd_line(Rd *r, char **out) {
    for (;;) {
        if (rd_pop(r, out)) return 1;
        int f = rd_feed(r);
        if (f < 0) return -1;
        if (f == 0) return rd_tail(r, out);
    }
}

/* Outbound UTF-8 sanitizer: replace invalid byte sequences with U+FFFD. */
static char *utf8_clean(const char *s) {
    Buf b = {0};
    if (!s) return strdup("");
    for (const unsigned char *p = (const unsigned char *)s; *p;) {
        size_t k = 0;
        if (p[0] < 0x80) k = 1;
        else if (p[0] >= 0xC2 && p[0] <= 0xDF && (p[1] & 0xC0) == 0x80) k = 2;
        else if (((p[0] == 0xE0 && p[1] >= 0xA0 && p[1] <= 0xBF) ||
                  ((p[0] >= 0xE1 && p[0] <= 0xEC) && (p[1] & 0xC0) == 0x80) ||
                  (p[0] == 0xED && p[1] >= 0x80 && p[1] <= 0x9F) ||
                  ((p[0] == 0xEE || p[0] == 0xEF) && (p[1] & 0xC0) == 0x80)) &&
                 (p[2] & 0xC0) == 0x80) k = 3;
        else if (((p[0] == 0xF0 && p[1] >= 0x90 && p[1] <= 0xBF) ||
                  ((p[0] >= 0xF1 && p[0] <= 0xF3) && (p[1] & 0xC0) == 0x80) ||
                  (p[0] == 0xF4 && p[1] >= 0x80 && p[1] <= 0x8F)) &&
                 (p[2] & 0xC0) == 0x80 && (p[3] & 0xC0) == 0x80) k = 4;
        if (k) { buf_add(&b, (const char *)p, k); p += k; }
        else { buf_add(&b, "\xef\xbf\xbd", 3); p++; }
    }
    return b.p ? b.p : strdup("");
}

/* Inbound JSON escape sanitizer: replace lone UTF-16 surrogates and \u0000 with \ufffd. */
static int hex4(const char *s, unsigned *v) {
    unsigned x = 0;
    for (int i = 0; i < 4; i++) {
        unsigned c = (unsigned char)s[i];
        if (c >= '0' && c <= '9') x = (x << 4) | (c - '0');
        else if (c >= 'a' && c <= 'f') x = (x << 4) | (c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') x = (x << 4) | (c - 'A' + 10);
        else return 0;
    }
    *v = x;
    return 1;
}
static void fix_escapes(char *s) {
    for (char *p = s; (p = strchr(p, '\\')) && p[1]; p += 2) {
        unsigned v, w;
        if (p[1] != 'u' || !hex4(p + 2, &v)) continue;
        if (v >= 0xD800 && v < 0xDC00 && p[6] == '\\' && p[7] == 'u' && hex4(p + 8, &w) && w >= 0xDC00 && w < 0xE000)
            p += 6;
        else if (v == 0 || (v >= 0xD800 && v < 0xE000))
            memcpy(p + 2, "fffd", 4);
        p += 4;
    }
}

static int write_all(int fd, const char *s, size_t n) {
    while (n) {
        ssize_t k = write(fd, s, n);
        if (k > 0) s += k, n -= (size_t)k;
        else if (!(k < 0 && errno == EINTR)) return -1;
    }
    return 0;
}

static char *clip(const char *s) {
    size_t n = strlen(s), h = OUT_MAX / 2, t = n - OUT_MAX / 2;
    if (n <= OUT_MAX) return strdup(s);
    while (h && ((unsigned char)s[h] & 0xC0) == 0x80) h--;
    while (t < n && ((unsigned char)s[t] & 0xC0) == 0x80) t++;
    Buf b = {0};
    buf_add(&b, s, h);
    buf_fmt(&b, "\n...[omitted %zu bytes]...\n", t - h);
    buf_add(&b, s + t, n - t);
    return b.p;
}

/* ---------- global state & terminal UI state machine ---------- */

typedef struct {
    const char *name;
    int (*start)(void);
    void (*send)(const char *);
    void (*steer)(const char *);
    int (*line)(json_t *);        /* 0 continue, 1 turn done, 2 turn failed */
    void (*cancel)(void);
} Driver;
static const Driver drivers[3];
#define AGY (&drivers[2])

enum { UI_IDLE, UI_WAIT, UI_THINK, UI_TEXT };

static const Driver *drv;
static char *model;               /* NULL: let the agent pick its default */
static double handoff_at = 0.75;
static int last_exit, turn_tools;
static char *sess_id, *sess_path, *digest_path, *proj_dir, *skills_dir, *hist_path, *ccwd, cwd[4096], self_bin[4096];
#ifdef MINAR_HAS_SOURCE
static const unsigned char minar_src[] = {
#include "minar_source.inc"
};
#endif
static struct {
    pid_t pid; int in; Rd rd;
    long id, turn_req, steer_req;
    int inflight, turn_done;
    char *thread, *turn, *steer_txt, *steer_retry, last_uuid[32];
    Buf steer_q;
} ch;
static long long ctx, win, base_in, base_cached, base_out, win_in, win_cached, win_out;
static int need_opening;          /* 1: fresh session, 2: new context window */
static volatile sig_atomic_t intr;
static int intr_seen, in_turn, cancelled, streamed, steered, steered_now, ansi, can_steer, steer_eof, one_shot;
static int ui_st = UI_IDLE, ui_nl = 1;
static Buf text;
static Rd steer_rd = {.fd = 0};
static struct { char *id, *name, *in; } slot[SLOTS];
static void status(void);
static void make_prompt(char *b, size_t sz);

static int eq(const char *a, const char *b) { return a && !strcmp(a, b); }
static json_t *jp(json_t *j, const char *path) {
    char k[64];
    while (j && *path) {
        size_t n = strcspn(path, ".");
        if (n >= sizeof k) return NULL;
        memcpy(k, path, n);
        k[n] = 0;
        j = json_object_get(j, k);
        path += n + (path[n] == '.');
    }
    return j;
}
static const char *jps(json_t *j, const char *p) { return json_string_value(jp(j, p)); }
static long long jint(json_t *j, const char *p) { return json_integer_value(jp(j, p)); }
static json_int_t now(void) { return (json_int_t)time(NULL); }

static void ui_mode(int m) {
    if (ui_st == m) return;
    if (ui_st == UI_WAIT) { fputs("\r\033[K", stderr); fflush(stderr); }
    else if (ui_st == UI_THINK) { if (ansi) fputs("\033[0m", stderr); if (!ui_nl) fputc('\n', stderr); fflush(stderr); }
    else if (ui_st == UI_TEXT && !ui_nl) { putchar('\n'); fflush(stdout); }
    ui_st = m, ui_nl = 1;
    if (m == UI_WAIT && ansi) { fputs(MB_CUR_MAX > 1 ? "\033[2m…\033[0m" : "\033[2m...\033[0m", stderr); fflush(stderr); }
    else if (m == UI_THINK && ansi) { fputs("\033[2;3m", stderr); fflush(stderr); }
}
static void break_text(void) {
    if (text.n && text.p[text.n - 1] != '\n') buf_add(&text, "\n", 1);
}
static void note(const char *fmt, ...) {
    va_list ap;
    ui_mode(UI_IDLE);
    if (ansi) fputs("\033[2m", stderr);
    fputs("[minar] ", stderr);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputs(ansi ? "\033[0m\n" : "\n", stderr);
    fflush(stderr);
}
static void say(const char *s) {
    if (!s || !*s) return;
    ui_mode(UI_TEXT);
    fputs(s, stdout);
    fflush(stdout);
    ui_nl = s[strlen(s) - 1] == '\n';
}
static void say_think(const char *s) {
    if (!s || !*s) return;
    break_text();
    ui_mode(UI_THINK);
    fputs(s, stderr);
    fflush(stderr);
    ui_nl = s[strlen(s) - 1] == '\n';
}
static void add_text(const char *s) {
    if (s) { buf_add(&text, s, strlen(s)); if (!streamed) say(s); }
}
static void add_block(const char *s) {
    if (s && text.n && text.p[text.n - 1] != '\n') {
        buf_add(&text, "\n", 1);
        if (!streamed && ui_st == UI_TEXT && !ui_nl) say("\n");
    }
    add_text(s);
    if (streamed) ui_mode(UI_IDLE);
}
static long long limit(void) {
    return handoff_at < 1.0 ? (long long)((win ? win : WIN_FALLBACK) * handoff_at) : (long long)handoff_at;
}

/* ---------- 2. JSONL transcript, memory files, skills ---------- */

static void logj(json_t *o) {
    FILE *f = fopen(sess_path, "a");
    if (o && f) { json_dumpf(o, f, JSON_COMPACT); fputc('\n', f); }
    if (f) fclose(f);
    json_decref(o);
}

static void log_tool(const char *name, const char *in, const char *out) {
    char *co = clip(out ? out : ""), *ci = utf8_clean(in), *o = utf8_clean(co);
    free(co);
    break_text();
    ui_mode(UI_IDLE);
    size_t n = strcspn(ci, "\n");
    if (n > 120) { n = 120; while (n && ((unsigned char)ci[n] & 0xC0) == 0x80) n--; }
    const char *dot = MB_CUR_MAX > 1 ? "·" : "*";
    if (ansi) fprintf(stderr, "\033[2;36m%s\033[0m \033[1;36m%s\033[0m \033[2m%.*s\033[0m\n", dot, name, (int)n, ci);
    else fprintf(stderr, "%s %s: %.*s\n", dot, name, (int)n, ci);
    logj(json_pack("{s:s,s:I,s:s,s:s,s:s}", "t", "tool", "ts", now(), "name", name, "in", ci, "out", o));
    turn_tools++;
    free(ci), free(o);
}

static char *tool_in(json_t *in) {
    const char *s = json_string_value(json_object_get(in, "command"));
    if (!s) s = json_string_value(json_object_get(in, "CommandLine"));   /* agy run_command */
    if (!s) s = json_string_value(json_object_get(in, "query"));
    if (!s) s = json_string_value(in);
    if (s) return strdup(s);
    return in ? json_dumps(in, JSON_COMPACT) : strdup("");
}

static char *slurp(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    Buf b = {0};
    char tmp[8192];
    if (!f) return NULL;
    for (size_t k; (k = fread(tmp, 1, sizeof tmp, f)) > 0;) buf_add(&b, tmp, k);
    fclose(f);
    *len = b.n;
    return b.p;
}

static int cmpstr(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

typedef struct { char *name, *desc, *path; off_t size; } Skill;
typedef struct { Skill *v; size_t n; } Skills;

static char *trim_yaml(char *s) {
    while (*s == ' ' || *s == '\t') s++;
    size_t n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) s[--n] = 0;
    if (n >= 2 && ((s[0] == '"' && s[n - 1] == '"') || (s[0] == '\'' && s[n - 1] == '\''))) { s[n - 1] = 0; s++; }
    return s;
}
static void scan_skills_dir(const char *dir, Skills *out) {
    DIR *d = opendir(dir);
    struct dirent *e;
    while (d && (e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        Buf p = {0};
        buf_fmt(&p, "%s%s/SKILL.md", dir, e->d_name);
        struct stat st;
        if (stat(p.p, &st) || !S_ISREG(st.st_mode)) { free(p.p); continue; }
        char hdr[4096], *nm = NULL, *ds = NULL;
        FILE *f = fopen(p.p, "r");
        if (f) {
            size_t r = fread(hdr, 1, sizeof hdr - 1, f);
            hdr[r] = 0;
            fclose(f);
            if (!strncmp(hdr, "---", 3) && (hdr[3] == '\n' || hdr[3] == '\r')) {
                char *q = strchr(hdr, '\n');
                while (q && *(++q)) {
                    char *nl = strchr(q, '\n');
                    if (nl) *nl = 0;
                    if (!strncmp(q, "---", 3) && (!q[3] || q[3] == '\r' || q[3] == ' ')) break;
                    if (!nm && !strncmp(q, "name:", 5)) nm = strdup(trim_yaml(q + 5));
                    else if (!ds && !strncmp(q, "description:", 12)) ds = strdup(trim_yaml(q + 12));
                    q = nl;
                }
            }
        }
        if (!nm || !*nm) { free(nm); nm = strdup(e->d_name); }
        int dup = 0;
        for (size_t i = 0; i < out->n; i++) if (eq(out->v[i].name, nm)) { dup = 1; break; }
        if (dup) { free(nm), free(ds), free(p.p); continue; }
        out->v = realloc(out->v, (out->n + 1) * sizeof *out->v);
        out->v[out->n++] = (Skill){nm, ds ? ds : strdup(""), p.p, st.st_size};
    }
    if (d) closedir(d);
}
static int cmpskill(const void *a, const void *b) { return strcmp(((const Skill *)a)->name, ((const Skill *)b)->name); }
static Skills load_skills(void) {
    Skills s = {0};
    char *local = cat(cwd, "/.agents/skills/");
    scan_skills_dir(local, &s);   /* project-local overrides global on name collision */
    scan_skills_dir(skills_dir, &s);
    free(local);
    if (s.n) qsort(s.v, s.n, sizeof *s.v, cmpskill);
    return s;
}
static void free_skills(Skills *s) {
    for (size_t i = 0; i < s->n; i++) free(s->v[i].name), free(s->v[i].desc), free(s->v[i].path);
    free(s->v);
    s->v = NULL, s->n = 0;
}
static char *expand_skill(const char *l) {
    size_t clen = strcspn(l + 1, " \t");
    Skills sk = load_skills();
    for (size_t i = 0; i < sk.n; i++) {
        if (strlen(sk.v[i].name) == clen && !strncmp(sk.v[i].name, l + 1, clen)) {
            size_t blen = 0;
            char *body = slurp(sk.v[i].path, &blen);
            const char *rest = l + 1 + clen + strspn(l + 1 + clen, " \t");
            Buf m = {0};
            buf_fmt(&m, "<skill name=\"%s\" path=\"%s\">\n%.*s%s</skill>\n%s",
                    sk.v[i].name, sk.v[i].path, (int)blen, body ? body : "",
                    blen && body && body[blen - 1] == '\n' ? "" : "\n",
                    *rest ? rest : "Follow the skill instructions above.");
            free(body);
            free_skills(&sk);
            return m.p;
        }
    }
    free_skills(&sk);
    return NULL;
}

/* Pointer header prepended to the first user message of a context window. */
static char *opening(const char *msg) {
    Buf proj = {0}, skb = {0}, mem = {0}, o = {0};
    char **names = NULL;
    size_t cnt = 0, len = 0, i;
    DIR *d = opendir(proj_dir);
    struct dirent *e;
    while (d && (e = readdir(d))) {
        size_t n = strlen(e->d_name);
        if (n <= 3 || strcmp(e->d_name + n - 3, ".md")) continue;
        names = realloc(names, (cnt + 1) * sizeof *names);
        names[cnt++] = strdup(e->d_name);
    }
    if (d) closedir(d);
    if (cnt) qsort(names, cnt, sizeof *names, cmpstr);
    for (i = 0; i < cnt; i++) {
        char *p = cat(proj_dir, names[i]);
        struct stat st;
        buf_fmt(&proj, "%s%s%s", i ? ", " : "Project notes (~/.minar/projects/): ", names[i],
                !stat(p, &st) && st.st_size > PROJECT_SOFT ? " (over 24 KB, condense)" : "");
        free(p), free(names[i]);
    }
    if (cnt) buf_add(&proj, "\n", 1);
    free(names);

    char *dg = slurp(digest_path, &len);
    if (dg && len) {
        size_t n = len, k;
        if (n > DIGEST_HARD) {   /* cut at a newline, else at a UTF-8 boundary */
            for (n = DIGEST_HARD, k = n; k && dg[k - 1] != '\n'; k--) ;
            if (k > n / 2) n = k;
            else while (n && ((unsigned char)dg[n] & 0xC0) == 0x80) n--;
        }
        buf_fmt(&mem, "<memory path=\"%s\">\n%.*s%s</memory>\n", digest_path, (int)n, dg,
                n && dg[n - 1] == '\n' ? "" : "\n");
        if (len > DIGEST_SOFT)
            buf_fmt(&mem, "(%s is %zu bytes%s; condense it to <= 8 KB)\n", digest_path, len,
                    n < len ? ", truncated at 16 KB" : "");
    }
    free(dg);

    Skills sk = load_skills();
    if (sk.n) {
        buf_fmt(&skb, "Skills (read SKILL.md via Bash before using a relevant skill):\n");
        for (i = 0; i < sk.n; i++)
            buf_fmt(&skb, "- %s (%s)%s%s%s\n", sk.v[i].name, sk.v[i].path,
                    sk.v[i].desc[0] ? ": " : "", sk.v[i].desc,
                    sk.v[i].size > PROJECT_SOFT ? " (over 24 KB, condense)" : "");
    }
    free_skills(&sk);

    Buf src_hint = {0};
#ifdef MINAR_HAS_SOURCE
    buf_fmt(&src_hint, " `%s --source` prints this runtime's source if you ever need it.", self_bin);
#endif
    buf_fmt(&o, "[minar] %s %s. %s: %s (JSONL, t=meta|user|tool|assistant; other sessions in ~/.minar/sessions/).\n"
            "Use only Bash and WebSearch.%s "
            "Global rules/facts go in %s (<= 8 KB); per-project notes go in ~/.minar/projects/<name>.md (<= 24 KB, read on demand). %s\n"
            "End every reply with a final line starting with `[done]` (only when everything requested is finished and verified; a mid-task step is not done) "
            "or `[need_human]` (only when a real unresolved question/decision blocks you). Otherwise do not stop—keep working now.\n%s%s%s---\n",
            need_opening == 1 ? "Session" : "New context window for session", sess_id,
            need_opening == 1 ? "Transcript" : "Earlier transcript", sess_path,
            src_hint.p ? src_hint.p : "", digest_path,
            need_opening == 1
                ? "Update in place, never log progress; for details or past sessions, search ~/.minar/sessions/*.jsonl via Bash (tail/rg/python3)."
                : "Before acting on the message below, read back what you need from the tail of the transcript "
                  "(and check earlier user messages/decisions if the session is long) via Bash (tail/rg/python3).",
            proj.p ? proj.p : "", skb.p ? skb.p : "", mem.p ? mem.p : "");
    buf_add(&o, msg, strlen(msg));
    free(src_hint.p), free(proj.p), free(skb.p), free(mem.p);
    char *clean = utf8_clean(o.p);
    free(o.p);
    return clean;
}

/* ---------- 3. child process, signals, I/O multiplexer ---------- */

static int spawn(const char **argv) {
    int a[2], b[2];
    if (pipe(a)) return -1;
    if (pipe(b)) { close(a[0]); close(a[1]); return -1; }
    if (b[0] >= FD_SETSIZE) {
        close(a[0]), close(a[1]), close(b[0]), close(b[1]);
        note("fd %d >= FD_SETSIZE (%d)", b[0], FD_SETSIZE);
        return -1;
    }
    pid_t p = fork();
    if (p == 0) {
        setsid();            /* own session & pgid, detached from /dev/tty */
        dup2(a[0], 0), dup2(b[1], 1);
        close(a[0]), close(a[1]), close(b[0]), close(b[1]);
        signal(SIGPIPE, SIG_DFL);
        execvp(argv[0], (char *const *)argv);
        fprintf(stderr, "minar: exec %s: %s\n", argv[0], strerror(errno));
        _exit(127);
    }
    close(a[0]), close(b[1]);
    if (p < 0) { close(a[1]); close(b[0]); return -1; }
    ch.pid = p, ch.in = a[1], ch.rd.fd = b[0];
    ch.rd.len = ch.rd.off = ch.rd.scan = 0;
    ch.id = ch.turn_req = ch.steer_req = ch.inflight = ch.turn_done = 0;
    ch.last_uuid[0] = 0;
    return 0;
}

static void slot_free(int k) {
    free(slot[k].id), free(slot[k].name), free(slot[k].in);
    slot[k].id = slot[k].name = slot[k].in = NULL;
}
static void slot_flush(void) {
    for (int k = 0; k < SLOTS; k++)
        if (slot[k].id) { log_tool(slot[k].name, slot[k].in, ""); slot_free(k); }
}

static int wait_exit(pid_t pid, int *st) {
    for (int i = 0; i < 40; i++) {
        if (waitpid(pid, st, WNOHANG) == pid) return 1;
        nanosleep(&(struct timespec){0, 50000000}, NULL);
    }
    return 0;
}

/* Close the resident child; the next turn starts a new context window. */
static void close_child(void) {
    int st = 0;
    if (!need_opening) need_opening = 2;
    if (!ch.pid) return;
    close(ch.in), close(ch.rd.fd);
    if (!wait_exit(ch.pid, &st)) {
        kill(ch.pid, SIGTERM);
        if (!wait_exit(ch.pid, &st)) {
            kill(ch.pid, SIGKILL);
            while (waitpid(ch.pid, &st, 0) < 0 && errno == EINTR) ;
        }
    }
    last_exit = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
    free(ch.thread), free(ch.turn), free(ch.steer_txt), free(ch.steer_retry), free(ch.steer_q.p);
    ch.pid = 0, ch.thread = ch.turn = ch.steer_txt = ch.steer_retry = NULL, ch.steer_q = (Buf){0};
    ch.inflight = ch.turn_done = 0, ch.steer_req = 0;
    base_in += win_in, base_cached += win_cached, base_out += win_out;
    win_in = win_cached = win_out = 0;
    slot_flush();
}

static void on_sigint(int s) { (void)s; intr++; }

/* 1st Ctrl-C in turn: protocol cancel; 2nd: SIGTERM group; 3rd+: SIGKILL group. */
static void handle_intr(void) {
    if (!intr) return;
    intr = 0;
    if (++intr_seen == 1 && in_turn) {
        note("interrupting (Ctrl-C again sends SIGTERM)");
        cancelled = 1;
        drv->cancel();
    } else if (ch.pid) {
        int sig = intr_seen >= 3 ? SIGKILL : SIGTERM;
        note("%s -> %d", sig == SIGKILL ? "SIGKILL" : "SIGTERM", (int)ch.pid);
        if (kill(-ch.pid, sig) < 0) kill(ch.pid, sig);
    }
}

/* Race-free SIGINT-aware pselect: timeout_sec < 0 waits for I/O; >= 0 sleeps. */
static int pselect_intr(int want_child, int want_stdin, int timeout_sec) {
    struct timespec end = {0}, now_ts, rem;
    if (timeout_sec >= 0) { clock_gettime(CLOCK_MONOTONIC, &end); end.tv_sec += timeout_sec; }
    sigset_t blk, old;
    sigemptyset(&blk);
    sigaddset(&blk, SIGINT);
    sigprocmask(SIG_BLOCK, &blk, &old);
    for (;;) {
        if (intr) {
            sigprocmask(SIG_SETMASK, &old, NULL);
            if (timeout_sec >= 0) { intr = 0; cancelled = 1; return -1; }
            handle_intr();
            sigprocmask(SIG_BLOCK, &blk, &old);
            continue;
        }
        struct timespec *tp = NULL;
        if (timeout_sec >= 0) {
            clock_gettime(CLOCK_MONOTONIC, &now_ts);
            if (now_ts.tv_sec > end.tv_sec || (now_ts.tv_sec == end.tv_sec && now_ts.tv_nsec >= end.tv_nsec)) {
                sigprocmask(SIG_SETMASK, &old, NULL);
                return 0;
            }
            rem.tv_sec = end.tv_sec - now_ts.tv_sec;
            rem.tv_nsec = end.tv_nsec - now_ts.tv_nsec;
            if (rem.tv_nsec < 0) { rem.tv_sec--; rem.tv_nsec += 1000000000L; }
            tp = &rem;
        }
        fd_set rfds;
        FD_ZERO(&rfds);
        int nfds = 0;
        if (want_child) { FD_SET(ch.rd.fd, &rfds); nfds = ch.rd.fd + 1; }
        if (want_stdin) { FD_SET(0, &rfds); if (!nfds) nfds = 1; }
        int pr = pselect(nfds, nfds ? &rfds : NULL, NULL, NULL, tp, &old);
        if (pr < 0) {
            if (errno == EINTR) continue;
            sigprocmask(SIG_SETMASK, &old, NULL);
            return -1;
        }
        int mask = (want_child && FD_ISSET(ch.rd.fd, &rfds) ? 1 : 0) | (want_stdin && FD_ISSET(0, &rfds) ? 2 : 0);
        sigprocmask(SIG_SETMASK, &old, NULL);
        return mask;
    }
}

static void handle_steer(char *l) {
    size_t n = strlen(l);
    while (n && (l[n - 1] == '\r' || l[n - 1] == ' ' || l[n - 1] == '\t' || l[n - 1] == '\n')) l[--n] = 0;
    while (*l == ' ' || *l == '\t') l++;
    if (!*l) return;
    if (eq(l, "/status")) { status(); return; }
    if (cancelled) return;
    char *expanded = NULL;
    if (l[0] == '/' && !(expanded = expand_skill(l))) {
        note("finish or Ctrl-C this turn before %.*s (only /status or /<skill> mid-turn)",
             (int)strcspn(l, " \t"), l);
        return;
    }
    char *cl = utf8_clean(l), *cs = expanded ? utf8_clean(expanded) : strdup(cl);
    add_history(cl);
    logj(json_pack("{s:s,s:I,s:s}", "t", "user", "ts", now(), "text", cl));
    note("steered: %s", cl);
    steered = steered_now = 1;
    drv->steer(cs);
    free(cl), free(cs), free(expanded);
}

static void poll_steer(void) {
    int f = rd_feed(&steer_rd);
    if (f <= 0) { if (f == 0) steer_eof = 1; return; }
    Buf joined = {0};
    char *l;
    while (rd_pop(&steer_rd, &l)) {
        size_t n = strlen(l);
        if (n && l[n - 1] == '\r') l[--n] = 0;
        if (joined.n) buf_add(&joined, "\n", 1);
        buf_add(&joined, l, n);
    }
    if (joined.n) handle_steer(joined.p);
    free(joined.p);
}

static json_t *parse_line(char *l) {
    fix_escapes(l);
    return json_loads(l, 0, NULL);
}

static json_t *read_msg(void) {
    char *l;
    json_t *j;
    for (;;) {
        handle_intr();
        if (rd_pop(&ch.rd, &l)) { if ((j = parse_line(l))) return j; continue; }
        int m = pselect_intr(1, in_turn && can_steer && !steer_eof && !cancelled, -1);
        if (m < 0) return NULL;
        if (m & 1) {
            int f = rd_feed(&ch.rd);
            if (f == 0) return rd_tail(&ch.rd, &l) ? parse_line(l) : NULL;
            continue;
        }
        if (m & 2) poll_steer();
    }
}

static void send_json(json_t *j) {
    if (!j) { note("cannot encode message"); return; }
    char *s = json_dumps(j, JSON_COMPACT);
    json_decref(j);
    if (!s) return;
    size_t n = strlen(s);
    s = realloc(s, n + 2);
    s[n] = '\n';
    write_all(ch.in, s, n + 1);
    free(s);
}

/* ---------- 4. drivers ---------- */

static void rpc_out(json_int_t id, const char *method, json_t *params) {
    json_t *m = json_object();
    if (drv == AGY) json_object_set_new(m, "jsonrpc", json_string("2.0"));
    if (id) json_object_set_new(m, "id", json_integer(id));
    json_object_set_new(m, "method", json_string(method));
    if (params) json_object_set_new(m, "params", params);
    send_json(m);
}
static long rpc_send(const char *method, json_t *params) { rpc_out(++ch.id, method, params); return ch.id; }

static void reverse(json_t *j) {
    json_t *m, *o, *opts = jp(j, "params.options");
    const char *pick = NULL;
    size_t i;
    if (drv == AGY && eq(json_string_value(json_object_get(j, "method")), "session/request_permission")) {
        json_array_foreach(opts, i, o) {
            const char *k = json_string_value(json_object_get(o, "kind"));
            if (k && !strncmp(k, "allow", 5)) { pick = json_string_value(json_object_get(o, "optionId")); break; }
        }
        if (!pick) pick = jps(json_array_get(opts, 0), "optionId");
        m = json_pack("{s:O,s:{s:{s:s,s:s?}}}", "id", json_object_get(j, "id"), "result", "outcome",
                      "outcome", "selected", "optionId", pick);
    } else
        m = json_pack("{s:O,s:{s:i,s:s}}", "id", json_object_get(j, "id"), "error", "code", -32601,
                      "message", "Method not found");
    if (drv == AGY) json_object_set_new(m, "jsonrpc", json_string("2.0"));
    send_json(m);
}

static int rpc_error(json_t *j) {
    if (!json_object_get(j, "error")) return 0;
    note("%s error: %s", drv->name, jps(j, "error.message") ? jps(j, "error.message") : "?");
    return 1;
}

static json_t *rpc_wait(long id) {
    json_t *j;
    while ((j = read_msg())) {
        json_t *jid = json_object_get(j, "id");
        if (jid && json_object_get(j, "method")) reverse(j);
        else if (jid && json_integer_value(jid) == id) {
            if (!rpc_error(j)) return j;
            json_decref(j);
            break;
        }
        json_decref(j);
    }
    return NULL;
}

static char *sdup(const char *s) { return s ? strdup(s) : NULL; }

/* claude: stream-json over stdio, no handshake. */
static int cl_start(void) {
    const char *av[20] = {"claude", "-p", "--input-format", "stream-json", "--output-format", "stream-json",
        "--verbose", "--include-partial-messages", "--dangerously-skip-permissions", "--tools", "Bash,WebSearch",
        "--strict-mcp-config", "--setting-sources", "", "--disable-slash-commands", "--no-chrome"};
    int n = 16;
    if (model) { av[n++] = "--model"; av[n++] = model; }
    return spawn(av);
}
static void cl_send(const char *t) {
    snprintf(ch.last_uuid, sizeof ch.last_uuid, "minar-%ld", ++ch.id);
    send_json(json_pack("{s:s,s:s,s:{s:s,s:[{s:s,s:s}]}}", "type", "user", "uuid", ch.last_uuid,
                        "message", "role", "user", "content", "type", "text", "text", t));
}
static void cl_cancel(void) {
    char id[32];
    snprintf(id, sizeof id, "minar-%ld", ++ch.id);
    send_json(json_pack("{s:s,s:s,s:{s:s,s:b}}", "type", "control_request", "request_id", id,
                        "request", "subtype", "interrupt", "cancel_queued", 1));
}
static void cl_tool_result(const char *id, json_t *content) {
    Buf b = {0};
    size_t i;
    json_t *c;
    if (json_is_string(content)) buf_fmt(&b, "%s", json_string_value(content));
    json_array_foreach(content, i, c) {
        const char *s = json_string_value(json_object_get(c, "text"));
        if (s) buf_fmt(&b, "%s%s", b.n ? "\n" : "", s);
    }
    for (int k = 0; k < SLOTS; k++)
        if (slot[k].id && eq(id, slot[k].id)) { log_tool(slot[k].name, slot[k].in, b.p); slot_free(k); break; }
    free(b.p);
}
static int cl_uuid_seen(json_t *j) {
    json_t *arr = json_object_get(j, "user_message_uuids"), *v;
    size_t i;
    if (!json_is_array(arr) || !ch.last_uuid[0]) return 1;
    json_array_foreach(arr, i, v) if (eq(json_string_value(v), ch.last_uuid)) return 1;
    return 0;
}
static int cl_line(json_t *j) {
    const char *t = json_string_value(json_object_get(j, "type")), *k;
    json_t *c, *u;
    size_t i;
    if (eq(t, "stream_event")) {
        const char *dt = jps(j, "event.delta.type");
        if (eq(dt, "text_delta")) { say(jps(j, "event.delta.text")); streamed = 1; }
        else if (eq(dt, "thinking_delta")) say_think(jps(j, "event.delta.thinking"));
    } else if (eq(t, "assistant")) {
        if ((u = jp(j, "message.usage"))) {
            long long ctok = jint(u, "input_tokens") + jint(u, "cache_creation_input_tokens") + jint(u, "cache_read_input_tokens");
            if (ctok > 0) ctx = ctok;
        }
        json_array_foreach(jp(j, "message.content"), i, c) {
            const char *ct = json_string_value(json_object_get(c, "type"));
            if (eq(ct, "text")) add_block(jps(c, "text"));
            else if (eq(ct, "tool_use")) {
                char *in = tool_in(json_object_get(c, "input"));
                const char *name = jps(c, "name") ? jps(c, "name") : "?";
                int s = 0;
                while (s < SLOTS && slot[s].id) s++;
                if (s == SLOTS) { log_tool(name, in, ""); free(in); continue; }
                slot[s].id = strdup(jps(c, "id") ? jps(c, "id") : "");
                slot[s].name = strdup(name);
                slot[s].in = in;
            }
        }
        streamed = 0;
    } else if (eq(t, "user")) {
        json_array_foreach(jp(j, "message.content"), i, c)
            if (eq(jps(c, "type"), "tool_result")) cl_tool_result(jps(c, "tool_use_id"), json_object_get(c, "content"));
    } else if (eq(t, "result")) {
        long long w = 0;
        if ((u = json_object_get(j, "usage"))) {
            win_in += jint(u, "input_tokens") + jint(u, "cache_creation_input_tokens") + jint(u, "cache_read_input_tokens");
            win_cached += jint(u, "cache_read_input_tokens");
            win_out += jint(u, "output_tokens");
        }
        json_object_foreach(json_object_get(j, "modelUsage"), k, u)
            if (jint(u, "contextWindow") > w) w = jint(u, "contextWindow");
        if (w) win = w;
        if (json_is_true(json_object_get(j, "is_error")) && !cancelled && !eq(jps(j, "terminal_reason"), "aborted_tools")) {
            const char *r = jps(j, "result");
            note("claude error: %s", r ? r : jps(j, "subtype") ? jps(j, "subtype") : "?");
            return 2;
        }
        if (!cancelled && (jint(j, "queued_turn_count") > 0 || !cl_uuid_seen(j))) return 0;
        return 1;
    }
    return 0;
}

/* codex: app-server JSON-RPC (no "jsonrpc" field on the wire). */
static int cx_start(void) {
    const char *av[] = {"codex", "app-server", "--listen", "stdio://", "--disable", "apps", "--disable", "plugins",
        "--disable", "browser_use", "--disable", "computer_use", "--disable", "image_generation", "--disable",
        "view_image", "--disable", "goals", "--disable", "multi_agent", "--disable", "sleep_tool", "--disable",
        "tool_suggest", NULL};
    json_t *r, *p;
    if (spawn(av)) return -1;
    if (!(r = rpc_wait(rpc_send("initialize", json_pack("{s:{s:s,s:s,s:s}}", "clientInfo", "name", "minar",
                                                        "title", "minar", "version", "0.1")))))
        return -1;
    json_decref(r);
    rpc_out(0, "initialized", NULL);
    p = json_pack("{s:s,s:s,s:s,s:{s:s}}", "cwd", ccwd, "approvalPolicy", "never", "sandbox",
                  "danger-full-access", "config", "web_search", "live");
    if (model) json_object_set_new(p, "model", json_string(model));
    if (!(r = rpc_wait(rpc_send("thread/start", p)))) return -1;
    ch.thread = sdup(jps(r, "result.thread.id"));
    json_decref(r);
    return ch.thread ? 0 : -1;
}
static void cx_send(const char *t) {
    free(ch.turn), ch.turn = NULL;
    ch.steer_q.n = 0, ch.steer_req = 0, ch.turn_done = 0;
    free(ch.steer_txt), free(ch.steer_retry);
    ch.steer_txt = ch.steer_retry = NULL;
    ch.turn_req = rpc_send("turn/start", json_pack("{s:s,s:[{s:s,s:s}]}", "threadId", ch.thread,
                                                   "input", "type", "text", "text", t));
}
static void cx_steer(const char *t) {
    if (ch.turn && !ch.steer_req) {
        free(ch.steer_txt);
        ch.steer_txt = strdup(t);
        ch.steer_req = rpc_send("turn/steer", json_pack("{s:s,s:s,s:[{s:s,s:s}]}", "threadId", ch.thread,
                                                        "expectedTurnId", ch.turn, "input", "type", "text", "text", t));
    } else {
        if (ch.steer_q.n) buf_add(&ch.steer_q, "\n", 1);
        buf_add(&ch.steer_q, t, strlen(t));
    }
}
static void cx_cancel(void) {
    if (ch.turn) rpc_send("turn/interrupt", json_pack("{s:s,s:s}", "threadId", ch.thread, "turnId", ch.turn));
}
static int cx_line(json_t *j) {
    const char *m = json_string_value(json_object_get(j, "method")), *t, *s;
    json_t *id = json_object_get(j, "id"), *it;
    if (id && m) { reverse(j); return 0; }
    if (id) {
        long rid = (long)json_integer_value(id);
        if (rid == ch.steer_req) {
            ch.steer_req = 0;
            if (json_object_get(j, "error") && ch.steer_txt && !cancelled) {
                char *retry = ch.steer_txt;
                ch.steer_txt = NULL;
                if (ch.turn_done) { cx_send(retry); free(retry); return 0; }
                free(ch.steer_retry), ch.steer_retry = retry;
            } else {
                free(ch.steer_txt), ch.steer_txt = NULL;
                if (ch.turn_done) return 1;
                if (!cancelled && ch.steer_q.n) { char *q = strdup(ch.steer_q.p); ch.steer_q.n = 0; cx_steer(q); free(q); }
            }
            return 0;
        }
        if (rid != ch.turn_req) { rpc_error(j); return 0; }
        if (rpc_error(j)) return 2;
        ch.turn = sdup(jps(j, "result.turn.id"));
        if (cancelled) cx_cancel();
        else if (ch.steer_q.n) { char *q = strdup(ch.steer_q.p); ch.steer_q.n = 0; cx_steer(q); free(q); }
    } else if (eq(m, "item/agentMessage/delta")) {
        say(jps(j, "params.delta"));
        streamed = 1;
    } else if (eq(m, "item/reasoning/summaryTextDelta") || eq(m, "item/reasoning/textDelta")) {
        say_think(jps(j, "params.delta"));
    } else if (eq(m, "item/reasoning/summaryPartAdded")) {
        if (ui_st == UI_THINK && !ui_nl) { fputc('\n', stderr); fflush(stderr); ui_nl = 1; }
    } else if (eq(m, "item/completed")) {
        it = jp(j, "params.item");
        t = jps(it, "type");
        if (eq(t, "agentMessage")) { add_block(jps(it, "text")); streamed = 0; }
        else if (eq(t, "commandExecution")) log_tool("Bash", jps(it, "command"), jps(it, "aggregatedOutput"));
        else if (eq(t, "webSearch")) log_tool("WebSearch", jps(it, "query"), "");
        else if (eq(t, "fileChange")) {
            char *in = json_dumps(json_object_get(it, "changes"), JSON_COMPACT);
            log_tool("apply_patch", in, jps(it, "status"));
            free(in);
        }
    } else if (eq(m, "thread/tokenUsage/updated")) {
        ctx = jint(j, "params.tokenUsage.last.inputTokens");
        win_in = jint(j, "params.tokenUsage.total.inputTokens");
        win_cached = jint(j, "params.tokenUsage.total.cachedInputTokens");
        win_out = jint(j, "params.tokenUsage.total.outputTokens");
        if (jint(j, "params.tokenUsage.modelContextWindow")) win = jint(j, "params.tokenUsage.modelContextWindow");
    } else if (eq(m, "turn/completed")) {
        if (eq(jps(j, "params.turn.status"), "failed")) {
            s = jps(j, "params.turn.error.message");
            note("codex turn failed: %s", s ? s : "?");
            return 2;
        }
        if (ch.steer_req) { ch.turn_done = 1; return 0; }
        if (ch.steer_retry && !cancelled) { char *r = ch.steer_retry; ch.steer_retry = NULL; cx_send(r); free(r); return 0; }
        if (ch.steer_q.n && !cancelled) { char *q = strdup(ch.steer_q.p); ch.steer_q.n = 0; cx_send(q); free(q); return 0; }
        return 1;
    } else if (eq(m, "error") && (s = jps(j, "params.error.message")))
        note("codex: %s", s);
    return 0;
}

/* agy: ACP JSON-RPC 2.0. */
static int ag_start(void) {
    const char *av[] = {"agy", "acp", "--dangerously-skip-permissions", "--disable-telemetry", NULL};
    json_t *r;
    if (spawn(av)) return -1;
    if (!(r = rpc_wait(rpc_send("initialize", json_pack("{s:i,s:{}}", "protocolVersion", 1, "clientCapabilities")))))
        return -1;
    json_decref(r);
    if (!(r = rpc_wait(rpc_send("session/new", json_pack("{s:s,s:[]}", "cwd", ccwd, "mcpServers"))))) return -1;
    ch.thread = sdup(jps(r, "result.sessionId"));
    json_decref(r);
    if (!ch.thread) return -1;
    if (model && !(r = rpc_wait(rpc_send("session/set_model", json_pack("{s:s,s:s}", "sessionId", ch.thread, "modelId", model)))))
        return -1;
    if (model) json_decref(r);
    return 0;
}
static void ag_send(const char *t) {
    ch.inflight++;
    ch.turn_req = rpc_send("session/prompt", json_pack("{s:s,s:[{s:s,s:s}]}", "sessionId", ch.thread,
                                                       "prompt", "type", "text", "text", t));
}
static void ag_cancel(void) { rpc_out(0, "session/cancel", json_pack("{s:s}", "sessionId", ch.thread)); }
static int ag_line(json_t *j) {
    const char *m = json_string_value(json_object_get(j, "method")), *k, *st, *name, *out, *sid;
    json_t *id = json_object_get(j, "id"), *u = jp(j, "params.update"), *ro;
    if (id && m) { reverse(j); return 0; }
    if (id) {
        if ((u = jp(j, "result.usage"))) {
            win_in += jint(u, "inputTokens") + jint(u, "cachedReadTokens") + jint(u, "cachedWriteTokens");
            win_cached += jint(u, "cachedReadTokens");
            win_out += jint(u, "outputTokens");
        }
        if (ch.inflight > 0) ch.inflight--;
        if (rpc_error(j)) return ch.inflight > 0 ? 0 : 2;
        return ch.inflight > 0 ? 0 : 1;
    }
    if (!eq(m, "session/update")) return 0;
    sid = jps(j, "params.sessionId");
    if (sid && ch.thread && !eq(sid, ch.thread)) return 0;
    k = jps(u, "sessionUpdate");
    st = jps(u, "status");
    if (eq(k, "agent_message_chunk")) add_text(jps(u, "content.text"));
    else if (eq(k, "agent_thought_chunk")) say_think(jps(u, "content.text"));
    else if (eq(k, "usage_update")) {
        ctx = jint(u, "used");
        if (jint(u, "size")) win = jint(u, "size");
    } else if (eq(k, "tool_call_update") && (eq(st, "completed") || eq(st, "failed"))) {
        char *in = tool_in(json_object_get(u, "rawInput")), *dump = NULL;
        if (!(name = jps(u, "name")) && !(name = jps(u, "title")) && !(name = jps(u, "kind"))) name = "tool";
        name = eq(name, "run_command") ? "Bash" : eq(name, "search_web") ? "WebSearch" : name;
        ro = json_object_get(u, "rawOutput");
        if (!(out = jps(ro, "output")) && !(out = json_string_value(ro)) && ro)
            out = dump = json_dumps(ro, JSON_COMPACT | JSON_ENCODE_ANY);
        log_tool(name, in, out);
        free(in), free(dump);
    }
    return 0;
}

static const Driver drivers[3] = {
    {"claude", cl_start, cl_send, cl_send, cl_line, cl_cancel},
    {"codex", cx_start, cx_send, cx_steer, cx_line, cx_cancel},
    {"agy", ag_start, ag_send, ag_send, ag_line, ag_cancel},
};

/* ---------- 5. turns, REPL, main ---------- */

static const Driver *find_driver(const char *n) {
    for (int i = 0; i < 3; i++) if (eq(n, drivers[i].name)) return &drivers[i];
    return NULL;
}

/* Check whether the last non-empty line declares [done] or [need_human]. */
static int end_state(const char *s, size_t n) {
    while (n && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ' || s[n - 1] == '\t')) n--;
    if (!n) return 0;
    size_t i = n;
    while (i && s[i - 1] != '\n') i--;
    while (i < n && (s[i] == ' ' || s[i] == '\t' || s[i] == '*' || s[i] == '`')) i++;
    const char *p = s + i;
    size_t len = n - i;
    if ((len >= 6 && !strncmp(p, "[done]", 6)) || (len >= 10 && !strncmp(p, "[all_done]", 10))) return 1;
    if (len >= 12 && !strncmp(p, "[need_human]", 12)) return 2;
    return 0;
}

static char *read_human_reply(void) {
    char pbuf[160];
    note("blocked on [need_human]; waiting for your reply (Ctrl-D or Ctrl-C to stop)");
    for (;;) {
        intr = intr_seen = 0;
        if (isatty(0)) {
            make_prompt(pbuf, sizeof pbuf);
            char *l = readline(pbuf);
            if (!l) { fputc('\n', stderr); return NULL; }
            char *p = l;
            while (*p == ' ' || *p == '\t') p++;
            if (!*p) { free(l); continue; }
            add_history(p);
            char *res = strdup(p);
            free(l);
            return res;
        }
        char *l;
        int rr = rd_line(&steer_rd, &l);
        if (rr <= 0) return NULL;
        while (*l == ' ' || *l == '\t') l++;
        size_t n = strlen(l);
        while (n && (l[n - 1] == '\r' || l[n - 1] == ' ' || l[n - 1] == '\t')) l[--n] = 0;
        if (*l) return strdup(l);
    }
}

static int turn(const char *msg) {
    char *cmsg = utf8_clean(msg);
    int r = 2, logged_user = 0, backoff = 0, nudges = 0, nh_nudged = 0, phase = 0;
    steered = steered_now = 0;
    for (int attempt = 0;; attempt++) {
        json_t *j;
        r = 0;
        if (attempt == 0) intr = 0;
        intr_seen = last_exit = steer_eof = turn_tools = steered_now = 0;
        if (!ch.pid) {
            ctx = win = 0;
            if (drv->start()) {
                note("failed to start %s", drv->name);
                close_child();
                r = 2;
                goto retry_check;
            }
            logj(json_pack("{s:s,s:I,s:s,s:s?,s:s}", "t", "meta", "ts", now(), "driver", drv->name, "model", model, "cwd", ccwd));
        }
        char *body;
        if (phase == 3) {
            body = strdup("[minar] Your [need_human] question has been shown to the user (they can reply anytime via "
                          "mid-turn steering). Keep working on everything not blocked by that question now. End with "
                          "`[done]` once everything is finished, or repeat `[need_human]` only when no unblocked work remains.");
        } else if (phase == 2) {
            body = strdup("[minar] Your turn ended without a terminal state. If anything requested is still unfinished, "
                          "keep working now instead of waiting for a reply. Only end with a final line starting with "
                          "`[done]` (everything finished, with evidence) or `[need_human]` (a real unresolved "
                          "question/decision that blocks you—do not ask permission to continue already-requested work).");
        } else if (logged_user) {
            Buf b = {0};
            buf_fmt(&b, "[minar] The previous attempt failed or exited mid-turn. Check the tail of the transcript "
                        "(including any completed tool calls and mid-turn user messages), then continue and finish "
                        "the request without repeating completed work%s%s", steered ? "." : ":\n", steered ? "" : cmsg);
            body = b.p;
        } else {
            body = strdup(cmsg);
            logj(json_pack("{s:s,s:I,s:s}", "t", "user", "ts", now(), "text", cmsg));
            logged_user = 1;
        }
        char *full = need_opening ? opening(body) : strdup(body);
        free(body);
        text.n = steer_rd.len = steer_rd.off = steer_rd.scan = 0;
        streamed = cancelled = need_opening = 0;
        in_turn = 1;
        drv->send(full);
        free(full);
        ui_mode(UI_WAIT);
        while (!r && (j = read_msg())) { r = drv->line(j); json_decref(j); }
        ui_mode(UI_IDLE);
        in_turn = 0;
        slot_flush();
        if (!r) { note("%s exited", drv->name); close_child(); r = 2; }
        if (r == 1 || text.n)
            logj(json_pack("{s:s,s:I,s:s,s:I}", "t", "assistant", "ts", now(), "text", text.n ? text.p : "", "ctx", (json_int_t)ctx));
        if (r == 1) {
            if (ch.pid && ctx >= limit()) {
                note("ctx %lld >= %lld: next message opens a new context window", ctx, limit());
                close_child();
            }
            if (cancelled) break;
            int st = end_state(text.p, text.n);
            if (st == 1) break;          /* [done] */
            if (st == 2) {               /* [need_human]: do unblocked work first; wait only when truly blocked */
                if (!nh_nudged || steered_now) {
                    nh_nudged = 1, nudges = 0, backoff = 0, phase = 3;
                    note("[need_human] shown; continuing unblocked work (type anytime to reply)");
                    continue;
                }
                if (!one_shot) break;    /* REPL prompt itself waits for the human */
                char *reply = read_human_reply();
                if (!reply) { note("stopped waiting for human input"); break; }
                free(cmsg);
                cmsg = utf8_clean(reply);
                free(reply);
                logged_user = nh_nudged = nudges = backoff = steered = phase = 0;
                continue;
            }
            if (turn_tools > 0) nudges = 0;
            if (++nudges > 2) break;
            backoff = 0;
            phase = 2;
            note("no terminal state ([done]/[need_human]); nudging to continue (%d/2)", nudges);
            continue;
        }
        close_child();
        phase = 1;
retry_check:
        if (cancelled || intr_seen || intr || last_exit == 127) break;
        if (turn_tools > 0 || text.n > 0) backoff = 0;   /* real progress resets retry count & backoff */
        int base = backoff < 11 ? (1 << backoff) : 1800;
        if (base > 1800) base = 1800;
        int delay = base >= 4
            ? base - (int)(((unsigned)now() * 2654435761u ^ (unsigned)getpid() ^ (unsigned)attempt) % (unsigned)(base / 4 + 1))
            : base;
        backoff++;
        note("retrying in %ds (attempt %d, fresh context window via handoff; Ctrl-C to stop)", delay, backoff);
        if (pselect_intr(0, 0, delay) < 0) { note("retry cancelled"); break; }
    }
    free(cmsg);
    return r != 1;
}

static void status(void) {
    ui_mode(UI_IDLE);
    printf("session %s\ntranscript %s\ndriver %s model %s pid %d\n",
           sess_id, sess_path, drv->name, model ? model : "(default)", (int)ch.pid);
    if (handoff_at < 1.0 && !win)
        printf("ctx %lld handoff at %.0f%% window (pending)\n", ctx, handoff_at * 100.0);
    else
        printf("ctx %lld handoff at %lld window %lld\n", ctx, limit(), win);
    printf("tokens input %lld cached %lld output %lld\n",
           base_in + win_in, base_cached + win_cached, base_out + win_out);
    fflush(stdout);
}

static void usage(void) {
    fputs("usage: minar [--driver claude|codex|agy] [--model M] [--handoff-at 0.75|TOKENS] [--resume ID] [-p PROMPT]\n"
          "       minar --source\n"
          "REPL: /handoff [prompt]  /switch <driver> [model]  /status  /quit\n", stderr);
    exit(2);
}

static int print_source(void) {
#ifdef MINAR_HAS_SOURCE
    fwrite(minar_src, 1, sizeof minar_src, stdout);
    return 0;
#else
    fputs("minar: source not embedded (build with make)\n", stderr);
    return 1;
#endif
}

static void fmt_tok(char *b, size_t sz, long long v) {
    if (v >= 1000000) snprintf(b, sz, "%.1fM", v / 1e6);
    else if (v >= 1000) snprintf(b, sz, "%lldk", v / 1000);
    else snprintf(b, sz, "%lld", v);
}

static void make_prompt(char *b, size_t sz) {
    char c[24], w[24], st[64] = "";
    if (ctx > 0) {
        fmt_tok(c, sizeof c, ctx);
        fmt_tok(w, sizeof w, win ? win : WIN_FALLBACK);
        snprintf(st, sizeof st, " %s/%s", c, w);
    }
    snprintf(b, sz, "%c\033[2m%c[%s%s]%c\033[0m%c %c\033[1;36m%c%s%c\033[0m%c ",
             RL_PROMPT_START_IGNORE, RL_PROMPT_END_IGNORE, drv->name, st,
             RL_PROMPT_START_IGNORE, RL_PROMPT_END_IGNORE,
             RL_PROMPT_START_IGNORE, RL_PROMPT_END_IGNORE, MB_CUR_MAX > 1 ? "❯" : ">",
             RL_PROMPT_START_IGNORE, RL_PROMPT_END_IGNORE);
}

static Skills comp_sk;
static int comp_mode;             /* 1: /commands + /skills, 2: drivers */
static char *comp_gen(const char *t, int state) {
    static const char *const cmds[] = {"/handoff", "/switch", "/status", "/quit"};
    static const char *const drvs[] = {"claude", "codex", "agy"};
    static size_t idx;
    if (!state) idx = 0;
    size_t n = strlen(t);
    if (comp_mode == 2) {
        while (idx < 3) { const char *s = drvs[idx++]; if (!strncmp(s, t, n)) return strdup(s); }
        return NULL;
    }
    while (idx < 4) { const char *s = cmds[idx++]; if (!strncmp(s, t, n)) return strdup(s); }
    while (idx - 4 < comp_sk.n) {
        char *sc = cat("/", comp_sk.v[idx++ - 4].name);
        int dup = 0;
        for (size_t i = 0; i < 4; i++) if (eq(cmds[i], sc)) dup = 1;
        if (!dup && !strncmp(sc, t, n)) return sc;
        free(sc);
    }
    return NULL;
}
static char **complete(const char *t, int start, int end) {
    (void)end;
    if (start == 0 && t[0] == '/') {
        free_skills(&comp_sk);
        comp_sk = load_skills();
        comp_mode = 1, rl_attempted_completion_over = 1;
        return rl_completion_matches(t, comp_gen);
    }
    if (!strncmp(rl_line_buffer, "/switch ", 8) && start == 8) {
        comp_mode = 2, rl_attempted_completion_over = 1;
        return rl_completion_matches(t, comp_gen);
    }
    return NULL;
}

static int dispatch(char *l) {
    while (*l == ' ' || *l == '\t') l++;
    size_t n = strlen(l);
    while (n && (l[n - 1] == ' ' || l[n - 1] == '\t' || l[n - 1] == '\r')) l[--n] = 0;
    if (!*l) return 0;
    if (eq(l, "/quit")) return 1;
    if (!strncmp(l, "/handoff", 8) && (!l[8] || l[8] == ' ')) {
        char *rest = l + 8 + strspn(l + 8, " \t");
        close_child();
        if (*rest) turn(rest);
        else note("next message opens a new context window");
    } else if (!strncmp(l, "/switch", 7) && (!l[7] || l[7] == ' ')) {
        char *d = strtok(l + 7, " \t"), *m = strtok(NULL, " \t");
        const Driver *nd = find_driver(d);
        if (!nd) { fputs("usage: /switch claude|codex|agy [model]\n", stderr); return 0; }
        close_child();
        free(model);
        drv = nd, model = m ? utf8_clean(m) : NULL;
        note("switched to %s%s%s", drv->name, model ? " " : "", model ? model : "");
    } else if (eq(l, "/status")) status();
    else if (l[0] == '/') {
        char *m = expand_skill(l);
        if (m) { turn(m); free(m); }
        else note("unknown command: %.*s (commands: /handoff [prompt], /switch <driver> [model], /status, /quit, or /<skill>)",
                  (int)strcspn(l, " \t"), l);
    } else turn(l);
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 2 && eq(argv[1], "--source")) return print_source();
    setlocale(LC_CTYPE, "");
    ansi = isatty(2);
    ssize_t rl = readlink("/proc/self/exe", self_bin, sizeof self_bin - 1);
    if (rl > 0) self_bin[rl] = 0;
    else if (!(argc > 0 && argv[0] && realpath(argv[0], self_bin)))
        snprintf(self_bin, sizeof self_bin, "%s", argc > 0 && argv[0] ? argv[0] : "minar");
    const char *prompt = NULL, *resume = NULL, *home = getenv("HOME");
    drv = &drivers[0];
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!v) usage();
        i++;
        if (eq(a, "--driver")) { if (!(drv = find_driver(v))) usage(); }
        else if (eq(a, "--model")) { free(model); model = utf8_clean(v); }
        else if (eq(a, "--handoff-at")) { if (!((handoff_at = atof(v)) > 0 && handoff_at < 1e15)) usage(); }
        else if (eq(a, "--resume")) resume = v;
        else if (eq(a, "-p")) prompt = v;
        else usage();
    }
    if (!home) { fputs("minar: HOME is not set\n", stderr); return 2; }
    setenv("DISABLE_AUTO_COMPACT", "1", 0);
    setenv("AGY_CLI_AUTO_COMPACT_OVERRIDE", "1000000", 0);
    if (geteuid() == 0) setenv("IS_SANDBOX", "1", 0);
    if (!getcwd(cwd, sizeof cwd)) strcpy(cwd, ".");
    ccwd = utf8_clean(cwd);

    char *root = cat(home, "/.minar"), *sdir = cat(root, "/sessions/"), id[64];
    proj_dir = cat(root, "/projects/");
    skills_dir = cat(root, "/skills/");
    digest_path = cat(root, "/digest.md");
    hist_path = cat(root, "/history");
    mkdir(root, 0755), mkdir(sdir, 0755), mkdir(proj_dir, 0755), mkdir(skills_dir, 0755);
    if (resume) sess_id = strdup(resume), need_opening = 2;
    else {
        time_t t = time(NULL);
        struct tm tm;
        strftime(id, 32, "%Y%m%d-%H%M%S", localtime_r(&t, &tm));
        snprintf(id + strlen(id), 16, "-%04x", (unsigned)(getpid() ^ t) & 0xffff);
        sess_id = strdup(id), need_opening = 1;
    }
    Buf sp = {0};
    buf_fmt(&sp, "%s%s.jsonl", sdir, sess_id);
    sess_path = sp.p;
    free(sdir), free(root);
    if (resume) {
        FILE *f = fopen(sess_path, "r+");
        if (!f) { fprintf(stderr, "minar: no session %s\n", sess_path); return 1; }
        if (!fseek(f, -1, SEEK_END) && fgetc(f) != '\n') { fseek(f, 0, SEEK_END); fputc('\n', f); }
        fclose(f);
    }

    struct sigaction sa = {0};
    sa.sa_handler = on_sigint;
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    note("session %s (%s)", sess_id, drv->name);

    if (isatty(0)) {
        can_steer = 1;
        rl_readline_name = "minar";
        rl_outstream = stderr;
        rl_attempted_completion_function = complete;
        using_history();
        stifle_history(2000);
        read_history(hist_path);
    }
    if (prompt) {
        one_shot = 1;
        char *m = prompt[0] == '/' ? expand_skill(prompt) : NULL;
        int r = turn(m ? m : prompt);
        free(m);
        if (isatty(0)) write_history(hist_path);
        close_child();
        return r;
    }
    if (isatty(0)) {
        char pbuf[160];
        for (;;) {
            intr = intr_seen = 0;
            make_prompt(pbuf, sizeof pbuf);
            char *l = readline(pbuf);
            if (!l) {
                if (intr) { intr = intr_seen = 0; fputc('\n', stderr); continue; }
                fputc('\n', stderr);
                break;
            }
            if (*l) add_history(l);
            int quit = dispatch(l);
            free(l);
            if (quit) break;
        }
        write_history(hist_path);
    } else {
        Rd in = {.fd = 0};
        char *l;
        for (;;) {
            int r = rd_line(&in, &l);
            if (r < 0) { intr = intr_seen = 0; fputc('\n', stderr); continue; }
            if (r == 0 || dispatch(l)) break;
        }
        free(in.b);
    }
    close_child();
    return 0;
}
