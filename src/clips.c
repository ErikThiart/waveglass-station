/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Erik Thiart */
/*
 * Recordings of transmissions, and their transcripts. Clips are 16 kHz mono WAV
 * files under <data>/clips/<day>/, listed in <data>/clips.json. Transcripts come
 * from whisper.cpp (https://github.com/ggml-org/whisper.cpp) when it is installed:
 * a worker runs it on each new clip at low priority.
 */
#define _GNU_SOURCE
#include "station.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/statvfs.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static pthread_t worker;
static char wstatus[200] = "Looking for whisper.cpp";
static char found_bin[1300], found_model[1300], found_vad[1300];
static char ts_stat[240];          /* your own transcription server: how it is going */

const char *whisper_status(void) { return wstatus; }

int is_raspberry_pi(void)
{
    static int known = -1;
    if (known < 0) {
        char m[128] = "";
        FILE *f = fopen("/proc/device-tree/model", "r");
        if (f) { size_t n = fread(m, 1, sizeof m - 1, f); m[n] = 0; fclose(f); }
        known = strstr(m, "Raspberry Pi") != NULL;
    }
    return known;
}

static void mkdir_p(const char *path)
{
    char tmp[1400];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + 1; *p; p++)
        if (*p == '/') { *p = 0; mkdir(tmp, 0755); *p = '/'; }
    mkdir(tmp, 0755);
}

static void index_path(char *out, size_t n) { snprintf(out, n, "%s/clips.json", S.dir); }

static void save_index(void)
{
    sbuf b; sb_init(&b);
    sb_puts(&b, "[\n");
    for (int i = 0; i < S.nclips; i++) {
        clip_t *c = &S.clips[i];
        sb_puts(&b, "{\"file\":"); sb_jstr(&b, c->file);
        sb_puts(&b, ",\"start\":"); sb_jnum(&b, c->start);
        sb_puts(&b, ",\"duration\":"); sb_jnum(&b, round(c->dur * 10) / 10);
        sb_puts(&b, ",\"frequency\":"); sb_jnum(&b, c->freq);
        sb_puts(&b, ",\"band\":"); sb_jstr(&b, c->band);
        sb_puts(&b, ",\"mode\":"); sb_jstr(&b, mode_name(c->mode));
        sb_printf(&b, ",\"snr\":%.0f,\"state\":%d", c->snr, c->state);
        if (c->text) { sb_puts(&b, ",\"text\":"); sb_jstr(&b, c->text); }
        if (c->by[0]) { sb_puts(&b, ",\"by\":"); sb_jstr(&b, c->by); }
        sb_puts(&b, i + 1 < S.nclips ? "},\n" : "}\n");
    }
    sb_puts(&b, "]\n");
    char p[1100]; index_path(p, sizeof p);
    write_file_atomic(p, b.s, b.len);
    sb_free(&b);
}

static void clip_file(const clip_t *c, char *out, size_t n) { snprintf(out, n, "%s/clips/%s", S.dir, c->file); }

static void remove_at(int i)
{
    char p[1400];
    clip_file(&S.clips[i], p, sizeof p);
    unlink(p);
    free(S.clips[i].text);
    memmove(&S.clips[i], &S.clips[i + 1], sizeof(clip_t) * (size_t)(S.nclips - i - 1));
    S.nclips--;
}

/* Keep the recordings within the space allowed, oldest out first. */
static void prune(void)
{
    double limit = (S.set.clips_mb > 0 ? S.set.clips_mb : 500) * 1e6, used = 0;
    for (int i = 0; i < S.nclips; i++) used += 44 + S.clips[i].dur * 32000;
    while (S.nclips && used > limit) {
        used -= 44 + S.clips[0].dur * 32000;
        remove_at(0);
    }
}

int clips_new_path(double t, double f, char *path, size_t n, char *name, size_t nn)
{
    /* never fill the disk: no new recordings with less than 300 MB free (a Pi's SD card
       is often small, and the history must still be saved) */
    struct statvfs v;
    if (statvfs(S.dir, &v) == 0 && (double)v.f_bavail * v.f_frsize < 300e6) {
        static double warned;
        if (t - warned > 3600) { warned = t; logmsg("disk nearly full (under 300 MB free): not recording"); }
        return -1;
    }
    time_t s = (time_t)t;
    struct tm tm;
    localtime_r(&s, &tm);
    char day[16], hms[16];
    strftime(day, sizeof day, "%Y-%m-%d", &tm);
    strftime(hms, sizeof hms, "%H%M%S", &tm);
    snprintf(name, nn, "%s/%s-%.0f.wav", day, hms, f);
    char dir[1300];
    snprintf(dir, sizeof dir, "%s/clips/%s", S.dir, day);
    mkdir_p(dir);
    snprintf(path, n, "%s/clips/%s", S.dir, name);
    return 0;
}

static void add_entry(const char *name, double start, double dur, double freq, const char *band, int mode, float snr)
{
    if (S.nclips == S.capclips) {
        S.capclips = S.capclips ? S.capclips * 2 : 64;
        S.clips = realloc(S.clips, sizeof(clip_t) * (size_t)S.capclips);
        if (!S.clips) abort();
    }
    clip_t *c = &S.clips[S.nclips++];
    memset(c, 0, sizeof *c);
    snprintf(c->file, sizeof c->file, "%s", name);
    c->start = start; c->dur = dur; c->freq = freq; c->mode = mode; c->snr = snr;
    snprintf(c->band, sizeof c->band, "%s", band);
    c->state = 0;
}

void clips_add(const char *name, double start, double dur, double freq, const char *band, int mode, float snr)
{
    add_entry(name, start, dur, freq, band, mode, snr);
    prune();
    save_index();
}

int clips_delete(const char *name)
{
    for (int i = 0; i < S.nclips; i++)
        if (!strcmp(S.clips[i].file, name)) { remove_at(i); save_index(); return 0; }
    return -1;
}

static int contains_ci(const char *hay, const char *needle)
{
    return strcasestr(hay, needle) != NULL;
}

/* The newest recordings that match the search and the band (NULL or "" for either: all), and
   how many match per band, so the page can offer the bands as a filter. */
void clips_json(sbuf *b, const char *q, const char *band, int limit)
{
    int per[24] = { 0 }, matched = 0;
    sb_printf(b, "{\"transcriber\":"); sb_jstr(b, S.set.ts_url[0] ? (ts_stat[0] ? ts_stat : "Your own transcriber") : wstatus);
    sb_printf(b, ",\"record\":%d,\"count\":%d,\"clips\":[", S.set.record, S.nclips);
    int n = 0;
    for (int i = S.nclips - 1; i >= 0; i--) {
        clip_t *c = &S.clips[i];
        if (q && *q) {
            char fs[32]; snprintf(fs, sizeof fs, "%.4f", c->freq / 1e6);
            const band_t *bd = band_by_id(c->band);
            if (!(c->text && contains_ci(c->text, q)) && !strstr(fs, q) && !(bd && contains_ci(bd->name, q))) continue;
        }
        const band_t *bd = band_by_id(c->band);
        if (bd && bd - BANDS < (long)(sizeof per / sizeof per[0])) per[bd - BANDS]++;
        if (band && *band && strcmp(c->band, band)) continue;
        matched++;
        if (n >= limit) continue;
        sb_puts(b, "{\"file\":"); sb_jstr(b, c->file);
        sb_puts(b, ",\"start\":"); sb_jnum(b, c->start);
        sb_puts(b, ",\"duration\":"); sb_jnum(b, round(c->dur * 10) / 10);
        sb_puts(b, ",\"freq\":"); sb_jnum(b, c->freq);
        sb_puts(b, ",\"band\":"); sb_jstr(b, c->band);
        sb_puts(b, ",\"bandName\":"); sb_jstr(b, bd ? bd->name : c->band);
        sb_puts(b, ",\"mode\":"); sb_jstr(b, mode_friendly(c->mode));
        sb_printf(b, ",\"state\":%d,\"text\":", c->state); sb_jstr(b, c->text ? c->text : "");
        sb_puts(b, ",\"by\":"); sb_jstr(b, c->by);
        sb_puts(b, "},");
        n++;
    }
    sb_trim_comma(b);
    sb_printf(b, "],\"matched\":%d,\"bands\":[", matched);
    for (int i = 0; i < NBANDS && i < (int)(sizeof per / sizeof per[0]); i++) {
        if (!per[i]) continue;
        sb_puts(b, "{\"id\":"); sb_jstr(b, BANDS[i].id);
        sb_puts(b, ",\"name\":"); sb_jstr(b, BANDS[i].name);
        sb_printf(b, ",\"count\":%d},", per[i]);
    }
    sb_trim_comma(b);
    sb_puts(b, "]}");
}

/* ---- whisper.cpp ---- */

static int executable(const char *p) { return p && *p && access(p, X_OK) == 0; }

static int find_in_path(const char *name, char *out, size_t n)
{
    const char *path = getenv("PATH");
    if (!path) path = "/usr/local/bin:/usr/bin:/bin";
    char buf[4096];
    snprintf(buf, sizeof buf, "%s", path);
    for (char *save = NULL, *d = strtok_r(buf, ":", &save); d; d = strtok_r(NULL, ":", &save)) {
        snprintf(out, n, "%s/%s", d, name);
        if (executable(out)) return 1;
    }
    return 0;
}

static void find_whisper(void)
{
    const char *home = getenv("HOME");
    char base[1100];
    snprintf(base, sizeof base, "%s/whisper", S.dir);
    found_bin[0] = found_model[0] = found_vad[0] = 0;

    if (executable(S.set.whisper)) snprintf(found_bin, sizeof found_bin, "%s", S.set.whisper);
    else {
        char c[1200];
        const char *names[] = { "whisper-cli", "whisper-cpp", "whisper", NULL };
        snprintf(c, sizeof c, "%s/whisper-cli", base);
        if (executable(c)) snprintf(found_bin, sizeof found_bin, "%s", c);
        for (int i = 0; names[i] && !found_bin[0]; i++)
            if (find_in_path(names[i], c, sizeof c)) snprintf(found_bin, sizeof found_bin, "%s", c);
    }
    const char *em = getenv("WG_WHISPER_MODEL");          /* experiments */
    if (em && access(em, R_OK) == 0) snprintf(found_model, sizeof found_model, "%s", em);
    else if (S.set.whisper_model[0] && access(S.set.whisper_model, R_OK) == 0)
        snprintf(found_model, sizeof found_model, "%s", S.set.whisper_model);
    else {
        /* English-only models first. base.en on a Raspberry Pi too: with Silero gating out
           the recordings that have no speech (most of them), a Pi 4 on 3 cores has time for
           it, and tiny.en got too much wrong (2026-12-06) */
        const char *models[] = { "ggml-base.en.bin", "ggml-tiny.en.bin", "ggml-small.en.bin", "ggml-base.bin", "ggml-tiny.bin", NULL };
        char c[1200];
        for (int i = 0; models[i] && !found_model[0]; i++) {
            snprintf(c, sizeof c, "%s/%s", base, models[i]);
            if (access(c, R_OK) == 0) snprintf(found_model, sizeof found_model, "%s", c);
            else if (home) {
                snprintf(c, sizeof c, "%s/whisper.cpp/models/%s", home, models[i]);
                if (access(c, R_OK) == 0) snprintf(found_model, sizeof found_model, "%s", c);
            }
        }
    }
    /* Silero voice activity detection (whisper.cpp runs it): only stretches with speech
       are transcribed, so hiss and data come out empty instead of made-up words */
    {
        const char *vads[] = { "ggml-silero-v6.2.0.bin", "ggml-silero-v5.1.2.bin", NULL };
        char c[1200];
        for (int i = 0; vads[i] && !found_vad[0]; i++) {
            snprintf(c, sizeof c, "%s/%s", base, vads[i]);
            if (access(c, R_OK) == 0) snprintf(found_vad, sizeof found_vad, "%s", c);
            else if (home) {
                snprintf(c, sizeof c, "%s/whisper.cpp/models/%s", home, vads[i]);
                if (access(c, R_OK) == 0) snprintf(found_vad, sizeof found_vad, "%s", c);
            }
        }
    }
    if (!S.set.transcribe) snprintf(wstatus, sizeof wstatus, "Transcripts are switched off");
    else if (!found_bin[0]) snprintf(wstatus, sizeof wstatus, "whisper.cpp isn't installed (see the README: install.sh --with-transcripts)");
    else if (!found_model[0]) snprintf(wstatus, sizeof wstatus, "whisper.cpp is installed but no model was found");
    else {
        const char *m = strrchr(found_model, '/');
        snprintf(wstatus, sizeof wstatus, "Transcribing with whisper.cpp (%s%s%s)", m ? m + 1 : found_model,
                 found_vad[0] ? ", Silero voice detection" : "", getenv("WG_RNNOISE") && voice_have_rnnoise() ? ", RNNoise" : "");
    }
}

/* Run whisper on one file; returns the text (malloc'd) or NULL. */
/* No hint by default. The old one ("Copy, over. Roger. Standby. Go ahead. ... Out.") came
   back as the whole transcript on noise: 118 of 233 transcripts on the Pi were nothing but
   its words (2026-12-06). WG_PROMPT sets one for experiments. */

/* Whisper stuck in a loop: the segment is one short phrase said three or more times
   ("Look at him, look at him, look at him, ..."). Real radio calls don't do that. */
static int is_loop(const char *text)
{
    char w[64][24];
    int n = 0;
    for (const char *p = text; *p && n < 64; ) {
        while (*p && !((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9'))) p++;
        int l = 0;
        while ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '\'') {
            if (l < 23) w[n][l++] = (char)(*p >= 'A' && *p <= 'Z' ? *p + 32 : *p);
            p++;
        }
        if (l) { w[n][l] = 0; n++; }
    }
    /* a phrase of up to 8 words, repeated so that at least 70% of the words follow it:
       catches "I've taken it, taken it, I've taken it, I've taken it, ..." too */
    for (int per = 1; per <= 8 && per * 3 <= n; per++) {
        int same = 0;
        for (int i = per; i < n; i++) same += !strcmp(w[i], w[i - per]);
        if (same * 10 >= (n - per) * 7) return 1;
    }
    return 0;
}

/* Whisper's JSON (-ojf) to text, leaving out each segment whose words whisper itself
   was unsure of: the mean probability of its tokens under WG_MIN_CONFIDENCE (0.3). At 0.5
   it dropped most of the real speech too (6 of 17 clips kept at 0.3, 2 at 0.5; 2026-12-06). */
static char *confident_text(const char *json, double min_p)
{
    jval *j = json_parse(json);
    if (!j) return NULL;
    sbuf b; sb_init(&b); sb_puts(&b, "");
    jval *tr = json_get(j, "transcription");
    for (jval *seg = tr ? tr->child : NULL; seg; seg = seg->next) {
        const char *text = json_str(seg, "text");
        jval *toks = json_get(seg, "tokens");
        double sum = 0; int n = 0;
        for (jval *t = toks ? toks->child : NULL; t; t = t->next) {
            const char *tt = json_str(t, "text");
            if (tt && !strncmp(tt, "[_", 2)) continue;          /* timestamps and other markers */
            sum += json_num(t, "p", 0); n++;
        }
        if (text && n && sum / n >= min_p && !is_loop(text)) { sb_puts(&b, text); sb_puts(&b, "\n"); }
    }
    json_free(j);
    return b.s;
}

/* Length of a WAV file in seconds, from its header and size; 0 if it can't tell. */
static double wav_seconds(const char *path)
{
    unsigned char h[44];
    struct stat sb;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    ssize_t r = read(fd, h, sizeof h);
    int ok = fstat(fd, &sb) == 0;
    close(fd);
    if (r != (ssize_t)sizeof h || !ok || memcmp(h, "RIFF", 4)) return 0;
    double rate = h[24] | h[25] << 8 | h[26] << 16 | (unsigned)h[27] << 24;
    double ch = h[22] | h[23] << 8, bits = h[34] | h[35] << 8;
    if (rate <= 0 || ch <= 0 || bits <= 0) return 0;
    return (double)(sb.st_size - 44) / (rate * ch * bits / 8);
}

/* WG_KEEP_JSON=<dir> keeps whisper's raw JSON for each pass, for tuning the filters. */
static void keep_json(const char *wav, const char *pass, const char *js, double secs, int killed)
{
    const char *dir = getenv("WG_KEEP_JSON");
    if (!dir || !*dir) return;
    const char *base = strrchr(wav, '/');
    base = base ? base + 1 : wav;
    char path[1600];
    snprintf(path, sizeof path, "%s/%s.%s.json", dir, base, pass);
    FILE *f = fopen(path, "w");
    if (f) { fputs(js ? js : "", f); fclose(f); }
    snprintf(path, sizeof path, "%s/times.tsv", dir);
    f = fopen(path, "a");
    if (f) { fprintf(f, "%s\t%s\t%.2f\t%d\n", base, pass, secs, killed); fclose(f); }
}

/* gate: the voice detector pass, which only decides whether whisper hears the whole clip */
static char *transcribe(const char *wav, int vad, int gate)
{
    char out[1400], txt[1500];
    snprintf(out, sizeof out, "%s/whisper-out-%d", S.dir, (int)getpid());
    snprintf(txt, sizeof txt, "%s.json", out);
    unlink(txt);
    long cores = sysconf(_SC_NPROCESSORS_ONLN);
    /* 50 encoder steps a second, plus a second of slack; 1500 is the full 30 s */
    char actx[16] = "";
    double secs = wav_seconds(wav);
    if (secs > 0 && secs < 29) snprintf(actx, sizeof actx, "%d", (int)((secs + 1) * 50));
    char threads[24];
    /* half the cores, at most 4; on a Raspberry Pi 3, leaving one for the radio: a Pi 4
       with all 4 cores transcribing restarted every time (research log, 2026-12-03) */
    long nt = is_raspberry_pi() ? (cores > 3 ? 3 : cores > 1 ? cores - 1 : 1) : cores > 2 ? (cores / 2 > 4 ? 4 : cores / 2) : 1;
    if (getenv("WG_WHISPER_THREADS")) nt = atol(getenv("WG_WHISPER_THREADS"));
    snprintf(threads, sizeof threads, "%ld", nt > 0 ? nt : 1);
    pid_t pid = fork();
    if (pid < 0) return NULL;
    if (pid == 0) {
        setpriority(PRIO_PROCESS, 0, 19);
        int nul = open("/dev/null", 1);
        if (nul >= 0) { dup2(nul, 1); dup2(nul, 2); }
        const char *argv[32];
        int a = 0;
        argv[a++] = found_bin; argv[a++] = "-m"; argv[a++] = found_model; argv[a++] = "-f"; argv[a++] = wav;
        argv[a++] = "-t"; argv[a++] = threads; argv[a++] = "-l"; argv[a++] = "en"; argv[a++] = "-nt"; argv[a++] = "-np";
        if (vad && found_vad[0]) {
            argv[a++] = "--vad"; argv[a++] = "-vm"; argv[a++] = found_vad;
            /* experiments: WG_VAD_THRESHOLD (0.5), WG_VAD_PAD (ms, 30) */
            if (getenv("WG_VAD_THRESHOLD")) { argv[a++] = "-vt"; argv[a++] = getenv("WG_VAD_THRESHOLD"); }
            if (getenv("WG_VAD_PAD")) { argv[a++] = "-vp"; argv[a++] = getenv("WG_VAD_PAD"); }
        }
        if (getenv("WG_PROMPT")) { argv[a++] = "--prompt"; argv[a++] = getenv("WG_PROMPT"); }
        /* No temperature fallback: when whisper is unsure it decodes again at a higher
           temperature, and on radio noise that is what runs on into loops ("first off,
           first off, ..."): one 25 s clip took 265 s on the Pi (2026-12-06). WG_FALLBACK
           puts it back. */
        if (!getenv("WG_FALLBACK")) argv[a++] = "-nf";
        /* Greedy decoding (WG_BEAM sets a beam size), and the encoder sized to the clip
           instead of whisper's fixed 30 s window (WG_FULL_WINDOW turns that off). On the Pi
           a 3.8 s clip took 15 s with beam 5 and the 30 s window, 4.5 s with both changed;
           on the 60 test clips nothing more was made up and as much speech was kept
           (transcribe-eval, 2026-12-06). */
        argv[a++] = "-bs"; argv[a++] = getenv("WG_BEAM") ? getenv("WG_BEAM") : "1";
        if (!getenv("WG_FULL_WINDOW") && actx[0]) { argv[a++] = "-ac"; argv[a++] = actx; }
        if (getenv("WG_MAX_CONTEXT")) { argv[a++] = "-mc"; argv[a++] = getenv("WG_MAX_CONTEXT"); }
        argv[a++] = "-ojf"; argv[a++] = "-of"; argv[a++] = out; argv[a] = NULL;
        execv(found_bin, (char *const *)argv);
        _exit(127);
    }
    /* Give up on a clip that takes more than 3x its length (WG_WHISPER_TIMEOUT), at least
       30 s: whisper in a loop would otherwise hold the transcriber for minutes. */
    double mult = getenv("WG_WHISPER_TIMEOUT") ? atof(getenv("WG_WHISPER_TIMEOUT")) : 3;
    double limit = wav_seconds(wav) * mult;
    if (limit < 30) limit = 30;
    double t0 = now_s();
    int st = 0, killed = 0;
    for (;;) {
        pid_t w = waitpid(pid, &st, WNOHANG);
        if (w == pid) break;
        if (w < 0 && errno != EINTR) return NULL;
        if (mult > 0 && !killed && now_s() - t0 > limit) { kill(pid, SIGKILL); killed = 1; }
        usleep(100000);
    }
    if (killed) {
        logmsg("whisper gave up on %s after %.0f s", wav, now_s() - t0);
        keep_json(wav, gate ? "gate" : "full", NULL, now_s() - t0, 1);
        unlink(txt);
        return NULL;
    }
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) return NULL;
    char *js = read_file(txt, NULL);
    unlink(txt);
    keep_json(wav, gate ? "gate" : "full", js, now_s() - t0, 0);
    /* The gate pass only asks whether there are words at all (WG_GATE_CONFIDENCE, 0); the
       confidence cut (WG_MIN_CONFIDENCE) is for the text that is kept. */
    double min_p = gate ? (getenv("WG_GATE_CONFIDENCE") ? atof(getenv("WG_GATE_CONFIDENCE")) : 0)
                        : (getenv("WG_MIN_CONFIDENCE") ? atof(getenv("WG_MIN_CONFIDENCE")) : 0.3);
    char *t = js ? confident_text(js, min_p) : NULL;
    free(js);
    if (!t) return NULL;
    /* one line, without whisper's sound labels ("(music)", "[BLANK_AUDIO]", "*static*", notes) */
    char *o = t;
    for (char *p = t; *p; p++) {
        char close = *p == '(' ? ')' : *p == '[' ? ']' : *p == '*' ? '*' : 0;
        char *e = close ? strchr(p + 1, close) : NULL;
        if (e) { p = e; continue; }
        if (!strncmp(p, "\xe2\x99\xaa", 3)) { p += 2; continue; }          /* ♪ */
        char c = *p == '\n' || *p == '\r' ? ' ' : *p;
        if (c == ' ' && (o == t || o[-1] == ' ')) continue;
        *o++ = c;
    }
    *o = 0;
    char *a = t; while (*a == ' ') a++;
    size_t l = strlen(a);
    while (l && a[l - 1] == ' ') a[--l] = 0;
    char *r = strdup(a);
    free(t);
    return r;
}

char *clips_transcribe_file(const char *wav, voice_stats_t *st, double *seconds)
{
    if (!found_bin[0]) find_whisper();
    if (!found_bin[0] || !found_model[0]) return NULL;
    char clean[1400];
    snprintf(clean, sizeof clean, "%s/whisper-in-%d-%lx.wav", S.dir, (int)getpid(), (unsigned long)pthread_self());
    double t0 = now_s();
    const char *use = voice_prepare(wav, clean, st) == 0 ? clean : wav;
    /* The voice detector (Silero) picks out the speech and whisper hears only those pieces,
       in one pass. On hiss alone whisper invents words ("Get out.") and the detector stops
       that. On the Pi's 60 real recordings this kept a little more speech than running
       whisper again on the whole clip (6 of 17 against 5) and took about a quarter less
       time (transcribe-eval, 2026-12-06). The older test on made-up noisy speech went the
       other way (word error 0.30 against 0.02 at +5 dB, research log 2026-12-03), so
       WG_VAD_MODE=gate keeps the two-pass way; WG_NO_VAD turns the detector off. */
    const char *mode = getenv("WG_VAD_MODE") ? getenv("WG_VAD_MODE") : "filter";
    int vad = found_vad[0] && !getenv("WG_NO_VAD");
    int gate = vad && !strcmp(mode, "gate");
    char *text = transcribe(use, vad, gate);
    if (text && *text && gate) { free(text); text = transcribe(use, 0, 0); }
    if (use == clean) unlink(clean);
    if (seconds) *seconds = now_s() - t0;
    return text;
}

/* ---- your own transcription server (Waveglass Transcriber) ----
 * Set from its connect code on the dashboard. The station sends each new recording to it
 * and keeps the text it sends back, so the Pi spends no time on whisper. The station's own
 * whisper is the fallback: when the server hasn't answered for 30 minutes, the station
 * writes transcripts itself until it is back. With nothing new to send, the server redoes
 * the recordings the station transcribed itself, newest first. */

#define TS_FALLBACK_AFTER 1800

static double ts_retry_at, ts_down_since, ts_wait = 60;

const char *transcriber_status(void) { return ts_stat; }

/* text written by this station's own whisper (or by nobody yet) */
static int local_text(const clip_t *c)
{
    return (!c->by[0] || strstr(c->by, " on this Station")) && !strstr(c->by, "refused");
}

static void hex_to_b64(const char *hex, char *out, size_t n)
{
    static const char a[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    unsigned char raw[32];
    size_t k = 0;
    for (; k < 32 && isxdigit((unsigned char)hex[2 * k]) && isxdigit((unsigned char)hex[2 * k + 1]); k++) {
        unsigned v = 0;
        sscanf(hex + 2 * k, "%2x", &v);
        raw[k] = (unsigned char)v;
    }
    size_t o = 0;
    for (size_t i = 0; i < k && o + 5 < n; i += 3) {
        unsigned v = (unsigned)raw[i] << 16 | (i + 1 < k ? (unsigned)raw[i + 1] << 8 : 0) | (i + 2 < k ? raw[i + 2] : 0);
        out[o++] = a[v >> 18 & 63];
        out[o++] = a[v >> 12 & 63];
        out[o++] = i + 1 < k ? a[v >> 6 & 63] : '=';
        out[o++] = i + 2 < k ? a[v & 63] : '=';
    }
    out[o] = 0;
}

/* POST a recording to /v1/transcribe, or with wav NULL GET /v1/status. Returns the HTTP
   status (0 = no answer); the reply's body goes to out. */
static int ts_request(const settings_t *s, const char *wav, char *out, size_t n)
{
    char url[300], auth[120], lang[40], pin[120], file[1500];
    snprintf(url, sizeof url, "%s/v1/%s", s->ts_url, wav ? "transcribe" : "status");
    snprintf(auth, sizeof auth, "Authorization: Bearer %s", s->ts_token);
    snprintf(lang, sizeof lang, "X-Language: %s", s->ts_lang[0] ? s->ts_lang : "en");
    snprintf(file, sizeof file, "@%s", wav ? wav : "");
    char *argv[32];
    int a = 0;
    argv[a++] = "curl"; argv[a++] = "-s"; argv[a++] = "-m"; argv[a++] = wav ? "300" : "15";
    argv[a++] = "--connect-timeout"; argv[a++] = "10"; argv[a++] = "-w"; argv[a++] = "\n%{http_code}";
    argv[a++] = "-H"; argv[a++] = auth;
    if (s->ts_pin[0]) {
        /* the transcriber made its own certificate: no authority vouches for it, the key
           remembered from the connect code does (like SSH) */
        char b64[64];
        hex_to_b64(s->ts_pin, b64, sizeof b64);
        snprintf(pin, sizeof pin, "sha256//%s", b64);
        argv[a++] = "-k"; argv[a++] = "--pinnedpubkey"; argv[a++] = pin;
    }
    if (wav) {
        argv[a++] = "-H"; argv[a++] = lang; argv[a++] = "-H"; argv[a++] = "Content-Type: audio/wav";
        argv[a++] = "--data-binary"; argv[a++] = file;
    }
    argv[a++] = url; argv[a] = NULL;
    out[0] = 0;
    int code = run_curl(argv, out, n);
    char *nl = strrchr(out, '\n');
    if (nl) *nl = 0;
    return code;
}

static void ts_away(int code, double now)
{
    if (!ts_down_since) ts_down_since = now;
    ts_retry_at = now + ts_wait;
    ts_wait = ts_wait * 2 > 600 ? 600 : ts_wait * 2;
    if (code == 401)
        snprintf(ts_stat, sizeof ts_stat, "Your transcriber doesn't know this Station any more. Add the Station on it again and paste the new connect code.");
    else if (now - ts_down_since > TS_FALLBACK_AFTER)
        snprintf(ts_stat, sizeof ts_stat, "Your transcriber hasn't answered for %.0f minutes, so this Station writes transcripts itself until it is back.", (now - ts_down_since) / 60);
    else if (code)
        snprintf(ts_stat, sizeof ts_stat, "Your transcriber answered with an error (%d). Trying again in a minute or two.", code);
    else
        snprintf(ts_stat, sizeof ts_stat, "Your transcriber doesn't answer. Recordings wait for it; after 30 minutes this Station writes transcripts itself.");
}

/* 1: the server answered and its text is kept; 0: the server is away; 2: it refused this file */
static int ts_transcribe(const settings_t *set, const char *file, const char *path)
{
    static char out[32768];
    double now = now_s();
    int code = ts_request(set, path, out, sizeof out);
    if (code == 200) {
        jval *j = json_parse(out);
        const char *text = json_str(j, "text"), *model = json_str(j, "model"), *host = json_str(j, "server");
        if (text) {
            char by[80];
            snprintf(by, sizeof by, "%s on %s", model && *model ? model : "your server", host && *host ? host : "your server");
            pthread_mutex_lock(&S.lock);
            clips_set_text(file, text, by);
            pthread_mutex_unlock(&S.lock);
            time_t t = (time_t)now;
            struct tm tm;
            localtime_r(&t, &tm);
            char hm[8];
            strftime(hm, sizeof hm, "%H:%M", &tm);
            snprintf(ts_stat, sizeof ts_stat, "Transcribing with %s. Last answer at %s.", by, hm);
            ts_down_since = 0; ts_wait = 60; ts_retry_at = 0;
            json_free(j);
            return 1;
        }
        json_free(j);
        code = 502;
    }
    if (code == 400 || code == 413 || code == 415) {
        logmsg("transcriber refused %s (%d): %s", file, code, out);
        return 2;
    }
    if (!ts_down_since || now - ts_down_since < 5) logmsg("transcriber away (%d): %.120s", code, out);
    ts_away(code, now);
    return 0;
}

int transcriber_test(char *msg, size_t n)
{
    pthread_mutex_lock(&S.lock);
    settings_t s = S.set;
    pthread_mutex_unlock(&S.lock);
    if (!s.ts_url[0]) { snprintf(msg, n, "Paste the transcriber's connect code first."); return -1; }
    static char out[8192];
    int code = ts_request(&s, NULL, out, sizeof out);
    jval *j = code == 200 ? json_parse(out) : NULL;
    const char *model = json_str(j, "model"), *host = json_str(j, "server");
    int rc = -1;
    if (j && model) {
        snprintf(msg, n, "Connected: %s on %s. New recordings go there now.", model, host ? host : "your server");
        ts_down_since = 0; ts_wait = 60; ts_retry_at = 0;
        rc = 0;
    } else if (code == 401) snprintf(msg, n, "The transcriber doesn't know this Station's token. Add the Station on it again and paste the new code.");
    else if (code) snprintf(msg, n, "The transcriber answered with an error (%d).", code);
    else snprintf(msg, n, "No answer from %s. Check that the transcriber is running and that its port is open to this Station.", s.ts_url);
    json_free(j);
    return rc;
}

int clips_set_text(const char *name, const char *text, const char *by)
{
    /* whisper's markers for no speech */
    int none = !text || !*text || strstr(text, "[BLANK_AUDIO]") || !strcmp(text, "[ Silence ]") || !strcmp(text, "(silence)");
    for (int i = 0; i < S.nclips; i++) {
        clip_t *c = &S.clips[i];
        if (strcmp(c->file, name)) continue;
        if (none && c->state == 0) {
            /* a new recording with no speech in it: hiss, a carrier or data. Not worth keeping. */
            logmsg("recording %s had no speech; removed", name);
            remove_at(i);
        } else {
            /* one that had text already keeps its recording: the person may have listened to it */
            free(c->text);
            c->text = strdup(none ? "" : text);
            c->state = 1;
            snprintf(c->by, sizeof c->by, "%s", by ? by : "");
        }
        save_index();
        return 0;
    }
    return -1;
}

void clips_todo_json(sbuf *b, int limit)
{
    sb_puts(b, "{\"clips\":[");
    int n = 0;
    for (int i = S.nclips - 1; i >= 0 && n < limit; i--) {
        clip_t *c = &S.clips[i];
        if (c->state != 0 && !local_text(c)) continue;
        sb_puts(b, "{\"file\":"); sb_jstr(b, c->file);
        sb_puts(b, ",\"start\":"); sb_jnum(b, c->start);
        sb_puts(b, ",\"duration\":"); sb_jnum(b, round(c->dur * 10) / 10);
        sb_puts(b, ",\"freq\":"); sb_jnum(b, c->freq);
        sb_puts(b, ",\"band\":"); sb_jstr(b, c->band);
        sb_printf(b, ",\"state\":%d,\"text\":", c->state); sb_jstr(b, c->text ? c->text : "");
        sb_puts(b, ",\"by\":"); sb_jstr(b, c->by);
        sb_puts(b, "},");
        n++;
    }
    sb_trim_comma(b);
    sb_puts(b, "]}");
}

static void *worker_main(void *arg)
{
    (void)arg;
    int idle = 0;
    for (;;) {
        sleep(2);
        if (++idle % 30 == 1) { pthread_mutex_lock(&S.lock); find_whisper(); pthread_mutex_unlock(&S.lock); }
        pthread_mutex_lock(&S.lock);
        settings_t set = S.set;
        pthread_mutex_unlock(&S.lock);
        if (!set.transcribe) continue;
        double now = now_s();
        int server = set.ts_url[0] && set.ts_token[0];
        if (!server) { ts_stat[0] = 0; ts_down_since = 0; ts_retry_at = 0; ts_wait = 60; }
        int server_due = server && now >= ts_retry_at;
        int local_ok = found_bin[0] && found_model[0] && (!server || (ts_down_since && now - ts_down_since > TS_FALLBACK_AFTER));

        /* newest first: that is what people look at */
        char file[96] = "", path[1400];
        int fresh = 0;
        pthread_mutex_lock(&S.lock);
        for (int i = S.nclips - 1; i >= 0 && !file[0]; i--)
            if (S.clips[i].state == 0) { snprintf(file, sizeof file, "%s", S.clips[i].file); clip_file(&S.clips[i], path, sizeof path); fresh = 1; }
        for (int i = S.nclips - 1; i >= 0 && !file[0] && server_due; i--)
            if (local_text(&S.clips[i])) { snprintf(file, sizeof file, "%s", S.clips[i].file); clip_file(&S.clips[i], path, sizeof path); }
        pthread_mutex_unlock(&S.lock);
        if (!file[0]) continue;

        if (server_due) {
            int r = ts_transcribe(&set, file, path);
            if (r == 1) continue;
            if (r == 2) {
                /* the server can't read this one: don't send it again */
                pthread_mutex_lock(&S.lock);
                for (int i = 0; i < S.nclips; i++)
                    if (!strcmp(S.clips[i].file, file)) {
                        clip_t *c = &S.clips[i];
                        if (!fresh || !local_ok) {
                            if (fresh) c->state = 2;
                            snprintf(c->by, sizeof c->by, "refused by your transcriber");
                            save_index();
                        }
                        break;
                    }
                pthread_mutex_unlock(&S.lock);
            }
        }
        if (!fresh || !local_ok) continue;

        voice_stats_t vs;
        char *text = clips_transcribe_file(path, &vs, NULL);
        char by[80];
        const char *m = strrchr(found_model, '/');
        m = m ? m + 1 : found_model;
        if (!strncmp(m, "ggml-", 5)) m += 5;
        snprintf(by, sizeof by, "%.*s on this Station", (int)(strstr(m, ".bin") ? strstr(m, ".bin") - m : (long)strlen(m)), m);
        pthread_mutex_lock(&S.lock);
        if (text) clips_set_text(file, text, by);
        else
            for (int i = 0; i < S.nclips; i++)
                if (!strcmp(S.clips[i].file, file)) { S.clips[i].state = 2; snprintf(S.clips[i].by, sizeof S.clips[i].by, "%s", by); save_index(); break; }
        pthread_mutex_unlock(&S.lock);
        free(text);
    }
    return NULL;
}

void clips_init(void)
{
    char p[1100]; index_path(p, sizeof p);
    char *txt = read_file(p, NULL);
    jval *j = json_parse(txt);
    free(txt);
    for (jval *e = j && j->type == J_ARR ? j->child : NULL; e; e = e->next) {
        const char *f = json_str(e, "file");
        if (!f) continue;
        add_entry(f, json_num(e, "start", 0), json_num(e, "duration", 0), json_num(e, "frequency", 0),
                  json_str(e, "band") ? json_str(e, "band") : "", mode_from_name(json_str(e, "mode")), (float)json_num(e, "snr", 0));
        clip_t *c = &S.clips[S.nclips - 1];
        c->state = (int)json_num(e, "state", 0);
        const char *t = json_str(e, "text");
        if (t) c->text = strdup(t);
        if ((t = json_str(e, "by"))) snprintf(c->by, sizeof c->by, "%s", t);
    }
    json_free(j);
    int had = S.nclips;
    prune();                        /* the size limit may be lower than last time */
    if (S.nclips != had) save_index();
    find_whisper();
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_create(&worker, &at, worker_main, NULL);
    pthread_attr_destroy(&at);
}
