/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Erik Thiart */
/*
 * AIS: ships report who and where they are on two marine VHF channels, 161.975 and
 * 162.025 MHz, at 9600 bit/s (GMSK, NRZI, HDLC frames with a CRC). The receiver sits on
 * 162.000 MHz so both channels fit in the I/Q, each is mixed down and brought to 48 kHz,
 * an FM discriminator gives the bits, and frames with a good CRC are decoded: position
 * reports (types 1, 2, 3 and 18) and names (types 5 and 24).
 */
#define _GNU_SOURCE
#include "ais.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define OUT_RATE 48000.0
#define MID_RATE 480000.0
#define FIR_TAPS 96
#define MAX_BITS 600                  /* a type 5 message is 424 bits, plus the CRC */

typedef struct {
    /* mixing down: a phasor turned by a fixed step each sample */
    double pr, pi, sr, si;
    /* to 480 kHz: a plain average of r samples */
    int r, rn; float ar, ai;
    /* to 48 kHz: a low-pass FIR, worked out every 10th sample */
    float hr[FIR_TAPS], hi[FIR_TAPS]; int hpos, hcount;
    /* FM discriminator, DC tracking, bit clock and slicer */
    float lr, li, dc;
    float clock; int last_sign;
    int last_level;
    /* HDLC */
    unsigned sh; int ones, inframe, nbits;
    uint8_t bits[MAX_BITS];
} chan_t;

struct ais_rx {
    chan_t ch[2];
    float taps[FIR_TAPS];
    ais_cb cb; void *ctx;
    long frames;
};

static void chan_init(chan_t *c, double offset, double rate)
{
    memset(c, 0, sizeof *c);
    double w = -2 * M_PI * offset / rate;
    c->pr = 1; c->pi = 0; c->sr = cos(w); c->si = sin(w);
    c->r = (int)lround(rate / MID_RATE); if (c->r < 1) c->r = 1;
    c->lr = 1;
}

ais_rx *ais_new(double rate, ais_cb cb, void *ctx)
{
    ais_rx *a = calloc(1, sizeof *a);
    if (!a) return NULL;
    a->cb = cb; a->ctx = ctx;
    chan_init(&a->ch[0], -25000, rate);
    chan_init(&a->ch[1], 25000, rate);
    /* windowed sinc, 9 kHz cut-off at 480 kHz */
    double sum = 0;
    for (int k = 0; k < FIR_TAPS; k++) {
        double x = k - (FIR_TAPS - 1) / 2.0, fc = 9000 / MID_RATE;
        double s = x == 0 ? 2 * fc : sin(2 * M_PI * fc * x) / (M_PI * x);
        double win = 0.42 - 0.5 * cos(2 * M_PI * k / (FIR_TAPS - 1)) + 0.08 * cos(4 * M_PI * k / (FIR_TAPS - 1));
        a->taps[k] = (float)(s * win); sum += s * win;
    }
    for (int k = 0; k < FIR_TAPS; k++) a->taps[k] /= (float)sum;
    return a;
}

void ais_free(ais_rx *a) { free(a); }
long ais_frames(const ais_rx *a) { return a ? a->frames : 0; }

/* ---- message fields ---- */

static unsigned long field(const uint8_t *b, int from, int n)
{
    unsigned long v = 0;
    for (int i = from; i < from + n; i++) v = (v << 1) | ((b[i / 8] >> (7 - i % 8)) & 1);
    return v;
}

static long sfield(const uint8_t *b, int from, int n)
{
    unsigned long v = field(b, from, n);
    return (v & (1ul << (n - 1))) ? (long)v - (1l << n) : (long)v;
}

static void text(const uint8_t *b, int from, int chars, char *out)
{
    int k = 0;
    for (int i = 0; i < chars; i++) {
        int v = (int)field(b, from + 6 * i, 6);
        out[k++] = (char)(v < 32 ? v + 64 : v);
    }
    out[k] = 0;
    while (k > 0 && (out[k - 1] == '@' || out[k - 1] == ' ')) out[--k] = 0;
    for (int i = 0; i < k; i++) if (out[i] == '@') out[i] = ' ';
}

static void decode(ais_rx *a, const uint8_t *b, int nbits)
{
    ais_msg_t m;
    memset(&m, 0, sizeof m);
    m.type = (int)field(b, 0, 6);
    m.mmsi = (uint32_t)field(b, 8, 30);
    if (!m.mmsi) return;
    if ((m.type >= 1 && m.type <= 3 && nbits >= 168) || (m.type == 18 && nbits >= 168)) {
        int o = m.type == 18 ? -4 : 0;
        long lon = sfield(b, 61 + o, 28), lat = sfield(b, 89 + o, 27);
        unsigned sog = (unsigned)field(b, 50 + o, 10), cog = (unsigned)field(b, 116 + o, 12);
        if (lon != 0x6791AC0 && lat != 0x3412140 && labs(lon) <= 108000000 && labs(lat) <= 54000000) {
            m.has_pos = 1; m.lon = lon / 600000.0; m.lat = lat / 600000.0;
        }
        if (sog != 1023) { m.has_speed = 1; m.speed = sog / 10.0; }
        if (cog != 3600) { m.has_course = 1; m.course = cog / 10.0; }
    } else if (m.type == 5 && nbits >= 424) {
        text(b, 112, 20, m.name);
        m.ship_type = (int)field(b, 232, 8);
        text(b, 302, 20, m.destination);
    } else if (m.type == 24 && nbits >= 160 && field(b, 38, 2) == 0) {
        text(b, 40, 20, m.name);
    } else if (m.type == 24 && nbits >= 168 && field(b, 38, 2) == 1) {
        m.ship_type = (int)field(b, 40, 8);
    } else return;
    a->cb(&m, a->ctx);
}

/* ---- HDLC: flags, bit stuffing and the CRC ---- */

static uint16_t crc16(const uint8_t *p, int n)
{
    uint16_t crc = 0xFFFF;
    for (int i = 0; i < n; i++) {
        crc ^= p[i];
        for (int k = 0; k < 8; k++) crc = (crc & 1) ? (crc >> 1) ^ 0x8408 : crc >> 1;
    }
    return crc;
}

static void frame_end(ais_rx *a, chan_t *c, int n)
{
    if (n < 72 || n % 8) return;
    uint8_t bytes[MAX_BITS / 8];
    int nb = n / 8;
    for (int i = 0; i < nb; i++) {
        uint8_t v = 0;
        for (int k = 0; k < 8; k++) v |= (uint8_t)(c->bits[8 * i + k] << k);   /* sent least significant bit first */
        bytes[i] = v;
    }
    if (crc16(bytes, nb) != 0xF0B8) return;
    a->frames++;
    decode(a, bytes, (nb - 2) * 8);
}

static void hdlc_bit(ais_rx *a, chan_t *c, int b)
{
    c->sh = ((c->sh << 1) | (unsigned)b) & 0xFF;
    if (c->sh == 0x7E) {
        if (c->inframe && c->nbits >= 7) frame_end(a, c, c->nbits - 7);
        c->inframe = 1; c->nbits = 0; c->ones = 0;
        return;
    }
    if (!c->inframe) return;
    if (b) { if (++c->ones > 6) { c->inframe = 0; return; } }
    else { if (c->ones == 5) { c->ones = 0; return; } c->ones = 0; }       /* a stuffed 0 */
    if (c->nbits == MAX_BITS) { c->inframe = 0; return; }
    c->bits[c->nbits++] = (uint8_t)b;
}

/* ---- bits from the 48 kHz discriminator output: 5 samples a bit ---- */

static void sample48(ais_rx *a, chan_t *c, float re, float im)
{
    /* frequency: the angle between this sample and the last */
    float dr = re * c->lr + im * c->li, di = im * c->lr - re * c->li;
    c->lr = re; c->li = im;
    float f = atan2f(di, dr);
    c->dc += (f - c->dc) * 0.002f;                  /* the transmitter's frequency error */
    float v = f - c->dc;
    int sign = v > 0;
    /* a level change should fall half way between two samples taken for bits */
    if (sign != c->last_sign) c->clock += (0.5f - c->clock) * 0.25f;
    c->last_sign = sign;
    c->clock += (float)(9600.0 / OUT_RATE);
    if (c->clock >= 1) {
        c->clock -= 1;
        hdlc_bit(a, c, sign == c->last_level);       /* NRZI: no change is a 1 */
        c->last_level = sign;
    }
}

void ais_process(ais_rx *a, const float *iq, size_t n)
{
    for (int k = 0; k < 2; k++) {
        chan_t *c = &a->ch[k];
        double pr = c->pr, pi = c->pi;
        for (size_t i = 0; i < n; i++) {
            float x = iq[2 * i], y = iq[2 * i + 1];
            c->ar += (float)(x * pr - y * pi); c->ai += (float)(x * pi + y * pr);
            double t = pr * c->sr - pi * c->si; pi = pr * c->si + pi * c->sr; pr = t;
            if (++c->rn < c->r) continue;
            c->rn = 0;
            c->hr[c->hpos] = c->ar; c->hi[c->hpos] = c->ai; c->ar = c->ai = 0;
            c->hpos = (c->hpos + 1) % FIR_TAPS;
            if (++c->hcount < 10) continue;
            c->hcount = 0;
            float sr = 0, si = 0;
            for (int t2 = 0; t2 < FIR_TAPS; t2++) {
                int j = (c->hpos + t2) % FIR_TAPS;
                sr += a->taps[t2] * c->hr[j]; si += a->taps[t2] * c->hi[j];
            }
            sample48(a, c, sr, si);
        }
        /* keep the phasor on the unit circle */
        double m = sqrt(pr * pr + pi * pi);
        c->pr = pr / m; c->pi = pi / m;
    }
}

/* ---- making a frame, for the simulator ---- */

int ais_encode(const uint8_t *payload, int nbytes, uint8_t *levels, int max)
{
    uint8_t buf[64];
    if (nbytes > 60) return 0;
    memcpy(buf, payload, (size_t)nbytes);
    uint16_t fcs = (uint16_t)~crc16(buf, nbytes);
    buf[nbytes] = (uint8_t)(fcs & 0xFF); buf[nbytes + 1] = (uint8_t)(fcs >> 8);
    uint8_t raw[MAX_BITS + 200]; int n = 0;
    for (int i = 0; i < 24; i++) raw[n++] = (uint8_t)(i & 1);         /* training: 0101... */
    for (int k = 0; k < 8; k++) raw[n++] = (uint8_t)((0x7E >> k) & 1);
    int ones = 0;
    for (int i = 0; i < nbytes + 2; i++)
        for (int k = 0; k < 8; k++) {
            int b = (buf[i] >> k) & 1;
            raw[n++] = (uint8_t)b;
            if (b && ++ones == 5) { raw[n++] = 0; ones = 0; } else if (!b) ones = 0;
        }
    for (int k = 0; k < 8; k++) raw[n++] = (uint8_t)((0x7E >> k) & 1);
    for (int i = 0; i < 8; i++) raw[n++] = 0;
    if (n > max) return 0;
    int level = 0;
    for (int i = 0; i < n; i++) { if (!raw[i]) level ^= 1; levels[i] = (uint8_t)level; }   /* NRZI */
    return n;
}

static void put_bits(uint8_t *b, int *pos, unsigned long v, int n)
{
    for (int i = n - 1; i >= 0; i--, (*pos)++) if ((v >> i) & 1) b[*pos / 8] |= (uint8_t)(0x80 >> (*pos % 8));
}

static void put_text(uint8_t *b, int *pos, const char *s, int chars)
{
    for (int i = 0; i < chars; i++) {
        int c = *s ? *s++ : '@';
        put_bits(b, pos, (unsigned long)(c >= 64 ? c - 64 : c), 6);
    }
}

int ais_sim_payload(int which, uint8_t *out)
{
    memset(out, 0, 53);
    int pos = 0;
    if (which == 0) {                    /* a position report: a ship at anchor in Table Bay */
        put_bits(out, &pos, 1, 6); put_bits(out, &pos, 0, 2); put_bits(out, &pos, 601999001, 30);
        put_bits(out, &pos, 1, 4); put_bits(out, &pos, 0, 8); put_bits(out, &pos, 3, 10); put_bits(out, &pos, 1, 1);
        put_bits(out, &pos, (unsigned long)lround(18.4600 * 600000) & 0xFFFFFFF, 28);
        put_bits(out, &pos, (unsigned long)lround(-33.8800 * 600000) & 0x7FFFFFF, 27);
        put_bits(out, &pos, 1800, 12);
        return 21;
    }
    put_bits(out, &pos, 5, 6); put_bits(out, &pos, 0, 2); put_bits(out, &pos, 601999001, 30);
    pos = 112; put_text(out, &pos, "WAVEGLASS TEST", 20);
    put_bits(out, &pos, 70, 8);
    pos = 302; put_text(out, &pos, "CAPE TOWN", 20);
    return 53;
}
