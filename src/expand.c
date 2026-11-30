#define _GNU_SOURCE
#include "yaitso.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <ctype.h>
#include <unistd.h>
#include <errno.h>
#include <sys/wait.h>

#define EXP_HEREDOC 1

static int is_name_start(char c) { return isalpha((unsigned char)c) || c == '_'; }
static int is_name_char(char c)  { return isalnum((unsigned char)c) || c == '_'; }
static int all_digits(const char *s)
{
    if (!*s) return 0;
    for (; *s; s++) if (!isdigit((unsigned char)*s)) return 0;
    return 1;
}

/* ---------------------------------------------------------------- strings */

struct sbuf {
    char  *s;
    size_t len;
    size_t cap;
};

static void sb_reserve(struct sbuf *b, size_t extra)
{
    if (b->len + extra + 1 <= b->cap) return;
    size_t cap = b->cap ? b->cap : 64;
    while (b->len + extra + 1 > cap) cap *= 2;
    b->s = xrealloc(b->s, cap);
    b->cap = cap;
}

static void sb_putn(struct sbuf *b, const char *s, size_t n)
{
    sb_reserve(b, n);
    memcpy(b->s + b->len, s, n);
    b->len += n;
    b->s[b->len] = 0;
}

static void sb_putc(struct sbuf *b, char c) { sb_putn(b, &c, 1); }
static void sb_puts(struct sbuf *b, const char *s) { sb_putn(b, s, strlen(s)); }

/* ------------------------------------------------------ command subst $( ) */

/* Находит закрывающую скобку для $(), учитывая кавычки и вложенность. */
static const char *match_paren(const char *s)
{
    int depth = 1;
    const char *p = s;
    while (*p) {
        if (*p == '\\' && p[1]) { p += 2; continue; }
        if (*p == '\'') {
            p++;
            while (*p && *p != '\'') p++;
            if (*p) p++;
            continue;
        }
        if (*p == '"') {
            p++;
            while (*p) {
                if (*p == '\\' && p[1]) { p += 2; continue; }
                if (*p == '$' && p[1] == '(') {
                    const char *e = match_paren(p + 2);
                    if (!e) return NULL;
                    p = e;
                    continue;
                }
                if (*p == '"') { p++; break; }
                p++;
            }
            continue;
        }
        if (*p == '$' && p[1] == '(') { depth++; p += 2; continue; }
        if (*p == '(') { depth++; p++; continue; }
        if (*p == ')') {
            depth--;
            p++;
            if (depth == 0) return p;
            continue;
        }
        p++;
    }
    return NULL;
}

int command_subst(struct yaitso_ctx *c, const char *cmd, char **out, int *status)
{
    if (out) *out = NULL;
    if (status) *status = 0;
    if (!c || !cmd) return -1;

    int pfd[2];
    if (pipe(pfd) != 0) return -1;

    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }
    if (pid == 0) {
        close(pfd[0]);
        dup2(pfd[1], STDOUT_FILENO);
        close(pfd[1]);
        int rc = exec_string(c, cmd);
        fflush(NULL);
        _exit(rc & 0xff);
    }

    close(pfd[1]);
    struct sbuf b = {0};
    char buf[4096];
    for (;;) {
        ssize_t n = read(pfd[0], buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        sb_putn(&b, buf, (size_t)n);
    }
    close(pfd[0]);

    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) { }
    int rc = WIFEXITED(st) ? WEXITSTATUS(st) : 128;
    if (status) *status = rc;

    /* Как в POSIX: завершающие переводы строк отбрасываются. */
    if (b.s) {
        while (b.len > 0 && b.s[b.len - 1] == '\n') b.s[--b.len] = 0;
    }
    if (out) {
        *out = b.s ? b.s : xstrdup("");
    } else {
        xfree(b.s);
    }
    return 0;
}

/* ---------------------------------------------------------- expansion core */

static void append_value(struct sbuf *b, const char *v)
{
    if (v) sb_puts(b, v);
}

/* ------------------------------------------------------------- арифметика */

struct arith {
    const char *p;
    struct yaitso_ctx *c;
    int ok;
};

static long arith_expr(struct arith *a);

static void arith_ws(struct arith *a)
{
    while (*a->p == ' ' || *a->p == '\t' || *a->p == '\n') a->p++;
}

static long arith_primary(struct arith *a)
{
    arith_ws(a);
    if (*a->p == '(') {
        a->p++;
        long v = arith_expr(a);
        arith_ws(a);
        if (*a->p == ')') a->p++;
        else a->ok = 0;
        return v;
    }
    if (*a->p == '-') { a->p++; return -arith_primary(a); }
    if (*a->p == '+') { a->p++; return arith_primary(a); }
    if (*a->p == '!' && a->p[1] != '=') { a->p++; return !arith_primary(a); }
    if (isdigit((unsigned char)*a->p)) {
        char *end = NULL;
        long v = strtol(a->p, &end, 0);
        if (end == a->p) { a->ok = 0; return 0; }
        a->p = end;
        return v;
    }
    if (is_name_start(*a->p)) {
        const char *st = a->p;
        while (is_name_char(*a->p)) a->p++;
        char name[256];
        size_t nl = (size_t)(a->p - st);
        if (nl >= sizeof(name)) nl = sizeof(name) - 1;
        memcpy(name, st, nl);
        name[nl] = 0;
        const char *v = env_get(a->c, name);
        return v ? strtol(v, NULL, 0) : 0;
    }
    a->ok = 0;
    return 0;
}

static long arith_mul(struct arith *a)
{
    long v = arith_primary(a);
    for (;;) {
        arith_ws(a);
        char op = *a->p;
        if (op != '*' && op != '/' && op != '%') break;
        a->p++;
        long r = arith_primary(a);
        if (op == '*') v *= r;
        else if (r == 0) { a->ok = 0; v = 0; }
        else v = (op == '/') ? v / r : v % r;
    }
    return v;
}

static long arith_add(struct arith *a)
{
    long v = arith_mul(a);
    for (;;) {
        arith_ws(a);
        char op = *a->p;
        if (op != '+' && op != '-') break;
        a->p++;
        long r = arith_mul(a);
        v = (op == '+') ? v + r : v - r;
    }
    return v;
}

/* Сравнения: < <= > >= == != (левоассоциативно, как в POSIX). */
static long arith_cmp(struct arith *a)
{
    long v = arith_add(a);
    for (;;) {
        arith_ws(a);
        const char *p = a->p;
        int op;
        if (p[0] == '<' && p[1] == '=')      { op = 1; a->p += 2; }
        else if (p[0] == '>' && p[1] == '=') { op = 2; a->p += 2; }
        else if (p[0] == '=' && p[1] == '=') { op = 3; a->p += 2; }
        else if (p[0] == '!' && p[1] == '=') { op = 4; a->p += 2; }
        else if (p[0] == '<' && p[1] != '<') { op = 5; a->p++; }
        else if (p[0] == '>' && p[1] != '>') { op = 6; a->p++; }
        else break;

        long r = arith_add(a);
        switch (op) {
        case 1: v = (v <= r); break;
        case 2: v = (v >= r); break;
        case 3: v = (v == r); break;
        case 4: v = (v != r); break;
        case 5: v = (v <  r); break;
        case 6: v = (v >  r); break;
        }
    }
    return v;
}

static long arith_and(struct arith *a)
{
    long v = arith_cmp(a);
    for (;;) {
        arith_ws(a);
        if (a->p[0] != '&' || a->p[1] != '&') break;
        a->p += 2;
        long r = arith_cmp(a);
        v = (v && r);
    }
    return v;
}

static long arith_expr(struct arith *a)
{
    long v = arith_and(a);
    for (;;) {
        arith_ws(a);
        if (a->p[0] != '|' || a->p[1] != '|') break;
        a->p += 2;
        long r = arith_and(a);
        v = (v || r);
    }
    return v;
}

static int arith_eval(struct yaitso_ctx *c, const char *expr, long *out)
{
    struct arith a = { expr, c, 1 };
    long v = arith_expr(&a);
    arith_ws(&a);
    if (!a.ok || *a.p) return -1;
    *out = v;
    return 0;
}

static char *expand_core(struct yaitso_ctx *c, const char *s, int *status,
                         int flags);

/* Разворачивает один $...; p указывает на символ после '$'.
 * Возвращает указатель на следующий необработанный символ. */
static const char *expand_dollar(struct yaitso_ctx *c, const char *p,
                                 struct sbuf *out)
{
    if (*p == '(' && p[1] == '(') {
        /* $((арифметика)) */
        const char *start = p + 2;
        const char *q = start;
        int depth = 0;
        while (*q) {
            if (*q == '(') depth++;
            else if (*q == ')') {
                if (depth == 0) {
                    if (q[1] == ')') break;
                    break;
                }
                depth--;
            }
            q++;
        }
        if (q[0] == ')' && q[1] == ')') {
            char *expr = xstrndup(start, (size_t)(q - start));
            char *ex = expand_core(c, expr, NULL, 0);
            long v = 0;
            if (arith_eval(c, ex, &v) != 0) v = 0;
            char nb[32];
            snprintf(nb, sizeof(nb), "%ld", v);
            sb_puts(out, nb);
            xfree(ex);
            xfree(expr);
            return q + 2;
        }
    }

    if (*p == '(') {
        const char *end = match_paren(p + 1);
        if (!end) {
            sb_putc(out, '$');
            return p;
        }
        char *cmd = xstrndup(p + 1, (size_t)(end - p - 2));
        char *res = NULL;
        command_subst(c, cmd, &res, NULL);
        xfree(cmd);
        append_value(out, res);
        xfree(res);
        return end;
    }

    if (*p == '{') {
        const char *e = strchr(p + 1, '}');
        if (!e) {
            sb_putc(out, '$');
            return p;
        }
        char name[256];
        size_t nl = (size_t)(e - (p + 1));
        if (nl >= sizeof(name)) nl = sizeof(name) - 1;
        memcpy(name, p + 1, nl);
        name[nl] = 0;

        if (name[0] == '#') {
            if (name[1]) {
                const char *v = env_get(c, name + 1);
                char nb[32];
                snprintf(nb, sizeof(nb), "%zu", v ? strlen(v) : 0);
                sb_puts(out, nb);
            } else {
                char nb[32];
                snprintf(nb, sizeof(nb), "%d",
                         c->posargc > 0 ? c->posargc - 1 : 0);
                sb_puts(out, nb);
            }
            return e + 1;
        }
        if (name[0] == '?') {
            char nb[32];
            snprintf(nb, sizeof(nb), "%d", c->last_status);
            sb_puts(out, nb);
            return e + 1;
        }
        if (name[0] == '$') {
            char nb[32];
            snprintf(nb, sizeof(nb), "%d", (int)getpid());
            sb_puts(out, nb);
            return e + 1;
        }
        if (name[0] == '!') {
            char nb[32];
            snprintf(nb, sizeof(nb), "%d", (int)c->last_bg_pid);
            sb_puts(out, nb);
            return e + 1;
        }
        if (name[0] == '@' || name[0] == '*') {
            for (int i = 1; i < c->posargc; i++) {
                if (i > 1) sb_putc(out, ' ');
                sb_puts(out, c->posargs[i]);
            }
            return e + 1;
        }
        const char *v;
        if (all_digits(name)) v = posarg_get(c, atoi(name));
        else v = env_get(c, name);
        append_value(out, v);
        return e + 1;
    }

    if (*p == '?') {
        char nb[32];
        snprintf(nb, sizeof(nb), "%d", c->last_status);
        sb_puts(out, nb);
        return p + 1;
    }
    if (*p == '$') {
        char nb[32];
        snprintf(nb, sizeof(nb), "%d", (int)getpid());
        sb_puts(out, nb);
        return p + 1;
    }
    if (*p == '!') {
        char nb[32];
        snprintf(nb, sizeof(nb), "%d", (int)c->last_bg_pid);
        sb_puts(out, nb);
        return p + 1;
    }
    if (*p == '#') {
        char nb[32];
        snprintf(nb, sizeof(nb), "%d",
                 c->posargc > 0 ? c->posargc - 1 : 0);
        sb_puts(out, nb);
        return p + 1;
    }
    if (*p == '@' || *p == '*') {
        for (int i = 1; i < c->posargc; i++) {
            if (i > 1) sb_putc(out, ' ');
            sb_puts(out, c->posargs[i]);
        }
        return p + 1;
    }
    if (*p >= '0' && *p <= '9') {
        const char *v = posarg_get(c, *p - '0');
        append_value(out, v);
        return p + 1;
    }
    if (is_name_start(*p)) {
        const char *st = p;
        while (is_name_char(*p)) p++;
        char name[256];
        size_t nl = (size_t)(p - st);
        if (nl >= sizeof(name)) nl = sizeof(name) - 1;
        memcpy(name, st, nl);
        name[nl] = 0;
        append_value(out, env_get(c, name));
        return p;
    }

    sb_putc(out, '$');
    return p;
}

static char *expand_core(struct yaitso_ctx *c, const char *s, int *status,
                         int flags)
{
    if (!s) return NULL;
    struct sbuf out = {0};
    sb_reserve(&out, strlen(s) + 32);

    int heredoc = (flags & EXP_HEREDOC) != 0;
    int in_sq = 0, in_dq = 0;
    const char *p = s;

    while (*p) {
        char ch = *p;

        if (heredoc) {
            /* В теле heredoc кавычки — обычные символы, а обратная косая
             * черта экранирует $, `, \ и перевод строки. */
            if (ch == '\\' && p[1]) {
                if (p[1] == '\n') { p += 2; continue; }
                if (p[1] == '$' || p[1] == '`' || p[1] == '\\') {
                    sb_putc(&out, p[1]);
                    p += 2;
                    continue;
                }
            }
            if (ch == '$') {
                p = expand_dollar(c, p + 1, &out);
                continue;
            }
            sb_putc(&out, ch);
            p++;
            continue;
        }

        if (in_sq) {
            if (ch == '\'') { sb_putc(&out, ch); in_sq = 0; }
            else sb_putc(&out, ch);
            p++;
            continue;
        }
        if (in_dq) {
            if (ch == '"') { sb_putc(&out, ch); in_dq = 0; p++; continue; }
            if (ch == '\\' && p[1]) {
                if (p[1] == '\n') { p += 2; continue; }
                sb_putc(&out, ch);
                sb_putc(&out, p[1]);
                p += 2;
                continue;
            }
            if (ch == '$') { p = expand_dollar(c, p + 1, &out); continue; }
            sb_putc(&out, ch);
            p++;
            continue;
        }

        if (ch == '\'') { sb_putc(&out, ch); in_sq = 1; p++; continue; }
        if (ch == '"')  { sb_putc(&out, ch); in_dq = 1; p++; continue; }
        if (ch == '\\' && p[1]) {
            if (p[1] == '\n') { p += 2; continue; }
            sb_putc(&out, ch);
            sb_putc(&out, p[1]);
            p += 2;
            continue;
        }
        if (ch == '$') { p = expand_dollar(c, p + 1, &out); continue; }
        sb_putc(&out, ch);
        p++;
    }

    if (out.s) {
        out.s[out.len] = 0;
        return out.s;
    }
    if (status) *status = 0;
    return xstrdup("");
}

char *expand_vars(struct yaitso_ctx *c, const char *s, int *status)
{
    char *r = expand_core(c, s, status, 0);
    if (status) *status = 0;
    return r;
}

char *expand_heredoc(struct yaitso_ctx *c, const char *s, int *status)
{
    char *r = expand_core(c, s, status, EXP_HEREDOC);
    if (status) *status = 0;
    return r;
}
