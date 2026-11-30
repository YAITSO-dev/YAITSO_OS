#define _GNU_SOURCE
#include "yaitso.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <errno.h>
#include <ctype.h>

/* NAME=значение — присваивание переменной, а не команда. */
static int is_assign_word(const char *w)
{
    if (!w || !*w) return 0;
    if (!(isalpha((unsigned char)w[0]) || w[0] == '_')) return 0;
    const char *p = w;
    while (*p && *p != '=') {
        if (!(isalnum((unsigned char)*p) || *p == '_')) return 0;
        p++;
    }
    return *p == '=';
}

static int run_argv(struct yaitso_ctx *c, char *const argv[],
                    const char *infile, const char *outfile, int append,
                    const char *errfile, int errappend, int bg,
                    pid_t *out_pid)
{
    pid_t pid = fork();
    if (pid < 0) { perror("yaitso: fork"); return -1; }
    if (pid == 0) {
        if (bg) setpgid(0, 0);
        else    setpgid(0, 0);

        signal(SIGINT,  SIG_DFL);
        signal(SIGQUIT, SIG_DFL);
        signal(SIGTSTP, SIG_DFL);
        signal(SIGTTIN, SIG_DFL);
        signal(SIGTTOU, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        signal(SIGCHLD, SIG_DFL);

        if (bg) {
            int devnull = open("/dev/null", O_RDONLY);
            if (devnull >= 0) { dup2(devnull, 0); close(devnull); }
        } else if (infile) {
            int fd = open(infile, O_RDONLY);
            if (fd < 0) { perror(infile); _exit(127); }
            dup2(fd, 0); close(fd);
        }

        if (outfile && !*outfile) {
            /* 1>&2 — stdout туда же, куда stderr. */
            dup2(2, 1);
        } else if (outfile) {
            int flags = O_WRONLY | O_CREAT | (append ? O_APPEND : O_TRUNC);
            int fd = open(outfile, flags, 0644);
            if (fd < 0) { perror(outfile); _exit(127); }
            dup2(fd, 1); close(fd);
        }

        if (errfile && !*errfile) {
            /* 2>&1 — stderr туда же, куда stdout. */
            dup2(1, 2);
        } else if (errfile) {
            int flags = O_WRONLY | O_CREAT | (errappend ? O_APPEND : O_TRUNC);
            int fd = open(errfile, flags, 0644);
            if (fd < 0) { perror(errfile); _exit(127); }
            dup2(fd, 2); close(fd);
        }

        char **envp = env_array(c);
        execvpe(argv[0], argv, envp);
        int e = errno;
        fprintf(stderr, "yaitso: %s: %s\n", argv[0], strerror(e));
        _exit(e == ENOENT ? 127 : 126);
    }
    setpgid(pid, pid);
    if (out_pid) *out_pid = pid;
    return 0;
}

/* p указывает на '('; возвращает позицию после парной ')'. */
static const char *skip_balanced_paren(const char *p)
{
    int depth = 0;
    while (*p) {
        char c = *p;
        if (c == '\\' && p[1]) { p += 2; continue; }
        if (c == '\'') {
            p++;
            while (*p && *p != '\'') p++;
            if (*p) p++;
            continue;
        }
        if (c == '"') {
            p++;
            while (*p) {
                if (*p == '\\' && p[1]) { p += 2; continue; }
                if (*p == '"') { p++; break; }
                p++;
            }
            continue;
        }
        if (c == '(') { depth++; p++; continue; }
        if (c == ')') {
            depth--;
            p++;
            if (depth == 0) return p;
            continue;
        }
        p++;
    }
    return p;
}

/* Убирает кавычки и экранирование, не разбивая значение на слова:
 * так присваивание сохраняет пробелы и переводы строк. */
static char *unquote_value(const char *s)
{
    size_t cap = strlen(s) + 1, len = 0;
    char *out = xmalloc(cap);
    int sq = 0, dq = 0;
    for (const char *p = s; *p; ) {
        char c = *p;
        if (sq) {
            if (c == '\'') sq = 0;
            else out[len++] = c;
            p++;
            continue;
        }
        if (dq) {
            if (c == '"') { dq = 0; p++; continue; }
            if (c == '\\' && p[1] &&
                (p[1] == '"' || p[1] == '\\' || p[1] == '$' || p[1] == '`')) {
                out[len++] = p[1];
                p += 2;
                continue;
            }
            out[len++] = c;
            p++;
            continue;
        }
        if (c == '\'') { sq = 1; p++; continue; }
        if (c == '"')  { dq = 1; p++; continue; }
        if (c == '\\' && p[1]) { out[len++] = p[1]; p += 2; continue; }
        out[len++] = c;
        p++;
    }
    out[len] = 0;
    return out;
}

/* Вынимает ведущие NAME=value из текста команды, применяет их и
 * возвращает остаток (саму команду). */
static char *extract_assignments(struct yaitso_ctx *c, const char *s)
{
    const char *p = s;
    for (;;) {
        while (*p == ' ' || *p == '\t' || *p == '\n') p++;
        const char *name = p;
        if (!(isalpha((unsigned char)*p) || *p == '_')) break;
        p++;
        while (isalnum((unsigned char)*p) || *p == '_') p++;
        if (*p != '=') { p = name; break; }
        size_t nlen = (size_t)(p - name);
        p++; /* '=' */

        const char *vstart = p;
        int sq = 0, dq = 0;
        while (*p) {
            char ch = *p;
            if (sq) { if (ch == '\'') sq = 0; p++; continue; }
            if (dq) {
                if (ch == '\\' && p[1]) { p += 2; continue; }
                if (ch == '"') dq = 0;
                p++;
                continue;
            }
            if (ch == '\'') { sq = 1; p++; continue; }
            if (ch == '"')  { dq = 1; p++; continue; }
            if (ch == '\\' && p[1]) { p += 2; continue; }
            if (ch == '$' && p[1] == '(') {
                p = skip_balanced_paren(p + 1);
                continue;
            }
            if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r') break;
            p++;
        }

        char *raw = xstrndup(vstart, (size_t)(p - vstart));
        char *exp = expand_vars(c, raw, NULL);
        char *val = unquote_value(exp);
        char key[256];
        if (nlen >= sizeof(key)) nlen = sizeof(key) - 1;
        memcpy(key, name, nlen);
        key[nlen] = 0;
        env_set(c, key, val);
        xfree(raw);
        xfree(exp);
        xfree(val);
    }
    return xstrdup(p);
}

int exec_pipeline(struct yaitso_ctx *c, char *const *stages, int nstages,
                  const char *infile, const char *outfile, int append,
                  const char *errfile, int errappend, int bg)
{
    if (nstages <= 0) return 0;
    if (nstages == 1) {
        char *clean = NULL;
        char *in_ = NULL, *out_ = NULL, *err_ = NULL;
        int app = 0, errapp = 0;
        parse_redirect(stages[0], &clean, &in_, &out_, &app, &err_, &errapp);
        const char *fin  = infile  ? infile  : in_;
        const char *fout = outfile ? outfile : out_;
        const char *ferr = errfile ? errfile : err_;
        int fapp = append  ? 1 : app;
        int feapp = errappend ? 1 : errapp;

        char *cmdtext = extract_assignments(c, clean);
        xfree(clean);
        char *expanded = expand_vars(c, cmdtext, NULL);
        xfree(cmdtext);
        char **argv = NULL;
        int argc = 0;
        split_words(expanded, &argv, &argc);
        xfree(expanded);

        if (argc == 0) {
            for (int i = 0; i < argc; i++) xfree(argv[i]);
            xfree(argv);
            xfree(in_); xfree(out_); xfree(err_);
            return 0;
        }

        /* Ведущие NAME=value задают переменные. Если кроме них ничего
         * нет — это просто присваивание. */
        int first_cmd = 0;
        while (first_cmd < argc && is_assign_word(argv[first_cmd])) {
            char *eq = strchr(argv[first_cmd], '=');
            *eq = 0;
            env_set(c, argv[first_cmd], eq + 1);
            *eq = '=';
            first_cmd++;
        }
        if (first_cmd == argc) {
            for (int i = 0; i < argc; i++) xfree(argv[i]);
            xfree(argv);
            xfree(in_); xfree(out_); xfree(err_);
            c->last_status = 0;
            return 0;
        }

        char **final = xmalloc(sizeof(char *) * 256);
        int fn = 0;
        for (int i = first_cmd; i < argc; i++) {
            char **g = NULL;
            int gn = 0;
            glob_expand(argv[i], &g, &gn);
            if (gn > 0) {
                for (int j = 0; j < gn; j++) {
                    if (fn < 255) final[fn++] = g[j];
                    else xfree(g[j]);
                }
                xfree(g);
            } else {
                if (fn < 255) final[fn++] = xstrdup(argv[i]);
            }
            xfree(argv[i]);
        }
        xfree(argv);
        final[fn] = NULL;

        /* Сначала попробовать builtin (export, cd, echo, ...)
           НО только если нет редиректов — иначе fork+exec применит их сам */
        if (fn > 0 && !bg && !fin && !fout && !ferr) {
            int brc = commands_run(c, fn, final);
            if (brc == 0) {
                int rc = c->last_status;
                for (int i = 0; i < fn; i++) xfree(final[i]);
                xfree(final);
                xfree(in_); xfree(out_); xfree(err_);
                return rc;
            }
        }

        pid_t pid = 0;
        run_argv(c, final, fin, fout, fapp, ferr, feapp, bg, &pid);

        if (bg) {
            int jid = jobs_add(c, pid, stages[0]);
            printf("[%d] %d\n", jid, (int)pid);
            for (int i = 0; i < fn; i++) xfree(final[i]);
            xfree(final);
            xfree(in_); xfree(out_); xfree(err_);
            return 0;
        }

        int st = 0;
        waitpid(pid, &st, 0);
        int code = WIFEXITED(st) ? WEXITSTATUS(st) : 128;
        c->last_status = code;

        for (int i = 0; i < fn; i++) xfree(final[i]);
        xfree(final);
        xfree(in_); xfree(out_); xfree(err_);
        return code;
    }

    int prev = -1;
    pid_t last_pid = 0;
    pid_t *pids = xmalloc(sizeof(pid_t) * (size_t)nstages);
    int npids = 0;
    for (int i = 0; i < nstages; i++) {
        int pipefd[2];
        int is_last = (i == nstages - 1);
        if (!is_last && pipe(pipefd) < 0) { perror("pipe"); return 1; }

        char *clean = NULL;
        char *in_ = NULL, *out_ = NULL, *err_ = NULL;
        int app = 0, errapp = 0;
        parse_redirect(stages[i], &clean, &in_, &out_, &app, &err_, &errapp);

        char *expanded = expand_vars(c, clean, NULL);
        xfree(clean);
        char **argv = NULL;
        int argc = 0;
        split_words(expanded, &argv, &argc);
        xfree(expanded);

        char **final = xmalloc(sizeof(char *) * 256);
        int fn = 0;
        for (int j = 0; j < argc; j++) {
            char **g = NULL;
            int gn = 0;
            glob_expand(argv[j], &g, &gn);
            if (gn > 0) {
                for (int k = 0; k < gn; k++) {
                    if (fn < 255) final[fn++] = g[k];
                    else xfree(g[k]);
                }
                xfree(g);
            } else {
                if (fn < 255) final[fn++] = xstrdup(argv[j]);
            }
            xfree(argv[j]);
        }
        xfree(argv);
        final[fn] = NULL;

        if (fn == 0) {
            for (int k = 0; k < fn; k++) xfree(final[k]);
            xfree(final);
            xfree(in_); xfree(out_); xfree(err_);
            if (!is_last) { close(pipefd[0]); close(pipefd[1]); }
            continue;
        }

        pid_t pid = fork();
        if (pid < 0) { perror("fork"); return 1; }
        if (pid == 0) {
            setpgid(0, 0);
            signal(SIGINT,  SIG_DFL);
            signal(SIGQUIT, SIG_DFL);
            signal(SIGTSTP, SIG_DFL);
            signal(SIGTTIN, SIG_DFL);
            signal(SIGTTOU, SIG_DFL);
            signal(SIGTERM, SIG_DFL);
            signal(SIGCHLD, SIG_DFL);

            if (prev >= 0) { dup2(prev, 0); close(prev); }
            else if (infile || in_) {
                const char *f = infile ? infile : in_;
                int fd = open(f, O_RDONLY);
                if (fd < 0) { perror(f); _exit(127); }
                dup2(fd, 0); close(fd);
            } else if (bg) {
                int fd = open("/dev/null", O_RDONLY);
                if (fd >= 0) { dup2(fd, 0); close(fd); }
            }

            if (!is_last) {
                dup2(pipefd[1], 1);
                close(pipefd[0]);
                close(pipefd[1]);
            } else if (outfile || out_) {
                const char *f = outfile ? outfile : out_;
                if (!*f) {
                    dup2(2, 1);
                } else {
                    int fl = (append || app) ? O_APPEND : O_TRUNC;
                    int fd = open(f, O_WRONLY | O_CREAT | fl, 0644);
                    if (fd < 0) { perror(f); _exit(127); }
                    dup2(fd, 1); close(fd);
                }
            }

            const char *fe = errfile ? errfile : err_;
            if (fe && !*fe) {
                dup2(1, 2);
            } else if (fe) {
                int fl = (errappend || errapp) ? O_APPEND : O_TRUNC;
                int fd = open(fe, O_WRONLY | O_CREAT | fl, 0644);
                if (fd < 0) { perror(fe); _exit(127); }
                dup2(fd, 2); close(fd);
            }

            /* Встроенные команды тоже должны работать в конвейере. */
            if (commands_run(c, fn, final) == 0) {
                fflush(NULL);
                _exit(c->last_status);
            }

            char **envp = env_array(c);
            execvpe(final[0], final, envp);
            fprintf(stderr, "yaitso: %s: %s\n", final[0], strerror(errno));
            _exit(127);
        }
        setpgid(pid, pid);
        pids[npids++] = pid;

        if (prev >= 0) close(prev);
        if (!is_last) close(pipefd[1]);
        prev = is_last ? -1 : pipefd[0];
        last_pid = pid;

        for (int k = 0; k < fn; k++) xfree(final[k]);
        xfree(final);
        xfree(in_); xfree(out_); xfree(err_);
    }

    if (bg) {
        int jid = jobs_add(c, last_pid, stages[0]);
        printf("[%d] %d\n", jid, (int)last_pid);
        xfree(pids);
        return 0;
    }

    /* Ждём только процессы этого конвейера, не трогая фоновые задания. */
    int st = 0, last_st = 0;
    for (int i = 0; i < npids; i++) {
        int cur = 0;
        while (waitpid(pids[i], &cur, 0) < 0 && errno == EINTR) { }
        if (pids[i] == last_pid) last_st = cur;
    }
    xfree(pids);
    st = last_st;

    int code = WIFEXITED(st) ? WEXITSTATUS(st) : 128;
    c->last_status = code;
    return code;
}

int exec_line(struct yaitso_ctx *c, const char *line)
{
    return exec_string(c, line);
}
