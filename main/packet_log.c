/* SPDX-License-Identifier: Apache-2.0 */
#include "packet_log.h"

#include <string.h>

#define SETTLE_MS 250 /* the packet that a burst is part of is found within this time */
#define LATEST (sizeof(((packet_log_t *)0)->latest) / sizeof(((packet_log_t *)0)->latest[0]))

void packet_log_clear(packet_log_t *log)
{
    log->packets = log->damaged = log->signals = log->others = 0;
    for (int i = 0; i < LOG_SIGNALS; i++) {
        log->signal[i] = (log_signal_t) { .envelope = log->envelope[i] };
    }
    for (int i = 0; i < LOG_WAITING; i++) {
        log->waiting[i] = (log_signal_t) { .envelope = log->envelope[LOG_SIGNALS + i] };
    }
}

/* It is no packet. Takes a free place or that of the weakest one. */
static void keep(packet_log_t *log, log_signal_t *s)
{
    log_signal_t *place = &log->signal[0];
    for (int i = 1; i < LOG_SIGNALS && place->n; i++) {
        log_signal_t *other = &log->signal[i];
        if (!other->n || other->snr_db < place->snr_db) {
            place = other;
        }
    }
    s->n = ++log->signals;
    if (!place->n || place->snr_db < s->snr_db) {
        log_signal_t old = *place;
        *place = *s;
        *s = old; /* its envelope can be used again */
    }
    s->n = 0;
}

void packet_log_settle(packet_log_t *log, uint32_t t_ms)
{
    for (int i = 0; i < LOG_WAITING; i++) {
        if (log->waiting[i].n && t_ms - log->waiting[i].t_ms >= SETTLE_MS) {
            keep(log, &log->waiting[i]);
        }
    }
}

void packet_log_add(packet_log_t *log, const reading_t *msg, bool ok, const uint8_t *raw, size_t len, uint32_t t_ms)
{
    log_packet_t *p = &log->packet[log->packets % LOG_PACKETS];
    memset(&log->latest[log->packets % LATEST], 0, sizeof(log->latest[0]));
    p->n = ++log->packets;
    p->t_ms = t_ms;
    p->msg = *msg;
    p->ok = ok;
    p->raw_len = (uint16_t)(len <= LOG_RAW ? len : LOG_RAW);
    memcpy(p->raw, raw, p->raw_len);
    log->damaged += !ok;
}

void packet_log_packet(packet_log_t *log, const amr_packet_t *packet, uint32_t t_ms)
{
    packet_log_settle(log, t_ms);
    reading_t msg;
    reading_from_amr(packet->msg, &msg);
    packet_log_add(log, &msg, packet->ok, packet->raw, packet->raw_len, t_ms);
    const unsigned k = (log->packets - 1) % LATEST;
    log->latest[k].start = packet->start;
    log->latest[k].end = packet->end;
    log->latest[k].t_ms = t_ms;
    /* Its burst has usually ended before the packet is found. */
    for (int i = 0; i < LOG_WAITING; i++) {
        log_signal_t *s = &log->waiting[i];
        if (s->n && s->start < packet->end && s->start + s->bins > packet->start) {
            s->n = 0;
        }
    }
}

uint8_t *packet_log_burst(packet_log_t *log, const amr_burst_t *burst, uint32_t t_ms)
{
    packet_log_settle(log, t_ms);
    if (!burst->keyed) {
        log->others++;
        return NULL;
    }
    for (unsigned k = 0; k < LATEST && k < log->packets; k++) {
        /* Positions start over when the Airspy is plugged in again, so look at the time, too. */
        if (t_ms - log->latest[k].t_ms < SETTLE_MS && log->latest[k].start < burst->start + burst->bins &&
                log->latest[k].end > burst->start) {
            return NULL;
        }
    }
    log_signal_t *s = &log->waiting[0];
    for (int i = 1; i < LOG_WAITING && s->n; i++) {
        log_signal_t *other = &log->waiting[i];
        if (!other->n || t_ms - other->t_ms > t_ms - s->t_ms) {
            s = other;
        }
    }
    if (s->n) {
        keep(log, s); /* no time to wait for the oldest one */
    }
    s->n = 1;
    s->t_ms = t_ms;
    s->start = burst->start;
    s->bins = burst->bins <= AMR_BURST_MAX ? burst->bins : AMR_BURST_MAX;
    s->length = burst->length;
    s->snr_db = burst->snr_db;
    return s->envelope;
}

const log_packet_t *packet_log_next(const packet_log_t *log, uint32_t after)
{
    if (after >= log->packets) {
        return NULL;
    }
    if (log->packets - after > LOG_PACKETS) {
        after = log->packets - LOG_PACKETS;
    }
    return &log->packet[after % LOG_PACKETS];
}

const log_signal_t *packet_log_signal(const packet_log_t *log, uint32_t n)
{
    for (int i = 0; n && i < LOG_SIGNALS; i++) {
        if (log->signal[i].n == n) {
            return &log->signal[i];
        }
    }
    return NULL;
}
