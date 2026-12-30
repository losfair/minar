/* minar: a minimal agent runtime driving claude / codex / acp (agy, vibe) / openai.
 * C11 + POSIX + jansson + libedit.
 * cc -std=c11 -O2 -Wall -Wextra -o minar minar.c -ljansson -ledit */
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#include <mach-o/dyld.h>
#endif
#ifdef __OpenBSD__
#define _BSD_SOURCE
#endif
#define _XOPEN_SOURCE 700
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <jansson.h>
#include <locale.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#if defined(__has_include) && !__has_include(<editline/readline.h>)
#include <readline/readline.h>
#include <readline/history.h>
#else
#include <editline/readline.h>
#endif

#define OUT_MAX 32768      /* tool.out kept as head 16 KB + tail 16 KB */
#define HOST_MAX 262144    /* max bytes for one host event frame */
#define SLOTS 32           /* claude & acp: pending parallel tool calls */
#define WIN_FALLBACK 200000
#define BASH_TIMEOUT 120   /* openai Bash auto-background timeout (seconds) */
#define DIM "\033[38;5;245m"  /* xterm-256 neutral gray (#8a8a8a); readable on dark & light themes */
#ifndef MINAR_VERSION
#define MINAR_VERSION "dev"
#endif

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
static void buf_vfmt(Buf *b, const char *fmt, va_list ap) {
    for (size_t want = 256;;) {
        buf_grow(b, want);
        va_list aq;
        va_copy(aq, ap);
        int k = vsnprintf(b->p + b->n, b->cap - b->n, fmt, aq);
        va_end(aq);
        if (k < 0) return;
        size_t n = (size_t)k;
        if (n < b->cap - b->n) { b->n += n; return; }
        want = n;
    }
}
static void buf_fmt(Buf *b, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    buf_vfmt(b, fmt, ap);
    va_end(ap);
}
static char *cat(const char *a, const char *b) { Buf r = {0}; buf_fmt(&r, "%s%s", a, b); return r.p; }
static char *trim(char *s) {
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    size_t n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) s[--n] = 0;
    return s;
}

/* O(n) raw-fd line reader shared by child stdout, mid-turn stdin, and piped REPL. */
typedef struct { int fd; char *b; size_t len, off, scan, cap; } Rd;

static int rd_has_line(Rd *r) {
    return r->b && r->len > r->off && memchr(r->b + r->off, '\n', r->len - r->off) != NULL;
}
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
    const char *acp_cmd;          /* non-NULL for ACP presets ("" = read MINAR_ACP_CMD) */
    int (*start)(void);
    void (*send)(const char *);
    void (*steer)(const char *);
    int (*line)(json_t *);        /* 0 continue, 1 turn done, 2 turn failed */
    void (*cancel)(void);
} Driver;
static const Driver drivers[6];
#define NDRIVERS (sizeof drivers / sizeof drivers[0])
#define DRIVERS_HELP "claude|codex|acp|agy|vibe|openai"
#define OPENAI (&drivers[5])
#define IS_ACP (drv->acp_cmd != NULL)

enum { UI_IDLE, UI_WAIT, UI_THINK };
enum { EV_NONE, EV_DONE, EV_NEED_HUMAN };

static const Driver *drv;
static char *model;               /* NULL: let the agent pick its default */
static double handoff_at = 0.75;
static int last_exit, turn_tools, turn_posted, host_fd = -1, lock_fd = -1, turn_ev, want_handoff;
static int title_manual, title_changes, title_turn, user_turns;
static char *sess_id, *sess_path, *sess_title, *turn_detail, *hist_path, *ccwd, cwd[4096], self_bin[4096], sock_path[108];
static json_t *oa_msgs;
#ifdef MINAR_HAS_SOURCE
static const unsigned char minar_src[] = {
#include "minar_source.inc"
};
#endif
static struct {
    pid_t pid; int in; Rd rd;
    long id, turn_req, steer_req;
    int turn_done;
    char *thread, *turn, *steer_txt, last_uuid[32];
    Buf steer_q;
} ch;
static long long ctx, win, base_in, base_cached, base_out, win_in, win_cached, win_out;
static int need_opening;          /* 1: fresh session, 2: new context window */
static volatile sig_atomic_t intr, ch_pgid;
static int intr_seen, in_turn, turn_busy, mid_ho, steered, ansi, can_steer, steer_eof, rpc_mode;
static int ui_st = UI_IDLE, ui_nl = 1;
static Buf text;
static Rd steer_rd = {.fd = 0};
static struct { char *id, *name, *in; } slot[SLOTS];
static void status(void);
static char *read_line(void);
static void srv_ev(json_t *p);
static void srv_handle(char *l);
static int want_stdin(void) { return can_steer && !steer_eof && (rpc_mode ? turn_busy : in_turn && !intr_seen); }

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
static long long jint(json_t *j, const char *p) {
    long long v = json_integer_value(jp(j, p));
    return v < 0 ? 0 : v > (1LL << 50) ? (1LL << 50) : v;
}
static json_int_t now(void) { return (json_int_t)time(NULL); }

static void ui_mode(int m) {
    if (rpc_mode || ui_st == m) return;
    if (ui_st == UI_WAIT && ansi) { fputs("\r\033[K", stderr); fflush(stderr); }
    else if (ui_st == UI_THINK) {
        if (ansi) fputs("\033[0m", stderr);
        if (!ui_nl) fputc('\n', stderr);
        fflush(stderr);
    }
    ui_st = m, ui_nl = 1;
    if (m == UI_WAIT && ansi) { fputs(MB_CUR_MAX > 1 ? DIM "…\033[0m" : DIM "...\033[0m", stderr); fflush(stderr); }
    else if (m == UI_THINK && ansi) { fputs(DIM "\033[3m", stderr); fflush(stderr); }
}
static void break_text(void) {
    if (text.n && text.p[text.n - 1] != '\n') buf_add(&text, "\n", 1);
}
static void note(const char *fmt, ...) {
    va_list ap;
    if (rpc_mode) {
        Buf b = {0};
        va_start(ap, fmt);
        buf_vfmt(&b, fmt, ap);
        va_end(ap);
        char *cb = utf8_clean(b.p ? b.p : "");
        srv_ev(json_pack("{s:s,s:s}", "type", "note", "text", cb));
        free(cb), free(b.p);
        return;
    }
    ui_mode(UI_IDLE);
    if (ansi) fputs(DIM, stderr);
    fputs("[minar] ", stderr);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputs(ansi ? "\033[0m\n" : "\n", stderr);
    fflush(stderr);
}
static void say_think(const char *s) {
    if (!s || !*s) return;
    break_text();
    if (rpc_mode) {
        char *cs = utf8_clean(s);
        srv_ev(json_pack("{s:s,s:s}", "type", "think", "text", cs));
        free(cs);
        return;
    }
    ui_mode(UI_THINK);
    fputs(s, stderr);
    fflush(stderr);
    ui_nl = s[strlen(s) - 1] == '\n';
}
static void emit_post(const char *msg) {
    if (rpc_mode) { srv_ev(json_pack("{s:s,s:s}", "type", "post", "text", msg)); return; }
    ui_mode(UI_IDLE);
    if (ansi) { fputc('\n', stderr); fflush(stderr); }
    fputs(msg, stdout);
    if (msg[strlen(msg) - 1] != '\n') putchar('\n');
    fflush(stdout);
    if (ansi) { fputc('\n', stderr); fflush(stderr); }
}
static void emit_title(const char *t, int manual) {
    if (rpc_mode) srv_ev(json_pack("{s:s,s:s,s:b}", "type", "title", "title", t, "manual", manual));
    else note("title: %s", t);
}
static void add_text(const char *s) { if (s) buf_add(&text, s, strlen(s)); }
static void add_block(const char *s) { if (s && *s) { break_text(); add_text(s); } }
static long long cur_win(void) {
    const char *s = getenv("MINAR_CONTEXT_WINDOW");
    if (s && *s) {
        char *e = NULL;
        errno = 0;
        long long v = strtoll(s, &e, 10);
        if (!errno && e && !*e && v > 0 && v <= (1LL << 50)) return v;
    }
    return win;
}
static long long limit(void) {
    long long w = cur_win(), base = w ? w : WIN_FALLBACK;
    return handoff_at < 1.0 ? (long long)(base * handoff_at) : (long long)handoff_at;
}

/* ---------- 2. JSONL transcript & opening header ---------- */

static void logj(json_t *o) {
    FILE *f = fopen(sess_path, "a");
    if (o && f) { json_dumpf(o, f, JSON_COMPACT); fputc('\n', f); }
    if (f) fclose(f);
    json_decref(o);
}

static void show_tool(const char *name, const char *in) {
    char *ci = utf8_clean(in);
    break_text();
    if (rpc_mode) {
        char *cn = utf8_clean(name);
        srv_ev(json_pack("{s:s,s:s,s:s}", "type", "tool_start", "name", cn, "input", ci));
        free(cn), free(ci);
        return;
    }
    size_t n = strcspn(ci, "\n");
    ui_mode(UI_IDLE);
    if (n > 120) { n = 120; while (n && ((unsigned char)ci[n] & 0xC0) == 0x80) n--; }
    const char *dot = MB_CUR_MAX > 1 ? "·" : "*";
    if (ansi) fprintf(stderr, "\033[36m%s\033[0m \033[1;36m%s\033[0m " DIM "%.*s\033[0m\n", dot, name, (int)n, ci);
    else fprintf(stderr, "%s %s: %.*s\n", dot, name, (int)n, ci);
    fflush(stderr);
    free(ci);
}

static void log_tool(const char *name, const char *in, const char *out, int done) {
    char *co = clip(out ? out : ""), *ci = utf8_clean(in), *o = utf8_clean(co);
    free(co);
    break_text();
    ui_mode(UI_IDLE);
    logj(json_pack("{s:s,s:I,s:s,s:s,s:s}", "t", "tool", "ts", now(), "name", name, "in", ci, "out", o));
    if (rpc_mode) {
        char *cn = utf8_clean(name);
        srv_ev(json_pack("{s:s,s:s,s:s,s:s}", "type", "tool_end", "name", cn, "input", ci, "output", o));
        free(cn);
    }
    if (done) turn_tools++;
    free(ci), free(o);
}

static char *tool_in(json_t *in) {
    const char *s = json_string_value(json_object_get(in, "command"));
    if (!s) s = json_string_value(json_object_get(in, "CommandLine"));   /* agy run_command */
    if (!s) s = json_string_value(json_object_get(in, "query"));
    if (!s) s = json_string_value(in);
    if (s) return strdup(s);
    char *d = in ? json_dumps(in, JSON_COMPACT | JSON_ENCODE_ANY) : NULL;
    return d ? d : strdup("");
}

/* Context-window header: system message on openai (msg==NULL), prepended on others. */
static char *opening(const char *msg) {
    Buf o = {0}, src_hint = {0}, t_hint = {0};
#ifdef MINAR_HAS_SOURCE
    buf_fmt(&src_hint, " Source: `%s --source`.", self_bin);
#endif
    if (sess_title) buf_fmt(&t_hint, " (\"%s\")", sess_title);
    buf_fmt(&o, "[minar] %s %s%s. Cwd: %s. Transcript: %s (JSONL: meta|user|tool|assistant|host|title; sessions in ~/.minar/sessions/).%s\n"
            "Tools: %s. Memory: ~/.minar/digest.md (<=8 KB), ~/.minar/projects/<name>.md (<=24 KB); "
            "Skills: ./.agents/skills/*/SKILL.md (overrides ~/.minar/skills/*/SKILL.md) — read via Bash only when relevant; update in place, no progress logs. %s\n"
            "Host calls (via Bash; `%s call <tool>`, body via stdin e.g. `<<'EOF'`): "
            "only `post` reaches the user; your ordinary output reaches nobody (never repeat posted content there). "
            "End every turn with `done` (stdin: brief 1-line evidence — e.g. commit, test, or answered) "
            "or `need_human` (stdin: what the user must give/decide, asked via `post` first; never for greetings or open-ended chat, never invent unasked work). "
            "Other tools: `title` (once topic is clear, <=30 chars, user's language), `handoff`, `status`.",
            need_opening == 1 ? "Session" : "New context window for session", sess_id,
            t_hint.p ? t_hint.p : "", ccwd, sess_path,
            src_hint.p ? src_hint.p : "", drv == OPENAI ? "Bash" : "Bash, WebSearch",
            need_opening == 1
                ? "Search transcripts via Bash (tail/rg) if needed."
                : "Read needed context from the transcript tail (and earlier decisions) via Bash before acting.",
            self_bin);
    if (msg) buf_fmt(&o, "\n---\n%s", msg);
    free(src_hint.p), free(t_hint.p);
    char *clean = utf8_clean(o.p);
    free(o.p);
    return clean;
}

/* ---------- 3. child process, signals, I/O multiplexer ---------- */

static void wait_term(int s) { signal(s, SIG_IGN); kill(0, s); }

static int spawn(const char **argv, int out_fd) {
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
        sock_path[0] = 0;    /* child must never unlink parent's host socket */
        setsid();            /* own session & pgid, detached from /dev/tty */
        dup2(a[0], 0);
        close(a[0]), close(a[1]), close(b[0]);
        if (out_fd >= 0) {
            dup2(out_fd, 1); dup2(out_fd, 2); if (out_fd > 2) close(out_fd);
            pid_t g = fork(); /* waiter keeps exit sentinel b[1]; command's descendants never inherit it */
            if (g < 0) _exit(127);
            if (g > 0) {
                int st = 0;
                signal(SIGTERM, wait_term), signal(SIGHUP, wait_term), signal(SIGINT, wait_term);
                for (int fd = 0; fd < FD_SETSIZE; fd++) if (fd != b[1]) close(fd);
                while (waitpid(g, &st, 0) < 0 && errno == EINTR) ;
                _exit(WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st));
            }
        } else dup2(b[1], 1);
        close(b[1]);
        signal(SIGPIPE, SIG_DFL);
        execvp(argv[0], (char *const *)argv);
        fprintf(stderr, "minar: exec %s: %s\n", argv[0], strerror(errno));
        _exit(127);
    }
    close(a[0]), close(b[1]);
    if (p < 0) { close(a[1]); close(b[0]); return -1; }
    ch.pid = p, ch_pgid = (sig_atomic_t)p, ch.in = a[1], ch.rd.fd = b[0];
    ch.rd.len = ch.rd.off = ch.rd.scan = 0;
    ch.id = ch.turn_req = ch.steer_req = ch.turn_done = 0;
    ch.last_uuid[0] = 0;
    return 0;
}

static void slot_free(int k) {
    free(slot[k].id), free(slot[k].name), free(slot[k].in);
    slot[k].id = slot[k].name = slot[k].in = NULL;
}
static int slot_find(const char *id) {
    if (!id || !*id) return -1;
    for (int k = 0; k < SLOTS; k++) if (slot[k].id && eq(id, slot[k].id)) return k;
    return -1;
}
static void slot_put(const char *id, const char *name, char *in) {
    int s = slot_find(id);
    if (s >= 0) { free(slot[s].name); free(slot[s].in); slot[s].name = strdup(name); slot[s].in = in; return; }
    for (s = 0; s < SLOTS && slot[s].id; s++) ;
    if (s == SLOTS || !id || !*id) { log_tool(name, in, "", 0); free(in); return; }
    slot[s].id = strdup(id), slot[s].name = strdup(name), slot[s].in = in;
}
static void slot_flush(void) {
    for (int k = 0; k < SLOTS; k++)
        if (slot[k].id) { log_tool(slot[k].name, slot[k].in, "", 0); slot_free(k); }
}

static int wait_exit(pid_t pid, int *st) {
    for (int i = 0; i < 40; i++) {
        if (waitpid(pid, st, WNOHANG) == pid) return 1;
        nanosleep(&(struct timespec){0, 50000000}, NULL);
    }
    return 0;
}

static int reap_sub(void) {
    int st = 0;
    if (!ch.pid) return -1;
    if (ch.in >= 0) { close(ch.in); ch.in = -1; }
    if (ch.rd.fd >= 0) { close(ch.rd.fd); ch.rd.fd = -1; }
    if (!wait_exit(ch.pid, &st)) {
        kill(-ch.pid, SIGTERM);
        if (!wait_exit(ch.pid, &st)) {
            kill(-ch.pid, SIGKILL);
            while (waitpid(ch.pid, &st, 0) < 0 && errno == EINTR) ;
        }
    }
    ch.pid = 0, ch_pgid = 0;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* Close the resident child; the next turn starts a new context window. */
static void close_child(void) {
    if (!need_opening) need_opening = 2;
    if (oa_msgs) { json_decref(oa_msgs); oa_msgs = NULL; }
    base_in += win_in, base_cached += win_cached, base_out += win_out;
    win_in = win_cached = win_out = 0;
    if (!ch.pid) return;
    last_exit = reap_sub();
    free(ch.thread), free(ch.turn), free(ch.steer_txt), free(ch.steer_q.p);
    ch.thread = ch.turn = ch.steer_txt = NULL, ch.steer_q = (Buf){0};
    ch.turn_done = 0, ch.steer_req = 0;
    slot_flush();
}

static void on_sigint(int s) { (void)s; intr++; }
static void on_term(int s) {
    pid_t p = (pid_t)ch_pgid;
    if (p > 0) kill(-p, SIGTERM);
    if (sock_path[0]) unlink(sock_path);
    struct stat st;
    if (lock_fd >= 0 && !fstat(lock_fd, &st) && st.st_size == 0) unlink(sess_path);
    signal(s, SIG_DFL);
    raise(s);
}

/* 1st Ctrl-C in turn: protocol cancel; 2nd: SIGTERM group; 3rd+: SIGKILL group. */
static void handle_intr(void) {
    if (!intr) return;
    intr = 0;
    if (++intr_seen == 1 && in_turn) {
        note(rpc_mode ? "interrupting" : "interrupting (Ctrl-C again sends SIGTERM)");
        drv->cancel();
    } else if (ch.pid) {
        int sig = intr_seen >= 3 ? SIGKILL : SIGTERM;
        note("%s -> %d", sig == SIGKILL ? "SIGKILL" : "SIGTERM", (int)ch.pid);
        kill(-ch.pid, sig);
    }
}

static struct timespec mono_after(int sec) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    t.tv_sec += sec;
    return t;
}

static int rpc_peer_gone(void) {
    struct pollfd p = {1, POLLOUT, 0};
    return poll(&p, 1, 0) > 0 && (p.revents & (POLLERR | POLLHUP | POLLNVAL));
}

/* Race-free SIGINT-aware pselect: end == NULL waits for I/O; non-NULL caps wait. */
static int pselect_intr(int want_child, int watch_in, const struct timespec *end) {
    struct timespec now_ts, rem;
    sigset_t blk, old;
    sigemptyset(&blk);
    sigaddset(&blk, SIGINT);
    sigprocmask(SIG_BLOCK, &blk, &old);
    for (;;) {
        if (intr) {
            sigprocmask(SIG_SETMASK, &old, NULL);
            if (!want_child && end) { intr = 0; intr_seen++; return -1; }
            handle_intr();
            sigprocmask(SIG_BLOCK, &blk, &old);
            continue;
        }
        if (rpc_mode && rpc_peer_gone()) {
            sigprocmask(SIG_SETMASK, &old, NULL);
            intr_seen = 1;
            if (ch.pid) kill(-ch.pid, SIGTERM);
            return -1;
        }
        if (watch_in && rpc_mode && rd_has_line(&steer_rd)) {
            sigprocmask(SIG_SETMASK, &old, NULL);
            return 2;
        }
        struct timespec *tp = NULL, peer_tv = {1, 0};
        if (end && !intr_seen) {
            clock_gettime(CLOCK_MONOTONIC, &now_ts);
            if (now_ts.tv_sec > end->tv_sec || (now_ts.tv_sec == end->tv_sec && now_ts.tv_nsec >= end->tv_nsec)) {
                sigprocmask(SIG_SETMASK, &old, NULL);
                return 0;
            }
            rem.tv_sec = end->tv_sec - now_ts.tv_sec;
            rem.tv_nsec = end->tv_nsec - now_ts.tv_nsec;
            if (rem.tv_nsec < 0) { rem.tv_sec--; rem.tv_nsec += 1000000000L; }
            tp = &rem;
        }
        if (rpc_mode && steer_eof && (!tp || tp->tv_sec >= 1)) tp = &peer_tv;
        fd_set rfds;
        FD_ZERO(&rfds);
        int nfds = 0;
        if (want_child) { FD_SET(ch.rd.fd, &rfds); nfds = ch.rd.fd + 1; }
        if (in_turn && host_fd >= 0) { FD_SET(host_fd, &rfds); if (host_fd + 1 > nfds) nfds = host_fd + 1; }
        if (watch_in) { FD_SET(0, &rfds); if (!nfds) nfds = 1; }
        int pr = pselect(nfds, nfds ? &rfds : NULL, NULL, NULL, tp, &old);
        if (pr < 0) {
            if (errno == EINTR) continue;
            sigprocmask(SIG_SETMASK, &old, NULL);
            return -1;
        }
        if (pr == 0 && tp == &peer_tv) continue;
        int mask = (want_child && FD_ISSET(ch.rd.fd, &rfds) ? 1 : 0)
                 | (watch_in && FD_ISSET(0, &rfds) ? 2 : 0)
                 | (in_turn && host_fd >= 0 && FD_ISSET(host_fd, &rfds) ? 4 : 0);
        sigprocmask(SIG_SETMASK, &old, NULL);
        return mask;
    }
}

static void do_steer(const char *l) {
    char *cl = utf8_clean(l);
    if (!rpc_mode) add_history(cl);
    logj(json_pack("{s:s,s:I,s:s}", "t", "user", "ts", now(), "text", cl));
    user_turns++;
    note("steered: %s", cl);
    steered = 1;
    turn_posted = 0;
    if (turn_ev == EV_NEED_HUMAN || turn_ev == EV_DONE) { turn_ev = EV_NONE; free(turn_detail); turn_detail = NULL; }
    if (!mid_ho) drv->steer(cl);
    free(cl);
}

static void handle_steer(char *l) {
    l = trim(l);
    if (!*l) return;
    if (eq(l, "/status")) { status(); return; }
    if (intr_seen) return;
    if (l[0] == '/') {
        note("only /status allowed mid-turn (finish or Ctrl-C before %.*s)", (int)strcspn(l, " \t"), l);
        return;
    }
    do_steer(l);
}

static void poll_steer(void) {
    if (rpc_mode) {
        char *l;
        if (!rd_has_line(&steer_rd)) {
            int f = rd_feed(&steer_rd);
            if (f == 0) { steer_eof = 1; if (rd_tail(&steer_rd, &l)) srv_handle(l); }
            if (f <= 0) return;
        }
        while (rd_pop(&steer_rd, &l)) srv_handle(l);
        return;
    }
    int f = rd_feed(&steer_rd);
    if (f <= 0) { if (f == 0) steer_eof = 1; return; }
    Buf joined = {0};
    char *l;
    while (rd_pop(&steer_rd, &l)) {
        size_t n = strlen(l);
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

static char *json_line(json_t *j, size_t *len) {
    char *s = j ? json_dumps(j, JSON_COMPACT) : NULL;
    json_decref(j);
    if (!s) return NULL;
    size_t n = strlen(s);
    s = realloc(s, n + 2);
    s[n] = '\n', s[n + 1] = 0;
    *len = n + 1;
    return s;
}

static int sock_write(int fd, const char *p, size_t rem) {
    while (rem) {
        ssize_t k = write(fd, p, rem);
        if (k > 0) p += k, rem -= (size_t)k;
        else if (!(k < 0 && errno == EINTR)) return -1;
    }
    return 0;
}

static int sock_send(int fd, json_t *j) {
    size_t n;
    char *s = json_line(j, &n);
    if (!s) return -1;
    int err = sock_write(fd, s, n);
    free(s);
    return err;
}

static char *sock_recv(int fd, int timeout_s, int check_intr) {
    Buf b = {0};
    char tmp[4096];
    struct timespec dl, cur;
    clock_gettime(CLOCK_MONOTONIC, &dl);
    dl.tv_sec += timeout_s;
    while (b.n < HOST_MAX && !memchr(b.p ? b.p : "", '\n', b.n)) {
        if (check_intr && intr) { free(b.p); return NULL; }
        clock_gettime(CLOCK_MONOTONIC, &cur);
        long ms = (dl.tv_sec - cur.tv_sec) * 1000L + (dl.tv_nsec - cur.tv_nsec) / 1000000L;
        if (ms <= 0) { free(b.p); return NULL; }
        struct pollfd pfd = {fd, POLLIN, 0};
        int pr = poll(&pfd, 1, (int)ms);
        if (pr == 0) { free(b.p); return NULL; }
        if (pr < 0) { if (errno == EINTR) continue; free(b.p); return NULL; }
        ssize_t k = read(fd, tmp, sizeof tmp);
        if (k > 0) buf_add(&b, tmp, (size_t)k);
        else if (k == 0) break;
        else if (errno != EINTR) { free(b.p); return NULL; }
    }
    char *nl = b.p ? memchr(b.p, '\n', b.n) : NULL;
    if (nl) *nl = 0;
    return b.p;
}

static void set_term_title(void) {
    if (ansi && sess_title) { fprintf(stderr, "\033]0;minar: %s\007", sess_title); fflush(stderr); }
}

static char *clean_title(const char *s) {
    char *u = utf8_clean(s ? s : "");
    Buf b = {0};
    int sp = 0;
    for (const unsigned char *p = (const unsigned char *)u; *p; p++) {
        if (*p <= 0x20 || *p == 0x7f) sp = b.n > 0;
        else {
            if (sp) { buf_add(&b, " ", 1); sp = 0; }
            buf_add(&b, (const char *)p, 1);
        }
    }
    free(u);
    while (b.n) {
        if (b.p[b.n - 1] == ' ' || b.p[b.n - 1] == '.') b.n--;
        else if (b.n >= 3 && !memcmp(b.p + b.n - 3, "\xe3\x80\x82", 3)) b.n -= 3;
        else break;
    }
    size_t cp = 0, cut = b.n;
    for (size_t i = 0; i < b.n; i++)
        if (((unsigned char)b.p[i] & 0xC0) != 0x80 && ++cp > 30) { cut = i; break; }
    while (cut && b.p[cut - 1] == ' ') cut--;
    if (!b.p) return strdup("");
    b.p[cut] = 0;
    return b.p;
}

/* Apply a session title (manual=0: agent, monoid rules; manual=1: user override).
 * Returns 1 if changed, 0 if unchanged, -1 if rejected (*err set). */
static int apply_title(const char *raw, int manual, const char **err) {
    char *t = clean_title(raw);
    if (!*t) { free(t); *err = "title requires text"; return -1; }
    if (!manual) {
        if (title_manual) { free(t); *err = "user set this title"; return -1; }
        if (sess_title && eq(sess_title, t)) { free(t); return 0; }
        if (sess_title) {
            if (title_changes >= 2) { free(t); *err = "title change limit reached"; return -1; }
            if (user_turns - title_turn < 5) {
                free(t);
                *err = "too soon to retitle; change only when the topic moved on";
                return -1;
            }
            title_changes++;
        }
    } else title_manual = 1;
    free(sess_title);
    sess_title = t;
    title_turn = user_turns;
    set_term_title();
    return 1;
}

static int do_title(const char *raw, int manual, const char **err) {
    int rc = apply_title(raw, manual, err);
    if (rc > 0) {
        logj(json_pack("{s:s,s:I,s:s,s:b}", "t", "title", "ts", now(), "title", sess_title, "manual", manual));
        emit_title(sess_title, manual);
    }
    return rc;
}

static json_t *status_json(void) {
    char *cs = utf8_clean(sess_id), *cp = utf8_clean(sess_path);
    json_t *j = json_pack("{s:s,s:s,s:s?,s:s,s:s,s:s,s:s?,s:I,s:I,s:I,s:{s:I,s:I,s:I},s:b}",
                          "version", MINAR_VERSION, "session", cs, "title", sess_title,
                          "cwd", ccwd, "transcript", cp, "driver", drv->name, "model", model,
                          "ctx", (json_int_t)ctx, "window", (json_int_t)cur_win(), "handoff_at", (json_int_t)limit(),
                          "tokens", "input", (json_int_t)(base_in + win_in),
                          "cached", (json_int_t)(base_cached + win_cached),
                          "output", (json_int_t)(base_out + win_out), "in_turn", turn_busy);
    free(cs), free(cp);
    return j;
}

static json_t *host_dispatch(json_t *req) {
    const char *tool = jps(req, "tool"), *tx = jps(req, "arg");
    if (!tool || !*tool) return json_pack("{s:b,s:s}", "ok", 0, "error", "missing tool");
    if (eq(tool, "status")) {
        json_t *st = status_json();
        json_object_set_new(st, "ok", json_true());
        json_object_set_new(st, "tool", json_string("status"));
        return st;
    }
    if (eq(tool, "title")) {
        const char *err = NULL;
        if (do_title(tx ? tx : "", 0, &err) < 0) return json_pack("{s:b,s:s}", "ok", 0, "error", err);
        return json_pack("{s:b,s:s,s:s}", "ok", 1, "tool", "title", "title", sess_title);
    }
    if (eq(tool, "post")) {
        if (!tx || !*tx) return json_pack("{s:b,s:s}", "ok", 0, "error", "post requires a message");
        char *msg = utf8_clean(tx);
        emit_post(msg);
        logj(json_pack("{s:s,s:I,s:s,s:s}", "t", "host", "ts", now(), "tool", "post", "arg", msg));
        free(msg);
        turn_posted = 1;
        return json_pack("{s:b,s:s}", "ok", 1, "tool", "post");
    }
    if (!eq(tool, "done") && !eq(tool, "need_human") && !eq(tool, "handoff"))
        return json_pack("{s:b,s:s}", "ok", 0, "error", "unknown tool");
    if (eq(tool, "need_human") && (!tx || !*tx))
        return json_pack("{s:b,s:s}", "ok", 0, "error", "need_human requires a message");
    if ((eq(tool, "done") || eq(tool, "need_human")) && !turn_posted)
        return json_pack("{s:b,s:s}", "ok", 0, "error",
                         eq(tool, "done") ? "no message posted this turn; call 'minar call post' first"
                                          : "ask the user visibly first via 'minar call post'");
    char *ctx_s = tx && *tx ? utf8_clean(tx) : NULL;
    json_t *rec = json_pack("{s:s,s:I,s:s}", "t", "host", "ts", now(), "tool", tool);
    if (ctx_s) json_object_set_new(rec, "arg", json_string(ctx_s));
    logj(rec);
    json_t *resp;
    if (eq(tool, "done")) {
        turn_ev = EV_DONE;
        free(turn_detail), turn_detail = ctx_s ? strdup(ctx_s) : NULL;
        if (rpc_mode) srv_ev(json_pack("{s:s,s:s?}", "type", "done", "text", ctx_s));
        else note("done%s%s", ctx_s ? ": " : "", ctx_s ? ctx_s : "");
        resp = json_pack("{s:b,s:s}", "ok", 1, "tool", "done");
    } else if (eq(tool, "need_human")) {
        turn_ev = EV_NEED_HUMAN;
        free(turn_detail), turn_detail = ctx_s ? strdup(ctx_s) : NULL;
        if (rpc_mode) srv_ev(json_pack("{s:s,s:s}", "type", "need_human", "text", ctx_s));
        else note("need_human: %s (type anytime to reply)", ctx_s);
        resp = json_pack("{s:b,s:s,s:s}", "ok", 1, "tool", "need_human", "note",
                         "shown to user; continue unblocked work now, or end turn when fully blocked");
    } else {
        want_handoff = 1;
        note("handoff requested by agent");
        resp = json_pack("{s:b,s:s,s:s}", "ok", 1, "tool", "handoff", "note",
                         "next turn will open a fresh context window");
    }
    free(ctx_s);
    return resp;
}

static void host_accept(void) {
    int cfd = accept(host_fd, NULL, NULL);
    if (cfd < 0) return;
    struct timeval tv = {2, 0};
    setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    char *line = sock_recv(cfd, 2, 1);
    if (!intr) {
        json_t *req = line ? parse_line(line) : NULL;
        sock_send(cfd, req ? host_dispatch(req) : json_pack("{s:b,s:s}", "ok", 0, "error", "invalid json"));
        json_decref(req);
    }
    free(line);
    close(cfd);
}

static void host_drain(void) {
    if (host_fd < 0) return;
    for (;;) {
        struct pollfd pfd = {host_fd, POLLIN, 0};
        if (poll(&pfd, 1, 0) <= 0 || !(pfd.revents & POLLIN)) break;
        int cfd = accept(host_fd, NULL, NULL);
        if (cfd < 0) break;
        struct timeval tv = {0, 200000};
        setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        sock_send(cfd, json_pack("{s:b,s:s}", "ok", 0, "error", "no active turn"));
        close(cfd);
    }
}

static void host_init(void) {
    unsetenv("MINAR_SOCK");
    const char *dirs[2] = {getenv("TMPDIR"), "/tmp"};
    int err = 0;
    for (int i = 0; i < 2; i++) {
        const char *tmp = dirs[i];
        if (!tmp || !*tmp || strlen(tmp) > 64) continue;
        if (i == 1 && dirs[0] && eq(dirs[0], "/tmp")) continue;
        snprintf(sock_path, sizeof sock_path, "%s/minar-%ld.sock", tmp, (long)getpid());
        unlink(sock_path);
        int fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0 || fd >= FD_SETSIZE) { err = fd < 0 ? errno : EMFILE; if (fd >= 0) close(fd); sock_path[0] = 0; break; }
        fcntl(fd, F_SETFD, FD_CLOEXEC);
        struct sockaddr_un sa = {0};
        sa.sun_family = AF_UNIX;
        snprintf(sa.sun_path, sizeof sa.sun_path, "%s", sock_path);
        if (!bind(fd, (struct sockaddr *)&sa, sizeof sa) && !listen(fd, 16)) {
            host_fd = fd;
            setenv("MINAR_SOCK", sock_path, 1);
            setenv("MINAR_BIN", self_bin, 1);
            return;
        }
        err = errno;
        close(fd), unlink(sock_path), sock_path[0] = 0;
    }
    note("host socket failed: %s", strerror(err ? err : ENOENT));
}

static void host_close(void) {
    if (host_fd >= 0) { close(host_fd); host_fd = -1; }
    if (sock_path[0]) { unlink(sock_path); sock_path[0] = 0; }
}

static int cmd_call(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    if (argc != 1 || !argv[0][0]) { fputs("usage: minar call <tool> (body on stdin)\n", stderr); return 2; }
    const char *sp = getenv("MINAR_SOCK");
    if (!sp || !*sp || strlen(sp) >= sizeof((struct sockaddr_un){0}).sun_path) {
        fputs("minar call: MINAR_SOCK is not set\n", stderr);
        return 2;
    }
    Buf pl = {0};
    if (!isatty(0)) {
        char tmp[4096];
        for (;;) {
            ssize_t k = read(0, tmp, sizeof tmp);
            if (k < 0 && errno == EINTR) continue;
            if (k <= 0) break;
            if (pl.n + (size_t)k > HOST_MAX) {
                fputs("minar call: body too large\n", stderr);
                free(pl.p);
                return 1;
            }
            buf_add(&pl, tmp, (size_t)k);
        }
        if (pl.n && pl.p[pl.n - 1] == '\n') pl.p[--pl.n] = 0;
    }
    char *ct = utf8_clean(argv[0]);
    json_t *req = json_pack("{s:s}", "tool", ct);
    free(ct);
    if (pl.n) { char *ca = utf8_clean(pl.p); json_object_set_new(req, "arg", json_string(ca)); free(ca); }
    free(pl.p);
    size_t wlen = 0;
    char *wire = json_line(req, &wlen);
    if (!wire || wlen > HOST_MAX) { fputs("minar call: body too large\n", stderr); free(wire); return 1; }
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) { perror("minar call: socket"); free(wire); return 1; }
    struct timeval tv = {10, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    struct sockaddr_un sa = {0};
    sa.sun_family = AF_UNIX;
    snprintf(sa.sun_path, sizeof sa.sun_path, "%s", sp);
    if (connect(fd, (struct sockaddr *)&sa, sizeof sa)) {
        fprintf(stderr, "minar call: connect %s: %s\n", sp, strerror(errno));
        close(fd), free(wire);
        return 1;
    }
    int werr = sock_write(fd, wire, wlen);
    free(wire);
    shutdown(fd, SHUT_WR);
    char *line = sock_recv(fd, 10, 0);
    close(fd);
    if (werr || !line) { fputs("minar call: no response from host\n", stderr); free(line); return 1; }
    puts(line);
    json_t *resp = json_loads(line, 0, NULL);
    free(line);
    int ok = resp && json_is_true(json_object_get(resp, "ok"));
    json_decref(resp);
    return ok ? 0 : 1;
}

static json_t *read_msg(void) {
    char *l;
    json_t *j;
    for (;;) {
        handle_intr();
        if (rd_pop(&ch.rd, &l)) { if ((j = parse_line(l))) return j; continue; }
        int m = pselect_intr(1, want_stdin(), NULL);
        if (m < 0) return NULL;
        if (m & 1) {
            int f = rd_feed(&ch.rd);
            if (f == 0) return rd_tail(&ch.rd, &l) ? parse_line(l) : NULL;
            continue;
        }
        if (m & 4) host_accept();
        if (m & 2) poll_steer();
    }
}

static int write_all(int fd, const char *s, size_t n) {
    while (n) {
        if (intr) {
            intr = 0, intr_seen++;
            if (ch.pid) kill(-ch.pid, SIGTERM);
            return -1;
        }
        ssize_t k = write(fd, s, n);
        if (k > 0) s += k, n -= (size_t)k;
        else if (!(k < 0 && errno == EINTR)) return -1;
    }
    return 0;
}

static void send_json(json_t *j) {
    if (!j) { note("cannot encode message"); return; }
    size_t n;
    char *s = json_line(j, &n);
    if (!s) return;
    write_all(ch.in, s, n);
    free(s);
}

/* ---------- 4. drivers ---------- */

static void rpc_out(json_int_t id, const char *method, json_t *params) {
    json_t *m = json_object();
    if (IS_ACP) json_object_set_new(m, "jsonrpc", json_string("2.0"));
    if (id) json_object_set_new(m, "id", json_integer(id));
    json_object_set_new(m, "method", json_string(method));
    if (params) json_object_set_new(m, "params", params);
    send_json(m);
}
static long rpc_send(const char *method, json_t *params) { rpc_out(++ch.id, method, params); return ch.id; }

static void reverse(json_t *j) {
    json_t *id = json_object_get(j, "id"), *m, *o, *opts = jp(j, "params.options");
    const char *pick = NULL, *once = NULL;
    size_t i;
    if (!id || (!json_is_integer(id) && (!json_is_string(id) || strlen(json_string_value(id)) > 128))) return;
    if (IS_ACP && eq(json_string_value(json_object_get(j, "method")), "session/request_permission")) {
        json_array_foreach(opts, i, o) {
            const char *k = json_string_value(json_object_get(o, "kind"));
            const char *oid = json_string_value(json_object_get(o, "optionId"));
            if (!oid || strlen(oid) > 128) continue;
            if (eq(k, "allow_always")) { pick = oid; break; }
            if (!once && k && !strncmp(k, "allow", 5)) once = oid;
        }
        if (!pick) pick = once ? once : jps(json_array_get(opts, 0), "optionId");
        if (pick && strlen(pick) > 128) pick = NULL;
        m = json_pack("{s:O,s:{s:{s:s,s:s?}}}", "id", id, "result", "outcome",
                      "outcome", "selected", "optionId", pick);
    } else
        m = json_pack("{s:O,s:{s:i,s:s}}", "id", id, "error", "code", -32601,
                      "message", "Method not found");
    if (IS_ACP) json_object_set_new(m, "jsonrpc", json_string("2.0"));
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
    return spawn(av, -1);
}
static void cl_send(const char *t) {
    snprintf(ch.last_uuid, sizeof ch.last_uuid, "minar-%ld", ++ch.id);
    send_json(json_pack("{s:s,s:s,s:{s:s,s:[{s:s,s:s}]}}", "type", "user", "uuid", ch.last_uuid,
                        "message", "role", "user", "content", "type", "text", "text", t));
}
static void cl_steer(const char *t) {
    char id[32];
    snprintf(id, sizeof id, "bg-%ld", ++ch.id);
    send_json(json_pack("{s:s,s:s,s:{s:s}}", "type", "control_request", "request_id", id,
                        "request", "subtype", "background_tasks"));
    cl_send(t);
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
    int k = slot_find(id);
    if (k >= 0) { log_tool(slot[k].name, slot[k].in, b.p, 1); slot_free(k); }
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
        if (eq(jps(j, "event.delta.type"), "thinking_delta")) say_think(jps(j, "event.delta.thinking"));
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
                show_tool(name, in);
                slot_put(jps(c, "id"), name, in);
            }
        }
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
        if (json_is_true(json_object_get(j, "is_error")) && !intr_seen && !mid_ho && !eq(jps(j, "terminal_reason"), "aborted_tools")) {
            const char *r = jps(j, "result");
            note("claude error: %s", r ? r : jps(j, "subtype") ? jps(j, "subtype") : "?");
            return 2;
        }
        if (!intr_seen && !mid_ho && (jint(j, "queued_turn_count") > 0 || !cl_uuid_seen(j))) return 0;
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
    if (spawn(av, -1)) return -1;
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
    ch.steer_req = 0, ch.turn_done = 0;
    free(ch.steer_txt), ch.steer_txt = NULL;
    ch.turn_req = rpc_send("turn/start", json_pack("{s:s,s:[{s:s,s:s}]}", "threadId", ch.thread,
                                                   "input", "type", "text", "text", t));
}
static void cx_steer(const char *t) {
    if (ch.turn && !ch.steer_req && !ch.steer_q.n) {
        free(ch.steer_txt);
        ch.steer_txt = strdup(t);
        ch.steer_req = rpc_send("turn/steer", json_pack("{s:s,s:s,s:[{s:s,s:s}]}", "threadId", ch.thread,
                                                        "expectedTurnId", ch.turn, "input", "type", "text", "text", t));
    } else {
        if (ch.steer_q.n) buf_add(&ch.steer_q, "\n", 1);
        buf_add(&ch.steer_q, t, strlen(t));
    }
}
static void steer_prepend(const char *t) {
    Buf b = {0};
    buf_add(&b, t, strlen(t));
    if (ch.steer_q.n) { buf_add(&b, "\n", 1); buf_add(&b, ch.steer_q.p, ch.steer_q.n); }
    free(ch.steer_q.p);
    ch.steer_q = b;
}
static int cx_flush(int start) {
    if (intr_seen || !ch.steer_q.n) return 0;
    char *q = ch.steer_q.p;
    ch.steer_q = (Buf){0};
    (start ? cx_send : cx_steer)(q);
    free(q);
    return 1;
}
static void cx_cancel(void) {
    if (ch.turn) rpc_send("turn/interrupt", json_pack("{s:s,s:s}", "threadId", ch.thread, "turnId", ch.turn));
}
static int cx_line(json_t *j) {
    const char *m = json_string_value(json_object_get(j, "method")), *t, *s;
    json_t *id = json_object_get(j, "id"), *it;
    if (id && m) { reverse(j); return 0; }
    if (id) {
        long rid = json_is_integer(id) ? (long)json_integer_value(id) : 0;
        if (ch.steer_req && rid == ch.steer_req) {
            ch.steer_req = 0;
            char *txt = ch.steer_txt;
            ch.steer_txt = NULL;
            int err = json_object_get(j, "error") != NULL;
            if (err && txt && !intr_seen) steer_prepend(txt);
            free(txt);
            if (ch.turn_done) return cx_flush(1) ? 0 : 1;
            if (!err) cx_flush(0);
            return 0;
        }
        if (rid != ch.turn_req) { rpc_error(j); return 0; }
        if (rpc_error(j)) return 2;
        free(ch.turn);
        ch.turn = sdup(jps(j, "result.turn.id"));
        if (intr_seen) cx_cancel();
        else cx_flush(0);
    } else if (eq(m, "item/reasoning/summaryTextDelta") || eq(m, "item/reasoning/textDelta")) {
        say_think(jps(j, "params.delta"));
    } else if (eq(m, "item/reasoning/summaryPartAdded")) {
        if (ui_st == UI_THINK && !ui_nl) { fputc('\n', stderr); fflush(stderr); ui_nl = 1; }
    } else if (eq(m, "item/completed")) {
        it = jp(j, "params.item");
        t = jps(it, "type");
        if (eq(t, "agentMessage")) add_block(jps(it, "text"));
        else if (eq(t, "commandExecution")) { show_tool("Bash", jps(it, "command")); log_tool("Bash", jps(it, "command"), jps(it, "aggregatedOutput"), 1); }
        else if (eq(t, "webSearch")) { show_tool("WebSearch", jps(it, "query")); log_tool("WebSearch", jps(it, "query"), "", 1); }
        else if (eq(t, "fileChange")) {
            char *in = json_dumps(json_object_get(it, "changes"), JSON_COMPACT);
            show_tool("apply_patch", in);
            log_tool("apply_patch", in, jps(it, "status"), 1);
            free(in);
        }
    } else if (eq(m, "thread/tokenUsage/updated")) {
        ctx = jint(j, "params.tokenUsage.last.inputTokens");
        win_in = jint(j, "params.tokenUsage.total.inputTokens");
        win_cached = jint(j, "params.tokenUsage.total.cachedInputTokens");
        win_out = jint(j, "params.tokenUsage.total.outputTokens");
        if (jint(j, "params.tokenUsage.modelContextWindow")) win = jint(j, "params.tokenUsage.modelContextWindow");
    } else if (eq(m, "turn/completed")) {
        if (eq(jps(j, "params.turn.status"), "failed") && !mid_ho) {
            s = jps(j, "params.turn.error.message");
            note("codex turn failed: %s", s ? s : "?");
            return 2;
        }
        if (ch.steer_req && !mid_ho) { ch.turn_done = 1; return 0; }
        return !mid_ho && cx_flush(1) ? 0 : 1;
    } else if (eq(m, "error") && (s = jps(j, "params.error.message")))
        note("codex: %s", s);
    return 0;
}

/* acp: generic Agent Client Protocol (JSON-RPC 2.0) backend; agy & vibe are presets. */
static const char *acp_norm_name(const char *name) {
    if (!name || !*name) return NULL;
    return eq(name, "run_command") ? "Bash" : eq(name, "search_web") ? "WebSearch" : name;
}
static char *acp_tool_out(json_t *u) {
    json_t *ro = json_object_get(u, "rawOutput"), *c;
    const char *s = jps(ro, "output");
    if (!s) s = json_string_value(ro);
    if (s) return strdup(s);
    if (ro && !json_is_null(ro)) return json_dumps(ro, JSON_COMPACT | JSON_ENCODE_ANY);
    Buf b = {0};
    size_t i;
    json_array_foreach(json_object_get(u, "content"), i, c) {
        if (!(s = jps(c, "content.text"))) s = jps(c, "text");
        if (s && *s) buf_fmt(&b, "%s%s", b.n ? "\n" : "", s);
    }
    return b.p ? b.p : strdup("");
}
static int acp_start(void) {
    const char *cmd = *drv->acp_cmd ? drv->acp_cmd : getenv("MINAR_ACP_CMD");
    if (cmd) while (*cmd == ' ' || *cmd == '\t') cmd++;
    if (!cmd || !*cmd) { note("acp: set MINAR_ACP_CMD"); last_exit = 127; return -1; }
    const char *av[] = {"/bin/sh", "-c", cmd, NULL};
    json_t *r, *o;
    size_t i;
    if (spawn(av, -1)) return -1;
    if (!(r = rpc_wait(rpc_send("initialize", json_pack("{s:i,s:{}}", "protocolVersion", 1, "clientCapabilities")))))
        return -1;
    json_decref(r);
    if (!(r = rpc_wait(rpc_send("session/new", json_pack("{s:s,s:[]}", "cwd", ccwd, "mcpServers"))))) return -1;
    ch.thread = sdup(jps(r, "result.sessionId"));
    const char *mcid = NULL;
    json_array_foreach(jp(r, "result.configOptions"), i, o) {
        const char *oid = jps(o, "id");
        if (oid && (eq(jps(o, "category"), "model") || eq(oid, "model"))) { mcid = oid; break; }
    }
    json_t *mp = model && ch.thread
        ? (mcid ? json_pack("{s:s,s:s,s:s}", "sessionId", ch.thread, "configId", mcid, "value", model)
                : json_pack("{s:s,s:s}", "sessionId", ch.thread, "modelId", model))
        : NULL;
    const char *mm = mcid ? "session/set_config_option" : "session/set_model";
    json_decref(r);
    if (!ch.thread) { json_decref(mp); return -1; }
    if (mp) {
        if (!(r = rpc_wait(rpc_send(mm, mp)))) return -1;
        json_decref(r);
    }
    return 0;
}
static void acp_send(const char *t) {
    ch.steer_req = 0;
    free(ch.steer_txt), ch.steer_txt = NULL;
    ch.turn_req = rpc_send("session/prompt", json_pack("{s:s,s:[{s:s,s:s}]}", "sessionId", ch.thread,
                                                       "prompt", "type", "text", "text", t));
}
static void acp_steer(const char *t) {
    if (!ch.steer_req && !ch.steer_q.n) {
        free(ch.steer_txt);
        ch.steer_txt = strdup(t);
        ch.steer_req = rpc_send("session/prompt", json_pack("{s:s,s:[{s:s,s:s}]}", "sessionId", ch.thread,
                                                            "prompt", "type", "text", "text", t));
    } else {
        if (ch.steer_q.n) buf_add(&ch.steer_q, "\n", 1);
        buf_add(&ch.steer_q, t, strlen(t));
    }
}
static int acp_flush(void) {
    if (intr_seen || mid_ho || !ch.steer_q.n) return 0;
    break_text();
    char *q = ch.steer_q.p;
    ch.steer_q = (Buf){0};
    acp_send(q);
    free(q);
    return 1;
}
static void acp_cancel(void) { rpc_out(0, "session/cancel", json_pack("{s:s}", "sessionId", ch.thread)); }
static int acp_line(json_t *j) {
    const char *m = json_string_value(json_object_get(j, "method")), *k, *st, *sid;
    json_t *id = json_object_get(j, "id"), *u = jp(j, "params.update");
    if (id && m) { reverse(j); return 0; }
    if (id) {
        long rid = json_is_integer(id) ? (long)json_integer_value(id) : 0;
        if (rid != ch.turn_req && (!ch.steer_req || rid != ch.steer_req)) { rpc_error(j); return 0; }
        if ((u = jp(j, "result.usage"))) {
            win_in += jint(u, "inputTokens") + jint(u, "cachedReadTokens") + jint(u, "cachedWriteTokens");
            win_cached += jint(u, "cachedReadTokens");
            win_out += jint(u, "outputTokens");
        }
        if (ch.steer_req && rid == ch.steer_req) {
            ch.steer_req = 0;
            char *txt = ch.steer_txt;
            ch.steer_txt = NULL;
            int err = json_object_get(j, "error") != NULL;
            if (err && txt && !intr_seen) steer_prepend(txt);
            free(txt);
            return 0;
        }
        int err = rpc_error(j);
        if (ch.steer_req && !intr_seen && !mid_ho) {
            ch.turn_req = ch.steer_req, ch.steer_req = 0;
            free(ch.steer_txt), ch.steer_txt = NULL;
            return 0;
        }
        if (!err && acp_flush()) return 0;
        return err ? 2 : 1;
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
    } else if (eq(k, "tool_call") || eq(k, "tool_call_update")) {
        const char *tid = jps(u, "toolCallId");
        const char *en = acp_norm_name(jps(u, "name"));
        if (!en) en = acp_norm_name(jps(u, "title"));
        json_t *ri = json_object_get(u, "rawInput");
        int has_ri = ri && !json_is_null(ri) && (!json_is_object(ri) || json_object_size(ri) > 0);
        int fin = eq(st, "completed") || eq(st, "failed");
        int s = slot_find(tid);
        if (eq(k, "tool_call")) {
            const char *nm = en ? en : acp_norm_name(jps(u, "kind"));
            if (!nm) nm = "tool";
            char *in = has_ri ? tool_in(ri) : strdup("");
            show_tool(nm, in);
            if (fin) {
                char *out = acp_tool_out(u);
                log_tool(nm, in, out, 1);
                free(out), free(in);
                if (s >= 0) slot_free(s);
            } else {
                slot_put(tid, nm, in);
            }
        } else if (fin) {
            const char *nm = en ? en : (s >= 0 ? slot[s].name : acp_norm_name(jps(u, "kind")));
            if (!nm) nm = "tool";
            char *in = has_ri ? tool_in(ri) : strdup(s >= 0 ? slot[s].in : "");
            char *out = acp_tool_out(u);
            if (s < 0) show_tool(nm, in);
            log_tool(nm, in, out, 1);
            free(out), free(in);
            if (s >= 0) slot_free(s);
        } else if (s >= 0) {
            if (en) { free(slot[s].name); slot[s].name = strdup(en); }
            if (has_ri) { free(slot[s].in); slot[s].in = tool_in(ri); }
        }
    }
    return 0;
}

/* openai: native OpenAI-compatible Chat Completions with reasoning + Bash tool via curl SSE. */
static void oa_steer(const char *t) {
    if (ch.steer_q.n) buf_add(&ch.steer_q, "\n", 1);
    buf_add(&ch.steer_q, t, strlen(t));
}
static void oa_cancel(void) { if (ch.pid) kill(-ch.pid, SIGTERM); }

static char *oa_exec_bash(const char *cmd) {
    static int bg_seq;
    show_tool("Bash", cmd);
    while (waitpid(-1, NULL, WNOHANG) > 0) ;
    char lpath[128];
    snprintf(lpath, sizeof lpath, "/tmp/minar-bg-%ld-%d.log", (long)getpid(), ++bg_seq);
    int lfd = open(lpath, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (lfd < 0) return strdup("minar: cannot open command log");
    const char *sh = !access("/bin/bash", X_OK) ? "/bin/bash" : "/bin/sh";
    const char *av[] = {sh, "-c", cmd, NULL};
    if (spawn(av, lfd)) { close(lfd); unlink(lpath); return strdup("minar: failed to exec bash"); }
    close(ch.in), ch.in = -1;
    const char *te = getenv("MINAR_BASH_TIMEOUT");
    char *ep = NULL;
    long tv = te && *te ? strtol(te, &ep, 10) : BASH_TIMEOUT;
    int to = (!ep || !*ep) && tv >= 1 && tv <= 86400 ? (int)tv : BASH_TIMEOUT;
    struct timespec dl = mono_after(to);
    int bg = 0;
    char tmp[4096];
    for (;;) {
        int m = pselect_intr(1, want_stdin(), &dl);
        if (m < 0) break;
        if (m == 0) { bg = 2; break; }
        if (m & 1) {
            ssize_t k = read(ch.rd.fd, tmp, sizeof tmp);
            if (k == 0 || (k < 0 && errno != EINTR)) break;
        }
        if (m & 4) host_accept();
        if (m & 2) { poll_steer(); if (ch.steer_q.n) { bg = 1; break; } }
    }
    Buf out = {0};
    pid_t bpid = ch.pid;
    if (bg) {
        close(ch.rd.fd), ch.rd.fd = -1;
        ch.pid = 0, ch_pgid = 0;
        note("backgrounded pid %d (%s%s)", (int)bpid, bg == 2 ? "timeout, " : "", lpath);
        if (bg == 1) buf_fmt(&out, "[moved to background on user steer; pid %d, log: %s (stop: kill -- -%d)]\n", (int)bpid, lpath, (int)bpid);
        else buf_fmt(&out, "[moved to background after %ds timeout; pid %d, log: %s (stop: kill -- -%d)]\n", to, (int)bpid, lpath, (int)bpid);
    }
    int ex = bg ? 0 : reap_sub();
    off_t sz = lseek(lfd, 0, SEEK_END), pos = 0;
    int jumped = 0;
    lseek(lfd, 0, SEEK_SET);
    for (ssize_t k; (k = read(lfd, tmp, sizeof tmp)) > 0; ) {
        for (ssize_t i = 0; i < k; i++) if (!tmp[i]) tmp[i] = ' ';
        buf_add(&out, tmp, (size_t)k);
        if (!jumped && (pos += k) >= OUT_MAX && sz > 2 * OUT_MAX) { jumped = 1; lseek(lfd, -OUT_MAX, SEEK_END); }
    }
    close(lfd);
    if (!bg) unlink(lpath);
    if (!bg && ex != 0 && !intr_seen) buf_fmt(&out, "%s[exit %d]", out.n && out.p[out.n - 1] != '\n' ? "\n" : "", ex);
    const char *raw = out.p ? out.p : "";
    log_tool("Bash", cmd, raw, 1);
    char *cl = clip(raw), *res = utf8_clean(cl);
    free(cl), free(out.p);
    return res;
}

typedef struct { Buf id, name, args; } OaTC;

static int oa_turn(const char *full) {
    if (!model || !*model) { note("openai: set --model"); last_exit = 127; return 2; }
    const char *base = getenv("OPENAI_BASE_URL");
    if (!base || !*base) base = "https://api.openai.com/v1";
    size_t bl = strlen(base);
    while (bl > 1 && base[bl - 1] == '/') bl--;
    Buf url = {0}, hdr_auth = {0};
    buf_fmt(&url, "%.*s/chat/completions", (int)bl, base);
    const char *key = getenv("OPENAI_API_KEY"), *eff = getenv("OPENAI_REASONING_EFFORT");
    if (key && *key) buf_fmt(&hdr_auth, "Authorization: Bearer %s", key);

    if (full) json_array_append_new(oa_msgs, json_pack("{s:s,s:s}", "role", "user", "content", full));
    int rc = 1;
    for (;;) {
        if (ch.steer_q.n) {
            json_array_append_new(oa_msgs, json_pack("{s:s,s:s}", "role", "user", "content", ch.steer_q.p));
            ch.steer_q.n = 0;
        }
        json_t *req = json_pack("{s:s,s:O,s:b,s:{s:b},s:[{s:s,s:{s:s,s:s,s:{s:s,s:{s:{s:s}},s:[s]}}}]}",
                                "model", model, "messages", oa_msgs, "stream", 1,
                                "stream_options", "include_usage", 1,
                                "tools", "type", "function", "function",
                                "name", "Bash", "description", "Run a shell command in the working directory and return stdout+stderr.",
                                "parameters", "type", "object",
                                "properties", "command", "type", "string", "required", "command");
        if (eff && *eff) json_object_set_new(req, "reasoning_effort", json_string(eff));
        char *body = json_dumps(req, JSON_COMPACT);
        json_decref(req);
        if (!body) { rc = 2; break; }

        const char *av[20];
        int na = 0;
        av[na++] = "curl"; av[na++] = "-sS"; av[na++] = "-N";
        av[na++] = "--speed-limit"; av[na++] = "1"; av[na++] = "--speed-time"; av[na++] = "600";
        av[na++] = "-w"; av[na++] = "\n__MINAR_HTTP__%{http_code}\n";
        av[na++] = url.p;
        av[na++] = "-H"; av[na++] = "Content-Type: application/json";
        if (hdr_auth.n) { av[na++] = "-H"; av[na++] = hdr_auth.p; }
        av[na++] = "--data-binary"; av[na++] = "@-";
        av[na] = NULL;
        if (spawn(av, -1)) { free(body); last_exit = 127; rc = 2; break; }
        write_all(ch.in, body, strlen(body));
        free(body);
        close(ch.in), ch.in = -1;
        ui_mode(UI_WAIT);

        Buf cb = {0}, rcb = {0}, errb = {0}, rdt = {0};
        const char *rkey = "reasoning_content";
        json_t *rd_arr = json_array();
        OaTC tcs[64] = {0};
        int ntc = 0, http_code = 0;
        char *sse_err = NULL;

        for (;;) {
            char *l;
            while (rd_pop(&ch.rd, &l)) {
                if (!strncmp(l, "__MINAR_HTTP__", 14)) { http_code = atoi(l + 14); continue; }
                if (!strncmp(l, "data:", 5)) {
                    const char *d = l + 5 + (l[5] == ' ');
                    if (eq(d, "[DONE]")) continue;
                    json_t *j = parse_line((char *)d);
                    if (!j) continue;
                    json_t *er = json_object_get(j, "error");
                    if (er && !sse_err) {
                        const char *em = jps(er, "message");
                        sse_err = em ? strdup(em) : json_dumps(er, JSON_COMPACT | JSON_ENCODE_ANY);
                    }
                    json_t *u = json_object_get(j, "usage");
                    if (json_is_object(u)) {
                        long long pt = jint(u, "prompt_tokens"), ct = jint(u, "completion_tokens");
                        long long cc = jint(u, "prompt_tokens_details.cached_tokens");
                        if (pt > 0) { ctx = pt; win_in += pt; win_cached += cc; win_out += ct; }
                    }
                    json_t *dl = jp(json_array_get(json_object_get(j, "choices"), 0), "delta");
                    if (dl) {
                        const char *rt = jps(dl, "reasoning_content");
                        if (!rt && (rt = jps(dl, "reasoning"))) rkey = "reasoning";
                        if (rt && *rt) { say_think(rt); buf_add(&rcb, rt, strlen(rt)); }
                        json_t *rd = json_object_get(dl, "reasoning_details"), *re;
                        size_t ri;
                        if (json_is_array(rd)) json_array_foreach(rd, ri, re) {
                            size_t sz = json_array_size(rd_arr);
                            json_t *last = sz ? json_array_get(rd_arr, sz - 1) : NULL;
                            if (last && eq(jps(last, "type"), "reasoning.text") && eq(jps(re, "type"), "reasoning.text") &&
                                json_integer_value(json_object_get(last, "index")) == json_integer_value(json_object_get(re, "index"))) {
                                const char *k, *rs = jps(re, "text");
                                json_t *v;
                                if (rs) buf_add(&rdt, rs, strlen(rs));
                                json_object_foreach(re, k, v) if (!json_is_null(v) && !eq(k, "text")) json_object_set(last, k, v);
                            } else {
                                if (last && rdt.n) json_object_set_new(last, "text", json_string(rdt.p));
                                rdt.n = 0;
                                const char *rs = jps(re, "text");
                                if (rs) buf_add(&rdt, rs, strlen(rs));
                                json_array_append(rd_arr, re);
                            }
                        }
                        const char *ct = jps(dl, "content");
                        if (ct && *ct) { buf_add(&cb, ct, strlen(ct)); buf_add(&text, ct, strlen(ct)); }
                        json_t *tca = json_object_get(dl, "tool_calls"), *tc;
                        size_t ti;
                        if (json_is_array(tca)) json_array_foreach(tca, ti, tc) {
                            json_t *ij = json_object_get(tc, "index");
                            int idx = ij ? (int)json_integer_value(ij) : (int)ti;
                            if (idx < 0 || idx >= 64) continue;
                            if (idx + 1 > ntc) ntc = idx + 1;
                            const char *s;
                            if ((s = jps(tc, "id")) && *s) { tcs[idx].id.n = 0; buf_add(&tcs[idx].id, s, strlen(s)); }
                            if ((s = jps(tc, "function.name")) && *s) { tcs[idx].name.n = 0; buf_add(&tcs[idx].name, s, strlen(s)); }
                            if ((s = jps(tc, "function.arguments")) && *s) buf_add(&tcs[idx].args, s, strlen(s));
                        }
                    }
                    json_decref(j);
                } else if (*l && errb.n < 4096) {
                    if (errb.n) buf_add(&errb, " ", 1);
                    buf_add(&errb, l, strlen(l));
                }
            }
            int m = pselect_intr(1, want_stdin(), NULL);
            if (m < 0) break;
            if ((m & 1) && rd_feed(&ch.rd) <= 0) break;
            if (m & 4) host_accept();
            if (m & 2) poll_steer();
        }
        int ex = reap_sub();
        ui_mode(UI_IDLE);

        int failed = !intr_seen && !intr && (ex != 0 || http_code < 200 || http_code >= 300 || sse_err), has_tc = 0;
        if (failed) {
            if (ex == 127) { last_exit = 127; note("openai: curl not found"); }
            else {
                json_t *ej = errb.n ? json_loads(errb.p, 0, NULL) : NULL;
                const char *em = ej ? jps(ej, "error.message") : NULL;
                note("openai error (HTTP %d): %s", http_code, em ? em : sse_err ? sse_err : errb.n ? errb.p : "request failed");
                json_decref(ej);
            }
            rc = http_code == 429 || http_code >= 500 || (ex && ex != 127) ? 3 : 2;   /* 3: transient, resend same window */
        } else if (!intr_seen && !intr) {
            json_t *am = json_pack("{s:s}", "role", "assistant");
            if (rcb.n) json_object_set_new(am, rkey, json_string(rcb.p));
            if (json_array_size(rd_arr)) {
                if (rdt.n) json_object_set_new(json_array_get(rd_arr, json_array_size(rd_arr) - 1), "text", json_string(rdt.p));
                json_object_set(am, "reasoning_details", rd_arr);
            }
            if (ntc) {
                json_t *ta = json_array();
                for (int i = 0; i < ntc; i++)
                    if (tcs[i].id.n || tcs[i].name.n)
                        json_array_append_new(ta, json_pack("{s:s,s:s,s:{s:s,s:s}}",
                            "id", tcs[i].id.n ? tcs[i].id.p : "call", "type", "function",
                            "function", "name", tcs[i].name.n ? tcs[i].name.p : "Bash",
                            "arguments", tcs[i].args.n ? tcs[i].args.p : "{}"));
                if ((has_tc = json_array_size(ta) > 0)) json_object_set_new(am, "tool_calls", ta);
                else json_decref(ta);
            }
            json_object_set_new(am, "content", cb.n ? json_string(cb.p) : has_tc ? json_null() : json_string(""));
            json_array_append_new(oa_msgs, am);
        }
        free(cb.p), free(rcb.p), free(errb.p), free(rdt.p), free(sse_err), json_decref(rd_arr);

        if (failed || intr_seen || intr) {
            for (int i = 0; i < ntc; i++) free(tcs[i].id.p), free(tcs[i].name.p), free(tcs[i].args.p);
            break;
        }
        for (int i = 0; i < ntc; i++) {
            if (!tcs[i].id.n && !tcs[i].name.n) continue;
            const char *tname = tcs[i].name.n ? tcs[i].name.p : "";
            char *out;
            if (ch.steer_q.n || intr_seen || intr) out = strdup("[skipped: user sent a new message or interrupted]");
            else if (eq(tname, "Bash")) {
                json_t *aj = tcs[i].args.n ? json_loads(tcs[i].args.p, 0, NULL) : NULL;
                const char *cmd = aj ? jps(aj, "command") : NULL;
                out = cmd ? oa_exec_bash(cmd) : strdup("error: missing command argument");
                json_decref(aj);
            } else out = strdup("error: only Bash tool is available");
            json_array_append_new(oa_msgs, json_pack("{s:s,s:s,s:s}", "role", "tool",
                                                     "tool_call_id", tcs[i].id.n ? tcs[i].id.p : "call", "content", out));
            free(out);
        }
        for (int i = 0; i < ntc; i++) free(tcs[i].id.p), free(tcs[i].name.p), free(tcs[i].args.p);
        if (intr_seen || intr) break;
        if (ch.steer_q.n) continue;
        if (!has_tc) break;
        long long mlim = limit();
        if (turn_ev != EV_DONE && turn_tools > 0 && ctx >= mlim) {
            mid_ho = 1;
            note("ctx %lld >= %lld mid-turn; rotating window", ctx, mlim);
            break;
        }
    }
    free(url.p), free(hdr_auth.p);
    return rc;
}

static const Driver drivers[6] = {
    {"claude", NULL, cl_start, cl_send, cl_steer, cl_line, cl_cancel},
    {"codex",  NULL, cx_start, cx_send, cx_steer, cx_line, cx_cancel},
    {"acp",    "",   acp_start, acp_send, acp_steer, acp_line, acp_cancel},
    {"agy",    "exec agy acp --dangerously-skip-permissions --disable-telemetry", acp_start, acp_send, acp_steer, acp_line, acp_cancel},
    {"vibe",   "exec vibe-acp", acp_start, acp_send, acp_steer, acp_line, acp_cancel},
    {"openai", NULL, NULL, NULL, oa_steer, NULL, oa_cancel},
};

/* ---------- 5. turns, REPL, main ---------- */

static const Driver *find_driver(const char *n) {
    for (size_t i = 0; i < NDRIVERS; i++) if (eq(n, drivers[i].name)) return &drivers[i];
    return NULL;
}

static char *nudge_body(const char *prompt, const char *cmsg) {
    if (!need_opening || steered) return strdup(prompt);
    Buf b = {0};
    buf_fmt(&b, "%s\nOriginal request:\n%s", prompt, cmsg);
    return b.p;
}

static char *cont_body(const char *head, const char *cmsg) {
    Buf b = {0};
    buf_fmt(&b, "%s%s%s", head, steered ? "." : ":\n", steered ? "" : cmsg);
    return b.p;
}

static int turn(const char *msg) {
    char *cmsg = utf8_clean(msg), *next = NULL;
    int rc = 1, r = 2, logged = 0, backoff = 0, nudges = 0, total_nudges = 0, resend = 0;
    steered = turn_posted = 0;
    turn_busy = 1;
    free(turn_detail), turn_detail = NULL;
    for (int attempt = 0;; attempt++) {
        json_t *j;
        r = 0;
        if (attempt == 0) intr = 0;
        if (!(mid_ho && turn_ev == EV_NEED_HUMAN)) { turn_ev = EV_NONE; free(turn_detail); turn_detail = NULL; }
        intr_seen = mid_ho = last_exit = turn_tools = 0;
        if (!rpc_mode) steer_eof = 0;
        want_handoff = 0;
        int fresh = 0;
        if (drv == OPENAI) {
            if (!oa_msgs) { ctx = 0; oa_msgs = json_array(); fresh = 1; }
        } else if (!ch.pid) {
            ctx = 0;
            if (drv->start()) {
                note("failed to start %s", drv->name);
                close_child();
                r = 2;
                goto retry_check;
            }
            fresh = 1;
        }
        if (fresh) logj(json_pack("{s:s,s:I,s:s,s:s?,s:s}", "t", "meta", "ts", now(), "driver", drv->name, "model", model, "cwd", ccwd));
        char *full = NULL;
        if (!resend) {
            char *body = next;
            next = NULL;
            if (!body) {
                body = strdup(cmsg);
                if (!logged) { logj(json_pack("{s:s,s:I,s:s}", "t", "user", "ts", now(), "text", cmsg)); logged = 1; user_turns++; }
            }
            full = (drv != OPENAI && need_opening) ? opening(body) : strdup(body);
            if (drv == OPENAI && need_opening) {
                char *hdr = opening(NULL);
                json_array_append_new(oa_msgs, json_pack("{s:s,s:s}", "role", "system", "content", hdr));
                free(hdr);
            }
            free(body);
        }
        text.n = 0;
        if (!resend) ch.steer_q.n = 0;
        if (can_steer && !rpc_mode) steer_rd.len = steer_rd.off = steer_rd.scan = 0;
        need_opening = 0;
        host_drain();
        in_turn = 1;
        if (drv == OPENAI) {
            r = oa_turn(full);
            free(full);
            if ((resend = r == 3)) r = 2;
        } else {
            drv->send(full);
            free(full);
            ui_mode(UI_WAIT);
            while (!r && (j = read_msg())) {
                int t0 = turn_tools;
                r = drv->line(j);
                json_decref(j);
                long long mlim = limit();
                if (!r && !mid_ho && !intr_seen && turn_ev != EV_DONE && turn_tools > t0 && ctx >= mlim) {
                    mid_ho = 1;
                    note("ctx %lld >= %lld mid-turn; rotating window", ctx, mlim);
                    drv->cancel();
                }
            }
            ui_mode(UI_IDLE);
        }
        in_turn = 0;
        slot_flush();
        if (!r) { note("%s exited", drv->name); close_child(); r = 2; }
        if (r == 1 || text.n)
            logj(json_pack("{s:s,s:I,s:s,s:I}", "t", "assistant", "ts", now(), "text", text.n ? text.p : "", "ctx", (json_int_t)ctx));
        if (mid_ho && !intr_seen && !intr) {
            close_child();
            if (turn_ev == EV_DONE) { rc = 0; break; }
            backoff = nudges = 0;
            next = cont_body("[minar] Context window reached limit mid-turn; rotated to a fresh window. "
                             "Read the transcript tail (and earlier user requests/decisions to avoid drift) "
                             "and continue without repeating done work", cmsg);
            continue;
        }
        if (r == 1) {
            backoff = 0;
            if ((ch.pid || oa_msgs) && (want_handoff || ctx >= limit())) {
                if (ctx >= limit()) note("ctx %lld >= %lld: next message opens a new window", ctx, limit());
                close_child();
            }
            if (intr_seen || intr) { rc = 130; break; }
            if (turn_ev == EV_DONE || turn_ev == EV_NEED_HUMAN) { rc = 0; break; }
            if (turn_tools > 0) nudges = 0;
            if (++nudges > 2 || ++total_nudges > 10) { rc = 3; break; }
            Buf nb = {0};
            buf_fmt(&nb, "[minar] No turn-end host call received.%s Finish via `%s call done` "
                         "(stdin: what was finished & evidence, or the answer given) or `%s call need_human` (stdin: what the user must decide).",
                    turn_posted ? "" : " Only `minar call post` reaches the user; your ordinary output reaches nobody.",
                    self_bin, self_bin);
            next = nudge_body(nb.p, cmsg);
            free(nb.p);
            note("no host call (done/need_human); nudging (%d/2)", nudges);
            continue;
        }
        if (resend && !turn_tools && backoff >= 8) resend = 0;
        if (!resend) close_child();
retry_check:
        free(next), next = NULL;
        if (intr_seen || intr) { rc = 130; break; }
        if (last_exit == 127) { rc = 1; break; }
        if (logged && !resend)
            next = cont_body("[minar] Previous attempt failed. Read the transcript tail and finish without repeating done work", cmsg);
        if (turn_tools > 0) backoff = 0;             /* completed tool call resets retry count & backoff */
        int base = backoff < 11 ? (1 << backoff) : 1800;
        int delay = base >= 4
            ? base - (int)(((unsigned)now() * 2654435761u ^ (unsigned)getpid() ^ (unsigned)attempt) % (unsigned)(base / 4 + 1))
            : base;
        backoff++;
        note(rpc_mode ? "retrying in %ds (attempt %d, %s)" : "retrying in %ds (attempt %d, %s; Ctrl-C to stop)",
             delay, backoff, resend ? "same window" : "handoff");
        struct timespec dl = mono_after(delay);
        int cancelled = 0;
        for (;;) {
            int m = pselect_intr(0, want_stdin(), &dl);
            if (m < 0) { cancelled = 1; break; }
            if (m == 0) break;
            if (m & 2) { poll_steer(); if (intr_seen || intr) { cancelled = 1; break; } }
        }
        if (cancelled) { note("retry cancelled"); rc = 130; break; }
    }
    turn_busy = 0;
    free(next), free(cmsg);
    return rc;
}

static void status(void) {
    ui_mode(UI_IDLE);
    fprintf(stderr, "session %s\n", sess_id);
    if (sess_title) fprintf(stderr, "title %s\n", sess_title);
    fprintf(stderr, "cwd %s\ntranscript %s\ndriver %s model %s pid %d\n",
            ccwd, sess_path, drv->name, model ? model : "(default)", (int)ch.pid);
    long long w = cur_win();
    if (handoff_at < 1.0 && !w)
        fprintf(stderr, "ctx %lld handoff at %.0f%% window (pending)\n", ctx, handoff_at * 100.0);
    else
        fprintf(stderr, "ctx %lld handoff at %lld window %lld\n", ctx, limit(), w);
    fprintf(stderr, "tokens input %lld cached %lld output %lld\n",
            base_in + win_in, base_cached + win_cached, base_out + win_out);
    fflush(stderr);
}

static void usage(void) {
    fputs("usage: minar [--driver " DRIVERS_HELP "] [--model M] [--handoff-at 0.75|TOKENS] [--resume [ID]] [--rpc]\n"
          "       minar call <tool> (body on stdin)\n"
          "       minar --source | --version\n"
          "REPL: /handoff [prompt]  /switch <driver> [model]  /title [text]  /status  /quit\n", stderr);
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
        long long cw = cur_win();
        fmt_tok(w, sizeof w, cw ? cw : WIN_FALLBACK);
        snprintf(st, sizeof st, " %s/%s", c, w);
    }
#ifdef __OpenBSD__
    /* OpenBSD libedit calls EL_PROMPT instead of EL_PROMPT_ESC, stripping ESC in prompt strings. */
    snprintf(b, sz, "[%s%s] %s ", drv->name, st, MB_CUR_MAX > 1 ? "❯" : ">");
#else
    snprintf(b, sz, "%c" DIM "%c[%s%s]%c\033[0m%c %c\033[1;36m%c%s%c\033[0m%c ",
             RL_PROMPT_START_IGNORE, RL_PROMPT_END_IGNORE, drv->name, st,
             RL_PROMPT_START_IGNORE, RL_PROMPT_END_IGNORE,
             RL_PROMPT_START_IGNORE, RL_PROMPT_END_IGNORE, MB_CUR_MAX > 1 ? "❯" : ">",
             RL_PROMPT_START_IGNORE, RL_PROMPT_END_IGNORE);
#endif
}

static char *read_line(void) {
    char pbuf[160];
    for (;;) {
        intr = intr_seen = 0;
        char *raw = NULL, *l;
        if (isatty(0)) {
            make_prompt(pbuf, sizeof pbuf);
            if (!(raw = readline(pbuf))) {
                fputc('\n', stderr);
                if (intr) continue;
                return NULL;
            }
            l = raw;
        } else {
            int rr = rd_line(&steer_rd, &l);
            if (rr < 0) { fputc('\n', stderr); continue; }
            if (rr == 0) return NULL;
        }
        l = trim(l);
        if (!*l) { free(raw); continue; }
        if (isatty(0)) add_history(l);
        char *res = strdup(l);
        free(raw);
        return res;
    }
}

static int comp_mode;             /* 1: /commands, 2: drivers */
static char *comp_gen(const char *t, int state) {
    static const char *const cmds[] = {"/handoff", "/switch", "/title", "/status", "/quit"};
    static size_t idx;
    if (!state) idx = 0;
    size_t lim = comp_mode == 2 ? NDRIVERS : 5, n = strlen(t);
    while (idx < lim) {
        const char *s = comp_mode == 2 ? drivers[idx++].name : cmds[idx++];
        if (!strncmp(s, t, n)) return strdup(s);
    }
    return NULL;
}
static char **complete(const char *t, int start, int end) {
    (void)end;
    if (start == 0 && t[0] == '/') comp_mode = 1;
    else if (!strncmp(rl_line_buffer, "/switch ", 8) && start == 8) comp_mode = 2;
    else return NULL;
    rl_attempted_completion_over = 1;
    return rl_completion_matches(t, comp_gen);
}

/* Scan a JSONL transcript.
 * Preview mode (label_out != NULL): fast-skip tool/assistant lines, return cleaned label & latest cwd.
 * Resume mode (label_out == NULL): restore user_turns/title state, optionally replay to stderr. */
static void scan_transcript(const char *path, int show, char **label_out, char **cwd_out) {
    int fd = open(path, O_RDONLY), preview = label_out != NULL;
    if (fd < 0) return;
    Rd rd = {.fd = fd};
    char *l, *title = NULL, *first = NULL, *scwd = NULL;
    int manual = 0, changes = 0, turns = 0, tturn = 0;
    while (rd_line(&rd, &l) > 0) {
        if (!strncmp(l, "{\"t\":\"assistant\"", 16) || ((preview || !show) && !strncmp(l, "{\"t\":\"tool\"", 11))) continue;
        json_t *j = json_loads(l, 0, NULL);
        if (!j) continue;
        const char *t = jps(j, "t");
        if (eq(t, "meta")) {
            const char *c = jps(j, "cwd");
            if (preview && c && *c) { free(scwd); scwd = strdup(c); }
        } else if (eq(t, "user")) {
            turns++;
            const char *s = jps(j, "text");
            if (preview && !first && s && *s) first = clean_title(s);
            if (!preview && show && s && *s) {
                if (ansi) fprintf(stderr, "\n\033[1;36m%s\033[0m %s\n", MB_CUR_MAX > 1 ? "❯" : ">", s);
                else fprintf(stderr, "\n> %s\n", s);
            }
        } else if (!preview && show && eq(t, "tool")) {
            const char *name = jps(j, "name"), *in = jps(j, "in");
            if (name) show_tool(name, in ? in : "");
        } else if (eq(t, "title")) {
            const char *s = jps(j, "title");
            int man = json_is_true(json_object_get(j, "manual"));
            char *ct = s && *s && (man || !manual) ? clean_title(s) : NULL;
            if (ct && *ct) {
                if (!man && title && !eq(title, ct)) changes++;
                free(title); title = ct; tturn = turns;
                if (man) manual = 1;
                if (!preview && show) note("title: %s", title);
            } else free(ct);
        } else if (eq(t, "host")) {
            const char *tool = jps(j, "tool"), *s = jps(j, "arg");
            if (!preview && show && tool) {
                if (eq(tool, "post") && s && *s)
                    fprintf(stderr, "%s%s", s, s[strlen(s) - 1] == '\n' ? "" : "\n");
                else note("%s%s%s", tool, s && *s ? ": " : "", s && *s ? s : "");
            }
        }
        json_decref(j);
    }
    free(rd.b);
    close(fd);
    if (preview) {
        *label_out = title ? title : first;
        if (title) free(first);
        if (cwd_out) *cwd_out = scwd; else free(scwd);
    } else {
        free(first), free(scwd), free(sess_title);
        sess_title = title;
        title_manual = manual, title_changes = changes, title_turn = tturn, user_turns = turns;
        if (show) fflush(stderr);
        set_term_title();
    }
}

typedef struct { char *id, *label, *scwd; time_t mt; } SessEntry;

static int cmp_sess(const void *a, const void *b) {
    const SessEntry *x = a, *y = b;
    if (x->mt != y->mt) return x->mt < y->mt ? 1 : -1;
    return strcmp(y->id, x->id);
}

static int sess_lock(const char *path, int create) {
    int fd = open(path, create ? (O_RDWR | O_CREAT) : O_RDWR, 0644);
    if (fd < 0) {
        fprintf(stderr, "minar: %s %s: %s\n", create ? "cannot open" : "no session", path, strerror(errno));
        return -1;
    }
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    while (flock(fd, LOCK_EX | LOCK_NB) < 0) {
        if (errno == EINTR) continue;
        fprintf(stderr, "minar: session %s is already locked by another process\n", sess_id);
        close(fd);
        return -1;
    }
    lock_fd = fd;
    return 0;
}

static void sess_unlock(void) {
    int fd = lock_fd;
    if (fd < 0) return;
    lock_fd = -1;
    struct stat st;
    if (!fstat(fd, &st) && st.st_size == 0) unlink(sess_path);
    close(fd);
}

static int list_sessions(const char *sdir) {
    DIR *d = opendir(sdir);
    if (!d) return 0;
    SessEntry *es = NULL;
    size_t n = 0, cap = 0;
    for (struct dirent *e; (e = readdir(d)); ) {
        size_t nl = strlen(e->d_name);
        if (nl <= 6 || strcmp(e->d_name + nl - 6, ".jsonl")) continue;
        char *p = cat(sdir, e->d_name);
        struct stat st;
        int ok = !stat(p, &st) && S_ISREG(st.st_mode) && st.st_size > 0;
        free(p);
        if (!ok) continue;
        if (n == cap) { cap = cap ? cap * 2 : 32; es = realloc(es, cap * sizeof *es); }
        es[n].id = strndup(e->d_name, nl - 6);
        es[n].label = es[n].scwd = NULL;
        es[n].mt = st.st_mtime;
        n++;
    }
    closedir(d);
    if (n > 1) qsort(es, n, sizeof *es, cmp_sess);
    for (size_t i = 0; i < n; i++) {
        Buf p = {0};
        buf_fmt(&p, "%s%s.jsonl", sdir, es[i].id);
        scan_transcript(p.p, 0, &es[i].label, &es[i].scwd);
        free(p.p);
        char *cid = utf8_clean(es[i].id);
        char *cl = es[i].label && *es[i].label ? utf8_clean(es[i].label) : NULL;
        char *cc = es[i].scwd && *es[i].scwd ? utf8_clean(es[i].scwd) : NULL;
        json_t *row = json_pack("{s:s,s:s?,s:s?,s:I}", "session", cid, "title", cl, "cwd", cc,
                                "updated_at", (json_int_t)es[i].mt);
        if (row) { json_dumpf(row, stdout, JSON_COMPACT); putchar('\n'); json_decref(row); }
        free(cid), free(cl), free(cc);
        free(es[i].id), free(es[i].label), free(es[i].scwd);
    }
    free(es);
    return 0;
}

static int do_switch(const char *d, const char *m) {
    const Driver *nd = find_driver(d);
    if (!nd) return -1;
    close_child();
    win = 0;
    free(model);
    drv = nd, model = m && *m ? utf8_clean(m) : NULL;
    note("switched to %s%s%s", drv->name, model ? " " : "", model ? model : "");
    return 0;
}

static void do_cancel(void) { intr++; handle_intr(); }

/* ---------- 6. JSON-RPC 2.0 over stdio (--rpc) ---------- */

static void srv_emit(json_t *j) {
    size_t n;
    char *s = json_line(j, &n);
    if (!s) return;
    sock_write(1, s, n);
    free(s);
}
static void srv_ev(json_t *p) {
    srv_emit(json_pack("{s:s,s:s,s:o}", "jsonrpc", "2.0", "method", "event", "params", p));
}
static void srv_res(json_t *id, json_t *res) {
    if (!id) { json_decref(res); return; }
    srv_emit(json_pack("{s:s,s:O,s:o}", "jsonrpc", "2.0", "id", id, "result", res));
}
static void srv_err(json_t *id, int code, const char *msg) {
    if (!id) return;
    srv_emit(json_pack("{s:s,s:O,s:{s:i,s:s}}", "jsonrpc", "2.0", "id", id, "error", "code", code, "message", msg));
}

static void srv_handle(char *l) {
    l = trim(l);
    if (!*l) return;
    fix_escapes(l);
    json_t *req = json_loads(l, JSON_DECODE_ANY, NULL);
    if (!req || !json_is_object(req)) {
        int code = req ? -32600 : -32700;
        const char *msg = req ? "invalid request" : "parse error";
        json_decref(req);
        json_t *nul = json_null();
        srv_err(nul, code, msg);
        json_decref(nul);
        return;
    }
    json_t *id = json_object_get(req, "id"), *params = json_object_get(req, "params");
    const char *m = jps(req, "method");
    int bad_id = id && !json_is_string(id) && !json_is_number(id) && !json_is_null(id);
    if (bad_id || !m || !*m) {
        json_t *eid = (!bad_id && id) ? json_incref(id) : json_null();
        srv_err(eid, -32600, "invalid request");
        json_decref(eid), json_decref(req);
        return;
    }
    if (params && !json_is_null(params) && !json_is_object(params)) {
        srv_err(id, -32602, "params must be an object");
        json_decref(req);
        return;
    }
    if (!json_is_object(params)) params = NULL;
    if (eq(m, "status")) {
        srv_res(id, status_json());
    } else if (eq(m, "turn")) {
        const char *tx = params ? jps(params, "text") : NULL;
        if (turn_busy) srv_err(id, -32001, "turn already in progress");
        else if (!tx || !*tx) srv_err(id, -32602, "turn requires params.text");
        else {
            int rc = turn(tx);
            const char *st = rc == 130 ? "cancelled"
                           : rc == 0 && turn_ev == EV_DONE ? "done"
                           : rc == 0 && turn_ev == EV_NEED_HUMAN ? "need_human"
                           : rc == 3 ? "incomplete" : "error";
            srv_res(id, json_pack("{s:s,s:s?,s:I,s:{s:I,s:I,s:I}}",
                                  "status", st, "detail", turn_detail,
                                  "ctx", (json_int_t)ctx,
                                  "tokens", "input", (json_int_t)(base_in + win_in),
                                  "cached", (json_int_t)(base_cached + win_cached),
                                  "output", (json_int_t)(base_out + win_out)));
        }
    } else if (eq(m, "steer")) {
        const char *tx = params ? jps(params, "text") : NULL;
        if (!turn_busy) srv_err(id, -32002, "no active turn");
        else if (!in_turn) srv_err(id, -32002, "turn is starting or retrying");
        else if (intr_seen) srv_err(id, -32002, "turn is cancelling");
        else if (!tx || !*tx) srv_err(id, -32602, "steer requires params.text");
        else { do_steer(tx); srv_res(id, json_pack("{s:b}", "ok", 1)); }
    } else if (eq(m, "cancel")) {
        if (!turn_busy) srv_err(id, -32002, "no active turn");
        else { do_cancel(); srv_res(id, json_pack("{s:b}", "ok", 1)); }
    } else if (eq(m, "handoff")) {
        if (turn_busy) srv_err(id, -32001, "turn already in progress");
        else { close_child(); srv_res(id, json_pack("{s:b}", "ok", 1)); }
    } else if (eq(m, "switch")) {
        json_t *mv = params ? json_object_get(params, "model") : NULL;
        if (turn_busy) srv_err(id, -32001, "turn already in progress");
        else if (mv && !json_is_string(mv) && !json_is_null(mv)) srv_err(id, -32602, "model must be a string");
        else if (do_switch(params ? jps(params, "driver") : NULL, params ? jps(params, "model") : NULL))
            srv_err(id, -32602, "unknown driver (use " DRIVERS_HELP ")");
        else srv_res(id, json_pack("{s:b,s:s,s:s?}", "ok", 1, "driver", drv->name, "model", model));
    } else if (eq(m, "title")) {
        const char *tx = params ? jps(params, "text") : NULL, *err = NULL;
        if (!tx) srv_err(id, -32602, "title requires params.text");
        else if (do_title(tx, 1, &err) < 0) srv_err(id, -32602, err);
        else srv_res(id, json_pack("{s:b,s:s}", "ok", 1, "title", sess_title));
    } else {
        srv_err(id, -32601, "method not found");
    }
    json_decref(req);
}

static int dispatch(char *l) {
    if (eq(l, "/quit")) return 1;
    if (!strncmp(l, "/handoff", 8) && (!l[8] || l[8] == ' ')) {
        char *rest = l + 8 + strspn(l + 8, " \t");
        close_child();
        if (*rest) turn(rest);
        else note("next message opens a new window");
    } else if (!strncmp(l, "/switch", 7) && (!l[7] || l[7] == ' ')) {
        char *d = strtok(l + 7, " \t"), *m = strtok(NULL, " \t");
        if (do_switch(d, m)) fputs("usage: /switch " DRIVERS_HELP " [model]\n", stderr);
    } else if (!strncmp(l, "/title", 6) && (!l[6] || l[6] == ' ')) {
        char *rest = l + 6 + strspn(l + 6, " \t");
        if (!*rest) note("title: %s", sess_title ? sess_title : "(untitled)");
        else {
            const char *err = NULL;
            if (do_title(rest, 1, &err) < 0) note("%s", err);
        }
    } else if (eq(l, "/status")) status();
    else if (l[0] == '/')
        note("unknown command: %.*s (/handoff, /switch, /title, /status, /quit)", (int)strcspn(l, " \t"), l);
    else turn(l);
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 2 && eq(argv[1], "--version")) { puts("minar " MINAR_VERSION); return 0; }
    if (argc == 2 && eq(argv[1], "--source")) return print_source();
    if (argc >= 2 && eq(argv[1], "call")) return cmd_call(argc - 2, argv + 2);
    setlocale(LC_CTYPE, "");
    ansi = isatty(2);
#ifdef __APPLE__
    char ep[4096];
    uint32_t esz = sizeof ep;
    if (!_NSGetExecutablePath(ep, &esz) && realpath(ep, self_bin)) ;
    else snprintf(self_bin, sizeof self_bin, "%s", argc > 0 && argv[0] ? argv[0] : "minar");
#else
    ssize_t rl = readlink("/proc/self/exe", self_bin, sizeof self_bin - 1);
    if (rl > 0) self_bin[rl] = 0;
    else if (!(argc > 0 && argv[0] && realpath(argv[0], self_bin)))
        snprintf(self_bin, sizeof self_bin, "%s", argc > 0 && argv[0] ? argv[0] : "minar");
#endif
    const char *resume = NULL, *home = getenv("HOME");
    int list_sess = 0;
    drv = &drivers[0];
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (eq(a, "--rpc")) { rpc_mode = 1; continue; }
        if (eq(a, "--resume") && (i + 1 >= argc || argv[i + 1][0] == '-')) { list_sess = 1; continue; }
        const char *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!v) usage();
        i++;
        if (eq(a, "--driver")) { if (!(drv = find_driver(v))) usage(); }
        else if (eq(a, "--model")) { free(model); model = utf8_clean(v); }
        else if (eq(a, "--handoff-at")) { if (!((handoff_at = atof(v)) > 0 && handoff_at < 1e15)) usage(); }
        else if (eq(a, "--resume")) resume = v;
        else usage();
    }
    if (rpc_mode && list_sess) usage();
    if (rpc_mode) ansi = 0;
    if (!home) { fputs("minar: HOME is not set\n", stderr); return 2; }
    if (list_sess) {
        char *sdir = cat(home, "/.minar/sessions/");
        int r = list_sessions(sdir);
        free(sdir);
        return r;
    }
    setenv("DISABLE_AUTO_COMPACT", "1", 0);
    setenv("AGY_CLI_AUTO_COMPACT_OVERRIDE", "1000000", 0);
    if (geteuid() == 0) setenv("IS_SANDBOX", "1", 0);
    if (!getcwd(cwd, sizeof cwd)) memcpy(cwd, ".", 2);
    ccwd = utf8_clean(cwd);

    char *root = cat(home, "/.minar"), *sdir = cat(root, "/sessions/"), id[64];
    hist_path = cat(root, "/history");
    mkdir(root, 0755), mkdir(sdir, 0755);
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
    if (sess_lock(sess_path, !resume)) return 1;
    if (resume) {
        FILE *f = fopen(sess_path, "r+");
        if (f) {
            if (!fseek(f, -1, SEEK_END) && fgetc(f) != '\n') { fseek(f, 0, SEEK_END); fputc('\n', f); }
            fclose(f);
        }
        scan_transcript(sess_path, !rpc_mode, NULL, NULL);
    }

    struct sigaction sa = {0};
    sa.sa_handler = rpc_mode ? on_term : on_sigint;
    sigaction(SIGINT, &sa, NULL);
    sa.sa_handler = on_term;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    host_init();
    if (rpc_mode) {
        can_steer = 1;
        json_t *rdy = status_json();
        json_object_set_new(rdy, "type", json_string("ready"));
        srv_ev(rdy);
        while (!steer_eof && !rpc_peer_gone()) poll_steer();
    } else {
        note("session %s%s%s (%s)", sess_id, sess_title ? " — " : "", sess_title ? sess_title : "", drv->name);
        if (isatty(0)) {
            can_steer = 1;
            rl_readline_name = "minar";
            rl_outstream = stderr;
            rl_attempted_completion_function = complete;
            using_history();
            stifle_history(2000);
            read_history(hist_path);
        }
        for (char *l; (l = read_line()); ) {
            int quit = dispatch(l);
            free(l);
            if (quit) break;
        }
        if (isatty(0)) write_history(hist_path);
    }
    close_child();
    host_close();
    sess_unlock();
    free(steer_rd.b), free(turn_detail);
    return 0;
}
