/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Erik Thiart */
/*
 * Waveglass Transcriber: turns a Waveglass Station's recordings into text with a large
 * Whisper model, on a computer of yours that has the room for it (a server, a spare PC).
 * The model is loaded once and stays loaded; Stations send their recordings over HTTPS
 * and get the text back.
 *
 *   waveglass-transcriber serve            run it (the systemd service does this)
 *   waveglass-transcriber add "Kitchen"    let a Station in; prints its connect code
 *   waveglass-transcriber list             the Stations that may use it
 *   waveglass-transcriber remove "Kitchen" shut one out
 *
 * Security: every request but none needs a Station's token (64 hex characters, made by
 * `add`). The server makes its own TLS certificate on first start; the connect code
 * carries the fingerprint of its key, and the Station accepts that key and no other,
 * the way SSH remembers a server. Recordings are kept in memory only and never stored.
 *
 * whisper.cpp: https://github.com/ggml-org/whisper.cpp (MIT)
 */
#define _GNU_SOURCE
#include "../src/json.h"
#include "whisper.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <netinet/in.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define VERSION   "0.1.0"
#define PORT      8458
#define MAX_BODY  (32 << 20)      /* about 17 minutes of 16 kHz audio */
#define MAX_QUEUE 16

static char g_dir[1024], g_model[1024], g_vad[1024], g_name[64], g_model_name[64];
static int  g_port = PORT, g_plain, g_threads;
static SSL_CTX *g_tls;
static struct whisper_context *g_ctx;
static pthread_mutex_t g_whisper = PTHREAD_MUTEX_INITIALIZER, g_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_waiting, g_busy;

static double now_s(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return tv.tv_sec + tv.tv_usec / 1e6;
}

static void logmsg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void logmsg(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

static void path_in(char *out, size_t n, const char *name) { snprintf(out, n, "%s/%s", g_dir, name); }

static void mkdir_p(const char *path)
{
    char tmp[1100];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + 1; *p; p++)
        if (*p == '/') { *p = 0; mkdir(tmp, 0755); *p = '/'; }
    mkdir(tmp, 0700);
}

/* ---- Stations allowed in (stations.json, mode 0600) ---- */

typedef struct { char name[64], token[68]; double added, seen; long clips; double audio; } station_t;
static station_t *st; static int nst;
static double stations_mtime;
static double mtime_of(const struct stat *sb) { return sb->st_mtim.tv_sec + sb->st_mtim.tv_nsec / 1e9 + sb->st_size * 1e-12; }

static void stations_load(void)
{
    char p[1100]; path_in(p, sizeof p, "stations.json");
    struct stat sb;
    if (stat(p, &sb) != 0) { nst = 0; stations_mtime = 0; return; }
    if (mtime_of(&sb) == stations_mtime && st) return;        /* `add` or `remove` while serving: picked up here */
    stations_mtime = mtime_of(&sb);
    char *txt = read_file(p, NULL);
    jval *j = json_parse(txt);
    free(txt);
    free(st); st = NULL; nst = 0;
    int n = json_len(j);
    st = calloc((size_t)n + 1, sizeof *st);
    for (jval *e = j ? j->child : NULL; e; e = e->next) {
        const char *name = json_str(e, "name"), *tok = json_str(e, "token");
        if (!name || !tok || strlen(tok) != 64) continue;
        station_t *s = &st[nst++];
        snprintf(s->name, sizeof s->name, "%s", name);
        snprintf(s->token, sizeof s->token, "%s", tok);
        s->added = json_num(e, "added", 0); s->seen = json_num(e, "seen", 0);
        s->clips = (long)json_num(e, "clips", 0); s->audio = json_num(e, "audio", 0);
    }
    json_free(j);
}

static void stations_save(void)
{
    sbuf b; sb_init(&b);
    sb_puts(&b, "[\n");
    for (int i = 0; i < nst; i++) {
        sb_puts(&b, "  {\"name\": "); sb_jstr(&b, st[i].name);
        sb_puts(&b, ", \"token\": "); sb_jstr(&b, st[i].token);
        sb_puts(&b, ", \"added\": "); sb_jnum(&b, st[i].added);
        sb_puts(&b, ", \"seen\": "); sb_jnum(&b, st[i].seen);
        sb_printf(&b, ", \"clips\": %ld, \"audio\": ", st[i].clips); sb_jnum(&b, round(st[i].audio));
        sb_puts(&b, i + 1 < nst ? "},\n" : "}\n");
    }
    sb_puts(&b, "]\n");
    char p[1100]; path_in(p, sizeof p, "stations.json");
    mode_t old = umask(077);
    write_file_atomic(p, b.s, b.len);
    umask(old);
    chmod(p, 0600);
    struct stat sb2;
    if (stat(p, &sb2) == 0) stations_mtime = mtime_of(&sb2);
    sb_free(&b);
}

/* the Station a request comes from, or -1 (caller holds g_lock) */
static int authorise(const char *req)
{
    const char *h = strcasestr(req, "\r\nAuthorization: Bearer ");
    if (!h) return -1;
    h += 24;
    for (int k = 0; k < 64; k++) if (!isxdigit((unsigned char)h[k])) return -1;
    stations_load();
    int who = -1;
    for (int i = 0; i < nst; i++) {
        unsigned char d = 0;
        for (int k = 0; k < 64; k++) d |= (unsigned char)(st[i].token[k] ^ h[k]);
        if (!d && !isxdigit((unsigned char)h[64])) who = i;
    }
    return who;
}

/* ---- TLS: its own certificate, and the fingerprint Stations pin ---- */

static int make_certificate(void)
{
    char cert[1100], key[1100];
    path_in(cert, sizeof cert, "cert.pem");
    path_in(key, sizeof key, "key.pem");
    if (access(cert, R_OK) == 0 && access(key, R_OK) == 0) return 0;
    EVP_PKEY *pk = EVP_EC_gen("P-256");
    X509 *x = X509_new();
    if (!pk || !x) return -1;
    ASN1_INTEGER_set(X509_get_serialNumber(x), (long)time(NULL));
    X509_gmtime_adj(X509_getm_notBefore(x), 0);
    X509_gmtime_adj(X509_getm_notAfter(x), 100L * 365 * 86400);   /* the pin is what counts, not the dates */
    X509_set_pubkey(x, pk);
    X509_NAME *nm = X509_get_subject_name(x);
    X509_NAME_add_entry_by_txt(nm, "CN", MBSTRING_ASC, (const unsigned char *)"Waveglass Transcriber", -1, -1, 0);
    X509_set_issuer_name(x, nm);
    int ok = X509_sign(x, pk, EVP_sha256()) > 0;
    mode_t old = umask(077);
    FILE *f = fopen(key, "w");
    if (f) { ok &= PEM_write_PrivateKey(f, pk, NULL, NULL, 0, NULL, NULL); fclose(f); } else ok = 0;
    f = fopen(cert, "w");
    if (f) { ok &= PEM_write_X509(f, x); fclose(f); } else ok = 0;
    umask(old);
    X509_free(x);
    EVP_PKEY_free(pk);
    if (ok) logmsg("made a certificate for this transcriber (%s)", cert);
    return ok ? 0 : -1;
}

/* sha256 of the certificate's public key (SubjectPublicKeyInfo), as curl --pinnedpubkey wants */
static int fingerprint(char out[65])
{
    char cert[1100]; path_in(cert, sizeof cert, "cert.pem");
    FILE *f = fopen(cert, "r");
    if (!f) return -1;
    X509 *x = PEM_read_X509(f, NULL, NULL, NULL);
    fclose(f);
    if (!x) return -1;
    unsigned char *der = NULL;
    int n = i2d_X509_PUBKEY(X509_get_X509_PUBKEY(x), &der);
    unsigned char md[32]; unsigned int mdl = 0;
    int ok = n > 0 && EVP_Digest(der, (size_t)n, md, &mdl, EVP_sha256(), NULL) && mdl == 32;
    OPENSSL_free(der);
    X509_free(x);
    if (!ok) return -1;
    for (int i = 0; i < 32; i++) sprintf(out + 2 * i, "%02x", md[i]);
    return 0;
}

/* ---- connections ---- */

typedef struct { int fd; SSL *ssl; } conn_t;

static ssize_t c_read(conn_t *c, char *p, size_t n)
{
    if (c->ssl) { int r = SSL_read(c->ssl, p, (int)n); return r > 0 ? r : -1; }
    return recv(c->fd, p, n, 0);
}

static void c_write(conn_t *c, const char *p, size_t n)
{
    while (n) {
        ssize_t w = c->ssl ? SSL_write(c->ssl, p, (int)n) : send(c->fd, p, n, MSG_NOSIGNAL);
        if (w <= 0) return;
        p += w; n -= (size_t)w;
    }
}

static void reply(conn_t *c, int code, sbuf *b)
{
    const char *msg = code == 200 ? "OK" : code == 401 ? "Unauthorized" : code == 404 ? "Not Found" : code == 413 ? "Payload Too Large"
                    : code == 415 ? "Unsupported Media Type" : code == 503 ? "Service Unavailable" : code == 500 ? "Internal Server Error" : "Bad Request";
    char head[300];
    int n = snprintf(head, sizeof head, "HTTP/1.1 %d %s\r\nContent-Type: application/json; charset=utf-8\r\nContent-Length: %zu\r\n"
                     "Cache-Control: no-store\r\nConnection: close\r\n\r\n", code, msg, b->len);
    c_write(c, head, (size_t)n);
    c_write(c, b->s, b->len);
}

static void reply_error(conn_t *c, int code, const char *msg)
{
    sbuf b; sb_init(&b);
    sb_puts(&b, "{\"error\":"); sb_jstr(&b, msg); sb_puts(&b, "}");
    reply(c, code, &b);
    sb_free(&b);
}

/* ---- audio ---- */

static uint32_t le32(const unsigned char *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t le16(const unsigned char *p) { return (uint16_t)(p[0] | p[1] << 8); }

/* 16-bit PCM WAV, mono or stereo, any rate -> 16 kHz mono float. NULL if it can't read it. */
static float *wav_to_pcm(const unsigned char *d, size_t n, int *nout, const char **why)
{
    *why = "That isn't a WAV recording.";
    if (n < 44 || memcmp(d, "RIFF", 4) || memcmp(d + 8, "WAVE", 4)) return NULL;
    unsigned ch = 0, rate = 0, bits = 0, fmt = 0;
    const unsigned char *data = NULL; size_t dlen = 0;
    for (size_t p = 12; p + 8 <= n; ) {
        uint32_t len = le32(d + p + 4);
        if (!memcmp(d + p, "fmt ", 4) && len >= 16 && p + 8 + 16 <= n) {
            fmt = le16(d + p + 8); ch = le16(d + p + 10); rate = le32(d + p + 12); bits = le16(d + p + 22);
        } else if (!memcmp(d + p, "data", 4)) {
            data = d + p + 8;
            dlen = len <= n - p - 8 ? len : n - p - 8;
            break;
        }
        p += 8 + (size_t)len + (len & 1);
    }
    *why = "Send 16-bit PCM WAV, like Station's recordings.";
    if (!data || fmt != 1 || bits != 16 || ch < 1 || ch > 2 || rate < 4000 || rate > 192000) return NULL;
    size_t frames = dlen / (2 * ch);
    size_t out = (size_t)((double)frames * 16000 / rate);
    if (!out) { *why = "That recording is empty."; return NULL; }
    float *pcm = malloc(out * sizeof *pcm);
    if (!pcm) return NULL;
    for (size_t i = 0; i < out; i++) {          /* linear interpolation is plenty for speech */
        double pos = (double)i * rate / 16000;
        size_t k = (size_t)pos;
        double f = pos - (double)k;
        float a = 0, b = 0;
        for (unsigned c = 0; c < ch; c++) {
            a += (int16_t)le16(data + 2 * (k * ch + c));
            b += k + 1 < frames ? (int16_t)le16(data + 2 * ((k + 1) * ch + c)) : 0;
        }
        pcm[i] = (float)((a + (b - a) * f) / ch / 32768.0);
    }
    *nout = (int)out;
    return pcm;
}

/* ---- text ---- */

/* one short phrase said three or more times: whisper stuck in a loop (same check as Station) */
static int is_loop(const char *text)
{
    char w[64][24];
    int n = 0;
    for (const char *p = text; *p && n < 64; ) {
        while (*p && !isalnum((unsigned char)*p)) p++;
        int l = 0;
        while (isalnum((unsigned char)*p) || *p == '\'') {
            if (l < 23) w[n][l++] = (char)tolower((unsigned char)*p);
            p++;
        }
        if (l) { w[n][l] = 0; n++; }
    }
    for (int per = 1; per <= 8 && per * 3 <= n; per++) {
        int same = 0;
        for (int i = per; i < n; i++) same += !strcmp(w[i], w[i - per]);
        if (same * 10 >= (n - per) * 7) return 1;
    }
    return 0;
}

/* A real sentence that runs on into a loop ("... we're there, we're there, we're there"):
   keep one copy of the phrase. is_loop only drops a segment that is all repeats. */
static void trim_tail(char *t)
{
    char *at[256];
    char wd[256][24];
    int n = 0;
    for (char *p = t; *p; ) {
        while (*p && !isalnum((unsigned char)*p)) p++;
        if (!*p) break;
        if (n == 256) { memmove(at, at + 128, 128 * sizeof *at); memmove(wd, wd + 128, sizeof wd / 2); n = 128; }
        at[n] = p;
        int l = 0;
        while (isalnum((unsigned char)*p) || *p == '\'') {
            if (l < 23) wd[n][l++] = (char)tolower((unsigned char)*p);
            p++;
        }
        wd[n][l] = 0;
        n++;
    }
    for (int per = 1; per <= 8; per++) {
        int reps = 1;
        while ((reps + 1) * per <= n) {
            int same = 1;
            for (int i = 0; i < per && same; i++)
                same = !strcmp(wd[n - 1 - i], wd[n - 1 - i - reps * per]);
            if (!same) break;
            reps++;
        }
        if (reps >= 3) {
            char *cut = at[n - (reps - 1) * per];
            while (cut > t && (cut[-1] == ' ' || cut[-1] == ',')) cut--;
            *cut = 0;
            return;
        }
    }
}

/* one line, without sound labels ("(music)", "[BLANK_AUDIO]", "*static*", notes) */
static void clean(char *t)
{
    char *o = t;
    for (char *p = t; *p; p++) {
        char close = *p == '(' ? ')' : *p == '[' ? ']' : *p == '*' ? '*' : 0;
        char *e = close ? strchr(p + 1, close) : NULL;
        if (e) { p = e; continue; }
        if (!strncmp(p, "\xe2\x99\xaa", 3)) { p += 2; continue; }
        char c = *p == '\n' || *p == '\r' ? ' ' : *p;
        if (c == ' ' && (o == t || o[-1] == ' ')) continue;
        *o++ = c;
    }
    while (o > t && o[-1] == ' ') o--;
    *o = 0;
}

/* What the large models say over hiss: on the 60 test recordings large-v3-turbo wrote
   "Thank you." on 10 of the 43 with nobody talking (transcribe-eval, 2026-12-06). */
static int filler(const char *t)
{
    char k[64]; size_t n = 0;
    for (; *t && n + 1 < sizeof k; t++) if (isalpha((unsigned char)*t)) k[n++] = (char)tolower((unsigned char)*t);
    k[n] = 0;
    static const char *f[] = { "thankyou", "thankyouthankyou", "thankyouthankyouthankyou", "thanksforwatching", "you", "bye", NULL };
    for (int i = 0; f[i]; i++) if (!strcmp(k, f[i])) return 1;
    return 0;
}

typedef struct { double t0, limit; } abort_t;
static bool too_long(void *u) { abort_t *a = u; return now_s() - a->t0 > a->limit; }

/* ---- requests ---- */

static void api_status(conn_t *c)
{
    sbuf b; sb_init(&b);
    pthread_mutex_lock(&g_lock);
    sb_puts(&b, "{\"app\":\"Waveglass Transcriber\",\"version\":\"" VERSION "\",\"model\":"); sb_jstr(&b, g_model_name);
    sb_puts(&b, ",\"server\":"); sb_jstr(&b, g_name);
    sb_printf(&b, ",\"busy\":%s,\"waiting\":%d,\"languages\":[\"en\",\"af\",\"auto\"]}", g_busy ? "true" : "false", g_waiting);
    pthread_mutex_unlock(&g_lock);
    reply(c, 200, &b);
    sb_free(&b);
}

static void api_transcribe(conn_t *c, int who, const char *req, const unsigned char *body, size_t blen)
{
    char lang[8] = "en";
    const char *h = strcasestr(req, "\r\nX-Language: ");
    if (h) {
        h += 14;
        int k = 0;
        while (k < 7 && isalpha((unsigned char)h[k])) { lang[k] = (char)tolower((unsigned char)h[k]); k++; }
        lang[k] = 0;
        if (strcmp(lang, "auto") && whisper_lang_id(lang) < 0) { reply_error(c, 400, "Unknown language."); return; }
    }
    if (strstr(g_model_name, ".en") && strcmp(lang, "en")) { reply_error(c, 400, "This transcriber's model only knows English."); return; }
    const char *why;
    int n = 0;
    float *pcm = wav_to_pcm(body, blen, &n, &why);
    if (!pcm) { reply_error(c, 415, why); return; }

    pthread_mutex_lock(&g_lock);
    if (g_waiting >= MAX_QUEUE) { pthread_mutex_unlock(&g_lock); free(pcm); reply_error(c, 503, "Busy. Try again in a minute."); return; }
    g_waiting++;
    pthread_mutex_unlock(&g_lock);

    pthread_mutex_lock(&g_whisper);
    pthread_mutex_lock(&g_lock); g_waiting--; g_busy = 1; pthread_mutex_unlock(&g_lock);
    double secs = n / 16000.0, t0 = now_s();
    struct whisper_full_params p = whisper_full_default_params(WHISPER_SAMPLING_BEAM_SEARCH);
    p.n_threads = g_threads;
    p.language = lang;
    p.no_timestamps = true;
    p.print_progress = p.print_realtime = p.print_special = p.print_timestamps = false;
    p.temperature_inc = 0;     /* no fallback: on radio noise that is what runs on into loops */
    p.no_context = true;
    if (g_vad[0]) { p.vad = true; p.vad_model_path = g_vad; }
    /* the encoder sized to the recording instead of whisper's fixed 30 s window (50 steps a
       second, plus a second of slack): on a CPU the encoder is most of the time, and a radio
       call is seldom more than a few seconds. Station does the same on the Pi. */
    /* give up after 3x the recording's length, at least a minute */
    abort_t ab = { t0, secs * 3 > 60 ? secs * 3 : 60 };
    p.abort_callback = too_long;
    p.abort_callback_user_data = &ab;
    int rc = whisper_full(g_ctx, p, pcm, n);
    sbuf text; sb_init(&text); sb_puts(&text, "");
    const char *detected = lang;
    if (rc == 0) {
        for (int i = 0; i < whisper_full_n_segments(g_ctx); i++) {
            const char *seg = whisper_full_get_segment_text(g_ctx, i);
            if (seg && !is_loop(seg)) { sb_puts(&text, seg); sb_puts(&text, " "); }
        }
        int id = whisper_full_lang_id(g_ctx);
        if (id >= 0) detected = whisper_lang_str(id);
    }
    pthread_mutex_lock(&g_lock); g_busy = 0; pthread_mutex_unlock(&g_lock);
    pthread_mutex_unlock(&g_whisper);
    free(pcm);
    double took = now_s() - t0;
    clean(text.s);
    trim_tail(text.s);
    if (filler(text.s)) text.s[0] = 0;

    pthread_mutex_lock(&g_lock);
    stations_load();
    if (who < nst) { st[who].seen = now_s(); st[who].clips++; st[who].audio += secs; stations_save(); }
    const char *sname = who < nst ? st[who].name : "?";
    logmsg("%s: %.1f s of audio in %.1f s%s: %s", sname, secs, took, rc ? " (gave up)" : "", text.s);
    pthread_mutex_unlock(&g_lock);

    if (rc != 0 && !text.s[0]) { sb_free(&text); reply_error(c, 500, "Whisper couldn't finish this one."); return; }
    sbuf b; sb_init(&b);
    sb_puts(&b, "{\"text\":"); sb_jstr(&b, text.s);
    sb_puts(&b, ",\"language\":"); sb_jstr(&b, detected);
    sb_puts(&b, ",\"model\":"); sb_jstr(&b, g_model_name);
    sb_puts(&b, ",\"server\":"); sb_jstr(&b, g_name);
    sb_puts(&b, ",\"audio\":"); sb_jnum(&b, round(secs * 10) / 10);
    sb_puts(&b, ",\"seconds\":"); sb_jnum(&b, round(took * 10) / 10);
    sb_puts(&b, "}");
    reply(c, 200, &b);
    sb_free(&b);
    sb_free(&text);
}

static void *conn_main(void *arg)
{
    conn_t c = { (int)(intptr_t)arg, NULL };
    struct timeval tv = { 30, 0 };
    setsockopt(c.fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(c.fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    if (g_tls) {
        c.ssl = SSL_new(g_tls);
        SSL_set_fd(c.ssl, c.fd);
        if (SSL_accept(c.ssl) <= 0) goto out;
    }
    sbuf req; sb_init(&req);
    char tmp[16384];
    size_t head_end = 0, want = 0;
    for (;;) {
        ssize_t n = c_read(&c, tmp, sizeof tmp);
        if (n <= 0) break;
        sb_putn(&req, tmp, (size_t)n);
        if (!head_end) {
            char *e = strstr(req.s, "\r\n\r\n");
            if (e) {
                head_end = (size_t)(e - req.s) + 4;
                char *cl = strcasestr(req.s, "\r\nContent-Length:");
                want = head_end + (cl && cl < e ? (size_t)strtoul(cl + 17, NULL, 10) : 0);
                if (want - head_end > MAX_BODY) { reply_error(&c, 413, "That recording is too long."); goto done; }
            } else if (req.len > 32768) goto done;
        }
        if (head_end && req.len >= want) break;
    }
    if (!head_end || req.len < want) goto done;
    char method[8] = "", path[256] = "";
    sscanf(req.s, "%7s %255s", method, path);
    char *q = strchr(path, '?');
    if (q) *q = 0;
    pthread_mutex_lock(&g_lock);
    int who = authorise(req.s);
    pthread_mutex_unlock(&g_lock);
    if (who < 0) reply_error(&c, 401, "This Station isn't on the transcriber's list. Run waveglass-transcriber add on the server and paste the new code.");
    else if (!strcmp(method, "GET") && !strcmp(path, "/v1/status")) api_status(&c);
    else if (!strcmp(method, "POST") && !strcmp(path, "/v1/transcribe"))
        api_transcribe(&c, who, req.s, (const unsigned char *)req.s + head_end, want - head_end);
    else reply_error(&c, 404, "Unknown request.");
done:
    sb_free(&req);
out:
    if (c.ssl) { SSL_shutdown(c.ssl); SSL_free(c.ssl); }
    close(c.fd);
    return NULL;
}

static volatile sig_atomic_t g_quit;
static void on_signal(int s) { (void)s; g_quit = 1; }

static int serve(void)
{
    if (!g_model[0] || access(g_model, R_OK)) { logmsg("no model: pass -m /path/to/ggml-large-v3-turbo.bin (see transcriber/README.md)"); return 1; }
    if (!g_plain) {
        if (make_certificate()) { logmsg("couldn't make a certificate in %s", g_dir); return 1; }
        g_tls = SSL_CTX_new(TLS_server_method());
        SSL_CTX_set_min_proto_version(g_tls, TLS1_2_VERSION);
        char cert[1100], key[1100];
        path_in(cert, sizeof cert, "cert.pem"); path_in(key, sizeof key, "key.pem");
        if (SSL_CTX_use_certificate_file(g_tls, cert, SSL_FILETYPE_PEM) <= 0 || SSL_CTX_use_PrivateKey_file(g_tls, key, SSL_FILETYPE_PEM) <= 0) {
            logmsg("couldn't load %s", cert); return 1;
        }
    }
    const char *m = strrchr(g_model, '/');
    m = m ? m + 1 : g_model;
    if (!strncmp(m, "ggml-", 5)) m += 5;
    const char *dot = strstr(m, ".bin");
    snprintf(g_model_name, sizeof g_model_name, "%.*s", (int)(dot ? dot - m : (long)strlen(m)), m);
    double t0 = now_s();
    struct whisper_context_params cp = whisper_context_default_params();
    g_ctx = whisper_init_from_file_with_params(g_model, cp);
    if (!g_ctx) { logmsg("couldn't load %s", g_model); return 1; }
    logmsg("%s loaded in %.1f s; %d threads%s", g_model_name, now_s() - t0, g_threads, g_vad[0] ? ", Silero voice detector on" : "");

    int one = 1, zero = 0, s = socket(AF_INET6, SOCK_STREAM, 0), bound = -1;
    if (s >= 0) {                     /* IPv6 and IPv4 on one socket */
        setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof zero);
        struct sockaddr_in6 sa = { .sin6_family = AF_INET6, .sin6_port = htons((uint16_t)g_port), .sin6_addr = in6addr_any };
        bound = bind(s, (struct sockaddr *)&sa, sizeof sa);
        if (bound < 0) close(s);
    }
    if (bound < 0) {                  /* no IPv6 on this machine */
        s = socket(AF_INET, SOCK_STREAM, 0);
        setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        struct sockaddr_in sa = { .sin_family = AF_INET, .sin_port = htons((uint16_t)g_port), .sin_addr.s_addr = htonl(INADDR_ANY) };
        bound = bind(s, (struct sockaddr *)&sa, sizeof sa);
    }
    if (bound < 0 || listen(s, 32) < 0) { logmsg("can't listen on port %d: %s", g_port, strerror(errno)); return 1; }
    pthread_mutex_lock(&g_lock); stations_load(); int n = nst; pthread_mutex_unlock(&g_lock);
    logmsg("Waveglass Transcriber " VERSION " on port %d (%s) as \"%s\", %d Station%s allowed", g_port, g_plain ? "plain http" : "https", g_name, n, n == 1 ? "" : "s");
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    while (!g_quit) {
        struct pollfd p = { s, POLLIN, 0 };
        if (poll(&p, 1, 500) <= 0) continue;
        int fd = accept(s, NULL, NULL);
        if (fd < 0) continue;
        pthread_t t;
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&t, &at, conn_main, (void *)(intptr_t)fd) != 0) close(fd);
        pthread_attr_destroy(&at);
    }
    close(s);
    whisper_free(g_ctx);
    return 0;
}

/* ---- add, list, remove ---- */

static int add_station(const char *name, const char *address)
{
    if (!name || !*name || strlen(name) > 60) { fprintf(stderr, "Give the Station a name, for example: waveglass-transcriber add \"Kitchen\"\n"); return 1; }
    if (!g_plain && make_certificate()) { fprintf(stderr, "couldn't make a certificate in %s\n", g_dir); return 1; }
    stations_load();
    for (int i = 0; i < nst; i++)
        if (!strcmp(st[i].name, name)) { fprintf(stderr, "There is already a Station called \"%s\". Remove it first, or pick another name.\n", name); return 1; }
    /* the address the Station reaches this computer on: --address, else the last one used, else its hostname */
    char cfg[1100], addr[200] = "";
    path_in(cfg, sizeof cfg, "address");
    if (address && *address) snprintf(addr, sizeof addr, "%s", address);
    else { char *a = read_file(cfg, NULL); if (a) { snprintf(addr, sizeof addr, "%s", a); free(a); } }
    addr[strcspn(addr, "\r\n")] = 0;
    if (!addr[0]) gethostname(addr, sizeof addr - 1);
    if (address && *address) write_file_atomic(cfg, addr, strlen(addr));
    unsigned char r[32];
    FILE *f = fopen("/dev/urandom", "r");
    if (!f || fread(r, 1, 32, f) != 32) { fprintf(stderr, "no random numbers\n"); return 1; }
    fclose(f);
    station_t *n = realloc(st, sizeof *st * (size_t)(nst + 1));
    if (!n) return 1;
    st = n;
    station_t *s = &st[nst++];
    memset(s, 0, sizeof *s);
    snprintf(s->name, sizeof s->name, "%s", name);
    for (int i = 0; i < 32; i++) sprintf(s->token + 2 * i, "%02x", r[i]);
    s->added = (double)time(NULL);
    stations_save();
    char fp[65] = "";
    if (!g_plain && fingerprint(fp)) { fprintf(stderr, "couldn't read the certificate\n"); return 1; }
    /* host, host:port, an IPv6 address, or [v6]:port */
    char hostport[260];
    const char *colon = strchr(addr, ':');
    if (addr[0] == '[' && strstr(addr, "]:")) snprintf(hostport, sizeof hostport, "%s", addr);
    else if (colon && colon != strrchr(addr, ':')) snprintf(hostport, sizeof hostport, "[%s]:%d", addr, g_port);
    else if (colon) snprintf(hostport, sizeof hostport, "%s", addr);
    else snprintf(hostport, sizeof hostport, "%s:%d", addr, g_port);
    printf("Added \"%s\". In that Station's dashboard, go to Settings > Recordings > Your own transcriber and paste this code:\n\n", name);
    printf("  %s://%s#%s%s%s\n\n", g_plain ? "http" : "https", hostport, s->token, g_plain ? "" : ".", fp);
    printf("The Station reaches this computer at %s. If that's not right, add it again with --address name-or-ip.\n", hostport);
    return 0;
}

static int list_stations(void)
{
    stations_load();
    if (!nst) { printf("No Stations yet. Add one with: waveglass-transcriber add \"Kitchen\"\n"); return 0; }
    for (int i = 0; i < nst; i++) {
        char seen[40] = "never";
        if (st[i].seen) { time_t t = (time_t)st[i].seen; struct tm tm; localtime_r(&t, &tm); strftime(seen, sizeof seen, "%Y-%m-%d %H:%M", &tm); }
        printf("%-24s last heard from %s, %ld recordings, %.0f minutes of audio\n", st[i].name, seen, st[i].clips, st[i].audio / 60);
    }
    return 0;
}

static int remove_station(const char *name)
{
    stations_load();
    for (int i = 0; name && i < nst; i++)
        if (!strcmp(st[i].name, name)) {
            memmove(&st[i], &st[i + 1], sizeof *st * (size_t)(nst - i - 1));
            nst--;
            stations_save();
            printf("Removed \"%s\". Its code no longer works.\n", name);
            return 0;
        }
    fprintf(stderr, "No Station called \"%s\". See: waveglass-transcriber list\n", name ? name : "");
    return 1;
}

static void usage(void)
{
    fprintf(stderr,
        "Waveglass Transcriber " VERSION ": large-model transcripts for Waveglass Stations\n\n"
        "  waveglass-transcriber serve [-m model] [-v vad-model] [-t threads] [-p port] [--name name] [--plain]\n"
        "  waveglass-transcriber add NAME [--address host-or-ip[:port]]\n"
        "  waveglass-transcriber list\n"
        "  waveglass-transcriber remove NAME\n\n"
        "  -d DIR   where it keeps its certificate and Station list\n"
        "           (default /var/lib/waveglass-transcriber as root, else ~/.local/share/waveglass-transcriber)\n"
        "  --plain  plain http, for a private network or behind a proxy that does https\n");
}

int main(int argc, char **argv)
{
    if (argc < 2) { usage(); return 2; }
    const char *cmd = argv[1], *arg = NULL, *address = NULL;
    const char *home = getenv("HOME");
    if (getenv("WGT_DIR")) snprintf(g_dir, sizeof g_dir, "%s", getenv("WGT_DIR"));
    else if (geteuid() == 0) snprintf(g_dir, sizeof g_dir, "/var/lib/waveglass-transcriber");
    else snprintf(g_dir, sizeof g_dir, "%s/.local/share/waveglass-transcriber", home ? home : ".");
    long cores = sysconf(_SC_NPROCESSORS_ONLN);
    g_threads = cores > 0 ? (int)cores : 4;
    gethostname(g_name, sizeof g_name - 1);
    char *dot = strchr(g_name, '.');
    if (dot) *dot = 0;
    for (int i = 2; i < argc; i++) {
        const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "-m") && v) { snprintf(g_model, sizeof g_model, "%s", v); i++; }
        else if (!strcmp(a, "-v") && v) { snprintf(g_vad, sizeof g_vad, "%s", v); i++; }
        else if (!strcmp(a, "-t") && v) { g_threads = atoi(v) > 0 ? atoi(v) : g_threads; i++; }
        else if (!strcmp(a, "-p") && v) { g_port = atoi(v); i++; }
        else if (!strcmp(a, "-d") && v) { snprintf(g_dir, sizeof g_dir, "%s", v); i++; }
        else if (!strcmp(a, "--name") && v) { snprintf(g_name, sizeof g_name, "%s", v); i++; }
        else if (!strcmp(a, "--address") && v) { address = v; i++; }
        else if (!strcmp(a, "--plain")) g_plain = 1;
        else if (a[0] != '-' && !arg) arg = a;
        else { usage(); return 2; }
    }
    mkdir_p(g_dir);
    if (!strcmp(cmd, "serve")) return serve();
    if (!strcmp(cmd, "add")) return add_station(arg, address);
    if (!strcmp(cmd, "list")) return list_stations();
    if (!strcmp(cmd, "remove")) return remove_station(arg);
    usage();
    return 2;
}
