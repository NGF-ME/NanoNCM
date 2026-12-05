/*
 * ncm.c — NetEase Cloud Music API client (eapi / weapi), after
 * neteasecloudmusicapienhanced/api-enhanced util/request.js + util/crypto.js.
 *
 * Apps post requests with ncm_call(); two worker threads run them over
 * http.c (TLS) and keep the result until req_free(). Cookies from every
 * response are merged into a small jar persisted in /Data/NetEase/cookie.txt.
 */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <time.h>
#include <stdarg.h>
#include "nano_os.h"
#include "nanoncm.h"
#include "svc_fs.h"
#include "http.h"
#include "tls.h"
#include "ncm.h"
#include "mbedtls/aes.h"
#include "mbedtls/md5.h"
#include "mbedtls/bignum.h"
#include "mbedtls/base64.h"

#define NCM_DIR        "/Data/NetEase"
#define NCM_COOKIE     NCM_DIR "/cookie.txt"
#define MAX_COOKIES    24
#define MAX_REQS       16
#define NUM_WORKERS    2
#define MAX_BODY       (3u * 1024u * 1024u)

#define EAPI_DOMAIN    "https://interfacepc.music.163.com"
#define WEB_DOMAIN     "https://music.163.com"
#define EAPI_KEY       "e82ckenh8dichen8"
#define WEAPI_PRESET   "0CoJUm6Qyw8W8jud"
#define WEAPI_IV       "0102030405060708"
#define WEAPI_MODULUS  "E0B509F6259DF8642DBC35662901477DF22677EC152B5FF68ACE615BB7B725152B3AB17A876AEA8A5AA76D2E417629EC4EE341F56135FCCF695280104E0312ECBDA92557C93870114AF6C9D05C4F7F0C3685B7A46BEE255932575CCE10B424D813CFE4875D3E82047B97DDEF52741D546B8E289DC6935B3ECE0462DB0A22B8E7"
/* eapi carries os=pc in its header/cookie; the User-Agent must agree with it or the
   song URL API answers -460 ("network environment at risk"). */
#define UA_PC          "Mozilla/5.0 (Windows NT 10.0; WOW64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/91.0.4472.164 NeteaseMusicDesktop/3.0.18.203152"
#define UA_WEB         "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/124.0.0.0 Safari/537.36 Edg/124.0.0.0"

#define OS_NAME   "pc"
#define OS_APPVER "3.1.17.204416"
#define OS_OSVER  "Microsoft-Windows-10-Professional-build-19045-64bit"
#define OS_CHAN   "netease"

/* ---- small string builder ------------------------------------------------- */

typedef struct { char *p; size_t n, cap; bool oom; } sb_t;

static void sb_add(sb_t *b, const char *s, size_t n)
{
    if (b->oom) return;
    if (b->n + n + 1 > b->cap) {
        size_t c = b->cap ? b->cap : 256;
        while (c < b->n + n + 1) c *= 2;
        char *q = realloc(b->p, c);
        if (!q) { b->oom = true; return; }
        b->p = q; b->cap = c;
    }
    memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = 0;
}
static void sb_puts(sb_t *b, const char *s) { sb_add(b, s, strlen(s)); }
static void sb_printf(sb_t *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void sb_printf(sb_t *b, const char *fmt, ...)
{
    char tmp[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n > 0) sb_add(b, tmp, (size_t)n < sizeof tmp ? (size_t)n : sizeof tmp - 1);
}
static void sb_json_str(sb_t *b, const char *s)
{
    sb_add(b, "\"", 1);
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') { char e[2] = { '\\', (char)c }; sb_add(b, e, 2); }
        else if (c < 0x20) sb_printf(b, "\\u%04x", c);
        else sb_add(b, (const char *)&c, 1);
    }
    sb_add(b, "\"", 1);
}
static void sb_urlenc(sb_t *b, const char *s)
{
    static const char hex[] = "0123456789ABCDEF";
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '!' || c == '~' || c == '*' ||
            c == '\'' || c == '(' || c == ')')
            sb_add(b, (const char *)&c, 1);
        else {
            char e[3] = { '%', hex[c >> 4], hex[c & 15] };
            sb_add(b, e, 3);
        }
    }
}
static void hex_upper(sb_t *b, const uint8_t *d, size_t n, bool upper)
{
    const char *hex = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        char e[2] = { hex[d[i] >> 4], hex[d[i] & 15] };
        sb_add(b, e, 2);
    }
}

/* ---- cookie jar ----------------------------------------------------------- */

typedef struct { char name[32]; char *value; } cookie_t;
static cookie_t s_jar[MAX_COOKIES];
static int s_njar;
static nano_mutex_t s_jar_mx;
static char s_cookie_str[8192];

static const char *jar_get(const char *name)
{
    for (int i = 0; i < s_njar; i++)
        if (!strcmp(s_jar[i].name, name)) return s_jar[i].value;
    return NULL;
}
static void jar_set(const char *name, const char *value)
{
    if (strlen(name) >= sizeof s_jar[0].name) { nano_log("ncm: cookie name too long: %.40s", name); return; }
    char *dup = strdup(value);
    if (!dup) { nano_log("ncm: cookie %s: out of memory", name); return; }
    for (int i = 0; i < s_njar; i++)
        if (!strcmp(s_jar[i].name, name)) { free(s_jar[i].value); s_jar[i].value = dup; return; }
    if (s_njar == MAX_COOKIES) { nano_log("ncm: cookie jar full, dropping %s", name); free(dup); return; }
    strcpy(s_jar[s_njar].name, name);
    s_jar[s_njar].value = dup;
    s_njar++;
}
static void jar_del(const char *name)
{
    for (int i = 0; i < s_njar; i++)
        if (!strcmp(s_jar[i].name, name)) { free(s_jar[i].value); s_jar[i] = s_jar[--s_njar]; return; }
}
static void jar_save(void)
{
    sb_t b = {0};
    for (int i = 0; i < s_njar; i++) {
        sb_puts(&b, s_jar[i].name);
        sb_puts(&b, "=");
        sb_puts(&b, s_jar[i].value);
        sb_puts(&b, "\n");
    }
    svc_fs_mkdir(NCM_DIR);
    svc_fs_write(NCM_COOKIE, b.p ? b.p : "", (uint32_t)b.n);
    free(b.p);
}
static void jar_load(void)
{
    uint32_t len = 0;
    char *d = (char *)svc_fs_read_all(NCM_COOKIE, &len);
    if (!d) return;
    for (char *line = d, *nl; line && *line; line = nl) {
        nl = strchr(line, '\n');
        if (nl) *nl++ = 0;
        char *eq = strchr(line, '=');
        if (!eq || eq == line) continue;
        *eq = 0;
        /* skip debris from older builds that truncated long lines */
        bool ok = true;
        for (const char *c = line; *c; c++)
            if (!((*c >= 'A' && *c <= 'Z') || (*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') || *c == '_')) ok = false;
        if (!ok || !strcmp(line, "xpires") || !strcmp(line, "Expires") || !strcmp(line, "Path") || !strcmp(line, "Max-Age"))
            continue;
        jar_set(line, eq + 1);
    }
    free(d);
}

/* Merge "A=1; Path=/; Max-Age=0\nB=2; ..." from a response. */
static void jar_merge_set_cookie(const char *sc)
{
    if (!sc) return;
    bool changed = false;
    nano_mutex_lock(&s_jar_mx);
    const char *p = sc;
    while (*p) {
        const char *end = strchr(p, '\n');
        size_t n = end ? (size_t)(end - p) : strlen(p);
        char *line = malloc(n + 1);
        if (!line) break;
        memcpy(line, p, n);
        line[n] = 0;
        char *semi = strchr(line, ';');
        bool expired = strcasestr(line, "Max-Age=0") != NULL ||
                       strcasestr(line, "1970") != NULL;
        if (semi) *semi = 0;
        char *eq = strchr(line, '=');
        if (eq) {
            *eq = 0;
            char *name = line;
            while (*name == ' ') name++;
            const char *val = eq + 1;
            if (expired || !*val) jar_del(name);
            else jar_set(name, val);
            if (!strncmp(name, "MUSIC", 5) || !strcmp(name, "__csrf"))
                nano_log("ncm: set-cookie %s len %u%s", name, (unsigned)strlen(val), expired ? " (expired)" : "");
            changed = true;
        }
        free(line);
        p += n;
        if (*p == '\n') p++;
    }
    if (changed) jar_save();
    nano_mutex_unlock(&s_jar_mx);
}

static void ensure_device_id(void)
{
    if (jar_get("deviceId")) return;
    uint8_t r[16];
    tls_random(r, sizeof r);
    sb_t b = {0};
    hex_upper(&b, r, sizeof r, true);
    if (b.p) jar_set("deviceId", b.p);
    free(b.p);
    jar_save();
}

/* ---- crypto ----------------------------------------------------------------- */

/* AES-128 ECB/CBC with PKCS#7 padding. Returns malloc'd ciphertext. */
static uint8_t *aes_encrypt(const void *in, size_t len, const char *key16, const char *iv16, size_t *out_len)
{
    size_t pad = 16 - (len % 16), n = len + pad;
    uint8_t *buf = malloc(n);
    if (!buf) return NULL;
    memcpy(buf, in, len);
    memset(buf + len, (int)pad, pad);
    mbedtls_aes_context ctx;
    mbedtls_aes_init(&ctx);
    mbedtls_aes_setkey_enc(&ctx, (const unsigned char *)key16, 128);
    if (iv16) {
        unsigned char iv[16];
        memcpy(iv, iv16, 16);
        mbedtls_aes_crypt_cbc(&ctx, MBEDTLS_AES_ENCRYPT, n, iv, buf, buf);
    } else {
        for (size_t i = 0; i < n; i += 16)
            mbedtls_aes_crypt_ecb(&ctx, MBEDTLS_AES_ENCRYPT, buf + i, buf + i);
    }
    mbedtls_aes_free(&ctx);
    *out_len = n;
    return buf;
}

static char *b64(const uint8_t *d, size_t n)
{
    size_t olen = 0;
    mbedtls_base64_encode(NULL, 0, &olen, d, n);
    char *o = malloc(olen + 1);
    if (!o) return NULL;
    if (mbedtls_base64_encode((unsigned char *)o, olen + 1, &olen, d, n)) { free(o); return NULL; }
    o[olen] = 0;
    return o;
}

/* eapi: params = HEX(AES-ECB(url-36cd479b6b5-text-36cd479b6b5-md5(nobody{url}use{text}md5forencrypt))) */
static char *eapi_params(const char *uri, const char *text)
{
    sb_t msg = {0};
    sb_printf(&msg, "nobody%suse", uri);
    sb_puts(&msg, text);
    sb_puts(&msg, "md5forencrypt");
    if (msg.oom) { free(msg.p); return NULL; }
    uint8_t md[16];
    mbedtls_md5((const unsigned char *)msg.p, msg.n, md);
    free(msg.p);

    sb_t data = {0};
    sb_puts(&data, uri);
    sb_puts(&data, "-36cd479b6b5-");
    sb_puts(&data, text);
    sb_puts(&data, "-36cd479b6b5-");
    hex_upper(&data, md, 16, false);
    if (data.oom) { free(data.p); return NULL; }
    size_t clen = 0;
    uint8_t *c = aes_encrypt(data.p, data.n, EAPI_KEY, NULL, &clen);
    free(data.p);
    if (!c) return NULL;
    sb_t out = {0};
    sb_puts(&out, "params=");
    hex_upper(&out, c, clen, true);
    free(c);
    if (out.oom) { free(out.p); return NULL; }
    return out.p;
}

/* weapi: params = b64(AES-CBC(b64(AES-CBC(text, preset)), secret)),
          encSecKey = hex(reverse(secret)^65537 mod n) (raw RSA, 256 hex digits). */
static char *weapi_params(const char *text)
{
    static const char base62[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    char secret[17];
    uint8_t r[16];
    tls_random(r, sizeof r);
    for (int i = 0; i < 16; i++) secret[i] = base62[r[i] % 62];
    secret[16] = 0;

    size_t l1 = 0, l2 = 0;
    uint8_t *c1 = aes_encrypt(text, strlen(text), WEAPI_PRESET, WEAPI_IV, &l1);
    char *s1 = c1 ? b64(c1, l1) : NULL;
    free(c1);
    uint8_t *c2 = s1 ? aes_encrypt(s1, strlen(s1), secret, WEAPI_IV, &l2) : NULL;
    free(s1);
    char *s2 = c2 ? b64(c2, l2) : NULL;
    free(c2);
    if (!s2) return NULL;

    uint8_t rev[16], enc[128];
    for (int i = 0; i < 16; i++) rev[i] = (uint8_t)secret[15 - i];
    mbedtls_mpi m, n, e, c;
    mbedtls_mpi_init(&m); mbedtls_mpi_init(&n); mbedtls_mpi_init(&e); mbedtls_mpi_init(&c);
    int rc = mbedtls_mpi_read_binary(&m, rev, 16);
    rc |= mbedtls_mpi_read_string(&n, 16, WEAPI_MODULUS);
    rc |= mbedtls_mpi_lset(&e, 65537);
    rc |= mbedtls_mpi_exp_mod(&c, &m, &e, &n, NULL);
    rc |= mbedtls_mpi_write_binary(&c, enc, sizeof enc);
    mbedtls_mpi_free(&m); mbedtls_mpi_free(&n); mbedtls_mpi_free(&e); mbedtls_mpi_free(&c);
    if (rc) { free(s2); return NULL; }

    sb_t out = {0};
    sb_puts(&out, "params=");
    sb_urlenc(&out, s2);
    sb_puts(&out, "&encSecKey=");
    hex_upper(&out, enc, sizeof enc, false);
    free(s2);
    if (out.oom) { free(out.p); return NULL; }
    return out.p;
}

/* ---- request building ------------------------------------------------------- */

static uint32_t now_secs(void)
{
    time_t t = time(NULL);
    return t > 1600000000 ? (uint32_t)t : 1764900000u;
}

/* JSON object text "{...}" with extra members appended before the final '}'. */
static void json_splice(sb_t *b, const char *obj, const char *extra)
{
    const char *end = obj ? strrchr(obj, '}') : NULL;
    const char *open = obj ? strchr(obj, '{') : NULL;
    if (!end || !open) { sb_puts(b, "{"); sb_puts(b, extra); sb_puts(b, "}"); return; }
    sb_add(b, obj, (size_t)(end - obj));
    bool empty = true;
    for (const char *q = open + 1; q < end; q++)
        if (*q != ' ' && *q != '\n' && *q != '\t' && *q != '\r') { empty = false; break; }
    if (!empty) sb_puts(b, ",");
    sb_puts(b, extra);
    sb_puts(b, "}");
}

/* The eapi "header" object; also the source of the eapi Cookie header. */
typedef struct { const char *k; const char *v; char buf[48]; } hkv_t;

static int eapi_header(hkv_t *h)
{
    int n = 0;
    const char *v;
    uint32_t ms = nano_ms();
    uint8_t r[2];
    tls_random(r, 2);
#define PUT(key, val) do { h[n].k = key; h[n].v = (val); n++; } while (0)
    PUT("osver", OS_OSVER);
    PUT("deviceId", jar_get("deviceId") ? jar_get("deviceId") : "");
    PUT("os", OS_NAME);
    PUT("appver", OS_APPVER);
    PUT("versioncode", "140");
    PUT("mobilename", "");
    h[n].k = "buildver"; snprintf(h[n].buf, sizeof h[n].buf, "%lu", (unsigned long)now_secs()); h[n].v = h[n].buf; n++;
    PUT("resolution", "1920x1080");
    PUT("__csrf", (v = jar_get("__csrf")) ? v : "");
    PUT("channel", OS_CHAN);
    h[n].k = "requestId";
    snprintf(h[n].buf, sizeof h[n].buf, "%lu%03lu_%04u", (unsigned long)now_secs(), (unsigned long)(ms % 1000u),
             (unsigned)((r[0] | r[1] << 8) % 1000u));
    h[n].v = h[n].buf;
    n++;
    if ((v = jar_get("MUSIC_U"))) PUT("MUSIC_U", v);
    else if ((v = jar_get("MUSIC_A"))) PUT("MUSIC_A", v);
    if ((v = jar_get("NMTID"))) PUT("NMTID", v);
#undef PUT
    return n;
}

typedef struct { char *url; char *headers; char *body; } built_t;

static bool build_eapi(const char *uri, const char *params, built_t *o)
{
    hkv_t h[16];
    nano_mutex_lock(&s_jar_mx);
    int n = eapi_header(h);   /* values point into the jar: keep the lock */

    sb_t hj = {0}, ck = {0}, text = {0}, hd = {0}, url = {0};
    sb_puts(&hj, "\"header\":{");
    for (int i = 0; i < n; i++) {
        if (i) sb_puts(&hj, ",");
        sb_json_str(&hj, h[i].k);
        sb_puts(&hj, ":");
        sb_json_str(&hj, h[i].v);
        if (i) sb_puts(&ck, "; ");
        sb_urlenc(&ck, h[i].k);
        sb_puts(&ck, "=");
        sb_urlenc(&ck, h[i].v);
    }
    nano_mutex_unlock(&s_jar_mx);
    sb_puts(&hj, "},\"e_r\":false");
    json_splice(&text, params, hj.p ? hj.p : "");
    free(hj.p);

    sb_printf(&hd, "User-Agent: %s\r\nContent-Type: application/x-www-form-urlencoded\r\nCookie: ", UA_PC);
    sb_puts(&hd, ck.p ? ck.p : "");
    sb_puts(&hd, "\r\n");
    free(ck.p);

    sb_puts(&url, EAPI_DOMAIN "/eapi/");
    sb_puts(&url, uri + 5);           /* strip "/api/" */

    o->body = text.oom ? NULL : eapi_params(uri, text.p);
    free(text.p);
    o->headers = hd.p;
    o->url = url.p;
    return o->body && o->headers && o->url && !hd.oom && !url.oom;
}

static bool build_weapi(const char *uri, const char *params, built_t *o)
{
    sb_t text = {0}, hd = {0}, url = {0}, extra = {0};
    nano_mutex_lock(&s_jar_mx);
    const char *csrf = jar_get("__csrf");
    sb_puts(&extra, "\"csrf_token\":");
    sb_json_str(&extra, csrf ? csrf : "");

    sb_printf(&hd, "User-Agent: %s\r\nReferer: " WEB_DOMAIN "\r\n"
                   "Content-Type: application/x-www-form-urlencoded\r\nCookie: ", UA_WEB);
    sb_puts(&hd, "__remember_me=true; os=" OS_NAME "; appver=" OS_APPVER "; osver=");
    sb_urlenc(&hd, OS_OSVER);
    sb_puts(&hd, "; channel=" OS_CHAN);
    for (int i = 0; i < s_njar; i++) {
        sb_puts(&hd, "; ");
        sb_urlenc(&hd, s_jar[i].name);
        sb_puts(&hd, "=");
        sb_urlenc(&hd, s_jar[i].value);
    }
    nano_mutex_unlock(&s_jar_mx);
    sb_puts(&hd, "\r\n");

    json_splice(&text, params, extra.p ? extra.p : "");
    free(extra.p);
    sb_puts(&url, WEB_DOMAIN "/weapi/");
    sb_puts(&url, uri + 5);

    o->body = text.oom ? NULL : weapi_params(text.p);
    free(text.p);
    o->headers = hd.p;
    o->url = url.p;
    return o->body && o->headers && o->url && !hd.oom && !url.oom;
}

char *ncm_request_sync(const char *uri, const char *params, int crypto, int *http_status,
                       uint32_t *out_len, int *err)
{
    built_t b = {0};
    *err = 0;
    if (http_status) *http_status = 0;
    if (strncmp(uri, "/api/", 5)) { *err = -22; return NULL; }
    bool ok = crypto == NCM_WEAPI ? build_weapi(uri, params, &b) : build_eapi(uri, params, &b);
    char *resp = NULL;
    if (ok) {
        http_opts_t opts = { .timeout_ms = 15000 };
        http_t *h = http_open("POST", b.url, b.headers, b.body, (uint32_t)strlen(b.body), &opts, err);
        if (h) {
            if (http_status) *http_status = h->status;
            jar_merge_set_cookie(h->set_cookie);
            resp = http_read_all(h, MAX_BODY, out_len, err);
            http_close(h);
        }
        nano_log("ncm: %s %s -> %d err %d len %lu", crypto == NCM_WEAPI ? "weapi" : "eapi", uri,
                 http_status ? *http_status : 0, *err, (unsigned long)(resp && out_len ? *out_len : 0));
    } else {
        *err = -12;
    }
    free(b.url); free(b.headers); free(b.body);
    return resp;
}

/* ---- request queue ------------------------------------------------------- */

typedef struct {
    volatile ncm_req_state_t state;
    int id;
    int crypto;
    bool taken;
    char *uri, *params;
    char *body;
    uint32_t len;
    int status;
    int err;
    uint32_t done_ms;   /* when the result arrived; unclaimed results expire */
} req_t;

static req_t s_req[MAX_REQS];
static nano_mutex_t s_req_mx;
static nano_sem_t s_work;
static int s_next_id = 1;

static void *worker(void *arg)
{
    (void)arg;
    nano_log("ncm: worker up (prio %d)", nano_task_priority());
    uint32_t idle = 0;
    for (;;) {
        nano_sem_wait(&s_work);
        req_t *r = NULL;
        nano_mutex_lock(&s_req_mx);
        for (int i = 0; i < MAX_REQS; i++)
            if (s_req[i].state == NCM_REQ_PENDING && !s_req[i].taken) { r = &s_req[i]; r->taken = true; break; }
        nano_mutex_unlock(&s_req_mx);
        if (!r) {
            if (++idle == 50) nano_log("ncm: worker woke 50x without work (sem not blocking?)");
            if (idle >= 50) nano_sleep_ms(20);
            continue;
        }
        int status = 0, err = 0;
        uint32_t len = 0;
        char *body = ncm_request_sync(r->uri, r->params, r->crypto, &status, &len, &err);
        nano_mutex_lock(&s_req_mx);
        r->body = body;
        r->len = len;
        r->status = status;
        r->err = err;
        r->done_ms = nano_ms();
        nano_dmb();
        r->state = body ? NCM_REQ_DONE : NCM_REQ_FAILED;
        nano_mutex_unlock(&s_req_mx);
    }
    return NULL;
}

static volatile uint32_t s_workers_started;

static void start_workers(void)
{
    if (!nano_atomic_cas(&s_workers_started, 0, 1)) return;
    for (int i = 0; i < NUM_WORKERS; i++)
        if (nano_thread_create_prio(worker, NULL, 24 * 1024, NANO_PRIO_WORK) != 0) nano_log("ncm: worker thread failed");
}

static int api_call(const char *uri, const char *params, int crypto)
{
    if (!uri) return -22;
    start_workers();
    char *u = strdup(uri), *p = strdup(params ? params : "{}");
    if (!u || !p) { free(u); free(p); return -12; }
    int id = -16;
    nano_mutex_lock(&s_req_mx);
    /* Results nobody collected for a minute belong to an app that went away
       (apps poll every ~100 ms): drop them so their bodies don't pin memory. */
    uint32_t now = nano_ms();
    for (int i = 0; i < MAX_REQS; i++) {
        req_t *r = &s_req[i];
        if ((r->state == NCM_REQ_DONE || r->state == NCM_REQ_FAILED) && now - r->done_ms > 60000u) {
            nano_log("ncm: dropping unclaimed result %s (%lu bytes)", r->uri ? r->uri : "?", (unsigned long)r->len);
            free(r->uri); free(r->params); free(r->body);
            memset(r, 0, sizeof *r);
        }
    }
    for (int i = 0; i < MAX_REQS; i++) {
        req_t *r = &s_req[i];
        if (r->state != NCM_REQ_FREE) continue;
        memset(r, 0, sizeof *r);
        r->id = id = s_next_id++;
        if (s_next_id <= 0) s_next_id = 1;
        r->uri = u; r->params = p; r->crypto = crypto;
        r->state = NCM_REQ_PENDING;
        break;
    }
    nano_mutex_unlock(&s_req_mx);
    if (id < 0) { free(u); free(p); return id; }
    nano_sem_post(&s_work);
    return id;
}

static ncm_req_state_t api_poll(int id, const char **body, uint32_t *len, int *http_status)
{
    ncm_req_state_t st = NCM_REQ_FREE;
    nano_mutex_lock(&s_req_mx);
    for (int i = 0; i < MAX_REQS; i++) {
        req_t *r = &s_req[i];
        if (r->state == NCM_REQ_FREE || r->id != id) continue;
        st = r->state;
        if (body) *body = r->body;
        if (len) *len = r->len;
        if (http_status) *http_status = st == NCM_REQ_FAILED ? r->err : r->status;
        break;
    }
    nano_mutex_unlock(&s_req_mx);
    return st;
}

static void api_free(int id)
{
    nano_mutex_lock(&s_req_mx);
    for (int i = 0; i < MAX_REQS; i++) {
        req_t *r = &s_req[i];
        if (r->state == NCM_REQ_FREE || r->id != id) continue;
        if (r->state == NCM_REQ_PENDING) {
            /* still running: let the worker finish, then drop it */
            if (!r->taken) { free(r->uri); free(r->params); r->state = NCM_REQ_FREE; }
            else r->id = -1;         /* orphaned; reaped below when done */
            break;
        }
        free(r->uri); free(r->params); free(r->body);
        memset(r, 0, sizeof *r);
        break;
    }
    /* reap orphans */
    for (int i = 0; i < MAX_REQS; i++) {
        req_t *r = &s_req[i];
        if (r->id == -1 && (r->state == NCM_REQ_DONE || r->state == NCM_REQ_FAILED)) {
            free(r->uri); free(r->params); free(r->body);
            memset(r, 0, sizeof *r);
        }
    }
    nano_mutex_unlock(&s_req_mx);
}

static bool api_logged_in(void)
{
    nano_mutex_lock(&s_jar_mx);
    bool r = jar_get("MUSIC_U") != NULL;
    nano_mutex_unlock(&s_jar_mx);
    return r;
}

static void api_logout(void)
{
    nano_mutex_lock(&s_jar_mx);
    jar_del("MUSIC_U");
    jar_del("__csrf");
    jar_del("MUSIC_A_T");
    jar_del("MUSIC_R_T");
    jar_save();
    nano_mutex_unlock(&s_jar_mx);
}

static const char *api_cookie(void)
{
    nano_mutex_lock(&s_jar_mx);
    size_t n = 0;
    s_cookie_str[0] = 0;
    for (int i = 0; i < s_njar && n < sizeof s_cookie_str - 1; i++)
        n += (size_t)snprintf(s_cookie_str + n, sizeof s_cookie_str - n, "%s%s=%s", i ? "; " : "",
                              s_jar[i].name, s_jar[i].value);
    nano_mutex_unlock(&s_jar_mx);
    return s_cookie_str;
}

void ncm_init(nanoncm_api_t *a)
{
    nano_mutex_init(&s_jar_mx);
    nano_mutex_init(&s_req_mx);
    nano_sem_init(&s_work);
    nano_mutex_lock(&s_jar_mx);
    jar_load();
    ensure_device_id();
    nano_mutex_unlock(&s_jar_mx);
    a->ncm_call = api_call;
    a->req_poll = api_poll;
    a->req_free = api_free;
    a->ncm_logged_in = api_logged_in;
    a->ncm_logout = api_logout;
    a->ncm_cookie = api_cookie;
    nano_log("ncm: init, %d cookies, logged in %d", s_njar, jar_get("MUSIC_U") != NULL);
}
