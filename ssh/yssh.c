/*
 * yssh — небольшой нативный SSH-клиент Yaitso OS.
 *
 * Поддерживает:
 *   - curve25519-sha256 / curve25519-sha256@libssh.org
 *   - ключи хоста ssh-ed25519, rsa-sha2-256, rsa-sha2-512, ssh-rsa
 *   - шифры aes256-ctr / aes128-ctr, MAC hmac-sha2-256 / hmac-sha1
 *   - аутентификацию паролем и keyboard-interactive
 *   - PTY-сессию и выполнение команды
 *
 * Сборка: cc -O2 -o yssh yssh.c -lcrypto
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <termios.h>
#include <signal.h>
#include <time.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <netdb.h>
#include <pwd.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/param_build.h>

#ifndef YAITSO_VERSION
#define YAITSO_VERSION "0.4.0"
#endif

#define SSH_CLIENT_ID "SSH-2.0-Yaitso_" YAITSO_VERSION
#define MAX_PACKET    (256 * 1024)

enum {
    MSG_DISCONNECT = 1,
    MSG_IGNORE = 2,
    MSG_UNIMPLEMENTED = 3,
    MSG_DEBUG = 4,
    MSG_SERVICE_REQUEST = 5,
    MSG_SERVICE_ACCEPT = 6,
    MSG_EXT_INFO = 7,
    MSG_KEXINIT = 20,
    MSG_NEWKEYS = 21,
    MSG_KEX_ECDH_INIT = 30,
    MSG_KEX_ECDH_REPLY = 31,
    MSG_USERAUTH_REQUEST = 50,
    MSG_USERAUTH_FAILURE = 51,
    MSG_USERAUTH_SUCCESS = 52,
    MSG_USERAUTH_BANNER = 53,
    MSG_USERAUTH_INFO_REQUEST = 60,
    MSG_USERAUTH_INFO_RESPONSE = 61,
    MSG_GLOBAL_REQUEST = 80,
    MSG_REQUEST_SUCCESS = 81,
    MSG_REQUEST_FAILURE = 82,
    MSG_CHANNEL_OPEN = 90,
    MSG_CHANNEL_OPEN_CONFIRMATION = 91,
    MSG_CHANNEL_OPEN_FAILURE = 92,
    MSG_CHANNEL_WINDOW_ADJUST = 93,
    MSG_CHANNEL_DATA = 94,
    MSG_CHANNEL_EXTENDED_DATA = 95,
    MSG_CHANNEL_EOF = 96,
    MSG_CHANNEL_CLOSE = 97,
    MSG_CHANNEL_REQUEST = 98,
    MSG_CHANNEL_SUCCESS = 99,
    MSG_CHANNEL_FAILURE = 100
};

/* ------------------------------------------------------------- буферы */

struct buf {
    unsigned char *p;
    size_t len;
    size_t cap;
};

static void buf_reserve(struct buf *b, size_t extra)
{
    if (b->len + extra <= b->cap) return;
    size_t cap = b->cap ? b->cap : 128;
    while (b->len + extra > cap) cap *= 2;
    b->p = realloc(b->p, cap);
    if (!b->p) { fprintf(stderr, "yssh: нет памяти\n"); exit(1); }
    b->cap = cap;
}

static void buf_put(struct buf *b, const void *d, size_t n)
{
    buf_reserve(b, n);
    if (n) memcpy(b->p + b->len, d, n);
    b->len += n;
}

static void buf_u8(struct buf *b, uint8_t v) { buf_put(b, &v, 1); }

static void buf_u32(struct buf *b, uint32_t v)
{
    unsigned char x[4];
    x[0] = (unsigned char)(v >> 24);
    x[1] = (unsigned char)(v >> 16);
    x[2] = (unsigned char)(v >> 8);
    x[3] = (unsigned char)v;
    buf_put(b, x, 4);
}

static void buf_str(struct buf *b, const void *d, size_t n)
{
    buf_u32(b, (uint32_t)n);
    buf_put(b, d, n);
}

static void buf_cstr(struct buf *b, const char *s)
{
    buf_str(b, s, strlen(s));
}

static void buf_mpint(struct buf *b, const unsigned char *d, size_t n)
{
    size_t i = 0;
    while (i < n && d[i] == 0) i++;
    if (i == n) { buf_u32(b, 0); return; }
    int pad = (d[i] & 0x80) ? 1 : 0;
    buf_u32(b, (uint32_t)(n - i + (size_t)pad));
    if (pad) buf_u8(b, 0);
    buf_put(b, d + i, n - i);
}

static void buf_free(struct buf *b)
{
    free(b->p);
    b->p = NULL;
    b->len = b->cap = 0;
}

struct rdr {
    const unsigned char *p;
    size_t len;
    size_t off;
    int err;
};

static uint8_t rd_u8(struct rdr *r)
{
    if (r->off + 1 > r->len) { r->err = 1; return 0; }
    return r->p[r->off++];
}

static uint32_t rd_u32(struct rdr *r)
{
    if (r->off + 4 > r->len) { r->err = 1; return 0; }
    uint32_t v = ((uint32_t)r->p[r->off] << 24) |
                 ((uint32_t)r->p[r->off + 1] << 16) |
                 ((uint32_t)r->p[r->off + 2] << 8) |
                 (uint32_t)r->p[r->off + 3];
    r->off += 4;
    return v;
}

static const unsigned char *rd_str(struct rdr *r, size_t *n)
{
    uint32_t l = rd_u32(r);
    if (r->err || r->off + l > r->len) { r->err = 1; return NULL; }
    const unsigned char *p = r->p + r->off;
    r->off += l;
    if (n) *n = l;
    return p;
}

static int rd_skip(struct rdr *r, size_t n)
{
    if (r->off + n > r->len) { r->err = 1; return -1; }
    r->off += n;
    return 0;
}

static char *rd_cstr(struct rdr *r)
{
    size_t n = 0;
    const unsigned char *p = rd_str(r, &n);
    if (!p) return NULL;
    char *s = malloc(n + 1);
    if (!s) return NULL;
    memcpy(s, p, n);
    s[n] = 0;
    return s;
}

/* --------------------------------------------------------------- утилиты */

static int write_all(int fd, const void *data, size_t n)
{
    const unsigned char *p = data;
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (w == 0) return -1;
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

static int read_all(int fd, void *data, size_t n)
{
    unsigned char *p = data;
    while (n) {
        ssize_t r = read(fd, p, n);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) return -1;
        p += r;
        n -= (size_t)r;
    }
    return 0;
}

static void sha256_multi(unsigned char out[32], const void **parts,
                         const size_t *lens, int nparts)
{
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    unsigned int olen = 0;
    EVP_DigestInit_ex(ctx, EVP_sha256(), NULL);
    for (int i = 0; i < nparts; i++)
        EVP_DigestUpdate(ctx, parts[i], lens[i]);
    EVP_DigestFinal_ex(ctx, out, &olen);
    EVP_MD_CTX_free(ctx);
}

static char *base64_encode(const unsigned char *data, size_t len)
{
    size_t outlen = 4 * ((len + 2) / 3);
    char *out = malloc(outlen + 1);
    if (!out) return NULL;
    int n = EVP_EncodeBlock((unsigned char *)out, data, (int)len);
    if (n < 0) { free(out); return NULL; }
    out[n] = 0;
    return out;
}

static int contains_token(const char *list, const char *tok)
{
    size_t tl = strlen(tok);
    const char *p = list;
    while (p && *p) {
        const char *e = strchr(p, ',');
        size_t l = e ? (size_t)(e - p) : strlen(p);
        if (l == tl && !memcmp(p, tok, l)) return 1;
        if (!e) break;
        p = e + 1;
    }
    return 0;
}

static char *choose_algo(const char *ours, const char *theirs)
{
    if (!ours || !theirs) return NULL;
    const char *p = ours;
    while (*p) {
        const char *e = strchr(p, ',');
        size_t l = e ? (size_t)(e - p) : strlen(p);
        char tok[128];
        if (l < sizeof(tok)) {
            memcpy(tok, p, l);
            tok[l] = 0;
            if (contains_token(theirs, tok)) return strdup(tok);
        }
        if (!e) break;
        p = e + 1;
    }
    return NULL;
}

/* ------------------------------------------------------------ соединение */

struct conn {
    int sock;
    char vc[256];
    char vs[256];

    uint32_t seq_out;
    uint32_t seq_in;

    int enc_out;
    int enc_in;
    EVP_CIPHER_CTX *cipher_out;
    EVP_CIPHER_CTX *cipher_in;
    const EVP_MD *mac_md_out;
    const EVP_MD *mac_md_in;
    unsigned char mkey_out[64];
    unsigned char mkey_in[64];
    size_t mkey_out_len;
    size_t mkey_in_len;
    size_t mac_out_len;
    size_t mac_in_len;

    unsigned char *is;
    size_t is_len;

    unsigned char session_id[32];
    char kex[128];
    char hostkey[128];
    char cipher_c2s[128];
    char cipher_s2c[128];
    char mac_c2s[128];
    char mac_s2c[128];

    char host[512];
    int  port;
    int  strict_no;
    int verbose;
    int quiet;
};

static int conn_send_packet(struct conn *c, const unsigned char *payload,
                            size_t len)
{
    size_t block = c->enc_out ? 16 : 8;
    size_t pad = block - ((len + 5) % block);
    if (pad < 4) pad += block;
    size_t plen = 1 + len + pad;

    struct buf pkt = {0};
    buf_u32(&pkt, (uint32_t)plen);
    buf_u8(&pkt, (uint8_t)pad);
    buf_put(&pkt, payload, len);
    for (size_t i = 0; i < pad; i++) {
        unsigned char r = 0;
        RAND_bytes(&r, 1);
        buf_u8(&pkt, r);
    }

    unsigned char mac[EVP_MAX_MD_SIZE];
    unsigned int maclen = 0;

    if (c->enc_out) {
        struct buf m = {0};
        buf_u32(&m, c->seq_out);
        buf_put(&m, pkt.p, pkt.len);
        HMAC(c->mac_md_out, c->mkey_out, (int)c->mkey_out_len,
             m.p, m.len, mac, &maclen);
        buf_free(&m);

        int outl = 0;
        if (EVP_EncryptUpdate(c->cipher_out, pkt.p, &outl,
                              pkt.p, (int)pkt.len) != 1) {
            buf_free(&pkt);
            return -1;
        }
    }

    int rc = write_all(c->sock, pkt.p, pkt.len);
    if (rc == 0 && c->enc_out)
        rc = write_all(c->sock, mac, c->mac_out_len);
    buf_free(&pkt);
    c->seq_out++;
    return rc;
}

static int conn_recv_packet(struct conn *c, struct buf *payload)
{
    payload->len = 0;

    unsigned char plain[MAX_PACKET + 64];
    size_t total = 0;

    if (c->enc_in) {
        unsigned char first[16];
        if (read_all(c->sock, first, sizeof(first)) != 0) return -1;
        int outl = 0;
        if (EVP_DecryptUpdate(c->cipher_in, plain, &outl,
                              first, sizeof(first)) != 1) return -1;
        uint32_t plen = ((uint32_t)plain[0] << 24) |
                        ((uint32_t)plain[1] << 16) |
                        ((uint32_t)plain[2] << 8) |
                        (uint32_t)plain[3];
        if (plen < 12 || plen > MAX_PACKET) return -1;
        total = 4 + plen;
        if (total > sizeof(plain)) return -1;
        size_t rest = total - sizeof(first);
        unsigned char tmp[MAX_PACKET + 64];
        if (read_all(c->sock, tmp, rest) != 0) return -1;
        if (EVP_DecryptUpdate(c->cipher_in, plain + sizeof(first), &outl,
                              tmp, (int)rest) != 1) return -1;

        unsigned char mac[EVP_MAX_MD_SIZE];
        size_t maclen = c->mac_in_len;
        if (read_all(c->sock, mac, maclen) != 0) return -1;
        unsigned char want[EVP_MAX_MD_SIZE];
        unsigned int wantlen = 0;
        struct buf m = {0};
        buf_u32(&m, c->seq_in);
        buf_put(&m, plain, total);
        HMAC(c->mac_md_in, c->mkey_in, (int)c->mkey_in_len,
             m.p, m.len, want, &wantlen);
        buf_free(&m);
        if (wantlen != maclen || memcmp(want, mac, maclen) != 0) {
            fprintf(stderr, "yssh: неверный MAC пакета seq=%u type=%u plen=%u\n",
                    c->seq_in, (unsigned)plain[5], (unsigned)plen);
            if (c->verbose) {
                fprintf(stderr, "  recv:");
                for (size_t i = 0; i < maclen; i++)
                    fprintf(stderr, "%02x", mac[i]);
                fprintf(stderr, "\n  want:");
                for (unsigned i = 0; i < wantlen; i++)
                    fprintf(stderr, "%02x", want[i]);
                fprintf(stderr, "\n  key:");
                for (size_t i = 0; i < c->mkey_in_len; i++)
                    fprintf(stderr, "%02x", c->mkey_in[i]);
                fprintf(stderr, "\n");
            }
            return -1;
        }
    } else {
        unsigned char hdr[4];
        if (read_all(c->sock, hdr, 4) != 0) return -1;
        uint32_t plen = ((uint32_t)hdr[0] << 24) |
                        ((uint32_t)hdr[1] << 16) |
                        ((uint32_t)hdr[2] << 8) |
                        (uint32_t)hdr[3];
        if (plen < 5 || plen > MAX_PACKET) return -1;
        total = 4 + plen;
        if (total > sizeof(plain)) return -1;
        memcpy(plain, hdr, 4);
        if (read_all(c->sock, plain + 4, plen) != 0) return -1;
    }

    size_t padlen = plain[4];
    if (padlen + 5 > total) return -1;
    size_t paylen = total - 4 - 1 - padlen;
    buf_put(payload, plain + 5, paylen);
    c->seq_in++;
    return 0;
}

/* ------------------------------------------------------------- KEX/ключи */

static char *server_banner(struct conn *c)
{
    char line[512];
    for (;;) {
        size_t n = 0;
        for (;;) {
            char ch;
            if (read_all(c->sock, &ch, 1) != 0) return NULL;
            if (ch == '\n') break;
            if (n + 1 < sizeof(line)) line[n++] = ch;
        }
        line[n] = 0;
        if (!strncmp(line, "SSH-", 4)) {
            size_t l = strlen(line);
            if (l && line[l - 1] == '\r') line[l - 1] = 0;
            snprintf(c->vs, sizeof(c->vs), "%s", line);
            return strdup(line);
        }
        /* строки до баннера игнорируются */
    }
}

struct kex_lists {
    char *v[10];
};

static int parse_kexinit(const unsigned char *payload, size_t len,
                         struct kex_lists *kl)
{
    struct rdr r = { payload, len, 0, 0 };
    if (rd_u8(&r) != MSG_KEXINIT) return -1;
    if (rd_skip(&r, 16) != 0) return -1;
    for (int i = 0; i < 10; i++) {
        kl->v[i] = rd_cstr(&r);
        if (!kl->v[i]) return -1;
    }
    return r.err ? -1 : 0;
}

static void kex_lists_free(struct kex_lists *kl)
{
    for (int i = 0; i < 10; i++) free(kl->v[i]);
}

/* --------------------------------------------------------- host key/подпись */

static int verify_ed25519(const unsigned char *key, size_t keylen,
                          const unsigned char *sig, size_t siglen,
                          const unsigned char *h)
{
    if (keylen != 32) return -1;
    EVP_PKEY *pk = EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, NULL,
                                               key, keylen);
    if (!pk) return -1;
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    int ok = 0;
    if (EVP_DigestVerifyInit(ctx, NULL, NULL, NULL, pk) == 1)
        ok = EVP_DigestVerify(ctx, sig, siglen, h, 32) == 1;
    EVP_MD_CTX_free(ctx);
    EVP_PKEY_free(pk);
    return ok ? 0 : -1;
}

static int verify_rsa(const unsigned char *eb, size_t el,
                      const unsigned char *nb, size_t nl,
                      const unsigned char *sig, size_t siglen,
                      const unsigned char *h, const EVP_MD *md)
{
    BIGNUM *e = BN_bin2bn(eb, (int)el, NULL);
    BIGNUM *n = BN_bin2bn(nb, (int)nl, NULL);
    if (!e || !n) { BN_free(e); BN_free(n); return -1; }

    OSSL_PARAM_BLD *bld = OSSL_PARAM_BLD_new();
    OSSL_PARAM_BLD_push_BN(bld, OSSL_PKEY_PARAM_RSA_E, e);
    OSSL_PARAM_BLD_push_BN(bld, OSSL_PKEY_PARAM_RSA_N, n);
    OSSL_PARAM *params = OSSL_PARAM_BLD_to_param(bld);

    EVP_PKEY_CTX *pctx = EVP_PKEY_CTX_new_from_name(NULL, "RSA", NULL);
    EVP_PKEY *pk = NULL;
    int ok = 0;
    if (pctx && params && EVP_PKEY_fromdata_init(pctx) > 0 &&
        EVP_PKEY_fromdata(pctx, &pk, EVP_PKEY_PUBLIC_KEY, params) > 0) {
        EVP_MD_CTX *mctx = EVP_MD_CTX_new();
        if (EVP_DigestVerifyInit(mctx, NULL, md, NULL, pk) == 1)
            ok = EVP_DigestVerify(mctx, sig, siglen, h, 32) == 1;
        EVP_MD_CTX_free(mctx);
    }
    EVP_PKEY_free(pk);
    EVP_PKEY_CTX_free(pctx);
    OSSL_PARAM_free(params);
    OSSL_PARAM_BLD_free(bld);
    BN_free(e);
    BN_free(n);
    return ok ? 0 : -1;
}

static int verify_host_signature(const unsigned char *ks, size_t kslen,
                                 const unsigned char *sigblob, size_t siglen,
                                 const unsigned char *h)
{
    struct rdr k = { ks, kslen, 0, 0 };
    char *ktype = rd_cstr(&k);
    if (!ktype) return -1;

    struct rdr s = { sigblob, siglen, 0, 0 };
    char *stype = rd_cstr(&s);
    size_t sl = 0;
    const unsigned char *sig = rd_str(&s, &sl);
    if (!stype || !sig) { free(ktype); free(stype); return -1; }

    int rc = -1;
    if (!strcmp(ktype, "ssh-ed25519") && !strcmp(stype, "ssh-ed25519")) {
        size_t kl = 0;
        const unsigned char *key = rd_str(&k, &kl);
        if (key) rc = verify_ed25519(key, kl, sig, sl, h);
    } else if (!strcmp(ktype, "ssh-rsa")) {
        size_t el = 0, nl = 0;
        const unsigned char *e = rd_str(&k, &el);
        const unsigned char *n = rd_str(&k, &nl);
        if (e && n) {
            const EVP_MD *md = NULL;
            if (!strcmp(stype, "rsa-sha2-256")) md = EVP_sha256();
            else if (!strcmp(stype, "rsa-sha2-512")) md = EVP_sha512();
            else if (!strcmp(stype, "ssh-rsa")) md = EVP_sha1();
            if (md) rc = verify_rsa(e, el, n, nl, sig, sl, h, md);
        }
    }
    free(ktype);
    free(stype);
    return rc;
}

/* --------------------------------------------------------- known_hosts */

static void fingerprint(const unsigned char *blob, size_t len, char *out,
                        size_t outsz)
{
    unsigned char h[32];
    const void *parts[1] = { blob };
    size_t lens[1] = { len };
    sha256_multi(h, parts, lens, 1);
    char *b64 = base64_encode(h, sizeof(h));
    if (b64) {
        snprintf(out, outsz, "SHA256:%s", b64);
        free(b64);
    } else {
        snprintf(out, outsz, "SHA256:?");
    }
}

/* Возвращает 0 — ключ доверенный/добавлен, -1 — не совпал. */
static int check_known_host(const char *host, int port, const char *ktype,
                            const unsigned char *blob, size_t len,
                            int strict_no, int quiet)
{
    const char *home = getenv("HOME");
    if (!home) home = ".";
    char dir[512], path[600];
    snprintf(dir, sizeof(dir), "%s/.ssh", home);
    mkdir(dir, 0700);
    snprintf(path, sizeof(path), "%s/known_hosts", dir);

    char *b64 = base64_encode(blob, len);
    if (!b64) return -1;

    char hostfield[700];
    if (port == 22)
        snprintf(hostfield, sizeof(hostfield), "%s", host);
    else
        snprintf(hostfield, sizeof(hostfield), "[%s]:%d", host, port);

    int found = 0, matched = 0;
    FILE *f = fopen(path, "r");
    if (f) {
        char *line = NULL;
        size_t cap = 0;
        ssize_t n;
        while ((n = getline(&line, &cap, f)) > 0) {
            (void)n;
            char *save = NULL;
            char *h = strtok_r(line, " \t\r\n", &save);
            char *t = strtok_r(NULL, " \t\r\n", &save);
            char *k = strtok_r(NULL, " \t\r\n", &save);
            if (!h || !t || !k) continue;
            int host_match = 0;
            char *hs = strdup(h);
            char *hsave = NULL;
            for (char *x = strtok_r(hs, ",", &hsave); x;
                 x = strtok_r(NULL, ",", &hsave)) {
                if (!strcmp(x, hostfield) || !strcmp(x, host)) {
                    host_match = 1;
                    break;
                }
            }
            free(hs);
            if (!host_match) continue;
            found = 1;
            if (!strcmp(k, b64)) { matched = 1; break; }
        }
        free(line);
        fclose(f);
    }

    if (found && !matched) {
        fprintf(stderr,
                "yssh: ВНИМАНИЕ: ключ хоста %s изменился!\n", hostfield);
        if (!strict_no) {
            free(b64);
            return -1;
        }
        return 0;
    }
    if (matched) { free(b64); return 0; }
    if (strict_no) { free(b64); return 0; }

    f = fopen(path, "a");
    if (f) {
        fprintf(f, "%s %s %s\n", hostfield, ktype, b64);
        fclose(f);
    }
    if (!quiet) {
        char fp[128];
        fingerprint(blob, len, fp, sizeof(fp));
        fprintf(stderr, "yssh: новый хост %s, отпечаток %s\n",
                hostfield, fp);
    }
    free(b64);
    return 0;
}

/* ------------------------------------------------------------ derive keys */

static void derive_key(const unsigned char *kmp, size_t kmplen,
                       const unsigned char *h, const unsigned char *sid,
                       const unsigned char letter,
                       unsigned char *out, size_t need)
{
    size_t have = 0;
    unsigned char block[32];
    sha256_multi(block, (const void *[]){ kmp, h, &letter, sid },
                 (const size_t[]){ kmplen, 32, 1, 32 }, 4);
    memcpy(out, block, need < 32 ? need : 32);
    have = need < 32 ? need : 32;
    while (have < need) {
        sha256_multi(block, (const void *[]){ kmp, h, block },
                     (const size_t[]){ kmplen, 32, 32 }, 3);
        size_t n = need - have < 32 ? need - have : 32;
        memcpy(out + have, block, n);
        have += n;
    }
}

static int do_kex(struct conn *c)
{
    /* KEXINIT клиента */
    struct buf ic = {0};
    buf_u8(&ic, MSG_KEXINIT);
    unsigned char cookie[16];
    RAND_bytes(cookie, sizeof(cookie));
    buf_put(&ic, cookie, sizeof(cookie));
    buf_cstr(&ic, "curve25519-sha256,curve25519-sha256@libssh.org");
    buf_cstr(&ic, "ssh-ed25519,rsa-sha2-256,rsa-sha2-512,ssh-rsa");
    buf_cstr(&ic, "aes256-ctr,aes128-ctr");
    buf_cstr(&ic, "aes256-ctr,aes128-ctr");
    buf_cstr(&ic, "hmac-sha2-256,hmac-sha1");
    buf_cstr(&ic, "hmac-sha2-256,hmac-sha1");
    buf_cstr(&ic, "none");
    buf_cstr(&ic, "none");
    buf_cstr(&ic, "");
    buf_cstr(&ic, "");
    buf_u8(&ic, 0);
    buf_u32(&ic, 0);

    if (conn_send_packet(c, ic.p, ic.len) != 0) { buf_free(&ic); return -1; }

    struct buf p = {0};
    struct kex_lists kl = {{0}};
    int got = 0;
    for (int tries = 0; tries < 8; tries++) {
        if (conn_recv_packet(c, &p) != 0) { buf_free(&p); buf_free(&ic); return -1; }
        if (p.len && p.p[0] == MSG_KEXINIT) {
            if (parse_kexinit(p.p, p.len, &kl) != 0) {
                buf_free(&p); buf_free(&ic); kex_lists_free(&kl); return -1;
            }
            got = 1;
            break;
        }
        buf_free(&p);
        p.p = NULL;
        p.len = p.cap = 0;
    }
    if (!got) { buf_free(&p); buf_free(&ic); kex_lists_free(&kl); return -1; }

    free(c->is);
    c->is = malloc(p.len);
    if (!c->is) { buf_free(&p); buf_free(&ic); kex_lists_free(&kl); return -1; }
    memcpy(c->is, p.p, p.len);
    c->is_len = p.len;

    char *kex = choose_algo("curve25519-sha256,"
                            "curve25519-sha256@libssh.org", kl.v[0]);
    char *hk = choose_algo("ssh-ed25519,rsa-sha2-256,rsa-sha2-512,ssh-rsa",
                           kl.v[1]);
    char *c2s = choose_algo("aes256-ctr,aes128-ctr", kl.v[2]);
    char *s2c = choose_algo("aes256-ctr,aes128-ctr", kl.v[3]);
    char *m2c = choose_algo("hmac-sha2-256,hmac-sha1", kl.v[4]);
    char *m2s = choose_algo("hmac-sha2-256,hmac-sha1", kl.v[5]);

    if (!kex || !hk || !c2s || !s2c || !m2c || !m2s) {
        fprintf(stderr, "yssh: не удалось согласовать алгоритмы\n");
        free(kex); free(hk); free(c2s); free(s2c); free(m2c); free(m2s);
        buf_free(&p); buf_free(&ic); kex_lists_free(&kl);
        return -1;
    }
    snprintf(c->kex, sizeof(c->kex), "%s", kex);
    snprintf(c->hostkey, sizeof(c->hostkey), "%s", hk);
    snprintf(c->cipher_c2s, sizeof(c->cipher_c2s), "%s", c2s);
    snprintf(c->cipher_s2c, sizeof(c->cipher_s2c), "%s", s2c);
    snprintf(c->mac_c2s, sizeof(c->mac_c2s), "%s", m2c);
    snprintf(c->mac_s2c, sizeof(c->mac_s2c), "%s", m2s);

    if (c->verbose) {
        fprintf(stderr, "yssh: kex=%s hostkey=%s cipher=%s mac=%s\n",
                kex, hk, c2s, m2c);
    }

    free(kex); free(hk); free(c2s); free(s2c); free(m2c); free(m2s);
    kex_lists_free(&kl);
    buf_free(&p);

    /* X25519 */
    EVP_PKEY *priv = EVP_PKEY_Q_keygen(NULL, NULL, "X25519");
    unsigned char qc[32];
    size_t qclen = sizeof(qc);
    if (!priv || EVP_PKEY_get_raw_public_key(priv, qc, &qclen) != 1 ||
        qclen != 32) {
        EVP_PKEY_free(priv);
        buf_free(&ic);
        return -1;
    }

    struct buf init = {0};
    buf_u8(&init, MSG_KEX_ECDH_INIT);
    buf_str(&init, qc, sizeof(qc));
    if (conn_send_packet(c, init.p, init.len) != 0) {
        buf_free(&init); buf_free(&ic); EVP_PKEY_free(priv);
        return -1;
    }
    buf_free(&init);

    struct buf reply = {0};
    int got_reply = 0;
    for (int tries = 0; tries < 8; tries++) {
        if (conn_recv_packet(c, &reply) != 0) break;
        if (reply.len && reply.p[0] == MSG_KEX_ECDH_REPLY) { got_reply = 1; break; }
        buf_free(&reply);
        reply.p = NULL;
        reply.len = reply.cap = 0;
    }
    if (!got_reply) {
        fprintf(stderr, "yssh: нет ответа KEX\n");
        buf_free(&reply); buf_free(&ic); EVP_PKEY_free(priv);
        return -1;
    }

    struct rdr r = { reply.p, reply.len, 0, 0 };
    rd_u8(&r);
    size_t kslen = 0, qslen = 0, siglen = 0;
    const unsigned char *ks = rd_str(&r, &kslen);
    const unsigned char *qs = rd_str(&r, &qslen);
    const unsigned char *sig = rd_str(&r, &siglen);
    if (!ks || !qs || !sig || qslen != 32) {
        fprintf(stderr, "yssh: некорректный KEX-ответ\n");
        buf_free(&reply); buf_free(&ic); EVP_PKEY_free(priv);
        return -1;
    }

    /* Тип ключа берём из самого blob'а (ssh-ed25519/ssh-rsa), а не из
     * согласованного алгоритма подписи (rsa-sha2-256): именно так ключи
     * записывает OpenSSH в known_hosts. */
    struct rdr kt_rd = { ks, kslen, 0, 0 };
    char *ks_type = rd_cstr(&kt_rd);
    if (!ks_type) {
        fprintf(stderr, "yssh: некорректный ключ хоста\n");
        buf_free(&reply); buf_free(&ic); EVP_PKEY_free(priv);
        return -1;
    }
    int kh = check_known_host(c->host, c->port, ks_type, ks, kslen,
                              c->strict_no, c->quiet);
    free(ks_type);
    if (kh != 0) {
        fprintf(stderr, "yssh: ключ хоста не принят\n");
        buf_free(&reply); buf_free(&ic); EVP_PKEY_free(priv);
        return -1;
    }

    EVP_PKEY *peer = EVP_PKEY_new_raw_public_key(EVP_PKEY_X25519, NULL,
                                                 qs, qslen);
    EVP_PKEY_CTX *pctx = EVP_PKEY_CTX_new(priv, NULL);
    unsigned char shared[64];
    size_t sharedlen = sizeof(shared);
    int ok = peer && pctx &&
             EVP_PKEY_derive_init(pctx) > 0 &&
             EVP_PKEY_derive_set_peer(pctx, peer) > 0 &&
             EVP_PKEY_derive(pctx, shared, &sharedlen) > 0;
    EVP_PKEY_CTX_free(pctx);
    EVP_PKEY_free(peer);
    EVP_PKEY_free(priv);
    if (!ok || sharedlen != 32) {
        fprintf(stderr, "yssh: ошибка обмена ключами\n");
        buf_free(&reply); buf_free(&ic);
        return -1;
    }

    /* K как mpint */
    struct buf kmp = {0};
    buf_mpint(&kmp, shared, sharedlen);

    /* H = HASH(V_C, V_S, I_C, I_S, K_S, Q_C, Q_S, K) */
    struct buf hv = {0};
    buf_str(&hv, c->vc, strlen(c->vc));
    buf_str(&hv, c->vs, strlen(c->vs));
    buf_str(&hv, ic.p, ic.len);
    buf_str(&hv, c->is, c->is_len);
    buf_str(&hv, ks, kslen);
    buf_str(&hv, qc, sizeof(qc));
    buf_str(&hv, qs, qslen);
    buf_put(&hv, kmp.p, kmp.len);

    unsigned char h[32];
    sha256_multi(h, (const void *[]){ hv.p }, (const size_t[]){ hv.len }, 1);
    memcpy(c->session_id, h, 32);

    if (verify_host_signature(ks, kslen, sig, siglen, h) != 0) {
        fprintf(stderr, "yssh: подпись ключа хоста неверна!\n");
        buf_free(&hv); buf_free(&kmp); buf_free(&reply); buf_free(&ic);
        return -1;
    }

    int is256 = !strcmp(c->cipher_c2s, "aes256-ctr");
    size_t keylen = is256 ? 32 : 16;
    unsigned char iv_c2s[16], iv_s2c[16], k_c2s[32], k_s2c[32];
    unsigned char m_c2s[32], m_s2c[32];

    derive_key(kmp.p, kmp.len, h, c->session_id, 'A', iv_c2s, 16);
    derive_key(kmp.p, kmp.len, h, c->session_id, 'B', iv_s2c, 16);
    derive_key(kmp.p, kmp.len, h, c->session_id, 'C', k_c2s, keylen);
    derive_key(kmp.p, kmp.len, h, c->session_id, 'D', k_s2c, keylen);
    size_t maclen = !strcmp(c->mac_c2s, "hmac-sha2-256") ? 32 : 20;
    derive_key(kmp.p, kmp.len, h, c->session_id, 'E', m_c2s, maclen);
    derive_key(kmp.p, kmp.len, h, c->session_id, 'F', m_s2c, maclen);

    c->cipher_out = EVP_CIPHER_CTX_new();
    c->cipher_in = EVP_CIPHER_CTX_new();
    const EVP_CIPHER *co = is256 ? EVP_aes_256_ctr() : EVP_aes_128_ctr();
    int s2c256 = !strcmp(c->cipher_s2c, "aes256-ctr");
    const EVP_CIPHER *ci = s2c256 ? EVP_aes_256_ctr() : EVP_aes_128_ctr();
    /* Для простоты обе стороны используют один размер ключа: если сервер
     * выбрал разные шифры, ключи уже выведены под каждый. */
    if (s2c256 != is256) {
        fprintf(stderr, "yssh: разные шифры в направлениях не поддерживаются\n");
        buf_free(&hv); buf_free(&kmp); buf_free(&reply); buf_free(&ic);
        return -1;
    }
    EVP_EncryptInit_ex(c->cipher_out, co, NULL, k_c2s, iv_c2s);
    EVP_DecryptInit_ex(c->cipher_in, ci, NULL, k_s2c, iv_s2c);
    c->mac_md_out = !strcmp(c->mac_c2s, "hmac-sha2-256") ? EVP_sha256() : EVP_sha1();
    c->mac_md_in  = !strcmp(c->mac_s2c, "hmac-sha2-256") ? EVP_sha256() : EVP_sha1();
    memcpy(c->mkey_out, m_c2s, maclen);
    memcpy(c->mkey_in, m_s2c, maclen);
    c->mkey_out_len = c->mkey_in_len = maclen;
    c->mac_out_len = maclen;
    c->mac_in_len = maclen;

    buf_free(&hv);
    buf_free(&kmp);
    buf_free(&reply);
    buf_free(&ic);

    /* NEWKEYS */
    unsigned char nk = MSG_NEWKEYS;
    if (conn_send_packet(c, &nk, 1) != 0) return -1;
    c->enc_out = 1;

    for (int tries = 0; tries < 8; tries++) {
        struct buf q = {0};
        if (conn_recv_packet(c, &q) != 0) { buf_free(&q); return -1; }
        int is_nk = q.len && q.p[0] == MSG_NEWKEYS;
        buf_free(&q);
        if (is_nk) break;
    }
    c->enc_in = 1;
    return 0;
}

/* ------------------------------------------------------------ аутентификация */

static char *ask_password(const char *prompt)
{
    const char *env = getenv("YSSH_PASSWORD");
    if (env && *env) return strdup(env);

    FILE *tty = fopen("/dev/tty", "r+");
    if (!tty) return NULL;
    struct termios old, noecho;
    int have = tcgetattr(fileno(tty), &old) == 0;
    if (have) {
        noecho = old;
        noecho.c_lflag &= ~(tcflag_t)ECHO;
        tcsetattr(fileno(tty), TCSAFLUSH, &noecho);
    }
    fputs(prompt, tty);
    fflush(tty);
    char buf[1024];
    char *got = fgets(buf, sizeof(buf), tty);
    if (have) tcsetattr(fileno(tty), TCSAFLUSH, &old);
    fputc('\n', tty);
    fclose(tty);
    if (!got) return NULL;
    buf[strcspn(buf, "\r\n")] = 0;
    return strdup(buf);
}

static int wait_auth_reply(struct conn *c, int *partial, char **methods)
{
    for (;;) {
        struct buf p = {0};
        if (conn_recv_packet(c, &p) != 0) { buf_free(&p); return -1; }
        if (!p.len) { buf_free(&p); continue; }
        int t = p.p[0];
        if (t == MSG_USERAUTH_SUCCESS) { buf_free(&p); return 1; }
        if (t == MSG_USERAUTH_FAILURE) {
            struct rdr r = { p.p, p.len, 0, 0 };
            rd_u8(&r);
            size_t n = 0;
            const unsigned char *m = rd_str(&r, &n);
            *partial = rd_u8(&r);
            if (m && methods) {
                *methods = malloc(n + 1);
                if (*methods) { memcpy(*methods, m, n); (*methods)[n] = 0; }
            }
            buf_free(&p);
            return 0;
        }
        if (t == MSG_USERAUTH_BANNER) {
            struct rdr r = { p.p, p.len, 0, 0 };
            rd_u8(&r);
            size_t n = 0;
            const unsigned char *m = rd_str(&r, &n);
            if (m) fwrite(m, 1, n, stderr);
            buf_free(&p);
            continue;
        }
        if (t == MSG_USERAUTH_INFO_REQUEST) {
            /* keyboard-interactive: отвечаем паролем на каждый запрос */
            struct rdr r = { p.p, p.len, 0, 0 };
            rd_u8(&r);
            char *name = rd_cstr(&r);
            char *instr = rd_cstr(&r);
            char *lang = rd_cstr(&r);
            if (name && *name) fprintf(stderr, "%s\n", name);
            if (instr && *instr) fprintf(stderr, "%s\n", instr);
            free(lang);
            uint32_t np = rd_u32(&r);
            char *pw = ask_password("Пароль: ");
            struct buf resp = {0};
            buf_u8(&resp, MSG_USERAUTH_INFO_RESPONSE);
            buf_u32(&resp, np);
            for (uint32_t i = 0; i < np; i++) {
                size_t pl = 0;
                const unsigned char *pr = rd_str(&r, &pl);
                if (pr) fwrite(pr, 1, pl, stderr);
                const char *ans = pw ? pw : "";
                buf_cstr(&resp, ans);
            }
            free(pw);
            free(name);
            free(instr);
            conn_send_packet(c, resp.p, resp.len);
            buf_free(&resp);
            buf_free(&p);
            continue;
        }
        if (t == MSG_DISCONNECT) {
            struct rdr r = { p.p, p.len, 0, 0 };
            rd_u8(&r);
            uint32_t reason = rd_u32(&r);
            char *msg = rd_cstr(&r);
            fprintf(stderr, "yssh: сервер разорвал соединение (%u): %s\n",
                    reason, msg ? msg : "");
            free(msg);
            buf_free(&p);
            return -1;
        }
        buf_free(&p);
    }
}

static int do_auth(struct conn *c, const char *user, const char *host)
{
    struct buf req = {0};
    buf_u8(&req, MSG_SERVICE_REQUEST);
    buf_cstr(&req, "ssh-userauth");
    if (conn_send_packet(c, req.p, req.len) != 0) { buf_free(&req); return -1; }
    buf_free(&req);

    int accepted = 0;
    for (int i = 0; i < 8; i++) {
        struct buf p = {0};
        if (conn_recv_packet(c, &p) != 0) { buf_free(&p); return -1; }
        if (p.len && p.p[0] == MSG_SERVICE_ACCEPT) { accepted = 1; buf_free(&p); break; }
        if (p.len && p.p[0] == MSG_USERAUTH_BANNER) {
            struct rdr r = { p.p, p.len, 0, 0 };
            rd_u8(&r);
            size_t n = 0;
            const unsigned char *m = rd_str(&r, &n);
            if (m) fwrite(m, 1, n, stderr);
        }
        buf_free(&p);
    }
    if (!accepted) return -1;

    /* none — узнаём методы */
    struct buf none = {0};
    buf_u8(&none, MSG_USERAUTH_REQUEST);
    buf_cstr(&none, user);
    buf_cstr(&none, "ssh-connection");
    buf_cstr(&none, "none");
    if (conn_send_packet(c, none.p, none.len) != 0) { buf_free(&none); return -1; }
    buf_free(&none);

    int partial = 0;
    char *methods = NULL;
    int st = wait_auth_reply(c, &partial, &methods);
    if (st == 1) { free(methods); return 0; }
    if (st < 0) { free(methods); return -1; }

    int use_kbd = methods && strstr(methods, "keyboard-interactive") != NULL;
    int use_pw = methods && strstr(methods, "password") != NULL;

    for (int attempt = 0; attempt < 3; attempt++) {
        if (use_pw) {
            char prompt[1200];
            snprintf(prompt, sizeof(prompt), "%s@%s's password: ", user, host);
            char *pw = ask_password(prompt);
            if (!pw) { free(methods); return -1; }

            struct buf q = {0};
            buf_u8(&q, MSG_USERAUTH_REQUEST);
            buf_cstr(&q, user);
            buf_cstr(&q, "ssh-connection");
            buf_cstr(&q, "password");
            buf_u8(&q, 0);
            buf_cstr(&q, pw);
            free(pw);
            if (conn_send_packet(c, q.p, q.len) != 0) {
                buf_free(&q); free(methods); return -1;
            }
            buf_free(&q);
        } else if (use_kbd) {
            struct buf q = {0};
            buf_u8(&q, MSG_USERAUTH_REQUEST);
            buf_cstr(&q, user);
            buf_cstr(&q, "ssh-connection");
            buf_cstr(&q, "keyboard-interactive");
            buf_cstr(&q, "");
            buf_cstr(&q, "");
            if (conn_send_packet(c, q.p, q.len) != 0) {
                buf_free(&q); free(methods); return -1;
            }
            buf_free(&q);
        } else {
            fprintf(stderr, "yssh: сервер требует неподдерживаемый метод: %s\n",
                    methods ? methods : "?");
            free(methods);
            return -1;
        }

        free(methods);
        methods = NULL;
        partial = 0;
        st = wait_auth_reply(c, &partial, &methods);
        if (st == 1) { free(methods); return 0; }
        if (st < 0) { free(methods); return -1; }
        use_kbd = methods && strstr(methods, "keyboard-interactive") != NULL;
        use_pw = methods && strstr(methods, "password") != NULL;
    }
    free(methods);
    fprintf(stderr, "yssh: аутентификация не удалась\n");
    return -1;
}

/* ---------------------------------------------------------------- канал */

static int read_until_channel_reply(struct conn *c, int want_type,
                                    unsigned char **out, size_t *outlen)
{
    for (;;) {
        struct buf p = {0};
        if (conn_recv_packet(c, &p) != 0) { buf_free(&p); return -1; }
        if (!p.len) { buf_free(&p); continue; }
        if (p.p[0] == (unsigned char)want_type) {
            if (out) {
                *out = p.p;
                *outlen = p.len;
                return 0;
            }
            buf_free(&p);
            return 0;
        }
        if (p.p[0] == MSG_CHANNEL_FAILURE ||
            p.p[0] == MSG_CHANNEL_OPEN_FAILURE) {
            buf_free(&p);
            return -1;
        }
        if (p.p[0] == MSG_DISCONNECT) {
            struct rdr r = { p.p, p.len, 0, 0 };
            rd_u8(&r);
            uint32_t reason = rd_u32(&r);
            char *msg = rd_cstr(&r);
            fprintf(stderr, "yssh: сервер разорвал соединение (%u): %s\n",
                    reason, msg ? msg : "");
            free(msg);
            buf_free(&p);
            return -1;
        }
        buf_free(&p);
    }
}

static volatile sig_atomic_t g_winch;

static void on_winch(int sig) { (void)sig; g_winch = 1; }

static int terminal_size(int *cols, int *rows)
{
    struct winsize ws;
    if (ioctl(STDIN_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col) {
        *cols = ws.ws_col;
        *rows = ws.ws_row;
        return 0;
    }
    *cols = 80;
    *rows = 24;
    return -1;
}

static int do_session(struct conn *c, const char *command, int want_pty)
{
    struct buf open = {0};
    buf_u8(&open, MSG_CHANNEL_OPEN);
    buf_cstr(&open, "session");
    buf_u32(&open, 0);              /* наш номер канала */
    buf_u32(&open, 2 * 1024 * 1024);
    buf_u32(&open, 32768);
    if (conn_send_packet(c, open.p, open.len) != 0) { buf_free(&open); return 1; }
    buf_free(&open);

    unsigned char *reply = NULL;
    size_t rlen = 0;
    if (read_until_channel_reply(c, MSG_CHANNEL_OPEN_CONFIRMATION,
                                 &reply, &rlen) != 0) {
        fprintf(stderr, "yssh: не удалось открыть канал\n");
        return 1;
    }
    struct rdr r = { reply, rlen, 0, 0 };
    rd_u8(&r);
    rd_u32(&r);                 /* recipient */
    uint32_t chan = rd_u32(&r);
    uint32_t win = rd_u32(&r);
    uint32_t maxpkt = rd_u32(&r);
    free(reply);

    uint32_t local_win = 2 * 1024 * 1024;
    uint32_t remote_win = win;
    uint32_t remote_maxpkt = maxpkt ? maxpkt : 32768;

    int cols = 80, rows = 24;
    if (want_pty) {
        terminal_size(&cols, &rows);
        const char *term = getenv("TERM");
        if (!term || !*term) term = "xterm-256color";

        struct buf q = {0};
        buf_u8(&q, MSG_CHANNEL_REQUEST);
        buf_u32(&q, chan);
        buf_cstr(&q, "pty-req");
        buf_u8(&q, 1);
        buf_cstr(&q, term);
        buf_u32(&q, (uint32_t)cols);
        buf_u32(&q, (uint32_t)rows);
        buf_u32(&q, 0);
        buf_u32(&q, 0);
        unsigned char modes[1] = { 0 };
        buf_str(&q, modes, sizeof(modes));
        if (conn_send_packet(c, q.p, q.len) != 0) { buf_free(&q); return 1; }
        buf_free(&q);
        if (read_until_channel_reply(c, MSG_CHANNEL_SUCCESS, NULL, NULL) != 0)
            fprintf(stderr, "yssh: pty-req отклонён\n");
    }

    struct buf q = {0};
    buf_u8(&q, MSG_CHANNEL_REQUEST);
    buf_u32(&q, chan);
    if (command) {
        buf_cstr(&q, "exec");
        buf_u8(&q, 1);
        buf_cstr(&q, command);
    } else {
        buf_cstr(&q, "shell");
        buf_u8(&q, 1);
    }
    if (conn_send_packet(c, q.p, q.len) != 0) { buf_free(&q); return 1; }
    buf_free(&q);
    if (read_until_channel_reply(c, MSG_CHANNEL_SUCCESS, NULL, NULL) != 0) {
        fprintf(stderr, "yssh: сервер отказал в запуске\n");
        return 1;
    }

    int is_tty = isatty(STDIN_FILENO);
    struct termios saved;
    if (is_tty) {
        if (tcgetattr(STDIN_FILENO, &saved) == 0) {
            struct termios raw = saved;
            cfmakeraw(&raw);
            tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw);
        }
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = on_winch;
        sigaction(SIGWINCH, &sa, NULL);
    }

    int stdin_open = 1;
    int remote_eof = 0;
    int exit_code = 0;
    int have_exit = 0;
    int done = 0;

    while (!done) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(c->sock, &rfds);
        int maxfd = c->sock;
        if (stdin_open && !remote_eof && remote_win > 0) {
            FD_SET(STDIN_FILENO, &rfds);
            if (STDIN_FILENO > maxfd) maxfd = STDIN_FILENO;
        }
        struct timeval tv = { 1, 0 };
        int sel = select(maxfd + 1, &rfds, NULL, NULL, &tv);
        if (sel < 0) {
            if (errno == EINTR) {
                /* окно могло измениться */
            } else break;
        }

        if (g_winch && is_tty) {
            g_winch = 0;
            terminal_size(&cols, &rows);
            struct buf w = {0};
            buf_u8(&w, MSG_CHANNEL_REQUEST);
            buf_u32(&w, chan);
            buf_cstr(&w, "window-change");
            buf_u8(&w, 0);
            buf_u32(&w, (uint32_t)cols);
            buf_u32(&w, (uint32_t)rows);
            buf_u32(&w, 0);
            buf_u32(&w, 0);
            conn_send_packet(c, w.p, w.len);
            buf_free(&w);
        }

        if (sel > 0 && FD_ISSET(c->sock, &rfds)) {
            struct buf p = {0};
            if (conn_recv_packet(c, &p) != 0) { buf_free(&p); break; }
            if (!p.len) { buf_free(&p); continue; }
            int t = p.p[0];
            struct rdr rr = { p.p, p.len, 0, 0 };
            rd_u8(&rr);
            if (t == MSG_CHANNEL_DATA) {
                rd_u32(&rr);
                size_t n = 0;
                const unsigned char *d = rd_str(&rr, &n);
                if (d && n) {
                    write_all(STDOUT_FILENO, d, n);
                    if (n <= local_win) local_win -= (uint32_t)n;
                    else local_win = 0;
                    if (local_win < 1024 * 1024) {
                        uint32_t add = 2 * 1024 * 1024 - local_win;
                        struct buf a = {0};
                        buf_u8(&a, MSG_CHANNEL_WINDOW_ADJUST);
                        buf_u32(&a, chan);
                        buf_u32(&a, add);
                        conn_send_packet(c, a.p, a.len);
                        buf_free(&a);
                        local_win += add;
                    }
                }
            } else if (t == MSG_CHANNEL_EXTENDED_DATA) {
                rd_u32(&rr);
                rd_u32(&rr);
                size_t n = 0;
                const unsigned char *d = rd_str(&rr, &n);
                if (d && n) write_all(STDERR_FILENO, d, n);
            } else if (t == MSG_CHANNEL_WINDOW_ADJUST) {
                rd_u32(&rr);
                uint32_t add = rd_u32(&rr);
                remote_win += add;
            } else if (t == MSG_CHANNEL_EOF) {
                remote_eof = 1;
            } else if (t == MSG_CHANNEL_CLOSE) {
                struct buf cl = {0};
                buf_u8(&cl, MSG_CHANNEL_CLOSE);
                buf_u32(&cl, chan);
                conn_send_packet(c, cl.p, cl.len);
                buf_free(&cl);
                done = 1;
            } else if (t == MSG_CHANNEL_REQUEST) {
                rd_u32(&rr);
                char *req = rd_cstr(&rr);
                int want = rd_u8(&rr);
                if (req && !strcmp(req, "exit-status")) {
                    exit_code = (int)rd_u32(&rr);
                    have_exit = 1;
                } else if (req && !strcmp(req, "exit-signal")) {
                    size_t n = 0;
                    const unsigned char *sig = rd_str(&rr, &n);
                    (void)sig;
                    exit_code = 128;
                    have_exit = 1;
                }
                if (want) {
                    struct buf ok = {0};
                    buf_u8(&ok, MSG_CHANNEL_SUCCESS);
                    buf_u32(&ok, chan);
                    conn_send_packet(c, ok.p, ok.len);
                    buf_free(&ok);
                }
                free(req);
            } else if (t == MSG_GLOBAL_REQUEST) {
                char *name = rd_cstr(&rr);
                int want = rd_u8(&rr);
                (void)name;
                if (want) {
                    struct buf fail = {0};
                    buf_u8(&fail, MSG_REQUEST_FAILURE);
                    conn_send_packet(c, fail.p, fail.len);
                    buf_free(&fail);
                }
                free(name);
            } else if (t == MSG_DISCONNECT) {
                uint32_t reason = rd_u32(&rr);
                char *msg = rd_cstr(&rr);
                fprintf(stderr, "yssh: соединение закрыто (%u): %s\n",
                        reason, msg ? msg : "");
                free(msg);
                done = 1;
            } else if (t == MSG_KEXINIT) {
                fprintf(stderr, "yssh: сервер запросил повторный обмен ключами; "
                                "переподключитесь\n");
                done = 1;
            }
            buf_free(&p);
        }

        if (!done && stdin_open && !remote_eof && sel > 0 &&
            FD_ISSET(STDIN_FILENO, &rfds)) {
            unsigned char in[16384];
            size_t want = sizeof(in);
            if (want > remote_win) want = remote_win;
            ssize_t n = read(STDIN_FILENO, in, want);
            if (n < 0) {
                if (errno == EINTR || errno == EAGAIN) continue;
                n = 0;
            }
            if (n == 0) {
                struct buf e = {0};
                buf_u8(&e, MSG_CHANNEL_EOF);
                buf_u32(&e, chan);
                conn_send_packet(c, e.p, e.len);
                buf_free(&e);
                stdin_open = 0;
            } else {
                size_t off = 0;
                while (off < (size_t)n && remote_win > 0) {
                    size_t chunk = (size_t)n - off;
                    if (chunk > remote_maxpkt) chunk = remote_maxpkt;
                    if (chunk > remote_win) chunk = remote_win;
                    struct buf d = {0};
                    buf_u8(&d, MSG_CHANNEL_DATA);
                    buf_u32(&d, chan);
                    buf_str(&d, in + off, chunk);
                    if (conn_send_packet(c, d.p, d.len) != 0) {
                        buf_free(&d);
                        done = 1;
                        break;
                    }
                    buf_free(&d);
                    off += chunk;
                    remote_win -= (uint32_t)chunk;
                }
            }
        }
    }

    if (is_tty) tcsetattr(STDIN_FILENO, TCSAFLUSH, &saved);
    return have_exit ? exit_code : 0;
}

/* ------------------------------------------------------------------- CLI */

static void usage(FILE *f)
{
    fprintf(f,
        "использование: yssh [-p порт] [-l пользователь] [-o опция] [-q] [-v] "
        "[-t] [пользователь@]хост [команда...]\n"
        "  -p порт       порт SSH (по умолчанию 22)\n"
        "  -l имя        имя пользователя\n"
        "  -o key=value  опция (Port, User, StrictHostKeyChecking)\n"
        "  -q            тихий режим\n"
        "  -v            подробный вывод\n"
        "  -t            запросить PTY даже для команды\n"
        "  -V            версия\n");
}

static int parse_port(const char *s)
{
    char *end = NULL;
    long v = strtol(s, &end, 10);
    if (!end || *end || v <= 0 || v > 65535) return -1;
    return (int)v;
}

int main(int argc, char **argv)
{
    const char *user = NULL;
    const char *host = NULL;
    int port = 22;
    int quiet = 0, verbose = 0, force_tty = 0;
    int strict_no = 0;
    const char *command = NULL;

    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-' || !a[1]) break;
        if (!strcmp(a, "-V") || !strcmp(a, "--version")) {
            printf("yssh %s\n", YAITSO_VERSION);
            return 0;
        }
        if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
            usage(stdout);
            return 0;
        }
        if (!strcmp(a, "-q")) { quiet = 1; continue; }
        if (!strcmp(a, "-v")) { verbose++; continue; }
        if (!strcmp(a, "-t")) { force_tty = 1; continue; }
        if (!strcmp(a, "-p")) {
            if (++i >= argc || (port = parse_port(argv[i])) < 0) {
                fprintf(stderr, "yssh: неверный порт\n");
                return 2;
            }
            continue;
        }
        if (!strcmp(a, "-l")) {
            if (++i >= argc) { usage(stderr); return 2; }
            user = argv[i];
            continue;
        }
        if (!strcmp(a, "-i")) {
            if (++i >= argc) { usage(stderr); return 2; }
            fprintf(stderr, "yssh: ключи пока не поддерживаются, "
                            "используйте пароль\n");
            continue;
        }
        if (!strcmp(a, "-o")) {
            if (++i >= argc) { usage(stderr); return 2; }
            const char *opt = argv[i];
            if (!strncmp(opt, "Port=", 5)) port = parse_port(opt + 5);
            else if (!strncmp(opt, "User=", 5)) user = opt + 5;
            else if (!strncmp(opt, "StrictHostKeyChecking=", 22)) {
                const char *v = opt + 22;
                if (!strcmp(v, "no") || !strcmp(v, "off"))
                    strict_no = 1;
            }
            continue;
        }
        fprintf(stderr, "yssh: неизвестная опция %s\n", a);
        usage(stderr);
        return 2;
    }

    if (i >= argc) { usage(stderr); return 2; }
    const char *dest = argv[i++];
    const char *at = strchr(dest, '@');
    char hostbuf[512];
    if (at) {
        size_t ul = (size_t)(at - dest);
        if (ul >= sizeof(hostbuf)) return 2;
        memcpy(hostbuf, dest, ul);
        hostbuf[ul] = 0;
        user = hostbuf;
        host = at + 1;
    } else {
        host = dest;
    }
    if (!host || !*host) { usage(stderr); return 2; }

    if (i < argc) {
        size_t total = 0;
        for (int k = i; k < argc; k++) total += strlen(argv[k]) + 1;
        char *cmd = malloc(total + 1);
        if (!cmd) return 1;
        cmd[0] = 0;
        for (int k = i; k < argc; k++) {
            if (k > i) strcat(cmd, " ");
            strcat(cmd, argv[k]);
        }
        command = cmd;
    }

    if (!user) {
        struct passwd *pw = getpwuid(getuid());
        user = pw ? pw->pw_name : "root";
    }

    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    char portstr[16];
    snprintf(portstr, sizeof(portstr), "%d", port);

    int gai = getaddrinfo(host, portstr, &hints, &res);
    if (gai != 0) {
        fprintf(stderr, "yssh: %s: %s\n", host, gai_strerror(gai));
        free((void *)command);
        return 1;
    }

    int sock = -1;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        sock = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (sock < 0) continue;
        if (connect(sock, ai->ai_addr, ai->ai_addrlen) == 0) break;
        close(sock);
        sock = -1;
    }
    freeaddrinfo(res);
    if (sock < 0) {
        fprintf(stderr, "yssh: не удалось подключиться к %s:%d: %s\n",
                host, port, strerror(errno));
        free((void *)command);
        return 1;
    }

    struct conn c;
    memset(&c, 0, sizeof(c));
    c.sock = sock;
    c.quiet = quiet;
    c.verbose = verbose;
    c.port = port;
    c.strict_no = strict_no;
    snprintf(c.host, sizeof(c.host), "%s", host);

    snprintf(c.vc, sizeof(c.vc), "%s", SSH_CLIENT_ID);
    char banner[300];
    snprintf(banner, sizeof(banner), "%s\r\n", c.vc);
    if (write_all(sock, banner, strlen(banner)) != 0) {
        fprintf(stderr, "yssh: ошибка отправки баннера\n");
        close(sock);
        free((void *)command);
        return 1;
    }
    char *vs = server_banner(&c);
    if (!vs) {
        fprintf(stderr, "yssh: сервер не прислал SSH-баннер\n");
        close(sock);
        free((void *)command);
        return 1;
    }
    free(vs);

    if (do_kex(&c) != 0) {
        fprintf(stderr, "yssh: обмен ключами не удался\n");
        close(sock);
        free((void *)command);
        return 1;
    }

    if (do_auth(&c, user, host) != 0) {
        close(sock);
        free((void *)command);
        return 1;
    }

    int want_pty = !command || force_tty;
    int rc = do_session(&c, command, want_pty);

    close(sock);
    free((void *)command);
    return rc;
}
