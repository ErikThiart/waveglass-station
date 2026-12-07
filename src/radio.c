/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Erik Thiart */
/*
 * The radio thread. It owns the receiver and shares its time between three jobs:
 *
 *   scanning      sweep the chosen bands over and over (most of the time)
 *   FM names      now and then, tune each broadcast station found and read its
 *                 RDS name and radio text
 *   aircraft      a minute or so in every ten on 1090 MHz, for ADS-B
 *
 * The scanner is a port of the Waveglass Mac app's Scanner (Sources/Engine/Scanner.swift),
 * on the driver's DSP library (msi2500_dsp.h).
 */
#define _GNU_SOURCE
#include "station.h"

#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "msi2500.h"
#include "msi2500_dsp.h"
#include "ais.h"
#include "rx.h"

#define USABLE         0.78
#define VOICE_MIN_BW   2500     /* Hz: narrower than this is a carrier, not a voice */
#define ADSB_RATE      6000000.0
#define ADSB_FREQ      1090000000.0
#define AIS_FREQ       162000000.0
#define FM_OFFSET      500000.0

static pthread_t  thread;
static volatile int running;
static const rx_backend *rxb;         /* the receiver in use */
static int    rx_open_ok;
static double rx_opened_at;          /* when the receiver last opened */
static int    rx_quick_losses;       /* times in a row it stopped soon after opening */

/* A receiver that opens but stops sending again within a minute, three times in a
 * row, is stuck on the USB bus (it happens on the Raspberry Pi 4 after a failed
 * restart): only resetting the USB controller brings it back, and that needs root.
 * The station leaves this file for the USB watchdog (contrib/pi4-usb-watchdog). */
#define USB_STUCK_FLAG "/dev/shm/waveglass-usb-stuck"

/* scanning parameters, from the receiver (and light mode) */
static double scan_rate = 7200000;
static int    fft_size = 8192, averages = 16;
#define FFT_MAX 8192
#define AVG_MAX 16

static void set_status(activity_t a, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void set_status(activity_t a, const char *fmt, ...)
{
    va_list ap;
    pthread_mutex_lock(&S.lock);
    S.activity = a;
    va_start(ap, fmt);
    vsnprintf(S.detail, sizeof S.detail, fmt, ap);
    va_end(ap);
    pthread_mutex_unlock(&S.lock);
}

static int device_ok(void) { return rxb && rx_open_ok && rxb->ok(); }

/* ---- scanner ---- */

typedef struct { double centre; char band[12]; } hop_t;
static hop_t  hops[256];
static int    nhops;
static struct { char band[12]; double lo, hi; } ranges[64];
static int    nranges;
static msid_spectrum *spec;

static void build_plan(void)
{
    double usable = scan_rate * USABLE;
    nhops = 0; nranges = 0;
    pthread_mutex_lock(&S.lock);
    for (int i = 0; i < S.npano; i++) free(S.pano[i].levels);
    S.npano = 0;
    for (int s = 0; s < S.set.nscan; s++) {
        const band_t *b = band_by_id(S.set.scan[s]);
        if (!b) continue;
        for (int r = 0; r < b->nranges; r++) {
            double lo = b->ranges[r][0], hi = b->ranges[r][1];
            if (nranges < 64) {
                snprintf(ranges[nranges].band, 12, "%s", b->id);
                ranges[nranges].lo = lo; ranges[nranges].hi = hi; nranges++;
            }
            if (S.npano < 48) {
                panorama_t *p = &S.pano[S.npano++];
                memset(p, 0, sizeof *p);
                snprintf(p->key, sizeof p->key, "%s#%d", b->id, r);
                snprintf(p->band, sizeof p->band, "%s", b->id);
                p->lo = lo; p->hi = hi; p->res = 5000;
                p->n = (int)((hi - lo) / p->res) + 1;
                p->levels = malloc(sizeof(float) * (size_t)p->n);
                for (int k = 0; k < p->n; k++) p->levels[k] = -140;
                p->floor = -100;
            }
            /* centre the hops on the range, with a channel of margin at each end, so the
               first and last channels sit inside a window and not on its edge */
            double margin = b->bandwidth > b->step ? b->bandwidth : b->step;
            int k = (int)ceil((hi - lo + 2 * margin) / usable);
            double c = (lo + hi) / 2 - (k - 1) * usable / 2;
            do {
                double centre = c + b->step / 2;             /* keep DC between two channels */
                if (rxb->supported(centre) && nhops < 256) {
                    hops[nhops].centre = centre;
                    snprintf(hops[nhops].band, 12, "%s", b->id);
                    nhops++;
                }
                c += usable;
            } while (--k > 0);
        }
    }
    /* sort by frequency: short retunes */
    for (int i = 1; i < nhops; i++)
        for (int k = i; k > 0 && hops[k].centre < hops[k - 1].centre; k--) { hop_t t = hops[k]; hops[k] = hops[k - 1]; hops[k - 1] = t; }
    S.hops_per_sweep = nhops;
    /* forget live signals of bands no longer scanned */
    int k = 0;
    for (int i = 0; i < S.nsig; i++) {
        int keep = 0;
        for (int s = 0; s < S.set.nscan; s++) if (!strcmp(S.sig[i].band, S.set.scan[s])) keep = 1;
        if (keep) S.sig[k++] = S.sig[i];
    }
    S.nsig = k;
    S.plan_changed = 0;
    pthread_mutex_unlock(&S.lock);
}

void radio_replan(void) { S.plan_changed = 1; }

static signal_t *sig_find(double f)
{
    for (int i = 0; i < S.nsig; i++) if (S.sig[i].freq == f) return &S.sig[i];
    return NULL;
}

static signal_t *sig_add(void)
{
    if (S.nsig == S.capsig) {
        S.capsig = S.capsig ? S.capsig * 2 : 128;
        S.sig = realloc(S.sig, (size_t)S.capsig * sizeof *S.sig);
        if (!S.sig) abort();
    }
    signal_t *s = &S.sig[S.nsig++];
    memset(s, 0, sizeof *s);
    return s;
}

/* narrower than this is a carrier, not a voice: at least 2.5 kHz and 3.5 FFT bins */
static double voice_min_bw(void) { double b = 3.5 * scan_rate / fft_size; return S.voice_min_bw = b > VOICE_MIN_BW ? b : VOICE_MIN_BW; }

static double duty(const signal_t *s)
{
    if (!s->nrecent) return 0;
    int on = 0;
    for (int i = 0; i < s->nrecent; i++) on += s->recent[i];
    return (double)on / s->nrecent;
}

static int is_digital(const signal_t *s)
{
    return s->bandwidth >= 16000 && s->bandwidth <= 30000 && s->mode != M_WFM && s->nrecent >= 6 && duty(s) > 0.8;
}

static int ref_harmonic(double f)
{
    double r = fmod(f, 24e6);
    return r < 50000 || r > 24e6 - 50000;
}

typedef struct { int mode; const char *reason; int weight; } guess_t;

/* How a signal is modulated, from its spectrum shape and envelope (Scanner.classify). */
static guess_t classify(const float *db, int peak, int a, int b, double bin_hz, float snr, const band_t *band, double freq)
{
    int prior = !strcmp(band->id, "hamhf") ? (freq < 10e6 ? M_LSB : M_USB) : (int)band->mode;
    if (!strcmp(band->id, "fm")) return (guess_t){ M_WFM, "FM broadcast band", 3 };
    double bw = (b - a + 1) * bin_hz;
    if (bw >= 60000) return (guess_t){ M_WFM, "Wide signal, typical of FM broadcast", 3 };
    if (b - a < 4) return (guess_t){ prior, "Plain carrier, no voice on it yet; using the band plan", 1 };
    if (snr < 12) return (guess_t){ prior, "Too weak to tell; using the band plan", 1 };

    int n = b - a + 1;
    float *inside = malloc(sizeof(float) * (size_t)n);
    memcpy(inside, db + a, sizeof(float) * (size_t)n);
    for (int i = 1; i < n; i++)
        for (int k = i; k > 0 && inside[k] < inside[k - 1]; k--) { float t = inside[k]; inside[k] = inside[k - 1]; inside[k - 1] = t; }
    float median = inside[n / 2];
    free(inside);
    float carrier = db[peak] - median;
    float lower = 0, upper = 0;
    for (int k = a; k <= b; k++) {
        if (k == peak) continue;
        float p = powf(10, db[k] / 10);
        if (k < peak) lower += p; else upper += p;
    }
    float asym = 10 * log10f(fmaxf(upper, 1e-20f) / fmaxf(lower, 1e-20f));
    float cv = msid_spectrum_envelope_cv(spec, a, b);
    float fm_limit = 0.12f + 1.2f / sqrtf(powf(10, snr / 10));

    if (carrier < 4 && fabsf(asym) > 6)
        return (guess_t){ asym > 0 ? M_USB : M_LSB, "Energy on one side only, no carrier: sideband", 2 };
    if (cv < fm_limit && carrier < 10) return (guess_t){ M_NFM, "Steady amplitude: frequency modulated voice", 2 };
    if (carrier >= 8 && cv >= fm_limit * 0.8f) return (guess_t){ M_AM, "Strong centre carrier with changing amplitude: AM", 2 };
    return (guess_t){ prior, "Unclear shape; using the band plan", 1 };
}

static void vote(signal_t *s, guess_t g)
{
    s->votes[g.mode] += g.weight;
    int total = 0, best = 0;
    for (int m = 0; m < M_COUNT; m++) { total += s->votes[m]; if (s->votes[m] > s->votes[best]) best = m; }
    if (g.mode == best) snprintf(s->reason, sizeof s->reason, "%s", g.reason);
    s->mode = best;
    s->confidence = (double)s->votes[best] / (total ? total : 1);
}

/* Analyse one hop's spectrum; marks what it saw in `seen`. */
static void analyse(const float *db, double centre, double *seen, int *nseen, int maxseen)
{
    const int n = fft_size;
    double bin_hz = scan_rate / n;
    int lo = (int)(n * (1 - USABLE) / 2), hi = n - lo;
    int dc_guard = (int)(20000 / bin_hz);
    /* noise floor per slice of the spectrum. At 7.2 MS/s, 64 slices (112 kHz; tested on
       the air). At 2.4 MS/s that would be 37 kHz, which an FM station fills, raising its
       own floor: there, slices of about 250 kHz */
    int slices = scan_rate > 4e6 ? 64 : (int)(scan_rate / 250e3);
    if (slices < 8) slices = 8;
    msid_detect_params_t params = { bin_hz, lo, hi, dc_guard, S.set.threshold, slices, 6 };
    static float floor_db[FFT_MAX];
    static msid_signal_t found[256];
    int count = msid_detect(db, n, &params, floor_db, found, 256);

    static float tmp[FFT_MAX];
    memcpy(tmp, floor_db + lo, sizeof(float) * (size_t)(hi - lo));
    int m = hi - lo;
    /* median floor (nth element by partial sort would do; n is small enough for qsort) */
    for (int i = 1; i < m; i++) {
        float v = tmp[i]; int k = i;
        while (k > 0 && tmp[k - 1] > v) { tmp[k] = tmp[k - 1]; k--; }
        tmp[k] = v;
    }
    float median_floor = tmp[m / 2];
    double now = now_s();

    pthread_mutex_lock(&S.lock);
    /* panorama: strongest level per 5 kHz cell, lightly smoothed with history */
    for (int pi = 0; pi < S.npano; pi++) {
        panorama_t *p = &S.pano[pi];
        if (p->lo > centre + scan_rate / 2 || p->hi < centre - scan_rate / 2) continue;
        int touched = 0;
        int c0 = -1; float best = -200;
        for (int k = lo; k < hi; k++) {
            double f = centre + (k - n / 2) * bin_hz;
            if (f < p->lo || f > p->hi) continue;
            int cell = (int)((f - p->lo) / p->res);
            float v = abs(k - n / 2) < dc_guard ? floor_db[k] : db[k];
            if (cell != c0) {
                if (c0 >= 0 && c0 < p->n) { float old = p->levels[c0]; p->levels[c0] = old < -139 ? best : 0.4f * old + 0.6f * best; }
                c0 = cell; best = v;
            } else if (v > best) best = v;
            touched = 1;
        }
        if (c0 >= 0 && c0 < p->n) { float old = p->levels[c0]; p->levels[c0] = old < -139 ? best : 0.4f * old + 0.6f * best; }
        if (touched) { p->floor = median_floor; p->updated = now; }
    }

    for (int i = 0; i < count; i++) {
        msid_signal_t *sg = &found[i];
        int peak = sg->peak_bin, a = sg->lo_bin, b = sg->hi_bin;
        double f = centre + (peak - n / 2) * bin_hz;
        const band_t *band = NULL;
        /* range ends are channel centres: a voice peak on the first or last channel
           can sit up to half a channel outside */
        for (int r = 0; r < nranges && !band; r++) {
            const band_t *rb = band_by_id(ranges[r].band);
            double edge = rb ? rb->step / 2 : 0;
            if (f >= ranges[r].lo - edge && f <= ranges[r].hi + edge) band = rb;
        }
        if (!band) continue;
        /* snap the centre of the occupied band, not the peak: the peak wanders with the audio */
        double cf = b - a >= 4 ? centre + ((a + b) / 2.0 - n / 2) * bin_hz : f;
        double snapped = band_snap(band, cf);
        /* AM's carrier towers over its voice sidebands, so its -10 dB width is the carrier's
           alone: on AM bands measure at -20 dB, where the voice shows (a bare carrier is
           still only about three bins wide there) */
        double bw_hz = sg->bandwidth_hz;
        if (band->mode == M_AM && sg->snr_db >= 26) {
            int a2 = peak, b2 = peak, lim = (int)(6000 / bin_hz);
            while (a2 > lo && peak - a2 < lim && db[a2 - 1] > sg->peak_db - 20) a2--;
            while (b2 < hi - 1 && b2 - peak < lim && db[b2 + 1] > sg->peak_db - 20) b2++;
            if ((b2 - a2 + 1) * bin_hz > bw_hz) bw_hz = (b2 - a2 + 1) * bin_hz;
        }
        int narrow = sg->bandwidth_hz < 3 * bin_hz;
        guess_t g = classify(db, peak, a, b, bin_hz, sg->snr_db, band, snapped);
        double fine = centre + (sg->centre_bin - n / 2) * bin_hz;

        signal_t *s = sig_find(snapped);
        if (s) {
            s->last = now;
            s->lastdb = sg->peak_db;
            if (sg->peak_db > s->peak) s->peak = sg->peak_db;
            s->snr = sg->snr_db;
            s->bandwidth = 0.8 * s->bandwidth + 0.2 * bw_hz;
        } else {
            s = sig_add();
            s->freq = snapped;
            snprintf(s->band, sizeof s->band, "%s", band->id);
            s->mode = g.mode;
            s->bandwidth = bw_hz;
            s->first = s->last = now;
            s->peak = s->lastdb = sg->peak_db;
            s->snr = sg->snr_db;
            s->interference = narrow && ref_harmonic(snapped);
        }
        vote(s, g);
        s->offset = fine - snapped;
        s->ch_snr = sg->channel_snr_db;
        if (*nseen < maxseen) seen[(*nseen)++] = snapped;
    }
    pthread_mutex_unlock(&S.lock);
}

static void finish_sweep(const double *seen, int nseen, double started)
{
    static heard_t heard[512];
    static double noise[512];
    static double stations[128][2];
    char bands[16][12]; int nb = 0;
    int nh = 0, nn = 0, ns = 0;
    double now = now_s();
    double bin_hz = scan_rate / fft_size;

    for (int i = 0; i < nhops; i++) {
        int dup = 0;
        for (int k = 0; k < nb; k++) if (!strcmp(bands[k], hops[i].band)) dup = 1;
        if (!dup && nb < 16) snprintf(bands[nb++], 12, "%s", hops[i].band);
    }

    pthread_mutex_lock(&S.lock);
    S.sweeps++;
    S.sweep_seconds = now - started;
    for (int i = 0; i < S.nsig; i++) {
        signal_t *s = &S.sig[i];
        int on = 0;
        for (int k = 0; k < nseen; k++) if (seen[k] == s->freq) { on = 1; break; }
        s->on_now = on;
        if (on) s->hits++;
        s->sweeps_since++;
        if (s->nrecent == 60) { memmove(s->recent, s->recent + 1, 59); s->nrecent--; }
        s->recent[s->nrecent++] = (uint8_t)on;
        int narrow = s->bandwidth < 4.5 * bin_hz;
        double r = fmod(s->freq, 500000);
        int clock_grid = r < 3000 || r > 497000;
        if (narrow && ((s->nrecent >= 10 && duty(s) > 0.6) || (clock_grid && s->hits >= 3))) s->interference = 1;
    }
    if (getenv("WG_DEBUG"))
        for (int i = 0; i < S.nsig; i++)
            if (S.sig[i].on_now) logmsg("sig %.4f %s %s bw %.0f snr %.0f hits %d int %d", S.sig[i].freq / 1e6, S.sig[i].band,
                                        mode_name(S.sig[i].mode), S.sig[i].bandwidth, S.sig[i].snr, S.sig[i].hits, S.sig[i].interference);
    /* forget one-off blips after a while */
    int k = 0;
    for (int i = 0; i < S.nsig; i++)
        if (S.sig[i].hits > 1 || S.sig[i].last > now - 15 * 60) S.sig[k++] = S.sig[i];
    S.nsig = k;

    for (int i = 0; i < S.nsig; i++) {
        signal_t *s = &S.sig[i];
        if (s->interference || is_digital(s)) { if (nn < 512) noise[nn++] = s->freq; continue; }
        if (s->on_now && s->bandwidth >= voice_min_bw() && s->mode != M_WFM && strcmp(s->band, "fm") && nh < 512) {
            heard_t *h = &heard[nh++];
            h->freq = s->freq;
            snprintf(h->band, sizeof h->band, "%s", s->band);
            h->mode = s->mode; h->snr = s->snr; h->offset = s->offset; h->ch_snr = s->ch_snr; h->bw = s->bandwidth;
        }
        if (!strcmp(s->band, "fm") && s->on_now && s->snr >= 15 && s->bandwidth > 60000 && ns < 128) {
            stations[ns][0] = s->freq; stations[ns][1] = s->snr; ns++;
        }
    }
    logbook_record_sweep(now, now - started, (const char (*)[12])bands, nb, heard, nh, noise, nn,
                         (const double (*)[2])stations, ns);
    pthread_mutex_unlock(&S.lock);
}

static void one_sweep(void)
{
    static float frames[AVG_MAX * 2 * FFT_MAX];
    static float db[FFT_MAX];
    static double seen[1024];
    int nseen = 0;
    double started = now_s();

    for (int i = 0; i < nhops && running; i++) {
        if (S.plan_changed || remote_wanted()) return;
        rxb->tune(hops[i].centre);
        pthread_mutex_lock(&S.lock);
        S.hop = hops[i].centre;
        pthread_mutex_unlock(&S.lock);
        /* with the settle hold on, everything after msi_set_frequency returns is good */
        rx_discard();
        int got = 0;
        double deadline = now_s() + 0.25;
        while (got < averages && running) {
            double left = deadline - now_s();
            if (left <= 0 || !rx_read(frames + (size_t)got * 2 * fft_size, fft_size, left)) break;
            got++;
        }
        if (!device_ok()) return;
        if (!got) continue;
        msid_spectrum_average(spec, frames, (unsigned)got, db);
        analyse(db, hops[i].centre, seen, &nseen, 1024);
    }
    if (running && nhops) finish_sweep(seen, nseen, started);
}

/* ---- FM station names (RDS) ---- */

static int fm_candidates(double now, double *out, int max)
{
    int n = 0;
    pthread_mutex_lock(&S.lock);
    for (int i = 0; i < S.nst && n < max; i++) {
        fmstation_t *x = &S.st[i];
        if (now - x->last > 2 * 3600) continue;
        int due;
        if (x->name[0]) due = now - x->named_at > 12 * 3600 && now - x->tried_at > 3600;
        else {
            int t = x->tries < 8 ? x->tries : 8;
            due = x->tried_at == 0 || now - x->tried_at > 1800.0 * t;
        }
        if (due) out[n++] = x->freq;
    }
    pthread_mutex_unlock(&S.lock);
    return n;
}

static void read_station(double f)
{
    set_status(ACT_FM_NAMES, "Reading the name of the FM station on %.1f MHz", f / 1e6);
    rxb->tune((f - FM_OFFSET));
    rxb->agc(1);
    rx_discard();
    msid_demod *d = msid_demod_new(scan_rate);
    msid_rds *r = msid_rds_new();
    msid_demod_set_mode(d, MSID_WFM, 0);
    msid_demod_set_offset(d, FM_OFFSET);
    const size_t n = 72000;                        /* 10 ms */
    float *iq = malloc(sizeof(float) * 2 * n);
    float audio[600];
    char last_ps[20] = "";
    int stable = 0;
    double t0 = now_s(), next_check = t0 + 1;
    msid_rds_info_t info;
    memset(&info, 0, sizeof info);
    while (running && !remote_wanted()) {
        if (!rx_read(iq, n, 1.0)) break;
        msid_demod_process(d, iq, n, audio, 600);
        size_t mn = 0;
        const float *mpx = msid_demod_mpx(d, &mn);
        if (mpx && mn) msid_rds_process(r, mpx, mn);
        double t = now_s();
        if (t < next_check) continue;
        next_check = t + 1;
        msid_rds_info(r, &info);
        if (info.has_station_name) {
            if (!strcmp(info.station_name, last_ps)) stable++;
            else { stable = 0; snprintf(last_ps, sizeof last_ps, "%s", info.station_name); }
        }
        double el = t - t0;
        if (el > 4 && info.groups == 0) break;                         /* no RDS on this one */
        if (stable >= 2 && (info.has_radio_text || el > 9)) break;
        if (el > 14) break;
    }
    msid_rds_info(r, &info);
    pthread_mutex_lock(&S.lock);
    for (int i = 0; i < S.nst; i++)
        if (S.st[i].freq == f) { S.st[i].tried_at = now_s(); S.st[i].tries++; }
    if (info.has_station_name || info.has_radio_text) {
        char ps[20];
        snprintf(ps, sizeof ps, "%s", info.station_name);
        for (int i = (int)strlen(ps) - 1; i >= 0 && ps[i] == ' '; i--) ps[i] = 0;   /* trailing spaces */
        char *p = ps; while (*p == ' ') p++;
        char rt[132];
        snprintf(rt, sizeof rt, "%s", info.radio_text);
        for (int i = (int)strlen(rt) - 1; i >= 0 && rt[i] == ' '; i--) rt[i] = 0;
        logbook_station_name(f, info.has_station_name ? p : NULL, info.has_radio_text ? rt : NULL,
                             info.pty, info.has_pi ? info.pi : -1);
        logmsg("FM %.1f MHz: \"%s\" %s", f / 1e6, p, rt);
    }
    pthread_mutex_unlock(&S.lock);
    free(iq);
    msid_rds_free(r);
    msid_demod_free(d);
    rxb->gain(S.set.gain);                 /* back to the scanner's fixed gain */
}

/* ---- aircraft (ADS-B) ---- */

static int bits(const uint8_t *m, int from, int count)
{
    int v = 0;
    for (int i = from; i < from + count; i++) v = (v << 1) | ((m[i / 8] >> (7 - i % 8)) & 1);
    return v;
}

static double cmod(double a, double b) { return a - b * floor(a / b); }

static int nl(double lat)
{
    double a = fabs(lat);
    if (a < 1e-9) return 59;
    if (fabs(a - 87) < 1e-9) return 2;
    if (a > 87) return 1;
    double x = 1 - (1 - cos(M_PI / 30)) / pow(cos(M_PI / 180 * a), 2);
    return (int)floor(2 * M_PI / acos(x));
}

static int cpr_global(int elat, int elon, int olat, int olon, int newest_odd, double *lat, double *lon)
{
    double s = 131072.0;
    double le = elat / s, lo = olat / s, ge = elon / s, go = olon / s;
    double j = floor(59 * le - 60 * lo + 0.5);
    double lat0 = 360.0 / 60 * (cmod(j, 60) + le), lat1 = 360.0 / 59 * (cmod(j, 59) + lo);
    if (lat0 >= 270) lat0 -= 360;
    if (lat1 >= 270) lat1 -= 360;
    if (nl(lat0) != nl(lat1)) return 0;
    double la = newest_odd ? lat1 : lat0;
    int n = nl(la);
    double ni = (newest_odd ? n - 1 : n); if (ni < 1) ni = 1;
    double m = floor(ge * (n - 1) - go * n + 0.5);
    double lg = 360.0 / ni * (cmod(m, ni) + (newest_odd ? go : ge));
    if (lg >= 180) lg -= 360;
    if (fabs(la) > 90) return 0;
    *lat = la; *lon = lg;
    return 1;
}

static void cpr_local(int clat, int clon, int odd, double rlat, double rlon, double *lat, double *lon)
{
    double s = 131072.0, f = odd ? 1 : 0;
    double yl = clat / s, xl = clon / s;
    double dlat = 360.0 / (60 - f);
    double j = floor(rlat / dlat) + floor(0.5 + cmod(rlat, dlat) / dlat - yl);
    double la = dlat * (j + yl);
    int z = nl(la) - (int)f;
    double dlon = 360.0 / (z < 1 ? 1 : z);
    double m = floor(rlon / dlon) + floor(0.5 + cmod(rlon, dlon) / dlon - xl);
    *lat = la; *lon = dlon * (m + xl);
}

static double dist_km(double a1, double o1, double a2, double o2)
{
    double r = M_PI / 180, dl = (a2 - a1) * r, dn = (o2 - o1) * r;
    double h = sin(dl / 2) * sin(dl / 2) + cos(a1 * r) * cos(a2 * r) * sin(dn / 2) * sin(dn / 2);
    return 6371 * 2 * atan2(sqrt(h), sqrt(1 - h));
}

/* the middle of the station's own grid square (as set, up to 8 characters: within about 500 m) */
static int grid_centre(const char *g, double *lat, double *lon)
{
    size_t n = strlen(g);
    if (n < 4) return 0;
    double lo = (toupper((unsigned char)g[0]) - 'A') * 20.0 + (g[2] - '0') * 2.0 - 180, la = (toupper((unsigned char)g[1]) - 'A') * 10.0 + (g[3] - '0') - 90;
    double w = 2, h = 1;
    if (n >= 6) { w = 5 / 60.0; h = 2.5 / 60.0; lo += (tolower((unsigned char)g[4]) - 'a') * w; la += (tolower((unsigned char)g[5]) - 'a') * h; }
    if (n >= 8) { w = 0.5 / 60.0; h = 0.25 / 60.0; lo += (g[6] - '0') * w; la += (g[7] - '0') * h; }
    *lat = la + h / 2; *lon = lo + w / 2;
    return 1;
}

/* how far the station hears aircraft (or ships) in each direction, out to max_km: for aircraft a
   second position that agrees with the first counts, so one bad decode can't stretch it */
static void note_range(double *range, double *positions, double max_km, double la, double lo)
{
    double sl, so;
    if (!grid_centre(S.set.grid, &sl, &so)) return;
    double d = dist_km(sl, so, la, lo);
    if (d > max_km) return;
    double r = M_PI / 180;
    double br = atan2(sin((lo - so) * r) * cos(la * r), cos(sl * r) * sin(la * r) - sin(sl * r) * cos(la * r) * cos((lo - so) * r)) / r;
    int sec = (int)((br < 0 ? br + 360 : br) / 10) % 36;
    if (d > range[sec]) { range[sec] = d; S.dirty = 1; }
    (*positions)++;
}

static void on_modes(const uint8_t msg[14], float level, void *ctx)
{
    (void)ctx;
    int df = bits(msg, 0, 5);
    if (df != 17 && df != 18) return;
    uint32_t icao = (uint32_t)bits(msg, 8, 24);
    int tc = bits(msg, 32, 5);
    double now = now_s();

    pthread_mutex_lock(&S.lock);
    S.air_messages++;
    aircraft_t *a = NULL;
    for (int i = 0; i < S.nair; i++) if (S.air[i].icao == icao) { a = &S.air[i]; break; }
    if (!a) {
        if (S.nair == 256) {
            int old = 0;
            for (int i = 1; i < S.nair; i++) if (S.air[i].last < S.air[old].last) old = i;
            S.air[old] = S.air[--S.nair];
        }
        a = &S.air[S.nair++];
        memset(a, 0, sizeof *a);
        a->icao = icao;
        a->first = now;
    }
    int new_session = a->last < S.air_session_start;
    a->last = now;
    a->messages++;
    a->level = 20 * log10f(fmaxf(level, 1e-9f));

    if (tc >= 1 && tc <= 4) {
        static const char cs[] = "#ABCDEFGHIJKLMNOPQRSTUVWXYZ##### ###############0123456789######";
        char s[9]; int k = 0;
        for (int i = 0; i < 8; i++) { char c = cs[bits(msg, 40 + 6 * i, 6)]; if (c != '#' && c != ' ') s[k++] = c; }
        s[k] = 0;
        if (k) snprintf(a->callsign, sizeof a->callsign, "%s", s);
        a->category = bits(msg, 37, 3);
    } else if (tc >= 9 && tc <= 18) {
        int alt = bits(msg, 40, 12);
        if (alt && (alt & 0x10)) { int nn = ((alt & 0xFE0) >> 1) | (alt & 0xF); a->altitude = nn * 25 - 1000; a->has_alt = 1; }
        int odd = bits(msg, 53, 1), clat = bits(msg, 54, 17), clon = bits(msg, 71, 17);
        if (odd) { a->odd_lat = clat; a->odd_lon = clon; a->odd_at = now; }
        else { a->even_lat = clat; a->even_lon = clon; a->even_at = now; }
        double la = 0, lo = 0; int ok = 0;
        if (a->has_pos && now - a->lastpos < 30) { cpr_local(clat, clon, odd, a->lat, a->lon, &la, &lo); ok = 1; }
        else if (a->even_at > 0 && a->odd_at > 0 && fabs(a->even_at - a->odd_at) < 10)
            ok = cpr_global(a->even_lat, a->even_lon, a->odd_lat, a->odd_lon, odd, &la, &lo);
        if (ok && a->has_pos && dist_km(a->lat, a->lon, la, lo) > 2 + (now - a->lastpos) * 0.35) ok = 0;
        if (ok) {
            if (a->has_pos) note_range(S.air_range, &S.air_positions, 600, la, lo);
            a->lat = la; a->lon = lo; a->has_pos = 1; a->lastpos = now;
            if (!a->ntrail || dist_km(a->trail[a->ntrail - 1][0], a->trail[a->ntrail - 1][1], la, lo) > 0.2) {
                if (a->ntrail == 60) { memmove(a->trail[0], a->trail[1], sizeof a->trail[0] * 59); a->ntrail--; }
                a->trail[a->ntrail][0] = la; a->trail[a->ntrail][1] = lo; a->ntrail++;
            }
        }
    } else if (tc == 19) {
        int sub = bits(msg, 37, 3);
        if (sub == 1 || sub == 2) {
            int ew = bits(msg, 46, 10), ns = bits(msg, 57, 10);
            if (ew > 0 && ns > 0) {
                double sc = sub == 2 ? 4 : 1;
                double vx = (ew - 1) * sc * (bits(msg, 45, 1) ? -1 : 1);
                double vy = (ns - 1) * sc * (bits(msg, 56, 1) ? -1 : 1);
                double tr = atan2(vx, vy) * 180 / M_PI;
                if (tr < 0) tr += 360;
                a->speed = sqrt(vx * vx + vy * vy); a->track = tr; a->has_vel = 1;
                int vr = bits(msg, 69, 9);
                if (vr) { a->vrate = (vr - 1) * 64 * (bits(msg, 68, 1) ? -1 : 1); a->has_vrate = 1; }
            }
        }
    }
    logbook_plane(a, new_session);
    pthread_mutex_unlock(&S.lock);
}

static int restart_at(double rate)
{
    if (rxb->start(rate) == 0) return 1;
    logmsg("restart at %.2f MS/s failed", rate / 1e6);
    /* back to the scanning rate, so a receiver that can't do this rate right now keeps scanning */
    if (rate != scan_rate && rxb->start(scan_rate) == 0) logmsg("carrying on at %.2f MS/s", scan_rate / 1e6);
    return 0;
}

static void aircraft_session(int minutes)
{
    double now = now_s();
    pthread_mutex_lock(&S.lock);
    S.air_session_start = now;
    S.air_session_end = now + minutes * 60.0;
    pthread_mutex_unlock(&S.lock);
    set_status(ACT_AIRCRAFT, "Listening for aircraft on 1090 MHz");
    double rate = rxb->adsb_rate;
    if (!restart_at(rate)) return;
    rxb->tune(ADSB_FREQ);
    rxb->gain(80);                         /* (station scale, 0-102) high and fixed: replies are short bursts an AGC can't follow */
    rx_discard();
    msid_modes *m = msid_modes_new(on_modes, NULL);
    /* 10 ms blocks; receivers slower than 6 MS/s are resampled (linear, on |IQ|) */
    const size_t n = (size_t)(rate / 100);
    const double up = ADSB_RATE / rate;
    float *iq = malloc(sizeof(float) * 2 * n);
    float *mag = malloc(sizeof(float) * (size_t)(n * up + 8));
    float *in = malloc(sizeof(float) * (n + 1));
    float prev = 0;
    while (running && now_s() < S.air_session_end && !S.plan_changed && !remote_wanted()) {
        if (!rx_read(iq, n, 1.0)) { if (!device_ok()) break; continue; }
        if (up == 1) msid_modes_process_iq(m, iq, n);
        else {
            in[0] = prev;
            for (size_t i = 0; i < n; i++) in[i + 1] = sqrtf(iq[2 * i] * iq[2 * i] + iq[2 * i + 1] * iq[2 * i + 1]);
            prev = in[n];
            size_t no = (size_t)(n * up);
            for (size_t k = 0; k < no; k++) {
                double x = k / up;
                size_t i = (size_t)x;
                float fr = (float)(x - (double)i);
                mag[k] = in[i] * (1 - fr) + in[i + 1] * fr;
            }
            msid_modes_process_mag(m, mag, no);
        }
        int left = (int)(S.air_session_end - now_s());
        set_status(ACT_AIRCRAFT, "Listening for aircraft on 1090 MHz (%d s left)", left > 0 ? left : 0);
    }
    free(iq); free(mag); free(in);
    msid_modes_free(m);
    pthread_mutex_lock(&S.lock);
    S.air_session_end = now_s();
    /* a spell of 30 s or more counts towards "aircraft per listening spell" for its hour */
    if (S.air_session_end - S.air_session_start >= 30) {
        int seen = 0;
        for (int i = 0; i < S.nair; i++) if (S.air[i].last >= S.air_session_start) seen++;
        int h = week_hour(S.air_session_start);
        S.air_sessions[h] += 1; S.air_seen[h] += seen; S.dirty = 1;
    }
    pthread_mutex_unlock(&S.lock);
    if (!device_ok()) return;
    rxb->gain(S.set.gain);
    restart_at(scan_rate);
}

/* ---- ships (AIS) ----
 * The two AIS channels, 161.975 and 162.025 MHz, both fit in the I/Q around 162.000 MHz,
 * at the scanning rate. */

static void on_ais(const ais_msg_t *m, void *ctx)
{
    (void)ctx;
    double now = now_s();
    pthread_mutex_lock(&S.lock);
    S.ship_frames++;
    ship_t *s = NULL;
    for (int i = 0; i < S.nships; i++) if (S.ships[i].mmsi == m->mmsi) { s = &S.ships[i]; break; }
    if (!s) {
        if (S.nships == 128) {
            int old = 0;
            for (int i = 1; i < S.nships; i++) if (S.ships[i].last < S.ships[old].last) old = i;
            S.ships[old] = S.ships[--S.nships];
        }
        s = &S.ships[S.nships++];
        memset(s, 0, sizeof *s);
        s->mmsi = m->mmsi;
        s->first = now;
    }
    int new_session = s->last < S.ship_session_start;
    s->last = now;
    s->messages++;
    if (m->name[0]) snprintf(s->name, sizeof s->name, "%s", m->name);
    if (m->destination[0]) snprintf(s->destination, sizeof s->destination, "%s", m->destination);
    if (m->ship_type) s->ship_type = m->ship_type;
    if (m->has_speed) { s->speed = m->speed; s->has_speed = 1; }
    if (m->has_course) { s->course = m->course; s->has_course = 1; }
    if (m->has_pos) {
        s->lat = m->lat; s->lon = m->lon; s->has_pos = 1;
        note_range(S.ship_range, &S.ship_positions, 300, m->lat, m->lon);
    }
    logbook_ship(s, new_session);
    pthread_mutex_unlock(&S.lock);
}

static void ships_session(int minutes)
{
    double now = now_s();
    pthread_mutex_lock(&S.lock);
    S.ship_session_start = now;
    S.ship_session_end = now + minutes * 60.0;
    pthread_mutex_unlock(&S.lock);
    set_status(ACT_SHIPS, "Listening for ships on 162 MHz");
    rxb->tune(AIS_FREQ);
    rx_discard();
    ais_rx *a = ais_new(scan_rate, on_ais, NULL);
    const size_t n = (size_t)(scan_rate / 100);
    float *iq = malloc(sizeof(float) * 2 * n);
    while (a && iq && running && now_s() < S.ship_session_end && !S.plan_changed && !remote_wanted()) {
        if (!rx_read(iq, n, 1.0)) { if (!device_ok()) break; continue; }
        ais_process(a, iq, n);
        int left = (int)(S.ship_session_end - now_s());
        set_status(ACT_SHIPS, "Listening for ships on 162 MHz (%d s left)", left > 0 ? left : 0);
    }
    free(iq);
    ais_free(a);
    pthread_mutex_lock(&S.lock);
    S.ship_session_end = now_s();
    if (S.ship_session_end - S.ship_session_start >= 30) {
        int seen = 0;
        for (int i = 0; i < S.nships; i++) if (S.ships[i].last >= S.ship_session_start) seen++;
        int h = week_hour(S.ship_session_start);
        S.ship_sessions[h] += 1; S.ship_seen[h] += seen; S.dirty = 1;
    }
    pthread_mutex_unlock(&S.lock);
}

/* ---- recording a transmission ----
 * The scanner stops on the channel, demodulates it and writes a 16 kHz WAV until
 * it has been quiet for 2 s (60 s at most), then carries on scanning. */

static double cooldown_f[64], cooldown_until[64];

static int cooling(double f, double now)
{
    for (int i = 0; i < 64; i++) if (cooldown_f[i] == f && now < cooldown_until[i]) return 1;
    return 0;
}

static void cool(double f, double until)
{
    int k = 0;
    for (int i = 0; i < 64; i++) if (cooldown_until[i] < cooldown_until[k]) k = i;
    cooldown_f[k] = f; cooldown_until[k] = until;
}

static void wav_header(FILE *f, unsigned frames, unsigned rate)
{
    unsigned d = frames * 2, riff = 36 + d, fmt = 16, br = rate * 2;
    unsigned short pcm = 1, ch = 1, ba = 2, bits = 16;
    fseek(f, 0, SEEK_SET);
    fwrite("RIFF", 1, 4, f); fwrite(&riff, 4, 1, f); fwrite("WAVEfmt ", 1, 8, f);
    fwrite(&fmt, 4, 1, f); fwrite(&pcm, 2, 1, f); fwrite(&ch, 2, 1, f); fwrite(&rate, 4, 1, f);
    fwrite(&br, 4, 1, f); fwrite(&ba, 2, 1, f); fwrite(&bits, 2, 1, f);
    fwrite("data", 1, 4, f); fwrite(&d, 4, 1, f);
    fseek(f, 0, SEEK_END);
}

static void record_channel(double f, int mode, const char *band, float snr)
{
    const double off = 250000;
    char path[1400], name[128];
    double t0 = now_s();
    if (clips_new_path(t0, f, path, sizeof path, name, sizeof name) != 0) return;
    FILE *wf = fopen(path, "wb");
    if (!wf) return;
    wav_header(wf, 0, 16000);

    const band_t *b = band_by_id(band);
    set_status(ACT_RECORDING, "Recording %.4f MHz (%s)", f / 1e6, b ? b->name : band);
    pthread_mutex_lock(&S.lock); S.rec_freq = f; S.rec_start = t0; pthread_mutex_unlock(&S.lock);
    rxb->tune(f + off);
    rx_discard();
    msid_demod *d = msid_demod_new(scan_rate);
    static const msid_mode_t MAP[] = { MSID_WFM, MSID_NFM, MSID_AM, MSID_USB, MSID_LSB };
    msid_demod_set_mode(d, MAP[mode >= 0 && mode < M_COUNT ? mode : M_NFM], 0);
    msid_demod_set_offset(d, -off);
    msid_demod_set_volume(d, 0.9f);
    const size_t n = (size_t)(scan_rate / 50);          /* 20 ms */
    float *iq = malloc(sizeof(float) * 2 * n), audio[1200];
    int16_t pcm[400];
    unsigned frames = 0;
    float peak = -200;
    double last_on = now_s(), heard = 0;
    int capped = 0, hiss = 0, run = 0;
    double lvl = 0, ratio = 0, es = 0, e_frame = 0;
    static float lv[3000]; int nlv = 0;           /* audio level of each frame with signal */
    while (running && !S.plan_changed && !remote_wanted()) {
        if (!rx_read(iq, n, 1.0)) { if (!device_ok()) break; continue; }
        size_t na = msid_demod_process(d, iq, n, audio, 1200);
        float p = msid_demod_channel_power(d);
        double t = now_s();
        if (p > peak) peak = p;
        int on = p > peak - 12;                         /* the signal, not the noise left after it */
        if (mode == M_NFM) {
            /* FM noise squelch: with no carrier the demodulator puts out loud hiss
               (about -13 dBFS here); a carrier quiets it, even with speech on it.
               Audio comes in bursts, so the last verdict holds between them. */
            if (na > 2) {
                double e = 0, hf = 0;
                for (size_t i = 0; i < na; i++) e += (double)audio[i] * audio[i];
                for (size_t i = 2; i < na; i++) { double x = audio[i] - 2 * audio[i - 1] + audio[i - 2]; hf += x * x; }
                e /= na;
                e_frame = e;
                es = es > 0 ? 0.75 * es + 0.25 * e : e;          /* about 80 ms smoothing */
                lvl = 10 * log10(es + 1e-12); ratio = hf / (e * na + 1e-15);
                /* measured on the MSi2500 at 7.2 MS/s: hiss -16 to -11 dBFS, speech and quiet
                   carriers -19 and below */
                hiss = lvl > -17;
            }
            if (hiss) on = 0;
        }
        if (getenv("WG_DEBUG")) logmsg("rec p %.1f peak %.1f lvl %.1f ratio %.3f hiss %d on %d", p, peak, lvl, ratio, hiss, on);
        /* a call holds for a while; single frames between bursts of hiss don't count */
        run = on ? run + 1 : 0;
        if (on && na && nlv < 3000) lv[nlv++] = (float)(10 * log10(e_frame + 1e-12));
        if (run >= 5) { last_on = t; heard += (run == 5 ? 5 : 1) * n / scan_rate; }
        size_t k = 0;
        for (size_t i = 0; i + 2 < na; i += 3) {       /* 48 -> 16 kHz */
            float v = (audio[i] + audio[i + 1] + audio[i + 2]) / 3;
            pcm[k++] = (int16_t)lrintf(fmaxf(-1, fminf(1, v)) * 32767);
        }
        fwrite(pcm, 2, k, wf);
        frames += (unsigned)k;
        if (t - last_on > 2) break;
        if (t - t0 > 60) { capped = 1; break; }
    }
    double end = last_on;
    wav_header(wf, frames, 16000);
    fclose(wf);
    free(iq);
    msid_demod_free(d);
    if (capped) cool(f, now_s() + 600);                  /* on all the time: don't keep stopping for it */
    cool(f, now_s() + 3);                                /* let the scanner move on first */
    /* Speech rises and falls by syllable (the level of 60 ms blocks varies by several dB);
       a digital voice or data signal (DMR, dPMR, NXDN, telemetry) or a bare carrier
       demodulates to a steady level. Measured: speech 7 dB, a DMR-like burst 0.25 dB. */
    int steady = 0;
    double level_sd = 99;
    if (mode == M_NFM && nlv >= 15) {
        double m = 0, v = 0; int nb = 0;
        float bl[1000];
        for (int i = 0; i + 3 <= nlv && nb < 1000; i += 3) bl[nb++] = (lv[i] + lv[i + 1] + lv[i + 2]) / 3;
        for (int i = 0; i < nb; i++) m += bl[i];
        m /= nb;
        for (int i = 0; i < nb; i++) v += (bl[i] - m) * (bl[i] - m);
        level_sd = sqrt(v / nb);
        steady = level_sd < 1.5;
        if (getenv("WG_DEBUG") || getenv("WG_KEEP_ALL")) logmsg("rec %s: %d blocks, level sd %.2f dB", name, nb, sqrt(v / nb));
    }
    if (getenv("WG_KEEP_ALL")) {                 /* research: keep every recording, label it in the log */
        logmsg("corpus %s steady %d heard %.1f capped %d", name, steady, heard, capped);
        if (steady) cool(f, now_s() + 1800);
        if (heard < 0.8) cool(f, now_s() + 90);
        steady = 0;
        if (heard < 0.8) heard = 0.8;
    }
    pthread_mutex_lock(&S.lock);
    S.rec_freq = 0;
    if (steady) {
        channel_t *c = channel_find(f);
        if (c) c->digital_at = now_s();
        logmsg("%.4f MHz sounds like data or digital voice (a steady level, no speech); not recording it", f / 1e6);
        unlink(path);
        cool(f, now_s() + 1800);
    } else if (heard >= 0.8) {
        clips_add(name, t0, frames / 16000.0, f, band, mode, snr);
        logbook_extend(f, t0, end);
        /* a full minute with little change in level is most likely an idle carrier (11 of
           30 minutes on the first night's corpus): keep the recording for the transcriber
           to judge, but don't spend the receiver on it again for half an hour */
        if (capped && level_sd < 4) cool(f, now_s() + 1800);
    } else {
        unlink(path);
        cool(f, now_s() + 90);       /* only hiss: a data channel, or the call had ended */
    }
    pthread_mutex_unlock(&S.lock);
    rxb->tune(hops[0].centre);
}

/* After a sweep: a voice channel worth recording that is on air now, or 0. */
static double pick_recording(int *mode, char band[12], float *snr)
{
    if (!S.set.record) return 0;
    double now = now_s(), best = 0;
    float bs = -1;
    pthread_mutex_lock(&S.lock);
    for (int i = 0; i < S.nsig; i++) {
        signal_t *s = &S.sig[i];
        if (!s->on_now || s->interference || s->bandwidth < voice_min_bw() || s->mode == M_WFM || !strcmp(s->band, "fm")) continue;
        if (s->bandwidth >= 16000 && s->bandwidth <= 30000) continue;          /* digital */
        if (cooling(s->freq, now)) continue;
        channel_t *c = channel_find(s->freq);
        if (S.set.record == 1 && !(c && c->alert)) continue;
        if (c && c->digital_at > now - 6 * 3600) continue;              /* digital: nothing to hear */
        if (s->snr > bs) { bs = s->snr; best = s->freq; *mode = s->mode; snprintf(band, 12, "%s", s->band); *snr = s->snr; }
    }
    pthread_mutex_unlock(&S.lock);
    return best;
}

/* ---- remote listening (the Waveglass Mac app) ----
 * While an app listens, the scanner stands aside: the radio sits on the app's
 * channel and streams it (remote.c sends the frames). Scanning resumes a few
 * seconds after the last app leaves. */

/* IMA ADPCM, 4 bits a sample; each block carries its own starting state. */
static const int IMA_STEP[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97, 107, 118,
    130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963, 1060,
    1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484,
    7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767 };
static const int IMA_IDX[16] = { -1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8 };

static size_t adpcm_encode(const int16_t *pcm, size_t n, int *pred, int *idx, uint8_t *out)
{
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        int step = IMA_STEP[*idx], diff = pcm[i] - *pred, code = 0;
        if (diff < 0) { code = 8; diff = -diff; }
        int delta = step >> 3;
        if (diff >= step) { code |= 4; diff -= step; delta += step; }
        step >>= 1;
        if (diff >= step) { code |= 2; diff -= step; delta += step; }
        step >>= 1;
        if (diff >= step) { code |= 1; delta += step; }
        *pred += code & 8 ? -delta : delta;
        if (*pred > 32767) *pred = 32767;
        if (*pred < -32768) *pred = -32768;
        *idx += IMA_IDX[code];
        if (*idx < 0) *idx = 0;
        if (*idx > 88) *idx = 88;
        if (i & 1) out[o++] |= (uint8_t)(code << 4); else out[o] = (uint8_t)code;
    }
    return (n + 1) / 2;
}

static void put_le(uint8_t *p, const void *v, size_t n) { memcpy(p, v, n); }   /* the station runs little-endian (x86, ARM) */

static void remote_session(void)
{
    const double rate = 2400000;                     /* light on the CPU; a multiple of 480 kHz for the demodulator */
    const size_t n = (size_t)(rate / 50);           /* 20 ms */
    const int fftn = 2048, avg = 8, out_bins = 1024;
    const double usable = rate * 0.40;              /* channel may sit this far from the tuner's centre */
    static const msid_mode_t MAP[] = { MSID_WFM, MSID_NFM, MSID_AM, MSID_USB, MSID_LSB };

    if (rate != scan_rate && !restart_at(rate)) { sleep(1); return; }
    msid_demod *d = msid_demod_new(rate);
    msid_spectrum *sp = msid_spectrum_new((unsigned)fftn);
    float *iq = malloc(sizeof(float) * 2 * n);
    float *audio = malloc(sizeof(float) * (n * 48000 / (size_t)rate + 64));
    int16_t *pcm = malloc(sizeof(int16_t) * 2048);
    uint8_t *adp = malloc(1100);
    float *db = malloc(sizeof(float) * (size_t)fftn);
    int8_t *wide = malloc(2 * n);
    /* narrow I/Q: the channel mixed to 0 Hz, low-passed and cut to 240 kS/s */
    enum { NTAPS = 64, DEC = 10 };
    float taps[NTAPS], hist[2 * NTAPS * 2];
    msid_lowpass(taps, NTAPS, 100000, rate);
    memset(hist, 0, sizeof hist);
    int hpos = 0, dph = 0;
    int16_t *narrow = malloc(sizeof(int16_t) * 2 * (n / DEC + 2));
    double ph_re = 1, ph_im = 0;

    remote_tune_t t;
    unsigned gen = 0;
    double lo = 0;
    int first = 1, block = 0, pred = 0, idx = 0;
    double last_status = 0;
    while (running && remote_wanted() && !S.reopen && device_ok()) {
        remote_get(&t);
        if (first || t.gen != gen) {
            const band_t *b = band_for(t.freq);
            int mode = t.mode >= 0 && t.mode < M_COUNT ? t.mode : M_NFM;
            msid_demod_set_mode(d, MAP[mode], t.bw);
            double half = msid_demod_bandwidth(d) / 2;
            double off = t.freq - lo;
            if (first || fabs(off) + half > usable || fabs(off) - half < 15000) {
                /* retune, keeping the tuner's own DC spike well clear of the channel */
                lo = t.freq + (mode == M_WFM ? 400000 : 250000);
                if (!rxb->supported(lo)) lo = t.freq - (mode == M_WFM ? 400000 : 250000);
                rxb->tune(lo);
                rx_discard();
                msid_spectrum_reset(sp);
            }
            msid_demod_set_offset(d, t.freq - lo);
            msid_demod_set_squelch(d, t.squelch);
            if (t.gain < 0) rxb->agc(1); else { rxb->agc(0); rxb->gain(t.gain); }
            set_status(ACT_REMOTE, "Listening for %s on %.4f MHz (%s)", remote_controller()[0] ? remote_controller() : "the Waveglass app",
                       t.freq / 1e6, b ? b->name : mode_friendly(mode));
            gen = t.gen;
            first = 0;
            last_status = 0;
        }
        if (!rx_read(iq, n, 1.0)) continue;
        block++;

        /* audio: 48 kHz for broadcast FM, 16 kHz for voice */
        size_t na = msid_demod_process(d, iq, n, audio, n * 48000 / (size_t)rate + 64);
        int full = t.mode == M_WFM;
        size_t np = 0;
        if (full) for (size_t i = 0; i < na && np < 2048; i++) pcm[np++] = (int16_t)lrintf(fmaxf(-1, fminf(1, audio[i])) * 32767);
        else for (size_t i = 0; i + 2 < na && np < 2048; i += 3) pcm[np++] = (int16_t)lrintf(fmaxf(-1, fminf(1, (audio[i] + audio[i + 1] + audio[i + 2]) / 3)) * 32767);
        if (np) {
            uint8_t h[12];
            uint32_t ar = full ? 48000 : 16000;
            uint16_t ns = (uint16_t)np;
            int16_t p0 = (int16_t)pred;
            put_le(h, &ar, 4); put_le(h + 4, &ns, 2); put_le(h + 6, &p0, 2); h[8] = (uint8_t)idx; h[9] = 0; h[10] = 0; h[11] = 0;
            size_t an = adpcm_encode(pcm, np, &pred, &idx, adp);
            remote_push(REMOTE_AUDIO, h, sizeof h, adp, an);
        }

        /* spectrum, about 17 a second: 8-bit dB, 0.5 dB steps from -130 dBFS */
        if (block % 3 == 0) {
            msid_spectrum_average(sp, iq, (unsigned)avg, db);
            uint8_t q[1024];
            for (int k = 0; k < out_bins; k++) {
                float m = fmaxf(db[2 * k], db[2 * k + 1]);
                float v = (m + 130) * 2;
                q[k] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
            }
            uint8_t h[28];
            double c = lo, r = rate;
            float fl = -130, st = 0.5f;
            uint16_t nb = (uint16_t)out_bins, z = 0;
            put_le(h, &c, 8); put_le(h + 8, &r, 8); put_le(h + 16, &fl, 4); put_le(h + 20, &st, 4); put_le(h + 24, &nb, 2); put_le(h + 26, &z, 2);
            remote_push(REMOTE_SPECTRUM, h, sizeof h, q, (size_t)out_bins);
        }

        /* I/Q, only while someone asked for it */
        int want = remote_iq_wanted();
        if (want == REMOTE_IQ_WIDE) {
            for (size_t i = 0; i < 2 * n; i++) { float v = iq[i] * 127; wide[i] = (int8_t)(v > 127 ? 127 : v < -127 ? -127 : lrintf(v)); }
            uint8_t h[24] = { 0 };
            double c = lo, r = rate;
            put_le(h, &c, 8); put_le(h + 8, &r, 8); h[16] = 1;              /* 1 = int8 */
            remote_push(REMOTE_IQ, h, sizeof h, wide, 2 * n);
        } else if (want == REMOTE_IQ_NARROW) {
            double w = -2 * M_PI * (t.freq - lo) / rate, cr = cos(w), ci = sin(w);
            size_t no = 0;
            for (size_t i = 0; i < n; i++) {
                float re = iq[2 * i], im = iq[2 * i + 1];
                float mr = (float)(re * ph_re - im * ph_im), mi = (float)(re * ph_im + im * ph_re);
                double nr = ph_re * cr - ph_im * ci; ph_im = ph_re * ci + ph_im * cr; ph_re = nr;
                hist[2 * hpos] = hist[2 * (hpos + NTAPS)] = mr;
                hist[2 * hpos + 1] = hist[2 * (hpos + NTAPS) + 1] = mi;
                hpos = (hpos + 1) % NTAPS;
                if (++dph == DEC) {
                    dph = 0;
                    float sr = 0, si = 0;
                    const float *hp = hist + 2 * hpos;
                    for (int k = 0; k < NTAPS; k++) { sr += hp[2 * k] * taps[NTAPS - 1 - k]; si += hp[2 * k + 1] * taps[NTAPS - 1 - k]; }
                    narrow[2 * no] = (int16_t)lrintf(fmaxf(-1, fminf(1, sr)) * 32767);
                    narrow[2 * no + 1] = (int16_t)lrintf(fmaxf(-1, fminf(1, si)) * 32767);
                    no++;
                }
            }
            double g = sqrt(ph_re * ph_re + ph_im * ph_im); ph_re /= g; ph_im /= g;
            uint8_t h[24] = { 0 };
            double c = t.freq, r = rate / DEC;
            put_le(h, &c, 8); put_le(h + 8, &r, 8); h[16] = 2;              /* 2 = int16 */
            remote_push(REMOTE_IQ, h, sizeof h, narrow, 4 * no);
        }

        /* status twice a second */
        double now = now_s();
        if (now - last_status >= 0.5) {
            last_status = now;
            sbuf b; sb_init(&b);
            sb_puts(&b, "{\"state\":\"listening\",\"freq\":"); sb_jnum(&b, t.freq);
            sb_puts(&b, ",\"mode\":"); sb_jstr(&b, mode_name(t.mode));
            sb_puts(&b, ",\"bw\":"); sb_jnum(&b, round(msid_demod_bandwidth(d)));
            sb_puts(&b, ",\"centre\":"); sb_jnum(&b, lo);
            sb_puts(&b, ",\"rate\":"); sb_jnum(&b, rate);
            sb_puts(&b, ",\"power\":"); sb_jnum(&b, round(msid_demod_channel_power(d) * 10) / 10);
            sb_printf(&b, ",\"squelchOpen\":%s,\"gain\":%d,\"squelch\":", msid_demod_squelch_open(d) ? "true" : "false", t.gain);
            sb_jnum(&b, t.squelch);
            sb_printf(&b, ",\"audioRate\":%d,\"lost\":%llu,\"listeners\":", full ? 48000 : 16000, (unsigned long long)rxb->lost());
            remote_listeners_json(&b);
            const band_t *bd = band_for(t.freq);
            sb_puts(&b, ",\"band\":"); sb_jstr(&b, bd ? bd->name : "");
            sb_puts(&b, ",\"controller\":"); sb_jstr(&b, remote_controller());
            sb_puts(&b, ",\"receiver\":"); sb_jstr(&b, rxb->label);
            sb_puts(&b, "}");
            remote_push(REMOTE_STATUS, NULL, 0, b.s, b.len);
            sb_free(&b);
        }
    }
    free(iq); free(audio); free(pcm); free(adp); free(db); free(wide); free(narrow);
    msid_spectrum_free(sp);
    msid_demod_free(d);
    rxb->agc(0);
    rxb->gain(S.set.gain);
    if (rate != scan_rate) restart_at(scan_rate);
    logmsg("remote listening ended, back to scanning");
}

/* ---- main loop ---- */

static void choose_params(void)
{
    scan_rate = rxb->scan_rate;
    fft_size = rxb->fft;
    averages = rxb->averages;
    if (S.set.light && rxb->light_rate > 0 && rxb->light_rate < scan_rate) {
        scan_rate = rxb->light_rate;                       /* fewer samples to move and transform */
        fft_size = 4096;
        averages = 8;
    }
}

static int open_receiver(void)
{
    char err[200] = "Plug in the receiver";
    extern const char *g_receiver;
    const rx_backend *b = rx_find(g_receiver ? g_receiver : S.set.receiver);
    if (!b) b = rx_auto();
    if (!b) {
        set_status(ACT_NO_RECEIVER, "Plug in a receiver (an MSi2500 or an RTL-SDR dongle)");
        pthread_mutex_lock(&S.lock); S.receiver_present = 0; pthread_mutex_unlock(&S.lock);
        return 0;
    }
    rxb = b;
    if (rxb->open(err, sizeof err) != 0) {
        set_status(ACT_NO_RECEIVER, "%s", err);
        pthread_mutex_lock(&S.lock); S.receiver_present = 0; pthread_mutex_unlock(&S.lock);
        return 0;
    }
    choose_params();
    rxb->ppm(S.set.ppm);
    rxb->gain(S.set.gain);                /* fixed, so levels stay comparable */
    if (rxb->start(scan_rate) != 0) {
        set_status(ACT_ERROR, "The receiver didn't start");
        rxb->close();
        return 0;
    }
    rx_open_ok = 1;
    rx_opened_at = now_s();
    if (spec) msid_spectrum_free(spec);
    spec = msid_spectrum_new((unsigned)fft_size);
    nhops = 0;
    pthread_mutex_lock(&S.lock);
    S.receiver_present = 1;
    if (rxb == &RX_SIM) S.simulated = 1;
    snprintf(S.rx_label, sizeof S.rx_label, "%s", rxb->label);
    snprintf(S.rx_hardware, sizeof S.rx_hardware, "%s", rxb->hardware);
    S.scan_rate = scan_rate;
    pthread_mutex_unlock(&S.lock);
    logmsg("receiver open: %s, scanning at %.1f MS/s", rxb->label, scan_rate / 1e6);
    return 1;
}

static void close_receiver(void)
{
    if (rxb && rx_open_ok) rxb->close();
    rx_open_ok = 0;
}

static void *radio_main(void *arg)
{
    (void)arg;
    double next_save = now_s() + 60;
    pthread_mutex_lock(&S.lock);
    S.air_next = now_s() + 120;          /* scan first, so the dashboard fills up */
    S.ship_next = now_s() + 420;         /* and ships half way between aircraft spells */
    S.next_fm = now_s() + 45;
    pthread_mutex_unlock(&S.lock);

    while (running) {
        if (S.reopen) { S.reopen = 0; close_receiver(); }
        if (!rx_open_ok && !open_receiver()) { sleep(2); continue; }
        if (S.plan_changed || !nhops) {
            double old = scan_rate;
            choose_params();
            if (scan_rate != old) {
                restart_at(scan_rate);
                msid_spectrum_free(spec);
                spec = msid_spectrum_new((unsigned)fft_size);
                pthread_mutex_lock(&S.lock); S.scan_rate = scan_rate; pthread_mutex_unlock(&S.lock);
            }
            build_plan();
            rxb->gain(S.set.gain);
            rxb->ppm(S.set.ppm);
        }
        double now = now_s();

        if (remote_wanted()) {
            remote_session();
        } else if (S.set.aircraft_minutes > 0 && now >= S.air_next) {
            S.air_next = now + 600;
            aircraft_session(S.set.aircraft_minutes);
        } else if (S.set.ships_minutes > 0 && now >= S.ship_next && rxb->supported(AIS_FREQ)) {
            S.ship_next = now + 600;
            ships_session(S.set.ships_minutes);
        } else if (S.set.fm_names && now >= S.next_fm) {
            double list[4];
            int n = fm_candidates(now, list, 4);
            for (int i = 0; i < n && running && device_ok() && !S.plan_changed && !remote_wanted(); i++) read_station(list[i]);
            double more[1];
            S.next_fm = now_s() + (fm_candidates(now_s(), more, 1) ? 90 : 300);
        } else {
            set_status(ACT_SCANNING, "Scanning %d band%s", S.set.nscan, S.set.nscan == 1 ? "" : "s");
            one_sweep();
            int mode = 0; char band[12] = ""; float snr = 0;
            double rf = device_ok() ? pick_recording(&mode, band, &snr) : 0;
            if (rf > 0) record_channel(rf, mode, band, snr);
        }

        if (!device_ok()) {
            int quick = now_s() - rx_opened_at < 60;
            rx_quick_losses = quick ? rx_quick_losses + 1 : 1;
            close_receiver();
            if (rx_quick_losses >= 3 && rxb && rxb->count() > 0) {
                /* still on the bus but sending nothing: ask for a USB reset */
                logmsg("receiver stopped sending %d times in a row: asking the USB watchdog to reset USB", rx_quick_losses);
                FILE *f = fopen(USB_STUCK_FLAG, "w");
                if (f) { fprintf(f, "%.0f\n", now_s()); fclose(f); }
                rx_quick_losses = 0;
                set_status(ACT_NO_RECEIVER, "The receiver stopped sending. Resetting USB; if it doesn't come back, unplug it and plug it back in.");
                pthread_mutex_lock(&S.lock); S.receiver_present = 0; pthread_mutex_unlock(&S.lock);
                sleep(15);                /* the watchdog checks every few seconds; the reset takes about 10 s */
                continue;
            }
            logmsg("receiver lost");
            set_status(ACT_NO_RECEIVER, "The receiver was unplugged. Plug it back in and listening resumes by itself.");
            pthread_mutex_lock(&S.lock); S.receiver_present = 0; pthread_mutex_unlock(&S.lock);
            sleep(2);
            continue;
        }
        float rms = 0, peak = 0;
        rxb->level(&rms, &peak);
        uint64_t lost = rxb->lost();
        pthread_mutex_lock(&S.lock);
        S.level_rms = rms; S.level_peak = peak;
        S.gain_now = S.set.gain;
        S.samples_lost = lost;
        pthread_mutex_unlock(&S.lock);
        if (now_s() > next_save) {
            pthread_mutex_lock(&S.lock);
            logbook_save(0);
            pthread_mutex_unlock(&S.lock);
            next_save = now_s() + 60;
        }
    }
    close_receiver();
    if (spec) msid_spectrum_free(spec);
    return NULL;
}

void radio_start(void)
{
    rx_ring_init();
    running = 1;
    rx_running = 1;
    pthread_create(&thread, NULL, radio_main, NULL);
}

void radio_stop(void)
{
    running = 0;
    rx_running = 0;
    pthread_join(thread, NULL);
}
