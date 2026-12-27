/* SPDX-License-Identifier: Apache-2.0 */
#include "quiet.h"

#define LEAST_S 600
#define ENOUGH 30             /* packets, to know how often they come */
#define REMEMBER_S (4 * 3600)
#define MOST_PAUSE_S 3600

/* Packets come at random. A pause of 15 times the average one is a matter of 1 in
 * 3 million: at most one needless restart in several years, and only where few
 * packets are heard. */
#define GAPS 15

uint32_t quiet_limit(uint32_t least_s, uint32_t count, uint32_t span_s)
{
    uint64_t rare = count ? (uint64_t)GAPS * span_s / count : 0;
    return rare > UINT32_MAX ? UINT32_MAX : rare > least_s ? (uint32_t)rare : least_s;
}

bool quiet_listened(quiet_t *q, uint32_t seconds, uint32_t packets)
{
    if (packets) {
        q->packets += packets;
        q->span_s += q->silent_s + seconds;
        q->silent_s = q->restart_s = 0;
        while (q->span_s > REMEMBER_S && q->packets >= 2 * ENOUGH) {
            q->span_s /= 2;
            q->packets /= 2;
        }
        return false;
    }
    q->silent_s += seconds;
    if (q->packets < ENOUGH) {
        return false;
    }
    if (!q->restart_s) {
        q->restart_s = quiet_limit(LEAST_S, q->packets, q->span_s);
        q->pause_s = 2 * q->restart_s;
    }
    if (q->silent_s < q->restart_s) {
        return false;
    }
    q->restart_s = q->silent_s + q->pause_s;
    q->pause_s = q->pause_s < MOST_PAUSE_S / 2 ? 2 * q->pause_s : q->pause_s < MOST_PAUSE_S ? MOST_PAUSE_S : q->pause_s;
    return true;
}

bool quiet_too_long(const quiet_t *q)
{
    return q->packets >= ENOUGH && q->silent_s - q->silent_s / 3 >= quiet_limit(LEAST_S, q->packets, q->span_s);
}
