#define _GNU_SOURCE
#include "yaitso.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <errno.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <ctype.h>

/* =========================================================================
 * Лексер
 * ========================================================================= */

enum { T_EOF = 0, T_WORD, T_OP };

struct token {
    int   type;
    char *text;
    int   quoted;
};

struct tokbuf {
    struct token *v;
    int           n;
    int           cap;
};

struct sb {
    char  *s;
    size_t len;
    size_t cap;
};

static void sb_reserve(struct sb *b, size_t extra)
{
    if (b->len + extra + 1 <= b->cap) return;
    size_t cap = b->cap ? b->cap : 64;
    while (b->len + extra + 1 > cap) cap *= 2;
    b->s = xrealloc(b->s, cap);
    b->cap = cap;
}

static void sb_putn(struct sb *b, const char *s, size_t n)
{
    sb_reserve(b, n);
    memcpy(b->s + b->len, s, n);
    b->len += n;
    b->s[b->len] = 0;
}

static void sb_putc(struct sb *b, char c) { sb_putn(b, &c, 1); }
static void sb_puts(struct sb *b, const char *s) { sb_putn(b, s, strlen(s)); }

static void tb_add(struct tokbuf *tb, int type, const char *text, int quoted)
{
    if (tb->n == tb->cap) {
        tb->cap = tb->cap ? tb->cap * 2 : 32;
        tb->v = xrealloc(tb->v, sizeof(struct token) * (size_t)tb->cap);
    }
    tb->v[tb->n].type = type;
    tb->v[tb->n].text = xstrdup(text ? text : "");
    tb->v[tb->n].quoted = quoted;
    tb->n++;
}

static void tb_free(struct tokbuf *tb)
{
    for (int i = 0; i < tb->n; i++) xfree(tb->v[i].text);
    xfree(tb->v);
    tb->v = NULL;
    tb->n = tb->cap = 0;
}

/* Копирует сбалансированное $() в буфер слова. */
static int copy_dollar_paren(const char *s, size_t *ip, struct sb *out,
                             int *incomplete)
{
    size_t i = *ip;
    int depth = 1;
    sb_putc(out, '$');
    sb_putc(out, '(');
    i += 2;

    while (s[i]) {
        char c = s[i];
        if (c == '\\' && s[i + 1]) {
            sb_putc(out, c);
            sb_putc(out, s[i + 1]);
            i += 2;
            continue;
        }
        if (c == '\'') {
            sb_putc(out, c);
            i++;
            while (s[i]) {
                sb_putc(out, s[i]);
                if (s[i] == '\'') { i++; break; }
                i++;
            }
            continue;
        }
        if (c == '"') {
            sb_putc(out, c);
            i++;
            while (s[i]) {
                if (s[i] == '\\' && s[i + 1]) {
                    sb_putc(out, s[i]);
                    sb_putc(out, s[i + 1]);
                    i += 2;
                    continue;
                }
                if (s[i] == '$' && s[i + 1] == '(') {
                    if (!copy_dollar_paren(s, &i, out, incomplete)) return 0;
                    continue;
                }
                sb_putc(out, s[i]);
                if (s[i] == '"') { i++; break; }
                i++;
            }
            continue;
        }
        if (c == '$' && s[i + 1] == '(') {
            if (!copy_dollar_paren(s, &i, out, incomplete)) return 0;
            continue;
        }
        if (c == '(') depth++;
        else if (c == ')') {
            depth--;
            if (depth == 0) {
                sb_putc(out, ')');
                i++;
                *ip = i;
                return 1;
            }
        }
        sb_putc(out, c);
        i++;
    }
    *incomplete = 1;
    *ip = i;
    return 0;
}

/* Копирует ${...} (внутри может быть вложенность). */
static int copy_braces(const char *s, size_t *ip, struct sb *out,
                       int *incomplete)
{
    size_t i = *ip;
    int depth = 1;
    sb_putc(out, '$');
    sb_putc(out, '{');
    i += 2;
    while (s[i]) {
        if (s[i] == '\\' && s[i + 1]) {
            sb_putc(out, s[i]);
            sb_putc(out, s[i + 1]);
            i += 2;
            continue;
        }
        if (s[i] == '{') depth++;
        else if (s[i] == '}') {
            depth--;
            if (depth == 0) {
                sb_putc(out, '}');
                i++;
                *ip = i;
                return 1;
            }
        }
        sb_putc(out, s[i]);
        i++;
    }
    *incomplete = 1;
    *ip = i;
    return 0;
}

static int is_word_break(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' ||
           c == ';' || c == '|';
}

/* Сканирует одно слово, сохраняя кавычки и экранирование как есть.
 * Возвращает 0, если слово оборвалось на незакрытой конструкции. */
static int scan_word(const char *s, size_t *ip, struct sb *out,
                     int *quoted, int *incomplete)
{
    size_t i = *ip;
    int sq = 0, dq = 0;

    while (s[i]) {
        char c = s[i];
        if (sq) {
            sb_putc(out, c);
            if (c == '\'') sq = 0;
            i++;
            continue;
        }
        if (dq) {
            if (c == '"') { sb_putc(out, c); dq = 0; i++; continue; }
            if (c == '\\' && s[i + 1]) {
                if (s[i + 1] == '\n') { i += 2; continue; }
                sb_putc(out, c);
                sb_putc(out, s[i + 1]);
                i += 2;
                continue;
            }
            if (c == '$' && s[i + 1] == '(') {
                if (!copy_dollar_paren(s, &i, out, incomplete)) return 0;
                continue;
            }
            if (c == '$' && s[i + 1] == '{') {
                if (!copy_braces(s, &i, out, incomplete)) return 0;
                continue;
            }
            sb_putc(out, c);
            i++;
            continue;
        }

        if (is_word_break(c)) break;
        if (c == '&') {
            if (s[i + 1] == '&') break;
            if (s[i + 1] != '>' && !(i > 0 && s[i - 1] == '>')) break;
        }
        if (c == '\'') {
            sb_putc(out, c); *quoted = 1; sq = 1; i++; continue;
        }
        if (c == '"') {
            sb_putc(out, c); *quoted = 1; dq = 1; i++; continue;
        }
        if (c == '\\' && s[i + 1]) {
            if (s[i + 1] == '\n') { i += 2; continue; }
            sb_putc(out, c);
            sb_putc(out, s[i + 1]);
            *quoted = 1;
            i += 2;
            continue;
        }
        if (c == '$' && s[i + 1] == '(') {
            if (!copy_dollar_paren(s, &i, out, incomplete)) return 0;
            continue;
        }
        if (c == '$' && s[i + 1] == '{') {
            if (!copy_braces(s, &i, out, incomplete)) return 0;
            continue;
        }
        sb_putc(out, c);
        i++;
    }

    if (sq || dq) *incomplete = 1;
    *ip = i;
    return 1;
}

static int lex(const char *s, struct tokbuf *tb, int *incomplete)
{
    size_t i = 0;
    *incomplete = 0;

    while (s[i]) {
        char c = s[i];

        if (c == ' ' || c == '\t' || c == '\r') { i++; continue; }
        if (c == '\\' && s[i + 1] == '\n') { i += 2; continue; }
        if (c == '\n') { tb_add(tb, T_OP, "\n", 0); i++; continue; }
        if (c == '#') {
            while (s[i] && s[i] != '\n') i++;
            continue;
        }
        if (c == ';') { tb_add(tb, T_OP, ";", 0); i++; continue; }
        if (c == '&' && s[i + 1] == '&') {
            tb_add(tb, T_OP, "&&", 0); i += 2; continue;
        }
        if (c == '|' && s[i + 1] == '|') {
            tb_add(tb, T_OP, "||", 0); i += 2; continue;
        }
        if (c == '|') { tb_add(tb, T_OP, "|", 0); i++; continue; }
        if (c == '&' && s[i + 1] != '>') {
            tb_add(tb, T_OP, "&", 0); i++; continue;
        }

        struct sb b = {0};
        int quoted = 0;
        size_t start = i;
        if (!scan_word(s, &i, &b, &quoted, incomplete)) {
            xfree(b.s);
            return -1;
        }
        if (b.len == 0) {
            /* Не должно случаться, но защищаемся от зацикливания. */
            xfree(b.s);
            i = start + 1;
            continue;
        }
        tb_add(tb, T_WORD, b.s, quoted);
        xfree(b.s);
    }

    tb_add(tb, T_EOF, "", 0);
    return 0;
}

/* =========================================================================
 * AST
 * ========================================================================= */

enum node_type {
    N_LIST = 1,
    N_ANDOR,
    N_PIPE,
    N_SIMPLE,
    N_IF,
    N_WHILE,
    N_FOR
};

struct node {
    enum node_type type;
    int            background;
    union {
        struct { struct node **v; int n; } list;
        struct { struct node *left, *right; int op; } andor; /* 1: &&, 2: || */
        struct { struct node **v; int n; } pipe;
        struct { char *text; } simple;
        struct { struct node *cond, *then_body, *else_body; } ifn;
        struct { struct node *cond, *body; } whilen;
        struct { char *var; char **words; int nwords; int use_posargs;
                 struct node *body; } forn;
    } u;
};

static struct node *node_new(enum node_type type)
{
    struct node *n = calloc(1, sizeof(*n));
    if (!n) { fprintf(stderr, "yaitso: out of memory\n"); exit(1); }
    n->type = type;
    return n;
}

static void node_free(struct node *n);

static void list_append(struct node *list, struct node *item)
{
    list->u.list.v = xrealloc(list->u.list.v,
                              sizeof(struct node *) *
                              (size_t)(list->u.list.n + 1));
    list->u.list.v[list->u.list.n++] = item;
}

static void pipe_append(struct node *pipe, struct node *item)
{
    pipe->u.pipe.v = xrealloc(pipe->u.pipe.v,
                              sizeof(struct node *) *
                              (size_t)(pipe->u.pipe.n + 1));
    pipe->u.pipe.v[pipe->u.pipe.n++] = item;
}

static void node_free(struct node *n)
{
    if (!n) return;
    switch (n->type) {
    case N_LIST:
        for (int i = 0; i < n->u.list.n; i++) node_free(n->u.list.v[i]);
        xfree(n->u.list.v);
        break;
    case N_ANDOR:
        node_free(n->u.andor.left);
        node_free(n->u.andor.right);
        break;
    case N_PIPE:
        for (int i = 0; i < n->u.pipe.n; i++) node_free(n->u.pipe.v[i]);
        xfree(n->u.pipe.v);
        break;
    case N_SIMPLE:
        xfree(n->u.simple.text);
        break;
    case N_IF:
        node_free(n->u.ifn.cond);
        node_free(n->u.ifn.then_body);
        node_free(n->u.ifn.else_body);
        break;
    case N_WHILE:
        node_free(n->u.whilen.cond);
        node_free(n->u.whilen.body);
        break;
    case N_FOR:
        xfree(n->u.forn.var);
        for (int i = 0; i < n->u.forn.nwords; i++)
            xfree(n->u.forn.words[i]);
        xfree(n->u.forn.words);
        node_free(n->u.forn.body);
        break;
    }
    free(n);
}

/* =========================================================================
 * Парсер
 * ========================================================================= */

struct parser {
    struct token *toks;
    int           n;
    int           i;
    int           incomplete;
    char          err[256];
};

static struct token *peek(struct parser *p) { return &p->toks[p->i]; }

static int is_op(struct token *t, const char *s)
{
    return t->type == T_OP && !strcmp(t->text, s);
}

static int is_word(struct token *t, const char *s)
{
    return t->type == T_WORD && !t->quoted && !strcmp(t->text, s);
}

static void seterr(struct parser *p, const char *msg)
{
    if (!p->err[0]) snprintf(p->err, sizeof(p->err), "%s", msg);
}

static int is_stop(struct parser *p, const char **stop, int nstop)
{
    if (!stop) return 0;
    for (int i = 0; i < nstop; i++)
        if (is_word(peek(p), stop[i])) return 1;
    return 0;
}

static struct node *parse_list(struct parser *p, const char **stop, int nstop);
static struct node *parse_andor(struct parser *p, const char **stop, int nstop);
static struct node *parse_pipeline(struct parser *p, const char **stop, int nstop);
static struct node *parse_command(struct parser *p, const char **stop, int nstop);
static struct node *parse_if(struct parser *p);
static struct node *parse_while(struct parser *p);
static struct node *parse_for(struct parser *p);

static struct node *parse_simple(struct parser *p)
{
    struct sb b = {0};
    int nwords = 0;
    while (peek(p)->type == T_WORD) {
        if (nwords++) sb_putc(&b, ' ');
        sb_puts(&b, peek(p)->text);
        p->i++;
    }
    if (nwords == 0) { xfree(b.s); return NULL; }
    struct node *n = node_new(N_SIMPLE);
    n->u.simple.text = b.s ? b.s : xstrdup("");
    return n;
}

static struct node *parse_command(struct parser *p, const char **stop, int nstop)
{
    (void)stop; (void)nstop;
    if (is_word(peek(p), "if"))    return parse_if(p);
    if (is_word(peek(p), "while")) return parse_while(p);
    if (is_word(peek(p), "for"))   return parse_for(p);
    return parse_simple(p);
}

static struct node *parse_pipeline(struct parser *p, const char **stop, int nstop)
{
    struct node *first = parse_command(p, stop, nstop);
    if (!first) return NULL;
    if (!is_op(peek(p), "|")) return first;

    struct node *pipe = node_new(N_PIPE);
    pipe_append(pipe, first);
    while (is_op(peek(p), "|")) {
        p->i++;
        struct node *c = parse_command(p, stop, nstop);
        if (!c) { p->incomplete = 1; break; }
        pipe_append(pipe, c);
    }
    return pipe;
}

static struct node *parse_andor(struct parser *p, const char **stop, int nstop)
{
    struct node *left = parse_pipeline(p, stop, nstop);
    if (!left) return NULL;

    for (;;) {
        int op = 0;
        if (is_op(peek(p), "&&")) op = 1;
        else if (is_op(peek(p), "||")) op = 2;
        else break;
        p->i++;
        struct node *right = parse_pipeline(p, stop, nstop);
        if (!right) { p->incomplete = 1; break; }
        struct node *n = node_new(N_ANDOR);
        n->u.andor.left = left;
        n->u.andor.right = right;
        n->u.andor.op = op;
        left = n;
    }
    return left;
}

static struct node *parse_list(struct parser *p, const char **stop, int nstop)
{
    struct node *list = node_new(N_LIST);

    for (;;) {
        while (is_op(peek(p), ";") || is_op(peek(p), "\n")) p->i++;
        if (peek(p)->type == T_EOF) break;
        if (is_stop(p, stop, nstop)) break;

        struct node *item = parse_andor(p, stop, nstop);
        if (!item) break;

        if (is_op(peek(p), "&")) {
            item->background = 1;
            p->i++;
        }
        list_append(list, item);

        if (is_op(peek(p), ";") || is_op(peek(p), "\n")) {
            p->i++;
            continue;
        }
        if (peek(p)->type == T_EOF) break;
        if (is_stop(p, stop, nstop)) break;
        break;
    }

    if (list->u.list.n == 0) {
        node_free(list);
        return NULL;
    }
    return list;
}

static struct node *parse_if(struct parser *p)
{
    const char *then_stop[] = { "then" };
    const char *body_stop[] = { "elif", "else", "fi" };

    p->i++; /* if */
    struct node *cond = parse_list(p, then_stop, 1);
    if (!is_word(peek(p), "then")) {
        if (peek(p)->type == T_EOF) p->incomplete = 1;
        else seterr(p, "if: ожидалось then");
        node_free(cond);
        return NULL;
    }
    if (!cond) {
        seterr(p, "if: пустое условие");
        return NULL;
    }
    p->i++;

    struct node *then_body = parse_list(p, body_stop, 3);
    struct node *root = node_new(N_IF);
    root->u.ifn.cond = cond;
    root->u.ifn.then_body = then_body;
    struct node *cur = root;

    while (is_word(peek(p), "elif")) {
        p->i++;
        struct node *c2 = parse_list(p, then_stop, 1);
        if (!is_word(peek(p), "then")) {
            if (peek(p)->type == T_EOF) p->incomplete = 1;
            else seterr(p, "elif: ожидалось then");
            node_free(c2);
            node_free(root);
            return NULL;
        }
        p->i++;
        struct node *b2 = parse_list(p, body_stop, 3);
        struct node *n2 = node_new(N_IF);
        n2->u.ifn.cond = c2;
        n2->u.ifn.then_body = b2;
        cur->u.ifn.else_body = n2;
        cur = n2;
    }

    if (is_word(peek(p), "else")) {
        p->i++;
        const char *fi_stop[] = { "fi" };
        cur->u.ifn.else_body = parse_list(p, fi_stop, 1);
    }

    if (!is_word(peek(p), "fi")) {
        if (peek(p)->type == T_EOF) p->incomplete = 1;
        else seterr(p, "if: ожидалось fi");
        node_free(root);
        return NULL;
    }
    p->i++;
    return root;
}

static struct node *parse_while(struct parser *p)
{
    const char *do_stop[] = { "do" };
    const char *done_stop[] = { "done" };

    p->i++; /* while */
    struct node *cond = parse_list(p, do_stop, 1);
    if (!is_word(peek(p), "do")) {
        if (peek(p)->type == T_EOF) p->incomplete = 1;
        else seterr(p, "while: ожидалось do");
        node_free(cond);
        return NULL;
    }
    if (!cond) {
        seterr(p, "while: пустое условие");
        return NULL;
    }
    p->i++;
    struct node *body = parse_list(p, done_stop, 1);
    if (!is_word(peek(p), "done")) {
        if (peek(p)->type == T_EOF) p->incomplete = 1;
        else seterr(p, "while: ожидалось done");
        node_free(cond);
        node_free(body);
        return NULL;
    }
    p->i++;

    struct node *n = node_new(N_WHILE);
    n->u.whilen.cond = cond;
    n->u.whilen.body = body;
    return n;
}

static struct node *parse_for(struct parser *p)
{
    p->i++; /* for */
    if (peek(p)->type != T_WORD) {
        if (peek(p)->type == T_EOF) p->incomplete = 1;
        else seterr(p, "for: нужна переменная");
        return NULL;
    }
    char *var = xstrdup(peek(p)->text);
    p->i++;

    char **words = NULL;
    int nwords = 0;
    int use_posargs = 0;

    if (is_word(peek(p), "in")) {
        p->i++;
        while (peek(p)->type == T_WORD) {
            words = xrealloc(words, sizeof(char *) * (size_t)(nwords + 1));
            words[nwords++] = xstrdup(peek(p)->text);
            p->i++;
        }
    } else {
        use_posargs = 1;
    }

    while (is_op(peek(p), ";") || is_op(peek(p), "\n")) p->i++;
    if (!is_word(peek(p), "do")) {
        if (peek(p)->type == T_EOF) p->incomplete = 1;
        else seterr(p, "for: ожидалось do");
        xfree(var);
        for (int i = 0; i < nwords; i++) xfree(words[i]);
        xfree(words);
        return NULL;
    }
    p->i++;

    const char *done_stop[] = { "done" };
    struct node *body = parse_list(p, done_stop, 1);
    if (!is_word(peek(p), "done")) {
        if (peek(p)->type == T_EOF) p->incomplete = 1;
        else seterr(p, "for: ожидалось done");
        xfree(var);
        for (int i = 0; i < nwords; i++) xfree(words[i]);
        xfree(words);
        node_free(body);
        return NULL;
    }
    p->i++;

    struct node *n = node_new(N_FOR);
    n->u.forn.var = var;
    n->u.forn.words = words;
    n->u.forn.nwords = nwords;
    n->u.forn.use_posargs = use_posargs;
    n->u.forn.body = body;
    return n;
}

/* =========================================================================
 * Heredoc
 * ========================================================================= */

struct heredoc_spec {
    size_t start;      /* позиция '<<' */
    size_t end;        /* позиция после разделителя */
    char  *delim;
    int    strip_tabs;
    int    quoted;
};

struct heredoc_list {
    struct heredoc_spec *v;
    int n;
};

struct temp_list {
    char **v;
    int n;
};

static void temp_add(struct temp_list *t, const char *path)
{
    if (!t) return;
    t->v = xrealloc(t->v, sizeof(char *) * (size_t)(t->n + 1));
    t->v[t->n++] = xstrdup(path);
}

static void temp_cleanup(struct temp_list *t)
{
    if (!t) return;
    for (int i = 0; i < t->n; i++) {
        unlink(t->v[i]);
        xfree(t->v[i]);
    }
    xfree(t->v);
    t->v = NULL;
    t->n = 0;
}

/* Тела heredoc храним в памяти и разворачиваем переменные только в
 * момент выполнения команды: до этого присваивания ещё не сделаны. */
struct heredoc_pending {
    char *path;
    char *body;
    int   quoted;
};

static struct heredoc_pending *g_pending;
static int g_pending_n;

static void pending_add(const char *path, const char *body, int quoted)
{
    g_pending = xrealloc(g_pending, sizeof(struct heredoc_pending) *
                                    (size_t)(g_pending_n + 1));
    g_pending[g_pending_n].path = xstrdup(path);
    g_pending[g_pending_n].body = xstrdup(body);
    g_pending[g_pending_n].quoted = quoted;
    g_pending_n++;
}

static void pending_cleanup_from(int start)
{
    if (start < 0) start = 0;
    for (int i = start; i < g_pending_n; i++) {
        unlink(g_pending[i].path);
        xfree(g_pending[i].path);
        xfree(g_pending[i].body);
    }
    if (start < g_pending_n) g_pending_n = start;
}

/* Перезаписывает временный файл heredoc актуальным значением. */
static void heredoc_materialize(struct yaitso_ctx *c, const char *cmdtext)
{
    if (!cmdtext) return;
    for (int i = 0; i < g_pending_n; i++) {
        if (!strstr(cmdtext, g_pending[i].path)) continue;
        char *exp = NULL;
        const char *body = g_pending[i].body;
        if (!g_pending[i].quoted && c) {
            exp = expand_heredoc(c, body, NULL);
            if (exp) body = exp;
        }
        int fd = open(g_pending[i].path, O_WRONLY | O_TRUNC);
        if (fd >= 0) {
            size_t len = strlen(body), off = 0;
            while (off < len) {
                ssize_t w = write(fd, body + off, len - off);
                if (w <= 0) break;
                off += (size_t)w;
            }
            close(fd);
        }
        xfree(exp);
    }
}

static void heredoc_list_free(struct heredoc_list *hl)
{
    for (int i = 0; i < hl->n; i++) xfree(hl->v[i].delim);
    xfree(hl->v);
    hl->v = NULL;
    hl->n = 0;
}

/* Пропускает $() при поиске heredoc в строке. */
static int skip_paren(const char *s, size_t *ip)
{
    size_t i = *ip;
    int depth = 1;
    i += 2;
    while (s[i]) {
        if (s[i] == '\\' && s[i + 1]) { i += 2; continue; }
        if (s[i] == '\'') {
            i++;
            while (s[i] && s[i] != '\'') i++;
            if (s[i]) i++;
            continue;
        }
        if (s[i] == '"') {
            i++;
            while (s[i]) {
                if (s[i] == '\\' && s[i + 1]) { i += 2; continue; }
                if (s[i] == '$' && s[i + 1] == '(') {
                    if (!skip_paren(s, &i)) return 0;
                    continue;
                }
                if (s[i] == '"') { i++; break; }
                i++;
            }
            continue;
        }
        if (s[i] == '$' && s[i + 1] == '(') { depth++; i += 2; continue; }
        if (s[i] == '(') { depth++; i++; continue; }
        if (s[i] == ')') {
            depth--;
            i++;
            if (depth == 0) { *ip = i; return 1; }
            continue;
        }
        i++;
    }
    return 0;
}

/* Ищет <<, <<- и разделители в одной строке. */
static int find_heredocs(const char *s, size_t len, struct heredoc_list *hl,
                         int *incomplete)
{
    int sq = 0, dq = 0;
    size_t i = 0;
    while (i < len) {
        char c = s[i];
        if (sq) {
            if (c == '\'') sq = 0;
            i++;
            continue;
        }
        if (dq) {
            if (c == '\\' && i + 1 < len) { i += 2; continue; }
            if (c == '"') dq = 0;
            i++;
            continue;
        }
        if (c == '\'') { sq = 1; i++; continue; }
        if (c == '"')  { dq = 1; i++; continue; }
        if (c == '\\' && i + 1 < len) { i += 2; continue; }
        if (c == '$' && i + 1 < len && s[i + 1] == '(') {
            if (!skip_paren(s, &i)) { *incomplete = 1; return -1; }
            continue;
        }
        if (c == '<' && i + 1 < len && s[i + 1] == '<') {
            size_t start = i;
            i += 2;
            int strip = 0;
            if (i < len && s[i] == '-') { strip = 1; i++; }
            while (i < len && (s[i] == ' ' || s[i] == '\t')) i++;

            struct sb word = {0};
            int quoted = 0;
            while (i < len) {
                char wc = s[i];
                if (wc == ' ' || wc == '\t' || wc == '\n' ||
                    wc == ';' || wc == '|' || wc == '&' ||
                    wc == '<' || wc == '>') break;
                if (wc == '\'') {
                    quoted = 1;
                    i++;
                    while (i < len && s[i] != '\'') sb_putc(&word, s[i++]);
                    if (i < len) i++;
                    continue;
                }
                if (wc == '"') {
                    quoted = 1;
                    i++;
                    while (i < len && s[i] != '"') {
                        if (s[i] == '\\' && i + 1 < len) i++;
                        sb_putc(&word, s[i++]);
                    }
                    if (i < len) i++;
                    continue;
                }
                if (wc == '\\' && i + 1 < len) {
                    quoted = 1;
                    i++;
                    sb_putc(&word, s[i++]);
                    continue;
                }
                sb_putc(&word, wc);
                i++;
            }

            if (word.len == 0) {
                xfree(word.s);
                *incomplete = 1;
                return -1;
            }

            hl->v = xrealloc(hl->v, sizeof(struct heredoc_spec) *
                            (size_t)(hl->n + 1));
            hl->v[hl->n].start = start;
            hl->v[hl->n].end = i;
            hl->v[hl->n].delim = word.s;
            hl->v[hl->n].strip_tabs = strip;
            hl->v[hl->n].quoted = quoted;
            hl->n++;
            continue;
        }
        i++;
    }
    return 0;
}

static int line_matches_delim(const char *line, size_t len, const char *delim,
                              int strip_tabs)
{
    size_t i = 0;
    if (strip_tabs) {
        while (i < len && line[i] == '\t') i++;
    }
    size_t dl = strlen(delim);
    if (len - i != dl) return 0;
    return !memcmp(line + i, delim, dl);
}

static int write_temp_file(const char *body, size_t len, char **path_out)
{
    char tmpl[] = "/tmp/yaitso-heredoc-XXXXXX";
    int fd = mkstemp(tmpl);
    if (fd < 0) return -1;
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, body + off, len - off);
        if (w <= 0) { close(fd); unlink(tmpl); return -1; }
        off += (size_t)w;
    }
    close(fd);
    *path_out = xstrdup(tmpl);
    return 0;
}

/* Переписывает heredoc'и: <<EOF ... EOF -> < /tmp/yaitso-heredoc-XXXXXX.
 * dry != 0 — только проверка полноты и переписывание на /dev/null. */
static int preprocess_heredocs(struct yaitso_ctx *c, const char *input,
                               char **out, int dry, struct temp_list *temps,
                               int *incomplete)
{
    (void)c;
    *incomplete = 0;
    if (out) *out = NULL;

    struct sb result = {0};
    const char *p = input;

    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t line_len = nl ? (size_t)(nl - p) : strlen(p);

        struct heredoc_list hl = {0};
        if (find_heredocs(p, line_len, &hl, incomplete) != 0) {
            heredoc_list_free(&hl);
            xfree(result.s);
            return -1;
        }

        if (hl.n == 0) {
            sb_putn(&result, p, line_len);
            if (nl) { sb_putc(&result, '\n'); p = nl + 1; }
            else p += line_len;
            heredoc_list_free(&hl);
            continue;
        }

        /* Тело каждого heredoc начинается со следующей строки. */
        const char *bodyp = nl ? nl + 1 : p + line_len;
        char **bodies = xmalloc(sizeof(char *) * (size_t)hl.n);
        size_t *blens = xmalloc(sizeof(size_t) * (size_t)hl.n);

        for (int k = 0; k < hl.n; k++) {
            struct sb body = {0};
            int found = 0;
            while (*bodyp) {
                const char *bnl = strchr(bodyp, '\n');
                size_t blen = bnl ? (size_t)(bnl - bodyp) : strlen(bodyp);
                if (line_matches_delim(bodyp, blen, hl.v[k].delim,
                                       hl.v[k].strip_tabs)) {
                    found = 1;
                    bodyp = bnl ? bnl + 1 : bodyp + blen;
                    break;
                }
                size_t off = 0;
                if (hl.v[k].strip_tabs) {
                    while (off < blen && bodyp[off] == '\t') off++;
                }
                sb_putn(&body, bodyp + off, blen - off);
                sb_putc(&body, '\n');
                bodyp = bnl ? bnl + 1 : bodyp + blen;
            }
            if (!found) {
                *incomplete = 1;
                for (int j = 0; j < k; j++) xfree(bodies[j]);
                xfree(bodies);
                xfree(blens);
                xfree(body.s);
                heredoc_list_free(&hl);
                xfree(result.s);
                return -1;
            }
            bodies[k] = body.s ? body.s : xstrdup("");
            blens[k] = body.len;
        }

        /* Собираем строку команды с заменами. */
        size_t pos = 0;
        for (int k = 0; k < hl.n; k++) {
            sb_putn(&result, p + pos, hl.v[k].start - pos);
            char *path = NULL;
            if (dry) {
                path = xstrdup("/dev/null");
            } else {
                char *body = bodies[k];
                if (write_temp_file(body, blens[k], &path) != 0) {
                    xfree(body);
                    for (int j = 0; j < hl.n; j++) xfree(bodies[j]);
                    xfree(bodies);
                    xfree(blens);
                    heredoc_list_free(&hl);
                    xfree(result.s);
                    return -1;
                }
                temp_add(temps, path);
                pending_add(path, body, hl.v[k].quoted);
                xfree(body);
                bodies[k] = NULL;
            }
            sb_putc(&result, '<');
            sb_putc(&result, ' ');
            sb_puts(&result, path);
            xfree(path);
            pos = hl.v[k].end;
        }
        sb_putn(&result, p + pos, line_len - pos);
        sb_putc(&result, '\n');

        for (int k = 0; k < hl.n; k++) xfree(bodies[k]);
        xfree(bodies);
        xfree(blens);
        heredoc_list_free(&hl);
        p = bodyp;
    }

    if (out) *out = result.s ? result.s : xstrdup("");
    else xfree(result.s);
    return 0;
}

/* =========================================================================
 * Выполнение
 * ========================================================================= */

/* Применяет alias к первому слову команды. */
static char *apply_alias(struct yaitso_ctx *c, const char *text)
{
    char *cur = xstrdup(text);
    for (int pass = 0; pass < 8; pass++) {
        const char *p = cur;
        while (*p == ' ' || *p == '\t') p++;
        const char *st = p;
        int quoted = 0, sq = 0, dq = 0;
        while (*p) {
            char ch = *p;
            if (sq) { if (ch == '\'') sq = 0; p++; continue; }
            if (dq) {
                if (ch == '\\' && p[1]) { p += 2; continue; }
                if (ch == '"') dq = 0;
                p++;
                continue;
            }
            if (ch == '\'') { quoted = 1; sq = 1; p++; continue; }
            if (ch == '"')  { quoted = 1; dq = 1; p++; continue; }
            if (ch == '\\' && p[1]) { quoted = 1; p += 2; continue; }
            if (ch == ' ' || ch == '\t') break;
            p++;
        }
        if (p == st || quoted) break;
        size_t nl = (size_t)(p - st);
        if (nl >= 128) break;
        char name[128];
        memcpy(name, st, nl);
        name[nl] = 0;
        const char *av = alias_get(c, name);
        if (!av) break;

        size_t al = strlen(av), rest = strlen(p);
        char *n = xmalloc(al + rest + 2);
        memcpy(n, av, al);
        n[al] = ' ';
        memcpy(n + al + 1, p, rest + 1);
        xfree(cur);
        cur = n;
    }
    return cur;
}

static int exec_node(struct yaitso_ctx *c, struct node *n);

/* break/continue: сколько уровней циклов осталось прервать, и текущая
 * глубина вложенности циклов (вне цикла break/continue — обычная команда). */
static int g_break_n;
static int g_continue_n;
static int g_loop_depth;

/* Вызывается после тела цикла: 1 — прервать цикл (break), 2 — следующая
 * итерация (continue), 0 — обычное продолжение. Уровни уменьшаются здесь,
 * поэтому при break/continue N внутренний цикл тоже завершает итерацию, а
 * флаг остаётся для внешних циклов. */
static int loop_check(void)
{
    if (g_break_n > 0) { g_break_n--; return 1; }
    if (g_continue_n > 0) { g_continue_n--; return 2; }
    return 0;
}

/* Распознаёт простое «break [N]» / «continue [N]» без кавычек и
 * перенаправлений. which: 1 — break, 2 — continue. */
static int loop_control(const char *text, int *which, int *levels)
{
    while (*text == ' ' || *text == '\t') text++;
    const char *kw;
    int w;
    if (!strncmp(text, "break", 5)) { kw = text + 5; w = 1; }
    else if (!strncmp(text, "continue", 8)) { kw = text + 8; w = 2; }
    else return 0;
    if (*kw && *kw != ' ' && *kw != '\t') return 0;

    long n = 1;
    if (*kw) {
        char *end = NULL;
        n = strtol(kw, &end, 10);
        if (end == kw || n < 1 || n > 1000) return 0;
        while (*end == ' ' || *end == '\t') end++;
        if (*end) return 0;
    }
    *which = w;
    *levels = (int)n;
    return g_loop_depth > 0 ? 1 : -1;
}

static int exec_simple(struct yaitso_ctx *c, const char *text, int bg)
{
    if (!text || !*text) return 0;
    char *aliased = apply_alias(c, text);

    if (!bg) {
        int which = 0, levels = 0;
        int lc = loop_control(aliased, &which, &levels);
        if (lc > 0) {
            if (which == 1) g_break_n = levels;
            else g_continue_n = levels;
            xfree(aliased);
            return 0;
        }
        if (lc < 0) {
            fprintf(stderr, "yaitso: %s: только внутри цикла\n",
                    which == 1 ? "break" : "continue");
            xfree(aliased);
            return 1;
        }
    }

    heredoc_materialize(c, aliased);
    char *stages[1] = { aliased };
    int rc = exec_pipeline(c, stages, 1, NULL, NULL, 0, NULL, 0, bg);
    xfree(aliased);
    return rc;
}

static int exec_pipe_node(struct yaitso_ctx *c, struct node *n)
{
    int cnt = n->u.pipe.n;
    char **stages = xmalloc(sizeof(char *) * (size_t)cnt);
    int rc = 0;

    for (int i = 0; i < cnt; i++) {
        struct node *ch = n->u.pipe.v[i];
        if (ch->type != N_SIMPLE) {
            fprintf(stderr, "yaitso: составные команды в конвейере "
                            "пока не поддерживаются\n");
            xfree(stages);
            return 1;
        }
        stages[i] = apply_alias(c, ch->u.simple.text);
        heredoc_materialize(c, stages[i]);
    }

    rc = exec_pipeline(c, stages, cnt, NULL, NULL, 0, NULL, 0,
                       n->background);
    for (int i = 0; i < cnt; i++) xfree(stages[i]);
    xfree(stages);
    return rc;
}

static int exec_bg_node(struct yaitso_ctx *c, struct node *n)
{
    pid_t pid = fork();
    if (pid < 0) { perror("yaitso: fork"); return 1; }
    if (pid == 0) {
        setpgid(0, 0);
        signal(SIGINT,  SIG_DFL);
        signal(SIGQUIT, SIG_DFL);
        signal(SIGTSTP, SIG_DFL);
        signal(SIGTTIN, SIG_DFL);
        signal(SIGTTOU, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        signal(SIGCHLD, SIG_DFL);
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) { dup2(devnull, 0); close(devnull); }
        int rc = exec_node(c, n);
        fflush(NULL);
        _exit(rc & 0xff);
    }
    setpgid(pid, pid);
    int jid = jobs_add(c, pid, "(compound)");
    if (jid > 0) printf("[%d] %d\n", jid, (int)pid);
    return 0;
}

static int exec_for(struct yaitso_ctx *c, struct node *n)
{
    int rc = 0;
    int nwords = n->u.forn.nwords;
    int use_pos = n->u.forn.use_posargs;
    int brk = 0;

    g_loop_depth++;
    if (use_pos) {
        for (int i = 1; i < c->posargc && !brk; i++) {
            if (c->should_exit) break;
            env_set(c, n->u.forn.var, c->posargs[i]);
            rc = exec_node(c, n->u.forn.body);
            if (loop_check() == 1) brk = 1;
        }
        g_loop_depth--;
        return rc;
    }

    for (int i = 0; i < nwords && !brk; i++) {
        if (c->should_exit) break;
        char *exp = expand_vars(c, n->u.forn.words[i], NULL);
        char **w = NULL;
        int wn = 0;
        split_words(exp, &w, &wn);
        xfree(exp);
        for (int j = 0; j < wn; j++) {
            if (c->should_exit) break;
            env_set(c, n->u.forn.var, w[j]);
            rc = exec_node(c, n->u.forn.body);
            if (loop_check() == 1) { brk = 1; break; }
        }
        for (int j = 0; j < wn; j++) xfree(w[j]);
        xfree(w);
    }
    g_loop_depth--;
    return rc;
}

static int exec_node(struct yaitso_ctx *c, struct node *n)
{
    if (!n) return 0;
    int rc = 0;

    switch (n->type) {
    case N_SIMPLE:
        rc = exec_simple(c, n->u.simple.text, n->background);
        break;
    case N_PIPE:
        rc = exec_pipe_node(c, n);
        break;
    case N_LIST:
        for (int i = 0; i < n->u.list.n; i++) {
            if (c->should_exit) break;
            if (g_break_n > 0 || g_continue_n > 0) break;
            struct node *item = n->u.list.v[i];
            if (item->background && item->type != N_SIMPLE &&
                item->type != N_PIPE)
                rc = exec_bg_node(c, item);
            else
                rc = exec_node(c, item);
        }
        break;
    case N_ANDOR:
        rc = exec_node(c, n->u.andor.left);
        if (g_break_n > 0 || g_continue_n > 0) break;
        if (n->u.andor.op == 1 && rc == 0)
            rc = exec_node(c, n->u.andor.right);
        else if (n->u.andor.op == 2 && rc != 0)
            rc = exec_node(c, n->u.andor.right);
        break;
    case N_IF:
        rc = exec_node(c, n->u.ifn.cond);
        if (rc == 0) {
            if (n->u.ifn.then_body)
                rc = exec_node(c, n->u.ifn.then_body);
            else rc = 0;
        } else {
            if (n->u.ifn.else_body)
                rc = exec_node(c, n->u.ifn.else_body);
            else rc = 0;
        }
        break;
    case N_WHILE:
        rc = 0;
        g_loop_depth++;
        for (;;) {
            if (c->should_exit) break;
            int cond = exec_node(c, n->u.whilen.cond);
            if (cond != 0) break;
            if (n->u.whilen.body)
                rc = exec_node(c, n->u.whilen.body);
            else rc = 0;
            int lc = loop_check();
            if (lc == 1) break;
        }
        g_loop_depth--;
        break;
    case N_FOR:
        rc = exec_for(c, n);
        break;
    }

    c->last_status = rc;
    return rc;
}

static int parse_and_execute(struct yaitso_ctx *c, const char *input,
                             int *incomplete, char *err, size_t errlen)
{
    *incomplete = 0;
    if (err && errlen) err[0] = 0;

    char *prepared = NULL;
    struct temp_list temps = {0};
    int pending_start = g_pending_n;

    if (preprocess_heredocs(c, input, &prepared, 0, &temps, incomplete) != 0) {
        temp_cleanup(&temps);
        pending_cleanup_from(pending_start);
        xfree(prepared);
        if (err && errlen && !*incomplete)
            snprintf(err, errlen, "ошибка в heredoc");
        return -1;
    }

    struct tokbuf tb = {0};
    if (lex(prepared, &tb, incomplete) != 0) {
        tb_free(&tb);
        temp_cleanup(&temps);
        pending_cleanup_from(pending_start);
        xfree(prepared);
        return -1;
    }

    if (*incomplete) {
        tb_free(&tb);
        temp_cleanup(&temps);
        pending_cleanup_from(pending_start);
        xfree(prepared);
        return -1;
    }

    struct parser p = { tb.v, tb.n, 0, 0, "" };
    struct node *root = parse_list(&p, NULL, 0);

    if (p.incomplete) {
        *incomplete = 1;
        node_free(root);
        tb_free(&tb);
        temp_cleanup(&temps);
        pending_cleanup_from(pending_start);
        xfree(prepared);
        return -1;
    }
    if (p.err[0]) {
        if (err && errlen) snprintf(err, errlen, "%s", p.err);
        node_free(root);
        tb_free(&tb);
        temp_cleanup(&temps);
        pending_cleanup_from(pending_start);
        xfree(prepared);
        return -1;
    }
    if (peek(&p)->type != T_EOF) {
        if (err && errlen)
            snprintf(err, errlen, "неожиданный токен '%s'",
                     peek(&p)->text);
        node_free(root);
        tb_free(&tb);
        temp_cleanup(&temps);
        pending_cleanup_from(pending_start);
        xfree(prepared);
        return -1;
    }

    int rc = root ? exec_node(c, root) : 0;

    node_free(root);
    tb_free(&tb);
    temp_cleanup(&temps);
    xfree(prepared);
    c->last_status = rc;
    return rc;
}

int exec_string(struct yaitso_ctx *c, const char *input)
{
    if (!input) return 0;
    int incomplete = 0;
    char err[256];
    int rc = parse_and_execute(c, input, &incomplete, err, sizeof(err));
    if (rc < 0) {
        if (incomplete)
            fprintf(stderr, "yaitso: незавершённая команда\n");
        else if (err[0])
            fprintf(stderr, "yaitso: %s\n", err);
        return 1;
    }
    return rc;
}

int shell_input_complete(struct yaitso_ctx *c, const char *input,
                         int *syntax_error)
{
    (void)c;
    if (syntax_error) *syntax_error = 0;
    if (!input) return 1;

    int incomplete = 0;
    char *prepared = NULL;
    if (preprocess_heredocs(NULL, input, &prepared, 1, NULL, &incomplete) != 0) {
        xfree(prepared);
        if (incomplete) return 0;
        if (syntax_error) *syntax_error = 1;
        return -1;
    }

    struct tokbuf tb = {0};
    if (lex(prepared, &tb, &incomplete) != 0) {
        tb_free(&tb);
        xfree(prepared);
        if (incomplete) return 0;
        if (syntax_error) *syntax_error = 1;
        return -1;
    }
    if (incomplete) {
        tb_free(&tb);
        xfree(prepared);
        return 0;
    }

    struct parser p = { tb.v, tb.n, 0, 0, "" };
    struct node *root = parse_list(&p, NULL, 0);
    int result = 1;
    if (p.incomplete) result = 0;
    else if (p.err[0] || peek(&p)->type != T_EOF) {
        if (syntax_error) *syntax_error = 1;
        result = -1;
    }
    node_free(root);
    tb_free(&tb);
    xfree(prepared);
    return result;
}
