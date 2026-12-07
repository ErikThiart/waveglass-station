/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Erik Thiart */
/*
 * Remote access: lets an app on another computer (the Waveglass Mac app) find
 * this station on the local network, pair with it once, and then listen through
 * its radio from afar.
 *
 *   discovery   a small mDNS responder advertises _waveglass._tcp on the
 *               dashboard's port (next to Avahi, if it runs; no root needed)
 *   pairing     the dashboard shows a 6-digit code for 5 minutes; the app trades
 *               it for a long random token, kept in remote.json (mode 0600)
 *   listening   GET /api/remote/stream pauses the scanner and streams the
 *               channel as small binary frames: status (JSON), spectrum (8-bit
 *               dB), audio (IMA ADPCM) and, on request, I/Q. Scanning resumes a
 *               few seconds after the last listener leaves.
 *
 * The stream protocol is documented in station/docs/REMOTE.md. Every frame:
 *   u8 type, u8 flags (0), u16 reserved (0), u32 payload length (little endian), payload
 */
#define _GNU_SOURCE
#include "station.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <math.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

extern volatile int g_quit;

/* ---- paired clients ---- */

#define MAX_CLIENTS 32
typedef struct {
    char   id[40];          /* the app's own id (a UUID it keeps) */
    char   name[64];        /* "Erik's iMac" */
    char   token[68];       /* 64 hex characters */
    double added, seen;
} rclient_t;

static pthread_mutex_t rlock = PTHREAD_MUTEX_INITIALIZER;
static rclient_t clients[MAX_CLIENTS];
static int       nclients;
static char      station_id[40];
static char      pair_code[8];
static double    pair_until;
static int       pair_fails;
static int       web_port = 8457;

static void random_bytes(void *p, size_t n)
{
    int f = open("/dev/urandom", O_RDONLY);
    size_t got = 0;
    while (f >= 0 && got < n) {
        ssize_t r = read(f, (char *)p + got, n - got);
        if (r <= 0) break;
        got += (size_t)r;
    }
    if (f >= 0) close(f);
    if (got < n) for (size_t i = got; i < n; i++) ((unsigned char *)p)[i] = (unsigned char)(rand() ^ (int)(now_s() * 1e6));
}

static void clients_save(void)
{
    sbuf b; sb_init(&b);
    sb_puts(&b, "{\"station\":"); sb_jstr(&b, station_id);
    sb_puts(&b, ",\"clients\":[");
    for (int i = 0; i < nclients; i++) {
        rclient_t *c = &clients[i];
        sb_puts(&b, "{\"id\":"); sb_jstr(&b, c->id);
        sb_puts(&b, ",\"name\":"); sb_jstr(&b, c->name);
        sb_puts(&b, ",\"token\":"); sb_jstr(&b, c->token);
        sb_printf(&b, ",\"added\":%.0f,\"seen\":%.0f},", c->added, c->seen);
    }
    sb_trim_comma(&b);
    sb_puts(&b, "]}\n");
    char p[1100];
    snprintf(p, sizeof p, "%s/remote.json", S.dir);
    write_file_atomic(p, b.s, b.len);
    chmod(p, 0600);
    sb_free(&b);
}

static void clients_load(void)
{
    char p[1100];
    snprintf(p, sizeof p, "%s/remote.json", S.dir);
    size_t n;
    char *d = read_file(p, &n);
    jval *j = d ? json_parse(d) : NULL;
    free(d);
    const char *sid = j ? json_str(j, "station") : NULL;
    if (sid && strlen(sid) < sizeof station_id) snprintf(station_id, sizeof station_id, "%s", sid);
    jval *a = j ? json_get(j, "clients") : NULL;
    for (jval *e = a && a->type == J_ARR ? a->child : NULL; e && nclients < MAX_CLIENTS; e = e->next) {
        const char *id = json_str(e, "id"), *name = json_str(e, "name"), *tok = json_str(e, "token");
        if (!id || !tok || strlen(tok) != 64) continue;
        rclient_t *c = &clients[nclients++];
        snprintf(c->id, sizeof c->id, "%s", id);
        snprintf(c->name, sizeof c->name, "%s", name ? name : "A Mac");
        snprintf(c->token, sizeof c->token, "%s", tok);
        c->added = json_num(e, "added", 0);
        c->seen = json_num(e, "seen", 0);
    }
    json_free(j);
    if (!station_id[0]) { uuid_new(station_id); clients_save(); }
}

static int ct_equal(const char *a, const char *b, size_t n)
{
    unsigned char d = 0;
    for (size_t i = 0; i < n; i++) d |= (unsigned char)(a[i] ^ b[i]);
    return d == 0;
}

/* The paired client a request comes from (token in "Authorization: Bearer"), or -1. */
static int authorise(const char *req)
{
    const char *h = strcasestr(req, "\r\nAuthorization: Bearer ");
    if (!h) return -1;
    h += 24;
    char tok[68] = "";
    int k = 0;
    while (k < 64 && isxdigit((unsigned char)h[k])) { tok[k] = h[k]; k++; }
    if (k != 64) return -1;
    int who = -1;
    for (int i = 0; i < nclients; i++)
        if (ct_equal(clients[i].token, tok, 64)) who = i;
    if (who >= 0) clients[who].seen = now_s();
    return who;
}

/* ---- the station's name, for the app and for mDNS ---- */

static void station_name(char *out, size_t n)
{
    char host[64] = "";
    gethostname(host, sizeof host - 1);
    pthread_mutex_lock(&S.lock);
    if (S.set.place[0]) snprintf(out, n, "%s", S.set.place);
    else snprintf(out, n, "Waveglass Station on %s", host[0] ? host : "Linux");
    pthread_mutex_unlock(&S.lock);
}

/* ---- alerts: what the station sent (or would send) to a phone ---- */

#define MAX_ALERTS 100
static struct { double t; char title[96], body[220]; } alerts[MAX_ALERTS];
static int nalerts;

void remote_alert(const char *title, const char *body)
{
    pthread_mutex_lock(&rlock);
    if (nalerts == MAX_ALERTS) { memmove(&alerts[0], &alerts[1], sizeof alerts[0] * (MAX_ALERTS - 1)); nalerts--; }
    alerts[nalerts].t = now_s();
    snprintf(alerts[nalerts].title, sizeof alerts[nalerts].title, "%s", title);
    snprintf(alerts[nalerts].body, sizeof alerts[nalerts].body, "%s", body);
    nalerts++;
    sbuf b; sb_init(&b);
    sb_puts(&b, "[");
    for (int i = 0; i < nalerts; i++) {
        sb_printf(&b, "{\"t\":%.0f,\"title\":", alerts[i].t); sb_jstr(&b, alerts[i].title);
        sb_puts(&b, ",\"body\":"); sb_jstr(&b, alerts[i].body); sb_puts(&b, "},");
    }
    sb_trim_comma(&b);
    sb_puts(&b, "]\n");
    char p[1100];
    snprintf(p, sizeof p, "%s/alerts.json", S.dir);
    write_file_atomic(p, b.s, b.len);
    sb_free(&b);
    pthread_mutex_unlock(&rlock);
}

static void alerts_load(void)
{
    char p[1100];
    snprintf(p, sizeof p, "%s/alerts.json", S.dir);
    size_t n;
    char *d = read_file(p, &n);
    jval *j = d ? json_parse(d) : NULL;
    free(d);
    for (jval *e = j && j->type == J_ARR ? j->child : NULL; e && nalerts < MAX_ALERTS; e = e->next) {
        alerts[nalerts].t = json_num(e, "t", 0);
        const char *t = json_str(e, "title"), *bd = json_str(e, "body");
        snprintf(alerts[nalerts].title, sizeof alerts[nalerts].title, "%s", t ? t : "");
        snprintf(alerts[nalerts].body, sizeof alerts[nalerts].body, "%s", bd ? bd : "");
        nalerts++;
    }
    json_free(j);
}

/* ---- the frame hub: the radio thread pushes, every stream reads ---- */

#define SLOTS 384
static struct { uint64_t seq; uint8_t *p; size_t n; int type; } slot[SLOTS];
static uint64_t        next_seq = 1;
static pthread_mutex_t hub = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  hubcv = PTHREAD_COND_INITIALIZER;

#define MAX_LISTENERS 8
static struct { int used, client, iq; uint64_t sent, dropped; double since; } lis[MAX_LISTENERS];
static double  last_left;            /* when the last listener left */
static int     kicked;               /* the dashboard asked to resume scanning */
static remote_tune_t tune = { 145500000, M_NFM, 0, -1, -150, 0, 1 };
static char    controller[64];

void remote_push(int type, const void *hdr, size_t hl, const void *data, size_t dl)
{
    size_t n = 8 + hl + dl;
    uint8_t *p = malloc(n);
    if (!p) return;
    uint32_t len = (uint32_t)(hl + dl);
    p[0] = (uint8_t)type; p[1] = 0; p[2] = 0; p[3] = 0;
    p[4] = (uint8_t)len; p[5] = (uint8_t)(len >> 8); p[6] = (uint8_t)(len >> 16); p[7] = (uint8_t)(len >> 24);
    if (hl) memcpy(p + 8, hdr, hl);
    if (dl) memcpy(p + 8 + hl, data, dl);
    pthread_mutex_lock(&hub);
    int k = (int)(next_seq % SLOTS);
    free(slot[k].p);
    slot[k].p = p; slot[k].n = n; slot[k].seq = next_seq++; slot[k].type = type;
    pthread_cond_broadcast(&hubcv);
    pthread_mutex_unlock(&hub);
}

int remote_wanted(void)
{
    pthread_mutex_lock(&hub);
    int any = 0;
    for (int i = 0; i < MAX_LISTENERS; i++) if (lis[i].used) any = 1;
    /* a short grace after the last one leaves, so a reconnect doesn't restart the scanner */
    int want = !kicked && (any || now_s() - last_left < 4);
    pthread_mutex_unlock(&hub);
    return want;
}

int remote_iq_wanted(void)
{
    int w = 0;
    pthread_mutex_lock(&hub);
    for (int i = 0; i < MAX_LISTENERS; i++) if (lis[i].used && lis[i].iq > w) w = lis[i].iq;
    pthread_mutex_unlock(&hub);
    return w;
}

void remote_get(remote_tune_t *t)
{
    pthread_mutex_lock(&hub);
    *t = tune;
    pthread_mutex_unlock(&hub);
}

/* Names of who is listening, as a JSON array (for the status frame and the dashboard). */
void remote_listeners_json(sbuf *b)
{
    pthread_mutex_lock(&rlock);
    pthread_mutex_lock(&hub);
    sb_puts(b, "[");
    for (int i = 0; i < MAX_LISTENERS; i++) {
        if (!lis[i].used) continue;
        int c = lis[i].client;
        sb_jstr(b, c >= 0 && c < nclients ? clients[c].name : "A Mac");
        sb_puts(b, ",");
    }
    sb_trim_comma(b);
    sb_puts(b, "]");
    pthread_mutex_unlock(&hub);
    pthread_mutex_unlock(&rlock);
}

const char *remote_controller(void) { return controller; }

/* ---- HTTP ---- */

static void send_all(int fd, const void *p, size_t n)
{
    const char *c = p;
    while (n) {
        ssize_t w = send(fd, c, n, MSG_NOSIGNAL);
        if (w <= 0) { if (errno == EINTR) continue; return; }
        c += w; n -= (size_t)w;
    }
}

static int send_ok(int fd, const void *p, size_t n)
{
    const char *c = p;
    while (n) {
        ssize_t w = send(fd, c, n, MSG_NOSIGNAL);
        if (w <= 0) { if (errno == EINTR) continue; return 0; }
        c += w; n -= (size_t)w;
    }
    return 1;
}

static void reply(int fd, int code, sbuf *b)
{
    const char *msg = code == 200 ? "OK" : code == 401 ? "Unauthorized" : code == 403 ? "Forbidden" : code == 409 ? "Conflict" : code == 404 ? "Not Found" : "Bad Request";
    char head[300];
    int n = snprintf(head, sizeof head, "HTTP/1.1 %d %s\r\nContent-Type: application/json; charset=utf-8\r\nContent-Length: %zu\r\n"
                     "Cache-Control: no-store\r\nConnection: close\r\n\r\n", code, msg, b->len);
    send_all(fd, head, (size_t)n);
    send_all(fd, b->s, b->len);
}

static void reply_error(int fd, int code, const char *msg)
{
    sbuf b; sb_init(&b);
    sb_puts(&b, "{\"error\":"); sb_jstr(&b, msg); sb_puts(&b, "}");
    reply(fd, code, &b);
    sb_free(&b);
}

static void reply_okjson(int fd) { sbuf b; sb_init(&b); sb_puts(&b, "{\"ok\":true}"); reply(fd, 200, &b); sb_free(&b); }

static double qnum(const char *query, const char *key, double dflt)
{
    size_t k = strlen(key);
    for (const char *p = query; p && *p; ) {
        if (!strncmp(p, key, k) && p[k] == '=') return atof(p + k + 1);
        p = strchr(p, '&');
        if (p) p++;
    }
    return dflt;
}

static void qstr(const char *query, const char *key, char *out, size_t n)
{
    size_t k = strlen(key);
    out[0] = 0;
    for (const char *p = query; p && *p; ) {
        if (!strncmp(p, key, k) && p[k] == '=') {
            size_t i = 0;
            for (p += k + 1; *p && *p != '&' && i + 1 < n; p++) out[i++] = *p;
            out[i] = 0;
            return;
        }
        p = strchr(p, '&');
        if (p) p++;
    }
}

/* Apply a tuning request (JSON body or query); the radio thread picks it up. */
static const char *apply_tune(jval *j, const char *query, int client)
{
    char who[64] = "";
    pthread_mutex_lock(&rlock);
    if (client >= 0 && client < nclients) snprintf(who, sizeof who, "%s", clients[client].name);
    pthread_mutex_unlock(&rlock);
    pthread_mutex_lock(&hub);
    remote_tune_t t = tune;
    double f = j ? json_num(j, "freq", t.freq) : qnum(query, "freq", t.freq);
    const char *ms = j ? json_str(j, "mode") : NULL;
    char mq[12]; qstr(query, "mode", mq, sizeof mq);
    if (!ms && mq[0]) ms = mq;
    if (ms) { int m = mode_from_name(ms); if (m >= 0) t.mode = m; }
    t.bw = j ? json_num(j, "bw", t.bw) : qnum(query, "bw", t.bw);
    t.gain = (int)(j ? json_num(j, "gain", t.gain) : qnum(query, "gain", t.gain));
    t.squelch = (float)(j ? json_num(j, "squelch", t.squelch) : qnum(query, "squelch", t.squelch));
    const char *err = NULL;
    if (!(f >= 24e6 && f <= 2e9)) err = "That frequency is outside what the receiver tunes (24 MHz to 2 GHz).";
    else {
        t.freq = f;
        if (t.bw < 0 || t.bw > 250000) t.bw = 0;
        if (t.gain > 102) t.gain = 102;
        if (t.gain < -1) t.gain = -1;
        t.gen++;
        tune = t;
        if (who[0]) snprintf(controller, sizeof controller, "%s", who);
    }
    pthread_mutex_unlock(&hub);
    return err;
}

static void api_hello(int fd, int who)
{
    char name[96];
    station_name(name, sizeof name);
    sbuf b; sb_init(&b);
    sb_puts(&b, "{\"app\":\"" APP_NAME "\",\"version\":\"" STATION_VERSION "\",\"api\":1,\"id\":"); sb_jstr(&b, station_id);
    sb_puts(&b, ",\"name\":"); sb_jstr(&b, name);
    pthread_mutex_lock(&S.lock);
    sb_puts(&b, ",\"receiver\":"); sb_jstr(&b, S.rx_label);
    sb_printf(&b, ",\"receiverPresent\":%s", S.receiver_present ? "true" : "false");
    pthread_mutex_unlock(&S.lock);
    sb_printf(&b, ",\"paired\":%s,\"pairing\":%s}", who >= 0 ? "true" : "false", pair_until > now_s() ? "true" : "false");
    reply(fd, 200, &b);
    sb_free(&b);
}

static void api_pair(int fd, const char *body)
{
    jval *j = json_parse(body);
    const char *code = j ? json_str(j, "code") : NULL, *cid = j ? json_str(j, "client") : NULL, *name = j ? json_str(j, "name") : NULL;
    if (!code || !cid || !*cid || strlen(cid) >= 40) { json_free(j); reply_error(fd, 400, "Send the code, the app's id and its name."); return; }
    double now = now_s();
    pthread_mutex_lock(&rlock);
    if (pair_until < now) {
        pthread_mutex_unlock(&rlock); json_free(j);
        reply_error(fd, 403, "No pairing code is showing. Open the station's dashboard, go to Remote access and press Pair a Mac.");
        return;
    }
    if (strlen(code) != 6 || !ct_equal(code, pair_code, 6)) {
        if (++pair_fails >= 5) { pair_until = 0; logmsg("remote: pairing code cancelled after 5 wrong tries"); }
        pthread_mutex_unlock(&rlock); json_free(j);
        reply_error(fd, 403, pair_fails >= 5 ? "Too many wrong codes. Press Pair a Mac on the dashboard for a new one." : "That code isn't right.");
        return;
    }
    int k = -1;
    for (int i = 0; i < nclients; i++) if (!strcmp(clients[i].id, cid)) k = i;
    if (k < 0) {
        if (nclients == MAX_CLIENTS) {          /* full: replace the one unseen longest */
            k = 0;
            for (int i = 1; i < nclients; i++) if (clients[i].seen < clients[k].seen) k = i;
        } else k = nclients++;
    }
    rclient_t *c = &clients[k];
    memset(c, 0, sizeof *c);
    snprintf(c->id, sizeof c->id, "%s", cid);
    snprintf(c->name, sizeof c->name, "%s", name && *name ? name : "A Mac");
    unsigned char r[32];
    random_bytes(r, sizeof r);
    for (int i = 0; i < 32; i++) sprintf(c->token + 2 * i, "%02x", r[i]);
    c->added = c->seen = now;
    pair_until = 0;                    /* one code, one pairing */
    clients_save();
    char sname[96];
    pthread_mutex_unlock(&rlock);
    station_name(sname, sizeof sname);
    pthread_mutex_lock(&rlock);
    sbuf b; sb_init(&b);
    sb_puts(&b, "{\"token\":"); sb_jstr(&b, c->token);
    sb_puts(&b, ",\"station\":{\"id\":"); sb_jstr(&b, station_id);
    sb_puts(&b, ",\"name\":"); sb_jstr(&b, sname);
    sb_puts(&b, "}}");
    logmsg("remote: paired with %s", c->name);
    pthread_mutex_unlock(&rlock);
    json_free(j);
    reply(fd, 200, &b);
    sb_free(&b);
}

/* Dashboard: start pairing, and the list of paired apps. */
static void api_clients(int fd)
{
    sbuf b; sb_init(&b);
    double now = now_s();
    pthread_mutex_lock(&rlock);
    sb_puts(&b, "{\"pairing\":");
    if (pair_until > now) { sb_puts(&b, "{\"code\":"); sb_jstr(&b, pair_code); sb_printf(&b, ",\"until\":%.0f}", pair_until); }
    else sb_puts(&b, "null");
    sb_puts(&b, ",\"clients\":[");
    for (int i = 0; i < nclients; i++) {
        sb_puts(&b, "{\"id\":"); sb_jstr(&b, clients[i].id);
        sb_puts(&b, ",\"name\":"); sb_jstr(&b, clients[i].name);
        sb_printf(&b, ",\"added\":%.0f,\"seen\":%.0f},", clients[i].added, clients[i].seen);
    }
    sb_trim_comma(&b);
    pthread_mutex_unlock(&rlock);
    sb_puts(&b, "],\"listeners\":");
    remote_listeners_json(&b);
    pthread_mutex_lock(&hub);
    sb_puts(&b, ",\"tune\":{\"freq\":"); sb_jnum(&b, tune.freq);
    sb_puts(&b, ",\"mode\":"); sb_jstr(&b, mode_name(tune.mode));
    sb_puts(&b, "}");
    pthread_mutex_unlock(&hub);
    sb_puts(&b, "}");
    reply(fd, 200, &b);
    sb_free(&b);
}

static void api_pair_start(int fd)
{
    unsigned char r[4];
    random_bytes(r, sizeof r);
    uint32_t v = ((uint32_t)r[0] << 24 | (uint32_t)r[1] << 16 | (uint32_t)r[2] << 8 | r[3]) % 1000000;
    pthread_mutex_lock(&rlock);
    snprintf(pair_code, sizeof pair_code, "%06u", v);
    pair_until = now_s() + 300;
    pair_fails = 0;
    pthread_mutex_unlock(&rlock);
    logmsg("remote: pairing open for 5 minutes");
    api_clients(fd);
}

static void api_forget(int fd, const char *body)
{
    jval *j = json_parse(body);
    const char *id = j ? json_str(j, "id") : NULL;
    int found = 0;
    pthread_mutex_lock(&rlock);
    for (int i = 0; id && i < nclients; i++)
        if (!strcmp(clients[i].id, id)) {
            /* listeners point at client indexes: end theirs first */
            pthread_mutex_lock(&hub);
            for (int k = 0; k < MAX_LISTENERS; k++) {
                if (lis[k].used && lis[k].client == i) lis[k].client = -2;        /* stream sees this and stops */
                else if (lis[k].used && lis[k].client > i) lis[k].client--;
            }
            pthread_mutex_unlock(&hub);
            memmove(&clients[i], &clients[i + 1], sizeof clients[0] * (size_t)(nclients - i - 1));
            nclients--;
            found = 1;
            break;
        }
    if (found) clients_save();
    pthread_mutex_unlock(&rlock);
    json_free(j);
    if (found) reply_okjson(fd); else reply_error(fd, 400, "Unknown app.");
}

static void api_alerts(int fd)
{
    sbuf b; sb_init(&b);
    pthread_mutex_lock(&rlock);
    sb_puts(&b, "{\"alerts\":[");
    for (int i = nalerts - 1; i >= 0; i--) {
        sb_printf(&b, "{\"t\":%.0f,\"title\":", alerts[i].t); sb_jstr(&b, alerts[i].title);
        sb_puts(&b, ",\"body\":"); sb_jstr(&b, alerts[i].body); sb_puts(&b, "},");
    }
    sb_trim_comma(&b);
    sb_puts(&b, "]}");
    pthread_mutex_unlock(&rlock);
    reply(fd, 200, &b);
    sb_free(&b);
}

/* A status frame from the stream itself (before the radio has switched over, or at the end). */
static int send_note(int fd, const char *state, const char *message)
{
    sbuf b; sb_init(&b);
    sb_puts(&b, "{\"state\":"); sb_jstr(&b, state);
    sb_puts(&b, ",\"message\":"); sb_jstr(&b, message ? message : "");
    sb_puts(&b, "}");
    uint8_t h[8] = { REMOTE_STATUS, 0, 0, 0, (uint8_t)b.len, (uint8_t)(b.len >> 8), (uint8_t)(b.len >> 16), (uint8_t)(b.len >> 24) };
    int ok = send_ok(fd, h, 8) && send_ok(fd, b.s, b.len);
    sb_free(&b);
    return ok;
}

static void api_stream(int fd, int who, const char *query)
{
    char iqs[12]; qstr(query, "iq", iqs, sizeof iqs);
    int iq = !strcmp(iqs, "wide") ? REMOTE_IQ_WIDE : !strcmp(iqs, "narrow") ? REMOTE_IQ_NARROW : 0;
    if (qnum(query, "freq", 0) > 0) {
        const char *e = apply_tune(NULL, query, who);
        if (e) { reply_error(fd, 400, e); return; }
    }
    pthread_mutex_lock(&hub);
    int me = -1;
    for (int i = 0; i < MAX_LISTENERS; i++) if (!lis[i].used) { me = i; break; }
    if (me < 0) { pthread_mutex_unlock(&hub); reply_error(fd, 409, "Eight apps are listening already."); return; }
    lis[me].used = 1; lis[me].client = who; lis[me].iq = iq; lis[me].sent = lis[me].dropped = 0; lis[me].since = now_s();
    kicked = 0;
    uint64_t cur = next_seq;
    pthread_mutex_unlock(&hub);

    pthread_mutex_lock(&rlock);
    logmsg("remote: %s is listening%s", who >= 0 && who < nclients ? clients[who].name : "an app",
           iq == REMOTE_IQ_WIDE ? " (wide I/Q)" : iq == REMOTE_IQ_NARROW ? " (narrow I/Q)" : "");
    pthread_mutex_unlock(&rlock);

    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    struct timeval tv = { 5, 0 };
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    const char *head = "HTTP/1.1 200 OK\r\nContent-Type: application/vnd.waveglass.stream\r\nCache-Control: no-store\r\n"
                       "X-Waveglass-Stream: 1\r\nConnection: close\r\n\r\n";
    int alive = send_ok(fd, head, strlen(head)) && send_note(fd, "starting", "Pausing the scanner");
    double last_frame = now_s(), last_note = 0;
    const char *why = "";
    uint8_t *buf = NULL;
    size_t cap = 0;
    while (alive && !g_quit) {
        size_t n = 0;
        int dropped = 0, stop = 0;
        pthread_mutex_lock(&hub);
        if (cur < next_seq && next_seq - cur > SLOTS - 8) { cur = next_seq - (SLOTS / 2); dropped = 1; }
        if (cur >= next_seq) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 250000000; if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
            pthread_cond_timedwait(&hubcv, &hub, &ts);
        }
        if (cur < next_seq) {
            int k = (int)(cur % SLOTS);
            if (slot[k].seq == cur) {
                int skip = slot[k].type == REMOTE_IQ && !iq;
                if (!skip) {
                    if (slot[k].n > cap) { cap = slot[k].n * 2; buf = realloc(buf, cap); }
                    memcpy(buf, slot[k].p, slot[k].n);
                    n = slot[k].n;
                }
            }
            cur++;
        }
        if (dropped) lis[me].dropped++;
        if (kicked) { stop = 1; why = "Scanning was resumed from the station's dashboard."; }
        if (lis[me].client == -2) { stop = 1; why = "This Mac was removed from the station's paired apps."; }
        pthread_mutex_unlock(&hub);
        if (stop) { send_note(fd, "ended", why); break; }
        double now = now_s();
        if (n) { alive = send_ok(fd, buf, n); last_frame = now; continue; }
        /* nothing from the radio yet (it finishes what it was doing first): keep the app posted */
        if (now - last_frame > 1 && now - last_note > 1) {
            pthread_mutex_lock(&S.lock);
            char d[200];
            snprintf(d, sizeof d, "%s", S.activity == ACT_NO_RECEIVER ? "The station has no receiver right now" : "Waiting for the receiver");
            pthread_mutex_unlock(&S.lock);
            alive = send_note(fd, "starting", d);
            last_note = now;
        }
        /* a closed connection shows up as readable with no data */
        struct pollfd p = { fd, POLLIN, 0 };
        if (poll(&p, 1, 0) > 0) {
            char c;
            if (recv(fd, &c, 1, MSG_DONTWAIT) <= 0) break;
        }
    }
    free(buf);
    pthread_mutex_lock(&hub);
    lis[me].used = 0;
    last_left = now_s();
    pthread_mutex_unlock(&hub);
    pthread_mutex_lock(&rlock);
    logmsg("remote: %s stopped listening", who >= 0 && who < nclients ? clients[who].name : "an app");
    clients_save();                      /* keeps "last seen" */
    pthread_mutex_unlock(&rlock);
}

/* Returns 1 if the request was a remote one (and has been answered). */
int remote_handle(int fd, const char *method, const char *path, const char *query, const char *req, const char *body)
{
    if (strncmp(path, "/api/remote/", 12) && strcmp(path, "/api/alerts")) return 0;
    const char *p = path + 12;
    int get = !strcmp(method, "GET"), post = !strcmp(method, "POST");
    if (!strcmp(path, "/api/alerts") && get) { api_alerts(fd); return 1; }

    /* the dashboard's own controls (no token: the dashboard is open to the local network) */
    if (post && !strcmp(p, "pair-start")) { api_pair_start(fd); return 1; }
    if (get && !strcmp(p, "clients")) { api_clients(fd); return 1; }
    if (post && !strcmp(p, "forget")) { api_forget(fd, body); return 1; }
    if (post && !strcmp(p, "resume")) {
        pthread_mutex_lock(&hub); kicked = 1; pthread_cond_broadcast(&hubcv); pthread_mutex_unlock(&hub);
        reply_okjson(fd);
        return 1;
    }
    if (post && !strcmp(p, "pair")) { api_pair(fd, body); return 1; }

    pthread_mutex_lock(&rlock);
    int who = authorise(req);
    pthread_mutex_unlock(&rlock);
    if (get && !strcmp(p, "hello")) { api_hello(fd, who); return 1; }
    if (who < 0) { reply_error(fd, 401, "This app isn't paired with the station."); return 1; }

    if (get && !strcmp(p, "stream")) { api_stream(fd, who, query); return 1; }
    if (post && !strcmp(p, "tune")) {
        jval *j = json_parse(body);
        const char *e = apply_tune(j, "", who);
        json_free(j);
        if (e) reply_error(fd, 400, e); else reply_okjson(fd);
        return 1;
    }
    /* transcripts from the app: it fetches the recordings the station's own whisper wrote
       (or hasn't got to), transcribes them with a bigger model on the Mac, and sends the
       text back. The recordings themselves come from /clips/<file>. */
    if (get && !strcmp(p, "transcripts/todo")) {
        int limit = (int)qnum(query, "limit", 50);
        if (limit < 1) limit = 1;
        if (limit > 500) limit = 500;
        sbuf b; sb_init(&b);
        pthread_mutex_lock(&S.lock);
        clips_todo_json(&b, limit);
        pthread_mutex_unlock(&S.lock);
        reply(fd, 200, &b);
        sb_free(&b);
        return 1;
    }
    if (post && !strcmp(p, "transcripts")) {
        jval *j = json_parse(body);
        const char *file = json_str(j, "file"), *text = json_str(j, "text"), *model = json_str(j, "model");
        if (!file || !text) { json_free(j); reply_error(fd, 400, "Send the recording's file and its text."); return 1; }
        char by[80], name[64];
        pthread_mutex_lock(&rlock);
        snprintf(name, sizeof name, "%s", who < nclients ? clients[who].name : "a Mac");
        pthread_mutex_unlock(&rlock);
        snprintf(by, sizeof by, "%s on %s", model && *model ? model : "whisper", name);
        pthread_mutex_lock(&S.lock);
        int rc = clips_set_text(file, text, by);
        pthread_mutex_unlock(&S.lock);
        json_free(j);
        if (rc) reply_error(fd, 404, "That recording isn't on the station any more."); else reply_okjson(fd);
        return 1;
    }
    if (post && !strcmp(p, "unpair")) {
        pthread_mutex_lock(&rlock);
        memmove(&clients[who], &clients[who + 1], sizeof clients[0] * (size_t)(nclients - who - 1));
        nclients--;
        clients_save();
        pthread_mutex_unlock(&rlock);
        reply_okjson(fd);
        return 1;
    }
    reply_error(fd, 400, "Unknown request.");
    return 1;
}

/* ---- mDNS: advertise _waveglass._tcp.local ---- */

#define MDNS_PORT 5353
static int mdns_fd = -1;

typedef struct { uint8_t b[1500]; size_t n; int ok; } pkt_t;

static void put8(pkt_t *p, unsigned v) { if (p->n + 1 > sizeof p->b) { p->ok = 0; return; } p->b[p->n++] = (uint8_t)v; }
static void put16(pkt_t *p, unsigned v) { put8(p, v >> 8); put8(p, v & 255); }
static void put32(pkt_t *p, uint32_t v) { put16(p, v >> 16); put16(p, v & 0xffff); }
static void putbytes(pkt_t *p, const void *d, size_t n) { for (size_t i = 0; i < n; i++) put8(p, ((const uint8_t *)d)[i]); }

/* name: labels separated by '.', except the first `raw` characters, which are one label (the instance) */
static void putname(pkt_t *p, const char *instance, const char *rest)
{
    if (instance) { size_t l = strlen(instance); if (l > 63) l = 63; put8(p, (unsigned)l); putbytes(p, instance, l); }
    const char *s = rest;
    while (*s) {
        const char *d = strchr(s, '.');
        size_t l = d ? (size_t)(d - s) : strlen(s);
        put8(p, (unsigned)l); putbytes(p, s, l);
        s += l; if (*s == '.') s++;
    }
    put8(p, 0);
}

static char m_instance[64], m_host[80];

static void rr_head(pkt_t *p, const char *inst, const char *name, unsigned type, int flush, uint32_t ttl)
{
    putname(p, inst, name);
    put16(p, type);
    put16(p, flush ? 0x8001 : 0x0001);
    put32(p, ttl);
}

static void rr_ptr_service(pkt_t *p, uint32_t ttl)
{
    rr_head(p, NULL, "_waveglass._tcp.local", 12, 0, ttl);
    size_t at = p->n; put16(p, 0);
    putname(p, m_instance, "_waveglass._tcp.local");
    size_t l = p->n - at - 2; p->b[at] = (uint8_t)(l >> 8); p->b[at + 1] = (uint8_t)l;
}

static void rr_ptr_types(pkt_t *p, uint32_t ttl)
{
    rr_head(p, NULL, "_services._dns-sd._udp.local", 12, 0, ttl);
    size_t at = p->n; put16(p, 0);
    putname(p, NULL, "_waveglass._tcp.local");
    size_t l = p->n - at - 2; p->b[at] = (uint8_t)(l >> 8); p->b[at + 1] = (uint8_t)l;
}

static void rr_srv(pkt_t *p, uint32_t ttl)
{
    rr_head(p, m_instance, "_waveglass._tcp.local", 33, 1, ttl);
    size_t at = p->n; put16(p, 0);
    put16(p, 0); put16(p, 0); put16(p, (unsigned)web_port);
    putname(p, NULL, m_host);
    size_t l = p->n - at - 2; p->b[at] = (uint8_t)(l >> 8); p->b[at + 1] = (uint8_t)l;
}

static void rr_txt(pkt_t *p, uint32_t ttl)
{
    rr_head(p, m_instance, "_waveglass._tcp.local", 16, 1, ttl);
    size_t at = p->n; put16(p, 0);
    char e[3][64];
    snprintf(e[0], sizeof e[0], "api=1");
    snprintf(e[1], sizeof e[1], "id=%s", station_id);
    snprintf(e[2], sizeof e[2], "ver=%s", STATION_VERSION);
    for (int i = 0; i < 3; i++) { size_t l = strlen(e[i]); put8(p, (unsigned)l); putbytes(p, e[i], l); }
    size_t l = p->n - at - 2; p->b[at] = (uint8_t)(l >> 8); p->b[at + 1] = (uint8_t)l;
}

static int rr_addrs(pkt_t *p, uint32_t ttl)
{
    struct ifaddrs *ifs = NULL, *i;
    int n = 0;
    if (getifaddrs(&ifs) != 0) return 0;
    for (i = ifs; i; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || (i->ifa_flags & IFF_LOOPBACK) || !(i->ifa_flags & IFF_UP)) continue;
        rr_head(p, NULL, m_host, 1, 1, ttl);
        put16(p, 4);
        putbytes(p, &((struct sockaddr_in *)i->ifa_addr)->sin_addr, 4);
        n++;
    }
    freeifaddrs(ifs);
    return n;
}

/* A full answer about the service: PTR, then SRV, TXT and addresses as extras. */
static void build_announce(pkt_t *p, uint32_t ttl)
{
    p->n = 0; p->ok = 1;
    put16(p, 0); put16(p, 0x8400); put16(p, 0); put16(p, 2); put16(p, 0); put16(p, 0);
    rr_ptr_service(p, ttl ? 4500 : 0);
    rr_ptr_types(p, ttl ? 4500 : 0);
    size_t ar_at = p->n;
    (void)ar_at;
    rr_srv(p, ttl);
    rr_txt(p, ttl);
    int na = rr_addrs(p, ttl);
    p->b[10] = 0; p->b[11] = (uint8_t)(2 + na);
}

static int read_name(const uint8_t *m, size_t n, size_t *pos, char *out, size_t on)
{
    size_t o = 0, p = *pos;
    int jumped = 0, hops = 0;
    for (;;) {
        if (p >= n || ++hops > 64) return 0;
        uint8_t l = m[p];
        if (l == 0) { p++; break; }
        if ((l & 0xc0) == 0xc0) {
            if (p + 1 >= n) return 0;
            size_t to = ((size_t)(l & 0x3f) << 8) | m[p + 1];
            if (!jumped) *pos = p + 2;
            jumped = 1;
            p = to;
            continue;
        }
        p++;
        if (p + l > n || o + l + 2 > on) return 0;
        if (o) out[o++] = '.';
        memcpy(out + o, m + p, l);
        o += l; p += l;
    }
    out[o] = 0;
    if (!jumped) *pos = p;
    return 1;
}

static void mdns_send(const pkt_t *p, const struct sockaddr_in *to)
{
    struct sockaddr_in grp = { .sin_family = AF_INET, .sin_port = htons(MDNS_PORT) };
    inet_pton(AF_INET, "224.0.0.251", &grp.sin_addr);
    sendto(mdns_fd, p->b, p->n, 0, (const struct sockaddr *)(to ? to : &grp), sizeof grp);
}

static void mdns_names(void)
{
    char host[64] = "";
    gethostname(host, sizeof host - 1);
    char *dot = strchr(host, '.'); if (dot) *dot = 0;
    snprintf(m_host, sizeof m_host, "%s.local", host[0] ? host : "waveglass");
    char name[96];
    station_name(name, sizeof name);
    snprintf(m_instance, sizeof m_instance, "%.63s", name);     /* a DNS label is at most 63 bytes */
}

static void *mdns_main(void *a)
{
    (void)a;
    pkt_t out;
    uint8_t m[9000];
    double announce_at = now_s(), announced = 0;
    int announces = 0;
    char last_name[64] = "";
    while (!g_quit) {
        double now = now_s();
        mdns_names();
        if (strcmp(last_name, m_instance)) {          /* renamed: say so again */
            snprintf(last_name, sizeof last_name, "%s", m_instance);
            announces = 0; announce_at = now;
        }
        if (announces < 3 && now >= announce_at) {
            build_announce(&out, 120);
            if (out.ok) mdns_send(&out, NULL);
            announces++;
            announce_at = now + (announces == 1 ? 1 : 4);
            announced = now;
        }
        (void)announced;
        struct pollfd p = { mdns_fd, POLLIN, 0 };
        if (poll(&p, 1, 500) <= 0) continue;
        struct sockaddr_in from;
        socklen_t fl = sizeof from;
        ssize_t n = recvfrom(mdns_fd, m, sizeof m, 0, (struct sockaddr *)&from, &fl);
        if (n < 12) continue;
        unsigned flags = (unsigned)(m[2] << 8 | m[3]), qd = (unsigned)(m[4] << 8 | m[5]);
        if (flags & 0x8000) continue;              /* a response, not a question */
        size_t pos = 12;
        int want_ptr = 0, want_types = 0, want_srv = 0, want_txt = 0, want_a = 0, unicast = 0;
        char inst_full[200];
        snprintf(inst_full, sizeof inst_full, "%s._waveglass._tcp.local", m_instance);
        for (unsigned q = 0; q < qd && q < 32; q++) {
            char name[300];
            if (!read_name(m, (size_t)n, &pos, name, sizeof name) || pos + 4 > (size_t)n) break;
            unsigned type = (unsigned)(m[pos] << 8 | m[pos + 1]), cls = (unsigned)(m[pos + 2] << 8 | m[pos + 3]);
            pos += 4;
            if (cls & 0x8000) unicast = 1;
            int any = type == 255;
            if (!strcasecmp(name, "_waveglass._tcp.local") && (type == 12 || any)) want_ptr = 1;
            if (!strcasecmp(name, "_services._dns-sd._udp.local") && (type == 12 || any)) want_types = 1;
            if (!strcasecmp(name, inst_full)) { if (type == 33 || any) want_srv = 1; if (type == 16 || any) want_txt = 1; }
            if (!strcasecmp(name, m_host) && (type == 1 || any)) want_a = 1;
        }
        if (!(want_ptr || want_types || want_srv || want_txt || want_a)) continue;
        out.n = 0; out.ok = 1;
        int legacy = ntohs(from.sin_port) != MDNS_PORT;
        put16(&out, legacy ? (unsigned)(m[0] << 8 | m[1]) : 0); put16(&out, 0x8400);
        put16(&out, 0); put16(&out, 0); put16(&out, 0); put16(&out, 0);
        int an = 0;
        if (want_ptr) { rr_ptr_service(&out, 4500); an++; }
        if (want_types) { rr_ptr_types(&out, 4500); an++; }
        if (want_srv || want_ptr) { rr_srv(&out, 120); an++; }
        if (want_txt || want_ptr) { rr_txt(&out, 120); an++; }
        if (want_a || want_srv || want_ptr) an += rr_addrs(&out, 120);
        out.b[6] = (uint8_t)(an >> 8); out.b[7] = (uint8_t)an;
        if (!out.ok) continue;
        mdns_send(&out, unicast || legacy ? &from : NULL);
    }
    return NULL;
}

/* Goodbye: TTL 0 tells browsers the station has gone (otherwise it lingers in their lists). */
void remote_shutdown(void)
{
    if (mdns_fd < 0) return;
    pkt_t out;
    mdns_names();
    build_announce(&out, 0);
    if (out.ok) { mdns_send(&out, NULL); usleep(100000); mdns_send(&out, NULL); }
}

static void mdns_start(void)
{
    if (getenv("WAVEGLASS_NO_MDNS")) return;
    mdns_fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (mdns_fd < 0) return;
    int one = 1;
    setsockopt(mdns_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
#ifdef SO_REUSEPORT
    setsockopt(mdns_fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
#endif
    struct sockaddr_in sa = { .sin_family = AF_INET, .sin_port = htons(MDNS_PORT), .sin_addr.s_addr = htonl(INADDR_ANY) };
    if (bind(mdns_fd, (struct sockaddr *)&sa, sizeof sa) != 0) {
        logmsg("remote: can't listen for mDNS (%s); the app can still add this station by its address", strerror(errno));
        close(mdns_fd); mdns_fd = -1; return;
    }
    struct ip_mreq mr;
    inet_pton(AF_INET, "224.0.0.251", &mr.imr_multiaddr);
    mr.imr_interface.s_addr = htonl(INADDR_ANY);
    setsockopt(mdns_fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mr, sizeof mr);
    unsigned char ttl = 255;
    setsockopt(mdns_fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl);
    pthread_t t;
    pthread_create(&t, NULL, mdns_main, NULL);
    pthread_detach(t);
    mdns_names();
    logmsg("remote: advertising \"%s\" as _waveglass._tcp on port %d", m_instance, web_port);
}

void remote_init(int port)
{
    web_port = port;
    pthread_mutex_lock(&rlock);
    clients_load();
    alerts_load();
    pthread_mutex_unlock(&rlock);
    mdns_start();
}
