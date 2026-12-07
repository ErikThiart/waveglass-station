/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Erik Thiart */
/* AIS (ships on 161.975 and 162.025 MHz): see ais.c. */
#ifndef WG_AIS_H
#define WG_AIS_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    int      type;
    uint32_t mmsi;
    int      has_pos, has_speed, has_course;
    double   lat, lon, speed, course;       /* degrees, knots, degrees */
    char     name[21], destination[21];
    int      ship_type;
} ais_msg_t;

typedef void (*ais_cb)(const ais_msg_t *m, void *ctx);
typedef struct ais_rx ais_rx;

/* I/Q at rate (a multiple of 480 kHz), centred on 162.000 MHz. */
ais_rx *ais_new(double rate, ais_cb cb, void *ctx);
void    ais_free(ais_rx *a);
void    ais_process(ais_rx *a, const float *iq, size_t n);
long    ais_frames(const ais_rx *a);
/* A frame as NRZI line levels (0 or 1, one per bit), for the simulator. Returns how many. */
int     ais_encode(const uint8_t *payload, int nbytes, uint8_t *levels, int max);
/* The simulator's ship: 0 a position report, 1 its name. Fills out (53 bytes), returns the length used. */
int     ais_sim_payload(int which, uint8_t *out);

#endif
