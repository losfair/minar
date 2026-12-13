/* minar: a minimal agent runtime driving claude / codex / agy as one resident
 * child per context window. C11 + POSIX + jansson + libedit.
 * cc -std=c11 -O2 -Wall -Wextra -o minar minar.c -ljansson -ledit */
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#include <mach-o/dyld.h>
#endif
#define _XOPEN_SOURCE 700
#include <dirent.h>
#include <editline/readline.h>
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

#define OUT_MAX 32768      /* tool.out kept as head 16 KB + tail 16 KB */
#define HOST_MAX 262144    /* max bytes for one host event frame */
#define SLOTS 32           /* claude: pending parallel tool_use */
#define DIGEST_SOFT 8192
#define DIGEST_HARD 16384
#define WIN_FALLBACK 200000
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
static void buf_fmt(Buf *b, const char *fmt, ...) {
    va_list ap;
    for (size_t want = 256;;) {
        buf_grow(b, want);
        va_start(ap, fmt);
        int k = vsnprintf(b->p + b->n, b->cap - b->n, fmt, ap);
        va_end(ap);
        if (k < 0) return;
        size_t n = (size_t)k;
        if (n < b->cap - b->n) { b->n += n; return; }
        want = n;
    }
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
    int (*start)(void);
    void (*send)(const char *);
    void (*steer)(const char *);
    int (*line)(json_t *);        /* 0 continue, 1 turn done, 2 turn failed */
    void (*cancel)(void);
} Driver;
static const Driver drivers[4];
#define AGY (&drivers[2])
#define OPENAI (&drivers[3])

enum { UI_IDLE, UI_WAIT, UI_THINK, UI_TEXT };
enum { EV_NONE, EV_DONE, EV_NEED_HUMAN };

static const Driver *drv;
static char *model;               /* NULL: let the agent pick its default */
static double handoff_at = 0.75;
static int last_exit, turn_tools, turn_posted, host_fd = -1, lock_fd = -1, turn_ev, want_handoff;
static int title_manual, title_changes, title_turn, user_turns;
static char *sess_id, *sess_path, *sess_title, *digest_path, *hist_path, *ccwd, cwd[4096], self_bin[4096], sock_path[108], req_path[128];
static json_t *oa_msgs;
#ifdef MINAR_HAS_SOURCE
static const unsigned char minar_src[] = {
#include "minar_source.inc"
};
#endif
static struct {
    pid_t pid; int in; Rd rd;
    long id, turn_req, steer_req;
    int inflight, turn_done;
    char *thread, *turn, *steer_txt, last_uuid[32];
    Buf steer_q;
} ch;
static long long ctx, win, base_in, base_cached, base_out, win_in, win_cached, win_out;
static int need_opening;          /* 1: fresh session, 2: new context window */
static volatile sig_atomic_t intr, ch_pgid;
static int intr_seen, in_turn, mid_ho, streamed, steered, ansi, can_steer, steer_eof, one_shot;
static int ui_st = UI_IDLE, ui_nl = 1;
static Buf text;
static Rd steer_rd = {.fd = 0};
static struct { char *id, *name, *in; } slot[SLOTS];
static void status(void);
static char *read_line(int stop_on_intr);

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
    if (ui_st == m) return;
    if (ui_st == UI_WAIT && ansi) { fputs("\r\033[K", stderr); fflush(stderr); }
    else if (ui_st == UI_THINK || ui_st == UI_TEXT) {
        if (ansi) fputs("\033[0m", stderr);
        if (!ui_nl) fputc('\n', stderr);
        fflush(stderr);
    }
    ui_st = m, ui_nl = 1;
    if (m == UI_WAIT && ansi) { fputs(MB_CUR_MAX > 1 ? "\033[2m…\033[0m" : "\033[2m...\033[0m", stderr); fflush(stderr); }
    else if (m == UI_THINK && ansi) { fputs("\033[2;3m", stderr); fflush(stderr); }
    else if (m == UI_TEXT && ansi) { fputs("\033[2m", stderr); fflush(stderr); }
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
    fputs(s, stderr);
    fflush(stderr);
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

static void show_tool(const char *name, const char *in) {
    char *ci = utf8_clean(in);
    size_t n = strcspn(ci, "\n");
    if (n > 120) { n = 120; while (n && ((unsigned char)ci[n] & 0xC0) == 0x80) n--; }
    const char *dot = MB_CUR_MAX > 1 ? "·" : "*";
    if (ansi) fprintf(stderr, "\033[2;36m%s\033[0m \033[1;36m%s\033[0m \033[2m%.*s\033[0m\n", dot, name, (int)n, ci);
    else fprintf(stderr, "%s %s: %.*s\n", dot, name, (int)n, ci);
    fflush(stderr);
    free(ci);
}

static void log_tool(const char *name, const char *in, const char *out, int done, int shown) {
    char *co = clip(out ? out : ""), *ci = utf8_clean(in), *o = utf8_clean(co);
    free(co);
    break_text();
    ui_mode(UI_IDLE);
    if (!shown) show_tool(name, ci);
    logj(json_pack("{s:s,s:I,s:s,s:s,s:s}", "t", "tool", "ts", now(), "name", name, "in", ci, "out", o));
    if (done) turn_tools++;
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

/* Context-window header: system message on openai (msg==NULL), prepended on others. */
static char *opening(const char *msg) {
    Buf mem = {0}, o = {0};
    size_t len = 0;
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
            buf_fmt(&mem, "(%s: %zu B%s; condense <=8 KB)\n", digest_path, len,
                    n < len ? ", truncated at 16 KB" : "");
    }
    free(dg);

    Buf src_hint = {0}, t_hint = {0};
#ifdef MINAR_HAS_SOURCE
    buf_fmt(&src_hint, " Source: `%s --source`.", self_bin);
#endif
    if (sess_title) buf_fmt(&t_hint, " (\"%s\")", sess_title);
    buf_fmt(&o, "[minar] %s %s%s. Cwd: %s. Transcript: %s (JSONL: meta|user|tool|assistant|host|title; sessions in ~/.minar/sessions/).%s\n"
            "Tools: %s. Memory: %s (<=8 KB, injected below if non-empty), ~/.minar/projects/<name>.md (<=24 KB); "
            "Skills: ./.agents/skills/*/SKILL.md (overrides ~/.minar/skills/*/SKILL.md) — read via Bash only when relevant; update in place, no progress logs. %s\n"
            "Messaging (via Bash): ordinary text is internal only and NOT delivered to the user. "
            "Use `%s call post <<'EOF'` (or single-quoted arg) to message the user. "
            "End every turn with `%s call done \"<evidence>\"` (verified work, or greeting/answer with nothing left) "
            "or `%s call need_human \"<question>\"` (only when truly blocked on a decision, asked via `post` first; never for greetings/open chat, never invent unasked work). "
            "Other calls: `%s call title \"<short title>\"` (once topic is clear, <=30 chars, user's language), `%s call handoff`, `%s call status`.%s%s",
            need_opening == 1 ? "Session" : "New context window for session", sess_id,
            t_hint.p ? t_hint.p : "", ccwd, sess_path,
            src_hint.p ? src_hint.p : "", drv == OPENAI ? "Bash" : "Bash, WebSearch", digest_path,
            need_opening == 1
                ? "Search transcripts via Bash (tail/rg) if needed."
                : "Read needed context from the transcript tail (and earlier decisions) via Bash before acting.",
            self_bin, self_bin, self_bin, self_bin, self_bin, self_bin,
            mem.p ? "\n" : "", mem.p ? mem.p : "");
    if (msg) buf_fmt(&o, "%s---\n%s", o.n && o.p[o.n - 1] == '\n' ? "" : "\n", msg);
    free(src_hint.p), free(t_hint.p), free(mem.p);
    char *clean = utf8_clean(o.p);
    free(o.p);
    return clean;
}

/* ---------- 3. child process, signals, I/O multiplexer ---------- */

static int spawn(const char **argv, int merge_err) {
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
        if (merge_err) dup2(b[1], 2);
        close(a[0]), close(a[1]), close(b[0]), close(b[1]);
        signal(SIGPIPE, SIG_DFL);
        execvp(argv[0], (char *const *)argv);
        fprintf(stderr, "minar: exec %s: %s\n", argv[0], strerror(errno));
        _exit(127);
    }
    close(a[0]), close(b[1]);
    if (p < 0) { close(a[1]); close(b[0]); return -1; }
    ch.pid = p, ch_pgid = (sig_atomic_t)p, ch.in = a[1], ch.rd.fd = b[0];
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
        if (slot[k].id) { log_tool(slot[k].name, slot[k].in, "", 0, 1); slot_free(k); }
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
    int st = 0;
    if (!need_opening) need_opening = 2;
    if (oa_msgs) { json_decref(oa_msgs); oa_msgs = NULL; }
    base_in += win_in, base_cached += win_cached, base_out += win_out;
    win_in = win_cached = win_out = 0;
    if (!ch.pid) return;
    if (ch.in >= 0) close(ch.in);
    if (ch.rd.fd >= 0) close(ch.rd.fd);
    if (!wait_exit(ch.pid, &st)) {
        kill(ch.pid, SIGTERM);
        if (!wait_exit(ch.pid, &st)) {
            kill(ch.pid, SIGKILL);
            while (waitpid(ch.pid, &st, 0) < 0 && errno == EINTR) ;
        }
    }
    ch_pgid = 0;
    last_exit = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
    free(ch.thread), free(ch.turn), free(ch.steer_txt), free(ch.steer_q.p);
    ch.pid = 0, ch.thread = ch.turn = ch.steer_txt = NULL, ch.steer_q = (Buf){0};
    ch.inflight = ch.turn_done = 0, ch.steer_req = 0;
    slot_flush();
}

static void on_sigint(int s) { (void)s; intr++; }
static void on_term(int s) {
    pid_t p = (pid_t)ch_pgid;
    if (p > 0) { if (kill(-p, SIGTERM) < 0) kill(p, SIGTERM); }
    if (sock_path[0]) unlink(sock_path);
    if (req_path[0]) unlink(req_path);
    signal(s, SIG_DFL);
    raise(s);
}

/* 1st Ctrl-C in turn: protocol cancel; 2nd: SIGTERM group; 3rd+: SIGKILL group. */
static void handle_intr(void) {
    if (!intr) return;
    intr = 0;
    if (++intr_seen == 1 && in_turn) {
        note("interrupting (Ctrl-C again sends SIGTERM)");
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
            if (timeout_sec >= 0) { intr = 0; intr_seen++; return -1; }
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
        if (in_turn && host_fd >= 0) { FD_SET(host_fd, &rfds); if (host_fd + 1 > nfds) nfds = host_fd + 1; }
        if (want_stdin) { FD_SET(0, &rfds); if (!nfds) nfds = 1; }
        int pr = pselect(nfds, nfds ? &rfds : NULL, NULL, NULL, tp, &old);
        if (pr < 0) {
            if (errno == EINTR) continue;
            sigprocmask(SIG_SETMASK, &old, NULL);
            return -1;
        }
        int mask = (want_child && FD_ISSET(ch.rd.fd, &rfds) ? 1 : 0)
                 | (want_stdin && FD_ISSET(0, &rfds) ? 2 : 0)
                 | (in_turn && host_fd >= 0 && FD_ISSET(host_fd, &rfds) ? 4 : 0);
        sigprocmask(SIG_SETMASK, &old, NULL);
        return mask;
    }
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
    char *cl = utf8_clean(l);
    add_history(cl);
    logj(json_pack("{s:s,s:I,s:s}", "t", "user", "ts", now(), "text", cl));
    user_turns++;
    note("steered: %s", cl);
    steered = 1;
    turn_posted = 0;
    if (turn_ev == EV_NEED_HUMAN || turn_ev == EV_DONE) turn_ev = EV_NONE;
    if (!mid_ho) drv->steer(cl);
    free(cl);
}

static void poll_steer(void) {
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

static int sock_send(int fd, json_t *j) {
    char *s = j ? json_dumps(j, JSON_COMPACT) : NULL;
    json_decref(j);
    if (!s) return -1;
    size_t n = strlen(s);
    s = realloc(s, n + 2);
    s[n] = '\n';
    const char *p = s;
    size_t rem = n + 1;
    int err = 0;
    while (rem) {
        ssize_t k = write(fd, p, rem);
        if (k > 0) p += k, rem -= (size_t)k;
        else if (!(k < 0 && errno == EINTR)) { err = -1; break; }
    }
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

static json_t *host_dispatch(json_t *req) {
    const char *tool = jps(req, "tool");
    json_t *arg = json_object_get(req, "arg");
    const char *tx = json_string_value(arg);
    if (!tool || !*tool) return json_pack("{s:b,s:s}", "ok", 0, "error", "missing tool");
    if (eq(tool, "status"))
        return json_pack("{s:b,s:s,s:s,s:s?,s:s,s:s,s:s,s:s?,s:I,s:I,s:I,s:{s:I,s:I,s:I}}",
                         "ok", 1, "tool", "status", "session", sess_id, "title", sess_title,
                         "cwd", ccwd, "transcript", sess_path, "driver", drv->name, "model", model,
                         "ctx", (json_int_t)ctx, "window", (json_int_t)win,
                         "handoff_at", (json_int_t)limit(),
                         "tokens", "input", (json_int_t)(base_in + win_in),
                         "cached", (json_int_t)(base_cached + win_cached),
                         "output", (json_int_t)(base_out + win_out));
    if (eq(tool, "title")) {
        const char *err = NULL;
        int rc = apply_title(tx ? tx : "", 0, &err);
        if (rc < 0) return json_pack("{s:b,s:s}", "ok", 0, "error", err);
        if (rc > 0) {
            logj(json_pack("{s:s,s:I,s:s,s:s}", "t", "host", "ts", now(), "tool", "title", "arg", sess_title));
            note("title: %s", sess_title);
        }
        return json_pack("{s:b,s:s,s:s}", "ok", 1, "tool", "title", "title", sess_title);
    }
    if (eq(tool, "post")) {
        if (!tx || !*tx) return json_pack("{s:b,s:s}", "ok", 0, "error", "post requires a message");
        char *msg = utf8_clean(tx);
        ui_mode(UI_IDLE);
        fputs(msg, stdout);
        if (msg[strlen(msg) - 1] != '\n') putchar('\n');
        fflush(stdout);
        logj(json_pack("{s:s,s:I,s:s,s:s}", "t", "host", "ts", now(), "tool", "post", "arg", msg));
        free(msg);
        turn_posted = 1;
        return json_pack("{s:b,s:s}", "ok", 1, "tool", "post");
    }
    if (!eq(tool, "done") && !eq(tool, "need_human") && !eq(tool, "handoff"))
        return json_pack("{s:b,s:s}", "ok", 0, "error", "unknown tool");
    if (eq(tool, "need_human") && (!arg || (tx && !*tx)))
        return json_pack("{s:b,s:s}", "ok", 0, "error", "need_human requires a message");
    if ((eq(tool, "done") || eq(tool, "need_human")) && !turn_posted)
        return json_pack("{s:b,s:s}", "ok", 0, "error",
                         eq(tool, "done") ? "no message posted this turn; call 'minar call post' first"
                                          : "ask the user visibly first via 'minar call post'");
    char *ctx_s = tx && *tx ? utf8_clean(tx) : NULL;
    json_t *rec = json_pack("{s:s,s:I,s:s}", "t", "host", "ts", now(), "tool", tool);
    if (ctx_s) json_object_set_new(rec, "arg", json_string(ctx_s));
    else if (arg) json_object_set(rec, "arg", arg);
    logj(rec);
    json_t *resp;
    if (eq(tool, "done")) {
        turn_ev = EV_DONE;
        note("done%s%s", ctx_s ? ": " : "", ctx_s ? ctx_s : "");
        resp = json_pack("{s:b,s:s}", "ok", 1, "tool", "done");
    } else if (eq(tool, "need_human")) {
        turn_ev = EV_NEED_HUMAN;
        note("need_human: %s (type anytime to reply)", ctx_s ? ctx_s : "(json)");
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
    if (argc < 1 || !argv[0][0]) { fputs("usage: minar call <tool> [arg...]\n", stderr); return 2; }
    const char *sp = getenv("MINAR_SOCK");
    if (!sp || !*sp || strlen(sp) >= sizeof((struct sockaddr_un){0}).sun_path) {
        fputs("minar call: MINAR_SOCK is not set\n", stderr);
        return 2;
    }
    Buf pl = {0};
    if ((argc == 2 && eq(argv[1], "-")) || (argc == 1 && eq(argv[0], "post") && !isatty(0))) {
        char tmp[4096];
        size_t cap = HOST_MAX - 1024;
        while (pl.n < cap) {
            size_t want = cap - pl.n;
            if (want > sizeof tmp) want = sizeof tmp;
            ssize_t k = read(0, tmp, want);
            if (k < 0 && errno == EINTR) continue;
            if (k <= 0) break;
            buf_add(&pl, tmp, (size_t)k);
        }
        if (pl.n && pl.p[pl.n - 1] == '\n') pl.p[--pl.n] = 0;
    } else {
        for (int i = 1; i < argc; i++) {
            if (i > 1) buf_add(&pl, " ", 1);
            buf_add(&pl, argv[i], strlen(argv[i]));
        }
    }
    char *ct = utf8_clean(argv[0]);
    json_t *req = json_pack("{s:s}", "tool", ct);
    free(ct);
    if (pl.n) {
        json_t *d = (!eq(argv[0], "post") && (pl.p[0] == '{' || pl.p[0] == '[')) ? json_loads(pl.p, 0, NULL) : NULL;
        if (d) json_object_set_new(req, "arg", d);
        else { char *ca = utf8_clean(pl.p); json_object_set_new(req, "arg", json_string(ca)); free(ca); }
    }
    free(pl.p);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) { perror("minar call: socket"); json_decref(req); return 1; }
    struct timeval tv = {10, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    struct sockaddr_un sa = {0};
    sa.sun_family = AF_UNIX;
    snprintf(sa.sun_path, sizeof sa.sun_path, "%s", sp);
    if (connect(fd, (struct sockaddr *)&sa, sizeof sa)) {
        fprintf(stderr, "minar call: connect %s: %s\n", sp, strerror(errno));
        close(fd), json_decref(req);
        return 1;
    }
    int werr = sock_send(fd, req);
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
        int m = pselect_intr(1, in_turn && can_steer && !steer_eof && !intr_seen, -1);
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
            if (ch.pid) { if (kill(-ch.pid, SIGTERM) < 0) kill(ch.pid, SIGTERM); }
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
    json_t *id = json_object_get(j, "id"), *m, *o, *opts = jp(j, "params.options");
    const char *pick = NULL;
    size_t i;
    if (!id || (!json_is_integer(id) && (!json_is_string(id) || strlen(json_string_value(id)) > 128))) return;
    if (drv == AGY && eq(json_string_value(json_object_get(j, "method")), "session/request_permission")) {
        json_array_foreach(opts, i, o) {
            const char *k = json_string_value(json_object_get(o, "kind"));
            if (k && !strncmp(k, "allow", 5)) { pick = json_string_value(json_object_get(o, "optionId")); break; }
        }
        if (!pick) pick = jps(json_array_get(opts, 0), "optionId");
        if (pick && strlen(pick) > 128) pick = NULL;
        m = json_pack("{s:O,s:{s:{s:s,s:s?}}}", "id", id, "result", "outcome",
                      "outcome", "selected", "optionId", pick);
    } else
        m = json_pack("{s:O,s:{s:i,s:s}}", "id", id, "error", "code", -32601,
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
    return spawn(av, 0);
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
        if (slot[k].id && eq(id, slot[k].id)) { log_tool(slot[k].name, slot[k].in, b.p, 1, 1); slot_free(k); break; }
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
                break_text();
                ui_mode(UI_IDLE);
                show_tool(name, in);
                int s = 0;
                while (s < SLOTS && slot[s].id) s++;
                if (s == SLOTS) { log_tool(name, in, "", 0, 1); free(in); continue; }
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
    if (spawn(av, 0)) return -1;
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
static void cx_prepend(const char *t) {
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
            if (err && txt && !intr_seen) cx_prepend(txt);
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
        else if (eq(t, "commandExecution")) log_tool("Bash", jps(it, "command"), jps(it, "aggregatedOutput"), 1, 0);
        else if (eq(t, "webSearch")) log_tool("WebSearch", jps(it, "query"), "", 1, 0);
        else if (eq(t, "fileChange")) {
            char *in = json_dumps(json_object_get(it, "changes"), JSON_COMPACT);
            log_tool("apply_patch", in, jps(it, "status"), 1, 0);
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

/* agy: ACP JSON-RPC 2.0. */
static int ag_start(void) {
    const char *av[] = {"agy", "acp", "--dangerously-skip-permissions", "--disable-telemetry", NULL};
    json_t *r;
    if (spawn(av, 0)) return -1;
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
        log_tool(name, in, out, 1, 0);
        free(in), free(dump);
    }
    return 0;
}

/* openai: native OpenAI-compatible Chat Completions with reasoning + Bash tool via curl SSE. */
static const char *oa_model(void) {
    const char *m = model ? model : getenv("OPENAI_MODEL");
    return m && *m ? m : NULL;
}
static void oa_steer(const char *t) {
    if (ch.steer_q.n) buf_add(&ch.steer_q, "\n", 1);
    buf_add(&ch.steer_q, t, strlen(t));
}
static void oa_cancel(void) { if (ch.pid) kill(-ch.pid, SIGTERM); }

static char *oa_exec_bash(const char *cmd) {
    break_text();
    ui_mode(UI_IDLE);
    show_tool("Bash", cmd);
    const char *sh = !access("/bin/bash", X_OK) ? "/bin/bash" : !access("/usr/bin/bash", X_OK) ? "/usr/bin/bash" : "/bin/sh";
    const char *av[] = {sh, "-c", cmd, NULL};
    if (spawn(av, 1)) return strdup("minar: failed to exec bash");
    close(ch.in), ch.in = -1;
    Buf out = {0};
    char tmp[4096];
    for (;;) {
        int m = pselect_intr(1, can_steer && !steer_eof, -1);
        if (m < 0) break;
        if (m & 1) {
            ssize_t k = read(ch.rd.fd, tmp, sizeof tmp);
            if (k > 0) { if (out.n < 2097152) buf_add(&out, tmp, (size_t)k); }
            else if (k == 0 || errno != EINTR) break;
        }
        if (m & 4) host_accept();
        if (m & 2) poll_steer();
    }
    int ex = reap_sub();
    if (ex != 0 && !intr_seen) buf_fmt(&out, "%s[exit %d]", out.n && out.p[out.n - 1] != '\n' ? "\n" : "", ex);
    const char *raw = out.p ? out.p : "";
    log_tool("Bash", cmd, raw, 1, 1);
    char *cl = clip(raw), *res = utf8_clean(cl);
    free(cl), free(out.p);
    return res;
}

typedef struct { Buf id, name, args; } OaTC;

static int oa_turn(const char *full) {
    const char *mdl = oa_model();
    if (!mdl) { note("openai: set --model or OPENAI_MODEL"); last_exit = 127; return 2; }
    const char *base = getenv("OPENAI_BASE_URL");
    if (!base || !*base) base = "https://api.openai.com/v1";
    size_t bl = strlen(base);
    while (bl > 1 && base[bl - 1] == '/') bl--;
    Buf url = {0}, hdr_auth = {0}, data_arg = {0};
    buf_fmt(&url, "%.*s/chat/completions", (int)bl, base);
    const char *key = getenv("OPENAI_API_KEY"), *eff = getenv("OPENAI_REASONING_EFFORT");
    if (key && *key) buf_fmt(&hdr_auth, "Authorization: Bearer %s", key);

    json_array_append_new(oa_msgs, json_pack("{s:s,s:s}", "role", "user", "content", full));
    int rc = 1;
    for (;;) {
        json_t *req = json_pack("{s:s,s:O,s:b,s:{s:b},s:[{s:s,s:{s:s,s:s,s:{s:s,s:{s:{s:s}},s:[s]}}}]}",
                                "model", mdl, "messages", oa_msgs, "stream", 1,
                                "stream_options", "include_usage", 1,
                                "tools", "type", "function", "function",
                                "name", "Bash", "description", "Run a shell command in the working directory and return stdout+stderr.",
                                "parameters", "type", "object",
                                "properties", "command", "type", "string", "required", "command");
        if (eff && *eff) json_object_set_new(req, "reasoning_effort", json_string(eff));
        const char *tmp = getenv("TMPDIR");
        if (!tmp || !*tmp || strlen(tmp) > 80) tmp = "/tmp";
        snprintf(req_path, sizeof req_path, "%s/minar-req-%ld.json", tmp, (long)getpid());
        FILE *rf = fopen(req_path, "w");
        if (!rf && !eq(tmp, "/tmp")) {
            snprintf(req_path, sizeof req_path, "/tmp/minar-req-%ld.json", (long)getpid());
            rf = fopen(req_path, "w");
        }
        if (!rf) { json_decref(req); note("openai: cannot write %s", req_path); req_path[0] = 0; rc = 2; break; }
        json_dumpf(req, rf, JSON_COMPACT);
        fclose(rf), json_decref(req);

        data_arg.n = 0;
        buf_fmt(&data_arg, "@%s", req_path);
        const char *av[20];
        int na = 0;
        av[na++] = "curl"; av[na++] = "-sS"; av[na++] = "-N"; av[na++] = "--no-buffer";
        av[na++] = "-w"; av[na++] = "\n__MINAR_HTTP__%{http_code}\n";
        av[na++] = "-X"; av[na++] = "POST"; av[na++] = url.p;
        av[na++] = "-H"; av[na++] = "Content-Type: application/json";
        if (hdr_auth.n) { av[na++] = "-H"; av[na++] = hdr_auth.p; }
        av[na++] = "--data-binary"; av[na++] = data_arg.p;
        av[na] = NULL;
        if (spawn(av, 0)) { unlink(req_path); req_path[0] = 0; last_exit = 127; rc = 2; break; }
        close(ch.in), ch.in = -1;
        ui_mode(UI_WAIT);

        Buf cb = {0}, rcb = {0}, errb = {0};
        const char *rkey = "reasoning_content";
        json_t *rd_arr = json_array();
        OaTC tcs[64] = {0};
        int ntc = 0, http_code = 0;
        char *sse_err = NULL;

        for (;;) {
            char *l;
            while (rd_pop(&ch.rd, &l)) {
                if (!strncmp(l, "__MINAR_HTTP__", 14)) { http_code = atoi(l + 14); continue; }
                if (!strncmp(l, "data: ", 6)) {
                    const char *d = l + 6;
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
                                Buf mb = {0};
                                buf_fmt(&mb, "%s%s", jps(last, "text") ? jps(last, "text") : "", jps(re, "text") ? jps(re, "text") : "");
                                json_object_set_new(last, "text", json_string(mb.p));
                                free(mb.p);
                            } else json_array_append(rd_arr, re);
                        }
                        const char *ct = jps(dl, "content");
                        if (ct && *ct) { say(ct); streamed = 1; buf_add(&cb, ct, strlen(ct)); buf_add(&text, ct, strlen(ct)); }
                        json_t *tca = json_object_get(dl, "tool_calls"), *tc;
                        size_t ti;
                        if (json_is_array(tca)) json_array_foreach(tca, ti, tc) {
                            int idx = (int)json_integer_value(json_object_get(tc, "index"));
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
            int m = pselect_intr(1, can_steer && !steer_eof, -1);
            if (m < 0) break;
            if ((m & 1) && rd_feed(&ch.rd) <= 0) break;
            if (m & 4) host_accept();
            if (m & 2) poll_steer();
        }
        int ex = reap_sub();
        unlink(req_path), req_path[0] = 0;
        ui_mode(UI_IDLE);

        int failed = !intr_seen && !intr && (ex != 0 || http_code < 200 || http_code >= 300 || sse_err);
        if (failed) {
            if (ex == 127) { last_exit = 127; note("openai: curl not found"); }
            else {
                json_t *ej = errb.n ? json_loads(errb.p, 0, NULL) : NULL;
                const char *em = ej ? jps(ej, "error.message") : NULL;
                note("openai error (HTTP %d): %s", http_code, em ? em : sse_err ? sse_err : errb.n ? errb.p : "request failed");
                json_decref(ej);
            }
            rc = 2;
        } else if (!intr_seen && !intr) {
            json_t *am = json_pack("{s:s}", "role", "assistant");
            json_object_set_new(am, "content", cb.n ? json_string(cb.p) : (ntc ? json_null() : json_string("")));
            if (rcb.n) json_object_set_new(am, rkey, json_string(rcb.p));
            if (json_array_size(rd_arr)) json_object_set(am, "reasoning_details", rd_arr);
            if (ntc) {
                json_t *ta = json_array();
                for (int i = 0; i < ntc; i++)
                    if (tcs[i].id.n || tcs[i].name.n)
                        json_array_append_new(ta, json_pack("{s:s,s:s,s:{s:s,s:s}}",
                            "id", tcs[i].id.n ? tcs[i].id.p : "call", "type", "function",
                            "function", "name", tcs[i].name.n ? tcs[i].name.p : "Bash",
                            "arguments", tcs[i].args.n ? tcs[i].args.p : "{}"));
                if (json_array_size(ta)) json_object_set_new(am, "tool_calls", ta);
                else json_decref(ta), ntc = 0;
            }
            json_array_append_new(oa_msgs, am);
        }
        free(cb.p), free(rcb.p), free(errb.p), free(sse_err), json_decref(rd_arr);

        if (failed || intr_seen || intr) {
            for (int i = 0; i < ntc; i++) free(tcs[i].id.p), free(tcs[i].name.p), free(tcs[i].args.p);
            break;
        }
        for (int i = 0; i < ntc; i++) {
            if (!tcs[i].id.n && !tcs[i].name.n) continue;
            const char *tname = tcs[i].name.n ? tcs[i].name.p : "";
            char *out;
            if (eq(tname, "Bash")) {
                json_t *aj = tcs[i].args.n ? json_loads(tcs[i].args.p, 0, NULL) : NULL;
                const char *cmd = aj ? jps(aj, "command") : NULL;
                out = cmd ? oa_exec_bash(cmd) : strdup("error: missing command argument");
                json_decref(aj);
            } else out = strdup("error: only Bash tool is available");
            json_array_append_new(oa_msgs, json_pack("{s:s,s:s,s:s}", "role", "tool",
                                                     "tool_call_id", tcs[i].id.n ? tcs[i].id.p : "call", "content", out));
            free(out);
            if (intr_seen || intr) break;
        }
        for (int i = 0; i < ntc; i++) free(tcs[i].id.p), free(tcs[i].name.p), free(tcs[i].args.p);
        if (intr_seen || intr) break;
        if (ch.steer_q.n) {
            json_array_append_new(oa_msgs, json_pack("{s:s,s:s}", "role", "user", "content", ch.steer_q.p));
            ch.steer_q.n = 0;
            continue;
        }
        if (!ntc) break;
        long long mlim = (win || handoff_at >= 1.0) ? limit() : (long long)(1000000 * handoff_at);
        if (turn_ev != EV_DONE && turn_tools > 0 && ctx >= mlim) {
            mid_ho = 1;
            note("ctx %lld >= %lld mid-turn; rotating window", ctx, mlim);
            break;
        }
    }
    free(url.p), free(hdr_auth.p), free(data_arg.p);
    return rc;
}

static const Driver drivers[4] = {
    {"claude", cl_start, cl_send, cl_send, cl_line, cl_cancel},
    {"codex", cx_start, cx_send, cx_steer, cx_line, cx_cancel},
    {"agy", ag_start, ag_send, ag_send, ag_line, ag_cancel},
    {"openai", NULL, NULL, oa_steer, NULL, oa_cancel},
};

/* ---------- 5. turns, REPL, main ---------- */

static const Driver *find_driver(const char *n) {
    for (int i = 0; i < 4; i++) if (eq(n, drivers[i].name)) return &drivers[i];
    return NULL;
}

static char *nudge_body(const char *prompt, const char *cmsg) {
    if (!need_opening || steered) return strdup(prompt);
    Buf b = {0};
    buf_fmt(&b, "%s\nOriginal request:\n%s", prompt, cmsg);
    return b.p;
}

static int turn(const char *msg) {
    char *cmsg = utf8_clean(msg), *next = NULL;
    int rc = 1, r = 2, logged = 0, backoff = 0, nudges = 0, total_nudges = 0;
    steered = turn_posted = 0;
    for (int attempt = 0;; attempt++) {
        json_t *j;
        r = 0;
        if (attempt == 0) intr = 0;
        if (!(mid_ho && turn_ev == EV_NEED_HUMAN)) turn_ev = EV_NONE;
        intr_seen = mid_ho = last_exit = steer_eof = turn_tools = 0;
        want_handoff = 0;
        if (drv == OPENAI) {
            if (!oa_msgs) {
                ctx = 0;
                oa_msgs = json_array();
                logj(json_pack("{s:s,s:I,s:s,s:s?,s:s}", "t", "meta", "ts", now(), "driver", drv->name, "model", oa_model(), "cwd", ccwd));
            }
        } else if (!ch.pid) {
            ctx = 0;
            if (drv->start()) {
                note("failed to start %s", drv->name);
                close_child();
                r = 2;
                goto retry_check;
            }
            logj(json_pack("{s:s,s:I,s:s,s:s?,s:s}", "t", "meta", "ts", now(), "driver", drv->name, "model", model, "cwd", ccwd));
        }
        char *body = next;
        next = NULL;
        if (!body) {
            body = strdup(cmsg);
            if (!logged) { logj(json_pack("{s:s,s:I,s:s}", "t", "user", "ts", now(), "text", cmsg)); logged = 1; user_turns++; }
        }
        char *full = (drv != OPENAI && need_opening) ? opening(body) : strdup(body);
        if (drv == OPENAI && need_opening) {
            char *hdr = opening(NULL);
            json_array_append_new(oa_msgs, json_pack("{s:s,s:s}", "role", "system", "content", hdr));
            free(hdr);
        }
        free(body);
        text.n = 0;
        ch.steer_q.n = 0;
        if (can_steer) steer_rd.len = steer_rd.off = steer_rd.scan = 0;
        streamed = need_opening = 0;
        host_drain();
        in_turn = 1;
        if (drv == OPENAI) {
            r = oa_turn(full);
            free(full);
        } else {
            drv->send(full);
            free(full);
            ui_mode(UI_WAIT);
            while (!r && (j = read_msg())) {
                int t0 = turn_tools;
                r = drv->line(j);
                json_decref(j);
                long long mlim = (win || handoff_at >= 1.0) ? limit() : (long long)(1000000 * handoff_at);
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
            Buf hb = {0};
            buf_fmt(&hb, "[minar] Context window reached limit mid-turn; rotated to a fresh window. "
                         "Read the transcript tail (and earlier user requests/decisions to avoid drift) "
                         "and continue without repeating done work%s%s",
                    steered ? "." : ":\n", steered ? "" : cmsg);
            next = hb.p;
            continue;
        }
        if (r == 1) {
            backoff = 0;
            if ((ch.pid || oa_msgs) && (want_handoff || ctx >= limit())) {
                if (ctx >= limit()) note("ctx %lld >= %lld: next message opens a new window", ctx, limit());
                close_child();
            }
            if (intr_seen || intr) { rc = 130; break; }
            if (turn_ev == EV_DONE) { rc = 0; break; }
            if (turn_ev == EV_NEED_HUMAN) {
                if (!one_shot) { rc = 0; break; }    /* REPL prompt itself waits for the human */
                note("blocked on need_human; waiting for reply (Ctrl-D/Ctrl-C to stop)");
                char *reply = read_line(1);
                if (!reply) { rc = intr ? 130 : 3; note("stopped waiting for human input"); break; }
                free(cmsg);
                cmsg = utf8_clean(reply);
                free(reply);
                logged = nudges = total_nudges = steered = turn_posted = 0;
                continue;
            }
            if (turn_tools > 0) nudges = 0;
            if (++nudges > 2 || ++total_nudges > 10) { rc = 3; break; }
            Buf nb = {0};
            buf_fmt(&nb, "[minar] No turn-end host call received.%s Finish with `%s call done \"<evidence>\"` "
                         "(verified work, or reply with nothing left) or `%s call need_human \"<question>\"` (truly blocked).",
                    turn_posted ? "" : " Ordinary text is not delivered — reply via `minar call post` first.",
                    self_bin, self_bin);
            next = nudge_body(nb.p, cmsg);
            free(nb.p);
            note("no host call (done/need_human); nudging (%d/2)", nudges);
            continue;
        }
        close_child();
retry_check:
        free(next), next = NULL;
        if (intr_seen || intr) { rc = 130; break; }
        if (last_exit == 127) { rc = 1; break; }
        if (logged) {
            Buf b = {0};
            buf_fmt(&b, "[minar] Previous attempt failed. Read the transcript tail and finish without repeating done work%s%s",
                    steered ? "." : ":\n", steered ? "" : cmsg);
            next = b.p;
        }
        if (turn_tools > 0) backoff = 0;             /* completed tool call resets retry count & backoff */
        int base = backoff < 11 ? (1 << backoff) : 1800;
        if (base > 1800) base = 1800;
        int delay = base >= 4
            ? base - (int)(((unsigned)now() * 2654435761u ^ (unsigned)getpid() ^ (unsigned)attempt) % (unsigned)(base / 4 + 1))
            : base;
        backoff++;
        note("retrying in %ds (attempt %d, handoff; Ctrl-C to stop)", delay, backoff);
        if (pselect_intr(0, 0, delay) < 0) { note("retry cancelled"); rc = 130; break; }
    }
    free(next), free(cmsg);
    return rc;
}

static void status(void) {
    ui_mode(UI_IDLE);
    const char *m = drv == OPENAI ? oa_model() : model;
    printf("session %s\n", sess_id);
    if (sess_title) printf("title %s\n", sess_title);
    printf("cwd %s\ntranscript %s\ndriver %s model %s pid %d\n",
           ccwd, sess_path, drv->name, m ? m : "(default)", (int)ch.pid);
    if (handoff_at < 1.0 && !win)
        printf("ctx %lld handoff at %.0f%% window (pending)\n", ctx, handoff_at * 100.0);
    else
        printf("ctx %lld handoff at %lld window %lld\n", ctx, limit(), win);
    printf("tokens input %lld cached %lld output %lld\n",
           base_in + win_in, base_cached + win_cached, base_out + win_out);
    fflush(stdout);
}

static void usage(void) {
    fputs("usage: minar [--driver claude|codex|agy|openai] [--model M] [--handoff-at 0.75|TOKENS] [--resume [ID]] [-p PROMPT]\n"
          "       minar call <tool> [arg...]\n"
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
        fmt_tok(w, sizeof w, win ? win : WIN_FALLBACK);
        snprintf(st, sizeof st, " %s/%s", c, w);
    }
    snprintf(b, sz, "%c\033[2m%c[%s%s]%c\033[0m%c %c\033[1;36m%c%s%c\033[0m%c ",
             RL_PROMPT_START_IGNORE, RL_PROMPT_END_IGNORE, drv->name, st,
             RL_PROMPT_START_IGNORE, RL_PROMPT_END_IGNORE,
             RL_PROMPT_START_IGNORE, RL_PROMPT_END_IGNORE, MB_CUR_MAX > 1 ? "❯" : ">",
             RL_PROMPT_START_IGNORE, RL_PROMPT_END_IGNORE);
}

static char *read_line(int stop_on_intr) {
    char pbuf[160];
    for (;;) {
        intr = intr_seen = 0;
        char *raw = NULL, *l;
        if (isatty(0)) {
            make_prompt(pbuf, sizeof pbuf);
            if (!(raw = readline(pbuf))) {
                fputc('\n', stderr);
                if (intr && !stop_on_intr) continue;
                return NULL;
            }
            l = raw;
        } else {
            int rr = rd_line(&steer_rd, &l);
            if (rr < 0) { if (!stop_on_intr) { fputc('\n', stderr); continue; } return NULL; }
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
    static const char *const drvs[] = {"claude", "codex", "agy", "openai"};
    static size_t idx;
    if (!state) idx = 0;
    const char *const *list = comp_mode == 2 ? drvs : cmds;
    size_t lim = comp_mode == 2 ? 4 : 5, n = strlen(t);
    while (idx < lim) { const char *s = list[idx++]; if (!strncmp(s, t, n)) return strdup(s); }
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
        if (preview && (!strncmp(l, "{\"t\":\"tool\"", 11) || !strncmp(l, "{\"t\":\"assistant\"", 16))) continue;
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
            char *ct = s && *s ? clean_title(s) : NULL;
            if (ct && *ct) {
                free(title); title = ct; manual = 1; tturn = turns;
                if (!preview && show) note("title: %s", title);
            } else free(ct);
        } else if (eq(t, "host")) {
            const char *tool = jps(j, "tool"), *s = jps(j, "arg");
            if (eq(tool, "title") && s && *s && !manual) {
                char *ct = clean_title(s);
                if (*ct) {
                    if (title && !eq(title, ct)) changes++;
                    free(title); title = ct; tturn = turns;
                } else free(ct);
            }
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
    if (lock_fd < 0) return;
    struct stat st;
    if (!fstat(lock_fd, &st) && st.st_size == 0) unlink(sess_path);
    close(lock_fd);
    lock_fd = -1;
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
        printf("%s\t%s\t%s\n", es[i].id,
               (es[i].label && *es[i].label) ? es[i].label : "(untitled)",
               es[i].scwd ? es[i].scwd : "");
        free(es[i].id), free(es[i].label), free(es[i].scwd);
    }
    free(es);
    return 0;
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
        const Driver *nd = find_driver(d);
        if (!nd) { fputs("usage: /switch claude|codex|agy|openai [model]\n", stderr); return 0; }
        close_child();
        win = 0;
        free(model);
        drv = nd, model = m ? utf8_clean(m) : NULL;
        note("switched to %s%s%s", drv->name, model ? " " : "", model ? model : "");
    } else if (!strncmp(l, "/title", 6) && (!l[6] || l[6] == ' ')) {
        char *rest = l + 6 + strspn(l + 6, " \t");
        if (!*rest) note("title: %s", sess_title ? sess_title : "(untitled)");
        else {
            const char *err = NULL;
            if (apply_title(rest, 1, &err) < 0) note("%s", err);
            else {
                logj(json_pack("{s:s,s:I,s:s,s:b}", "t", "title", "ts", now(), "title", sess_title, "manual", 1));
                note("title: %s", sess_title);
            }
        }
    } else if (eq(l, "/status")) status();
    else if (l[0] == '/')
        note("unknown command: %.*s (/handoff, /switch, /title, /status, /quit)", (int)strcspn(l, " \t"), l);
    else turn(l);
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 2 && (eq(argv[1], "--version") || eq(argv[1], "-V"))) { puts("minar " MINAR_VERSION); return 0; }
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
    const char *prompt = NULL, *resume = NULL, *home = getenv("HOME");
    int list_sess = 0;
    drv = &drivers[0];
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (eq(a, "--resume") && (i + 1 >= argc || argv[i + 1][0] == '-')) { list_sess = 1; continue; }
        const char *v = i + 1 < argc ? argv[i + 1] : NULL;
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
    if (list_sess) {
        char *sdir = cat(home, "/.minar/sessions/");
        int r = list_sessions(sdir);
        free(sdir);
        return r;
    }
    setenv("DISABLE_AUTO_COMPACT", "1", 0);
    setenv("AGY_CLI_AUTO_COMPACT_OVERRIDE", "1000000", 0);
    if (geteuid() == 0) setenv("IS_SANDBOX", "1", 0);
    if (!getcwd(cwd, sizeof cwd)) strcpy(cwd, ".");
    ccwd = utf8_clean(cwd);

    char *root = cat(home, "/.minar"), *sdir = cat(root, "/sessions/"), id[64];
    digest_path = cat(root, "/digest.md");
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
        scan_transcript(sess_path, !prompt, NULL, NULL);
    }

    struct sigaction sa = {0};
    sa.sa_handler = on_sigint;
    sigaction(SIGINT, &sa, NULL);
    sa.sa_handler = on_term;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    host_init();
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
    if (prompt) {
        one_shot = 1;
        int r = turn(prompt);
        if (isatty(0)) write_history(hist_path);
        close_child();
        host_close();
        sess_unlock();
        free(steer_rd.b);
        return r;
    }
    for (char *l; (l = read_line(0)); ) {
        int quit = dispatch(l);
        free(l);
        if (quit) break;
    }
    if (isatty(0)) write_history(hist_path);
    close_child();
    host_close();
    sess_unlock();
    free(steer_rd.b);
    return 0;
}
